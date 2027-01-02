/* Remote square_instance backend for the browser host process.
 *
 * The host (square) never loads the real engine. Each
 * square_instance here is a handle to a dedicated square_tab_process child
 * process (see tab_main.cpp) that hosts the real libsquare engine for
 * that one tab, speaking the framed pipe protocol in tab_ipc.h.
 *
 * Per-tab process isolation gives crash containment: if a tab process
 * dies, only that tab is affected. The handle marks itself crashed
 * (SQ_STATE_ERROR, state callback fired, title "Tab crashed") and the
 * next square_load_url() -- e.g. the Reload button -- respawns a fresh
 * process, replays viewport/UA/settings, and loads the URL: crash
 * recovery with the existing UI.
 *
 * Sandbox at spawn (best-effort OS limits, applied to the child only):
 * POSIX -- RLIMIT_NOFILE 256, PR_SET_NO_NEW_PRIVS;
 * Windows -- Job Object kill-on-job-close (no memory cap).
 * The child also inherits no host pipe handles beyond its stdio. */
#define SQUARE_REMOTE_BROWSER 1 /* plain symbols: see square.h */
#include "square.h"
#include "tab_ipc.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#  include <windows.h>
#  include <psapi.h>
#else
#  include <csignal>
#  include <errno.h>
#  include <fcntl.h>
#  include <sys/resource.h>
#  include <sys/types.h>
#  include <sys/wait.h>
#  include <unistd.h>
#  ifdef __linux__
#    include <limits.h>
#    include <sys/prctl.h>
#  endif
#endif

using namespace tabipc;

#ifdef _WIN32
using FdHandle = HANDLE;
static const HANDLE kBadHandle = nullptr;
static bool read_exact_fd(FdHandle h, void* buf, size_t n) {
  char* p = (char*)buf;
  size_t done = 0;
  while (done < n) {
    DWORD r = 0;
    if (!ReadFile(h, p + done, (DWORD)(n - done), &r, nullptr) || r == 0) return false;
    done += r;
  }
  return true;
}
static bool write_all_fd(FdHandle h, const void* buf, size_t n) {
  const char* p = (const char*)buf;
  size_t done = 0;
  while (done < n) {
    DWORD w = 0;
    if (!WriteFile(h, p + done, (DWORD)(n - done), &w, nullptr) || w == 0) return false;
    done += w;
  }
  return true;
}
#else
using FdHandle = int;
static const int kBadHandle = -1;
static bool read_exact_fd(FdHandle h, void* buf, size_t n) {
  char* p = (char*)buf;
  size_t done = 0;
  while (done < n) {
    ssize_t r = ::read(h, p + done, n - done);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;
    done += (size_t)r;
  }
  return true;
}
static bool write_all_fd(FdHandle h, const void* buf, size_t n) {
  const char* p = (const char*)buf;
  size_t done = 0;
  while (done < n) {
    ssize_t w = ::write(h, p + done, n - done);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return false;
    done += (size_t)w;
  }
  return true;
}
#endif

struct square_instance {
  /* child process */
  FdHandle wfd = kBadHandle; /* host -> tab write end */
  FdHandle rfd = kBadHandle; /* tab -> host read end */
  std::thread reader;
  std::atomic<bool> dead{true};
  std::atomic<bool> destroying{false};
  std::atomic<bool> active{true};
  std::atomic<int> cursor_cached{0};
  std::mutex cursor_query_mtx;
  float cursor_query_x = 0, cursor_query_y = 0;
  std::chrono::steady_clock::time_point cursor_query_at{};
  bool cursor_query_pending = false;
  std::atomic<int> scrollbar_hit_cached{0};
#ifdef _WIN32
  HANDLE proc = nullptr;
  HANDLE job = nullptr;
#else
  pid_t pid = -1;
#endif
  /* synchronized state */
  std::mutex mtx;
  int vw = 1280, vh = 800;         /* output-device pixels */
  int layout_w = 1280, layout_h = 800; /* layout CSS px reported by engine */
  float hidpi = 1.0f;
  float page_zoom = 1.0f;
  float dpr = 1.0f;
  square_visual_viewport vv{0, 0, 1280, 800, 0, 0, 1, 1};
  std::string ua;
  std::unordered_map<std::string, std::string> settings;
  square_log_fn log_fn = nullptr;
  void* log_ud = nullptr;
  square_state_fn state_fn = nullptr;
  void* state_ud = nullptr;
  int state = SQ_STATE_IDLE;
  float progress = 0.f;
  std::string title, url;
  bool benchmark_load_active = false;
  std::string benchmark_load_url;
  std::chrono::steady_clock::time_point benchmark_load_started{};
  int page_w = 0, page_h = 0, scroll = 0, threads = 1;
  std::vector<uint8_t> frame;
  int frame_w = 0, frame_h = 0;
  uint64_t frame_ver = 0;
  /* favicon cache mirrored from the tab process (MSG_FAVICON); serves
   * get_favicon()/get_favicon_version() without an IPC round trip */
  std::mutex favicon_mtx;
  std::vector<uint8_t> favicon_rgba;
  int favicon_w = 0, favicon_h = 0;
  uint64_t favicon_ver = 0;
  /* debug telemetry snapshot received from the tab process (MSG_STATS) */
  struct Telemetry {
    bool have = false;
    uint64_t nav_gen = 0;
    uint64_t frames = 0, frame_us = 0;
    uint64_t layout_us = 0, paint_us = 0, js_us = 0;
    uint64_t html_parse_us = 0, css_parse_us = 0;
    uint64_t html_bytes = 0, css_bytes = 0;
    int32_t dom_nodes = 0, dom_elements = 0;
    uint64_t doc_loaded_us = 0, parsed_us = 0, styles_us = 0;
    uint64_t first_paint_us = 0, dcl_us = 0, load_us = 0, ready_us = 0;
    uint64_t worst_frame_us = 0;
    uint64_t base_frames = 0, base_frame_us = 0;
    uint64_t base_layout_us = 0, base_paint_us = 0, base_js_us = 0;
    uint64_t base_html_parse_us = 0, base_css_parse_us = 0;
    uint64_t base_html_bytes = 0, base_css_bytes = 0;
  };
  Telemetry stats;
  bool proc_sample_valid = false;
  uint64_t proc_prev_cpu_ns = 0, proc_prev_rd = 0, proc_prev_wr = 0, proc_prev_us = 0;
  /* synchronous request/response */
  std::mutex write_mtx;
  std::mutex sync_mtx;
  std::mutex call_mtx; /* serializes whole call_sync round trips */
  std::condition_variable sync_cv;
  uint32_t next_seq = 1, pending_seq = 0;
  bool has_result = false;
  int result_val = 0;
  float result_f1 = 0, result_f2 = 0;
};

/* Dummy seqs for async query replies (cursor/scrollbar): never used as
 * real call_sync seqs (those start at 1 and skip 0 on wrap). */
static const uint32_t kSeqCursor = 0xFFFFFFF0u;
static const uint32_t kSeqScrollbarHit = 0xFFFFFFF1u;
static const uint32_t kSeqScrollbarDrag = 0xFFFFFFF2u;

static uint64_t host_now_us() {
  return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

#ifdef _WIN32
typedef BOOL (WINAPI *GetProcessMemoryInfoFn)(HANDLE, PROCESS_MEMORY_COUNTERS*, DWORD);
static GetProcessMemoryInfoFn process_memory_info_fn() {
  static const GetProcessMemoryInfoFn fn = []() -> GetProcessMemoryInfoFn {
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    if (k32) {
      auto p = reinterpret_cast<GetProcessMemoryInfoFn>(
          (void*)GetProcAddress(k32, "K32GetProcessMemoryInfo"));
      if (p) return p;
    }
    HMODULE psapi = LoadLibraryA("psapi.dll");
    if (psapi) {
      auto p = reinterpret_cast<GetProcessMemoryInfoFn>(
          (void*)GetProcAddress(psapi, "GetProcessMemoryInfo"));
      if (p) return p;
    }
    return nullptr;
  }();
  return fn;
}
#else
static uint64_t linux_proc_cpu_ns(long pid) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/%ld/stat", pid);
  FILE* f = fopen(path, "r");
  if (!f) return 0;
  char buf[4096];
  size_t n = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  buf[n] = '\0';
  char* rp = strrchr(buf, ')');
  if (!rp) return 0;
  char* p = rp + 1;
  int field = 3;
  unsigned long long utime = 0, stime = 0;
  while (*p) {
    while (*p == ' ') p++;
    if (!*p) break;
    char* start = p;
    while (*p && *p != ' ' && *p != '\n') p++;
    if (field == 14) utime = strtoull(start, nullptr, 10);
    else if (field == 15) { stime = strtoull(start, nullptr, 10); break; }
    field++;
  }
  long hz = sysconf(_SC_CLK_TCK);
  if (hz <= 0) hz = 100;
  return (uint64_t)(utime + stime) * (1000000000ULL / (uint64_t)hz);
}

static void linux_proc_mem(long pid, uint64_t* rss, uint64_t* priv, uint64_t* shared) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/%ld/status", pid);
  FILE* f = fopen(path, "r");
  if (!f) return;
  char line[256];
  uint64_t rss_kb = 0, anon_kb = 0, file_kb = 0, shmem_kb = 0;
  bool have_anon = false, have_file = false;
  while (fgets(line, sizeof(line), f)) {
    if (strncmp(line, "VmRSS:", 6) == 0) rss_kb = strtoull(line + 6, nullptr, 10);
    else if (strncmp(line, "RssAnon:", 8) == 0) { anon_kb = strtoull(line + 8, nullptr, 10); have_anon = true; }
    else if (strncmp(line, "RssFile:", 8) == 0) { file_kb = strtoull(line + 8, nullptr, 10); have_file = true; }
    else if (strncmp(line, "RssShmem:", 9) == 0) shmem_kb = strtoull(line + 9, nullptr, 10);
  }
  fclose(f);
  *rss = rss_kb * 1024ULL;
  if (have_file || shmem_kb) *shared = (file_kb + shmem_kb) * 1024ULL;
  if (have_anon) *priv = anon_kb * 1024ULL;
  else *priv = *rss > *shared ? *rss - *shared : 0;
  if (*shared > *rss) *shared = *rss;
}

static void linux_proc_io(long pid, uint64_t* rd, uint64_t* wr) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/%ld/io", pid);
  FILE* f = fopen(path, "r");
  if (!f) return;
  char line[256];
  while (fgets(line, sizeof(line), f)) {
    if (strncmp(line, "read_bytes:", 11) == 0) *rd = strtoull(line + 11, nullptr, 10);
    else if (strncmp(line, "write_bytes:", 12) == 0) *wr = strtoull(line + 12, nullptr, 10);
  }
  fclose(f);
}
#endif

struct ProcSample {
  bool ok = false;
  uint64_t pid = 0;
  uint64_t rss = 0, priv = 0, shared = 0;
  uint64_t cpu_ns = 0;
  uint64_t disk_read = 0, disk_write = 0;
};

static ProcSample sample_process(bool is_host, square_instance* inst) {
  ProcSample s;
#ifdef _WIN32
  HANDLE h = is_host ? GetCurrentProcess() : (inst ? inst->proc : nullptr);
  if (!h) return s;
  s.pid = (uint64_t)GetProcessId(h);
  GetProcessMemoryInfoFn gmi = process_memory_info_fn();
  if (gmi) {
    PROCESS_MEMORY_COUNTERS_EX pmc;
    memset(&pmc, 0, sizeof(pmc));
    if (gmi(h, (PROCESS_MEMORY_COUNTERS*)&pmc, (DWORD)sizeof(pmc))) {
      s.rss = (uint64_t)pmc.WorkingSetSize;
      s.priv = (uint64_t)pmc.PrivateUsage;
      s.shared = s.rss > s.priv ? s.rss - s.priv : 0;
    }
  }
  FILETIME ct, et, kt, ut;
  if (GetProcessTimes(h, &ct, &et, &kt, &ut)) {
    auto ftv = [](const FILETIME& ft) -> uint64_t {
      return ((uint64_t)ft.dwHighDateTime << 32) | (uint64_t)ft.dwLowDateTime;
    };
    s.cpu_ns = (ftv(kt) + ftv(ut)) * 100ULL;
  }
  IO_COUNTERS io;
  memset(&io, 0, sizeof(io));
  if (GetProcessIoCounters(h, &io)) {
    s.disk_read = (uint64_t)io.ReadTransferCount;
    s.disk_write = (uint64_t)io.WriteTransferCount;
  }
  s.ok = true;
#else
  long pid = is_host ? (long)getpid() : (inst ? (long)inst->pid : -1L);
  if (pid <= 0) return s;
  s.pid = (uint64_t)pid;
  linux_proc_mem(pid, &s.rss, &s.priv, &s.shared);
  s.cpu_ns = linux_proc_cpu_ns(pid);
  linux_proc_io(pid, &s.disk_read, &s.disk_write);
  s.ok = true;
#endif
  return s;
}

static void reset_tab_telemetry(square_instance* inst) {
  ProcSample ps = sample_process(false, inst);
  std::lock_guard<std::mutex> lk(inst->mtx);
  inst->stats = square_instance::Telemetry{};
  inst->proc_sample_valid = ps.ok;
  inst->proc_prev_cpu_ns = ps.cpu_ns;
  inst->proc_prev_rd = ps.disk_read;
  inst->proc_prev_wr = ps.disk_write;
  inst->proc_prev_us = host_now_us();
}

static std::mutex g_reg_mtx;
static std::vector<square_instance*> g_insts;

/* Log through the host's registered callback when available (the
 * browser's timestamped log), else stderr. */
static void host_log(square_instance* inst, const std::string& msg) {
  if (!inst) return;
  square_log_fn fn = nullptr;
  void* ud = nullptr;
  {
    std::lock_guard<std::mutex> lk(inst->mtx);
    fn = inst->log_fn;
    ud = inst->log_ud;
  }
  if (fn) fn(ud, 2, msg.c_str());
  else fprintf(stderr, "[tab_process] %s\n", msg.c_str());
}

#ifdef _WIN32
/* Windows crash details for a dead tab process. The exception code is
 * available from the process exit code; the faulting module/offset are in
 * the Application Error event (ID 1000) Windows writes for the crash. */
static bool event_log_pid_match(const std::string& tok, DWORD pid) {
  if (tok.empty()) return false;
  const char* s = tok.c_str();
  while (*s == ' ' || *s == '\t') ++s;
  char* end = nullptr;
  unsigned long v = 0;
  if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
    v = strtoul(s + 2, &end, 16);
  else
    v = strtoul(s, &end, 10);
  if (end && *end == '\0' && v == pid) return true;
  end = nullptr;
  v = strtoul(s, &end, 16);
  return end && *end == '\0' && v == pid;
}

static bool read_crash_event_for_pid(DWORD pid, std::string* exception_code,
                                     std::string* module_name,
                                     std::string* module_path,
                                     std::string* fault_offset) {
  HANDLE h = OpenEventLogA(nullptr, "Application");
  if (!h) return false;
  std::vector<char> buf(256 * 1024);
  DWORD read = 0, needed = 0;
  bool ok = false;
  DWORD flags = EVENTLOG_BACKWARDS_READ | EVENTLOG_SEQUENTIAL_READ;
  if (!ReadEventLogA(h, flags, 0, buf.data(), (DWORD)buf.size(), &read, &needed)) {
    if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && needed > buf.size()) {
      buf.resize(needed);
      if (ReadEventLogA(h, flags, 0, buf.data(), (DWORD)buf.size(), &read, &needed))
        ok = true;
    }
  } else {
    ok = true;
  }
  CloseEventLog(h);
  if (!ok || read == 0) return false;

  size_t pos = 0;
  while (pos + sizeof(EVENTLOGRECORD) <= read) {
    const EVENTLOGRECORD* rec = (const EVENTLOGRECORD*)(buf.data() + pos);
    if (rec->Length < sizeof(EVENTLOGRECORD) || pos + rec->Length > read) break;
    if ((rec->EventID & 0xFFFF) == 1000 && rec->NumStrings >= 9) {
      const char* record_start = (const char*)rec;
      const char* endp = record_start + rec->Length;
      const char* src = record_start + sizeof(EVENTLOGRECORD);
      const void* src_end = memchr(src, '\0', (size_t)(endp - src));
      if (src_end && strcmp(src, "Application Error") == 0 &&
          rec->StringOffset >= sizeof(EVENTLOGRECORD) && rec->StringOffset < rec->Length) {
        std::vector<std::string> strs;
        strs.reserve(rec->NumStrings);
        const char* sp = record_start + rec->StringOffset;
        for (WORD i = 0; i < rec->NumStrings && sp < endp; ++i) {
          const void* end = memchr(sp, '\0', (size_t)(endp - sp));
          if (!end) break;
          size_t len = (size_t)((const char*)end - sp);
          strs.emplace_back(sp, len);
          sp += len + 1;
        }
        if (strs.size() >= 9 && event_log_pid_match(strs[8], pid)) {
          auto norm_hex = [](std::string s) {
            if (s.empty()) return s;
            if (s.rfind("0x", 0) != 0 && s.rfind("0X", 0) != 0) s = "0x" + s;
            return s;
          };
          if (exception_code) *exception_code = norm_hex(strs[6]);
          if (fault_offset) *fault_offset = norm_hex(strs[7]);
          if (module_name) *module_name = strs[3];
          if (module_path && strs.size() > 11) *module_path = strs[11];
          return true;
        }
      }
    }
    pos += rec->Length;
  }
  return false;
}

static std::string describe_dead_tab(square_instance* inst) {
  if (!inst) return std::string();
  DWORD pid = 0;
  DWORD exit_code = 0;
  bool have_exit = false;
  if (inst->proc) {
    pid = GetProcessId(inst->proc);
    if (WaitForSingleObject(inst->proc, 200) == WAIT_OBJECT_0 &&
        GetExitCodeProcess(inst->proc, &exit_code) &&
        exit_code != STILL_ACTIVE && exit_code != 0) {
      have_exit = true;
    }
  }
  std::string exc_code, module_name, module_path, fault_offset;
  if (pid && have_exit) {
    /* The Application Error record may be written just after process exit. */
    for (int attempt = 0; attempt < 10; ++attempt) {
      if (read_crash_event_for_pid(pid, &exc_code, &module_name, &module_path,
                                   &fault_offset))
        break;
      if (attempt < 9) Sleep(50);
    }
  }
  char code_buf[32];
  if (exc_code.empty() && have_exit) {
    snprintf(code_buf, sizeof(code_buf), "0x%08lx", (unsigned long)exit_code);
    exc_code = code_buf;
  }
  if (exc_code.empty() && module_name.empty() && fault_offset.empty())
    return std::string();
  std::string out = " [exception=";
  out += exc_code.empty() ? "unknown" : exc_code;
  if (!module_name.empty()) {
    out += " module=";
    out += module_name;
    if (!module_path.empty()) {
      out += " (";
      out += module_path;
      out += ")";
    }
  }
  if (!fault_offset.empty()) {
    out += " offset=";
    out += fault_offset;
  }
  out += "]";
  return out;
}
#else
static std::string describe_dead_tab(square_instance*) { return std::string(); }
#endif

static void mark_dead(square_instance* inst, const char* why) {
  if (!inst) return;
  if (inst->dead.exchange(true)) return;
  std::string reason = why ? why : "unknown";
  if (!inst->destroying.load() &&
      strcmp(reason.c_str(), "tab process crashed") == 0)
    reason += describe_dead_tab(inst);
  square_state_fn cb = nullptr;
  void* ud = nullptr;
  {
    std::lock_guard<std::mutex> lk(inst->mtx);
    inst->state = SQ_STATE_ERROR;
    if (!inst->destroying.load()) inst->title = "Tab crashed";
    cb = inst->state_fn;
    ud = inst->state_ud;
  }
  {
    std::lock_guard<std::mutex> lk(inst->sync_mtx);
    inst->has_result = true;
    inst->result_val = 0;
  }
  inst->sync_cv.notify_all();
  if (!inst->destroying.load()) {
    int tab_no = 0;
    {
      std::lock_guard<std::mutex> lk(g_reg_mtx);
      for (size_t i = 0; i < g_insts.size(); i++)
        if (g_insts[i] == inst) { tab_no = (int)i + 1; break; }
    }
    char buf[2048];
    snprintf(buf, sizeof(buf), "tab (%d) process died; reload to recover. (%s)", tab_no, reason.c_str());
    host_log(inst, buf);
  }
  if (cb && !inst->destroying.load()) cb(ud, SQ_STATE_ERROR, 0.0f, reason.c_str());
}

static bool send_cmd(square_instance* inst, uint32_t type, const std::string& payload) {
  if (inst->dead.load()) return false;
  std::lock_guard<std::mutex> lk(inst->write_mtx);
  if (inst->dead.load()) return false;
  std::string frame = frame_header(type, (uint32_t)payload.size());
  frame += payload;
  if (!write_all_fd(inst->wfd, frame.data(), frame.size())) {
    mark_dead(inst, "tab process crashed");
    return false;
  }
  return true;
}

static int call_sync(square_instance* inst, uint32_t type, const std::string& rest, int timeout_ms) {
  if (inst->dead.load()) return 0;
  std::lock_guard<std::mutex> call_lk(inst->call_mtx);
  uint32_t seq;
  {
    std::lock_guard<std::mutex> lk(inst->sync_mtx);
    seq = inst->next_seq++;
    if (inst->next_seq == 0) inst->next_seq = 1;
    inst->pending_seq = seq;
    inst->has_result = false;
  }
  std::string payload;
  put_u32(payload, seq);
  payload += rest;
  /* send without sync_mtx held: a write failure routes through mark_dead,
   * which takes sync_mtx */
  if (!send_cmd(inst, type, payload)) {
    std::lock_guard<std::mutex> lk(inst->sync_mtx);
    inst->pending_seq = 0;
    return 0;
  }
  std::unique_lock<std::mutex> lk(inst->sync_mtx);
  bool ok = inst->sync_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                                   [&]() { return inst->has_result || inst->dead.load(); });
  int v = inst->has_result ? inst->result_val : 0;
  inst->pending_seq = 0;
  inst->has_result = false;
  return ok ? v : 0;
}

/* Variant of call_sync for CMD_PINCH_PAN: the reply carries two trailing f32
 * values (remaining_x, remaining_y) after the i32 result. */
static int call_sync_pan(square_instance* inst, float dx, float dy, float* rx,
                         float* ry, int timeout_ms) {
  if (rx) *rx = dx;
  if (ry) *ry = dy;
  if (inst->dead.load()) return 0;
  std::lock_guard<std::mutex> call_lk(inst->call_mtx);
  uint32_t seq;
  {
    std::lock_guard<std::mutex> lk(inst->sync_mtx);
    seq = inst->next_seq++;
    if (inst->next_seq == 0) inst->next_seq = 1;
    inst->pending_seq = seq;
    inst->has_result = false;
  }
  std::string payload;
  put_u32(payload, seq);
  put_f32(payload, dx);
  put_f32(payload, dy);
  if (!send_cmd(inst, CMD_PINCH_PAN, payload)) {
    std::lock_guard<std::mutex> lk(inst->sync_mtx);
    inst->pending_seq = 0;
    return 0;
  }
  std::unique_lock<std::mutex> lk(inst->sync_mtx);
  bool ok = inst->sync_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                                   [&]() { return inst->has_result || inst->dead.load(); });
  if (ok && inst->has_result) {
    if (rx) *rx = inst->result_f1;
    if (ry) *ry = inst->result_f2;
  }
  inst->pending_seq = 0;
  inst->has_result = false;
  return ok ? 1 : 0;
}

static void reader_loop(square_instance* inst) {
  long dbg_frames = 0, dbg_msgs = 0;
  auto dbg_last = std::chrono::steady_clock::now();
  for (;;) {
    uint8_t hdr[8];
    if (!read_exact_fd(inst->rfd, hdr, 8)) break;
    uint32_t type = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) |
                    ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
    uint32_t len = (uint32_t)hdr[4] | ((uint32_t)hdr[5] << 8) |
                   ((uint32_t)hdr[6] << 16) | ((uint32_t)hdr[7] << 24);
    if (len > kMaxIpcPayloadBytes) break;
    std::string payload(len, '\0');
    if (len && !read_exact_fd(inst->rfd, &payload[0], len)) break;
    PayloadReader r(payload);
    dbg_msgs++;
    if (type == MSG_FRAME) dbg_frames++;
    if (sq_debug_enabled() &&
        std::chrono::steady_clock::now() - dbg_last > std::chrono::seconds(5)) {
      dbg_last = std::chrono::steady_clock::now();
      char buf[256];
      snprintf(buf, sizeof(buf), "tab reader alive: msgs=%ld frames=%ld dead=%d state=%d",
               dbg_msgs, dbg_frames, inst->dead.load() ? 1 : 0, square_get_state(inst));
      host_log(inst, buf);
    }
    switch (type) {
      case MSG_FRAME: {
        int32_t w = 0, h = 0, stride = 0;
        const uint8_t* bytes = nullptr;
        if (r.i32(w) && r.i32(h) && r.i32(stride) && w > 0 && w <= 16384 && h > 0 && h <= 16384 &&
            stride >= w * 4 && (uint64_t)(uint32_t)stride * (uint64_t)(uint32_t)h <=
                kMaxIpcPayloadBytes - kFramePayloadHeaderBytes &&
            r.bytes((size_t)stride * (size_t)h, bytes)) {
          std::lock_guard<std::mutex> lk(inst->mtx);
          inst->frame.assign(bytes, bytes + (size_t)stride * (size_t)h);
          inst->frame_w = w;
          inst->frame_h = h;
          inst->frame_ver++;
        }
        break;
      }
      case MSG_META: {
        int32_t state = 0, pw = 0, ph = 0, scroll = 0, threads = 1;
        std::string title, url;
        if (r.i32(state) && r.i32(pw) && r.i32(ph) && r.i32(scroll) && r.i32(threads) &&
            r.str(title) && r.str(url)) {
          int32_t lw = 0, lh = 0;
          float hidpi = 0, pzoom = 0, dpr = 0;
          square_visual_viewport vv{};
          bool have_vp = r.i32(lw) && r.i32(lh) && r.f32(hidpi) && r.f32(pzoom) &&
                         r.f32(dpr) && r.f32(vv.offset_left) && r.f32(vv.offset_top) &&
                         r.f32(vv.width) && r.f32(vv.height) && r.f32(vv.page_left) &&
                         r.f32(vv.page_top) && r.f32(vv.scale) &&
                         r.f32(vv.device_pixel_ratio);
          std::lock_guard<std::mutex> lk(inst->mtx);
          inst->state = state;
          inst->page_w = pw; inst->page_h = ph;
          inst->scroll = scroll; inst->threads = threads;
          inst->title = title; inst->url = url;
          if (have_vp) {
            inst->layout_w = lw; inst->layout_h = lh;
            inst->hidpi = hidpi; inst->page_zoom = pzoom; inst->dpr = dpr;
            inst->vv = vv;
          }
        }
        break;
      }
      case MSG_STATE: {
        int32_t state = 0;
        float progress = 0;
        std::string info;
        std::string benchmark_line;
        square_state_fn cb = nullptr;
        void* ud = nullptr;
        if (r.i32(state) && r.f32(progress) && r.str(info)) {
          std::lock_guard<std::mutex> lk(inst->mtx);
          inst->state = state;
          inst->progress = progress;
          if (state == SQ_STATE_READY && inst->benchmark_load_active &&
              sq_debug_enabled()) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - inst->benchmark_load_started).count();
            benchmark_line = inst->benchmark_load_url + " loaded in " +
                std::to_string(elapsed) + " ms (benchmarkTool)";
            inst->benchmark_load_active = false;
          }
          cb = inst->state_fn;
          ud = inst->state_ud;
        }
        if (!benchmark_line.empty()) host_log(inst, benchmark_line);
        if (cb && !inst->destroying.load()) cb(ud, state, progress, info.c_str());
        break;
      }
      case MSG_LOG: {
        int32_t level = 0;
        std::string msg;
        square_log_fn fn = nullptr;
        void* ud = nullptr;
        if (r.i32(level) && r.str(msg)) {
          std::lock_guard<std::mutex> lk(inst->mtx);
          fn = inst->log_fn;
          ud = inst->log_ud;
        }
        if (fn) fn(ud, level, msg.c_str());
        break;
      }
      case MSG_SETTING: {
        std::string k, v;
        if (r.str(k) && r.str(v)) {
          std::lock_guard<std::mutex> lk(inst->mtx);
          inst->settings[k] = v;
        }
        break;
      }
      case MSG_STATS: {
        uint64_t nav_gen = 0, frames = 0, frame_us = 0, frame_max_us = 0;
        uint64_t layout_us = 0, paint_us = 0, js_us = 0;
        uint64_t html_parse_us = 0, css_parse_us = 0, html_bytes = 0, css_bytes = 0;
        int32_t dom_nodes = 0, dom_elements = 0;
        uint64_t doc_loaded_us = 0, parsed_us = 0, styles_us = 0, first_paint_us = 0;
        uint64_t dcl_us = 0, load_us = 0, ready_us = 0;
        if (r.u64(nav_gen) && r.u64(frames) && r.u64(frame_us) && r.u64(frame_max_us) &&
            r.u64(layout_us) && r.u64(paint_us) && r.u64(js_us) &&
            r.u64(html_parse_us) && r.u64(css_parse_us) &&
            r.u64(html_bytes) && r.u64(css_bytes) &&
            r.i32(dom_nodes) && r.i32(dom_elements) &&
            r.u64(doc_loaded_us) && r.u64(parsed_us) && r.u64(styles_us) &&
            r.u64(first_paint_us) && r.u64(dcl_us) && r.u64(load_us) && r.u64(ready_us)) {
          std::lock_guard<std::mutex> lk(inst->mtx);
          auto& t = inst->stats;
          if (!t.have) {
            t.have = true;
            t.base_frames = frames;
            t.base_frame_us = frame_us;
            t.base_layout_us = layout_us;
            t.base_paint_us = paint_us;
            t.base_js_us = js_us;
            t.base_html_parse_us = html_parse_us;
            t.base_css_parse_us = css_parse_us;
            t.base_html_bytes = html_bytes;
            t.base_css_bytes = css_bytes;
            t.worst_frame_us = 0;
          }
          if (frame_max_us > t.worst_frame_us) t.worst_frame_us = frame_max_us;
          t.nav_gen = nav_gen;
          t.frames = frames;
          t.frame_us = frame_us;
          t.layout_us = layout_us;
          t.paint_us = paint_us;
          t.js_us = js_us;
          t.html_parse_us = html_parse_us;
          t.css_parse_us = css_parse_us;
          t.html_bytes = html_bytes;
          t.css_bytes = css_bytes;
          t.dom_nodes = dom_nodes;
          t.dom_elements = dom_elements;
          t.doc_loaded_us = doc_loaded_us;
          t.parsed_us = parsed_us;
          t.styles_us = styles_us;
          t.first_paint_us = first_paint_us;
          t.dcl_us = dcl_us;
          t.load_us = load_us;
          t.ready_us = ready_us;
        }
        break;
      }
      case MSG_FAVICON: {
        uint64_t ver = 0;
        int32_t w = 0, h = 0;
        const uint8_t* bytes = nullptr;
        if (r.u64(ver) && r.i32(w) && r.i32(h)) {
          size_t px = 0;
          bool ok;
          if (w > 0 && h > 0 && w <= 4096 && h <= 4096) {
            px = (size_t)w * (size_t)h * 4u;
            ok = px == r.remaining() && r.bytes(px, bytes);
          } else if (w == 0 && h == 0) {
            ok = r.remaining() == 0; /* icon absent or cleared */
          } else {
            ok = false;
          }
          if (ok) {
            std::lock_guard<std::mutex> lk(inst->favicon_mtx);
            inst->favicon_ver = ver;
            if (px) inst->favicon_rgba.assign(bytes, bytes + px);
            else inst->favicon_rgba.clear();
            inst->favicon_w = w;
            inst->favicon_h = h;
          }
        }
        break;
      }
      case MSG_RESULT: {
        uint32_t seq = 0;
        int32_t v = 0;
        if (r.u32(seq) && r.i32(v)) {
          float rf1 = 0, rf2 = 0;
          bool have_rf = r.remaining() >= 8 && r.f32(rf1) && r.f32(rf2);
          if (seq == kSeqCursor) {
            inst->cursor_cached.store(v);
            std::lock_guard<std::mutex> lk(inst->cursor_query_mtx);
            inst->cursor_query_pending = false;
          } else if (seq == kSeqScrollbarHit) {
            inst->scrollbar_hit_cached.store(v);
          } else if (seq == kSeqScrollbarDrag) {
            /* scroll position arrives via META; nothing to cache here */
          } else {
            {
              std::lock_guard<std::mutex> lk(inst->sync_mtx);
              if (seq == inst->pending_seq) {
                inst->result_val = v;
                if (have_rf) { inst->result_f1 = rf1; inst->result_f2 = rf2; }
                inst->has_result = true;
              }
            }
            inst->sync_cv.notify_all();
          }
        }
        break;
      }
      default:
        break;
    }
  }
  mark_dead(inst, "tab process crashed");
}

static std::string tab_exe_path() {
  const char* env = getenv("SQUARE_TAB_EXE");
  if (env && *env) return env;
#ifdef _WIN32
  char buf[4096];
  DWORD n = GetModuleFileNameA(nullptr, buf, (DWORD)sizeof(buf));
  if (n > 0 && n < sizeof(buf)) {
    std::string p(buf, n);
    size_t slash = p.find_last_of("\\/");
    if (slash != std::string::npos) return p.substr(0, slash + 1) + "square_tab_process.exe";
  }
  return "square_tab_process.exe";
#else
#  ifdef __linux__
  char buf[4096];
  ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n > 0) {
    std::string p(buf, (size_t)n);
    size_t slash = p.find_last_of('/');
    if (slash != std::string::npos) return p.substr(0, slash + 1) + "square_tab_process";
  }
#  endif
  return "./square_tab_process";
#endif
}

static bool spawn_tab(square_instance* inst) {
  std::string exe = tab_exe_path();
  /* respawn cleanup: a finished predecessor reader must be joined before
   * assigning a new std::thread (assignment over joinable terminates) */
  if (inst->reader.joinable()) {
    if (inst->reader.get_id() == std::this_thread::get_id()) inst->reader.detach();
    else inst->reader.join();
  }
#ifdef _WIN32
  if (inst->proc) { CloseHandle(inst->proc); inst->proc = nullptr; }
  if (inst->job) { CloseHandle(inst->job); inst->job = nullptr; }
  if (inst->wfd) { CloseHandle(inst->wfd); inst->wfd = nullptr; }
  if (inst->rfd) { CloseHandle(inst->rfd); inst->rfd = nullptr; }
#else
  if (inst->wfd >= 0) { close(inst->wfd); inst->wfd = -1; }
  if (inst->rfd >= 0) { close(inst->rfd); inst->rfd = -1; }
#endif
#ifdef _WIN32
  SECURITY_ATTRIBUTES sa;
  memset(&sa, 0, sizeof(sa));
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = FALSE;
  HANDLE in_r = nullptr, in_w = nullptr, out_r = nullptr, out_w = nullptr;
  if (!CreatePipe(&in_r, &in_w, &sa, 0) || !CreatePipe(&out_r, &out_w, &sa, 0)) {
    if (in_r) CloseHandle(in_r);
    if (in_w) CloseHandle(in_w);
    if (out_r) CloseHandle(out_r);
    if (out_w) CloseHandle(out_w);
    return false;
  }
  /* only the child's ends are inheritable */
  SetHandleInformation(in_r, HANDLE_FLAG_INHERIT, TRUE);
  SetHandleInformation(out_w, HANDLE_FLAG_INHERIT, TRUE);
  STARTUPINFOA si;
  memset(&si, 0, sizeof(si));
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput = in_r;
  si.hStdOutput = out_w;
  si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
  std::string cmd = "\"" + exe + "\"";
  if (sq_debug_enabled()) cmd += " --debug"; /* switch propagation to the child */
  PROCESS_INFORMATION pi;
  memset(&pi, 0, sizeof(pi));
  BOOL ok = CreateProcessA(nullptr, &cmd[0], nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi);
  CloseHandle(in_r);
  CloseHandle(out_w);
  if (!ok) {
    CloseHandle(in_w);
    CloseHandle(out_r);
    return false;
  }
  CloseHandle(pi.hThread);
  inst->proc = pi.hProcess;
  /* Job Object for lifecycle only (children die with the job). No memory
   * cap: caps interact badly with the engine's 64 MB-stack page thread and
   * TLS stacks in ways that wedge loads. */
  HANDLE job = CreateJobObjectA(nullptr, nullptr);
  if (job) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim;
    memset(&lim, 0, sizeof(lim));
    lim.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &lim, sizeof(lim));
    AssignProcessToJobObject(job, pi.hProcess);
    inst->job = job;
  }
  inst->wfd = in_w;
  inst->rfd = out_r;
#else
  int inpipe[2], outpipe[2];
  if (pipe(inpipe) != 0) return false;
  if (pipe(outpipe) != 0) {
    close(inpipe[0]); close(inpipe[1]);
    return false;
  }
  pid_t pid = fork();
  if (pid == 0) {
    /* child: wire stdio, apply sandbox limits, drop other fds, exec */
    dup2(inpipe[0], STDIN_FILENO);
    dup2(outpipe[1], STDOUT_FILENO);
    long maxfd = sysconf(_SC_OPEN_MAX);
    if (maxfd > 1024) maxfd = 1024;
    for (long fd = 3; fd < maxfd; fd++) close((int)fd);
#ifdef __linux__
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
#endif
    {
      struct rlimit rl;
      if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur > 256) {
        rl.rlim_cur = 256;
        setrlimit(RLIMIT_NOFILE, &rl);
      }
    }
    if (sq_debug_enabled()) execl(exe.c_str(), exe.c_str(), "--debug", (char*)nullptr);
    else execl(exe.c_str(), exe.c_str(), (char*)nullptr);
    _exit(127);
  }
  if (pid < 0) {
    close(inpipe[0]); close(inpipe[1]);
    close(outpipe[0]); close(outpipe[1]);
    return false;
  }
  close(inpipe[0]);
  close(outpipe[1]);
  inst->pid = pid;
  inst->wfd = inpipe[1];
  inst->rfd = outpipe[0];
#endif
  inst->dead.store(false);
  if (sq_debug_enabled()) {
    char buf[512];
    snprintf(buf, sizeof(buf), "spawned tab process: %s", exe.c_str());
    host_log(inst, buf);
  }
  reset_tab_telemetry(inst);
  inst->reader = std::thread(reader_loop, inst);
  /* replay host-side state onto the fresh process */
  {
    std::string pl;
    int vw, vh;
    float hidpi, pzoom;
    std::string ua;
    std::unordered_map<std::string, std::string> settings;
    {
      std::lock_guard<std::mutex> lk(inst->mtx);
      vw = inst->vw; vh = inst->vh; hidpi = inst->hidpi; pzoom = inst->page_zoom;
      ua = inst->ua; settings = inst->settings;
    }
    put_i32(pl, vw); put_i32(pl, vh);
    send_cmd(inst, CMD_VIEWPORT, pl);
    if (hidpi != 1.0f) {
      std::string p;
      put_f32(p, hidpi);
      send_cmd(inst, CMD_SET_HIDPI, p);
    }
    if (pzoom != 1.0f) {
      std::string p;
      put_f32(p, pzoom);
      send_cmd(inst, CMD_SET_PAGE_ZOOM, p);
    }
    if (!ua.empty()) send_cmd(inst, CMD_SET_UA, ua);
    for (auto& kv : settings) {
      std::string p2;
      put_str(p2, kv.first);
      put_str(p2, kv.second);
      send_cmd(inst, CMD_SET_SETTING, p2);
    }
    std::string p3;
    put_i32(p3, inst->active.load() ? 1 : 0);
    send_cmd(inst, CMD_ACTIVE, p3);
  }
  return true;
}

static bool ensure_alive(square_instance* inst) {
  if (!inst->dead.load()) return true;
  if (inst->destroying.load()) return false;
  if (!spawn_tab(inst)) {
    std::string msg = "failed to spawn tab process: " + tab_exe_path();
    host_log(inst, msg);
    return false;
  }
  return true;
}

static void remote_note_render(square_instance* self) {
  std::vector<square_instance*> others;
  {
    std::lock_guard<std::mutex> lk(g_reg_mtx);
    for (auto* p : g_insts)
      if (p != self) others.push_back(p);
  }
  for (auto* o : others) {
    if (o->active.exchange(false)) {
      std::string pl;
      put_i32(pl, 0);
      send_cmd(o, CMD_ACTIVE, pl);
    }
  }
  if (!self->active.exchange(true)) {
    std::string pl;
    put_i32(pl, 1);
    send_cmd(self, CMD_ACTIVE, pl);
  }
}

static square_instance* as_inst(square_instance* p) { return p; }

/* public C API (host side) */

square_instance* square_create(void) {
#ifndef _WIN32
  static bool sigpipe_done = false;
  if (!sigpipe_done) { signal(SIGPIPE, SIG_IGN); sigpipe_done = true; }
#endif
  square_instance* inst = new square_instance();
  {
    std::lock_guard<std::mutex> lk(g_reg_mtx);
    g_insts.push_back(inst);
  }
  spawn_tab(inst); /* failure is recoverable: load calls retry */
  return inst;
}

void square_destroy(square_instance* p) {
  square_instance* inst = as_inst(p);
  if (!inst) return;
  inst->destroying = true;
  {
    std::lock_guard<std::mutex> lk(g_reg_mtx);
    for (size_t i = 0; i < g_insts.size(); i++)
      if (g_insts[i] == inst) { g_insts.erase(g_insts.begin() + (long)i); break; }
  }
  if (!inst->dead.load()) {
    send_cmd(inst, CMD_SHUTDOWN, std::string());
  }
#ifdef _WIN32
  if (inst->wfd) { CloseHandle(inst->wfd); inst->wfd = nullptr; }
  if (inst->proc) {
    if (WaitForSingleObject(inst->proc, 2000) == WAIT_TIMEOUT)
      TerminateProcess(inst->proc, 1);
    WaitForSingleObject(inst->proc, INFINITE);
  }
#else
  if (inst->wfd >= 0) { close(inst->wfd); inst->wfd = -1; }
  if (inst->pid > 0) {
    int status = 0;
    bool reaped = false;
    for (int waited = 0; waited < 2000 && !reaped; waited += 10) {
      pid_t r = waitpid(inst->pid, &status, WNOHANG);
      if (r == inst->pid || (r < 0 && errno == ECHILD)) reaped = true;
      else std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!reaped) {
      kill(inst->pid, SIGKILL);
      waitpid(inst->pid, &status, 0);
    }
    inst->pid = -1;
  }
#endif
  if (inst->reader.joinable()) {
    if (inst->reader.get_id() == std::this_thread::get_id()) inst->reader.detach();
    else inst->reader.join();
  }
#ifdef _WIN32
  if (inst->rfd) CloseHandle(inst->rfd);
  if (inst->job) CloseHandle(inst->job);
  if (inst->proc) CloseHandle(inst->proc);
#else
  if (inst->rfd >= 0) close(inst->rfd);
#endif
  delete inst;
}

void square_set_viewport(square_instance* p, int width, int height) {
  square_instance* inst = as_inst(p);
  if (!inst) return;
  {
    std::lock_guard<std::mutex> lk(inst->mtx);
    inst->vw = width;
    inst->vh = height;
  }
  if (!inst->dead.load()) {
    std::string pl;
    put_i32(pl, width); put_i32(pl, height);
    send_cmd(inst, CMD_VIEWPORT, pl);
  }
}

void square_get_viewport(square_instance* p, int* out_w, int* out_h) {
  square_instance* inst = as_inst(p);
  if (!inst) return;
  int lw = 0, lh = 0;
  {
    std::lock_guard<std::mutex> lk(inst->mtx);
    lw = inst->layout_w;
    lh = inst->layout_h;
  }
  if (out_w) *out_w = lw;
  if (out_h) *out_h = lh;
}

void square_set_hidpi_scale_factor(square_instance* p, float scale_factor) {
  square_instance* inst = as_inst(p);
  if (!inst) return;
  {
    std::lock_guard<std::mutex> lk(inst->mtx);
    inst->hidpi = scale_factor;
  }
  if (!inst->dead.load()) {
    std::string pl;
    put_f32(pl, scale_factor);
    send_cmd(inst, CMD_SET_HIDPI, pl);
  }
}

float square_get_hidpi_scale_factor(square_instance* p) {
  square_instance* inst = as_inst(p);
  if (!inst) return 1.0f;
  std::lock_guard<std::mutex> lk(inst->mtx);
  return inst->hidpi;
}

float square_get_device_pixel_ratio(square_instance* p) {
  square_instance* inst = as_inst(p);
  if (!inst) return 1.0f;
  std::lock_guard<std::mutex> lk(inst->mtx);
  return inst->dpr;
}

void square_set_page_zoom(square_instance* p, float zoom) {
  square_instance* inst = as_inst(p);
  if (!inst) return;
  {
    std::lock_guard<std::mutex> lk(inst->mtx);
    inst->page_zoom = zoom;
  }
  if (!inst->dead.load()) {
    std::string pl;
    put_f32(pl, zoom);
    send_cmd(inst, CMD_SET_PAGE_ZOOM, pl);
  }
}

float square_get_page_zoom(square_instance* p) {
  square_instance* inst = as_inst(p);
  if (!inst) return 1.0f;
  std::lock_guard<std::mutex> lk(inst->mtx);
  return inst->page_zoom;
}

void square_set_pinch_zoom(square_instance* p, float zoom, float center_x,
                           float center_y) {
  square_instance* inst = as_inst(p);
  if (!inst || inst->dead.load()) return;
  std::string pl;
  put_f32(pl, zoom); put_f32(pl, center_x); put_f32(pl, center_y);
  send_cmd(inst, CMD_PINCH_ZOOM, pl);
}

void square_pinch_zoom_by(square_instance* p, float magnification, float center_x,
                          float center_y) {
  square_instance* inst = as_inst(p);
  if (!inst || inst->dead.load()) return;
  std::string pl;
  put_f32(pl, magnification); put_f32(pl, center_x); put_f32(pl, center_y);
  send_cmd(inst, CMD_PINCH_ZOOM_BY, pl);
}

void square_reset_pinch_zoom(square_instance* p) {
  square_instance* inst = as_inst(p);
  if (!inst || inst->dead.load()) return;
  send_cmd(inst, CMD_PINCH_RESET, std::string());
}

void square_pinch_pan(square_instance* p, float dx, float dy, float* remaining_x,
                      float* remaining_y) {
  square_instance* inst = as_inst(p);
  float rx = dx, ry = dy;
  if (inst) call_sync_pan(inst, dx, dy, &rx, &ry, 2000);
  if (remaining_x) *remaining_x = rx;
  if (remaining_y) *remaining_y = ry;
}

void square_get_visual_viewport(square_instance* p, square_visual_viewport* out) {
  if (!out) return;
  square_instance* inst = as_inst(p);
  if (!inst) {
    memset(out, 0, sizeof(*out));
    out->scale = 1.0f;
    out->device_pixel_ratio = 1.0f;
    return;
  }
  std::lock_guard<std::mutex> lk(inst->mtx);
  *out = inst->vv;
}

void square_set_user_agent(square_instance* p, const char* ua) {
  square_instance* inst = as_inst(p);
  if (!inst) return;
  {
    std::lock_guard<std::mutex> lk(inst->mtx);
    inst->ua = ua ? ua : "";
  }
  if (!inst->dead.load() && ua) {
    std::string pl;
    put_str(pl, ua); /* tab parses CMD_SET_UA as a length-prefixed string */
    send_cmd(inst, CMD_SET_UA, pl);
  }
}

void square_set_log_callback(square_instance* p, square_log_fn fn, void* ud) {
  square_instance* inst = as_inst(p);
  if (!inst) return;
  std::lock_guard<std::mutex> lk(inst->mtx);
  inst->log_fn = fn;
  inst->log_ud = ud;
}

void square_set_state_callback(square_instance* p, square_state_fn fn, void* ud) {
  square_instance* inst = as_inst(p);
  if (!inst) return;
  std::lock_guard<std::mutex> lk(inst->mtx);
  inst->state_fn = fn;
  inst->state_ud = ud;
}

void square_set_setting(square_instance* p, const char* key, const char* value) {
  square_instance* inst = as_inst(p);
  if (!inst || !key) return;
  {
    std::lock_guard<std::mutex> lk(inst->mtx);
    inst->settings[key] = value ? value : "";
  }
  if (!inst->dead.load()) {
    std::string pl;
    put_str(pl, key);
    put_str(pl, value ? value : "");
    send_cmd(inst, CMD_SET_SETTING, pl);
  }
}

const char* square_get_setting(square_instance* p, const char* key) {
  square_instance* inst = as_inst(p);
  if (!inst || !key) return "";
  /* copy while locked: returning c_str() from the map after unlock can be
   * invalidated by a concurrent settings write */
  static thread_local std::string ret;
  std::lock_guard<std::mutex> lk(inst->mtx);
  auto it = inst->settings.find(key);
  ret = it == inst->settings.end() ? std::string() : it->second;
  return ret.c_str();
}

int square_get_thread_count(square_instance* p) {
  square_instance* inst = as_inst(p);
  if (!inst) return 1;
  std::lock_guard<std::mutex> lk(inst->mtx);
  return inst->threads > 0 ? inst->threads : 1;
}

void square_load_url(square_instance* p, const char* url) {
  square_instance* inst = as_inst(p);
  if (!inst || !url) return;
  if (!ensure_alive(inst)) return; /* respawn on (re)load: crash recovery */
  if (sq_debug_enabled()) {
    std::lock_guard<std::mutex> lk(inst->mtx);
    inst->benchmark_load_url = url;
    inst->benchmark_load_started = std::chrono::steady_clock::now();
    inst->benchmark_load_active = true;
  }
  {
    std::string pl;
    put_str(pl, url); /* tab parses CMD_LOAD_URL as a length-prefixed string */
    bool sent = send_cmd(inst, CMD_LOAD_URL, pl);
    if (sq_debug_enabled()) {
      char buf[512];
      snprintf(buf, sizeof(buf), "load_url sent=%d dead=%d url=%.200s", sent ? 1 : 0,
               inst->dead.load() ? 1 : 0, url);
      host_log(inst, buf);
    }
  }
}

void square_load_html(square_instance* p, const char* html_utf8, const char* base_url) {
  square_instance* inst = as_inst(p);
  if (!inst || !html_utf8) return;
  if (!ensure_alive(inst)) return;
  std::string pl;
  put_str(pl, base_url ? base_url : "");
  put_str(pl, html_utf8);
  send_cmd(inst, CMD_LOAD_HTML, pl);
}

void square_stop(square_instance* p) {
  square_instance* inst = as_inst(p);
  if (!inst || inst->dead.load()) return;
  send_cmd(inst, CMD_STOP, std::string());
}

int square_get_state(square_instance* p) {
  square_instance* inst = as_inst(p);
  if (!inst) return SQ_STATE_ERROR;
  if (inst->dead.load()) return SQ_STATE_ERROR;
  std::lock_guard<std::mutex> lk(inst->mtx);
  return inst->state;
}

float square_get_progress(square_instance* p) {
  square_instance* inst = as_inst(p);
  if (!inst || inst->dead.load()) return 0.f;
  std::lock_guard<std::mutex> lk(inst->mtx);
  return inst->progress;
}

void square_wait_state(square_instance* p, int state, int timeout_ms) {
  square_instance* inst = as_inst(p);
  auto t0 = std::chrono::steady_clock::now();
  for (;;) {
    if (square_get_state(p) == state) return;
    long elapsed = (long)std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - t0).count();
    if (timeout_ms >= 0 && elapsed >= timeout_ms) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

const char* square_get_title(square_instance* p) {
  square_instance* inst = as_inst(p);
  if (!inst) return "";
  static thread_local std::string ret;
  std::lock_guard<std::mutex> lk(inst->mtx);
  ret = inst->title;
  return ret.c_str();
}

const char* square_get_url(square_instance* p) {
  square_instance* inst = as_inst(p);
  if (!inst) return "";
  static thread_local std::string ret;
  std::lock_guard<std::mutex> lk(inst->mtx);
  ret = inst->url;
  return ret.c_str();
}

int square_get_page_size(square_instance* p, int* out_w, int* out_h) {
  square_instance* inst = as_inst(p);
  if (!inst) return 0;
  std::lock_guard<std::mutex> lk(inst->mtx);
  if (out_w) *out_w = inst->page_w;
  if (out_h) *out_h = inst->page_h;
  return (inst->page_w > 0 && inst->page_h > 0) ? 1 : 0;
}

int get_favicon(square_instance* p, uint8_t* buf, size_t cap, int* out_w, int* out_h) {
  square_instance* inst = as_inst(p);
  if (!inst) return 0;
  std::lock_guard<std::mutex> lk(inst->favicon_mtx);
  if (inst->favicon_rgba.empty()) return 0;
  size_t need = inst->favicon_rgba.size();
  if (buf && need > 0) {
    size_t n = need < cap ? need : cap;
    memcpy(buf, inst->favicon_rgba.data(), n);
  }
  if (out_w) *out_w = inst->favicon_w;
  if (out_h) *out_h = inst->favicon_h;
  return (int)need;
}

uint64_t get_favicon_version(square_instance* p) {
  square_instance* inst = as_inst(p);
  if (!inst) return 0;
  std::lock_guard<std::mutex> lk(inst->favicon_mtx);
  return inst->favicon_ver;
}

void square_get_debug_stats(square_instance* p, square_debug_stats* out) {
  if (!out) return;
  memset(out, 0, sizeof(*out));
  square_instance* inst = as_inst(p);
  if (!inst) return;
  std::lock_guard<std::mutex> lk(inst->mtx);
  const auto& t = inst->stats;
  out->nav_gen = t.nav_gen;
  out->frames_painted = t.frames;
  out->frame_time_us = t.frame_us;
  out->frame_time_max_us = t.worst_frame_us;
  out->layout_time_us = t.layout_us;
  out->paint_time_us = t.paint_us;
  out->js_time_us = t.js_us;
  out->html_parse_us = t.html_parse_us;
  out->css_parse_us = t.css_parse_us;
  out->html_bytes_parsed = t.html_bytes;
  out->css_bytes_parsed = t.css_bytes;
  out->dom_nodes = t.dom_nodes;
  out->dom_elements = t.dom_elements;
  out->doc_loaded_us = t.doc_loaded_us;
  out->parsed_us = t.parsed_us;
  out->styles_us = t.styles_us;
  out->first_paint_us = t.first_paint_us;
  out->dcl_us = t.dcl_us;
  out->load_us = t.load_us;
  out->ready_us = t.ready_us;
}

int square_render_bgra(square_instance* p, uint8_t* dst, int dst_stride_bytes, int dst_h_px) {
  square_instance* inst = as_inst(p);
  if (!inst || !dst || dst_stride_bytes <= 0 || dst_h_px <= 0) return 0;
  if (!inst->active.load()) remote_note_render(inst);
  std::lock_guard<std::mutex> lk(inst->mtx);
  if (inst->frame.empty() || inst->frame_w <= 0 || inst->frame_h <= 0) return 0;
  size_t need = (size_t)inst->frame_w * 4u * (size_t)inst->frame_h;
  if (inst->frame.size() < need) return 0;
  int rows = dst_h_px < inst->frame_h ? dst_h_px : inst->frame_h;
  int row_bytes = inst->frame_w * 4;
  if (dst_stride_bytes < row_bytes) row_bytes = dst_stride_bytes;
  if (rows <= 0 || row_bytes <= 0) return 0;
  for (int y = 0; y < rows; y++)
    memcpy(dst + (size_t)y * dst_stride_bytes,
           inst->frame.data() + (size_t)y * inst->frame_w * 4, (size_t)row_bytes);
  return 1;
}

uint64_t square_get_frame_version(square_instance* p) {
  square_instance* inst = as_inst(p);
  if (!inst) return 0;
  std::lock_guard<std::mutex> lk(inst->mtx);
  return inst->frame_ver;
}

void square_set_scroll(square_instance* p, int y) {
  square_instance* inst = as_inst(p);
  if (!inst) return;
  { std::lock_guard<std::mutex> lk(inst->mtx); inst->scroll = y; }
  if (!inst->dead.load()) {
    std::string pl;
    put_i32(pl, y);
    send_cmd(inst, CMD_SCROLL, pl);
  }
}

int square_get_scroll(square_instance* p) {
  square_instance* inst = as_inst(p);
  if (!inst) return 0;
  std::lock_guard<std::mutex> lk(inst->mtx);
  return inst->scroll;
}

int square_scrollbar_hit(square_instance* p, int viewport_x) {
  square_instance* inst = as_inst(p);
  if (!inst || inst->dead.load()) return inst ? inst->scrollbar_hit_cached.load() : 0;
  /* async: per-mouse-move queries must never block the UI thread on a
   * wedged tab; the reply refreshes the cached value for the next call */
  std::string pl;
  put_u32(pl, kSeqScrollbarHit);
  put_i32(pl, viewport_x);
  send_cmd(inst, CMD_SCROLLBAR_HIT, pl);
  return inst->scrollbar_hit_cached.load();
}

int square_scrollbar_drag(square_instance* p, int viewport_y) {
  square_instance* inst = as_inst(p);
  if (!inst || inst->dead.load()) return square_get_scroll(p);
  std::string pl;
  put_u32(pl, kSeqScrollbarDrag);
  put_i32(pl, viewport_y);
  send_cmd(inst, CMD_SCROLLBAR_DRAG, pl);
  return square_get_scroll(p);
}

int square_send_key(square_instance* p, int vk, int down, int mods) {
  square_instance* inst = as_inst(p);
  if (!inst) return 0;
  std::string rest;
  put_i32(rest, vk); put_i32(rest, down); put_i32(rest, mods);
  return call_sync(inst, CMD_KEY, rest, 10000);
}

int square_focus_next(square_instance* p, int reverse) {
  square_instance* inst = as_inst(p);
  if (!inst) return 0;
  std::string rest;
  put_i32(rest, reverse);
  return call_sync(inst, CMD_FOCUS_NEXT, rest, 10000);
}

int square_save_png(square_instance* p, const char* path, int full_page) {
  square_instance* inst = as_inst(p);
  if (!inst || !path) return 0;
  if (!ensure_alive(inst)) return 0;
  std::string rest;
  put_i32(rest, full_page);
  put_str(rest, path);
  return call_sync(inst, CMD_SAVE_PNG, rest, 120000);
}

void square_send_mouse_move(square_instance* p, float x, float y) {
  square_instance* inst = as_inst(p);
  if (!inst || inst->dead.load()) return;
  std::string pl;
  put_f32(pl, x); put_f32(pl, y);
  send_cmd(inst, CMD_MOUSE_MOVE, pl);
}

void square_send_mouse_down(square_instance* p, float x, float y, int button) {
  square_instance* inst = as_inst(p);
  if (!inst || inst->dead.load()) return;
  std::string pl;
  put_f32(pl, x); put_f32(pl, y); put_i32(pl, button);
  send_cmd(inst, CMD_MOUSE_DOWN, pl);
}

void square_send_mouse_leave(square_instance* p) {
  square_instance* inst = as_inst(p);
  if (!inst || inst->dead.load()) return;
  send_cmd(inst, CMD_MOUSE_LEAVE, std::string());
}

int square_cursor_at(square_instance* p, float x, float y) {
  square_instance* inst = as_inst(p);
  if (!inst || inst->dead.load()) return inst ? inst->cursor_cached.load() : 0;
  bool query = false;
  {
    std::lock_guard<std::mutex> lk(inst->cursor_query_mtx);
    auto now = std::chrono::steady_clock::now();
    bool moved = x != inst->cursor_query_x || y != inst->cursor_query_y;
    bool refresh = now - inst->cursor_query_at >= std::chrono::milliseconds(200);
    if (!inst->cursor_query_pending && (moved || refresh)) {
      inst->cursor_query_x = x;
      inst->cursor_query_y = y;
      inst->cursor_query_at = now;
      inst->cursor_query_pending = true;
      query = true;
    }
  }
  if (query) {
    std::string pl;
    put_u32(pl, kSeqCursor);
    put_f32(pl, x); put_f32(pl, y);
    send_cmd(inst, CMD_CURSOR_AT, pl);
  }
  return inst->cursor_cached.load();
}

int square_send_click(square_instance* p, float x, float y, int button) {
  square_instance* inst = as_inst(p);
  if (!inst) return 0;
  std::string rest;
  put_f32(rest, x); put_f32(rest, y); put_i32(rest, button);
  return call_sync(inst, CMD_CLICK, rest, 10000);
}

static std::string fmt_bytes(uint64_t b) {
  char buf[40];
  if (b >= 1024ULL * 1024 * 1024)
    snprintf(buf, sizeof(buf), "%.2fGB", (double)b / (1024.0 * 1024.0 * 1024.0));
  else if (b >= 1024ULL * 1024)
    snprintf(buf, sizeof(buf), "%.2fMB", (double)b / (1024.0 * 1024.0));
  else if (b >= 1024ULL)
    snprintf(buf, sizeof(buf), "%.1fKB", (double)b / 1024.0);
  else
    snprintf(buf, sizeof(buf), "%lluB", (unsigned long long)b);
  return std::string(buf);
}

static std::string fmt_ms(uint64_t us) {
  if (!us) return std::string("-");
  char buf[32];
  snprintf(buf, sizeof(buf), "%.2f", (double)us / 1000.0);
  return std::string(buf);
}

static std::string sanitize_one_line(const std::string& s, size_t max_len) {
  std::string out;
  out.reserve(max_len + 1);
  for (char ch : s) {
    unsigned char c = (unsigned char)ch;
    if (c < 0x20 || c == 0x7f) c = ' ';
    out.push_back((char)c);
    if (out.size() >= max_len) break;
  }
  return out;
}

struct ProcRates {
  ProcSample s;
  double cpu_pct = 0;
  uint64_t cpu_delta_ns = 0;
  uint64_t read_delta = 0;
  uint64_t write_delta = 0;
};

void square_telemetry_tick() {
  if (!sq_debug_enabled()) return;
  static bool inited = false;
  static uint64_t last_report_us = 0, next_report_us = 0;
  static bool host_prev_valid = false;
  static uint64_t host_prev_cpu = 0, host_prev_rd = 0, host_prev_wr = 0, host_prev_us = 0;
  uint64_t now = host_now_us();
  if (!inited) {
    inited = true;
    last_report_us = now;
    next_report_us = now + 10000000ULL;
    ProcSample hs = sample_process(true, nullptr);
    if (hs.ok) {
      host_prev_valid = true;
      host_prev_cpu = hs.cpu_ns;
      host_prev_rd = hs.disk_read;
      host_prev_wr = hs.disk_write;
      host_prev_us = now;
    }
    return;
  }
  if (now < next_report_us) return;
  uint64_t wall_us = now > last_report_us ? now - last_report_us : 1;
  last_report_us = now;
  next_report_us = now + 10000000ULL;
  double wall_s = (double)wall_us / 1000000.0;

  std::vector<square_instance*> tabs;
  {
    std::lock_guard<std::mutex> lk(g_reg_mtx);
    tabs = g_insts;
  }

  uint64_t browser_rss = 0, browser_priv = 0, browser_shared = 0;
  int live_tabs = 0;

  {
    ProcRates hp;
    hp.s = sample_process(true, nullptr);
    if (hp.s.ok) {
      if (host_prev_valid && now > host_prev_us) {
        uint64_t dt = now - host_prev_us;
        hp.cpu_delta_ns = hp.s.cpu_ns >= host_prev_cpu ? hp.s.cpu_ns - host_prev_cpu : 0;
        hp.cpu_pct = (double)hp.cpu_delta_ns / ((double)dt * 1000.0) * 100.0;
        hp.read_delta = hp.s.disk_read >= host_prev_rd ? hp.s.disk_read - host_prev_rd : 0;
        hp.write_delta = hp.s.disk_write >= host_prev_wr ? hp.s.disk_write - host_prev_wr : 0;
      }
      host_prev_valid = true;
      host_prev_cpu = hp.s.cpu_ns;
      host_prev_rd = hp.s.disk_read;
      host_prev_wr = hp.s.disk_write;
      host_prev_us = now;
      browser_rss += hp.s.rss;
      browser_priv += hp.s.priv;
      browser_shared += hp.s.shared;
      char line[512];
      snprintf(line, sizeof(line),
               "[telemetry] proc host pid=%llu rss=%s priv=%s shared=%s cpu=%.2fs (%.1f%%) disk=r:%s w:%s",
               (unsigned long long)hp.s.pid,
               fmt_bytes(hp.s.rss).c_str(), fmt_bytes(hp.s.priv).c_str(),
               fmt_bytes(hp.s.shared).c_str(),
               (double)hp.cpu_delta_ns / 1e9, hp.cpu_pct,
               fmt_bytes(hp.read_delta).c_str(), fmt_bytes(hp.write_delta).c_str());
      fprintf(stderr, "%s\n", line);
    } else {
      fprintf(stderr, "[telemetry] proc host sample unavailable\n");
    }
  }

  for (size_t i = 0; i < tabs.size(); i++) {
    square_instance* inst = tabs[i];
    if (!inst || inst->dead.load()) continue;
    live_tabs++;
    ProcSample ps = sample_process(false, inst);
    ProcRates pr;
    pr.s = ps;
    square_instance::Telemetry st;
    int state = SQ_STATE_IDLE;
    std::string url;
    bool have = false;
    {
      std::lock_guard<std::mutex> lk(inst->mtx);
      if (ps.ok) {
        if (inst->proc_sample_valid && now > inst->proc_prev_us) {
          uint64_t dt = now - inst->proc_prev_us;
          pr.cpu_delta_ns = ps.cpu_ns >= inst->proc_prev_cpu_ns ? ps.cpu_ns - inst->proc_prev_cpu_ns : 0;
          pr.cpu_pct = (double)pr.cpu_delta_ns / ((double)dt * 1000.0) * 100.0;
          pr.read_delta = ps.disk_read >= inst->proc_prev_rd ? ps.disk_read - inst->proc_prev_rd : 0;
          pr.write_delta = ps.disk_write >= inst->proc_prev_wr ? ps.disk_write - inst->proc_prev_wr : 0;
        }
        inst->proc_sample_valid = true;
        inst->proc_prev_cpu_ns = ps.cpu_ns;
        inst->proc_prev_rd = ps.disk_read;
        inst->proc_prev_wr = ps.disk_write;
        inst->proc_prev_us = now;
      }
      have = inst->stats.have;
      st = inst->stats;
      state = inst->state;
      url = inst->url;
      if (have) {
        inst->stats.worst_frame_us = 0;
        inst->stats.base_frames = st.frames;
        inst->stats.base_frame_us = st.frame_us;
        inst->stats.base_layout_us = st.layout_us;
        inst->stats.base_paint_us = st.paint_us;
        inst->stats.base_js_us = st.js_us;
        inst->stats.base_html_parse_us = st.html_parse_us;
        inst->stats.base_css_parse_us = st.css_parse_us;
        inst->stats.base_html_bytes = st.html_bytes;
        inst->stats.base_css_bytes = st.css_bytes;
      }
    }
    if (ps.ok) {
      browser_rss += ps.rss;
      browser_priv += ps.priv;
      browser_shared += ps.shared;
      char line[512];
      snprintf(line, sizeof(line),
               "[telemetry] proc tab%zu pid=%llu rss=%s priv=%s shared=%s cpu=%.2fs (%.1f%%) disk=r:%s w:%s",
               i + 1, (unsigned long long)ps.pid,
               fmt_bytes(ps.rss).c_str(), fmt_bytes(ps.priv).c_str(),
               fmt_bytes(ps.shared).c_str(),
               (double)pr.cpu_delta_ns / 1e9, pr.cpu_pct,
               fmt_bytes(pr.read_delta).c_str(), fmt_bytes(pr.write_delta).c_str());
      fprintf(stderr, "%s\n", line);
    }
    if (!have) {
      char line[256];
      snprintf(line, sizeof(line), "[telemetry] tab%zu state=%d (no engine stats yet)", i + 1, state);
      fprintf(stderr, "%s\n", line);
      continue;
    }
    uint64_t dframes = st.frames >= st.base_frames ? st.frames - st.base_frames : st.frames;
    uint64_t dframe_us = st.frame_us >= st.base_frame_us ? st.frame_us - st.base_frame_us : st.frame_us;
    double fps = wall_s > 0 ? (double)dframes / wall_s : 0.0;
    double frame_avg_ms = dframes > 0 ? (double)dframe_us / (double)dframes / 1000.0 : 0.0;
    double frame_worst_ms = (double)st.worst_frame_us / 1000.0;
    auto delta_us = [](uint64_t cur, uint64_t base) -> uint64_t { return cur >= base ? cur - base : cur; };
    auto delta_ms = [&](uint64_t cur, uint64_t base) { return (double)delta_us(cur, base) / 1000.0; };
    double layout_ms = delta_ms(st.layout_us, st.base_layout_us);
    double paint_ms = delta_ms(st.paint_us, st.base_paint_us);
    double js_ms = delta_ms(st.js_us, st.base_js_us);
    double html_ms = delta_ms(st.html_parse_us, st.base_html_parse_us);
    double css_ms = delta_ms(st.css_parse_us, st.base_css_parse_us);
    uint64_t dhtml_bytes = delta_us(st.html_bytes, st.base_html_bytes);
    uint64_t dcss_bytes = delta_us(st.css_bytes, st.base_css_bytes);
    char line[1536];
    snprintf(line, sizeof(line),
             "[telemetry] tab%zu state=%d fps=%.1f frames=%llu frame_avg=%.2fms frame_worst=%.2fms "
             "layout=%.2fms paint=%.2fms js=%.2fms html=%.2fms css=%.2fms html_bytes=%s css_bytes=%s "
             "dom_nodes=%d dom_elements=%d nav=%llu milestones_ms: doc=%s parsed=%s styles=%s "
             "first_paint=%s dcl=%s load=%s ready=%s url=%s",
             i + 1, state, fps, (unsigned long long)dframes, frame_avg_ms, frame_worst_ms,
             layout_ms, paint_ms, js_ms, html_ms, css_ms,
             fmt_bytes(dhtml_bytes).c_str(), fmt_bytes(dcss_bytes).c_str(),
             st.dom_nodes, st.dom_elements, (unsigned long long)st.nav_gen,
             fmt_ms(st.doc_loaded_us).c_str(), fmt_ms(st.parsed_us).c_str(),
             fmt_ms(st.styles_us).c_str(), fmt_ms(st.first_paint_us).c_str(),
             fmt_ms(st.dcl_us).c_str(), fmt_ms(st.load_us).c_str(), fmt_ms(st.ready_us).c_str(),
             sanitize_one_line(url, 120).c_str());
    fprintf(stderr, "%s\n", line);
  }

  {
    char line[512];
    snprintf(line, sizeof(line),
             "[telemetry] window=%.1fs tabs=%zu live=%d browser_memory rss=%s priv=%s shared=%s",
             wall_s, tabs.size(), live_tabs,
             fmt_bytes(browser_rss).c_str(), fmt_bytes(browser_priv).c_str(),
             fmt_bytes(browser_shared).c_str());
    fprintf(stderr, "%s\n", line);
  }
  fprintf(stderr, "[telemetry] gpu: N/A (software CPU renderer)\n");
  fflush(stderr);
}

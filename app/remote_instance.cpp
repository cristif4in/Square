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
  int vw = 1280, vh = 800;
  std::string ua;
  std::unordered_map<std::string, std::string> settings;
  square_log_fn log_fn = nullptr;
  void* log_ud = nullptr;
  square_state_fn state_fn = nullptr;
  void* state_ud = nullptr;
  int state = SQ_STATE_IDLE;
  std::string title, url;
  int page_w = 0, page_h = 0, scroll = 0, threads = 1;
  std::vector<uint8_t> frame;
  int frame_w = 0, frame_h = 0;
  /* synchronous request/response */
  std::mutex write_mtx;
  std::mutex sync_mtx;
  std::mutex call_mtx; /* serializes whole call_sync round trips */
  std::condition_variable sync_cv;
  uint32_t next_seq = 1, pending_seq = 0;
  bool has_result = false;
  int result_val = 0;
};

/* Dummy seqs for async query replies (cursor/scrollbar): never used as
 * real call_sync seqs (those start at 1 and skip 0 on wrap). */
static const uint32_t kSeqCursor = 0xFFFFFFF0u;
static const uint32_t kSeqScrollbarHit = 0xFFFFFFF1u;
static const uint32_t kSeqScrollbarDrag = 0xFFFFFFF2u;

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

static void mark_dead(square_instance* inst, const char* why) {
  if (!inst) return;
  if (inst->dead.exchange(true)) return;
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
    char buf[512];
    snprintf(buf, sizeof(buf), "tab (%d) process died; reload to recover. (%s)", tab_no, why);
    host_log(inst, buf);
  }
  if (cb && !inst->destroying.load()) cb(ud, SQ_STATE_ERROR, 0.0f, why);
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
    if (len > 256u * 1024 * 1024) break;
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
            stride >= w * 4 && r.bytes((size_t)stride * (size_t)h, bytes)) {
          std::lock_guard<std::mutex> lk(inst->mtx);
          inst->frame.assign(bytes, bytes + (size_t)stride * (size_t)h);
          inst->frame_w = w;
          inst->frame_h = h;
        }
        break;
      }
      case MSG_META: {
        int32_t state = 0, pw = 0, ph = 0, scroll = 0, threads = 1;
        std::string title, url;
        if (r.i32(state) && r.i32(pw) && r.i32(ph) && r.i32(scroll) && r.i32(threads) &&
            r.str(title) && r.str(url)) {
          std::lock_guard<std::mutex> lk(inst->mtx);
          inst->state = state;
          inst->page_w = pw; inst->page_h = ph;
          inst->scroll = scroll; inst->threads = threads;
          inst->title = title; inst->url = url;
        }
        break;
      }
      case MSG_STATE: {
        int32_t state = 0;
        float progress = 0;
        std::string info;
        square_state_fn cb = nullptr;
        void* ud = nullptr;
        if (r.i32(state) && r.f32(progress) && r.str(info)) {
          std::lock_guard<std::mutex> lk(inst->mtx);
          inst->state = state;
          cb = inst->state_fn;
          ud = inst->state_ud;
        }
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
      case MSG_RESULT: {
        uint32_t seq = 0;
        int32_t v = 0;
        if (r.u32(seq) && r.i32(v)) {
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
  inst->reader = std::thread(reader_loop, inst);
  /* replay host-side state onto the fresh process */
  {
    std::string pl;
    int vw, vh;
    std::string ua;
    std::unordered_map<std::string, std::string> settings;
    {
      std::lock_guard<std::mutex> lk(inst->mtx);
      vw = inst->vw; vh = inst->vh; ua = inst->ua; settings = inst->settings;
    }
    put_i32(pl, vw); put_i32(pl, vh);
    send_cmd(inst, CMD_VIEWPORT, pl);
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
  std::lock_guard<std::mutex> lk(inst->mtx);
  if (out_w) *out_w = inst->vw;
  if (out_h) *out_h = inst->vh;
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

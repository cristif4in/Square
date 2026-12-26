#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

// The Square Browser App.

#define SQUARE_REMOTE_BROWSER 1 /*see square.h */
#include <square.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <chrono>
#include <ctime>
#include <mutex>

#ifdef _WIN32
#  include <io.h>
#  include <fcntl.h>
#else
#  include <unistd.h>
#endif

typedef void (*square_log_fn_t)(void*, int, const char*);

namespace {

FILE* g_log_file = nullptr;
std::mutex g_log_mtx;
std::thread g_log_thread;
bool g_log_started = false;
size_t g_log_bytes = 0;
bool g_log_full = false;
static const size_t kLogMaxBytes = 10u * 1024u * 1024u;

#ifdef _WIN32
HANDLE g_con_out = INVALID_HANDLE_VALUE;
HANDLE g_pipe_read = INVALID_HANDLE_VALUE;
int g_pipe_write_fd = -1;
#else
int g_con_out = -1;
int g_pipe_read = -1;
#endif

static std::string exe_dir() {
#ifdef _WIN32
  wchar_t buf[MAX_PATH];
  DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return std::string();
  std::wstring w(buf, n);
  size_t slash = w.find_last_of(L"\\/");
  if (slash == std::wstring::npos) return std::string();
  w.resize(slash);
  int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(),
                                nullptr, 0, nullptr, nullptr);
  if (len <= 0) return std::string();
  std::string out((size_t)len, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(),
                      &out[0], len, nullptr, nullptr);
  return out;
#else
  char buf[4096];
  ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n <= 0) return std::string();
  buf[n] = '\0';
  std::string p(buf);
  size_t slash = p.find_last_of('/');
  if (slash == std::string::npos) return std::string();
  return p.substr(0, slash);
#endif
}

static void log_emit(const char* line, size_t len) {
  std::time_t t = std::time(nullptr);
  std::tm tmv{};
  if (std::tm* tp = std::localtime(&t)) tmv = *tp;
  long ms = (long)(std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count() % 1000);
  char ts[64];
  int tl = snprintf(ts, sizeof(ts), "[%04d-%02d-%02d %02d:%02d:%02d.%03ld] ",
                    tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                    tmv.tm_hour, tmv.tm_min, tmv.tm_sec, ms);

  std::lock_guard<std::mutex> lk(g_log_mtx);
  if (g_log_file && !g_log_full) {
#ifdef _WIN32
    size_t nl = 2;
#else
    size_t nl = 1;
#endif
    size_t need = (size_t)tl + len + nl;
    if (g_log_bytes + need > kLogMaxBytes) {
      g_log_full = true;
    } else {
      fwrite(ts, 1, (size_t)tl, g_log_file);
      fwrite(line, 1, len, g_log_file);
#ifdef _WIN32
      fwrite("\r\n", 1, 2, g_log_file);
      g_log_bytes += (size_t)tl + len + 2;
#else
      fputc('\n', g_log_file);
      g_log_bytes += (size_t)tl + len + 1;
#endif
      fflush(g_log_file);
    }
  }
#ifdef _WIN32
  if (g_con_out != INVALID_HANDLE_VALUE) {
    DWORD w;
    WriteFile(g_con_out, line, (DWORD)len, &w, nullptr);
    WriteFile(g_con_out, "\r\n", 2, &w, nullptr);
  }
#else
  if (g_con_out >= 0) {
    if (len) { ssize_t w = write(g_con_out, line, len); (void)w; }
    ssize_t w = write(g_con_out, "\n", 1); (void)w;
  }
#endif
}

static void log_reader() {
  char chunk[4096];
  std::string line;
  for (;;) {
#ifdef _WIN32
    DWORD got = 0;
    if (!ReadFile(g_pipe_read, chunk, sizeof(chunk), &got, nullptr) || got == 0) break;
    int n = (int)got;
#else
    ssize_t got = read(g_pipe_read, chunk, sizeof(chunk));
    if (got <= 0) break;
    int n = (int)got;
#endif
    for (int i = 0; i < n; i++) {
      char c = chunk[i];
      if (c == '\n') {
        log_emit(line.data(), line.size());
        line.clear();
      } else if (c != '\r') {
        line.push_back(c);
        if (line.size() >= 65536) { log_emit(line.data(), line.size()); line.clear(); }
      }
    }
  }
  if (!line.empty()) log_emit(line.data(), line.size());
}

static void log_init() {
  if (g_log_started) return;

  std::string dir = exe_dir();
#ifdef _WIN32
  std::string path = dir.empty() ? std::string("logs.txt") : dir + "\\logs.txt";
#else
  std::string path = dir.empty() ? std::string("logs.txt") : dir + "/logs.txt";
#endif

  g_log_file = fopen(path.c_str(), "wb");
  if (!g_log_file && dir != "") {
    path = "logs.txt";
    g_log_file = fopen(path.c_str(), "wb");
  }
  g_log_bytes = 0;
  g_log_full = false;
#ifdef _WIN32
  HANDLE hcon = GetStdHandle(STD_OUTPUT_HANDLE);
  g_con_out = INVALID_HANDLE_VALUE;
  if (hcon && hcon != INVALID_HANDLE_VALUE) {
    if (!DuplicateHandle(GetCurrentProcess(), hcon, GetCurrentProcess(), &g_con_out,
                         0, FALSE, DUPLICATE_SAME_ACCESS))
      g_con_out = INVALID_HANDLE_VALUE;
  }
  if (g_con_out == INVALID_HANDLE_VALUE)
    g_con_out = CreateFileW(L"CONOUT$", GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_EXISTING, 0, nullptr);

  HANDLE rd = INVALID_HANDLE_VALUE, wr = INVALID_HANDLE_VALUE;
  SECURITY_ATTRIBUTES sa;
  sa.nLength = sizeof(sa);
  sa.lpSecurityDescriptor = nullptr;
  sa.bInheritHandle = TRUE;
  if (!CreatePipe(&rd, &wr, &sa, 0)) {
    if (g_log_file) { fclose(g_log_file); g_log_file = nullptr; }
    return;
  }
  SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
  g_pipe_read = rd;

  int fd = _open_osfhandle((intptr_t)wr, _O_WRONLY | _O_TEXT);
  if (fd < 0) {
    CloseHandle(rd);
    CloseHandle(wr);
    g_pipe_read = INVALID_HANDLE_VALUE;
    if (g_log_file) { fclose(g_log_file); g_log_file = nullptr; }
    return;
  }
  _dup2(fd, _fileno(stdout));
  _dup2(fd, _fileno(stderr));
  g_pipe_write_fd = fd;
  SetStdHandle(STD_OUTPUT_HANDLE, wr);
  SetStdHandle(STD_ERROR_HANDLE, wr);
#else
  g_con_out = dup(1);

  int fds[2];
  if (pipe(fds) != 0) {
    if (g_log_file) { fclose(g_log_file); g_log_file = nullptr; }
    return;
  }
  g_pipe_read = fds[0];
  dup2(fds[1], 1);
  dup2(fds[1], 2);
  close(fds[1]);
#endif

  g_log_started = true;
  setvbuf(stdout, nullptr, _IONBF, 0);
  setvbuf(stderr, nullptr, _IONBF, 0);
  g_log_thread = std::thread(log_reader);
}

static void log_shutdown() {
  if (!g_log_started) return;
  fflush(stdout);
  fflush(stderr);
  fclose(stdout);
  fclose(stderr);
#ifdef _WIN32
  if (g_pipe_write_fd >= 0) {
    _close(g_pipe_write_fd);
    g_pipe_write_fd = -1;
  }
#endif
  if (g_log_thread.joinable()) g_log_thread.join();
  if (g_log_file) { fclose(g_log_file); g_log_file = nullptr; }
#ifdef _WIN32
  if (g_con_out != INVALID_HANDLE_VALUE) {
    CloseHandle(g_con_out);
    g_con_out = INVALID_HANDLE_VALUE;
  }
#endif
  g_log_started = false;
}

} /* namespace */


#ifdef __linux__
int run_x11(square_instance* inst, const std::string& url, int vw, int vh);
#endif
#ifdef _WIN32
int run_win32(square_instance* inst, const std::string& url, int vw, int vh);

static int run_benchmark_tool() {
  std::string dir = exe_dir();
  std::string tool = dir + "\\benchmarkTool.exe";
  std::string cmd = "\"" + tool + "\" --benchmark";
  STARTUPINFOA si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
  si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
  si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
  PROCESS_INFORMATION pi{};
  if (!CreateProcessA(tool.c_str(), &cmd[0], nullptr, nullptr, TRUE, 0,
                      nullptr, dir.c_str(), &si, &pi)) {
    fprintf(stderr, "Could not launch benchmarkTool.exe (error %lu)\n",
            (unsigned long)GetLastError());
    return 2;
  }
  CloseHandle(pi.hThread);
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hProcess);
  return (int)code;
}
#endif

static bool g_debug = false; /* --debug: include DEBUG-level engine logs + verbose tracing */

static void log_cb(void*, int level, const char* msg) {
  if (level == SQ_LOG_DEBUG && !g_debug) return;
  fprintf(stderr, "[square] %s\n", msg);
}

static std::string g_last_title;
static void state_cb(void* win, int state, float progress, const char* info) {
  (void)progress;
  (void)info;
#ifdef _WIN32
  HWND hwnd = (HWND)win;
  if (state == SQ_STATE_READY || state == SQ_STATE_ERROR) {
    const char* title = square_get_title((square_instance*)GetWindowLongPtr(hwnd, GWLP_USERDATA));
    static wchar_t wtitle[512];
    const char* t = title && *title ? title : "Square";
    char buf[512];
    snprintf(buf, sizeof(buf), "%s — Square", t);
    MultiByteToWideChar(CP_UTF8, 0, buf, -1, wtitle, 512);
    SetWindowTextW(hwnd, wtitle);
  }
  InvalidateRect(hwnd, nullptr, FALSE);
#else
  (void)win;
  (void)state;
#endif
}

static bool is_url(const std::string& s) {
  /* "://" only counts at the start, as "<scheme>://": a query such as
   * "example.com/?u=https://x" must not be mistaken for a stupid schemed URL. */
  bool hier = false;
  if (!s.empty() && ((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z'))) {
    for (size_t i = 1; i < s.size(); i++) {
      char c = s[i];
      if (c == ':') {
        hier = (i + 2 < s.size() && s[i + 1] == '/' && s[i + 2] == '/');
        break;
      }
      if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.'))
        break;
    }
  }
  return hier || s.rfind("data:", 0) == 0 || s.rfind("about:", 0) == 0 ||
         s.rfind("browser:", 0) == 0;
}

static bool is_http_url(const std::string& s) {
  return s.rfind("http://", 0) == 0 || s.rfind("https://", 0) == 0;
}

static void set_renderer_mode(const char* mode) {
#ifdef _WIN32
  std::string value = std::string("SQRL_RENDERER=") + mode;
  _putenv(value.c_str());
#else
  std::string value = mode;
  setenv("SQRL_RENDERER", value.c_str(), 1);
#endif
}

/* horse man headless */
int run_headless(square_instance* inst, const std::string& url, int vw, int vh,
                        const std::string& out, int full_page) {
  square_set_viewport(inst, vw, vh);
  printf("Square headless: %s -> %s (%dx%d)\n", url.c_str(), out.c_str(), vw, vh);
  square_load_url(inst, url.c_str());
  square_wait_state(inst, SQ_STATE_READY, 45000);
  int st = square_get_state(inst);
  if (st == SQ_STATE_ERROR) {
    fprintf(stderr, "load error\n");
    return 2;
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(1500));
  if (square_save_png(inst, out.c_str(), full_page)) {
    int pw, ph;
    square_get_page_size(inst, &pw, &ph);
    printf("Saved: %s (%dx%d)\n", out.c_str(), vw, full_page ? ph : vh);
    return 0;
  }
  fprintf(stderr, "png save failed bih\n");
  return 3;
}

/* main */
int main(int argc, char** argv) {
#ifdef _WIN32
  for (int i = 1; i < argc; ++i)
    if (strcmp(argv[i], "--benchmark") == 0) return run_benchmark_tool();
#endif
  log_init();
  std::string url = "https://example.com/";
  int vw = 1280, vh = 800;
  bool headless = false;
  std::string out = "square_page.png";
  int full_page = 0;

  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    if (a == "--width" && i + 1 < argc) vw = atoi(argv[++i]);
    else if (a == "--height" && i + 1 < argc) vh = atoi(argv[++i]);
    else if (a == "--headless") {
      headless = true;
      if (i + 1 < argc && argv[i + 1][0] != '-') out = argv[++i];
    } else if (a == "--out" && i + 1 < argc) out = argv[++i];
    else if (a == "--full-page") full_page = 1;
    else if (a == "--debug") g_debug = true;
    else if (a == "--software" || a == "--cpu") {
      /* Force the CPU software renderer for headless */
      set_renderer_mode("cpu");
    } else if (a == "--dx11" || a == "--d3d11") {
      set_renderer_mode("dx11");
    } else if (a == "--opengl" || a == "--gl") {
      set_renderer_mode("opengl31");
    } else if (a == "--gpu") {
      set_renderer_mode("gpu");
    } else if (a.rfind("--renderer=", 0) == 0) {
      set_renderer_mode(a.c_str() + 11);
    } else if (is_http_url(a)) {
      url = a;
    } else if (!a.empty() && a[0] != '-') {
      /* Unknown options are ignored so flag order is harmless. */
      FILE* f = fopen(a.c_str(), "rb");
      if (f) { fclose(f); url = a; }
    }
  }
  if (g_debug) {
    /* Propagate to the remote shim (Same process) and tab children (env is
     * inherited across spawn) */
#ifdef _WIN32
    _putenv("SQUARE_DEBUG=1");
#else
    setenv("SQUARE_DEBUG", "1", 1);
#endif
  }
  /* local file → file:// */
  if (!is_url(url)) {
    FILE* f = fopen(url.c_str(), "rb");
    if (f) {
      fclose(f);
#ifdef _WIN32
      char full[_MAX_PATH];
      _fullpath(full, url.c_str(), _MAX_PATH);
      url = std::string("file://") + full;
#else
      char* full = realpath(url.c_str(), nullptr);
      if (full) {
        url = std::string("file://") + full;
        free(full);
      }
#endif
    } else {
      if (url.rfind("localhost", 0) == 0 || url.rfind("127.", 0) == 0 || url.rfind("::1", 0) == 0)
        url = "http://" + url;
      else
        url = "https://" + url;
    }
  }

  square_instance* inst = square_create();
  square_set_log_callback(inst, log_cb, nullptr);
  printf("Engine in-threads: %d\n", square_get_thread_count(inst));

#ifdef _WIN32
  if (!headless) {
    int rc = run_win32(inst, url, vw, vh);
    square_destroy(inst);
    log_shutdown();
    return rc;
  }
#elif defined(__linux__)
  if (!headless && getenv("DISPLAY")) {
    int rc = run_x11(inst, url, vw, vh);
    square_destroy(inst);
    log_shutdown();
    return rc;
  }
#endif
  int rc = run_headless(inst, url, vw, vh, out, full_page);
  square_destroy(inst);
  log_shutdown();
  return rc;
}

/* dont steal keep log_cb pls */
square_log_fn_t square_browser_log_cb() { return log_cb; }

/* Engine instance, load pipeline, threading, QuickJS + DOM/Web API, event loop, painting orchestration */
#include "square_platform_internal.h"
#include "square_layout_internal.h"
#include "assets/browser_settings_html.h"
#include "assets/err_connection_timed_out_html.h"
#include "assets/err_connection_timed_out_png.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cctype>
#include <cstdarg>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <unordered_set>
#include <sys/stat.h>
#ifndef _WIN32
#include <dirent.h>
#include <unistd.h>
#endif

namespace sqrl {

std::string plat_lc(std::string s) {
  for (auto& c : s) c = (char)tolower((unsigned char)c);
  return s;
}

std::mutex g_log_mtx;
square_log_fn g_log_fn = nullptr;
void* g_log_ud = nullptr;

void engine_log(int level, const char* fmt, ...) {
  if (level == SQ_LOG_DEBUG) {
    static const bool dbg = []() {
      const char* e = getenv("SQUARE_DEBUG");
      return e && *e && !(e[0] == '0' && e[1] == '\0');
    }();
    if (!dbg) return;
  }
  char buf[2048];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  std::lock_guard<std::mutex> lk(g_log_mtx);
  if (g_log_fn) g_log_fn(g_log_ud, level, buf);
}

double now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

PerfCounters g_perf;

bool perf_debug_enabled() {
  static const bool on = []() {
    const char* e = getenv("SQUARE_DEBUG");
    return e && *e && !(e[0] == '0' && e[1] == '\0');
  }();
  return on;
}

uint64_t perf_now_us() {
  return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void perf_note_nav_start() {
  if (!perf_debug_enabled()) return;
  g_perf.nav_gen.fetch_add(1, std::memory_order_relaxed);
  g_perf.nav_start_us.store(perf_now_us(), std::memory_order_relaxed);
  g_perf.doc_loaded_us.store(0, std::memory_order_relaxed);
  g_perf.parsed_us.store(0, std::memory_order_relaxed);
  g_perf.styles_us.store(0, std::memory_order_relaxed);
  g_perf.first_paint_us.store(0, std::memory_order_relaxed);
  g_perf.dcl_us.store(0, std::memory_order_relaxed);
  g_perf.load_us.store(0, std::memory_order_relaxed);
  g_perf.ready_us.store(0, std::memory_order_relaxed);
}

void perf_milestone(std::atomic<uint64_t>& dst) {
  if (!perf_debug_enabled()) return;
  uint64_t zero = 0;
  dst.compare_exchange_strong(zero, perf_now_us(), std::memory_order_relaxed);
}

/* Network/subresource pool: image-heavy pages need many concurrent fetches,
 * so scale above the core count instead of capping at one worker/core. */
int default_fetch_threads() {
  if (const char* e = getenv("SQRL_FETCH_THREADS")) {
    long v = atol(e);
    if (v > 0) return (int)std::min<long>(v, 128);
  }
  long hw = (long)std::thread::hardware_concurrency();
  if (hw <= 0) hw = 4;
  long n = hw * 2;
  if (n < 8) n = 8;
  if (n > 64) n = 64;
  return (int)n;
}

/* Separate decode pool: CPU-heavy image decoding must not occupy fetch
 * workers or delay subresources the page thread waits on. */
int default_decode_threads() {
  if (const char* e = getenv("SQRL_IMAGE_THREADS")) {
    long v = atol(e);
    if (v > 0) return (int)std::min<long>(v, 16);
  }
  long hw = (long)std::thread::hardware_concurrency();
  if (hw <= 0) hw = 2;
  long n = hw / 2;
  if (n < 2) n = 2;
  if (n > 4) n = 4;
  return (int)n;
}

/* per-resource network logging only while debugging */
static const bool g_net_dbg = getenv("SQRL_DBG_NET") != nullptr;

static bool read_file_bytes(const std::string& path, std::vector<uint8_t>* out) {
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return false;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  out->resize(n);
  size_t rd = fread(out->data(), 1, n, f);
  fclose(f);
  return rd == (size_t)n;
}

static const int64_t kCacheMaxAgeSec = 2 * 24 * 3600;

static std::string cache_dir() {
  const char* env = getenv("SQRL_CACHE");
  return (env && *env) ? std::string(env) : std::string("square_cache");
}

static void cache_mkdir(const std::string& dir) {
#ifdef _WIN32
  CreateDirectoryA(dir.c_str(), nullptr);
#else
  mkdir(dir.c_str(), 0755);
#endif
}

static void cache_remove(const std::string& path) {
#ifdef _WIN32
  DeleteFileA(path.c_str());
#else
  unlink(path.c_str());
#endif
}

static uint64_t cache_hash(const std::string& url) {
  uint64_t h = 1469598103934665603ull;
  for (char c : url) { h ^= (uint8_t)c; h *= 1099511628211ull; }
  return h;
}

static std::string cache_path(const std::string& dir, const std::string& url) {
  char path[512];
  snprintf(path, sizeof(path), "%s/%016llx.cache", dir.c_str(), (unsigned long long)cache_hash(url));
  return path;
}

static bool looks_like_image(const std::vector<uint8_t>& b) {
  if (b.size() < 8) return false;
  static const uint8_t png[8] = {137, 'P', 'N', 'G', 13, 10, 26, 10};
  if (!memcmp(b.data(), png, 8)) return true;
  if (b[0] == 0xFF && b[1] == 0xD8) return true;
  if (b.size() >= 6 && (!memcmp(b.data(), "GIF87a", 6) || !memcmp(b.data(), "GIF89a", 6))) return true;
  if (b.size() >= 12 && !memcmp(b.data() + 8, "WEBP", 4)) return true;
  if (b.size() >= 5 && (!memcmp(b.data(), "<svg", 4) || !memcmp(b.data(), "<?xml", 5))) return true;
  return false;
}

static bool parse_cache_header(const std::string& head, int64_t* ts_out) {
  if (head.rfind("SQRL1 ", 0) != 0 && head.rfind("SQRL2 ", 0) != 0) return false;
  size_t e = head.find('\n');
  if (e == std::string::npos || e < 7) return false;
  *ts_out = (int64_t)atoll(head.substr(6, e - 6).c_str());
  return *ts_out > 0;
}

static bool cache_entry_expired(int64_t ts) {
  return (int64_t)time(nullptr) - ts > kCacheMaxAgeSec;
}

static bool cache_is_expired_file(const std::string& path) {
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return false;
  char head[64] = {0};
  size_t n = fread(head, 1, sizeof(head) - 1, f);
  fclose(f);
  int64_t ts = 0;
  std::string hs(head, n);
  return !parse_cache_header(hs, &ts) || cache_entry_expired(ts);
}

static void cache_enforce_size_cap(const std::string& dir) {
  struct Ent {
    std::string path;
    int64_t ts, size;
  };
  std::vector<Ent> ents;
  int64_t total = 0;
#ifdef _WIN32
  std::string pat = dir + "\\*.cache";
  WIN32_FIND_DATAA fd;
  HANDLE h = FindFirstFileA(pat.c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return;
  do {
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
    std::string path = dir + "\\" + fd.cFileName;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) continue;
    char head[64] = {0};
    size_t n = fread(head, 1, sizeof(head) - 1, f);
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fclose(f);
    int64_t ts = 0;
    std::string hs(head, n);
    if (parse_cache_header(hs, &ts)) {
      ents.push_back({path, ts, sz});
      total += sz;
    } else {
      cache_remove(path);
    }
  } while (FindNextFileA(h, &fd));
  FindClose(h);
#else
  DIR* d = opendir(dir.c_str());
  if (!d) return;
  struct dirent* e;
  while ((e = readdir(d))) {
    std::string name = e->d_name;
    if (name.size() < 6 || name.compare(name.size() - 6, 6, ".cache") != 0) continue;
    std::string path = dir + "/" + name;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) continue;
    char head[64] = {0};
    size_t n = fread(head, 1, sizeof(head) - 1, f);
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fclose(f);
    int64_t ts = 0;
    std::string hs(head, n);
    if (parse_cache_header(hs, &ts)) {
      ents.push_back({path, ts, sz});
      total += sz;
    } else {
      cache_remove(path);
    }
  }
  closedir(d);
#endif
  const int64_t kCacheCapBytes = 256ll * 1024 * 1024;
  if (total <= kCacheCapBytes) return;
  std::sort(ents.begin(), ents.end(), [](const Ent& a, const Ent& b) { return a.ts < b.ts; });
  for (auto& en : ents) {
    if (total <= kCacheCapBytes) break;
    cache_remove(en.path);
    total -= en.size;
  }
}

static void cache_sweep(const std::string& dir) {
#ifdef _WIN32
  std::string pat = dir + "\\*.cache";
  WIN32_FIND_DATAA fd;
  HANDLE h = FindFirstFileA(pat.c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return;
  do {
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
    std::string path = dir + "\\" + fd.cFileName;
    if (cache_is_expired_file(path)) cache_remove(path);
  } while (FindNextFileA(h, &fd));
  FindClose(h);
  cache_enforce_size_cap(dir);
#else
  DIR* d = opendir(dir.c_str());
  if (!d) return;
  struct dirent* e;
  while ((e = readdir(d))) {
    std::string name = e->d_name;
    if (name.size() < 6 || name.compare(name.size() - 6, 6, ".cache") != 0) continue;
    std::string path = dir + "/" + name;
    if (cache_is_expired_file(path)) cache_remove(path);
  }
  closedir(d);
  cache_enforce_size_cap(dir);
#endif
}

struct CacheEntry {
  std::vector<uint8_t> body;
  int64_t ts = 0;
  int max_age = 0;
  std::string etag, last_mod;
};

static bool cache_lookup(const std::string& url, CacheEntry* out) {
  if (url.rfind("http", 0) != 0) return false;
  std::string path = cache_path(cache_dir(), url);
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return false;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  std::string all;
  all.resize(n > 0 ? (size_t)n : 0);
  size_t rd = n > 0 ? fread(&all[0], 1, (size_t)n, f) : 0;
  fclose(f);
  int64_t ts = 0;
  if (rd == 0 || !parse_cache_header(all, &ts) || cache_entry_expired(ts)) {
    cache_remove(path);
    return false;
  }
  size_t eol = all.find('\n');
  size_t body_at = eol + 1;
  if (eol == std::string::npos || body_at >= all.size()) {
    cache_remove(path);
    return false;
  }
  out->ts = ts;
  out->max_age = kCacheMaxAgeSec;
  out->etag.clear();
  out->last_mod.clear();
  std::string head = all.substr(6, eol - 6);
  if (!head.empty()) {
    auto unflat = [](std::string v) {
      std::string rep;
      for (char c : v) rep += (c == '\x01' ? ' ' : c);
      return rep;
    };
    size_t sp1 = head.find(' ');
    if (sp1 != std::string::npos) {
      out->max_age = atoi(head.substr(sp1 + 1).c_str());
      size_t sp2 = head.find(' ', sp1 + 1);
      if (sp2 != std::string::npos) {
        size_t sp3 = head.find(' ', sp2 + 1);
        out->etag = unflat(sp3 == std::string::npos ? head.substr(sp2 + 1)
                                                    : head.substr(sp2 + 1, sp3 - sp2 - 1));
        if (sp3 != std::string::npos) out->last_mod = unflat(head.substr(sp3 + 1));
      }
    }
  }
  out->body.assign(all.begin() + body_at, all.end());
  return true;
}

static void cache_store(const std::string& url, const std::vector<uint8_t>& body, int max_age,
                        const std::string& etag, const std::string& last_mod) {
  if (url.rfind("http", 0) != 0 || body.empty()) return;
  static bool swept = false;
  std::string dir = cache_dir();
  if (!swept) {
    swept = true;
    cache_mkdir(dir);
    cache_sweep(dir);
  }
  auto flat = [](std::string v) {
    for (auto& c : v)
      if (c == ' ' || c == '\n' || c == '\r') c = '\x01';
    return v;
  };
  std::string path = cache_path(dir, url);
  FILE* f = fopen(path.c_str(), "wb");
  if (!f) {
    cache_mkdir(dir);
    f = fopen(path.c_str(), "wb");
  }
  if (!f) return;
  fprintf(f, "SQRL2 %lld %d %s %s\n", (long long)time(nullptr), max_age, flat(etag).c_str(),
          flat(last_mod).c_str());
  fwrite(body.data(), 1, body.size(), f);
  fclose(f);
}

HttpResult fetch_sync(Instance* inst, const std::string& url) { return fetch_sync(inst, url, "document"); }
HttpResult fetch_sync(Instance* inst, std::string url, const char* dest, bool block_private_addrs,
                      const std::atomic<bool>* cancel2) {
  if ((cancel2 && cancel2->load()) || inst->cancel.load()) {
    HttpResult cancelled;
    cancelled.err = "cancelled";
    return cancelled;
  }
  /* Snapshot the document URL under its lock: fetch_sync also runs on pool
   * threads while the page thread may reassign final_url on navigation —
   * an unlocked read could copy a torn (pointer,length) pair. */
  std::string base_url;
  { std::lock_guard<std::mutex> lk(inst->mtx); base_url = inst->final_url; }
  /* Last-resort relative resolution: no caller may hand the network layer a
   * relative reference (for example a beacon path whose query happens to
   * contain "://"). A reference with a scheme (a ':' before any '/', '?'
   * or '#') is left alone; anything else resolves against the document. */
  {
    size_t colon = url.find(':');
    size_t seg = url.find_first_of("/?#");
    bool has_scheme = colon != std::string::npos && colon > 0 &&
                      (seg == std::string::npos || colon < seg);
    if (!has_scheme && !base_url.empty()) {
      std::string resolved = url_resolve(base_url, url);
      std::string sch, host, port, pq;
      if (url_split(resolved, &sch, &host, &port, &pq)) url = resolved;
    }
  }
  /* Reject control characters before they reach the request builder: a raw
   * CR/LF in the URL (from a tag attribute or a script) would inject extra
   * HTTP headers. */
  for (unsigned char ch : url) {
    if (ch < 0x20 || ch == 0x7f) {
      HttpResult bad;
      bad.err = "invalid character in URL";
      return bad;
    }
  }
  /* Resolved-IP guard for the socket layer (see tcp_connect_timeout in
   * square_net.cpp): set when the caller asks for it (JS fetch) or when a
   * non-document load issues from a public (non-file, non-private-host)
   * http(s) page. The hostname-string check below stays as a cheap early
   * reject, but names like localtest.me pass it while resolving to
   * 127.0.0.1 -- only the resolved addresses are authoritative. There is
   * deliberately no same-origin exemption: a public name can be rebound
   * to a private address between the document load and this request.
   * Top-level document navigation (dest == "document") is exempt so the
   * user can still open local/dev sites by typing them. */
  bool guard_private_addrs = block_private_addrs;
  /* Local-file and loopback rules cover every subresource load (images, CSS,
   * fonts, frames, scripts), not just fetch(): a web page must not read local
   * files or scan the user's network through a tag. */
  {
    std::string sch, host, port, pq;
    if (url_split(url, &sch, &host, &port, &pq)) {
      for (auto& c : sch) c = (char)tolower((unsigned char)c);
      bool is_doc = dest && std::string(dest) == "document";
      std::string dsch, dhost, dport, dpq;
      bool have_doc = !base_url.empty() && url_split(base_url, &dsch, &dhost, &dport, &dpq);
      for (auto& c : dsch) c = (char)tolower((unsigned char)c);
      bool doc_is_file = have_doc && dsch == "file";
      bool doc_is_private = have_doc && url_is_private_host(dhost);
      if (sch == "file" && !is_doc && !doc_is_file) {
        HttpResult bad;
        bad.err = "local file access is blocked for web pages";
        return bad;
      }
      if (!is_doc && !doc_is_file && !doc_is_private && have_doc &&
          (dsch == "http" || dsch == "https") && (sch == "http" || sch == "https")) {
        guard_private_addrs = true;
        if (url_origin(url) != url_origin(base_url) && url_is_private_host(host)) {
          HttpResult bad;
          bad.err = "request to a local address is blocked";
          return bad;
        }
      }
    }
  }
  if (url.rfind("file://", 0) == 0) {
    HttpResult r;
    std::string path = url.substr(7);
    /* drop query / fragment (file URLs can carry neither on disk) */
    size_t cut = path.find_first_of("?#");
    if (cut != std::string::npos) path = path.substr(0, cut);
    if (path.size() > 2 && path[0] == '/' && path[2] == ':') path = path.substr(1); /* /C:/ */
    /* percent-decode (%20 spaces etc.) */
    {
      std::string dec;
      dec.reserve(path.size());
      for (size_t i = 0; i < path.size(); i++) {
        if (path[i] == '%' && i + 2 < path.size() && isxdigit((unsigned char)path[i + 1]) &&
            isxdigit((unsigned char)path[i + 2])) {
          auto hx = [](char c) { return c <= '9' ? c - '0' : (c | 32) - 'a' + 10; };
          dec += (char)(hx(path[i + 1]) * 16 + hx(path[i + 2]));
          i += 2;
        } else dec += path[i];
      }
      path = dec;
    }
    std::vector<uint8_t> bytes;
    if (read_file_bytes(path, &bytes)) {
      r.ok = true;
      r.status = 200;
      r.body = std::move(bytes);
      r.final_url = url;
      return r;
    }
    /* directory URL: generate a simple HTML listing (like browsers do) */
    auto stat_is_dir = [](const std::string& p) {
#ifdef _WIN32
      struct stat st;
      if (stat(p.c_str(), &st) != 0) return false;
      return (st.st_mode & _S_IFDIR) != 0;
#else
      struct stat st;
      if (stat(p.c_str(), &st) != 0) return false;
      return S_ISDIR(st.st_mode);
#endif
    };
    auto list_dir = [&](const std::string& dirp,
                        std::vector<std::pair<std::string, bool>>* out) {
#ifdef _WIN32
      std::string pat = dirp;
      if (pat.back() != '/' && pat.back() != '\\') pat += "/";
      pat += "*";
      WIN32_FIND_DATAA fd;
      HANDLE h = FindFirstFileA(pat.c_str(), &fd);
      if (h == INVALID_HANDLE_VALUE) return false;
      do {
        std::string name = fd.cFileName;
        if (name == "." || name == "..") continue;
        out->push_back({name, (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0});
      } while (FindNextFileA(h, &fd));
      FindClose(h);
      return true;
#else
      DIR* d = opendir(dirp.c_str());
      if (!d) return false;
      struct dirent* ent;
      while ((ent = readdir(d))) {
        std::string name = ent->d_name;
        if (name == "." || name == "..") continue;
        out->push_back({name, stat_is_dir(dirp + name)});
      }
      closedir(d);
      return true;
#endif
    };
    if (!path.empty() && path.back() != '/' && path.back() != '\\') {
      if (stat_is_dir(path)) path += "/";
    }
    if (!path.empty() && (path.back() == '/' || path.back() == '\\')) {
      std::string dir = path;
      if (dir.size() == 2 && dir[1] == ':') dir += "/"; /* drive root */
      std::vector<std::pair<std::string, bool>> entries; /* name, is_dir */
      if (list_dir(dir, &entries)) {
        std::sort(entries.begin(), entries.end(), [](auto& a, auto& b) {
          if (a.second != b.second) return a.second; /* dirs first */
          return plat_lc(a.first) < plat_lc(b.first);
        });
        auto esc = [](const std::string& s) {
          std::string o;
          for (char c : s) {
            if (c == '&') o += "&amp;";
            else if (c == '<') o += "&lt;";
            else if (c == '>') o += "&gt;";
            else if (c == '"') o += "&quot;";
            else o += c;
          }
          return o;
        };
        std::string title = esc(path);
        std::string html = "<!doctype html><html><head><title>Index of " + title +
                           "</title></head><body><h1>Index of " + title + "</h1><hr><ul>";
        /* parent directory link when not the filesystem root */
        std::string p = path;
        if (p.size() > 3) {
          while (p.size() > 1 && p.back() != '/' && p.back() != '\\') p.pop_back();
          if (p.size() > 1 && p.back() == '/') p.pop_back();
          if (p.size() > 3) {
            while (p.size() > 1 && p.back() != '/' && p.back() != '\\') p.pop_back();
            std::string purl = "file:///" + p;
            html += "<li><a href=\"" + esc(purl) + "\">../</a></li>";
          }
        }
        for (auto& e : entries) {
          std::string link = e.first;
          for (auto& ch : link)
            if (ch == '"') ch = '\'';
          html += "<li><a href=\"" + esc(link) + "\">" + esc(e.first) +
                  (e.second ? "/" : "") + "</a></li>";
        }
        html += "</ul><hr></body></html>";
        r.ok = true;
        r.status = 200;
        r.body.assign(html.begin(), html.end());
        r.final_url = url;
        return r;
      }
    }
    r.err = "file not found: " + path;
    return r;
  }
  if (url.rfind("data:", 0) == 0) {
    HttpResult r;
    std::string mime;
    std::vector<uint8_t> bytes;
    if (data_url_parse(url, &mime, &bytes)) {
      r.ok = true;
      r.status = 200;
      r.body = std::move(bytes);
      r.final_url = url;
    } else r.err = "bad data url";
    return r;
  }
  std::string dest_s = dest ? dest : "document";
  bool is_doc = dest_s == "document";
  bool is_img = dest_s == "image";
  bool is_style = dest_s == "style";
  bool is_script = dest_s == "script";
  if (is_img) {
    CacheEntry ce;
    if (cache_lookup(url, &ce) && looks_like_image(ce.body)) {
      int64_t age = (int64_t)time(nullptr) - ce.ts;
      bool fresh = age <= ce.max_age;
      bool revalidatable = !ce.etag.empty() || !ce.last_mod.empty();
      auto cached_result = [&]() {
        HttpResult r;
        r.ok = true;
        r.status = 200;
        r.body = ce.body;
        r.final_url = url;
        return r;
      };
      if (!fresh && revalidatable) {
        std::vector<HttpHeader> vh;
        vh.push_back({"User-Agent", inst->ua});
        if (!ce.etag.empty()) vh.push_back({"If-None-Match", ce.etag});
        if (!ce.last_mod.empty()) vh.push_back({"If-Modified-Since", ce.last_mod});
        HttpResult rr = net_http_get(url, vh, "GET", 15000, &inst->jar, &inst->cancel,
                                     guard_private_addrs, cancel2);
        if (rr.status == 304) {
          cache_store(url, ce.body, ce.max_age, ce.etag, ce.last_mod);
          return cached_result();
        }
        if (rr.ok && rr.status == 200 && !rr.body.empty()) {
          int ma = 86400;
          std::string etag = rr.header("ETag");
          std::string lm = rr.header("Last-Modified");
          std::string cc = plat_lc(rr.header("Cache-Control"));
          size_t mp = cc.find("max-age=");
          if (mp != std::string::npos) ma = atoi(cc.c_str() + mp + 8);
          cache_store(url, rr.body, ma, etag, lm);
          rr.final_url = url;
          return rr;
        }
        return cached_result();
      }
      if (fresh) return cached_result();
    }
  }
  std::vector<HttpHeader> hdrs;
  hdrs.push_back({"User-Agent", inst->ua});
  if (is_doc) {
    hdrs.push_back({"Accept",
                    "text/html,application/xhtml+xml,application/xml;q=0.9,image/avif,image/webp,"
                    "image/png,image/svg+xml,*/*;q=0.8"});
  } else if (is_img) {
    hdrs.push_back({"Accept",
                    "image/avif,image/webp,image/apng,image/svg+xml,image/*,*/*;q=0.8"});
  } else if (is_style) {
    hdrs.push_back({"Accept", "text/css,*/*;q=0.1"});
  } else if (is_script) {
    hdrs.push_back({"Accept", "*/*"});
  } else {
    hdrs.push_back({"Accept", "*/*"});
  }
  hdrs.push_back({"Accept-Language", "en-US,en;q=0.9"});
  hdrs.push_back({"Sec-Fetch-Dest", dest_s});
  hdrs.push_back({"Sec-Fetch-Mode", is_doc ? "navigate" : "no-cors"});
  /* Sec-Fetch-Site: same-origin only when host matches the document host */
  {
    auto host_of = [](const std::string& u) -> std::string {
      std::string sch, host, port, pq;
      return url_split(u, &sch, &host, &port, &pq) ? host : std::string();
    };
    std::string uhost = host_of(url);
    std::string bhost = host_of(base_url.empty() ? url : base_url);
    hdrs.push_back({"Sec-Fetch-Site",
                    uhost.empty() || bhost.empty() ? "none" : (uhost == bhost ? "same-origin" : "cross-site")});
  }
  hdrs.push_back({"Upgrade-Insecure-Requests", "1"});

  /* fetch with retry: CDN rate-limit block pages are transient.
   * NOTE: do NOT treat "<!doctype html>" as a block signature, every real
   * HTML document starts with one and that caused 4x retries on success. */
  auto looks_blocked = [](const HttpResult& rr) {
    if (!rr.ok) return false;
    /* Permanent failures must never be retried: doing so only burns seconds
     * of sleep per resource. 429/503 are the transient statuses worth a retry. */
    if (rr.status >= 400 && rr.status != 429 && rr.status != 503) return false;
    if (rr.status == 429 || rr.status == 503) return true;
    if (rr.body.size() < 12) return false;
    std::string body(rr.body.begin(), rr.body.begin() + std::min(rr.body.size(), (size_t)4000));
    std::string blc = plat_lc(body);
    if (blc.find("cf-browser-verification") != std::string::npos ||
        blc.find("cf-chl-bypass") != std::string::npos ||
        blc.find("just a moment") != std::string::npos ||
        blc.find("you have been blocked") != std::string::npos ||
        blc.find("attention required") != std::string::npos)
      return true;
    /* "ray id" only counts when the page is tiny (real block pages are bare) */
    if (rr.body.size() < 2500 && blc.find("ray id") != std::string::npos) return true;
    return false;
  };
  if (is_doc) engine_log(1, "[fetch] GET %s", url.c_str());
  HttpResult r;
  for (int attempt = 0; attempt < 4; attempt++) {
    r = net_http_get(url, hdrs, "GET", 20000, &inst->jar, &inst->cancel,
                     guard_private_addrs, cancel2);
    if (inst->cancel || (cancel2 && cancel2->load())) return r;
    if (!looks_blocked(r)) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(600 * (attempt + 1)));
    engine_log(2, "[retry] %s (attempt %d, status %d)", url.c_str(), attempt + 1, r.status);
  }
  if (is_doc) engine_log(1, "[fetch] done status=%d ok=%d bytes=%zu err=%.100s", r.status, r.ok ? 1 : 0, r.body.size(), r.err.c_str());
  if (is_img && r.ok && r.status == 200 && !looks_blocked(r) &&
      (looks_like_image(r.body) || plat_lc(r.header("Content-Type")).find("image") != std::string::npos)) {
    std::string cc = plat_lc(r.header("Cache-Control"));
    if (cc.find("no-store") == std::string::npos) {
      int ma = 86400;
      size_t mp = cc.find("max-age=");
      if (mp != std::string::npos)
        ma = atoi(cc.c_str() + mp + 8);
      else if (cc.find("no-cache") != std::string::npos)
        ma = 0;
      cache_store(url, r.body, ma, r.header("ETag"), r.header("Last-Modified"));
    }
  }
  return r;
}
/* Single-flight async image loader. A fetch claims its URL in ImageCache
 * before being queued, so preload scanners and layout/paint lazy loads share
 * one network fetch and one decode per URL. The fetched bytes are decoded on
 * decode_pool (never on the page thread or a network worker) and image_decode
 * caches the pixels through image_add_rgba; only the finished ImageInfo is
 * published into ImageCache for later find()/paint calls to reuse. */
void install_image_fetch_hook(Instance* inst) {
  if (!inst) return;
  uint64_t image_generation = inst->images.current_generation();
  inst->images.request_fetch = [inst, image_generation](const std::string& u) {
    inst->loading.fetch_add(1);
    inst->pool.submit([inst, u, image_generation]() {
      HttpResult r;
      try {
        if (g_net_dbg) engine_log(1, "[img-fetch] GET %.70s", u.c_str());
        r = fetch_sync(inst, u, "image");
        if (g_net_dbg)
          engine_log(1, "[img-fetch] ok=%d status=%d size=%zu err=%.60s", (int)r.ok, r.status,
                     r.body.size(), r.err.c_str());
      } catch (...) {
        engine_log(2, "[img-fetch] failed with exception: %.70s", u.c_str());
        r = HttpResult();
        r.err = "image fetch exception";
      }
      if (!r.ok || r.status >= 400) {
        ImageInfo bad;
        bad.failed = true;
        bad.url = u;
        inst->images.put(u, std::move(bad), image_generation);
        inst->resources_loaded.fetch_add(1);
        inst->loading.fetch_sub(1);
        return;
      }
      std::vector<uint8_t> body = std::move(r.body);
      inst->decode_pool.submit([inst, u, image_generation, body = std::move(body)]() mutable {
        try {
          ImageInfo info;
          info.url = u;
          if (image_decode(body, &info.gfx_id, &info.w, &info.h)) {
            info.decoded = true;
            inst->images.put(u, std::move(info), image_generation);
            inst->dirty = true;
          } else {
            ImageInfo bad;
            bad.failed = true;
            bad.url = u;
            inst->images.put(u, std::move(bad), image_generation);
          }
        } catch (...) {
          engine_log(2, "[img-fetch] decode failed with exception: %.70s", u.c_str());
          ImageInfo bad;
          bad.failed = true;
          bad.url = u;
          inst->images.put(u, std::move(bad), image_generation);
        }
        inst->resources_loaded.fetch_add(1);
        inst->loading.fetch_sub(1);
      });
    });
  };
}

void request_image_fetch(Instance* inst, const std::string& raw_url) {
  if (inst) inst->images.request(raw_url);
}

/* --- favicon (site icon) ---------------------------------------------------
 * The standard way a browser gets a site's icon: <link> elements whose rel
 * contains an icon keyword (apple-touch-icon, icon, shortcut, fluid-icon),
 * resolved against the document, largest declared size first; /favicon.ico
 * at the origin is the last resort. The DOM scan runs on the page thread
 * (the document is alive there); fetches and decodes run on the worker pool
 * so the load pipeline is never blocked. The first candidate that decodes
 * wins; favicon_epoch drops results that land after a newer navigation
 * already started. Known limitation: icons a page's JS inserts long after
 * READY are not picked up (one rescan runs at the READY transition). */

/* Pull the largest PNG entry out of an .ico container. The vendored
 * stb_image has no ICO/BMP decoder, and modern .ico files almost always
 * embed PNG; BMP-only containers are skipped (the candidate is tried as-is
 * and simply fails to decode). */
static bool ico_extract_png(const std::vector<uint8_t>& body, std::vector<uint8_t>* out) {
  if (body.size() < 22 || body[0] != 0 || body[1] != 0 || body[2] != 1 || body[3] != 0)
    return false;
  int count = (int)(body[4] | ((int)body[5] << 8));
  size_t best_off = 0, best_size = 0;
  int best_area = -1;
  for (int i = 0; i < count && i < 256; i++) {
    size_t e = 6 + (size_t)i * 16;
    if (e + 16 > body.size()) break;
    /* ICONDIRENTRY: width height colorcount reserved planes bitcount
     * bytesinres imageoffset (16 bytes; 0 width/height means 256) */
    int w = body[e], h = body[e + 1];
    if (w == 0) w = 256;
    if (h == 0) h = 256;
    uint64_t size = (uint64_t)body[e + 8] | ((uint64_t)body[e + 9] << 8) |
                    ((uint64_t)body[e + 10] << 16) | ((uint64_t)body[e + 11] << 24);
    uint64_t off = (uint64_t)body[e + 12] | ((uint64_t)body[e + 13] << 8) |
                   ((uint64_t)body[e + 14] << 16) | ((uint64_t)body[e + 15] << 24);
    if (size < 8 || off + size > body.size()) continue;
    if (body[off] != 0x89 || body[off + 1] != 'P' || body[off + 2] != 'N' ||
        body[off + 3] != 'G')
      continue; /* PNG entries only */
    int area = w * h;
    if (area > best_area) { best_area = area; best_off = (size_t)off; best_size = (size_t)size; }
  }
  if (best_area < 0) return false;
  out->assign(body.begin() + (ptrdiff_t)best_off,
              body.begin() + (ptrdiff_t)(best_off + best_size));
  return true;
}

/* Largest dimension declared in a <link sizes="192x192 32x32"> attribute
 * (0 when absent or unparseable; "any" yields 0). */
static int favicon_sizes_max(const std::string& sizes) {
  int best = 0;
  size_t p = 0;
  while (p < sizes.size()) {
    size_t xs = sizes.find('x', p);
    size_t xs_u = sizes.find('X', p);
    if (xs_u != std::string::npos && (xs == std::string::npos || xs_u < xs)) xs = xs_u;
    if (xs == std::string::npos) break;
    long w = strtol(sizes.substr(p, xs - p).c_str(), nullptr, 10);
    long h = strtol(sizes.c_str() + xs + 1, nullptr, 10);
    if (w > 0 && h > 0) best = std::max(best, (int)std::max(w, h));
    p = xs + 1;
  }
  return best;
}

/* Priority of a <link rel> value: 0 apple-touch-icon, 1 icon/shortcut,
 * 2 fluid-icon/moz-icon; -1 when the rel declares no icon at all. */
static int favicon_rel_rank(const std::string& rel) {
  int rank = -1;
  size_t p = 0;
  while (p <= rel.size()) {
    size_t sp = rel.find_first_not_of(" \t\r\n\f", p);
    if (sp == std::string::npos) break;
    size_t e = rel.find_first_of(" \t\r\n\f", sp);
    if (e == std::string::npos) e = rel.size();
    std::string tok = plat_lc(rel.substr(sp, e - sp));
    p = e + 1;
    int r = -1;
    if (tok == "apple-touch-icon") r = 0;
    else if (tok == "icon" || tok == "shortcut") r = 1;
    else if (tok == "fluid-icon" || tok == "moz-icon") r = 2;
    if (r >= 0 && (rank < 0 || r < rank)) rank = r;
  }
  return rank;
}

static void favicon_try_store(Instance* inst, uint64_t epoch, std::vector<uint8_t>&& rgba,
                              int w, int h) {
  if (inst->cancel.load()) return;
  if (inst->favicon_epoch.load(std::memory_order_relaxed) != epoch) return;
  std::lock_guard<std::mutex> lk(inst->favicon_mtx);
  if (inst->favicon_epoch.load(std::memory_order_relaxed) != epoch) return;
  inst->favicon_rgba = std::move(rgba);
  inst->favicon_w = w;
  inst->favicon_h = h;
  inst->favicon_ver.fetch_add(1, std::memory_order_relaxed);
}

/* Runs on a pool thread: fetch candidates in priority order, decode the
 * first that works and publish it. fallback ("" when none) is /favicon.ico. */
static void favicon_fetch_job(Instance* inst, uint64_t epoch,
                              std::vector<std::string> cands, std::string fallback) {
  for (size_t i = 0; i <= cands.size(); i++) {
    if (inst->cancel.load()) return;
    std::string url = i < cands.size() ? cands[i] : fallback;
    if (url.empty()) continue;
    try {
      HttpResult r = fetch_sync(inst, url, "favicon");
      if (!r.ok || r.status >= 400 || r.body.empty()) continue;
      const std::vector<uint8_t>* src = &r.body;
      std::vector<uint8_t> ico;
      if (r.body.size() >= 4 && r.body[0] == 0 && r.body[1] == 0 && r.body[2] == 1 &&
          r.body[3] == 0 && ico_extract_png(r.body, &ico))
        src = &ico;
      int gfx = 0, w = 0, h = 0;
      if (!image_decode(*src, &gfx, &w, &h)) continue;
      std::vector<uint8_t> rgba;
      bool ok = image_get_pixels(gfx, &w, &h, &rgba);
      image_cache_remove(gfx); /* the favicon keeps its own copy */
      if (ok && !rgba.empty()) favicon_try_store(inst, epoch, std::move(rgba), w, h);
    } catch (...) {
      engine_log(2, "[favicon] fetch failed with exception");
    }
  }
}

/* Page thread: scan the document for icon links, then fetch in background. */
static void favicon_scan(Instance* inst, uint64_t epoch) {
  /* Snapshot the document URL once under its lock: final_url is written by
   * navigations and read here off-thread, so never touch it unlocked. */
  std::string doc_url;
  {
    std::lock_guard<std::mutex> lk(inst->mtx);
    doc_url = inst->final_url;
  }
  struct Cand { std::string url; int rank; int size; };
  std::vector<Cand> cands;
  {
    std::lock_guard<std::recursive_mutex> dlk(inst->doc_mtx);
    if (!inst->doc || !inst->doc->root) return;
    std::function<void(Node*)> walk = [&](Node* n) {
      if (n->type == N_ELEMENT && n->tag == "link") {
        const std::string* rel = n->attr("rel");
        const std::string* href = n->attr("href");
        if (rel && href && !href->empty()) {
          int rank = favicon_rel_rank(*rel);
          if (rank >= 0) {
            const std::string* sizes = n->attr("sizes");
            cands.push_back(Cand{url_resolve(doc_url, *href), rank,
                                 sizes ? favicon_sizes_max(*sizes) : 0});
          }
        }
      }
      for (Node* c : n->children) walk(c);
    };
    walk(inst->doc->root);
  }
  std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) {
    if (a.rank != b.rank) return a.rank < b.rank;
    return a.size > b.size;
  });
  if (cands.size() > 6) cands.resize(6);
  std::vector<std::string> urls;
  for (auto& c : cands) urls.push_back(c.url);
  /* /favicon.ico at the document origin as the last resort */
  std::string fallback;
  {
    std::string sch, host, port, pq;
    if (url_split(doc_url, &sch, &host, &port, &pq) &&
        (sch == "http" || sch == "https") && !host.empty()) {
      fallback = sch + "://" + host;
      if (!port.empty()) fallback += ":" + port;
      fallback += "/favicon.ico";
    }
  }
  if (urls.empty() && fallback.empty()) return;
  inst->favicon_inflight.store(true);
  inst->pool.submit([inst, epoch, urls = std::move(urls), fallback = std::move(fallback)]() {
    favicon_fetch_job(inst, epoch, urls, fallback);
    inst->favicon_inflight.store(false);
  });
}

/* Entry point: rescan=false right after the document is parsed; the event
 * loop calls it once more at the READY transition (rescan=true) so SPAs that
 * insert <link rel=icon> from JS still get an icon. */
void schedule_favicon_lookup(Instance* inst, bool rescan) {
  if (!inst) return;
  if (rescan) {
    if (inst->favicon_rescan_done || inst->favicon_inflight.load()) return;
    inst->favicon_rescan_done = true;
  }
  {
    std::lock_guard<std::mutex> lk(inst->favicon_mtx);
    if (!inst->favicon_rgba.empty()) return; /* this document already has one */
  }
  favicon_scan(inst, inst->favicon_epoch.load(std::memory_order_relaxed));
}

static std::mutex g_iframe_mtx;
static std::unordered_map<std::string, IframeData*> g_iframes;

void iframe_cache_put(const std::string& url, std::string html) {
  std::lock_guard<std::mutex> lk(g_iframe_mtx);
  IframeData* d = nullptr;
  auto it = g_iframes.find(url);
  if (it == g_iframes.end()) {
    d = new IframeData();
    g_iframes[url] = d;
  } else {
    d = it->second;
  }
  d->html = std::move(html);
  /* drop stale layout */
  if (d->root) {
    free_box_tree(d->root);
    d->root = nullptr;
  }
  if (d->doc) {
    delete d->doc;
    d->doc = nullptr;
  }
  d->frame.free_pix();
  d->frame_w = d->frame_h = 0;
}

IframeData* iframe_cache_get(const std::string& url) {
  std::lock_guard<std::mutex> lk(g_iframe_mtx);
  auto it = g_iframes.find(url);
  return it == g_iframes.end() ? nullptr : it->second;
}

/* ensure the nested document is laid out and rasterized at the box size */
Surface* iframe_render(const std::string& url, int w, int h) {
  IframeData* d = iframe_cache_get(url);
  if (!d || d->html.empty() || w < 4 || h < 4) return nullptr;
  if (!d->doc) d->doc = html_parse_document(d->html);
  if (!d->doc || !d->doc->body) return nullptr;
  if (d->frame_w == w && d->frame_h == h && d->frame.pix && d->root) return &d->frame;
  if (d->root) free_box_tree(d->root);
  d->root = nullptr;
  style_tree(d->doc, w, h);
  d->root = layout_document(d->doc, w, h, nullptr, true);
  d->frame.free_pix();
  d->frame.alloc(w, h);
  if (!d->frame.pix) return nullptr;
  paint_document(d->doc, d->root, &d->frame, nullptr, 0.f);
  d->frame_w = w;
  d->frame_h = h;
  return &d->frame;
}

void ensure_layout_surface_locked(Instance* inst, int vw, int vh) {
  if (!inst) return;
  if (vw < 1) vw = 1;
  if (vh < 1) vh = 1;
  Surface& s = inst->layout_surface;
  if (s.w != vw || s.h != vh || !s.pix) {
    s.free_pix();
    s.alloc(vw, vh);
  }
}

void composite_surfaces(const Viewport& vp, const ZoomViewport& zv, Surface& dst,
                        const Surface& src) {
  if (!src.pix || src.w <= 0 || src.h <= 0) return;
  int dw = vp.device_width_px(), dh = vp.device_height_px();
  if (dst.w != dw || dst.h != dh || !dst.pix) {
    dst.free_pix();
    dst.alloc(dw, dh);
  }
  if (!dst.pix) return;
  float pinch[6];
  zv.transform_matrix(pinch);
  float vs = vp.viewport_scale();
  bool identity_pinch = !zv.has_zoom() && std::fabs(zv.zoom_factor() - 1.0f) < 1e-5f &&
                        std::fabs(zv.offset_x()) < 1e-4f && std::fabs(zv.offset_y()) < 1e-4f;
  if (identity_pinch && std::fabs(vs - 1.0f) < 1e-5f && src.w == dw && src.h == dh) {
    for (int y = 0; y < dh; y++)
      memcpy(dst.row32(y), src.row32(y), (size_t)dw * 4u);
    return;
  }
  memset(dst.pix, 0, (size_t)dst.stride * (size_t)dst.h);
  float mat[6] = {pinch[0] * vs, pinch[1] * vs, pinch[2] * vs,
                  pinch[3] * vs, pinch[4], pinch[5]};
  gfx_blit_matrix(dst, src, mat, 0.0f, 0.0f, 1.0f, nullptr);
}

void composite_locked(Instance* inst) {
  if (!inst) return;
  composite_surfaces(inst->viewport, inst->zoom_vp, inst->latest, inst->layout_surface);
}

void recomposite_current(Instance* inst) {
  if (!inst) return;
  std::lock_guard<std::mutex> lk(inst->mtx);
  std::lock_guard<std::mutex> plk(inst->paint_mtx);
  if (!inst->layout_surface.pix) return;
  composite_locked(inst);
  inst->frame_version.fetch_add(1, std::memory_order_release);
  inst->visual_update_pending.store(true, std::memory_order_relaxed);
}

void viewport_state_snapshot(Instance* inst, ViewportState* out) {
  if (!out) return;
  *out = ViewportState{};
  if (!inst) return;
  std::lock_guard<std::mutex> lk(inst->mtx);
  const Viewport& vp = inst->viewport;
  const ZoomViewport& zv = inst->zoom_vp;
  float vs = vp.viewport_scale();
  ZoomViewport::RectF vv = zv.visual_rect_css(vs);
  out->vv_offset_left = vv.x;
  out->vv_offset_top = vv.y;
  out->vv_width = vv.w;
  out->vv_height = vv.h;
  int scroll = inst->scroll_y.load(std::memory_order_relaxed);
  out->vv_page_left = vv.x;
  out->vv_page_top = vv.y + (float)scroll;
  out->vv_scale = vp.initial_scale() * zv.zoom_factor();
  out->dpr = vp.device_pixel_ratio();
  out->vv_dpr = out->dpr * out->vv_scale;
  out->page_zoom = vp.page_zoom();
  out->hidpi = vp.hidpi_scale_factor();
  out->pinch_zoom = zv.zoom_factor();
  out->layout_w = inst->vw;
  out->layout_h = inst->vh;
  out->device_w = vp.device_width_px();
  out->device_h = vp.device_height_px();
  out->initial_scale = vp.initial_scale();
  out->user_scalable = vp.user_scalable();
}

void apply_document_viewport_meta(Instance* inst, Document* doc) {
  if (!inst) return;
  ViewportDescription desc = ViewportDescription::defaults();
  std::string content;
  bool found = false;
  if (doc && doc->root) {
    std::vector<Node*> stack{doc->root};
    while (!stack.empty() && !found) {
      Node* n = stack.back();
      stack.pop_back();
      if (!n) continue;
      if (n->type == N_ELEMENT && n->tag == "meta") {
        const std::string* name = n->attr("name");
        if (name) {
          std::string nm;
          nm.reserve(name->size());
          for (char c : *name) {
            if ((unsigned char)c <= 0x20) continue;
            nm.push_back((char)tolower((unsigned char)c));
          }
          if (nm == "viewport") {
            const std::string* c = n->attr("content");
            if (c) content = *c;
            found = true;
            break;
          }
        }
      }
      for (size_t i = n->children.size(); i-- > 0;) stack.push_back(n->children[i]);
    }
  }
  if (found) desc = ViewportDescription::parse(content);
  {
    std::lock_guard<std::mutex> lk(inst->mtx);
    std::lock_guard<std::mutex> plk(inst->paint_mtx);
    inst->viewport.set_viewport_description(desc);
    inst->zoom_vp.reset();
    inst->zoom_vp.resize_unscaled_viewport((float)inst->viewport.device_width_px(),
                                           (float)inst->viewport.device_height_px());
    inst->vw = inst->viewport.layout_width_px();
    inst->vh = inst->viewport.layout_height_px();
    inst->frame_version.fetch_add(1, std::memory_order_release);
  }
  inst->visual_update_pending.store(true, std::memory_order_relaxed);
}

static void paint_current_frame(Instance* inst, int vw, int vh) {
  if (!inst || !inst->doc) return;
  inst->page_h = inst->root_box ? (int)layout_page_height(inst->root_box) : vh;
  int scroll_max = inst->page_h - vh;
  if (scroll_max < 0) scroll_max = 0;
  if (inst->scroll_y > scroll_max) inst->scroll_y = scroll_max;
  {
    std::lock_guard<std::mutex> plk(inst->paint_mtx);
    ensure_layout_surface_locked(inst, vw, vh);
    if (!getenv("SQRL_NO_PAINT") && inst->layout_surface.pix)
      paint_document(inst->doc, inst->root_box, &inst->layout_surface, &inst->images,
                     (float)inst->scroll_y, &inst->sel);
    composite_locked(inst);
    inst->frame_version.fetch_add(1, std::memory_order_release);
  }
}

static bool relayout_dirty(Instance* inst, const std::vector<Node*>& dirty, int vw, int vh,
                           PerfFrameTimer* ft) {
  Document* doc = inst->doc;
  if (!doc || !inst->root_box) return false;
  std::vector<Node*> roots;
  for (Node* n : dirty) {
    if (!n || n->type != N_ELEMENT || !n->cs) return false;
    bool in_doc = false;
    for (Node* a = n; a; a = a->parent)
      if (a == doc->body || a == doc->html) { in_doc = true; break; }
    if (!in_doc) continue;
    bool covered = false;
    for (Node* a = n->parent; a; a = a->parent) {
      if (std::find(dirty.begin(), dirty.end(), a) != dirty.end()) { covered = true; break; }
    }
    if (!covered) roots.push_back(n);
  }
  if (roots.empty()) return true;
  for (Node* r : roots) {
    std::vector<Node*> chain;
    for (Node* a = r->parent; a && a->type == N_ELEMENT && a->cs; a = a->parent) chain.push_back(a);
    for (size_t i = chain.size(); i-- > 0;) style_node_single(doc, chain[i], vw, vh);
  }
  for (Node* r : roots) style_subtree(doc, r, vw, vh);
  for (Node* r : roots) {
    if (!r->box) return false;
    std::vector<Box*> chain;
    for (Box* bx = r->box; bx; bx = bx->parent) chain.push_back(bx);
    if (chain.empty() || chain.back() != inst->root_box) return false;
    LayoutCtx lc;
    lc.doc = doc;
    lc.vw = vw;
    lc.vh = vh;
    lc.rem = doc->root_font_size;
    lc.images = &inst->images;
    lc.root_box = inst->root_box;
    for (size_t i = 0; i < chain.size(); i++) {
      Box* bx = chain[i];
      if (!bx->node) return false;
      float ow = bx->w, oh = bx->h, ox = bx->x, oy = bx->y;
      layout_element(bx, bx->node, lc);
      if (bx->w == ow && bx->h == oh && bx->x == ox && bx->y == oy) break;
    }
  }
  paint_current_frame(inst, vw, vh);
  if (ft) ft->commit();
  return true;
}

void refresh_page(Instance* inst) {
  std::lock_guard<std::mutex> lk(inst->mtx);
  PerfFrameTimer ft;
  if (!inst->doc || !inst->doc->body) return;
  int vw = inst->vw, vh = inst->vh;
  std::vector<Node*> dirty;
  {
    std::lock_guard<std::mutex> dlk(inst->dirty_mtx);
    dirty.swap(inst->dirty_nodes);
  }
  bool force_full = inst->force_full_style.exchange(false);
  if (!dirty.empty() && !force_full && !getenv("SQRL_NO_INCR") &&
      !inst->doc->sheet.has_animations) {
    if (relayout_dirty(inst, dirty, vw, vh, &ft)) {
      inst->dirty = false;
      inst->visual_update_pending.store(true, std::memory_order_relaxed);
      /* a layout change under a still pointer can put a new element there */
      sqrl_refresh_hover(inst);
      sqrl_graveyard_sweep(inst);
      return;
    }
  }
  style_tree(inst->doc, vw, vh);
  if (getenv("SQRL_NO_LAYOUT")) { inst->dirty = false; return; }
#ifdef LAYOUT_DEBUG
  {
    int els = 0;
    std::function<void(Node*)> cnt = [&](Node* n) { if (n->type == N_ELEMENT) els++; for (auto* c : n->children) cnt(c); };
    cnt(inst->doc->body);
    Node* rootdiv = nullptr;
    std::function<void(Node*)> find = [&](Node* n) {
      if (n->type == N_ELEMENT && n->attr("id") && *n->attr("id") == "root") rootdiv = n;
      for (auto* c : n->children) find(c);
    };
    find(inst->doc->body);
    engine_log(1, "[layout] body els=%d rootdiv=%s rootdiv_kids=%zu", els,
               rootdiv ? "yes" : "no", rootdiv ? rootdiv->children.size() : 0);
    if (rootdiv && rootdiv->children.size()) {
      Node* c0 = rootdiv->children[0];
      engine_log(1, "[layout] root child0 tag=%s display=%d", c0->tag.c_str(), c0->cs ? (int)c0->cs->display : -1);
    }
  }
#endif
  if (getenv("SQRL_NO_LAYOUT")) return;
  if (inst->root_box) free_box_tree(inst->root_box);
  inst->root_box = nullptr;
  inst->root_box = layout_document(inst->doc, vw, vh, &inst->images, true);
  inst->page_h = inst->root_box ? (int)layout_page_height(inst->root_box) : vh;
  /* keep the scroll position valid after relayout (resize / DOM change) */
  int scroll_max = inst->page_h - vh;
  if (scroll_max < 0) scroll_max = 0;
  if (inst->scroll_y > scroll_max) inst->scroll_y = scroll_max;
  paint_current_frame(inst, vw, vh);
  ft.commit();
  inst->dirty = false;
  inst->visual_update_pending.store(true, std::memory_order_relaxed);
  sqrl_refresh_hover(inst);
  sqrl_graveyard_sweep(inst);
}

static void set_state(Instance* inst, int st, float progress, const char* info) {
  inst->state = st;
  if (st == SQ_STATE_READY) perf_milestone(g_perf.ready_us);
  if (inst->state_fn) inst->state_fn(inst->state_ud, st, progress, info ? info : "");
}

void fire_queued_clicks(Instance* inst); /* defined in square_platform_api.cpp (input) */
static bool is_settings_url(const std::string& url) {
  std::string u = plat_lc(url);
  static const char kPrefix[] = "browser:settings";
  size_t n = sizeof(kPrefix) - 1;
  if (u.rfind(kPrefix, 0) != 0) return false;
  if (u.size() == n) return true;
  char c = u[n];
  return c == '/' || c == '?' || c == '#';
}

bool looks_like_html_document(const std::string& code, const std::string& ctype) {
  /* refuse HTML served as script (challenge/block pages). Only trust the
   * leading bytes / Content-Type, big bundles legitimately contain
   * "<body" inside template strings, so never scan the whole body. */
  if (ctype.find("text/html") != std::string::npos) return true;
  if (ctype.find("javascript") != std::string::npos ||
      ctype.find("ecmascript") != std::string::npos)
    return false;
  std::string lead = code.substr(0, 200);
  size_t nz = lead.find_first_not_of(" \t\r\n");
  if (nz != std::string::npos &&
      (lead.compare(nz, 9, "<!DOCTYPE") == 0 || lead.compare(nz, 9, "<!doctype") == 0 ||
       lead.compare(nz, 5, "<html") == 0))
    return true;
  return false;
}

/* Document fetch with a hard 30s deadline: if the origin has not
 * responded within 30 seconds the fetch is cancelled and the caller
 * serves the built-in ERR_CONNECTION_TIMED_OUT page (same pattern as
 * browser:settings). Fast failures return as-is (not a timeout), and
 * loads that complete within the deadline are unaffected. */
static std::string base64_encode_bytes(const uint8_t* data, size_t len) {
  static const char kAlphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((len + 2) / 3) * 4);
  for (size_t i = 0; i < len; i += 3) {
    size_t rem = len - i;
    uint32_t v = (uint32_t)data[i] << 16;
    if (rem > 1) v |= (uint32_t)data[i + 1] << 8;
    if (rem > 2) v |= (uint32_t)data[i + 2];
    out.push_back(kAlphabet[(v >> 18) & 63]);
    out.push_back(kAlphabet[(v >> 12) & 63]);
    out.push_back(rem > 1 ? kAlphabet[(v >> 6) & 63] : '=');
    out.push_back(rem > 2 ? kAlphabet[v & 63] : '=');
  }
  return out;
}

static std::string error_page_html(const std::string& failed_url) {
  std::string html = kErrConnectionTimedOutHtml;
  /* embed the PNG as a data URI at runtime (the .html file is untouched) */
  std::string uri = "data:image/png;base64," +
      base64_encode_bytes(kErrConnectionTimedOutPng, sizeof(kErrConnectionTimedOutPng));
  for (size_t pos = html.find("err_connection_timed_out.png"); pos != std::string::npos;
       pos = html.find("err_connection_timed_out.png", pos + uri.size()))
    html.replace(pos, strlen("err_connection_timed_out.png"), uri);
  /* name the failed host in the message (escaped: it comes from the URL) */
  std::string sch, host, port, pq;
  if (url_split(failed_url, &sch, &host, &port, &pq) && !host.empty()) {
    std::string esc;
    for (char c : host) {
      if (c == '&') esc += "&amp;";
      else if (c == '<') esc += "&lt;";
      else if (c == '>') esc += "&gt;";
      else if (c == '"') esc += "&quot;";
      else esc.push_back(c);
    }
    const std::string needle = "<strong>example.com</strong>";
    size_t pos = html.find(needle);
    if (pos != std::string::npos) html.replace(pos, needle.size(), "<strong>" + esc + "</strong>");
  }
  return html;
}

static HttpResult fetch_document_timed(Instance* inst, const std::string& url, bool* timed_out) {
  *timed_out = false;
  struct Job { HttpResult res; std::atomic<bool> done{false}; };
  auto job = std::make_shared<Job>();
  std::thread worker([inst, url, job]() {
    job->res = fetch_sync(inst, url);
    job->done = true;
  });
  auto t0 = std::chrono::steady_clock::now();
  while (!job->done.load()) {
    if (inst->cancel.load()) break; /* user/destroy cancellation: not a timeout */
    if (std::chrono::steady_clock::now() - t0 >= std::chrono::seconds(30)) {
      *timed_out = true;
      inst->cancel = true; /* abort in-flight connect/read loops */
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  worker.join();
  if (*timed_out) inst->cancel = false; /* error document proceeds on this instance */
  return job->res;
}

void page_main(Instance* inst, std::string url) {
  discard_document_state(inst);
  perf_note_nav_start();
  /* Settings capability is per-document: cleared here and re-granted only
   * by the native browser:settings branch below. */
  inst->settings_trusted = false;
  js_module_cache_clear();
  inst->images.clear();
  /* favicon: a new document gets a new icon; the epoch retires any fetch
   * still in flight from the previous page */
  {
    std::lock_guard<std::mutex> flk(inst->favicon_mtx);
    inst->favicon_rgba.clear();
    inst->favicon_w = inst->favicon_h = 0;
    inst->favicon_ver.fetch_add(1, std::memory_order_relaxed);
  }
  inst->favicon_epoch.fetch_add(1, std::memory_order_relaxed);
  inst->favicon_rescan_done = false;
  inst->sel = TextSelection{};
  inst->sel_dragging = false;
  inst->sel_dirty = false;
  inst->press_valid = false;
  {
    std::lock_guard<std::mutex> rlk(inst->node_registry_mtx);
    inst->node_registry.clear();
    inst->node_ids.clear();
    inst->next_node_id = 1;
  }
  /* drop the previous document's dynamic subresources: their fetches may
   * still land on the pool, but the shared tasks simply orphan and die */
  dyn_resources_reset(inst);
  /* --- fetch document --- */
  set_state(inst, SQ_STATE_CONNECTING, 0.05f, url.c_str());
  const bool settings_page = is_settings_url(url);
  HttpResult res;
  if (settings_page) {
    const std::string html = kBrowserSettingsHtml;
    res.ok = true;
    res.status = 200;
    res.final_url = "browser:settings";
    res.body.assign(html.begin(), html.end());
    /* Only this native branch may grant the settings capability; page JS
     * (including history.pushState) can never set it. */
    inst->settings_trusted = true;
  } else {
    bool timed_out = false;
    res = fetch_document_timed(inst, url, &timed_out);
    if (timed_out) {
      std::string html = error_page_html(url);
      res = HttpResult();
      res.ok = true;
      res.status = 200;
      res.final_url = url; /* address bar keeps the failed URL */
      res.body.assign(html.begin(), html.end());
      engine_log(2, "document load timed out after 30s: %s", url.c_str());
    }
  }
  if (!res.ok) {
    engine_log(3, "load failed: %s", res.err.c_str());
    set_state(inst, SQ_STATE_ERROR, 0, res.err.c_str());
    return;
  }
  { std::lock_guard<std::mutex> lk(inst->mtx);
    inst->final_url = res.final_url.empty() ? url : res.final_url; }
  perf_milestone(g_perf.doc_loaded_us);
  std::string html(res.body.begin(), res.body.end());
  set_state(inst, SQ_STATE_DOCUMENT, 0.15f, "parsing");

  /* data:text/html shortcut */
  inst->doc = html_parse_document(html);
  if (!inst->doc) {
    engine_log(3, "parse failed: document could not be created");
    inst->document_node = nullptr;
    set_state(inst, SQ_STATE_ERROR, 0, "document parse failed");
    return;
  }
  inst->doc->font_scope_id = font_new_scope();
  inst->document_node = inst->doc->root;
  apply_document_viewport_meta(inst, inst->doc);
  perf_milestone(g_perf.parsed_us);
  inst->doc->base_url = inst->final_url;
  inst->images.set_base_url(inst->final_url);
  /* lazy image loading: paint/layout requests missing urls on demand */
  install_image_fetch_hook(inst);
  { std::lock_guard<std::mutex> lk(inst->mtx); inst->page_title = inst->doc->title; }
  engine_log(1, "parsed: %d bytes, title='%s'", (int)html.size(), inst->doc->title.c_str());
  schedule_favicon_lookup(inst, false);

  /* --- stylesheets --- */
  set_state(inst, SQ_STATE_STYLES, 0.3f, "styles");
  /* External and inline sheets interleaved in DOCUMENT order: the cascade
   * depends on it (a body-end <link rel=stylesheet> must override head
   * <style> rules of equal specificity). The old code fetched externals in
   * pool-completion order and always parsed inline sheets last, inverting
   * the cascade whenever completion order differed from document order.
   * Fetches still run in parallel; bodies land by index and parsing then
   * follows document order exactly. */
  struct CssEntry {
    bool external = false;
    std::string text;  /* resolved URL (external) or CSS text (inline) */
    std::string body;  /* fetched body, external only */
  };
  std::vector<CssEntry> css_entries;
  std::function<void(Node*)> scan_styles = [&](Node* n) {
    if (n->type == N_ELEMENT) {
      if (n->tag == "link") {
        const std::string* rel = n->attr("rel");
        const std::string* href = n->attr("href");
        if (rel && href && rel->find("stylesheet") != std::string::npos)
          css_entries.push_back(CssEntry{true, url_resolve(inst->final_url, *href), std::string()});
      } else if (n->tag == "style") {
        std::string css;
        for (Node* c : n->children)
          if (c->type == N_TEXT) css += c->data;
        css_entries.push_back(CssEntry{false, std::move(css), std::string()});
      }
    }
    for (Node* c : n->children) scan_styles(c);
  };
  if (inst->doc->root) scan_styles(inst->doc->root);

  inst->loading = 1;
  for (size_t ei = 0; ei < css_entries.size(); ei++) {
    if (!css_entries[ei].external) continue;
    inst->loading++;
    std::string uu = css_entries[ei].text;
    inst->pool.submit_priority([inst, ei, uu, &css_entries]() {
      try {
        HttpResult r = fetch_sync(inst, uu, "style");
        if (r.ok && r.status < 400)
          css_entries[ei].body.assign(r.body.begin(), r.body.end());
      } catch (...) {
        engine_log(2, "[css] fetch failed with exception");
      }
      inst->loading--;
    });
  }
  /* wait for css (always wait: the workers hold references into css_entries
   * and inst loading must be balanced before this frame returns) */
  while (inst->loading > 1) std::this_thread::sleep_for(std::chrono::milliseconds(2));
  inst->loading = 0;

  {
    int vw = inst->vw, vh = inst->vh;
    for (auto& e : css_entries) {
      const std::string& body = e.external ? e.body : e.text;
      if (body.empty()) continue;
      css_parse_stylesheet(body, &inst->doc->sheet, vw, vh);
    }
    /* @imports (one level) */
    std::vector<std::string> imports;
    for (auto& u : inst->doc->sheet.imports) imports.push_back(url_resolve(inst->final_url, u));
    for (auto& iu : imports) {
      HttpResult r = fetch_sync(inst, iu, "style");
      if (r.ok && r.status < 400) {
        std::string body(r.body.begin(), r.body.end());
        css_parse_stylesheet(body, &inst->doc->sheet, vw, vh);
      }
    }
    engine_log(1, "css: %d rules, %d font-faces", (int)inst->doc->sheet.rules.size(),
               (int)inst->doc->sheet.fontfaces.size());
  }
  perf_milestone(g_perf.styles_us);

  /* --- web fonts from @font-face: fetch + register BEFORE first layout --- */
  {
    std::atomic<int> ff_pending{0};
    for (auto& ff : inst->doc->sheet.fontfaces) {
      /* stb_truetype reads ttf/otf only. Rank the source list instead of
       * taking the first entry: some lists put eot first and ttf third, so a
       * naive pick downloads something that can never be registered. */
      auto rank = [](const FontFaceSrc& s) -> int {
        std::string lf = s.format.empty() ? s.url : s.format;
        for (auto& c : lf) c = (char)tolower((unsigned char)c);
        if (lf.empty() || lf.find("woff") != std::string::npos) return -1; /* unreadable */
        if (lf.find("ttf") != std::string::npos || lf.find("truetype") != std::string::npos ||
            lf.find("otf") != std::string::npos || lf.find("opentype") != std::string::npos)
          return 0; /* best: readable by stb_truetype */
        return 1;   /* eot / svg / unknown: try only when nothing better exists */
      };
      FontFaceSrc* best = nullptr;
      int best_rank = 99;
      for (auto& s : ff.srcs) {
        if (s.url.empty()) continue;
        int r = rank(s);
        if (r >= 0 && r < best_rank) { best_rank = r; best = &s; }
      }
      if (!best) continue;
      {
        auto& s = *best;
        std::string url =
            s.url.rfind("data:", 0) == 0 ? s.url : url_resolve(inst->final_url, s.url);
        std::string fam = ff.family;
        int fw = ff.weight;
        bool fi = ff.italic;
        uint64_t font_scope_id = inst->doc->font_scope_id;
        ff_pending++;
        inst->pool.submit_priority([inst, url, fam, fw, fi, font_scope_id, &ff_pending]() {
          try {
            for (int attempt = 0; attempt < 2 && !inst->cancel; attempt++) {
              HttpResult r = fetch_sync(inst, url, "font");
              if (r.ok && r.status < 400 && !r.body.empty()) {
                font_register_webface(fam, fw, fi, std::move(r.body), font_scope_id);
                break;
              }
              if (attempt == 0) std::this_thread::sleep_for(std::chrono::milliseconds(500));
            }
          } catch (...) {
            engine_log(2, "[font] load failed with exception");
          }
          ff_pending--;
        });
      }
    }
    /* wait so the first layout picks up the web fonts (always drain workers:
     * they hold &ff_pending on this stack frame) */
    while (ff_pending > 0) std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }

  /* initial layout so something renders even without JS */
  { std::lock_guard<std::recursive_mutex> lk(inst->doc_mtx); refresh_page(inst); }

  /* --- images (async) --- */
  {
    std::unordered_set<std::string> img_urls;
    std::function<void(Node*)> scan_imgs = [&](Node* n) {
      if (n->type == N_ELEMENT) {
        if (n->tag == "img" || n->tag == "source" || n->tag == "input") {
          const std::string* src = n->attr("src");
          if (!src && n->tag == "img") src = n->attr("data-src");
          if (src && !src->empty() && src->rfind("data:", 0) != 0)
            img_urls.insert(inst->images.resolve(*src));
        }
        /* inline style background-image url() (frameworks set these via style attr) */
        const std::string* style = n->attr("style");
        if (style) {
          size_t p2 = 0;
          while ((p2 = style->find("url(", p2)) != std::string::npos) {
            size_t e = style->find(')', p2);
            if (e == std::string::npos) break;
            std::string u = style->substr(p2 + 4, e - p2 - 4);
            if (!u.empty() && (u.front() == '"' || u.front() == '\'')) u = u.substr(1, u.size() - 2);
            if (!u.empty() && u.rfind("data:", 0) != 0)
              img_urls.insert(inst->images.resolve(u));
            p2 = e;
          }
        }
      }
      for (Node* c : n->children) scan_imgs(c);
    };
    if (inst->doc->root) scan_imgs(inst->doc->root);
    /* background images from computed styles later; scan CSS url()s that are images */
    for (auto& rule : inst->doc->sheet.rules) {
      for (auto& d : rule.decls) {
        if (d.prop == "background" || d.prop == "background-image") {
          size_t p = 0;
          while ((p = d.value.find("url(", p)) != std::string::npos) {
            size_t e = d.value.find(')', p);
            if (e == std::string::npos) break;
            std::string u = d.value.substr(p + 4, e - p - 4);
            if (!u.empty() && (u.front() == '"' || u.front() == '\'')) u = u.substr(1, u.size() - 2);
            if (u.rfind("data:", 0) != 0) img_urls.insert(inst->images.resolve(u));
            p = e;
          }
        }
      }
    }
  /* --- iframes: fetch + parse nested documents (static render) --- */
  {
    std::unordered_set<std::string> iframe_urls;
    std::function<void(Node*)> scan_frames = [&](Node* m) {
      if (m->type == N_ELEMENT && m->tag == "iframe") {
        const std::string* src = m->attr("src");
        if (src && !src->empty() && src->rfind("data:", 0) != 0)
          iframe_urls.insert(url_resolve(inst->final_url, *src));
      }
      for (Node* k : m->children) scan_frames(k);
    };
    if (inst->doc && inst->doc->body) scan_frames(inst->doc->body);
    std::atomic<int> ifr_left{(int)iframe_urls.size()};
    for (auto& iu : iframe_urls) {
      inst->pool.submit_priority([inst, iu, &ifr_left]() {
        try {
          HttpResult r = fetch_sync(inst, iu, "iframe");
          if (r.ok && r.status < 400 && !r.body.empty()) {
            std::string body(r.body.begin(), r.body.end());
            iframe_cache_put(iu, std::move(body));
          }
        } catch (...) {
          engine_log(2, "[iframe] fetch failed with exception");
        }
        ifr_left--;
      });
    }
    /* always drain workers: they hold &ifr_left on this stack frame */
    while (ifr_left > 0) std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }

    engine_log(1, "images to load: %d", (int)img_urls.size());
    /* request() deduplicates against lazy loads already triggered by the
     * initial layout/paint and against any decoded/failed cache entries */
    for (const auto& iu : img_urls) request_image_fetch(inst, iu);
  }

  /* --- javascript --- */
  set_state(inst, SQ_STATE_SCRIPT, 0.6f, "javascript");
  if (getenv("SQRL_NO_JS")) {
    while (!inst->cancel) {
      if (inst->state != SQ_STATE_READY && inst->loading <= 0) {
        set_state(inst, SQ_STATE_READY, 1.f, "ready");
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return;
  }
  inst->js_epoch = now_ms();
  inst->js_scroll_y = 0;
  inst->has_visual_observers.store(false, std::memory_order_relaxed);
  inst->visual_update_pending.store(false, std::memory_order_relaxed);
  inst->rt = JS_NewRuntime();
  if (inst->rt) {
    /* baseline interpreter improvements: tuned GC + memory settings.
     * - memory limit: 512 MB (was 512 MB, kept, the default would be
     *   unlimited which leads to OOM on long-running pages with leaks).
     * - GC threshold: lowered from the QuickJS default (~256 KB) to 8 MB
     *   so minor GCs run less often on hot pages (each GC pauses the
     *   interpreter). The trade-off: more memory used transiently, but
     *   framework render passes typically allocate 5-15 MB
     *   of short-lived objects that get freed in one sweep rather than
     *   triggering many small GCs mid-render.
     * - max stack: 4 MB (was 2 MB), deep framework call chains were hitting
     *   the previous limit on complex component trees. */
    JS_SetMemoryLimit(inst->rt, 512 * 1024 * 1024);
    {
        const char *genv = getenv("SQRL_GC_THRESHOLD");
        if (genv && *genv)
            JS_SetGCThreshold(inst->rt, (size_t)atoll(genv));
        else
            JS_SetGCThreshold(inst->rt, 8 * 1024 * 1024);
    }
    JS_SetMaxStackSize(inst->rt, 4 * 1024 * 1024);
    inst->jctx = JS_NewContext(inst->rt);
    JS_SetContextOpaque(inst->jctx, inst);
    if (!node_class_id) JS_NewClassID(&node_class_id);
    JSClassDef cdef = {"NodeHandle", node_finalizer, nullptr, nullptr, nullptr};
    JS_NewClass(inst->rt, node_class_id, &cdef);
    JS_SetModuleLoaderFunc(inst->rt, module_normalize, module_loader, inst);
    JS_SetHostPromiseRejectionTracker(
        inst->rt,
        [](JSContext* ctx, JSValue promise, JSValue reason, int is_handled, void* opaque) -> void {
          (void)promise;
          if (is_handled) return; /* a handler was attached after all: not a leak */
          const char* msg = JS_ToCString(ctx, reason);
          if (!msg) { /* conversion threw: clear the pending exception */
            JSValue stray = JS_GetException(ctx);
            JS_FreeValue(ctx, stray);
          }
          engine_log(2, "[promise rejection] %s", msg ? msg : "(unknown)");
          if (msg) JS_FreeCString(ctx, msg);
          JSValue stack = JS_GetPropertyStr(ctx, reason, "stack");
          if (!JS_IsUndefined(stack) && !JS_IsException(stack)) {
            const char* st = JS_ToCString(ctx, stack);
            engine_log(2, "[promise rejection stack] %s", st ? st : "");
            if (st) JS_FreeCString(ctx, st);
            else { JSValue stray = JS_GetException(ctx); JS_FreeValue(ctx, stray); }
          } else if (JS_IsException(stack)) {
            JSValue stray = JS_GetException(ctx);
            JS_FreeValue(ctx, stray);
          }
          JS_FreeValue(ctx, stack);
          /* queue for dispatch to page 'unhandledrejection' listeners from
           * the event loop (calling JS here would re-enter mid-rejection) */
          Instance* inst = (Instance*)opaque;
          if (inst) {
            std::lock_guard<std::mutex> lk(inst->js_mtx);
            inst->pending_rejections.push_back(JS_DupValue(ctx, reason));
          }
        },
        inst);

    /* install C primitives */
    JSValue glob = JS_GetGlobalObject(inst->jctx);
    auto setfn = [&](const char* name, JSCFunction* fn, int len) {
      JS_SetPropertyStr(inst->jctx, glob, name, JS_NewCFunction(inst->jctx, fn, name, len));
    };
    setfn("createElement", js_create_element, 2);
    setfn("createTextNode", js_create_text, 1);
    setfn("createComment", js_create_comment, 1);
    setfn("append", js_append_child, 2);
    setfn("insertBefore", js_insert_before, 3);
    setfn("remove", js_remove_child, 2);
    setfn("childNodes", js_child_nodes, 1);
    setfn("childIndex", js_child_index, 1);
    setfn("parent", js_parent, 1);
    setfn("firstChild", js_first, 1);
    setfn("lastChild", js_last, 1);
    setfn("nextSibling", js_next, 1);
    setfn("prevSibling", js_prev, 1);
    setfn("nodeType", js_node_type, 1);
    setfn("tag", js_tag, 1);
    setfn("attr", js_get_attr, 2);
    setfn("setAttr", js_set_attr, 3);
    setfn("removeAttr", js_remove_attr, 2);
    setfn("hasAttr", js_has_attr, 2);
    setfn("attrs", js_attr_names, 1);
    setfn("setText", js_set_text, 2);
    setfn("getText", js_get_text, 1);
    setfn("setHtml", js_set_inner_html, 2);
    setfn("getHtml", js_get_inner_html, 1);
    setfn("removeAll", js_remove_all_children, 1);
    setfn("getElementById", js_get_by_id, 1);
    setfn("querySelectorAll", js_query_selector_all, 2);
    setfn("matches", js_matches, 2);
    setfn("markDirty", js_mark_dirty, 0);
    setfn("setTimeout", js_set_timeout, 2);
    setfn("setInterval", js_set_interval, 2);
    setfn("clearTimeout", js_clear_timeout, 1);
    setfn("requestAnimationFrame", js_request_animation_frame, 1);
    setfn("cancelAnimationFrame", js_cancel_animation_frame, 1);
    setfn("__sq_ls_get", js_local_storage_get, 1);
    setfn("__sq_ls_set", js_local_storage_set, 2);
    setfn("__sq_ls_remove", js_local_storage_remove, 1);
    /* Host settings are only reachable from the built-in settings page.
       No web document ever gets these bindings, so a remote page cannot
       read them or change browser UI state. */
    if (settings_page) {
      setfn("__sq_get_setting", js_get_setting, 1);
      setfn("__sq_set_setting", js_set_setting, 2);
    }
    setfn("__sq_fetch_start", js_fetch_start, 3);
    setfn("__sq_fetch_cancel", js_fetch_cancel, 1);
    if (getenv("SQRL_NO_FETCH")) {
      JSValue stub;
      { PerfScope jsp(g_perf.js_us, perf_js_depth());
        stub = JS_Eval(inst->jctx, "globalThis.fetch = function(){ return Promise.reject(new Error('fetch disabled')); };", 90, "<nofetch>", JS_EVAL_TYPE_GLOBAL);
      }
      JS_FreeValue(inst->jctx, stub);
    }
    setfn("nsUri", js_ns_uri, 1);
    setfn("docPtr", js_doc_ptr, 0);
    setfn("documentElement", js_html_element, 0);
    setfn("bodyElement", js_body_element, 0);
    setfn("headElement", js_head_element, 0);
    setfn("title", js_get_title_fn, 0);
    setfn("setTitle", js_set_title_fn, 1);
    setfn("rect", js_rect_of, 1);
    setfn("__sq_perf_now", js_perf_now, 0);
    setfn("__sq_scroll_set", js_scroll_set, 1);
    setfn("__sq_visual_observers_changed", js_visual_observers_changed, 0);
    setfn("__sq_set_focus", js_set_focus, 1);
    setfn("__sq_get_focus", js_get_focus, 0);
    setfn("__sq_start_view_transition", js_start_view_transition, 1);
    setfn("__sq_navigate", js_navigate_to, 1);
    setfn("__sq_history_url", js_history_url, 1);
    setfn("__sq_cookie_get", js_cookie_get, 0);
    setfn("__sq_cookie_set", js_cookie_set, 1);
    /* build the __sq namespace object the prelude expects */
    JSValue sqobj = JS_NewObject(inst->jctx);
    const char* sq_names[] = {
      "createElement", "createTextNode", "createComment", "append", "insertBefore",
      "remove", "childNodes", "childIndex", "parent", "firstChild", "lastChild",
      "nextSibling", "prevSibling", "nodeType", "tag", "nsUri", "attr", "setAttr",
      "removeAttr", "hasAttr", "attrs", "setText", "getText", "setHtml", "getHtml",
      "removeAll", "getElementById", "querySelectorAll", "matches", "markDirty",
      "documentElement", "bodyElement", "headElement", "title", "setTitle", "rect",
      nullptr};
    for (int sn = 0; sq_names[sn]; sn++) {
      JSValue v = JS_GetPropertyStr(inst->jctx, glob, sq_names[sn]);
      JS_SetPropertyStr(inst->jctx, sqobj, sq_names[sn], v);
    }
    JS_SetPropertyStr(inst->jctx, glob, "__sq", sqobj);
    JS_SetPropertyStr(inst->jctx, glob, "console", make_console(inst));
    /* keep glob referenced by the context only */
    JS_FreeValue(inst->jctx, glob);
    glob = JS_GetGlobalObject(inst->jctx); /* reacquire for the remaining property sets */
    JS_SetPropertyStr(inst->jctx, glob, "__sq_doc_ptr", JS_NewString(inst->jctx, ctx_doc_key));
    JS_SetPropertyStr(inst->jctx, glob, "__sq_url", JS_NewString(inst->jctx, inst->final_url.c_str()));
    JS_SetPropertyStr(inst->jctx, glob, "__sq_ua", JS_NewString(inst->jctx, inst->ua.c_str()));
    JS_SetPropertyStr(inst->jctx, glob, "__sq_threads", JS_NewInt32(inst->jctx, inst->pool.thread_count()));
    JS_SetPropertyStr(inst->jctx, glob, "__sq_vw", JS_NewInt32(inst->jctx, inst->vw));
    JS_SetPropertyStr(inst->jctx, glob, "__sq_vh", JS_NewInt32(inst->jctx, inst->vh));
    {
      ViewportState vps;
      viewport_state_snapshot(inst, &vps);
      JS_SetPropertyStr(inst->jctx, glob, "__sq_dpr", JS_NewFloat64(inst->jctx, vps.dpr));
      JS_SetPropertyStr(inst->jctx, glob, "__sq_vv_x", JS_NewFloat64(inst->jctx, vps.vv_offset_left));
      JS_SetPropertyStr(inst->jctx, glob, "__sq_vv_y", JS_NewFloat64(inst->jctx, vps.vv_offset_top));
      JS_SetPropertyStr(inst->jctx, glob, "__sq_vv_w", JS_NewFloat64(inst->jctx, vps.vv_width));
      JS_SetPropertyStr(inst->jctx, glob, "__sq_vv_h", JS_NewFloat64(inst->jctx, vps.vv_height));
      JS_SetPropertyStr(inst->jctx, glob, "__sq_vv_page_left", JS_NewFloat64(inst->jctx, vps.vv_page_left));
      JS_SetPropertyStr(inst->jctx, glob, "__sq_vv_page_top", JS_NewFloat64(inst->jctx, vps.vv_page_top));
      JS_SetPropertyStr(inst->jctx, glob, "__sq_vv_scale", JS_NewFloat64(inst->jctx, vps.vv_scale));
      JS_SetPropertyStr(inst->jctx, glob, "__sq_vv_dpr", JS_NewFloat64(inst->jctx, vps.vv_dpr));
      int scroll0 = inst->scroll_y.load(std::memory_order_relaxed);
      JS_SetPropertyStr(inst->jctx, glob, "__sq_scroll_y", JS_NewInt32(inst->jctx, scroll0));
      inst->js_scroll_y = scroll0;
      inst->js_viewport_valid = true;
      inst->js_vw = vps.layout_w;
      inst->js_vh = vps.layout_h;
      inst->js_dpr = vps.dpr;
      inst->js_vv_x = vps.vv_offset_left;
      inst->js_vv_y = vps.vv_offset_top;
      inst->js_vv_w = vps.vv_width;
      inst->js_vv_h = vps.vv_height;
      inst->js_vv_page_left = vps.vv_page_left;
      inst->js_vv_page_top = vps.vv_page_top;
      inst->js_vv_scale = vps.vv_scale;
      inst->js_vv_dpr = vps.vv_dpr;
    }
    {
      const char* sch = getenv("SQRL_COLOR_SCHEME");
      JS_SetPropertyStr(inst->jctx, glob, "__sq_color_scheme",
                        JS_NewString(inst->jctx, sch && *sch ? sch : "light"));
      const char* rm = getenv("SQRL_REDUCED_MOTION");
      JS_SetPropertyStr(inst->jctx, glob, "__sq_reduced_motion",
                        JS_NewString(inst->jctx, rm && *rm ? "reduce" : "no-preference"));
    }
    JS_FreeValue(inst->jctx, glob);
    /* fetch(): JS promise wrapper over the C callback bridge */
    static const char* fetch_patch =
      "(function(){"
      "globalThis.fetch=function(u,o){"
      "  o=(o&&typeof o==='object')?o:{};"
      "  var req=(u&&typeof u==='object'&&'url' in u)?u:null;"
      "  var url=req?String(req.url):((typeof u==='string')?u:'');"
      "  var method=String((req&&req.method)||o.method||'GET').toUpperCase();"
      "  var hdrs=(req&&req.headers)||o.headers||null;"
      "  var body=('body' in o)?o.body:((req&&req.body)||null);"
      "  var signal=o.signal||(req&&req.signal)||null;"
      "  if(signal&&signal.aborted)return Promise.reject(signal.reason||new Error('AbortError'));"
      "  return new Promise(function(resolve,reject){"
      "    var settled=false, signalId=signal&&signal._sq_id||0;"
      "    var cleanup=function(){if(signal&&signal.removeEventListener&&abortFn)signal.removeEventListener('abort',abortFn);};"
      "    var abortFn=function(){if(settled)return;settled=true;"
      "      if(signalId)globalThis.__sq_fetch_cancel(signalId);cleanup();"
      "      reject(signal.reason||new Error('AbortError'));};"
      "    if(signal&&signal.addEventListener)signal.addEventListener('abort',abortFn,{once:true});"
      "    if(settled)return;"
      "    try { globalThis.__sq_fetch_start(url, function(status, text, err){"
      "      if(settled)return;settled=true;cleanup();"
      "      if (err) { reject(new TypeError('fetch failed: '+err)); return; }"
      "      var headers=new globalThis.Headers({'content-type':'text/plain'});"
      "      var res=new globalThis.Response(text||'',{status:status,url:url,headers:headers});"
      "      res._method=method; res._requestHeaders=hdrs; res._requestBody=body;"
      "      resolve(res);"
      "    }, signalId); } catch(e) { if(!settled){settled=true;cleanup();reject(e);} }"
      "  });"
      "};"
      "})();";
    /* prelude */
    if (getenv("SQRL_NO_PRELUDE")) {
      inst->js_ready = true;
      goto js_done;
    }
    JSValue pv;
    { PerfScope jsp(g_perf.js_us, perf_js_depth());
      std::string prelude = std::string(k_js_prelude) + k_js_prelude_tail;
      pv = JS_Eval(inst->jctx, prelude.c_str(), prelude.size(), "<prelude>",
                   JS_EVAL_TYPE_GLOBAL);
    }
    if (JS_IsException(pv)) report_js_exception(inst);
    JS_FreeValue(inst->jctx, pv);
    if (getenv("SQRL_DEBUG")) {
      const char* dbg = "globalThis.__sq_dbg = [typeof document, typeof globalThis.__sq, typeof globalThis.__sq && typeof globalThis.__sq.documentElement].join('|');";
      JSValue dv;
      { PerfScope jsp(g_perf.js_us, perf_js_depth());
        dv = JS_Eval(inst->jctx, dbg, strlen(dbg), "<dbg>", JS_EVAL_TYPE_GLOBAL);
      }
      if (JS_IsException(dv)) report_js_exception(inst);
      JS_FreeValue(inst->jctx, dv);
      JSValue dvv = JS_GetGlobalObject(inst->jctx);
      JSValue dbgv = JS_GetPropertyStr(inst->jctx, dvv, "__sq_dbg");
      const char* s = JS_ToCString(inst->jctx, dbgv);
      engine_log(1, "[dbg] %s", s ? s : "?");
      if (s) JS_FreeCString(inst->jctx, s);
      JS_FreeValue(inst->jctx, dbgv);
      JS_FreeValue(inst->jctx, dvv);
    }
    if (!getenv("SQRL_NO_FETCHPATCH")) {
      JSValue fp;
      { PerfScope jsp(g_perf.js_us, perf_js_depth());
        fp = JS_Eval(inst->jctx, fetch_patch, strlen(fetch_patch), "<fetchpatch>",
                     JS_EVAL_TYPE_GLOBAL);
      }
      if (JS_IsException(fp)) report_js_exception(inst);
      JS_FreeValue(inst->jctx, fp);
    }

    /* scripts in DOCUMENT ORDER (inline and external interleaved),
     * order-dependent pages (bot-check pages, for instance) require this */
    struct ScriptEntry {
      bool external;
      std::string payload;  /* url for external (with \x01type suffix), code for inline */
      Node* node = nullptr; /* <script> element, for document.currentScript */
    };
    std::vector<ScriptEntry> script_queue;
    std::function<void(Node*)> scan_scripts = [&](Node* n) {
      if (n->type == N_ELEMENT && n->tag == "script") {
        const std::string* type = n->attr("type");
        const std::string* src = n->attr("src");
        std::string t = type ? *type : "";
        /* rocket-loader mangles types: "...-module" / "...-text/javascript" */
        bool is_module = t.rfind("module") == t.size() - 6 && !t.empty();
        bool is_js = t.empty() || t.find("javascript") != std::string::npos ||
                     (is_module);
        bool is_json = t.find("ld+json") != std::string::npos || t == "application/json";
        if (!is_json && is_js) {
          if (src && !src->empty()) {
            /* Script-reordering loaders only re-order script execution; we
             * already execute in document order, and their fallback reload-loops
             * on DOMs they can't instrument, skip it. */
            if (src->find("rocket-loader") != std::string::npos) {
              engine_log(1, "[script] skipped (rocket loader): %s", src->c_str());
              return;
            }
            std::string u = url_resolve(inst->final_url, *src);
            script_queue.push_back({true, u + std::string("\x01") + (is_module ? "module" : "classic"), n});
          } else {
            for (Node* c : n->children)
              if (c->type == N_TEXT && !c->data.empty())
                script_queue.push_back({false, c->data, n});
          }
        }
      }
      for (Node* c : n->children) scan_scripts(c);
    };
    scan_scripts(inst->doc->root);
    {
      int ext = 0, inl = 0;
      for (auto& s : script_queue) (s.external ? ext : inl)++;
      engine_log(1, "scripts: %d external, %d inline", ext, inl);
    }
    for (auto& se : script_queue) {
      std::string code, u, ctype;
      bool is_module = false;
      if (se.external) {
        size_t sep = se.payload.rfind(std::string("\x01"));
        u = se.payload.substr(0, sep);
        is_module = se.payload.substr(sep + 1) == "module";
        if (getenv("SQRL_NO_SCRIPTS")) continue;
        HttpResult r = fetch_sync(inst, u, "script");
        if (!r.ok) {
          engine_log(3, "script fetch failed: %s (%s)", u.c_str(), r.err.c_str());
          continue;
        }
        code.assign(r.body.begin(), r.body.end());
        ctype = r.header("Content-Type");
        /* an HTTP error response is a failed load, never script source */
        if (r.status >= 400) {
          engine_log(2, "[script] skipped (HTTP %d): %s", r.status, u.c_str());
          continue;
        }
        if (looks_like_html_document(code, ctype)) {
          engine_log(2, "[script] skipped (HTML served as script, ctype='%s', lead='%.20s'): %s",
                     ctype.c_str(), code.c_str(), u.c_str());
          continue;
        }
        inst->final_script_url = u;
      } else {
        if (getenv("SQRL_NO_INLINE")) continue;
        code = se.payload;
        u = "<inline>";
      }
      engine_log(1, "[script] eval %s (%d bytes, %s)", u.c_str(), (int)code.size(),
                 se.external ? (is_module ? "module" : "classic") : "inline");
      /* document.currentScript: expose the real <script> element (a plain
       * object would break code that touches parentNode/dataset/etc.) */
      {
        JSValue g = JS_GetGlobalObject(inst->jctx);
        JSValue cs = wrap_node(inst->jctx, se.node);
        if (JS_IsException(cs)) cs = JS_NULL;
        JS_SetPropertyStr(inst->jctx, g, "__sq_current_script", cs);
        JS_FreeValue(inst->jctx, g);
      }
      JSValue jv;
      { PerfScope jsp(g_perf.js_us, perf_js_depth());
        jv = JS_Eval(inst->jctx, code.c_str(), code.size(), u.c_str(),
                     se.external && is_module ? JS_EVAL_TYPE_MODULE : JS_EVAL_TYPE_GLOBAL);
      }
      {
        JSValue g = JS_GetGlobalObject(inst->jctx);
        JS_SetPropertyStr(inst->jctx, g, "__sq_current_script", JS_NULL);
        JS_FreeValue(inst->jctx, g);
      }
      if (JS_IsException(jv)) report_js_exception(inst);
      else engine_log(1, "[script] ok %s", u.c_str());
      JS_FreeValue(inst->jctx, jv);
      JSContext* job_ctx2 = nullptr;
      while (JS_IsJobPending(inst->rt)) {
        PerfScope jsp(g_perf.js_us, perf_js_depth());
        if (JS_ExecutePendingJob(inst->rt, &job_ctx2) <= 0) break;
      }
    }
    /* DOM lifecycle: content loaded + window load (runs app boots) */
    if (inst->jctx && !getenv("SQRL_NO_DCL")) {
      const char* domready = "globalThis.__sq_dom_content_loaded && globalThis.__sq_dom_content_loaded();";
      JSValue r1;
      { PerfScope jsp(g_perf.js_us, perf_js_depth());
        r1 = JS_Eval(inst->jctx, domready, strlen(domready), "<domcontentloaded>", JS_EVAL_TYPE_GLOBAL);
      }
      if (JS_IsException(r1)) report_js_exception(inst);
      JS_FreeValue(inst->jctx, r1);
      JSContext* jcx = nullptr;
      while (JS_IsJobPending(inst->rt)) {
        PerfScope jsp(g_perf.js_us, perf_js_depth());
        if (JS_ExecutePendingJob(inst->rt, &jcx) <= 0) break;
      }
      perf_milestone(g_perf.dcl_us);
      /* window `load` is deliberately NOT fired here: it must wait for the
       * subresources the page inserts itself (the main bundle arrives
       * via a timer-inserted <script>). pump_window_load dispatches it from
       * the event loop once loading settles, as the spec requires. */
    }
    inst->js_ready = true;
  }
js_done:;

  /* --- event loop: run until cancelled; repaint on dirty --- */
  set_state(inst, SQ_STATE_ASSETS, 0.75f, "assets");
  double last_frame = now_ms();
  double ready_since = -1;
  double last_activity = now_ms();
  double last_anim_frame = 0;
  while (!inst->cancel) {
    bool activity = false;
    {
      std::lock_guard<std::recursive_mutex> doclk(inst->doc_mtx);
      pump_fetches(inst);
      pump_rejections(inst);
      /* dynamic styles apply before dynamic scripts run, so a script that
       * reads layout/computed style sees the sheet it just inserted */
      if (pump_dynamic_styles(inst)) activity = true;
      if (pump_dynamic_scripts(inst)) activity = true;
      fire_timers(inst);
      while (inst->rt && JS_IsJobPending(inst->rt)) {
        JSContext* c1 = nullptr;
        int jobs;
        { PerfScope jsp(g_perf.js_us, perf_js_depth());
          jobs = JS_ExecutePendingJob(inst->rt, &c1);
        }
        if (jobs <= 0) break;
        activity = true;
      }
      pump_raf(inst);
      /* queued clicks dispatch on the JS thread. Do NOT hold js_mtx here: the
       * page's click handler may call setTimeout/fetch/rAF, which take the
       * same lock, and a non-recursive mutex would deadlock the browser. */
      {
        bool have_clicks = false;
        {
          std::lock_guard<std::mutex> lk(inst->js_mtx);
          have_clicks = !inst->click_queue.empty();
        }
        if (have_clicks) {
          fire_queued_clicks(inst);
          activity = true;
        }
      }

      if (pump_window_load(inst)) activity = true;

      if (inst->dirty) {
        refresh_page(inst);
        activity = true;
      } else if (inst->sel_dirty) {
        inst->sel_dirty = false;
        if (inst->root_box) {
          PerfFrameTimer ft;
          std::lock_guard<std::mutex> plk(inst->paint_mtx);
          ensure_layout_surface_locked(inst, inst->vw, inst->vh);
          if (!getenv("SQRL_NO_PAINT") && inst->layout_surface.pix)
            paint_document(inst->doc, inst->root_box, &inst->layout_surface, &inst->images,
                           (float)inst->scroll_y, &inst->sel);
          composite_locked(inst);
          inst->frame_version.fetch_add(1, std::memory_order_release);
          if (!getenv("SQRL_NO_PAINT")) ft.commit();
        }
        activity = true;
      }
    }
    /* running CSS animations: repaint periodically so keyframes advance.
     * Light path: re-evaluate keyframe values + layout + paint, skipping the
     * selector cascade (that's what made animated pages lag). */
    if (inst->doc && (css_has_animations() || css_has_transitions() ||
                      css_starting_active()) &&
        now_ms() - last_anim_frame >= 33) {
      last_anim_frame = now_ms();
      std::lock_guard<std::recursive_mutex> doclk(inst->doc_mtx);
      if (!inst->dirty && !inst->cancel && inst->doc->body) {
        PerfFrameTimer ft;
        /* feed current scroll/page metrics so scroll-driven animations
         * (animation-timeline: scroll()/view()) can compute progress. */
        style_set_scroll_anim_ctx(inst->scroll_y, inst->vh, inst->page_h > 0 ? inst->page_h : inst->vh);
        style_reanimate(inst->doc, inst->vw, inst->vh);
        int vw = inst->vw, vh = inst->vh;
        if (inst->root_box) free_box_tree(inst->root_box);
        inst->root_box = nullptr;
        inst->root_box = layout_document(inst->doc, vw, vh, &inst->images);
        inst->page_h = inst->root_box ? (int)layout_page_height(inst->root_box) : vh;
        int scroll_max = inst->page_h - vh;
        if (scroll_max < 0) scroll_max = 0;
        if (inst->scroll_y > scroll_max) inst->scroll_y = scroll_max;
        std::lock_guard<std::mutex> plk(inst->paint_mtx);
        ensure_layout_surface_locked(inst, vw, vh);
        if (!getenv("SQRL_NO_PAINT") && inst->layout_surface.pix)
          paint_document(inst->doc, inst->root_box, &inst->layout_surface, &inst->images,
                         (float)inst->scroll_y, &inst->sel);
        composite_locked(inst);
        inst->frame_version.fetch_add(1, std::memory_order_release);
        if (!getenv("SQRL_NO_PAINT")) ft.commit();
        inst->visual_update_pending.store(true, std::memory_order_relaxed);
      } else {
        inst->dirty = true; /* other changes pending: full refresh */
      }
    }
    /* navigation request? (link click) to leave this page; the request stays
     * queued for page_thread_entry to pick up */
    {
      std::lock_guard<std::mutex> nlk(inst->nav_mtx);
      if (inst->nav_pending) break;
    }
    /* frame pacing for rAF */
    double now = now_ms();
    if (now - last_frame >= 16) {
      /* deliver a rAF tick only if there are queued callbacks or dirty js */
      last_frame = now;
    }
    if (activity) last_activity = now;

    /* ready when assets settled + js idle */
    if (inst->state != SQ_STATE_READY) {
      bool assets_done = inst->loading <= 0;
      bool js_idle = inst->timers.empty() && inst->fetches.empty() && inst->raf_map.empty() &&
                     inst->dyn_scripts.empty() && inst->dyn_styles.empty();
      if (assets_done && (js_idle || !inst->js_ready) && now - last_activity > 250) {
        std::lock_guard<std::recursive_mutex> doclk2(inst->doc_mtx);
        refresh_page(inst);
        set_state(inst, SQ_STATE_READY, 1.f, "ready");
        schedule_favicon_lookup(inst, true); /* late <link rel=icon> rescan */
      }
    } else if (now - last_frame > 100) {
      /* idle: one 8 ms sleep instead of 8 ms plus an extra 2 ms wake-up */
      std::this_thread::sleep_for(std::chrono::milliseconds(8));
      continue;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

} /* namespace sqrl */

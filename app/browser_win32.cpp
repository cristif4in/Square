#ifdef _WIN32

#ifndef UNICODE
#  define UNICODE
#endif
#ifndef _UNICODE
#  define _UNICODE
#endif
#ifndef _WIN32_WINNT
#  define _WIN32_WINNT 0x0601
#endif
#include <windows.h>
#include <shellapi.h>

#define SQUARE_REMOTE_BROWSER 1 /* remote-instance backend, see square.h */
#include <square.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <algorithm>
#include <thread>

#include "cui_browser_ui.h"
#include "tab_ipc.h"

#ifndef GET_WHEEL_DELTA_WPARAM
#  define GET_WHEEL_DELTA_WPARAM(w) ((short)HIWORD(w))
#endif

/*
   Per-window state (Win32-specific GDI resources live here; cross-platform
   CUI state lives in g_cui).
 */

struct Tab {
  square_instance* inst = nullptr;
  std::string title = "New Tab";
  std::string url;
  int last_state = -1;
  std::vector<std::string> history;
  size_t hpos = 0;
  bool pending_replace = false;
  std::string stale_url;

  void push_history(const std::string& u) {
    if (!history.empty() && history[hpos] == u) return;
    if (hpos + 1 < history.size()) history.resize(hpos + 1);
    history.push_back(u);
    hpos = history.size() - 1;
    if (history.size() > 128) {
      history.erase(history.begin());
      hpos = history.size() - 1;
    }
  }
  bool can_back() const { return hpos > 0; }
  bool can_forward() const { return hpos + 1 < history.size(); }
};

namespace {
std::vector<Tab> g_tabs_storage;
std::vector<std::string> g_closed_urls_storage;
size_t g_active_storage = 0;
HWND g_hwnd = nullptr;
HBRUSH g_bg_brush = nullptr;
HFONT  g_font = nullptr;
HBITMAP g_dib = nullptr;
uint8_t* g_dib_bits = nullptr;
int g_dib_w = 0, g_dib_h = 0;
int g_vw = 0, g_vh = 0;
int g_scroll_y = 0;
double g_ui_scale = 1.0;
float g_dpi_scale = 1.0f;
bool g_pointer_in_page = false;
DWORD g_last_pointer_activity = 0;
const UINT_PTR kTimerTick = 1;
const UINT_PTR kTimerPointer = 2;
CUIBrowserUI g_cui;
std::string g_startup_url;
cui_texture g_page_tex = 0;
std::vector<uint8_t> g_page_rgba;
std::vector<uint8_t> g_page_bgra;
int g_page_w = 0, g_page_h = 0;
uint64_t g_page_frame_ver = 0;
bool g_page_needs_render = true;
} // namespace

static std::vector<Tab>& g_tabs() { return g_tabs_storage; }
static std::vector<std::string>& g_closed_urls() { return g_closed_urls_storage; }
static size_t& g_active() { return g_active_storage; }
static square_instance* g_cur_inst() { return g_tabs().empty() ? nullptr : g_tabs()[g_active()].inst; }

static void addr_clear_sel() { /* handled by CUI */ }
static void addr_caret_end() { /* handled by CUI */ }
static void addr_select_all() { /* handled by CUI */ }
static bool addr_has_sel() { return false; }
static void addr_delete_sel() { /* handled by CUI */ }
static void addr_insert(const std::string& t) { /* handled by CUI */ }

static std::wstring utf8_to_wide(const std::string& s) {
  if (s.empty()) return std::wstring();
  int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
  if (n <= 0) return std::wstring();
  std::wstring w((size_t)n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
  return w;
}

static bool has_scheme(const std::string& s) {
  if (!s.empty() && ((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z'))) {
    for (size_t i = 1; i < s.size(); i++) {
      char c = s[i];
      if (c == ':') {
        if (i + 2 < s.size() && s[i + 1] == '/' && s[i + 2] == '/') return true;
        break;
      }
      if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.'))
        break;
    }
  }
  static const char* known[] = {"about:", "browser:", "data:", "file:", "mailto:", "javascript:", "blob:"};
  for (const char* k : known)
    if (s.rfind(k, 0) == 0) return true;
  return false;
}
static bool looks_like_host(const std::string& s) {
  if (s.empty() || s.find(' ') != std::string::npos) return false;
  if (s.rfind("localhost", 0) == 0 || s.rfind("127.", 0) == 0 || s.rfind("::1", 0) == 0) return true;
  return s.find('.') != std::string::npos;
}
static std::string url_encode(const std::string& s) {
  static const char* hex = "0123456789ABCDEF";
  std::string o;
  for (unsigned char c : s) {
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') o += (char)c;
    else if (c == ' ') o += '+';
    else { o += '%'; o += hex[c >> 4]; o += hex[c & 15]; }
  }
  return o;
}
static std::string normalize_url(const std::string& in) {
  std::string url = in;
  size_t a = 0, b = url.size();
  while (a < b && isspace((unsigned char)url[a])) a++;
  while (b > a && isspace((unsigned char)url[b - 1])) b--;
  url = url.substr(a, b - a);
  {
    std::string clean;
    clean.reserve(url.size());
    for (char c : url)
      if (c != '\t' && c != '\r' && c != '\n') clean.push_back(c);
    url.swap(clean);
  }
  if (url.empty() || has_scheme(url)) return url;
  FILE* f = fopen(url.c_str(), "rb");
  if (f) {
    fclose(f);
    char full[_MAX_PATH];
    _fullpath(full, url.c_str(), _MAX_PATH);
    return std::string("file:///") + full;
  }
  if (looks_like_host(url)) {
    if (url.rfind("localhost", 0) == 0 || url.rfind("127.", 0) == 0 || url.rfind("::1", 0) == 0)
      return "http://" + url;
    return "https://" + url;
  }
  return "https://duckduckgo.com/?q=" + url_encode(url);
}

static void ui_navigate(const std::string& url_in) {
  if (!g_cur_inst()) return;
  std::string url = normalize_url(url_in);
  if (url.empty()) return;
  Tab& t = g_tabs()[g_active()];
  { const char* s = square_get_url(t.inst); t.stale_url = s ? s : ""; }
  t.url = url;
  t.push_history(url);
  t.pending_replace = true;
  strncpy(g_cui.address, url.c_str(), sizeof(g_cui.address) - 1);
  g_cui.address[sizeof(g_cui.address) - 1] = '\0';
  g_cui.addr_focused = false;
  square_load_url(t.inst, url.c_str());
}

static void ui_navigate_current() { ui_navigate(std::string(g_cui.address)); }

static void tab_go(int delta) {
  if (g_tabs().empty()) return;
  Tab& t = g_tabs()[g_active()];
  size_t np = t.hpos;
  if (delta < 0) {
    if (!t.can_back()) return;
    np = t.hpos - 1;
  } else {
    if (!t.can_forward()) return;
    np = t.hpos + 1;
  }
  { const char* s = square_get_url(t.inst); t.stale_url = s ? s : ""; }
  t.hpos = np;
  t.url = t.history[np];
  t.pending_replace = false;
  strncpy(g_cui.address, t.url.c_str(), sizeof(g_cui.address) - 1);
  g_cui.address[sizeof(g_cui.address) - 1] = '\0';
  g_cui.addr_focused = false;
  square_load_url(t.inst, t.url.c_str());
}

static void tab_reload() {
  if (g_tabs().empty()) return;
  Tab& t = g_tabs()[g_active()];
  std::string u = t.url.empty() ? normalize_url(g_cui.address) : t.url;
  if (u.empty()) return;
  if (t.url.empty()) {
    t.url = u;
    t.push_history(u);
    t.pending_replace = true;
  }
  square_load_url(t.inst, u.c_str());
}

static void tab_activate(size_t i) {
  if (i >= g_tabs().size()) return;
  g_active() = i;
  strncpy(g_cui.address, g_tabs()[i].url.c_str(), sizeof(g_cui.address) - 1);
  g_cui.address[sizeof(g_cui.address) - 1] = '\0';
  g_cui.addr_focused = false;
  InvalidateRect(g_hwnd, nullptr, FALSE);
}

static void tab_new() {
  if (g_tabs().size() >= 6) return;
  Tab t;
  t.inst = square_create();
  if (t.inst) {
    if (g_dpi_scale != 1.0f) square_set_hidpi_scale_factor(t.inst, g_dpi_scale);
    if (g_vw > 0 && g_vh > 0) square_set_viewport(t.inst, g_vw, g_vh);
  }
  g_tabs().push_back(t);
  tab_activate(g_tabs().size() - 1);
  g_cui.addr_focused = true;
  square_load_html(t.inst, "<html><body></body></html>", "about:blank");
}

static void tab_close(size_t i) {
  if (i >= g_tabs().size()) return;
  {
    const char* cur = square_get_url(g_tabs()[i].inst);
    std::string closed_url = (cur && *cur) ? cur : g_tabs()[i].url;
    if (!closed_url.empty() && closed_url != "about:blank") {
      g_closed_urls().push_back(closed_url);
      if (g_closed_urls().size() > 20) g_closed_urls().erase(g_closed_urls().begin());
    }
  }
  square_instance* dead = g_tabs()[i].inst;
  std::thread([dead]() { square_destroy(dead); }).detach();
  g_tabs().erase(g_tabs().begin() + (long)i);
  if (g_tabs().empty()) { DestroyWindow(g_hwnd); return; }
  if (g_active() >= g_tabs().size()) g_active() = g_tabs().size() - 1;
  else if (g_active() > i) g_active()--;
  tab_activate(g_active());
}

static void tab_reopen() {
  if (g_closed_urls().empty()) return;
  std::string url = g_closed_urls().back();
  g_closed_urls().pop_back();
  tab_new();
  ui_navigate(url);
}

static bool ctrl_down() { return (GetKeyState(VK_CONTROL) & 0x8000) != 0; }
static bool shift_down() { return (GetKeyState(VK_SHIFT) & 0x8000) != 0; }
static bool alt_down() { return (GetKeyState(VK_MENU) & 0x8000) != 0; }

/* Height of the CUI toolbar in window pixels at the current interface scale. */
static int toolbar_px() { return (int)(kToolbarHeight * g_ui_scale + 0.5); }

static bool ui_copy_to_clipboard(HWND hwnd, const std::string& utf8) {
  if (!OpenClipboard(hwnd)) return false;
  EmptyClipboard();
  int wn = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
  if (wn <= 0) { CloseClipboard(); return false; }
  HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (size_t)wn * sizeof(wchar_t));
  if (h) {
    wchar_t* p = (wchar_t*)GlobalLock(h);
    if (p && MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, p, wn) == wn) {
      GlobalUnlock(h);
      if (!SetClipboardData(CF_UNICODETEXT, h)) GlobalFree(h);
      else h = nullptr;
    } else {
      if (p) GlobalUnlock(h);
      GlobalFree(h);
      h = nullptr;
    }
  }
  CloseClipboard();
  return h == nullptr && wn > 0;
}
static std::string ui_paste_from_clipboard(HWND hwnd) {
  std::string out;
  if (!OpenClipboard(hwnd)) return out;
  HANDLE h = GetClipboardData(CF_UNICODETEXT);
  if (h) {
    wchar_t* p = (wchar_t*)GlobalLock(h);
    if (p) {
      int n = WideCharToMultiByte(CP_UTF8, 0, p, -1, nullptr, 0, nullptr, nullptr);
      if (n > 0) {
        out.resize(n);
        int written = WideCharToMultiByte(CP_UTF8, 0, p, -1, &out[0], n, nullptr, nullptr);
        if (written > 0) out.resize((size_t)written - 1);
        else out.clear();
        while (!out.empty() && (out.back() == '\r' || out.back() == '\n')) out.pop_back();
      }
      GlobalUnlock(h);
    }
  }
  CloseClipboard();
  return out;
}

/* Connect CUI's text-field copy/paste to the Win32 clipboard. CUI keeps the
   pointer from get_clipboard until the next call, so the string is cached. */
static void ui_set_cui_clipboard() {
  static cui_platform_iface pi{};
  pi.set_clipboard = [](void*, const char* utf8) {
    if (utf8) ui_copy_to_clipboard(g_hwnd, utf8 ? utf8 : "");
  };
  pi.get_clipboard = [](void*) -> const char* {
    static std::string text;
    text = ui_paste_from_clipboard(g_hwnd);
    return text.c_str();
  };
  cui_set_platform(g_cui.ui, &pi);
}

static bool tab_is_loading(square_instance* inst) {
  int st = square_get_state(inst);
  return st != SQ_STATE_IDLE && st != SQ_STATE_READY && st != SQ_STATE_ERROR;
}

static void ui_ensure_dib(int w, int h) {
  if (g_dib && g_dib_w == w && g_dib_h == h) return;
  if (g_dib) { DeleteObject(g_dib); g_dib = nullptr; }
  BITMAPINFO bi;
  memset(&bi, 0, sizeof(bi));
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = w;
  bi.bmiHeader.biHeight = -h; /* top-down */
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  HDC dc = GetDC(nullptr);
  g_dib = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&g_dib_bits, nullptr, 0);
  ReleaseDC(nullptr, dc);
  g_dib_w = w;
  g_dib_h = h;
}

static void ui_apply_font() {
  if (g_font) DeleteObject(g_font);
  g_font = CreateFontW(16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
}

/* Physical window/DPI helpers. Without DPI awareness Windows virtualizes
   the window at 96 DPI and bitmap-stretches the whole frame (blurry, oversized
   page). We render at native device pixels and tell the engine the HiDPI scale
   so it lays out in CSS px and composites at device resolution. */
static float win_dpi_scale(HWND hwnd) {
  typedef UINT (WINAPI *GetDpiForWindowFn)(HWND);
  static GetDpiForWindowFn get_dpi = (GetDpiForWindowFn)GetProcAddress(
      GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
  UINT dpi = 0;
  if (get_dpi && hwnd) dpi = get_dpi(hwnd);
  if (dpi < 72) {
    HDC dc = GetDC(nullptr);
    dpi = dc ? (UINT)GetDeviceCaps(dc, LOGPIXELSX) : 96u;
    if (dc) ReleaseDC(nullptr, dc);
  }
  if (dpi < 72) dpi = 96;
  float s = (float)dpi / 96.0f;
  if (s < 1.0f) s = 1.0f;
  if (s > 5.0f) s = 5.0f;
  return s;
}

static void enable_dpi_awareness() {
  typedef BOOL (WINAPI *SetProcessDpiAwarenessContextFn)(HANDLE);
  HMODULE u32 = GetModuleHandleW(L"user32.dll");
  auto set_ctx = (SetProcessDpiAwarenessContextFn)GetProcAddress(
      u32, "SetProcessDpiAwarenessContext");
  if (set_ctx && set_ctx((HANDLE)(LONG_PTR)-4)) return; /* PER_MONITOR_AWARE_V2 */
  HMODULE shcore = LoadLibraryW(L"shcore.dll");
  if (shcore) {
    typedef HRESULT (WINAPI *SetProcessDpiAwarenessFn)(int);
    auto set_aware = (SetProcessDpiAwarenessFn)GetProcAddress(
        shcore, "SetProcessDpiAwareness");
    if (set_aware && set_aware(2) == 0) return; /* PROCESS_PER_MONITOR_DPI_AWARE */
  }
  SetProcessDPIAware();
}

static void ui_apply_scale(HWND hwnd) {
  const char* v = square_get_setting(nullptr, "ui.scale");
  double setting = v ? std::atof(v) : 1.0;
  if (!(setting >= 1.0)) setting = 1.0;
  if (setting > 5.0) setting = 5.0;
  g_dpi_scale = win_dpi_scale(hwnd);
  double s = setting * (double)g_dpi_scale;
  if (!(s >= 1.0)) s = 1.0;
  if (s > 5.0) s = 5.0;
  if (std::fabs(s - g_ui_scale) < 0.001) return;
  g_ui_scale = s;
  /* CUI must learn the new scale even when the window size did not change,
     otherwise its viewport keeps the old scale and nothing looks scaled. */
  cui_ui_set_scale(g_cui, (float)s);
  ui_apply_font();
  RECT rc;
  GetClientRect(hwnd, &rc);
  g_vw = rc.right;
  g_vh = std::max(50, (int)rc.bottom - toolbar_px());
  for (auto& t : g_tabs()) {
    square_set_hidpi_scale_factor(t.inst, g_dpi_scale);
    square_set_viewport(t.inst, g_vw, g_vh);
  }
  InvalidateRect(hwnd, nullptr, FALSE);
}

static void render_page_node() {
  if (!g_cui.ui || g_vw <= 0 || g_vh <= 0 || !g_cur_inst()) return;
  if (!g_page_tex || g_page_w != g_vw || g_page_h != g_vh) {
    if (g_page_tex) { cui_image_destroy(g_cui.ui, g_page_tex); g_page_tex = 0; }
    g_page_w = g_vw;
    g_page_h = g_vh;
    g_page_rgba.resize((size_t)g_vw * (size_t)g_vh * 4);
    g_page_bgra.resize((size_t)g_vw * (size_t)g_vh * 4);
    g_page_tex = cui_image_create(g_cui.ui, g_vw, g_vh, g_page_rgba.data());
    g_page_needs_render = true;
  }
  if (!g_page_tex) return;
  uint64_t ver = square_get_frame_version(g_cur_inst());
  if ((g_page_needs_render || ver != g_page_frame_ver) &&
      square_render_bgra(g_cur_inst(), g_page_bgra.data(), g_vw * 4, g_vh)) {
    size_t n = (size_t)g_vw * (size_t)g_vh;
    for (size_t i = 0; i < n; i++) {
      g_page_rgba[i * 4 + 0] = g_page_bgra[i * 4 + 2];
      g_page_rgba[i * 4 + 1] = g_page_bgra[i * 4 + 1];
      g_page_rgba[i * 4 + 2] = g_page_bgra[i * 4 + 0];
      g_page_rgba[i * 4 + 3] = g_page_bgra[i * 4 + 3];
    }
    cui_image_update(g_cui.ui, g_page_tex, 0, 0, g_vw, g_vh, g_page_rgba.data(), g_vw * 4);
    g_page_frame_ver = ver;
    g_page_needs_render = false;
  }
  cui_image_opts opts{};
  opts.width = CUI_FILL;
  opts.height = CUI_FILL;
  cui_image_ex(g_cui.ui, g_page_tex, &opts);
}

/* Render one full frame: CUI toolbar + engine page, into g_cui.buffer.
   Called from WM_TIMER. */
static void render_frame() {
  /* CUI: begin frame, build toolbar, end frame + software render into buffer */
  float dt = cui_ui_begin_frame(g_cui);

  /* Build tab arrays for CUI */
  std::vector<const char*> tab_titles;
  tab_titles.reserve(g_tabs().size());
  for (auto& t : g_tabs()) {
    tab_titles.push_back(t.title.c_str());
  }

  bool any_loading = false;
  for (auto& t : g_tabs()) {
    int st = square_get_state(t.inst);
    if (st != SQ_STATE_IDLE && st != SQ_STATE_READY && st != SQ_STATE_ERROR) any_loading = true;
  }
  g_cui.load_progress = g_tabs().empty() ? 0.f : square_get_progress(g_tabs()[g_active()].inst);

  bool can_back = !g_tabs().empty() && g_tabs()[g_active()].can_back();
  bool can_forward = !g_tabs().empty() && g_tabs()[g_active()].can_forward();

  // Favicons: mirror each tab's icon pixels into the toolbar so the tab strip
  // can draw them. The UI module owns texture creation and drops entries past
  // the tab count, so this only grows the vector. get_favicon_version() is a
  // cheap counter, so pixels are copied only when the icon actually changed.
  if (g_cui.tab_favicons.size() < g_tabs().size())
    g_cui.tab_favicons.resize(g_tabs().size());
  for (size_t i = 0; i < g_tabs().size(); i++) {
    CUIBrowserUI::TabFavicon& f = g_cui.tab_favicons[i];
    uint64_t ver = get_favicon_version(g_tabs()[i].inst);
    if (ver == f.ver) continue;
    f.ver = ver;
    int fw = 0, fh = 0;
    int need = get_favicon(g_tabs()[i].inst, nullptr, 0, &fw, &fh);
    if (need <= 0) { f.rgba.clear(); f.w = f.h = 0; continue; }
    std::vector<uint8_t> pix((size_t)need);
    int got = get_favicon(g_tabs()[i].inst, pix.data(), (size_t)need, &fw, &fh);
    if (got != need || fw <= 0 || fh <= 0) { f.rgba.clear(); f.w = f.h = 0; continue; }
    f.rgba.swap(pix);
    f.w = fw;
    f.h = fh;
  }

  CUIToolbarAction act = cui_ui_toolbar(g_cui,
                                        (int)g_tabs().size(),
                                        tab_titles.data(),
                                        g_active(),
                                        any_loading,
                                        can_back,
                                        can_forward);

  /* Handle CUI toolbar actions */
  if (act == CUI_ACTION_NAVIGATE) {
    ui_navigate_current();
  } else if (act == CUI_ACTION_BACK) {
    tab_go(-1);
  } else if (act == CUI_ACTION_FORWARD) {
    tab_go(1);
  } else if (act == CUI_ACTION_RELOAD) {
    tab_reload();
  } else if (act == CUI_ACTION_NEW_TAB) {
    tab_new();
  } else if (act == CUI_ACTION_TAB_CLOSED && g_cui.tab_close_index != (size_t)-1) {
    tab_close(g_cui.tab_close_index);
  } else if (act == CUI_ACTION_TAB_SWITCHED && g_cui.tab_switch_index != (size_t)-1) {
    tab_activate(g_cui.tab_switch_index);
  } else if (act == CUI_ACTION_SETTINGS) {
    ui_navigate("browser:settings");
  }

  /* Poll tab states, URLs, titles */
  for (size_t i = 0; i < g_tabs().size(); i++) {
    Tab& t = g_tabs()[i];
    int st = square_get_state(t.inst);
    bool state_changed = (st != t.last_state);
    if (state_changed) t.last_state = st;
    const char* cur = square_get_url(t.inst);
    std::string cu = (cur && *cur) ? cur : "";
    if (!cu.empty() && cu != t.url && cu != t.stale_url) {
      if (t.pending_replace && !t.history.empty()) {
        t.history[t.hpos] = cu;
        t.pending_replace = false;
      } else if (t.history.empty() || t.history[t.hpos] != cu) {
        t.push_history(cu);
      }
      t.url = cu;
    }
    if (state_changed && (st == SQ_STATE_READY || st == SQ_STATE_ERROR)) {
      const char* title = square_get_title(t.inst);
      if (title && *title) t.title = title;
      t.pending_replace = false;
    }
    if (i == g_active() && !g_cui.addr_focused && !t.url.empty() &&
        std::string(g_cui.address) != t.url) {
      strncpy(g_cui.address, t.url.c_str(), sizeof(g_cui.address) - 1);
      g_cui.address[sizeof(g_cui.address) - 1] = '\0';
    }
  }

  render_page_node();
  cui_ui_render(g_cui);
  square_telemetry_tick();
}

/* Cursor for the toolbar: CUI asks for one while it builds the frame. */
static HCURSOR toolbar_cursor() {
  switch (g_cui.ui ? cui_get_cursor(g_cui.ui) : CUI_CURSOR_ARROW) {
    case CUI_CURSOR_HAND: return LoadCursor(nullptr, IDC_HAND);
    case CUI_CURSOR_TEXT: return LoadCursor(nullptr, IDC_IBEAM);
    case CUI_CURSOR_RESIZE_EW: return LoadCursor(nullptr, IDC_SIZEWE);
    case CUI_CURSOR_RESIZE_NS: return LoadCursor(nullptr, IDC_SIZENS);
    case CUI_CURSOR_MOVE: return LoadCursor(nullptr, IDC_SIZEALL);
    case CUI_CURSOR_NOT_ALLOWED: return LoadCursor(nullptr, IDC_NO);
    default: return LoadCursor(nullptr, IDC_ARROW);
  }
}

/* Cursor for the page: the engine says arrow, hand or I-beam. */
static HCURSOR page_cursor(float x, float y) {
  square_instance* inst = g_cur_inst();
  if (!inst) return LoadCursor(nullptr, IDC_ARROW);
  switch (square_cursor_at(inst, x, y)) {
    case 1: return LoadCursor(nullptr, IDC_HAND);
    case 2: return LoadCursor(nullptr, IDC_IBEAM);
    case 3: return LoadCursor(nullptr, IDC_WAIT);
    case 4: return LoadCursor(nullptr, IDC_CROSS);
    case 5: return LoadCursor(nullptr, IDC_SIZEALL);
    case 6: return LoadCursor(nullptr, IDC_NO);
    case 7: return LoadCursor(nullptr, IDC_SIZEWE);
    case 8: return LoadCursor(nullptr, IDC_SIZENS);
    case 9: return LoadCursor(nullptr, IDC_HELP);
    default: return LoadCursor(nullptr, IDC_ARROW);
  }
}

static void update_pointer_cursor() {
  if (!g_hwnd) return;
  POINT pt;
  if (!GetCursorPos(&pt)) return;
  ScreenToClient(g_hwnd, &pt);
  if (g_cui.more_menu_open || pt.y < toolbar_px())
    SetCursor(toolbar_cursor());
  else if (pt.y >= 0 && pt.x >= 0 && pt.x < g_vw)
    SetCursor(page_cursor((float)pt.x, (float)(pt.y - toolbar_px())));
  else
    SetCursor(LoadCursor(nullptr, IDC_ARROW));
}

static void repaint_now() {
  render_frame();
  InvalidateRect(g_hwnd, nullptr, FALSE);
}

/* Repaint and update the cursor as soon as the pointer moves. A short settle
   timer keeps polling for the engine's updated :hover frame and cursor reply
   for a moment, so they show up immediately instead of waiting for the 90 ms
   background tick. */
static void frame_on_pointer_move() {
  if (!g_hwnd) return;
  DWORD now = GetTickCount();
  g_last_pointer_activity = now;
  update_pointer_cursor();
  static ULONGLONG last_render = 0;
  if (!last_render || now - last_render >= 8) {
    last_render = now;
    repaint_now();
  }
  SetTimer(g_hwnd, kTimerPointer, 8, nullptr);
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_CREATE: {
      g_hwnd = hwnd;
      SetWindowLongPtr(hwnd, GWLP_USERDATA, (LONG_PTR)g_cur_inst());
      g_dpi_scale = win_dpi_scale(hwnd);
      for (auto& t : g_tabs()) square_set_hidpi_scale_factor(t.inst, g_dpi_scale);
      ui_apply_font();
      SetTimer(hwnd, kTimerTick, 90, nullptr);
      SetFocus(hwnd);
      cui_ui_init(g_cui);
      ui_set_cui_clipboard();
      RECT rc;
      GetClientRect(hwnd, &rc);
      cui_ui_resize(g_cui, rc.right, rc.bottom);
      g_vw = rc.right;
      g_vh = std::max(50, (int)rc.bottom - toolbar_px());
      ui_apply_scale(hwnd);
      ui_navigate(g_startup_url);
      return 0;
    }
    case WM_SIZE: {
      int w = LOWORD(lp), h = HIWORD(lp);
      g_vw = w;
      g_vh = std::max(50, h - toolbar_px());
      for (auto& t : g_tabs()) square_set_viewport(t.inst, g_vw, g_vh);
      cui_ui_resize(g_cui, w, h);
      ui_ensure_dib(w, h);
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }
    case WM_DPICHANGED: {
      g_dpi_scale = (float)HIWORD(wp) / 96.0f;
      if (g_dpi_scale < 1.0f) g_dpi_scale = 1.0f;
      for (auto& t : g_tabs()) square_set_hidpi_scale_factor(t.inst, g_dpi_scale);
      RECT* r = (RECT*)lp;
      if (r) SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left,
                          r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
      ui_apply_scale(hwnd);
      return 0;
    }
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC dc = BeginPaint(hwnd, &ps);
      /* Copy CUI+engine buffer to DIB, then blit to window */
      if (g_cui.buffer && g_dib_bits && g_cui.buffer_w > 0 && g_cui.buffer_h > 0) {
        ui_ensure_dib(g_cui.buffer_w, g_cui.buffer_h);
        memcpy(g_dib_bits, g_cui.buffer,
               (size_t)g_cui.buffer_w * g_cui.buffer_h * 4);
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP old = (HBITMAP)SelectObject(mem, g_dib);
        BitBlt(dc, 0, 0, g_cui.buffer_w, g_cui.buffer_h, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old);
        DeleteDC(mem);
      }
      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_TIMER: {
      if (wp == kTimerPointer) {
        if ((DWORD)(GetTickCount() - g_last_pointer_activity) > 150) {
          KillTimer(hwnd, kTimerPointer);
          return 0;
        }
        repaint_now();
        update_pointer_cursor();
        return 0;
      }
      render_frame();
      ui_apply_scale(hwnd);
      update_pointer_cursor();
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }
    case WM_MOUSEWHEEL: {
      POINT pt = {(short)LOWORD(lp), (short)HIWORD(lp)};
      ScreenToClient(hwnd, &pt);
      int delta = (int)GET_WHEEL_DELTA_WPARAM(wp);
      if (g_cui.more_menu_open) {
        cui_ui_input_scroll(g_cui, 0, delta);
        return 0;
      }
      if (pt.y < toolbar_px()) {
        if (!g_tabs().empty()) {
          size_t n = g_tabs().size();
          size_t next = delta > 0 ? (g_active() + n - 1) % n : (g_active() + 1) % n;
          tab_activate(next);
        }
        return 0;
      }
      int pw = 0, ph = 0;
      square_get_page_size(g_cur_inst(), &pw, &ph);
      int scroll_max = ph - g_vh;
      if (scroll_max < 0) scroll_max = 0;
      g_scroll_y -= delta;
      if (g_scroll_y < 0) g_scroll_y = 0;
      if (g_scroll_y > scroll_max) g_scroll_y = scroll_max;
      square_set_scroll(g_cur_inst(), g_scroll_y);
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }
    case WM_MOUSEMOVE: {
      float x = (float)(short)LOWORD(lp), y = (float)(short)HIWORD(lp);
      if (g_cui.more_menu_open || cui_ui_is_over_toolbar(g_cui, x, y)) {
        /* Leaving the page: drop its hover style so no element stays lit. */
        if (g_pointer_in_page && g_cur_inst()) {
          g_pointer_in_page = false;
          square_send_mouse_leave(g_cur_inst());
        }
        cui_ui_input_mouse_move(g_cui, x, y);
      } else if (y >= (float)toolbar_px()) {
        g_pointer_in_page = true;
        square_send_mouse_move(g_cur_inst(), x, y - (float)toolbar_px());
      }
      /* Ask for WM_MOUSELEAVE so the page hover clears when the pointer leaves. */
      TRACKMOUSEEVENT tme;
      memset(&tme, 0, sizeof tme);
      tme.cbSize = sizeof tme;
      tme.dwFlags = TME_LEAVE;
      tme.hwndTrack = hwnd;
      TrackMouseEvent(&tme);
      frame_on_pointer_move();
      return 0;
    }
    case WM_SETCURSOR: {
      if (LOWORD(lp) != HTCLIENT) break;   /* not over our content */
      update_pointer_cursor();
      return TRUE;
    }
    case WM_MOUSELEAVE: {
      if (g_pointer_in_page && g_cur_inst()) {
        g_pointer_in_page = false;
        square_send_mouse_leave(g_cur_inst());
      }
      cui_ui_input_mouse_leave(g_cui);
      frame_on_pointer_move();
      return 0;
    }
    case WM_LBUTTONDOWN: {
      float x = (float)(short)LOWORD(lp), y = (float)(short)HIWORD(lp);
      if (g_cui.more_menu_open) {
        cui_ui_input_mouse_button(g_cui, 1, true);
        SetCapture(hwnd);
      } else if (y >= (float)toolbar_px()) {
        /* The page takes the keyboard away from the address bar. */
        g_cui.addr_focused = false;
        cui_ui_blur(g_cui);
        if (square_scrollbar_hit(g_cur_inst(), (int)x)) {
          SetFocus(hwnd);
          SetCapture(hwnd);
          square_scrollbar_drag(g_cur_inst(), (int)(y - (float)toolbar_px()));
          return 0;
        }
        square_send_mouse_down(g_cur_inst(), x, y - (float)toolbar_px(), 0);
      } else {
        /* A click anywhere in the toolbar makes the address bar the typing target. */
        g_cui.addr_focused = true;
        cui_ui_input_mouse_button(g_cui, 1, true);
      }
      break;
    }
    case WM_LBUTTONUP: {
      float x = (float)(short)LOWORD(lp), y = (float)(short)HIWORD(lp);
      if (g_cui.more_menu_open || cui_ui_is_over_toolbar(g_cui, x, y)) {
        cui_ui_input_mouse_button(g_cui, 1, false);
        ReleaseCapture();
      } else if (y >= (float)toolbar_px()) {
        SetFocus(hwnd);
        square_send_click(g_cur_inst(), x, y - (float)toolbar_px(), 0);
      }
      return 0;
    }
    case WM_CONTEXTMENU: {
      return 0;
    }
    case WM_KEYDOWN: {
      bool ctrl = ctrl_down(), shift = shift_down(), alt = alt_down();
      if (ctrl && wp == 'T') {
        if (shift) tab_reopen(); else tab_new();
        return 0;
      }
      if (ctrl && wp == 'W') { tab_close(g_active()); return 0; }
      if (ctrl && wp == VK_TAB) {
        if (!g_tabs().empty()) {
          size_t n = g_tabs().size();
          tab_activate(shift ? (g_active() + n - 1) % n : (g_active() + 1) % n);
        }
        return 0;
      }
      if (ctrl && wp >= '1' && wp <= '9') {
        if (!g_tabs().empty()) {
          size_t idx = wp == '9' ? g_tabs().size() - 1 : (size_t)(wp - '1');
          if (idx < g_tabs().size()) tab_activate(idx);
        }
        return 0;
      }
      if ((ctrl && wp == 'R') || wp == VK_F5) { tab_reload(); return 0; }
      if (alt && wp == VK_LEFT) { tab_go(-1); return 0; }
      if (alt && wp == VK_RIGHT) { tab_go(1); return 0; }
      if ((ctrl && wp == 'L') || (alt && wp == 'D') || wp == VK_F6) {
        g_cui.addr_focused = true;
        return 0;
      }
      if (wp == VK_ESCAPE && g_cui.addr_focused) {
        g_cui.addr_focused = false;
        cui_ui_blur(g_cui);
        return 0;
      }
      if (ctrl && wp == 'V' && !g_cui.addr_focused) {
        g_cui.addr_focused = true;
        /* paste handled by CUI input text */
        return 0;
      }
      if (!g_cui.addr_focused) {
        int mods = (shift ? 1 : 0) | (ctrl ? 2 : 0) | (alt ? 4 : 0);
        if (wp == VK_TAB) {
          int prevented = square_send_key(g_cur_inst(), (int)wp, 1, mods);
          if (!prevented) square_focus_next(g_cur_inst(), shift ? 1 : 0);
        } else {
          square_send_key(g_cur_inst(), (int)wp, 1, mods);
        }
        return 0;
      }

      /* Address bar focused: send the virtual key to CUI (it maps VK -> CUI key). */
      cui_ui_input_key(g_cui, (int)wp, true, (shift ? 1 : 0) | (ctrl ? 2 : 0) | (alt ? 4 : 0));
      return 0;
    }
    case WM_KEYUP: {
      /* A released modifier must clear the modifier state CUI holds, or a
         later Ctrl+A is read as Ctrl still down. */
      bool ctrl = ctrl_down(), shift = shift_down(), alt = alt_down();
      if (wp == VK_CONTROL) ctrl = false;
      if (wp == VK_SHIFT) shift = false;
      if (wp == VK_MENU) alt = false;
      if (!ctrl && !shift && !alt && wp >= '1' && wp <= '4')
        return 0;
      int mods = (shift ? 1 : 0) | (ctrl ? 2 : 0) | (alt ? 4 : 0);
      if (g_cui.addr_focused) {
        cui_ui_input_key(g_cui, (int)wp, false, mods);
      } else if (g_cur_inst()) {
        square_send_key(g_cur_inst(), (int)wp, 0, mods);
      }
      break;
    }
    case WM_CHAR: {
      if (!g_cui.addr_focused) break;
      wchar_t ch = (wchar_t)wp;
      if (ch >= 32 && ch != 0x7f) {
        char enc[4];
        int n;
        if (ch < 0x80) { enc[0] = (char)ch; n = 1; }
        else if (ch < 0x800) {
          enc[0] = (char)(0xC0 | (ch >> 6));
          enc[1] = (char)(0x80 | (ch & 0x3F));
          n = 2;
        } else {
          enc[0] = (char)(0xE0 | (ch >> 12));
          enc[1] = (char)(0x80 | ((ch >> 6) & 0x3F));
          enc[2] = (char)(0x80 | (ch & 0x3F));
          n = 3;
        }
        cui_ui_input_text(g_cui, std::string(enc, n).c_str());
      }
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;
    case WM_DESTROY:
      KillTimer(hwnd, kTimerTick);
      KillTimer(hwnd, kTimerPointer);
      if (g_page_tex && g_cui.ui) { cui_image_destroy(g_cui.ui, g_page_tex); g_page_tex = 0; }
      cui_ui_shutdown(g_cui);
      if (g_dib) { DeleteObject(g_dib); g_dib = nullptr; }
      if (g_bg_brush) { DeleteObject(g_bg_brush); g_bg_brush = nullptr; }
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

int run_win32(square_instance* inst, const std::string& url, int vw, int vh) {
  enable_dpi_awareness();
  Tab t0;
  t0.inst = inst;
  g_tabs().push_back(t0);
  g_startup_url = url;

  g_bg_brush = CreateSolidBrush(RGB(0x10, 0x1a, 0x24));
  WNDCLASSW wc;
  memset(&wc, 0, sizeof(wc));
  wc.lpfnWndProc = wnd_proc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"SquareBrowserWnd";
  wc.style = CS_DBLCLKS;
  wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  wc.hbrBackground = g_bg_brush;
  wc.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
  RegisterClassW(&wc);

  RECT r = {0, 0, vw, vh + (int)kToolbarHeight};
  AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
  HWND hwnd = CreateWindowW(wc.lpszClassName, L"Square Browser", WS_OVERLAPPEDWINDOW,
                            CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top,
                            nullptr, nullptr, wc.hInstance, nullptr);
  if (!hwnd) return 3;
  g_hwnd = hwnd;
  ShowWindow(hwnd, SW_SHOW);
  UpdateWindow(hwnd);

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  return 0;
}

#endif /* _WIN32 */

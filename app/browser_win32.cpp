
#ifdef _WIN32

#ifndef UNICODE
#  define UNICODE
#endif
#ifndef _UNICODE
#  define _UNICODE
#endif
#include <windows.h>
#include <shellapi.h>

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

#ifndef GET_WHEEL_DELTA_WPARAM
#  define GET_WHEEL_DELTA_WPARAM(w) ((short)HIWORD(w))
#endif

#define TOOLBAR_H ui_px(68)
#define TAB_STRIP_H ui_px(30)
#define TAB_Y ui_px(4)
#define TAB_H ui_px(26)
#define TAB_W ui_tab_width()
#define TAB_GAP ui_px(4)
#define TAB_PAD_L ui_px(8)
#define ADDR_X ui_px(88)
#define ADDR_Y ui_px(33)
#define ADDR_H ui_px(28)
#define ADDR_PAD_R ui_px(12)
#define GEAR_W ui_px(28)
#define GEAR_GAP ui_px(6)
#define NAV_BTN_W ui_px(24)
#define NAV_GAP ui_px(2)
#define NAV_Y ui_px(35)
#define NAV_H ui_px(24)
#define TIMER_PAINT 1
#define CMD_ADDR_CUT 101
#define CMD_ADDR_COPY 102
#define CMD_ADDR_PASTE 103
#define CMD_ADDR_DELETE 104
#define CMD_ADDR_PASTE_GO 105
#define CMD_ADDR_SELECT_ALL 106

struct Tab {
  square_instance* inst = nullptr;
  std::string title = "New Tab";
  std::string url;
  int last_state = -1;
  /* per-tab navigation history (Back / Forward) */
  std::vector<std::string> history;
  size_t hpos = 0;
  bool pending_replace = false; /* next READY replaces history[hpos] (redirect) */
  std::string stale_url; /* engine URL at navigation start; ignored by the
                            poll until the new document's URL replaces it */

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

struct BrowserUI {
  HWND hwnd = nullptr;
  HBRUSH bg_brush = nullptr;
  HFONT font = nullptr;
  HBITMAP dib = nullptr;
  uint8_t* dib_bits = nullptr;
  int dib_w = 0, dib_h = 0;
  /* off-screen back buffer: the whole window is drawn here, then one
   * BitBlt puts it on screen, so nothing is ever painted twice */
  HDC back_dc = nullptr;
  HBITMAP back_bmp = nullptr;
  int back_w = 0, back_h = 0;
  bool last_caret_on = false; /* last drawn caret phase (blink sync) */
  int vw = 0, vh = 0;
  double ui_scale = 1.0;
  int last_state = -1;
  int last_repaint_tick = 0;
  int scroll_y = 0;
  bool drag_sb = false;
  /* tabs */
  std::vector<Tab> tabs;
  size_t active = 0;
  /* address field */
  std::string address;
  bool addr_focused = true;
  size_t caret = 0;
  size_t sel_a = 0, sel_b = 0; /* byte offsets; selection active when a != b */
  bool addr_dragging = false;
  size_t addr_anchor = 0;
  std::string last_closed_url; /* for Ctrl+Shift+T */
};

static BrowserUI g_ui;

static int ui_px(int v) { return (int)std::lround((double)v * g_ui.ui_scale); }

static int ui_tab_width() {
  int base = ui_px(220);
  if (g_ui.vw <= 0) return base;
  int n = (int)g_ui.tabs.size() + 1;
  int avail = g_ui.vw - ui_px(8) - ui_px(26);
  int fit = (avail - (n - 1) * ui_px(4)) / n;
  int minw = ui_px(34);
  if (fit < minw) fit = minw;
  return fit < base ? fit : base;
}

static Tab& cur_tab() { return g_ui.tabs[g_ui.active]; }
static square_instance* cur_inst() { return g_ui.tabs.empty() ? nullptr : g_ui.tabs[g_ui.active].inst; }

static RECT addr_rect(HWND hwnd); /* defined below */
static void tab_new();          /* defined below */

static void addr_clear_sel() { g_ui.sel_a = g_ui.sel_b = 0; }
static void addr_caret_end() {
  g_ui.caret = g_ui.address.size();
  addr_clear_sel();
}
static void addr_select_all() { g_ui.sel_a = 0; g_ui.sel_b = g_ui.address.size(); }
static bool addr_has_sel() { return g_ui.sel_a != g_ui.sel_b; }
static void addr_delete_sel() {
  size_t a = std::min(g_ui.sel_a, g_ui.sel_b), b = std::max(g_ui.sel_a, g_ui.sel_b);
  if (a == b) return;
  g_ui.address.erase(a, b - a);
  g_ui.caret = a;
  addr_clear_sel();
}
static void addr_insert(const std::string& t) {
  if (addr_has_sel()) {
    addr_delete_sel();
  }
  g_ui.address.insert(g_ui.caret, t);
  g_ui.caret += t.size();
}

/* UTF-8 aware caret movement / selection */
static size_t addr_prev_pos(size_t p) {
  if (p == 0) return 0;
  p--;
  while (p > 0 && ((unsigned char)g_ui.address[p] & 0xC0) == 0x80) p--;
  return p;
}
static size_t addr_next_pos(size_t p) {
  size_t n = g_ui.address.size();
  if (p >= n) return n;
  p++;
  while (p < n && ((unsigned char)g_ui.address[p] & 0xC0) == 0x80) p++;
  return p;
}
static size_t addr_prev_word(size_t p) {
  while (p > 0 && isspace((unsigned char)g_ui.address[p - 1])) p = addr_prev_pos(p);
  while (p > 0 && !isspace((unsigned char)g_ui.address[p - 1])) p = addr_prev_pos(p);
  return p;
}
static size_t addr_next_word(size_t p) {
  size_t n = g_ui.address.size();
  while (p < n && isspace((unsigned char)g_ui.address[p])) p = addr_next_pos(p);
  while (p < n && !isspace((unsigned char)g_ui.address[p])) p = addr_next_pos(p);
  return p;
}
static void addr_set_caret(size_t p, bool extend) {
  if (p > g_ui.address.size()) p = g_ui.address.size();
  if (extend) {
    if (!addr_has_sel()) g_ui.sel_a = g_ui.caret;
    g_ui.caret = p;
    g_ui.sel_b = p;
  } else {
    g_ui.caret = p;
    addr_clear_sel();
  }
}
static void addr_delete_forward() {
  if (addr_has_sel()) {
    addr_delete_sel();
  } else if (g_ui.caret < g_ui.address.size()) {
    g_ui.address.erase(g_ui.caret, addr_next_pos(g_ui.caret) - g_ui.caret);
  }
}
static void addr_delete_word_back() {
  if (addr_has_sel()) {
    addr_delete_sel();
  } else if (g_ui.caret > 0) {
    size_t a = addr_prev_word(g_ui.caret);
    g_ui.address.erase(a, g_ui.caret - a);
    g_ui.caret = a;
  }
}
static std::wstring utf8_to_wide(const std::string& s) {
  if (s.empty()) return std::wstring();
  int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
  if (n <= 0) return std::wstring();
  std::wstring w((size_t)n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
  return w;
}
/* map a viewport x coordinate to a UTF-8 byte offset in the address text */
static size_t addr_index_from_x(HWND hwnd, int px) {
  if (g_ui.address.empty()) return 0;
  HDC dc = GetDC(hwnd);
  HGDIOBJ oldf = SelectObject(dc, g_ui.font);
  RECT field = addr_rect(hwnd);
  int tx = field.left + ui_px(34);
  std::wstring wt = utf8_to_wide(g_ui.address);
  int len = (int)wt.size();
  std::vector<int> cum((size_t)len + 1, 0);
  SIZE full;
  full.cx = full.cy = 0;
  if (len > 0) {
    std::vector<int> raw((size_t)len, 0);
    GetTextExtentExPointW(dc, wt.c_str(), len, 0x7fffffff, nullptr, raw.data(), &full);
    for (int i = 0; i < len; i++) cum[(size_t)i + 1] = raw[(size_t)i];
    cum[(size_t)len] = full.cx;
  }
  int avail = field.right - ui_px(10) - tx;
  int x = tx;
  if (full.cx > avail) x = field.right - ui_px(10) - full.cx;
  int rel = px - x;
  int best = 0, bestd = 0x7fffffff;
  for (int i = 0; i <= len; i++) {
    int d = rel - cum[(size_t)i];
    if (d < 0) d = -d;
    if (d < bestd) { bestd = d; best = i; }
  }
  SelectObject(dc, oldf);
  ReleaseDC(hwnd, dc);
  if (best <= 0) return 0;
  return (size_t)WideCharToMultiByte(CP_UTF8, 0, wt.c_str(), best, nullptr, 0, nullptr, nullptr);
}

/* off-screen window buffer, recreated only when the client size changes */
static bool ui_ensure_back(HDC dc, int w, int h) {
  if (g_ui.back_dc && g_ui.back_bmp && g_ui.back_w == w && g_ui.back_h == h) return true;
  if (g_ui.back_dc) { DeleteDC(g_ui.back_dc); g_ui.back_dc = nullptr; }
  if (g_ui.back_bmp) { DeleteObject(g_ui.back_bmp); g_ui.back_bmp = nullptr; }
  g_ui.back_dc = CreateCompatibleDC(dc);
  if (!g_ui.back_dc) return false;
  g_ui.back_bmp = CreateCompatibleBitmap(dc, w, h);
  if (!g_ui.back_bmp) {
    DeleteDC(g_ui.back_dc);
    g_ui.back_dc = nullptr;
    return false;
  }
  SelectObject(g_ui.back_dc, g_ui.back_bmp);
  g_ui.back_w = w;
  g_ui.back_h = h;
  return true;
}

static void ui_ensure_dib(int w, int h) {
  if (g_ui.dib && g_ui.dib_w == w && g_ui.dib_h == h) return;
  if (g_ui.dib) { DeleteObject(g_ui.dib); g_ui.dib = nullptr; }
  BITMAPINFO bi;
  memset(&bi, 0, sizeof(bi));
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = w;
  bi.bmiHeader.biHeight = -h; /* top-down */
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  HDC dc = GetDC(nullptr);
  g_ui.dib = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&g_ui.dib_bits, nullptr, 0);
  ReleaseDC(nullptr, dc);
  g_ui.dib_w = w;
  g_ui.dib_h = h;
}

static void ui_apply_font() {
  if (g_ui.font) DeleteObject(g_ui.font);
  g_ui.font = CreateFontW(ui_px(16), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                          DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                          CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
}

static void ui_apply_scale(HWND hwnd) {
  const char* v = square_get_setting(nullptr, "ui.scale");
  double s = v ? std::atof(v) : 1.0;
  if (!(s >= 1.0)) s = 1.0;
  if (s > 5.0) s = 5.0;
  if (std::fabs(s - g_ui.ui_scale) < 0.001) return;
  g_ui.ui_scale = s;
  ui_apply_font();
  RECT rc;
  GetClientRect(hwnd, &rc);
  g_ui.vw = rc.right;
  g_ui.vh = std::max(50, (int)rc.bottom - TOOLBAR_H);
  for (auto& t : g_ui.tabs) square_set_viewport(t.inst, g_ui.vw, g_ui.vh);
  InvalidateRect(hwnd, nullptr, FALSE);
}

static std::string trim_ws(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && isspace((unsigned char)s[a])) a++;
  while (b > a && isspace((unsigned char)s[b - 1])) b--;
  return s.substr(a, b - a);
}
static bool has_scheme(const std::string& s) {
  /* "://" only counts at the start, as "<scheme>://": a query such as
   * "example.com/?u=https://x" must not be mistaken for a schemed URL. */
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
/* file path / host / search query -> loadable URL */
static std::string normalize_url(const std::string& in) {
  std::string url = trim_ws(in);
  if (url.empty() || has_scheme(url)) return url;
  FILE* f = fopen(url.c_str(), "rb");
  if (f) {
    fclose(f);
    char full[_MAX_PATH];
    _fullpath(full, url.c_str(), _MAX_PATH);
    return std::string("file:///") + full;
  }
  if (looks_like_host(url)) {
    /* localhost / 127.x dev servers speak plain http */
    if (url.rfind("localhost", 0) == 0 || url.rfind("127.", 0) == 0 || url.rfind("::1", 0) == 0)
      return "http://" + url;
    return "https://" + url;
  }
  /* not a URL: hand it to a search engine */
  return "https://duckduckgo.com/?q=" + url_encode(url);
}

static void ui_navigate(const std::string& url_in) {
  if (!cur_inst()) return;
  std::string url = normalize_url(url_in);
  if (url.empty()) return;
  Tab& t = cur_tab();
  { const char* s = square_get_url(t.inst); t.stale_url = s ? s : ""; }
  t.url = url;
  t.push_history(url);
  t.pending_replace = true; /* a redirect on this load updates this entry */
  g_ui.addr_focused = false; /* committed navigation: field follows the page */
  g_ui.address = url;
  addr_caret_end();
  square_load_url(t.inst, url.c_str());
}

static void ui_navigate_current() { ui_navigate(g_ui.address); }

static void tab_go(int delta) {
  if (g_ui.tabs.empty()) return;
  Tab& t = cur_tab();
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
  g_ui.address = t.url;
  addr_caret_end();
  g_ui.addr_focused = false;
  square_load_url(t.inst, t.url.c_str());
  RECT tb = {0, 0, g_ui.vw, TOOLBAR_H};
  InvalidateRect(g_ui.hwnd, &tb, FALSE);
}

static void tab_reload() {
  if (g_ui.tabs.empty()) return;
  Tab& t = cur_tab();
  std::string u = t.url.empty() ? normalize_url(g_ui.address) : t.url;
  if (u.empty()) return;
  if (t.url.empty()) {
    t.url = u;
    t.push_history(u);
    t.pending_replace = true;
  }
  square_load_url(t.inst, u.c_str());
}

static void tab_reopen() {
  if (g_ui.last_closed_url.empty()) return;
  std::string u = g_ui.last_closed_url;
  tab_new();
  ui_navigate(u);
}

static void tab_activate(size_t i) {
  if (i >= g_ui.tabs.size()) return;
  g_ui.active = i;
  g_ui.address = g_ui.tabs[i].url;
  addr_caret_end();
  g_ui.addr_focused = false;
  RECT tb = {0, 0, g_ui.vw, TOOLBAR_H};
  RECT page = {0, TOOLBAR_H, g_ui.vw, TOOLBAR_H + g_ui.vh};
  InvalidateRect(g_ui.hwnd, &tb, FALSE);
  InvalidateRect(g_ui.hwnd, &page, FALSE);
}

static void tab_new() {
  Tab t;
  t.inst = square_create();
  g_ui.tabs.push_back(t);
  tab_activate(g_ui.tabs.size() - 1);
  g_ui.addr_focused = true;
  addr_caret_end();
  /* blank page until the user navigates */
  square_load_html(t.inst, "<html><body></body></html>", "about:blank");
}

static void tab_close(size_t i) {
  if (i >= g_ui.tabs.size()) return;
  square_instance* dead = g_ui.tabs[i].inst;
  if (!g_ui.tabs[i].url.empty()) g_ui.last_closed_url = g_ui.tabs[i].url;
  /* tear the engine down off the UI thread so the window stays responsive */
  std::thread([dead]() { square_destroy(dead); }).detach();
  g_ui.tabs.erase(g_ui.tabs.begin() + (long)i);
  if (g_ui.tabs.empty()) {
    DestroyWindow(g_ui.hwnd); /* closing the last tab closes the window */
    return;
  }
  if (g_ui.active >= g_ui.tabs.size()) g_ui.active = g_ui.tabs.size() - 1;
  else if (g_ui.active > i) g_ui.active--;
  tab_activate(g_ui.active);
}

static RECT nav_rect(int i) {
  int x = ui_px(8) + i * (NAV_BTN_W + NAV_GAP);
  RECT r = {x, NAV_Y, x + NAV_BTN_W, NAV_Y + NAV_H};
  return r;
}

static RECT addr_rect(HWND hwnd) {
  RECT rc;
  GetClientRect(hwnd, &rc);
  RECT r = {ADDR_X, ADDR_Y, rc.right - ADDR_PAD_R - GEAR_W - GEAR_GAP, ADDR_Y + ADDR_H};
  return r;
}

static RECT gear_rect(HWND hwnd) {
  RECT rc;
  GetClientRect(hwnd, &rc);
  RECT r = {rc.right - ADDR_PAD_R - GEAR_W, ADDR_Y, rc.right - ADDR_PAD_R,
            ADDR_Y + ADDR_H};
  return r;
}

static RECT tab_rect(size_t i) {
  RECT r = {TAB_PAD_L + (int)i * (TAB_W + TAB_GAP), TAB_Y,
            TAB_PAD_L + (int)i * (TAB_W + TAB_GAP) + TAB_W, TAB_Y + TAB_H};
  return r;
}

static bool ctrl_down() { return (GetKeyState(VK_CONTROL) & 0x8000) != 0; }
static bool shift_down() { return (GetKeyState(VK_SHIFT) & 0x8000) != 0; }
static bool alt_down() { return (GetKeyState(VK_MENU) & 0x8000) != 0; }

/* clipboard read/write for the address field */
static bool ui_copy_to_clipboard(HWND hwnd, const std::string& utf8) {
  if (!OpenClipboard(hwnd)) return false;
  EmptyClipboard();
  int wn = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
  HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (size_t)wn * sizeof(wchar_t));
  if (h) {
    wchar_t* p = (wchar_t*)GlobalLock(h);
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, p, wn);
    GlobalUnlock(h);
    SetClipboardData(CF_UNICODETEXT, h);
  }
  CloseClipboard();
  return h != nullptr;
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
        out.resize(n - 1);
        WideCharToMultiByte(CP_UTF8, 0, p, -1, &out[0], n, nullptr, nullptr);
        /* strip a trailing CR from CRLF pastes */
        while (!out.empty() && (out.back() == '\r' || out.back() == '\n')) out.pop_back();
      }
      GlobalUnlock(h);
    }
  }
  CloseClipboard();
  return out;
}
static std::string addr_selected_text() {
  size_t a = std::min(g_ui.sel_a, g_ui.sel_b), b = std::max(g_ui.sel_a, g_ui.sel_b);
  return a < b ? g_ui.address.substr(a, b - a) : g_ui.address;
}
static void addr_paste(HWND hwnd) {
  std::string text = ui_paste_from_clipboard(hwnd);
  if (text.empty()) return;
  addr_insert(text);
  RECT tb = {0, 0, g_ui.vw, TOOLBAR_H};
  InvalidateRect(hwnd, &tb, FALSE);
}

/* right-click menu for the address field */
static void addr_context_menu(HWND hwnd, POINT screen) {
  RECT field = addr_rect(hwnd);
  POINT pt = screen;
  ScreenToClient(hwnd, &pt);
  if (!PtInRect(&field, pt)) return;
  g_ui.addr_focused = true;
  bool sel = addr_has_sel();
  HMENU m = CreatePopupMenu();
  AppendMenuW(m, MF_STRING | (sel ? MF_ENABLED : MF_GRAYED), CMD_ADDR_CUT, L"Cut");
  AppendMenuW(m, MF_STRING | (sel ? MF_ENABLED : MF_GRAYED), CMD_ADDR_COPY, L"Copy");
  AppendMenuW(m, MF_STRING, CMD_ADDR_PASTE, L"Paste");
  AppendMenuW(m, MF_STRING | (sel ? MF_ENABLED : MF_GRAYED), CMD_ADDR_DELETE, L"Delete");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING, CMD_ADDR_PASTE_GO, L"Paste and Go");
  AppendMenuW(m, MF_STRING, CMD_ADDR_SELECT_ALL, L"Select All");
  int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, screen.x, screen.y, 0, hwnd, nullptr);
  DestroyMenu(m);
  switch (cmd) {
    case CMD_ADDR_CUT:
      ui_copy_to_clipboard(hwnd, addr_selected_text());
      addr_delete_sel();
      break;
    case CMD_ADDR_COPY:
      ui_copy_to_clipboard(hwnd, addr_selected_text());
      break;
    case CMD_ADDR_PASTE:
      addr_paste(hwnd);
      break;
    case CMD_ADDR_DELETE:
      addr_delete_sel();
      break;
    case CMD_ADDR_PASTE_GO:
      addr_paste(hwnd);
      ui_navigate_current();
      break;
    case CMD_ADDR_SELECT_ALL:
      addr_select_all();
      break;
    default:
      break;
  }
  RECT tb = {0, 0, g_ui.vw, TOOLBAR_H};
  InvalidateRect(hwnd, &tb, FALSE);
}

/* Back / Forward / Reload buttons left of the address field */
static void ui_draw_nav(HDC dc) {
  bool back = !g_ui.tabs.empty() && cur_tab().can_back();
  bool fwd = !g_ui.tabs.empty() && cur_tab().can_forward();
  for (int i = 0; i < 3; i++) {
    RECT r = nav_rect(i);
    bool en = i == 0 ? back : (i == 1 ? fwd : true);
    COLORREF col = en ? RGB(0xe6, 0xed, 0xf3) : RGB(0x4a, 0x5a, 0x68);
    HPEN pen = CreatePen(PS_SOLID, std::max(1, ui_px(2)), col);
    HGDIOBJ op = SelectObject(dc, pen);
    HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
    int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
    if (i < 2) {
      /* back arrow points left, forward arrow points right */
      int d = i == 0 ? 1 : -1;
      int a = ui_px(4), b = ui_px(5), c = ui_px(1);
      MoveToEx(dc, cx + a * d, cy, nullptr);
      LineTo(dc, cx - a * d, cy);
      MoveToEx(dc, cx - c * d, cy - b, nullptr);
      LineTo(dc, cx - b * d, cy);
      MoveToEx(dc, cx - c * d, cy + b, nullptr);
      LineTo(dc, cx - b * d, cy);
    } else {
      int a = ui_px(6), b = ui_px(7), c = ui_px(1);
      Ellipse(dc, cx - a, cy - a, cx + a, cy + a);
      MoveToEx(dc, cx + c, cy - b, nullptr);
      LineTo(dc, cx + b, cy - b);
      LineTo(dc, cx + b, cy - c);
    }
    SelectObject(dc, op);
    SelectObject(dc, ob);
    DeleteObject(pen);
  }
}

static void ui_draw_gear(HDC dc) {
  RECT r = gear_rect(g_ui.hwnd);
  int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
  int outer = ui_px(8), inner = std::max(1, ui_px(3)), tooth = ui_px(2);
  HPEN pen = CreatePen(PS_SOLID, std::max(1, ui_px(2)), RGB(0x9a, 0xa8, 0xb4));
  HGDIOBJ op = SelectObject(dc, pen);
  HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
  Ellipse(dc, cx - outer, cy - outer, cx + outer, cy + outer);
  Ellipse(dc, cx - inner, cy - inner, cx + inner, cy + inner);
  const double kPi = 3.14159265358979323846;
  for (int i = 0; i < 8; i++) {
    double a = (double)i * kPi / 4.0;
    int x0 = cx + (int)(std::cos(a) * (outer - ui_px(1)));
    int y0 = cy + (int)(std::sin(a) * (outer - ui_px(1)));
    int x1 = cx + (int)(std::cos(a) * (outer + tooth));
    int y1 = cy + (int)(std::sin(a) * (outer + tooth));
    MoveToEx(dc, x0, y0, nullptr);
    LineTo(dc, x1, y1);
  }
  SelectObject(dc, op);
  SelectObject(dc, ob);
  DeleteObject(pen);
}

/* rounded pill-shaped address field with magnifier glyph, placeholder,
 * selection highlight and blinking caret */
static void ui_draw_address(HDC dc) {
  RECT field = addr_rect(g_ui.hwnd);
  bool focused = g_ui.addr_focused;

  COLORREF fill = focused ? RGB(0x0c, 0x14, 0x1e) : RGB(0x1e, 0x2a, 0x38);
  COLORREF edge = focused ? RGB(0x3a, 0x4a, 0x5c) : RGB(0x1e, 0x2a, 0x38);

  HRGN rgn = CreateRoundRectRgn(field.left, field.top, field.right + 1, field.bottom + 1,
                                ADDR_H, ADDR_H);
  HBRUSH fill_br = CreateSolidBrush(fill);
  FillRgn(dc, rgn, fill_br);
  DeleteObject(fill_br);
  DeleteObject(rgn);
  HPEN pen = CreatePen(PS_SOLID, std::max(1, ui_px(1)), edge);
  HGDIOBJ old_pen = SelectObject(dc, pen);
  HGDIOBJ old_brush = SelectObject(dc, GetStockObject(NULL_BRUSH));
  RoundRect(dc, field.left, field.top, field.right, field.bottom, ADDR_H, ADDR_H);
  SelectObject(dc, old_pen);
  SelectObject(dc, old_brush);
  DeleteObject(pen);

  /* magnifier glyph */
  int icx = field.left + ui_px(18), icy = (field.top + field.bottom) / 2 - ui_px(1);
  HPEN ipen = CreatePen(PS_SOLID, std::max(1, ui_px(2)), RGB(0x8a, 0x96, 0xa2));
  HGDIOBJ oldi = SelectObject(dc, ipen);
  HGDIOBJ oldb2 = SelectObject(dc, GetStockObject(NULL_BRUSH));
  Ellipse(dc, icx - ui_px(5), icy - ui_px(5), icx + ui_px(4), icy + ui_px(4));
  MoveToEx(dc, icx + ui_px(6), icy + ui_px(6), nullptr);
  LineTo(dc, icx + ui_px(10), icy + ui_px(10));
  SelectObject(dc, oldi);
  SelectObject(dc, oldb2);
  DeleteObject(ipen);

  int tx = field.left + ui_px(34);
  int ty = field.top + (ADDR_H - ui_px(16)) / 2;
  RECT inner = {tx + ui_px(2), field.top + ui_px(2), field.right - ui_px(10),
                field.bottom - ui_px(2)};

  SetBkMode(dc, TRANSPARENT);
  if (g_ui.address.empty()) {
    SetTextColor(dc, RGB(0x8a, 0x96, 0xa2));
    static wchar_t wph[64];
    MultiByteToWideChar(CP_UTF8, 0, "Search or type a URL", -1, wph, 64);
    DrawTextW(dc, wph, -1, &inner, DT_SINGLELINE | DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS);
    return;
  }

  static wchar_t wtext[2048];
  MultiByteToWideChar(CP_UTF8, 0, g_ui.address.c_str(), -1, wtext, 2048);
  int len = (int)wcslen(wtext);
  SetTextColor(dc, RGB(0xe6, 0xed, 0xf3));
  SIZE sz;
  sz.cx = sz.cy = 0;
  std::vector<int> cum((size_t)len + 1, 0);
  if (len > 0) {
    std::vector<int> raw((size_t)len, 0);
    GetTextExtentExPointW(dc, wtext, len, 0x7fffffff, nullptr, raw.data(), &sz);
    for (int i = 0; i < len; i++) cum[(size_t)i + 1] = raw[(size_t)i];
    cum[(size_t)len] = sz.cx;
  }
  int avail = inner.right - tx;
  int x = tx;
  if (sz.cx > avail) x = inner.right - sz.cx; /* keep the tail (caret end) visible */

  /* selection highlight (byte offsets -> wide char indices -> pixels) */
  bool has_sel = addr_has_sel();
  size_t sa = std::min(g_ui.sel_a, g_ui.sel_b), sb = std::max(g_ui.sel_a, g_ui.sel_b);
  int sx0 = 0, sx1 = 0;
  if (has_sel) {
    int w0 = MultiByteToWideChar(CP_UTF8, 0, g_ui.address.c_str(), (int)sa, nullptr, 0);
    int w1 = MultiByteToWideChar(CP_UTF8, 0, g_ui.address.c_str(), (int)sb, nullptr, 0);
    if (w0 < 0) w0 = 0;
    if (w1 < 0) w1 = 0;
    if (w0 > len) w0 = len;
    if (w1 > len) w1 = len;
    sx0 = x + cum[(size_t)w0];
    sx1 = x + cum[(size_t)w1];
    RECT selr = {std::max(sx0, tx), field.top + ui_px(4), std::min(sx1, (int)inner.right),
                 field.bottom - ui_px(4)};
    if (selr.right > selr.left) {
      HBRUSH sb = CreateSolidBrush(RGB(0x2b, 0x5c, 0xa8));
      FillRect(dc, &selr, sb);
      DeleteObject(sb);
    }
  }

  RECT clip = {tx, field.top + ui_px(2), field.right - ui_px(8), field.bottom - ui_px(2)};
  std::vector<int> adv((size_t)len, 0);
  for (int i = 0; i < len; i++) adv[(size_t)i] = cum[(size_t)i + 1] - cum[(size_t)i];
  ExtTextOutW(dc, x, ty, ETO_CLIPPED, &clip, wtext, len, adv.empty() ? nullptr : adv.data());

  if (focused && !has_sel && (GetTickCount() / 530) % 2 == 0) {
    int widx = MultiByteToWideChar(CP_UTF8, 0, g_ui.address.c_str(), (int)g_ui.caret, nullptr, 0);
    if (widx < 0) widx = 0;
    if (widx > len) widx = len;
    int cx = x + cum[(size_t)widx] + 1;
    if (cx > inner.right) cx = inner.right;
    RECT caret = {cx, field.top + ui_px(7), cx + std::max(1, ui_px(2)), field.bottom - ui_px(7)};
    HBRUSH cb = CreateSolidBrush(RGB(0xe6, 0xed, 0xf3));
    FillRect(dc, &caret, cb);
    DeleteObject(cb);
  }
}

static bool tab_is_loading(square_instance* inst) {
  int st = square_get_state(inst);
  return st != SQ_STATE_IDLE && st != SQ_STATE_READY && st != SQ_STATE_ERROR;
}

static void draw_tab_spinner(HDC dc, int cx, int cy, int r, unsigned phase) {
  const double kPi = 3.14159265358979323846;
  const int segs = 8;
  for (int i = 0; i < segs; i++) {
    double a = ((double)(phase + i * (360 / segs))) * kPi / 180.0;
    int x0 = cx + (int)(std::cos(a) * (r * 0.40));
    int y0 = cy + (int)(std::sin(a) * (r * 0.40));
    int x1 = cx + (int)(std::cos(a) * r);
    int y1 = cy + (int)(std::sin(a) * r);
    int shade = 0x45 + ((i + (int)(phase / 45)) % segs) * 0x14;
    if (shade > 0xe6) shade = 0xe6;
    HPEN pen = CreatePen(PS_SOLID, std::max(1, ui_px(2)), RGB(shade, shade, shade));
    HGDIOBJ op = SelectObject(dc, pen);
    MoveToEx(dc, x0, y0, nullptr);
    LineTo(dc, x1, y1);
    SelectObject(dc, op);
    DeleteObject(pen);
  }
}

static void ui_draw_tabs(HDC dc) {
  HGDIOBJ oldf = SelectObject(dc, g_ui.font);
  SetBkMode(dc, TRANSPARENT);
  for (size_t i = 0; i < g_ui.tabs.size(); i++) {
    RECT r = tab_rect(i);
    bool act = i == g_ui.active;
    if (act) {
      HRGN rgn = CreateRoundRectRgn(r.left, r.top, r.right + 1, r.bottom + 1,
                                    ui_px(8), ui_px(8));
      HBRUSH tab_br = CreateSolidBrush(RGB(0x1e, 0x2a, 0x38));
      FillRgn(dc, rgn, tab_br);
      DeleteObject(tab_br);
      DeleteObject(rgn);
    }
    bool loading = tab_is_loading(g_ui.tabs[i].inst);
    int title_left = r.left + ui_px(10);
    if (loading) {
      draw_tab_spinner(dc, r.left + ui_px(17), (r.top + r.bottom) / 2, ui_px(7),
                       (unsigned)((GetTickCount() / 40) % 360));
      title_left = r.left + ui_px(28);
    }
    SetTextColor(dc, act ? RGB(0xe6, 0xed, 0xf3) : RGB(0x9a, 0xa8, 0xb4));
    RECT tr = {title_left, r.top, r.right - ui_px(24), r.bottom};
    static wchar_t wt[512];
    MultiByteToWideChar(CP_UTF8, 0, g_ui.tabs[i].title.c_str(), -1, wt, 512);
    DrawTextW(dc, wt, -1, &tr, DT_SINGLELINE | DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS);
    /* close mark */
    RECT cr = {r.right - ui_px(22), r.top, r.right - ui_px(6), r.bottom};
    SetTextColor(dc, RGB(0x8a, 0x96, 0xa2));
    DrawTextW(dc, L"\u00D7", -1, &cr, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
  }
  /* new-tab mark */
  int px = TAB_PAD_L + (int)g_ui.tabs.size() * (TAB_W + TAB_GAP);
  SetTextColor(dc, RGB(0xe6, 0xed, 0xf3));
  RECT pr = {px, TAB_Y, px + ui_px(26), TAB_Y + TAB_H};
  DrawTextW(dc, L"+", -1, &pr, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
  SelectObject(dc, oldf);
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_CREATE: {
      g_ui.hwnd = hwnd;
      SetWindowLongPtr(hwnd, GWLP_USERDATA, (LONG_PTR)cur_inst());
      ui_apply_font();
      SetTimer(hwnd, TIMER_PAINT, 90, nullptr);
      SetFocus(hwnd);
      return 0;
    }
    case WM_SIZE: {
      int w = LOWORD(lp), h = HIWORD(lp);
      g_ui.vw = w;
      g_ui.vh = std::max(50, h - TOOLBAR_H);
      for (auto& t : g_ui.tabs) square_set_viewport(t.inst, g_ui.vw, g_ui.vh);
      RECT rc = {0, TOOLBAR_H, w, TOOLBAR_H + g_ui.vh};
      InvalidateRect(hwnd, &rc, FALSE);
      return 0;
    }
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC dc = BeginPaint(hwnd, &ps);
      RECT cr;
      GetClientRect(hwnd, &cr);
      int w = cr.right, h = cr.bottom;
      /* Everything is composed off screen and blitted once. Drawing the
       * toolbar straight to the window (as before) made the address bar and
       * the page flash on every timer tick. */
      if (w > 0 && h > 0 && ui_ensure_back(dc, w, h)) {
        HDC mdc = g_ui.back_dc;
        RECT all = {0, 0, w, h};
        FillRect(mdc, &all, g_ui.bg_brush);
        ui_draw_tabs(mdc);
        ui_draw_nav(mdc);
        ui_draw_address(mdc);
        ui_draw_gear(mdc);
        /* engine frame: render straight into the DIB, then blit once */
        if (g_ui.vw > 0 && g_ui.vh > 0 && cur_inst()) {
          ui_ensure_dib(g_ui.vw, g_ui.vh);
          if (square_render_bgra(cur_inst(), g_ui.dib_bits, g_ui.vw * 4, g_ui.vh)) {
            HDC mem = CreateCompatibleDC(dc);
            HBITMAP old = (HBITMAP)SelectObject(mem, g_ui.dib);
            BitBlt(mdc, 0, TOOLBAR_H, g_ui.vw, g_ui.vh, mem, 0, 0, SRCCOPY);
            SelectObject(mem, old);
            DeleteDC(mem);
          }
        }
        BitBlt(dc, 0, 0, w, h, mdc, 0, 0, SRCCOPY);
        /* only record the caret phase when the toolbar was really blitted */
        if (ps.rcPaint.top < TOOLBAR_H)
          g_ui.last_caret_on = g_ui.addr_focused && !addr_has_sel() &&
                               (GetTickCount() / 530) % 2 == 0;
      }
      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_TIMER: {
      /* Poll every tab every tick: the engine URL changes on redirects during
       * loading, on link clicks, JS navigation and history.pushState(), none
       * of which necessarily coincides with a READY transition. Syncing only
       * on READY left the field stuck on the originally typed address. */
      bool tb_dirty = false;
      for (size_t i = 0; i < g_ui.tabs.size(); i++) {
        Tab& t = g_ui.tabs[i];
        int st = square_get_state(t.inst);
        bool state_changed = (st != t.last_state);
        if (state_changed) { t.last_state = st; tb_dirty = true; }
        const char* cur = square_get_url(t.inst);
        std::string cu = (cur && *cur) ? cur : "";
        if (!cu.empty() && cu != t.url && cu != t.stale_url) {
          if (t.pending_replace && !t.history.empty()) {
            t.history[t.hpos] = cu; /* redirect: canonicalize this entry */
            t.pending_replace = false;
          } else if (t.history.empty() || t.history[t.hpos] != cu) {
            t.push_history(cu);    /* link click / JS navigation */
          }
          t.url = cu;
        }
        if (state_changed && (st == SQ_STATE_READY || st == SQ_STATE_ERROR)) {
          const char* title = square_get_title(t.inst);
          if (title && *title) t.title = title;
          t.pending_replace = false; /* load settled without a redirect */
        }
        if (i == g_ui.active && !g_ui.addr_focused && !t.url.empty() &&
            g_ui.address != t.url) {
          g_ui.address = t.url;
          addr_caret_end();
          tb_dirty = true;
        }
      }
      if (!g_ui.tabs.empty()) {
        const std::string& ti = cur_tab().title;
        /* SetWindowTextW repaints the caption; only call it when the text
         * really changed instead of every 90 ms */
        static std::string last_title;
        if (ti != last_title) {
          last_title = ti;
          char buf[600];
          snprintf(buf, sizeof(buf), "%s — Square", ti.c_str());
          static wchar_t wtitle[600];
          MultiByteToWideChar(CP_UTF8, 0, buf, -1, wtitle, 600);
          SetWindowTextW(hwnd, wtitle);
        }
      }
      /* the setting rarely changes: read it about once a second */
      static int scale_poll = 0;
      if (++scale_poll >= 10) {
        scale_poll = 0;
        ui_apply_scale(hwnd);
      }
      /* page: the engine repaints in the background (assets, timers, JS), so
       * poll it; the back buffer keeps the redraw from flashing. */
      RECT rc = {0, TOOLBAR_H, g_ui.vw, TOOLBAR_H + g_ui.vh};
      InvalidateRect(hwnd, &rc, FALSE);
      /* toolbar: only when its pixels can change (caret blink, loading
       * spinner, new state or the address text changed) */
      bool caret_on = g_ui.addr_focused && !addr_has_sel() &&
                      (GetTickCount() / 530) % 2 == 0;
      bool loading = false;
      for (auto& t : g_ui.tabs) if (tab_is_loading(t.inst)) loading = true;
      if (tb_dirty || loading || caret_on != g_ui.last_caret_on) {
        RECT tb = {0, 0, g_ui.vw, TOOLBAR_H};
        InvalidateRect(hwnd, &tb, FALSE);
      }
      return 0;
    }
    case WM_MOUSEWHEEL: {
      POINT pt = {(short)LOWORD(lp), (short)HIWORD(lp)};
      ScreenToClient(hwnd, &pt);
      int delta = (int)GET_WHEEL_DELTA_WPARAM(wp);
      if (pt.y < TAB_STRIP_H) {
        if (!g_ui.tabs.empty()) {
          size_t n = g_ui.tabs.size();
          size_t next = delta > 0 ? (g_ui.active + n - 1) % n : (g_ui.active + 1) % n;
          tab_activate(next);
        }
        return 0;
      }
      if (pt.y < TOOLBAR_H) return 0; /* over the toolbar: nothing to scroll */
      int pw = 0, ph = 0;
      square_get_page_size(cur_inst(), &pw, &ph);
      int scroll_max = ph - g_ui.vh;
      if (scroll_max < 0) scroll_max = 0;
      g_ui.scroll_y -= delta; /* wheel up = scroll up */
      if (g_ui.scroll_y < 0) g_ui.scroll_y = 0;
      if (g_ui.scroll_y > scroll_max) g_ui.scroll_y = scroll_max;
      square_set_scroll(cur_inst(), g_ui.scroll_y);
      RECT rc = {0, TOOLBAR_H, g_ui.vw, TOOLBAR_H + g_ui.vh};
      InvalidateRect(hwnd, &rc, FALSE);
      return 0;
    }
    case WM_MOUSEMOVE: {
      float x = (float)(short)LOWORD(lp), y = (float)(short)HIWORD(lp);
      if (g_ui.addr_dragging) {
        size_t idx = addr_index_from_x(hwnd, (int)x);
        g_ui.sel_a = g_ui.addr_anchor;
        g_ui.sel_b = idx;
        g_ui.caret = idx;
        RECT tb = {0, 0, g_ui.vw, TOOLBAR_H};
        InvalidateRect(hwnd, &tb, FALSE);
        return 0;
      }
      if (g_ui.drag_sb) {
        square_scrollbar_drag(cur_inst(), (int)(y - TOOLBAR_H));
        RECT rc = {0, TOOLBAR_H, g_ui.vw, TOOLBAR_H + g_ui.vh};
        InvalidateRect(hwnd, &rc, FALSE);
        return 0;
      }
      if (y >= TOOLBAR_H) square_send_mouse_move(cur_inst(), x, y - TOOLBAR_H);
      return 0;
    }
    case WM_LBUTTONDOWN: {
      float x = (float)(short)LOWORD(lp), y = (float)(short)HIWORD(lp);
      if (y >= TOOLBAR_H && square_scrollbar_hit(cur_inst(), (int)x)) {
        SetFocus(hwnd);
        SetCapture(hwnd);
        g_ui.drag_sb = true;
        square_scrollbar_drag(cur_inst(), (int)(y - TOOLBAR_H));
        RECT rc = {0, TOOLBAR_H, g_ui.vw, TOOLBAR_H + g_ui.vh};
        InvalidateRect(hwnd, &rc, FALSE);
        return 0;
      }
      if (y >= TOOLBAR_H) {
        g_ui.addr_focused = false; /* clicking the page blurs the field */
        RECT tb = {0, 0, g_ui.vw, TOOLBAR_H};
        InvalidateRect(hwnd, &tb, FALSE);
        square_send_mouse_down(cur_inst(), x, y - TOOLBAR_H, 0);
      } else {
        RECT tb = {0, 0, g_ui.vw, TOOLBAR_H};
        if (y < TAB_STRIP_H) {
          /* tab strip: switch, close, or open */
          int px = TAB_PAD_L + (int)g_ui.tabs.size() * (TAB_W + TAB_GAP);
          if (x >= px && x <= px + ui_px(26)) {
            tab_new();
            InvalidateRect(hwnd, &tb, FALSE);
            return 0;
          }
          for (size_t i = 0; i < g_ui.tabs.size(); i++) {
            RECT r = tab_rect(i);
            if (x >= r.right - ui_px(22) && x <= r.right - ui_px(6)) {
              tab_close(i);
              InvalidateRect(hwnd, &tb, FALSE);
              return 0;
            }
            if (x >= r.left && x <= r.right) {
              tab_activate(i);
              InvalidateRect(hwnd, &tb, FALSE);
              return 0;
            }
          }
          g_ui.addr_focused = false;
        } else {
          POINT pt = {(int)x, (int)y};
          RECT gr = gear_rect(hwnd);
          if (PtInRect(&gr, pt)) {
            g_ui.addr_focused = false;
            ui_navigate("browser:settings");
            InvalidateRect(hwnd, &tb, FALSE);
            return 0;
          }
          bool nav = false;
          for (int i = 0; i < 3; i++) {
            RECT nr = nav_rect(i);
            if (PtInRect(&nr, pt)) {
              if (i == 0) tab_go(-1);
              else if (i == 1) tab_go(1);
              else tab_reload();
              nav = true;
              break;
            }
          }
          if (!nav) {
            RECT field = addr_rect(hwnd);
            g_ui.addr_focused = PtInRect(&field, pt) != 0;
            if (g_ui.addr_focused) {
              size_t idx = addr_index_from_x(hwnd, (int)x);
              addr_set_caret(idx, false);
              g_ui.addr_anchor = idx;
              g_ui.addr_dragging = true;
              SetCapture(hwnd);
            }
          }
        }
        InvalidateRect(hwnd, &tb, FALSE);
      }
      break; /* normal page click: handled on WM_LBUTTONUP */
    }
    case WM_LBUTTONUP: {
      float x = (float)(short)LOWORD(lp), y = (float)(short)HIWORD(lp);
      if (g_ui.addr_dragging) {
        g_ui.addr_dragging = false;
        ReleaseCapture();
        if (g_ui.sel_a == g_ui.sel_b) addr_clear_sel();
        RECT tb = {0, 0, g_ui.vw, TOOLBAR_H};
        InvalidateRect(hwnd, &tb, FALSE);
        return 0;
      }
      if (g_ui.drag_sb) {
        g_ui.drag_sb = false;
        ReleaseCapture();
        return 0; /* end of scrollbar drag, not a page click */
      }
      if (y >= TOOLBAR_H) {
        SetFocus(hwnd); /* wheel events go to the focused window */
        square_send_click(cur_inst(), x, y - TOOLBAR_H, 0);
      }
      return 0;
    }
    case WM_LBUTTONDBLCLK: {
      float x = (float)(short)LOWORD(lp), y = (float)(short)HIWORD(lp);
      if (y >= TAB_STRIP_H && y < TOOLBAR_H) {
        RECT field = addr_rect(hwnd);
        POINT pt = {(int)x, (int)y};
        if (PtInRect(&field, pt)) {
          g_ui.addr_focused = true;
          addr_select_all();
          RECT tb = {0, 0, g_ui.vw, TOOLBAR_H};
          InvalidateRect(hwnd, &tb, FALSE);
          return 0;
        }
      }
      break;
    }
    case WM_MBUTTONDOWN: {
      int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
      if (y < TAB_STRIP_H) {
        for (size_t i = 0; i < g_ui.tabs.size(); i++) {
          RECT r = tab_rect(i);
          if (x >= r.left && x <= r.right) {
            tab_close(i);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
          }
        }
      }
      break;
    }
    case WM_CONTEXTMENU: {
      POINT pt = {(short)LOWORD(lp), (short)HIWORD(lp)};
      if ((int)pt.x == -1 && (int)pt.y == -1) { /* keyboard menu key */
        RECT field = addr_rect(hwnd);
        pt.x = field.left + 20;
        pt.y = field.bottom;
        ClientToScreen(hwnd, &pt);
      }
      addr_context_menu(hwnd, pt);
      return 0;
    }
    case WM_KEYDOWN: {
      bool ctrl = ctrl_down(), shift = shift_down(), alt = alt_down();
      RECT tb = {0, 0, g_ui.vw, TOOLBAR_H};
      /* tab / navigation shortcuts work wherever focus is */
      if (ctrl && wp == 'T') {
        if (shift) tab_reopen(); else tab_new();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (ctrl && wp == 'W') { tab_close(g_ui.active); return 0; }
      if (ctrl && wp == VK_TAB) {
        if (!g_ui.tabs.empty()) {
          size_t n = g_ui.tabs.size();
          tab_activate(shift ? (g_ui.active + n - 1) % n : (g_ui.active + 1) % n);
        }
        return 0;
      }
      if (ctrl && wp >= '1' && wp <= '9') {
        if (!g_ui.tabs.empty()) {
          size_t idx = wp == '9' ? g_ui.tabs.size() - 1 : (size_t)(wp - '1');
          if (idx < g_ui.tabs.size()) tab_activate(idx);
        }
        return 0;
      }
      if ((ctrl && wp == 'R') || wp == VK_F5) { tab_reload(); return 0; }
      if (alt && wp == VK_LEFT) { tab_go(-1); return 0; }
      if (alt && wp == VK_RIGHT) { tab_go(1); return 0; }
      if ((ctrl && wp == 'L') || (alt && wp == 'D') || wp == VK_F6) {
        g_ui.addr_focused = true;
        addr_select_all();
        InvalidateRect(hwnd, &tb, FALSE);
        return 0;
      }
      /* Ctrl+V with the page focused: paste a link into the address bar */
      if (ctrl && wp == 'V' && !g_ui.addr_focused) {
        g_ui.addr_focused = true;
        addr_select_all();
        addr_paste(hwnd);
        return 0;
      }
      if (!g_ui.addr_focused) {
        /* page-focused keys go to the focused element; Tab falls through
         * to sequential focus navigation unless the page prevented it */
        int mods = (shift ? 1 : 0) | (ctrl ? 2 : 0) | (alt ? 4 : 0);
        if (wp == VK_TAB) {
          int prevented = square_send_key(cur_inst(), (int)wp, 1, mods);
          if (!prevented) square_focus_next(cur_inst(), shift ? 1 : 0);
        } else {
          square_send_key(cur_inst(), (int)wp, 1, mods);
        }
        InvalidateRect(hwnd, &tb, FALSE);
        return 0;
      }

      bool handled = true;
      if (wp == VK_RETURN) {
        ui_navigate_current();
      } else if (ctrl && wp == 'C') {
        if (!addr_has_sel()) addr_select_all();
        ui_copy_to_clipboard(hwnd, addr_selected_text());
      } else if (ctrl && wp == 'X') {
        if (!addr_has_sel()) addr_select_all();
        ui_copy_to_clipboard(hwnd, addr_selected_text());
        addr_delete_sel();
      } else if (ctrl && wp == 'V') {
        addr_paste(hwnd);
        if (shift) ui_navigate_current(); /* paste and go */
      } else if (shift && wp == VK_INSERT) {
        addr_paste(hwnd);
      } else if (ctrl && wp == VK_INSERT) {
        if (!addr_has_sel()) addr_select_all();
        ui_copy_to_clipboard(hwnd, addr_selected_text());
      } else if (wp == VK_ESCAPE) {
        if (!g_ui.tabs.empty() && g_ui.address != cur_tab().url) {
          g_ui.address = cur_tab().url; /* restore the real URL first */
          addr_caret_end();
        } else {
          g_ui.addr_focused = false;
        }
      } else if (ctrl && wp == 'A') {
        addr_select_all();
      } else if (wp == VK_LEFT || wp == VK_RIGHT) {
        int dir = wp == VK_LEFT ? -1 : 1;
        if (!shift && addr_has_sel()) {
          size_t a = std::min(g_ui.sel_a, g_ui.sel_b), b = std::max(g_ui.sel_a, g_ui.sel_b);
          addr_set_caret(dir < 0 ? a : b, false);
        } else {
          size_t p = g_ui.caret;
          if (ctrl) p = dir < 0 ? addr_prev_word(p) : addr_next_word(p);
          else p = dir < 0 ? addr_prev_pos(p) : addr_next_pos(p);
          addr_set_caret(p, shift);
        }
      } else if (wp == VK_HOME || wp == VK_END) {
        addr_set_caret(wp == VK_HOME ? 0 : g_ui.address.size(), shift);
      } else if (wp == VK_DELETE) {
        if (ctrl) {
          if (addr_has_sel()) addr_delete_sel();
          else if (g_ui.caret < g_ui.address.size()) {
            size_t b = addr_next_word(g_ui.caret);
            g_ui.address.erase(g_ui.caret, b - g_ui.caret);
          }
        } else {
          addr_delete_forward();
        }
      } else {
        handled = false;
      }
      if (handled) InvalidateRect(hwnd, &tb, FALSE);
      return 0;
    }
    case WM_KEYUP: {
      if (!g_ui.addr_focused && cur_inst()) {
        int mods = (shift_down() ? 1 : 0) | (ctrl_down() ? 2 : 0) | (alt_down() ? 4 : 0);
        square_send_key(cur_inst(), (int)wp, 0, mods);
        RECT tb2 = {0, 0, g_ui.vw, TOOLBAR_H};
        InvalidateRect(hwnd, &tb2, FALSE);
      }
      break;
    }
    case WM_CHAR: {
      if (!g_ui.addr_focused) break;
      wchar_t ch = (wchar_t)wp;
      if (ch == L'\b' || ch == 0x7f) {
        if (ctrl_down()) {
          addr_delete_word_back();
        } else if (ch == L'\b') {
          if (addr_has_sel()) addr_delete_sel();
          else if (g_ui.caret > 0) {
            size_t a = addr_prev_pos(g_ui.caret);
            g_ui.address.erase(a, g_ui.caret - a);
            g_ui.caret = a;
          }
        }
      } else if (ch >= 32 && ch != 0x7f && g_ui.address.size() < 2000) {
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
        addr_insert(std::string(enc, n));
      } else {
        break;
      }
      RECT tb = {0, 0, g_ui.vw, TOOLBAR_H};
      InvalidateRect(hwnd, &tb, FALSE);
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;
    case WM_DESTROY:
      KillTimer(hwnd, TIMER_PAINT);
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

int run_win32(square_instance* inst, const std::string& url, int vw, int vh) {
  Tab t0;
  t0.inst = inst;
  g_ui.tabs.push_back(t0);
  g_ui.address = url;
  addr_caret_end();
  g_ui.bg_brush = CreateSolidBrush(RGB(0x10, 0x1a, 0x24));
  WNDCLASSW wc;
  memset(&wc, 0, sizeof(wc));
  wc.lpfnWndProc = wnd_proc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"SquareBrowserWnd";
  wc.style = CS_DBLCLKS; /* address bar double-click select-all */
  wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  wc.hbrBackground = g_ui.bg_brush;
  wc.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
  RegisterClassW(&wc);

  RECT r = {0, 0, vw, vh + TOOLBAR_H};
  AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
  HWND hwnd = CreateWindowW(wc.lpszClassName, L"Square Browser", WS_OVERLAPPEDWINDOW,
                            CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top,
                            nullptr, nullptr, wc.hInstance, nullptr);
  if (!hwnd) return 3;
  ShowWindow(hwnd, SW_SHOW);
  UpdateWindow(hwnd);
  ui_navigate(url);

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  return 0;
}

#endif /* _WIN32 */


#ifdef __linux__

#include <square.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/keysym.h>

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cmath>
#include <cstring>
#include <unistd.h>
#include <string>
#include <vector>
#include <algorithm>
#include <thread>

#define TOOLBAR_H sp(ui, 68)
#define TAB_STRIP_H sp(ui, 30)
#define TAB_Y sp(ui, 4)
#define TAB_H sp(ui, 26)
#define TAB_W tab_w(ui)
#define TAB_GAP sp(ui, 4)
#define TAB_PAD_L sp(ui, 8)
#define ADDR_X sp(ui, 58)
#define ADDR_Y sp(ui, 33)
#define ADDR_H sp(ui, 28)
#define GEAR_W sp(ui, 28)
#define GEAR_GAP sp(ui, 6)

int run_headless(square_instance* inst, const std::string& url, int vw, int vh,
                   const std::string& out, int full_page);

struct Tab {
  square_instance* inst = nullptr;
  std::string title = "New Tab";
  std::string url;
  int last_state = -1;
  std::vector<std::string> history;
  size_t hpos = 0;
  std::string stale_url; /* engine URL at navigation start; ignored by the
                            poll until the new document's URL replaces it */

  void push_history(const std::string& u) {
    if (!history.empty() && history[hpos] == u) return;
    history.resize(hpos + 1);
    history.push_back(u);
    hpos = history.size() - 1;
    if (history.size() > 64) {
      history.erase(history.begin());
      hpos = history.size() - 1;
    }
  }
  bool can_back() const { return hpos > 0; }
  void go_back(square_instance* i) {
    if (!can_back()) return;
    const char* s = square_get_url(i);
    stale_url = s ? s : "";
    hpos--;
    url = history[hpos];
    square_load_url(i, url.c_str());
  }
};

struct BrowserUI {
  bool drag_sb = false;
  Display* dpy = nullptr;
  Window win = 0;
  GC gc = nullptr;
  XImage* img = nullptr;
  std::vector<uint8_t> buffer;
  int vw = 0, vh = 0;
  double ui_scale = 1.0;
  int win_w = 0, win_h = 0;
  std::string address;
  bool addr_focused = true;
  size_t caret = 0;
  size_t sel_a = 0, sel_b = 0; /* byte offsets; selection active when a != b */
  bool addr_dragging = false;
  size_t addr_anchor = 0;
  std::string clip;            /* text we own on the CLIPBOARD selection */
  bool paste_pending = false;
  square_instance* inst = nullptr;
  int last_state = -1;
  double last_repaint = 0;
  std::vector<Tab> tabs;
  size_t active = 0;
  Font font = 0;
  XFontStruct* font_struct = nullptr;

  Tab& cur() { return tabs[active]; }
  square_instance* cur_inst() { return tabs[active].inst; }
};

static int sp(BrowserUI& ui, int v) { return (int)std::lround((double)v * ui.ui_scale); }

static int tab_w(BrowserUI& ui) {
  int base = sp(ui, 220);
  if (ui.win_w <= 0) return base;
  int n = (int)ui.tabs.size() + 1;
  int avail = ui.win_w - sp(ui, 8) - sp(ui, 26);
  int fit = (avail - (n - 1) * sp(ui, 4)) / n;
  int minw = sp(ui, 34);
  if (fit < minw) fit = minw;
  return fit < base ? fit : base;
}

static void ui_reload_font(BrowserUI& ui) {
  if (ui.font) {
    XUnloadFont(ui.dpy, ui.font);
    ui.font = 0;
    ui.font_struct = nullptr;
  }
  int idx = ui.ui_scale >= 3.0 ? 3 : ui.ui_scale >= 2.0 ? 2 : ui.ui_scale >= 1.4 ? 1 : 0;
  static const char* const cands[4][5] = {
      {"6x13", "7x13", "8x13", "fixed", nullptr},
      {"9x15", "10x20", "12x24", "fixed", nullptr},
      {"10x20", "12x24", "9x15", "fixed", nullptr},
      {"12x24", "10x20", "9x15", "fixed", nullptr},
  };
  for (int i = 0; cands[idx][i]; i++) {
    XFontStruct* fs = XLoadQueryFont(ui.dpy, cands[idx][i]);
    if (fs) {
      ui.font = fs->fid;
      ui.font_struct = fs;
      break;
    }
  }
}

static void addr_clear_sel(BrowserUI& ui) { ui.sel_a = ui.sel_b = 0; }
static void addr_caret_end(BrowserUI& ui) {
  ui.caret = ui.address.size();
  addr_clear_sel(ui);
}
static void addr_select_all(BrowserUI& ui) { ui.sel_a = 0; ui.sel_b = ui.address.size(); }
static bool addr_has_sel(BrowserUI& ui) { return ui.sel_a != ui.sel_b; }
static void addr_delete_sel(BrowserUI& ui) {
  size_t a = std::min(ui.sel_a, ui.sel_b), b = std::max(ui.sel_a, ui.sel_b);
  if (a == b) return;
  ui.address.erase(a, b - a);
  ui.caret = a;
  addr_clear_sel(ui);
}
static void addr_insert(BrowserUI& ui, const std::string& t) {
  if (addr_has_sel(ui)) {
    addr_delete_sel(ui);
  } else {
    ui.address.erase(ui.caret);
  }
  ui.address.insert(ui.caret, t);
  ui.caret += t.size();
}

static void ui_render_frame(BrowserUI& ui) {
  if (ui.vw != ui.win_w || ui.vh != ui.win_h - TOOLBAR_H) {
    ui.vw = ui.win_w;
    ui.vh = std::max(50, ui.win_h - TOOLBAR_H);
    square_set_viewport(ui.cur_inst(), ui.vw, ui.vh);
    ui.buffer.assign((size_t)ui.vw * ui.vh * 4, 0);
    if (ui.img) XDestroyImage(ui.img);
    ui.img = XCreateImage(ui.dpy, DefaultVisual(ui.dpy, DefaultScreen(ui.dpy)),
                          24, ZPixmap, 0, (char*)ui.buffer.data(), ui.vw, ui.vh, 32, ui.vw * 4);
  }
  if (!ui.img) return;
  if (square_render_bgra(ui.cur_inst(), ui.buffer.data(), ui.vw * 4, ui.vh)) {
    /* blit the engine frame below the toolbar */
    XPutImage(ui.dpy, ui.win, ui.gc, ui.img, 0, 0, 0, TOOLBAR_H, ui.vw, ui.vh);
  }
}

static size_t addr_index_from_x(BrowserUI& ui, int px) {
  if (ui.address.empty()) return 0;
  int ax = ADDR_X, aw = ui.win_w - ax - sp(ui, 12) - GEAR_W - GEAR_GAP;
  int tx = ax + sp(ui, 34);
  int tclip_w = ax + aw - tx - sp(ui, 8);
  int tw = ui.font_struct
               ? XTextWidth(ui.font_struct, ui.address.c_str(), (int)ui.address.size())
               : (int)ui.address.size() * 6;
  int x = tx;
  if (tw > tclip_w) x = tx + tclip_w - tw; /* long URLs scroll to show the tail */
  int best = 0, bestd = 0x7fffffff;
  for (size_t i = 0; i <= ui.address.size(); i++) {
    int w = ui.font_struct
                ? XTextWidth(ui.font_struct, ui.address.c_str(), (int)i)
                : (int)i * 6;
    int d = x + w - px;
    if (d < 0) d = -d;
    if (d < bestd) { bestd = d; best = (int)i; }
  }
  return (size_t)best;
}

static void draw_tab_spinner(BrowserUI& ui, int cx, int cy, int r, unsigned phase) {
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
    XSetForeground(ui.dpy, ui.gc, ((unsigned long)shade << 16) |
                                      ((unsigned long)shade << 8) | (unsigned long)shade);
    XDrawLine(ui.dpy, ui.win, ui.gc, x0, y0, x1, y1);
  }
}

static void ui_draw_gear(BrowserUI& ui);

static void ui_draw_tabs(BrowserUI& ui) {
  Display* dpy = ui.dpy;
  Window w = ui.win;
  for (size_t i = 0; i < ui.tabs.size(); i++) {
    int x = TAB_PAD_L + (int)i * (TAB_W + TAB_GAP);
    bool act = i == ui.active;
    if (act) {
      XSetForeground(dpy, ui.gc, 0x1e2a38);
      XFillRectangle(dpy, w, ui.gc, x + sp(ui, 4), TAB_Y, TAB_W - sp(ui, 8), TAB_H);
      XFillArc(dpy, w, ui.gc, x, TAB_Y, TAB_H, TAB_H, 0, 360 * 64);
      XFillArc(dpy, w, ui.gc, x + TAB_W - TAB_H, TAB_Y, TAB_H, TAB_H, 0, 360 * 64);
    }
    int st = square_get_state(ui.tabs[i].inst);
    bool loading = st != SQ_STATE_IDLE && st != SQ_STATE_READY && st != SQ_STATE_ERROR;
    int title_x = x + sp(ui, 10);
    if (loading) {
      draw_tab_spinner(ui, x + sp(ui, 17), TAB_Y + TAB_H / 2, sp(ui, 7),
                       (unsigned)((clock() / (CLOCKS_PER_SEC / 25)) % 360));
      title_x = x + sp(ui, 28);
    }
    XSetForeground(dpy, ui.gc, act ? 0xe6edf3 : 0x9aa8b4);
    if (ui.font) XSetFont(dpy, ui.gc, ui.font);
    const std::string& ti = ui.tabs[i].title;
    int maxw = x + TAB_W - sp(ui, 24) - title_x;
    if (maxw < 0) maxw = 0;
    XRectangle clip = {(short)title_x, (short)TAB_Y, (unsigned short)maxw,
                       (unsigned short)TAB_H};
    XSetClipRectangles(dpy, ui.gc, 0, 0, &clip, 1, Unsorted);
    XDrawString(dpy, w, ui.gc, title_x, TAB_Y + TAB_H / 2 + sp(ui, 5), ti.c_str(),
                (int)ti.size());
    XSetClipMask(dpy, ui.gc, None);
    /* close mark */
    int cx = x + TAB_W - sp(ui, 14), cy = TAB_Y + TAB_H / 2;
    XSetForeground(dpy, ui.gc, 0x8a96a2);
    XDrawLine(dpy, w, ui.gc, cx - sp(ui, 4), cy - sp(ui, 4), cx + sp(ui, 4),
              cy + sp(ui, 4));
    XDrawLine(dpy, w, ui.gc, cx - sp(ui, 4), cy + sp(ui, 4), cx + sp(ui, 4),
              cy - sp(ui, 4));
  }
  /* new-tab mark */
  int px = TAB_PAD_L + (int)ui.tabs.size() * (TAB_W + TAB_GAP) + sp(ui, 13);
  int py = TAB_Y + TAB_H / 2;
  XSetForeground(dpy, ui.gc, 0xe6edf3);
  XDrawLine(dpy, w, ui.gc, px - sp(ui, 6), py, px + sp(ui, 6), py);
  XDrawLine(dpy, w, ui.gc, px, py - sp(ui, 6), px, py + sp(ui, 6));
}

static void ui_draw_toolbar(BrowserUI& ui) {
  Display* dpy = ui.dpy;
  Window w = ui.win;
  XSetForeground(dpy, ui.gc, 0x101820);
  XFillRectangle(dpy, w, ui.gc, 0, 0, ui.win_w, TOOLBAR_H);
  XSetForeground(dpy, ui.gc, 0x233240);
  XDrawLine(dpy, w, ui.gc, 0, TOOLBAR_H - sp(ui, 1), ui.win_w, TOOLBAR_H - sp(ui, 1));
  if (!ui.font) ui_reload_font(ui);
  if (ui.font) XSetFont(dpy, ui.gc, ui.font);
  ui_draw_tabs(ui);

  /* back / reload buttons sit left of the address field */
  bool can_back = !ui.tabs.empty() && ui.cur().can_back();
  XSetForeground(dpy, ui.gc, can_back ? 0xe6edf3 : 0x4a5a68);
  XDrawString(dpy, w, ui.gc, sp(ui, 14), ADDR_Y + ADDR_H / 2 + sp(ui, 5), "<", 1);
  XSetForeground(dpy, ui.gc, 0xe6edf3);
  XDrawString(dpy, w, ui.gc, sp(ui, 40), ADDR_Y + ADDR_H / 2 + sp(ui, 5), "r", 1);

  /* address field: pill-shaped, magnifier glyph, placeholder, blinking caret */
  int ax = ADDR_X, ay = ADDR_Y;
  int aw = ui.win_w - ax - sp(ui, 12) - GEAR_W - GEAR_GAP, ah = ADDR_H;
  unsigned long fill = ui.addr_focused ? 0x0c141e : 0x1e2a38;
  XSetForeground(dpy, ui.gc, fill);
  XFillRectangle(dpy, w, ui.gc, ax + sp(ui, 4), ay, aw - sp(ui, 8), ah);
  XFillArc(dpy, w, ui.gc, ax, ay, ah, ah, 0, 360 * 64);
  XFillArc(dpy, w, ui.gc, ax + aw - ah, ay, ah, ah, 0, 360 * 64);
  if (ui.addr_focused) {
    XSetForeground(dpy, ui.gc, 0x3a4a5c);
    XDrawArc(dpy, w, ui.gc, ax, ay, ah, ah, 0, 360 * 64);
    XDrawArc(dpy, w, ui.gc, ax + aw - ah, ay, ah, ah, 0, 360 * 64);
    XDrawLine(dpy, w, ui.gc, ax + ah / 2, ay, ax + aw - ah / 2, ay);
    XDrawLine(dpy, w, ui.gc, ax + ah / 2, ay + ah - sp(ui, 1), ax + aw - ah / 2,
              ay + ah - sp(ui, 1));
  }
  /* magnifier glyph */
  int icx = ax + sp(ui, 20), icy = ay + ah / 2;
  XSetForeground(dpy, ui.gc, 0x8a96a2);
  XDrawArc(dpy, w, ui.gc, icx - sp(ui, 6), icy - sp(ui, 6), sp(ui, 9), sp(ui, 9), 0,
           360 * 64);
  XDrawLine(dpy, w, ui.gc, icx + sp(ui, 4), icy + sp(ui, 4), icx + sp(ui, 8),
            icy + sp(ui, 8));

  int tx = ax + sp(ui, 34);
  int tclip_w = ax + aw - tx - sp(ui, 8);
  if (!ui.address.empty()) {
    XSetForeground(dpy, ui.gc, 0xe6edf3);
    int tw = ui.font_struct
                 ? XTextWidth(ui.font_struct, ui.address.c_str(), (int)ui.address.size())
                 : (int)ui.address.size() * 6;
    int avail = tclip_w;
    int x = tx;
    if (tw > avail) x = tx + avail - tw; /* keep the tail (caret end) visible */

    /* selection highlight */
    bool has_sel = addr_has_sel(ui);
    size_t sa = std::min(ui.sel_a, ui.sel_b), sb = std::max(ui.sel_a, ui.sel_b);
    if (has_sel && ui.font_struct) {
      int w0 = XTextWidth(ui.font_struct, ui.address.c_str(), (int)sa);
      int w1 = XTextWidth(ui.font_struct, ui.address.c_str(), (int)sb);
      int sx0 = x + w0, sx1 = x + w1;
      if (sx1 > sx0) {
        XSetForeground(dpy, ui.gc, 0x2b5ca8);
        int rx0 = std::max(sx0, tx), rx1 = std::min(sx1, tx + avail);
        if (rx1 > rx0)
          XFillRectangle(dpy, w, ui.gc, rx0, ay + sp(ui, 4), rx1 - rx0,
                         ah - sp(ui, 8));
      }
    }

    XRectangle clip = {(short)tx, (short)ay, (unsigned short)tclip_w, (unsigned short)ah};
    XSetClipRectangles(dpy, ui.gc, 0, 0, &clip, 1, Unsorted);
    XSetForeground(dpy, ui.gc, 0xe6edf3);
    XDrawString(dpy, w, ui.gc, x, ay + ah / 2 + sp(ui, 5), ui.address.c_str(),
                (int)ui.address.size());
    if (ui.addr_focused && !has_sel) {
      long nowl = (long)clock();
      if ((nowl / (CLOCKS_PER_SEC / 2)) % 2 == 0) {
        int cw = ui.font_struct
                     ? XTextWidth(ui.font_struct, ui.address.c_str(), (int)ui.caret)
                     : (int)ui.caret * 6;
        int cx = x + cw + sp(ui, 1);
        if (cx > tx + avail) cx = tx + avail;
        XSetForeground(dpy, ui.gc, 0xe6edf3);
        XFillRectangle(dpy, w, ui.gc, cx, ay + sp(ui, 7), std::max(1, sp(ui, 2)),
                       ah - sp(ui, 14));
      }
    }
    XSetClipMask(dpy, ui.gc, None);
  } else {
    XSetForeground(dpy, ui.gc, 0x8a96a2);
    const char* ph = "Search or type a URL";
    XRectangle clip = {(short)tx, (short)ay, (unsigned short)tclip_w, (unsigned short)ah};
    XSetClipRectangles(dpy, ui.gc, 0, 0, &clip, 1, Unsorted);
    XDrawString(dpy, w, ui.gc, tx, ay + ah / 2 + sp(ui, 5), ph, (int)strlen(ph));
    XSetClipMask(dpy, ui.gc, None);
  }
  ui_draw_gear(ui);
}

static void ui_draw_gear(BrowserUI& ui) {
  int gx = ui.win_w - sp(ui, 12) - GEAR_W;
  int gw = GEAR_W, gh = ADDR_H;
  int cx = gx + gw / 2, cy = ADDR_Y + gh / 2;
  int outer = sp(ui, 8), inner = std::max(1, sp(ui, 3)), tooth = sp(ui, 2);
  XSetForeground(ui.dpy, ui.gc, 0x9aa8b4);
  XDrawArc(ui.dpy, ui.win, ui.gc, cx - outer, cy - outer, outer * 2, outer * 2, 0,
           360 * 64);
  XDrawArc(ui.dpy, ui.win, ui.gc, cx - inner, cy - inner, inner * 2, inner * 2, 0,
           360 * 64);
  const double kPi = 3.14159265358979323846;
  for (int i = 0; i < 8; i++) {
    double a = (double)i * kPi / 4.0;
    int x0 = cx + (int)(std::cos(a) * (outer - sp(ui, 1)));
    int y0 = cy + (int)(std::sin(a) * (outer - sp(ui, 1)));
    int x1 = cx + (int)(std::cos(a) * (outer + tooth));
    int y1 = cy + (int)(std::sin(a) * (outer + tooth));
    XDrawLine(ui.dpy, ui.win, ui.gc, x0, y0, x1, y1);
  }
}

static void ui_apply_scale(BrowserUI& ui) {
  const char* v = square_get_setting(nullptr, "ui.scale");
  double s = v ? std::atof(v) : 1.0;
  if (!(s >= 1.0)) s = 1.0;
  if (s > 5.0) s = 5.0;
  if (std::fabs(s - ui.ui_scale) < 0.001) return;
  ui.ui_scale = s;
  ui_reload_font(ui);
  ui_render_frame(ui);
  ui_draw_toolbar(ui);
  XFlush(ui.dpy);
}

/* X11 keysym -> Win32 virtual-key code (the engine's square_send_key API
 * takes VK codes; the prelude maps them to key/code names) */
static int x11_keysym_to_vk(KeySym sym, const char* buf, int n) {
  switch (sym) {
    case XK_Return: case XK_KP_Enter: return 13;
    case XK_Tab: case 0xFE20: return 9; /* XK_ISO_Left_Tab */
    case XK_Escape: return 27;
    case XK_BackSpace: return 8;
    case XK_Delete: return 46;
    case XK_Insert: return 45;
    case XK_Home: return 36;
    case XK_End: return 35;
    case XK_Prior: return 33;
    case XK_Next: return 34;
    case XK_Left: return 37;
    case XK_Up: return 38;
    case XK_Right: return 39;
    case XK_Down: return 40;
    case XK_Shift_L: case XK_Shift_R: return 16;
    case XK_Control_L: case XK_Control_R: return 17;
    case XK_Alt_L: case XK_Alt_R: return 18;
    case XK_space: return 32;
    default: break;
  }
  if (sym >= XK_F1 && sym <= XK_F12) return 112 + (int)(sym - XK_F1);
  if (n > 0 && buf) {
    char c = buf[0];
    if (c >= 'a' && c <= 'z') return c - 'a' + 'A';
    if (c >= 'A' && c <= 'Z') return c;
    if (c >= '0' && c <= '9') return c;
    switch (c) {
      case ';': case ':': return 186;
      case '=': case '+': return 187;
      case ',': case '<': return 188;
      case '-': case '_': return 189;
      case '.': case '>': return 190;
      case '/': case '?': return 191;
      case '`': case '~': return 192;
      case '[': case '{': return 219;
      case '\\': case '|': return 220;
      case ']': case '}': return 221;
      case '\'': case '"': return 222;
      case ' ': return 32;
      default: break;
    }
  }
  return 0;
}

static bool has_url_scheme(const std::string& s) {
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
  static const char* known[] = {"about:", "browser:", "data:", "file:",
                                "mailto:", "javascript:", "blob:"};
  for (const char* k : known)
    if (s.rfind(k, 0) == 0) return true;
  return false;
}

static void ui_navigate(BrowserUI& ui, std::string url) {
  if (!has_url_scheme(url)) {
    FILE* f = fopen(url.c_str(), "rb");
    if (f) {
      fclose(f);
      char* full = realpath(url.c_str(), nullptr);
      if (full) {
        url = std::string("file://") + full;
        free(full);
      }
    } else {
      /* localhost / 127.x dev servers speak plain http */
      if (url.rfind("localhost", 0) == 0 || url.rfind("127.", 0) == 0 || url.rfind("::1", 0) == 0)
        url = "http://" + url;
      else
        url = "https://" + url;
    }
  }
  { const char* s = square_get_url(ui.cur_inst()); ui.cur().stale_url = s ? s : ""; }
  ui.cur().url = url;
  ui.cur().push_history(url);
  ui.addr_focused = false; /* committed navigation: field follows the page */
  ui.address = url;
  addr_caret_end(ui);
  square_load_url(ui.cur_inst(), url.c_str());
}

static void tab_activate(BrowserUI& ui, size_t i) {
  if (i >= ui.tabs.size()) return;
  ui.active = i;
  ui.address = ui.tabs[i].url;
  addr_caret_end(ui);
  ui.addr_focused = false;
}

static void tab_new(BrowserUI& ui) {
  Tab t;
  t.inst = square_create();
  ui.tabs.push_back(t);
  tab_activate(ui, ui.tabs.size() - 1);
  ui.addr_focused = true;
  addr_caret_end(ui);
  /* blank page until the user navigates */
  square_load_html(t.inst, "<html><body></body></html>", "about:blank");
}

static void tab_close(BrowserUI& ui, size_t i) {
  if (i >= ui.tabs.size()) return;
  square_instance* dead = ui.tabs[i].inst;
  /* tear the engine down off the UI thread so the window stays responsive */
  std::thread([dead]() { square_destroy(dead); }).detach();
  ui.tabs.erase(ui.tabs.begin() + (long)i);
  if (ui.tabs.empty()) exit(0); /* closing the last tab closes the window */
  if (ui.active >= ui.tabs.size()) ui.active = ui.tabs.size() - 1;
  else if (ui.active > i) ui.active--;
  tab_activate(ui, ui.active);
}

int run_x11(square_instance* inst, const std::string& url, int vw, int vh) {
  BrowserUI ui;
  ui.inst = inst;
  Tab t0;
  t0.inst = inst;
  ui.tabs.push_back(t0);
  XInitThreads();
  Display* dpy = XOpenDisplay(nullptr);
  if (!dpy) return run_headless(inst, url, vw, vh, "square_page.png", 0);
  ui.dpy = dpy;
  int screen = DefaultScreen(dpy);
  Visual* visual = DefaultVisual(dpy, screen);
  /* require TrueColor */
  if (visual->c_class != TrueColor) {
    XCloseDisplay(dpy);
    return run_headless(inst, url, vw, vh, "square_page.png", 0);
  }
  ui.win_w = vw;
  ui.win_h = vh + TOOLBAR_H;
  Window win = XCreateSimpleWindow(dpy, RootWindow(dpy, screen), 40, 40, ui.win_w, ui.win_h, 1,
                                   BlackPixel(dpy, screen), WhitePixel(dpy, screen));
  ui.win = win;
  XSelectInput(dpy, win, ExposureMask | KeyPressMask | KeyReleaseMask | ButtonPressMask | ButtonReleaseMask |
                        PointerMotionMask | StructureNotifyMask);
  XStoreName(dpy, win, "Square Browser");
  XMapWindow(dpy, win);
  ui.gc = XCreateGC(dpy, win, 0, nullptr);
  ui.address = url;
  addr_caret_end(ui);
  ui_navigate(ui, url); /* kick off the initial load */

  Atom wm_delete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
  XSetWMProtocols(dpy, win, &wm_delete, 1);
  /* clipboard atoms for the address field */
  Atom a_clip = XInternAtom(dpy, "CLIPBOARD", False);
  Atom a_utf8 = XInternAtom(dpy, "UTF8_STRING", False);
  Atom a_prop = XInternAtom(dpy, "SQ_CLIP_PROP", False);
  auto addr_selected = [&ui]() -> std::string {
    size_t a = std::min(ui.sel_a, ui.sel_b), b = std::max(ui.sel_a, ui.sel_b);
    return a < b ? ui.address.substr(a, b - a) : ui.address;
  };
  auto addr_copy = [&]() {
    if (!addr_has_sel(ui)) addr_select_all(ui);
    ui.clip = addr_selected();
    XSetSelectionOwner(dpy, a_clip, win, CurrentTime);
  };
  auto addr_paste_local = [&]() {
    if (!ui.clip.empty()) {
      addr_insert(ui, ui.clip);
    }
  };

  bool quit = false;
  while (!quit) {
    while (XPending(dpy)) {
      XEvent ev;
      XNextEvent(dpy, &ev);
      if (ev.type == Expose) {
        ui_render_frame(ui);
      } else if (ev.type == ConfigureNotify) {
        if (ev.xconfigure.width != ui.win_w || ev.xconfigure.height != ui.win_h) {
          ui.win_w = ev.xconfigure.width;
          ui.win_h = ev.xconfigure.height;
        }
      } else if (ev.type == KeyPress) {
        char buf[32];
        KeySym sym;
        int n = XLookupString(&ev.xkey, buf, sizeof(buf), &sym, nullptr);
        bool ctrl = (ev.xkey.state & ControlMask) != 0;
        if (ctrl && sym == XK_t) {
          tab_new(ui);
        } else if (ctrl && sym == XK_w) {
          tab_close(ui, ui.active);
        } else if (ctrl && sym == XK_Tab) {
          if (!ui.tabs.empty()) tab_activate(ui, (ui.active + 1) % ui.tabs.size());
        } else if (ctrl && sym == XK_l) {
          ui.addr_focused = true;
          addr_select_all(ui);
        } else if (ctrl && sym == XK_c && ui.addr_focused) {
          addr_copy();
        } else if (ctrl && sym == XK_x && ui.addr_focused) {
          addr_copy();
          addr_delete_sel(ui);
        } else if (ctrl && sym == XK_v && ui.addr_focused) {
          Window owner = XGetSelectionOwner(dpy, a_clip);
          if (owner == win) {
            addr_paste_local();
          } else if (owner != None) {
            ui.paste_pending = true;
            XDeleteProperty(dpy, win, a_prop);
            XConvertSelection(dpy, a_clip, a_utf8, a_prop, win, CurrentTime);
          }
        } else if (ui.addr_focused) {
          if (sym == XK_Return) {
            ui_navigate(ui, ui.address);
          } else if (sym == XK_BackSpace) {
            if (addr_has_sel(ui)) {
              addr_delete_sel(ui);
            } else if (ui.caret > 0) {
              /* strip the last UTF-8 code point before the caret */
              while (ui.caret > 0 && (ui.address[ui.caret - 1] & 0xC0) == 0x80) ui.caret--;
              if (ui.caret > 0) ui.caret--;
              ui.address.erase(ui.caret);
            }
          } else if (sym == XK_Escape) {
            ui.address.clear();
            addr_caret_end(ui);
          } else if (ctrl && sym == XK_a) {
            addr_select_all(ui);
          } else if (n > 0 && buf[0] >= 32 && buf[0] < 127 && ui.address.size() < 2000) {
            addr_insert(ui, std::string(buf, 1));
          }
        } else if (!ui.tabs.empty()) {
          /* page-focused keys: Tab moves focus, everything else goes to
           * the focused page element as a keyboard event */
          int vk = x11_keysym_to_vk(sym, buf, n);
          bool shift = (ev.xkey.state & ShiftMask) != 0;
          int mods = (shift ? 1 : 0) | (ctrl ? 2 : 0) | ((ev.xkey.state & Mod1Mask) ? 4 : 0);
          if (sym == XK_Tab || sym == 0xFE20 /* XK_ISO_Left_Tab */) {
            int prevented = vk ? square_send_key(ui.cur_inst(), vk, 1, mods) : 0;
            if (!prevented) square_focus_next(ui.cur_inst(), (sym == 0xFE20 || shift) ? 1 : 0);
          } else if (vk) {
            square_send_key(ui.cur_inst(), vk, 1, mods);
          }
        }
      } else if (ev.type == KeyRelease) {
        if (!ui.addr_focused && !ui.tabs.empty()) {
          char buf2[32];
          KeySym sym2;
          int n2 = XLookupString(&ev.xkey, buf2, sizeof(buf2), &sym2, nullptr);
          int vk = x11_keysym_to_vk(sym2, buf2, n2);
          if (vk) {
            int mods = ((ev.xkey.state & ShiftMask) ? 1 : 0) |
                       ((ev.xkey.state & ControlMask) ? 2 : 0) |
                       ((ev.xkey.state & Mod1Mask) ? 4 : 0);
            square_send_key(ui.cur_inst(), vk, 0, mods);
          }
        }
      } else if (ev.type == MotionNotify) {
        if (ui.addr_dragging) {
          size_t idx = addr_index_from_x(ui, ev.xmotion.x);
          ui.sel_a = ui.addr_anchor;
          ui.sel_b = idx;
          ui.caret = idx;
        } else if (ui.drag_sb) {
          square_scrollbar_drag(ui.cur_inst(), ev.xmotion.y - TOOLBAR_H);
        } else if (ev.xmotion.y >= TOOLBAR_H) {
          /* hover styles + JS mousemove tracking (page coords below toolbar) */
          square_send_mouse_move(ui.cur_inst(), (float)ev.xmotion.x,
                                 (float)(ev.xmotion.y - TOOLBAR_H));
        }
      } else if (ev.type == ButtonRelease && ev.xbutton.button == Button1) {
        bool was_sb = ui.drag_sb;
        ui.drag_sb = false;
        if (ui.addr_dragging) {
          ui.addr_dragging = false;
          if (ui.sel_a == ui.sel_b) addr_clear_sel(ui);
        } else if (!was_sb && ev.xbutton.y >= TOOLBAR_H) {
          square_send_click(ui.cur_inst(), (float)ev.xbutton.x,
                            (float)(ev.xbutton.y - TOOLBAR_H), 0);
        }
      } else if (ev.type == ButtonPress) {
        if (ev.xbutton.y < TOOLBAR_H) {
          int mx = ev.xbutton.x, my = ev.xbutton.y;
          if (my < TAB_STRIP_H) {
            /* tab strip: switch, close, or open */
            int px = TAB_PAD_L + (int)ui.tabs.size() * (TAB_W + TAB_GAP) + sp(ui, 13);
            if (mx >= px - sp(ui, 13) && mx <= px + sp(ui, 13)) {
              tab_new(ui);
            } else {
              for (size_t i = 0; i < ui.tabs.size(); i++) {
                int x = TAB_PAD_L + (int)i * (TAB_W + TAB_GAP);
                int cx = x + TAB_W - sp(ui, 14);
                if (mx >= cx - sp(ui, 6) && mx <= cx + sp(ui, 6)) {
                  tab_close(ui, i);
                  break;
                }
                if (mx >= x && mx <= x + TAB_W) {
                  tab_activate(ui, i);
                  break;
                }
              }
            }
          } else {
            int gx = ui.win_w - sp(ui, 12) - GEAR_W;
            int field_r = ui.win_w - sp(ui, 12) - GEAR_W - GEAR_GAP;
            /* back / reload buttons */
            if (mx >= gx && mx < ui.win_w - sp(ui, 12) &&
                my >= ADDR_Y && my < ADDR_Y + ADDR_H) {
              ui.addr_focused = false;
              ui_navigate(ui, "browser:settings");
            } else if (mx >= sp(ui, 8) && mx <= sp(ui, 26)) {
              if (ui.cur().can_back()) {
                ui.cur().go_back(ui.cur_inst());
                ui.address = ui.cur().url;
                addr_caret_end(ui);
              }
            } else if (mx >= sp(ui, 34) && mx <= sp(ui, 52)) {
              square_load_url(ui.cur_inst(), ui.cur().url.c_str());
            } else {
              bool in_field = mx >= ADDR_X && mx < field_r &&
                              my >= ADDR_Y && my < ADDR_Y + ADDR_H;
              ui.addr_focused = in_field;
              if (in_field) {
                size_t idx = addr_index_from_x(ui, mx);
                ui.caret = idx;
                addr_clear_sel(ui);
                ui.addr_anchor = idx;
                ui.addr_dragging = true;
              }
            }
            }
        } else if (ev.xbutton.button == Button1 &&
                   square_scrollbar_hit(ui.cur_inst(), ev.xbutton.x)) {
          ui.addr_focused = false;
          ui.drag_sb = true;
          square_scrollbar_drag(ui.cur_inst(), ev.xbutton.y - TOOLBAR_H);
        } else if (ev.xbutton.button == Button1) {
          ui.addr_focused = false; /* clicking the page blurs the field */
          square_send_mouse_down(ui.cur_inst(), (float)ev.xbutton.x,
                                 (float)(ev.xbutton.y - TOOLBAR_H), 0);
        } else if (ev.xbutton.button == Button4 || ev.xbutton.button == Button5) {
          /* wheel up/down */
          int pw = 0, ph = 0;
          square_get_page_size(ui.cur_inst(), &pw, &ph);
          int scroll_max = ph - ui.vh;
          if (scroll_max < 0) scroll_max = 0;
          int step = 3 * (ev.xbutton.button == Button4 ? -1 : 1) * 40;
          int sy = square_get_scroll(ui.cur_inst()) + step;
          if (sy < 0) sy = 0;
          if (sy > scroll_max) sy = scroll_max;
          square_set_scroll(ui.cur_inst(), sy);
        }
      } else if (ev.type == SelectionNotify && ui.paste_pending) {
        ui.paste_pending = false;
        Atom ptype = None;
        int fmt = 0;
        unsigned long n = 0, left = 0;
        unsigned char* data = nullptr;
        if (XGetWindowProperty(dpy, win, a_prop, 0, 1 << 16, True, AnyPropertyType,
                               &ptype, &fmt, &n, &left, &data) == Success && data && n > 0) {
          std::string text((const char*)data, n);
          /* strip a trailing CR from CRLF pastes */
          while (!text.empty() && (text.back() == '\r' || text.back() == '\n')) text.pop_back();
          if (!text.empty()) addr_insert(ui, text);
          XFree(data);
        }
      } else if (ev.type == SelectionRequest) {
        XSelectionRequestEvent* req = &ev.xselectionrequest;
        XSelectionEvent snd;
        memset(&snd, 0, sizeof(snd));
        snd.type = SelectionNotify;
        snd.display = req->display;
        snd.requestor = req->requestor;
        snd.selection = req->selection;
        snd.target = req->target;
        snd.property = req->property;
        snd.time = req->time;
        if ((req->target == a_utf8 || req->target == XA_STRING) && !ui.clip.empty()) {
          XChangeProperty(dpy, req->requestor, req->property, req->target, 8, PropModeReplace,
                          (const unsigned char*)ui.clip.data(), (int)ui.clip.size());
        } else {
          snd.property = None;
        }
        XSendEvent(dpy, req->requestor, False, 0, (XEvent*)&snd);
      } else if (ev.type == SelectionClear) {
        ui.clip.clear();
      } else if (ev.type == ClientMessage) {
        if ((Atom)ev.xclient.data.l[0] == wm_delete) quit = true;
      }
    }
    ui_apply_scale(ui);
    /* periodic repaint while loading / on state change; also drives caret blink */
    double now = (double)clock() / CLOCKS_PER_SEC;
    bool changed = false;
    bool any_loading = false;
    for (size_t i = 0; i < ui.tabs.size(); i++) {
      Tab& t = ui.tabs[i];
      int st = square_get_state(t.inst);
      if (st != SQ_STATE_IDLE && st != SQ_STATE_READY && st != SQ_STATE_ERROR) any_loading = true;
      bool state_changed = (st != t.last_state);
      if (state_changed) { t.last_state = st; changed = true; }
      /* URL changes on redirects, link clicks and JS navigation do not
       * coincide with READY transitions: poll it every pass (ignoring the
       * previous page URL still reported while the next load is starting) */
      {
        const char* cur = square_get_url(t.inst);
        if (cur && *cur && t.stale_url != cur && t.url != cur) t.url = cur;
      }
      if (i == ui.active && !ui.addr_focused && !t.url.empty() && ui.address != t.url) {
        ui.address = t.url;
        addr_caret_end(ui);
      }
      if (state_changed && (st == SQ_STATE_READY || st == SQ_STATE_ERROR)) {
        const char* title = square_get_title(t.inst);
        if (title && *title) t.title = title;
        if (i == ui.active) {
          const std::string& ti = ui.tabs[ui.active].title;
          std::string tt = (ti.empty() ? "Square" : ti) + std::string(" — Square");
          XStoreName(dpy, win, tt.c_str());
        }
      }
    }
    if (changed || (now - ui.last_repaint > (any_loading ? 0.05 : 0.15)) ||
        square_get_state(ui.cur_inst()) == SQ_STATE_READY) {
      ui_render_frame(ui);
      ui_draw_toolbar(ui);
      XFlush(dpy);
      ui.last_repaint = now;
    }
    usleep(15000);
  }

  if (ui.img) XDestroyImage(ui.img);
  XFreeGC(dpy, ui.gc);
  XDestroyWindow(dpy, win);
  XCloseDisplay(dpy);
  return 0;
}

#endif /* __linux__ */

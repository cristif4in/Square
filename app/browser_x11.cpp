#ifdef __linux__

#define SQUARE_REMOTE_BROWSER 1 /* remote-instance backend, see square.h */
#include <square.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/keysym.h>
#include <X11/cursorfont.h>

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

#include "cui_browser_ui.h"
#include "tab_ipc.h"

int run_headless(square_instance* inst, const std::string& url, int vw, int vh,
                 const std::string& out, int full_page);

struct Tab {
  square_instance* inst = nullptr;
  std::string title = "New Tab";
  std::string url;
  int last_state = -1;
  std::vector<std::string> history;
  size_t hpos = 0;
  std::string stale_url;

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
  int vw = 0, vh = 0;
  double ui_scale = 1.0;
  int win_w = 0, win_h = 0;
  int image_w = 0, image_h = 0;
  Cursor cursors[10] = {};
  int cursor_kind = -1;
  float pointer_x = 0, pointer_y = 0;
  bool pointer_valid = false;
  CUIBrowserUI cui;
  square_instance* inst = nullptr;
  int last_state = -1;
  double last_repaint = 0;
  std::vector<Tab> tabs;
  size_t active = 0;
  cui_texture page_tex = 0;
  std::vector<uint8_t> page_rgba;
  std::vector<uint8_t> page_bgra;
  int page_w = 0, page_h = 0;
  uint64_t page_ver = 0;
  bool page_needs_render = true;

  Tab& cur() { return tabs[active]; }
  square_instance* cur_inst() { return tabs[active].inst; }
};

static int sp(BrowserUI& ui, int v) { return (int)std::lround((double)v * ui.ui_scale); }

static unsigned int x11_cursor_shape(int kind) {
  static const unsigned int shapes[] = {
      XC_left_ptr, XC_hand2, XC_xterm, XC_watch, XC_crosshair,
      XC_fleur, XC_pirate, XC_sb_h_double_arrow, XC_sb_v_double_arrow,
      XC_question_arrow};
  if (kind < 0 || kind >= (int)(sizeof(shapes) / sizeof(shapes[0]))) kind = 0;
  return shapes[kind];
}

static void x11_set_cursor(BrowserUI& ui, int kind) {
  if (kind < 0 || kind >= 10) kind = 0;
  if (ui.cursor_kind == kind) return;
  if (!ui.cursors[kind]) ui.cursors[kind] = XCreateFontCursor(ui.dpy, x11_cursor_shape(kind));
  if (ui.cursors[kind]) XDefineCursor(ui.dpy, ui.win, ui.cursors[kind]);
  ui.cursor_kind = kind;
}

static int cui_cursor_kind(BrowserUI& ui) {
  switch (ui.cui.ui ? cui_get_cursor(ui.cui.ui) : CUI_CURSOR_ARROW) {
    case CUI_CURSOR_HAND: return 1;
    case CUI_CURSOR_TEXT: return 2;
    case CUI_CURSOR_RESIZE_EW: return 7;
    case CUI_CURSOR_RESIZE_NS: return 8;
    case CUI_CURSOR_MOVE: return 5;
    case CUI_CURSOR_NOT_ALLOWED: return 6;
    default: return 0;
  }
}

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

static bool has_url_scheme(const std::string& s);

static void ui_navigate(BrowserUI& ui, std::string url) {
  size_t a = url.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return;
  size_t b = url.find_last_not_of(" \t\r\n");
  url = url.substr(a, b - a + 1);
  {
    std::string clean;
    clean.reserve(url.size());
    for (char c : url)
      if (c != '\t' && c != '\r' && c != '\n') clean.push_back(c);
    url.swap(clean);
  }
  if (url.empty()) return;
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
      if (url.rfind("localhost", 0) == 0 || url.rfind("127.", 0) == 0 || url.rfind("::1", 0) == 0)
        url = "http://" + url;
      else
        url = "https://" + url;
    }
  }
  { const char* s = square_get_url(ui.cur_inst()); ui.cur().stale_url = s ? s : ""; }
  ui.cur().url = url;
  ui.cur().push_history(url);
  strncpy(ui.cui.address, url.c_str(), sizeof(ui.cui.address) - 1);
  ui.cui.address[sizeof(ui.cui.address) - 1] = '\0';
  ui.cui.addr_focused = false;
  square_load_url(ui.cur_inst(), url.c_str());
}

static bool has_url_scheme(const std::string& s) {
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

static void tab_activate(BrowserUI& ui, size_t i) {
  if (i >= ui.tabs.size()) return;
  ui.active = i;
  strncpy(ui.cui.address, ui.tabs[i].url.c_str(), sizeof(ui.cui.address) - 1);
  ui.cui.address[sizeof(ui.cui.address) - 1] = '\0';
  ui.cui.addr_focused = false;
}

static void tab_new(BrowserUI& ui) {
  Tab t;
  t.inst = square_create();
  ui.tabs.push_back(t);
  tab_activate(ui, ui.tabs.size() - 1);
  ui.cui.addr_focused = true;
  square_load_html(t.inst, "<html><body></body></html>", "about:blank");
}

static void tab_close(BrowserUI& ui, size_t i) {
  if (i >= ui.tabs.size()) return;
  square_instance* dead = ui.tabs[i].inst;
  std::thread([dead]() { square_destroy(dead); }).detach();
  ui.tabs.erase(ui.tabs.begin() + (long)i);
  if (ui.tabs.empty()) exit(0);
  if (ui.active >= ui.tabs.size()) ui.active = ui.tabs.size() - 1;
  else if (ui.active > i) ui.active--;
  tab_activate(ui, ui.active);
}

static int x11_key_to_vk(KeySym sym, const char* buf, int n) {
  switch (sym) {
    case XK_Return: case XK_KP_Enter: return 13;
    case XK_Tab: case 0xFE20: return 9;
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

static int x11_key_to_cui_key(KeySym sym, const char* buf, int n) {
  switch (sym) {
    case XK_Return: case XK_KP_Enter: return CUI_KEY_ENTER;
    case XK_Tab: case 0xFE20: return CUI_KEY_TAB;
    case XK_Escape: return CUI_KEY_ESCAPE;
    case XK_BackSpace: return CUI_KEY_BACKSPACE;
    case XK_Delete: return CUI_KEY_DELETE;
    case XK_Home: return CUI_KEY_HOME;
    case XK_End: return CUI_KEY_END;
    case XK_Prior: return CUI_KEY_PAGE_UP;
    case XK_Next: return CUI_KEY_PAGE_DOWN;
    case XK_Left: return CUI_KEY_LEFT;
    case XK_Up: return CUI_KEY_UP;
    case XK_Right: return CUI_KEY_RIGHT;
    case XK_Down: return CUI_KEY_DOWN;
    case XK_space: return CUI_KEY_SPACE;
    default: break;
  }
  if (sym >= XK_F1 && sym <= XK_F12) return CUI_KEY_F1 + (int)(sym - XK_F1);
  if (n > 0 && buf) {
    char c = buf[0];
    if (c >= 'a' && c <= 'z') return CUI_KEY_A + (c - 'a');
    if (c >= 'A' && c <= 'Z') return CUI_KEY_A + (c - 'A');
    if (c >= '0' && c <= '9') return CUI_KEY_0 + (c - '0');
    switch (c) {
      case ';': case ':': return CUI_KEY_SEMICOLON;
      case '=': case '+': return CUI_KEY_EQUAL;
      case ',': case '<': return CUI_KEY_COMMA;
      case '-': case '_': return CUI_KEY_MINUS;
      case '.': case '>': return CUI_KEY_PERIOD;
      case '/': case '?': return CUI_KEY_SLASH;
      case '`': case '~': return CUI_KEY_GRAVE;
      case '[': case '{': return CUI_KEY_LEFT_BRACKET;
      case '\\': case '|': return CUI_KEY_BACKSLASH;
      case ']': case '}': return CUI_KEY_RIGHT_BRACKET;
      case '\'': case '"': return CUI_KEY_APOSTROPHE;
      case ' ': return CUI_KEY_SPACE;
      default: break;
    }
  }
  return CUI_KEY_NONE;
}

static void ui_apply_scale(BrowserUI& ui) {
  const char* v = square_get_setting(nullptr, "ui.scale");
  double s = v ? std::atof(v) : 1.0;
  if (!(s >= 1.0)) s = 1.0;
  if (s > 5.0) s = 5.0;
  if (std::fabs(s - ui.ui_scale) < 0.001) return;
  ui.ui_scale = s;
  /* CUI must learn the new scale even when the window size did not change. */
  cui_ui_set_scale(ui.cui, (float)s);
  ui.vw = ui.win_w;
  ui.vh = std::max(50, ui.win_h - (int)(kToolbarHeight * ui.cui.ui_scale + 0.5f));
  for (auto& t : ui.tabs) square_set_viewport(t.inst, ui.vw, ui.vh);
}

static void render_page_node(BrowserUI& ui) {
  {
    int tb = (int)(kToolbarHeight * ui.cui.ui_scale + 0.5f);
    if (ui.vw != ui.win_w || ui.vh != ui.win_h - tb) {
      ui.vw = ui.win_w;
      ui.vh = std::max(50, ui.win_h - tb);
      square_set_viewport(ui.cur_inst(), ui.vw, ui.vh);
    }
  }
  if (!ui.cui.ui || ui.vw <= 0 || ui.vh <= 0 || !ui.cur_inst()) return;
  if (!ui.page_tex || ui.page_w != ui.vw || ui.page_h != ui.vh) {
    if (ui.page_tex) { cui_image_destroy(ui.cui.ui, ui.page_tex); ui.page_tex = 0; }
    ui.page_w = ui.vw;
    ui.page_h = ui.vh;
    ui.page_rgba.resize((size_t)ui.vw * (size_t)ui.vh * 4);
    ui.page_bgra.resize((size_t)ui.vw * (size_t)ui.vh * 4);
    ui.page_tex = cui_image_create(ui.cui.ui, ui.vw, ui.vh, ui.page_rgba.data());
    ui.page_needs_render = true;
  }
  if (!ui.page_tex) return;
  uint64_t ver = square_get_frame_version(ui.cur_inst());
  if ((ui.page_needs_render || ver != ui.page_ver) &&
      square_render_bgra(ui.cur_inst(), ui.page_bgra.data(), ui.vw * 4, ui.vh)) {
    size_t n = (size_t)ui.page_w * (size_t)ui.page_h;
    for (size_t i = 0; i < n; i++) {
      ui.page_rgba[i * 4 + 0] = ui.page_bgra[i * 4 + 2];
      ui.page_rgba[i * 4 + 1] = ui.page_bgra[i * 4 + 1];
      ui.page_rgba[i * 4 + 2] = ui.page_bgra[i * 4 + 0];
      ui.page_rgba[i * 4 + 3] = ui.page_bgra[i * 4 + 3];
    }
    cui_image_update(ui.cui.ui, ui.page_tex, 0, 0, ui.page_w, ui.page_h, ui.page_rgba.data(),
                     ui.page_w * 4);
    ui.page_ver = ver;
    ui.page_needs_render = false;
  }
  cui_image_opts opts{};
  opts.width = CUI_FILL;
  opts.height = CUI_FILL;
  cui_image_ex(ui.cui.ui, ui.page_tex, &opts);
}

static void x11_present(BrowserUI& ui) {
  if (!ui.img || ui.image_w != ui.win_w || ui.image_h != ui.win_h) {
    if (ui.img) XDestroyImage(ui.img);
    ui.img = XCreateImage(ui.dpy, DefaultVisual(ui.dpy, DefaultScreen(ui.dpy)),
                          24, ZPixmap, 0, (char*)ui.cui.buffer,
                          ui.win_w, ui.win_h, 32, ui.win_w * 4);
    ui.image_w = ui.img ? ui.win_w : 0;
    ui.image_h = ui.img ? ui.win_h : 0;
  }
  if (ui.img) XPutImage(ui.dpy, ui.win, ui.gc, ui.img, 0, 0, 0, 0, ui.win_w, ui.win_h);
}

int run_x11(square_instance* inst, const std::string& url, int vw, int vh) {
  BrowserUI ui;
  ui.inst = inst;
  Tab t0;
  t0.inst = inst;
  ui.tabs.push_back(t0);

  /* Initialize CUI */
  cui_ui_init(ui.cui);
  strncpy(ui.cui.address, url.c_str(), sizeof(ui.cui.address) - 1);
  ui.cui.address[sizeof(ui.cui.address) - 1] = '\0';

  XInitThreads();
  Display* dpy = XOpenDisplay(nullptr);
  if (!dpy) {
    cui_ui_shutdown(ui.cui);
    return run_headless(inst, url, vw, vh, "square_page.png", 0);
  }
  ui.dpy = dpy;
  int screen = DefaultScreen(dpy);
  Visual* visual = DefaultVisual(dpy, screen);
  if (visual->c_class != TrueColor) {
    XCloseDisplay(dpy);
    cui_ui_shutdown(ui.cui);
    return run_headless(inst, url, vw, vh, "square_page.png", 0);
  }
  ui.win_w = vw;
  ui.win_h = vh + (int)kToolbarHeight;
  Window win = XCreateSimpleWindow(dpy, RootWindow(dpy, screen), 40, 40, ui.win_w, ui.win_h, 1,
                                   BlackPixel(dpy, screen), WhitePixel(dpy, screen));
  ui.win = win;
  XSelectInput(dpy, win, ExposureMask | KeyPressMask | KeyReleaseMask | ButtonPressMask | ButtonReleaseMask |
                        PointerMotionMask | StructureNotifyMask | FocusChangeMask);
  XStoreName(dpy, win, "Square Browser");
  XMapWindow(dpy, win);
  ui.gc = XCreateGC(dpy, win, 0, nullptr);

  cui_ui_resize(ui.cui, ui.win_w, ui.win_h);

  ui_navigate(ui, url); /* kick off the initial load */

  Atom wm_delete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
  XSetWMProtocols(dpy, win, &wm_delete, 1);

  bool quit = false;
  while (!quit) {
    while (XPending(dpy)) {
      XEvent ev;
      XNextEvent(dpy, &ev);
      if (ev.type == Expose) {
        /* Full redraw next iteration */
      } else if (ev.type == ConfigureNotify) {
        if (ev.xconfigure.width != ui.win_w || ev.xconfigure.height != ui.win_h) {
          ui.win_w = ev.xconfigure.width;
          ui.win_h = ev.xconfigure.height;
          cui_ui_resize(ui.cui, ui.win_w, ui.win_h);
          ui.vw = ui.win_w;
          ui.vh = std::max(50, ui.win_h - (int)kToolbarHeight);
          for (auto& t : ui.tabs) square_set_viewport(t.inst, ui.vw, ui.vh);
        }
      } else if (ev.type == KeyPress) {
        char buf[32];
        KeySym sym;
        int n = XLookupString(&ev.xkey, buf, sizeof(buf), &sym, nullptr);
        bool ctrl = (ev.xkey.state & ControlMask) != 0;
        bool shift = (ev.xkey.state & ShiftMask) != 0;
        bool alt = (ev.xkey.state & Mod1Mask) != 0;
        int mods = (shift ? 1 : 0) | (ctrl ? 2 : 0) | (alt ? 4 : 0);

        if (ctrl && sym == XK_t) { tab_new(ui); }
        else if (ctrl && sym == XK_w) { tab_close(ui, ui.active); }
        else if (ctrl && sym == XK_Tab) {
          if (!ui.tabs.empty()) tab_activate(ui, (ui.active + 1) % ui.tabs.size());
        } else if (ctrl && sym == XK_l) {
          ui.cui.addr_focused = true;
        } else if (ui.cui.addr_focused || cui_ui_is_over_toolbar(ui.cui, 0, 0)) {
          int ck = x11_key_to_cui_key(sym, buf, n);
          if (ck != CUI_KEY_NONE) {
            cui_ui_input_cui_key(ui.cui, ck, true, mods);
          }
          if (n > 0 && buf[0] >= 32 && buf[0] < 127) {
            cui_ui_input_text(ui.cui, buf);
          }
        } else if (!ui.tabs.empty()) {
          int vk = x11_key_to_vk(sym, buf, n);
          if (sym == XK_Tab || sym == 0xFE20) {
            int prevented = vk ? square_send_key(ui.cur_inst(), vk, 1, mods) : 0;
            if (!prevented) square_focus_next(ui.cur_inst(), (sym == 0xFE20 || shift) ? 1 : 0);
          } else if (vk) {
            square_send_key(ui.cur_inst(), vk, 1, mods);
          }
        }
      } else if (ev.type == KeyRelease) {
        if (!(ev.xkey.state & (ControlMask | ShiftMask | Mod1Mask))) {
          char buf3[8]; KeySym sym3; XLookupString(&ev.xkey, buf3, sizeof(buf3), &sym3, nullptr);
          if (sym3 >= XK_1 && sym3 <= XK_4) continue;
        }
        if (ui.cui.addr_focused) {
          char buf2[32];
          KeySym sym2;
          int n2 = XLookupString(&ev.xkey, buf2, sizeof(buf2), &sym2, nullptr);
          int ck2 = x11_key_to_cui_key(sym2, buf2, n2);
          bool shift2 = (ev.xkey.state & ShiftMask) != 0;
          bool ctrl2 = (ev.xkey.state & ControlMask) != 0;
          bool alt2 = (ev.xkey.state & Mod1Mask) != 0;
          if (sym2 == XK_Shift_L || sym2 == XK_Shift_R) shift2 = false;
          if (sym2 == XK_Control_L || sym2 == XK_Control_R) ctrl2 = false;
          if (sym2 == XK_Alt_L || sym2 == XK_Alt_R) alt2 = false;
          int mods2 = (shift2 ? 1 : 0) | (ctrl2 ? 2 : 0) | (alt2 ? 4 : 0);
          cui_ui_input_cui_key(ui.cui, ck2, false, mods2);
        } else if (!ui.tabs.empty()) {
          char buf2[32];
          KeySym sym2;
          int n2 = XLookupString(&ev.xkey, buf2, sizeof(buf2), &sym2, nullptr);
          int vk = x11_key_to_vk(sym2, buf2, n2);
          if (vk) {
            int mods = ((ev.xkey.state & ShiftMask) ? 1 : 0) |
                       ((ev.xkey.state & ControlMask) ? 2 : 0) |
                       ((ev.xkey.state & Mod1Mask) ? 4 : 0);
            square_send_key(ui.cur_inst(), vk, 0, mods);
          }
        }
      } else if (ev.type == MotionNotify) {
        float mx = (float)ev.xmotion.x, my = (float)ev.xmotion.y;
        ui.pointer_x = mx;
        ui.pointer_y = my;
        ui.pointer_valid = true;
        if (ui.drag_sb) {
          square_scrollbar_drag(ui.cur_inst(), ev.xmotion.y - (int)kToolbarHeight);
          x11_set_cursor(ui, 8);
        } else if (ui.cui.more_menu_open || cui_ui_is_over_toolbar(ui.cui, mx, my)) {
          cui_ui_input_mouse_move(ui.cui, mx, my);
          x11_set_cursor(ui, cui_cursor_kind(ui));
        } else if (ev.xmotion.y >= (int)kToolbarHeight) {
          square_send_mouse_move(ui.cur_inst(), mx, my - (float)kToolbarHeight);
          x11_set_cursor(ui, square_cursor_at(ui.cur_inst(), mx, my - (float)kToolbarHeight));
        } else {
          x11_set_cursor(ui, 0);
        }
      } else if (ev.type == ButtonRelease && ev.xbutton.button == Button1) {
        bool was_sb = ui.drag_sb;
        ui.drag_sb = false;
        float mx = (float)ev.xbutton.x, my = (float)ev.xbutton.y;
        if (ui.cui.more_menu_open || cui_ui_is_over_toolbar(ui.cui, mx, my)) {
          cui_ui_input_mouse_button(ui.cui, 1, false);
        } else if (!was_sb && ev.xbutton.y >= (int)kToolbarHeight) {
          square_send_click(ui.cur_inst(), mx, my - (float)kToolbarHeight, 0);
        }
      } else if (ev.type == ButtonPress) {
        float mx = (float)ev.xbutton.x, my = (float)ev.xbutton.y;
        if (ui.cui.more_menu_open) {
          cui_ui_input_mouse_button(ui.cui, 1, true);
        } else if (ev.xbutton.y < (int)(kToolbarHeight * ui.cui.ui_scale + 0.5f)) {
          ui.cui.addr_focused = true;
          cui_ui_input_mouse_button(ui.cui, 1, true);
        } else if (ev.xbutton.button == Button1 &&
                   square_scrollbar_hit(ui.cur_inst(), (int)mx)) {
          ui.cui.addr_focused = false;
          ui.drag_sb = true;
          square_scrollbar_drag(ui.cur_inst(), (int)(my - (float)kToolbarHeight));
        } else if (ev.xbutton.button == Button1) {
          ui.cui.addr_focused = false;
          square_send_mouse_down(ui.cur_inst(), mx, my - (float)kToolbarHeight, 0);
        } else if (ev.xbutton.button == Button4 || ev.xbutton.button == Button5) {
          if (ui.cui.more_menu_open) {
            cui_ui_input_scroll(ui.cui, 0, ev.xbutton.button == Button4 ? 120.f : -120.f);
          } else {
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
        }
      } else if (ev.type == ClientMessage) {
        if ((Atom)ev.xclient.data.l[0] == wm_delete) quit = true;
      } else if (ev.type == FocusIn) {
        cui_ui_input_focus(ui.cui, true);
      } else if (ev.type == FocusOut) {
        cui_ui_input_focus(ui.cui, false);
      }
    }

    if (ui.pointer_valid) {
      if (ui.cui.more_menu_open || cui_ui_is_over_toolbar(ui.cui, ui.pointer_x, ui.pointer_y))
        x11_set_cursor(ui, cui_cursor_kind(ui));
      else if (ui.pointer_y >= (float)(int)kToolbarHeight)
        x11_set_cursor(ui, square_cursor_at(ui.cur_inst(), ui.pointer_x,
                                           ui.pointer_y - (float)kToolbarHeight));
      else
        x11_set_cursor(ui, 0);
    }

    /* CUI frame */
    cui_ui_begin_frame(ui.cui);

    /* Build tab arrays for CUI */
    std::vector<const char*> tab_titles;
    tab_titles.reserve(ui.tabs.size());
    for (auto& t : ui.tabs) {
      tab_titles.push_back(t.title.c_str());
    }

    bool any_loading = false;
    for (auto& t : ui.tabs) {
      int st = square_get_state(t.inst);
      if (st != SQ_STATE_IDLE && st != SQ_STATE_READY && st != SQ_STATE_ERROR) any_loading = true;
    }
    ui.cui.load_progress = ui.tabs.empty() ? 0.f : square_get_progress(ui.cur().inst);

    bool can_back = !ui.tabs.empty() && ui.cur().can_back();

    // Favicons: mirror each tab's icon pixels into the toolbar so the tab strip
    // can draw them. The UI module owns texture creation and drops entries past
    // the tab count, so this only grows the vector. get_favicon_version() is a
    // cheap counter, so pixels are copied only when the icon actually changed.
    if (ui.cui.tab_favicons.size() < ui.tabs.size())
      ui.cui.tab_favicons.resize(ui.tabs.size());
    for (size_t i = 0; i < ui.tabs.size(); i++) {
      CUIBrowserUI::TabFavicon& f = ui.cui.tab_favicons[i];
      uint64_t ver = get_favicon_version(ui.tabs[i].inst);
      if (ver == f.ver) continue;
      f.ver = ver;
      int fw = 0, fh = 0;
      int need = get_favicon(ui.tabs[i].inst, nullptr, 0, &fw, &fh);
      if (need <= 0) { f.rgba.clear(); f.w = f.h = 0; continue; }
      std::vector<uint8_t> pix((size_t)need);
      int got = get_favicon(ui.tabs[i].inst, pix.data(), (size_t)need, &fw, &fh);
      if (got != need || fw <= 0 || fh <= 0) { f.rgba.clear(); f.w = f.h = 0; continue; }
      f.rgba.swap(pix);
      f.w = fw;
      f.h = fh;
    }

    CUIToolbarAction act = cui_ui_toolbar(ui.cui,
                                          (int)ui.tabs.size(),
                                          tab_titles.data(),
                                          ui.active,
                                          any_loading,
                                          can_back,
                                          false);

    /* Handle CUI toolbar actions */
    if (act == CUI_ACTION_NAVIGATE) {
      ui_navigate(ui, std::string(ui.cui.address));
    } else if (act == CUI_ACTION_BACK) {
      if (ui.cur().can_back()) ui.cur().go_back(ui.cur_inst());
    } else if (act == CUI_ACTION_RELOAD) {
      square_load_url(ui.cur_inst(), ui.cur().url.c_str());
    } else if (act == CUI_ACTION_NEW_TAB) {
      tab_new(ui);
    } else if (act == CUI_ACTION_TAB_CLOSED && ui.cui.tab_close_index != (size_t)-1) {
      tab_close(ui, ui.cui.tab_close_index);
    } else if (act == CUI_ACTION_TAB_SWITCHED && ui.cui.tab_switch_index != (size_t)-1) {
      tab_activate(ui, ui.cui.tab_switch_index);
    } else if (act == CUI_ACTION_SETTINGS) {
      ui_navigate(ui, "browser:settings");
    }

    ui_apply_scale(ui);

    /* Poll tab states, URLs, titles */
    for (size_t i = 0; i < ui.tabs.size(); i++) {
      Tab& t = ui.tabs[i];
      int st = square_get_state(t.inst);
      bool state_changed = (st != t.last_state);
      if (state_changed) { t.last_state = st; }
      const char* cur = square_get_url(t.inst);
      if (cur && *cur && t.stale_url != cur && t.url != cur) t.url = cur;
      if (i == ui.active && !ui.cui.addr_focused && !t.url.empty() &&
          std::string(ui.cui.address) != t.url) {
        strncpy(ui.cui.address, t.url.c_str(), sizeof(ui.cui.address) - 1);
        ui.cui.address[sizeof(ui.cui.address) - 1] = '\0';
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

    render_page_node(ui);
    cui_ui_render(ui.cui);
    x11_present(ui);
    square_telemetry_tick();
    XFlush(dpy);

    ui.last_repaint = (double)clock() / CLOCKS_PER_SEC;
    usleep(15000);
  }

  if (ui.img) XDestroyImage(ui.img);
  if (ui.page_tex && ui.cui.ui) cui_image_destroy(ui.cui.ui, ui.page_tex);
  for (Cursor cursor : ui.cursors) if (cursor) XFreeCursor(dpy, cursor);
  XFreeGC(dpy, ui.gc);
  XDestroyWindow(dpy, win);
  XCloseDisplay(dpy);
  cui_ui_shutdown(ui.cui);
  return 0;
}

#endif /* __linux__ */

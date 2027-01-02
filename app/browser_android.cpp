#include "cui_browser_ui.h"

#include <square.h>
#include <cui/cui_app.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef __ANDROID__
extern "C" void square_android_show_keyboard(const char* seed);
extern "C" void square_android_hide_keyboard(void);
extern "C" int square_android_ime_text(char* out, int cap);
extern "C" int square_android_ime_enter(void);
#endif

namespace {

struct Tab {
  square_instance* engine = nullptr;
  std::string title = "New Tab";
  std::string url;
  std::vector<std::string> history;
  size_t history_pos = 0;
  int last_state = SQ_STATE_IDLE;
  int viewport_w = 0, viewport_h = 0;
  float hidpi = 0;
  uint64_t rendered_frame = ~uint64_t{0};
};

struct Browser {
  CUIBrowserUI toolbar;
  std::vector<Tab> tabs;
  size_t active = 0;
  cui_ctx* ui = nullptr;
  cui_texture page_texture = 0;
  std::vector<uint8_t> bgra;
  std::vector<uint8_t> rgba;
  int pixel_w = 0, pixel_h = 0;
  float density = 1;
  float page_top = kToolbarHeight;
  bool pointer_down = false;
  bool page_drag = false;
  bool kb_shown = false; // soft keyboard visibility mirrors addr_focused
  char ime_last[2048] = "";
  float down_x = 0, down_y = 0, last_y = 0;
  int drag_scroll = 0;

  Tab& tab() { return tabs[active]; }
};

static std::string normalize_url(std::string text) {
  size_t a = text.find_first_not_of(" \t\r\n");
  size_t b = text.find_last_not_of(" \t\r\n");
  if (a == std::string::npos) return "browser:settings";
  text = text.substr(a, b - a + 1);
  {
    std::string clean;
    clean.reserve(text.size());
    for (char c : text)
      if (c != '\t' && c != '\r' && c != '\n') clean.push_back(c);
    text.swap(clean);
  }
  if (text.find(' ') != std::string::npos) {
    std::string q;
    for (char c : text) q += c == ' ' ? '+' : c;
    return "https://www.google.com/search?q=" + q;
  }
  if (text.rfind("browser:", 0) == 0 || text.rfind("http://", 0) == 0 ||
      text.rfind("https://", 0) == 0 || text.rfind("file:", 0) == 0 ||
      text.rfind("data:", 0) == 0 || text.rfind("about:", 0) == 0)
    return text;
  if (text == "localhost" || text.find('.') != std::string::npos)
    return "https://" + text;
  return "https://www.google.com/search?q=" + text;
}

static void navigate(Tab& tab, const std::string& raw) {
  std::string url = normalize_url(raw);
  if (!tab.history.empty() && tab.history[tab.history_pos] == url) {
    square_load_url(tab.engine, url.c_str());
    return;
  }
  if (tab.history.empty()) tab.history.push_back(url);
  else {
    tab.history.resize(tab.history_pos + 1);
    tab.history.push_back(url);
  }
  tab.history_pos = tab.history.size() - 1;
  if (tab.history.size() > 64) {
    tab.history.erase(tab.history.begin());
    --tab.history_pos;
  }
  tab.url = url;
  square_load_url(tab.engine, url.c_str());
}

static void record_page_navigation(Tab& tab, const std::string& url) {
  if (url.empty() || url == tab.url) return;
  if (!tab.history.empty() && tab.history[tab.history_pos] == url) {
    tab.url = url;
    return;
  }
  if (tab.history.empty()) {
    tab.history.push_back(url);
    tab.history_pos = 0;
  } else {
    tab.history.resize(tab.history_pos + 1);
    tab.history.push_back(url);
    tab.history_pos = tab.history.size() - 1;
  }
  if (tab.history.size() > 64) {
    tab.history.erase(tab.history.begin());
    --tab.history_pos;
  }
  tab.url = url;
}

static void create_tab(Browser& b, const std::string& url = "browser:settings") {
  Tab t;
  t.engine = square_create();
  if (!t.engine) return;
  t.url = url;
  t.history.push_back(url);
  t.history_pos = 0;
  b.tabs.push_back(std::move(t));
  b.active = b.tabs.size() - 1;
  square_load_url(b.tab().engine, url.c_str());
}

static void close_tab(Browser& b, size_t index) {
  if (index >= b.tabs.size()) return;
  square_destroy(b.tabs[index].engine);
  b.tabs.erase(b.tabs.begin() + (ptrdiff_t)index);
  if (b.tabs.empty()) create_tab(b);
  else {
    if (index < b.active) --b.active;
    if (b.active >= b.tabs.size()) b.active = b.tabs.size() - 1;
  }
}

static bool can_back(const Tab& t) { return t.history_pos > 0; }
static bool can_forward(const Tab& t) { return t.history_pos + 1 < t.history.size(); }

static int vk_from_cui(cui_key key) {
  switch (key) {
    case CUI_KEY_BACKSPACE: return 8;
    case CUI_KEY_TAB: return 9;
    case CUI_KEY_ENTER: return 13;
    case CUI_KEY_ESCAPE: return 27;
    case CUI_KEY_SPACE: return 32;
    case CUI_KEY_PAGE_UP: return 33;
    case CUI_KEY_PAGE_DOWN: return 34;
    case CUI_KEY_END: return 35;
    case CUI_KEY_HOME: return 36;
    case CUI_KEY_LEFT: return 37;
    case CUI_KEY_UP: return 38;
    case CUI_KEY_RIGHT: return 39;
    case CUI_KEY_DOWN: return 40;
    case CUI_KEY_DELETE: return 46;
    default:
      if (key >= CUI_KEY_A && key <= CUI_KEY_Z) return 'A' + (key - CUI_KEY_A);
      if (key >= CUI_KEY_0 && key <= CUI_KEY_9) return '0' + (key - CUI_KEY_0);
      return 0;
  }
}

static bool input_hook(cui_ctx*, const cui_input_event* ev, void* user) {
  Browser& b = *(Browser*)user;
  if (b.tabs.empty()) return false;
  // Menu open: let CUI handle input so dropdown items stay tappable.
  if (b.toolbar.more_menu_open) return false;
  Tab& t = b.tab();
  cui_vec2 pos = ev->position;
  if (ev->kind == CUI_INPUT_MOUSE_BUTTON || ev->kind == CUI_INPUT_SCROLL)
    pos = cui_mouse_pos(b.ui);
  if (ev->kind == CUI_INPUT_MOUSE_MOVE) {
    if (pos.y < b.page_top) return false;
    float x = pos.x * b.density;
    float y = (pos.y - b.page_top) * b.density;
    if (b.pointer_down) {
      if (std::fabs(pos.y - b.down_y) > 8) b.page_drag = true;
      if (b.page_drag) {
        square_set_scroll(t.engine, b.drag_scroll - (int)std::lround((pos.y - b.down_y) * b.density));
      } else {
        square_send_mouse_move(t.engine, x, y);
      }
    } else {
      square_send_mouse_move(t.engine, x, y);
    }
    return true;
  }
  if (ev->kind == CUI_INPUT_MOUSE_BUTTON && pos.y >= b.page_top) {
    float x = pos.x * b.density;
    float y = (pos.y - b.page_top) * b.density;
    if (ev->down) {
      b.toolbar.addr_focused = false;
      cui_ui_blur(b.toolbar);
      b.pointer_down = true;
      b.page_drag = false;
      b.down_x = pos.x;
      b.down_y = b.last_y = pos.y;
      b.drag_scroll = square_get_scroll(t.engine);
      square_send_mouse_down(t.engine, x, y, 0);
    } else if (b.pointer_down) {
      if (!b.page_drag) square_send_click(t.engine, x, y, 0);
      b.pointer_down = false;
      b.page_drag = false;
    }
    return true;
  }
  if (ev->kind == CUI_INPUT_MOUSE_BUTTON && pos.y < b.page_top && ev->down) {
    b.toolbar.addr_focused = false;
    cui_ui_blur(b.toolbar); // the address widget will set it again if tapped
  }
  if (ev->kind == CUI_INPUT_SCROLL && pos.y >= b.page_top) {
    square_set_scroll(t.engine, square_get_scroll(t.engine) + (int)std::lround(ev->delta.y * 40));
    return true;
  }
  if (ev->kind == CUI_INPUT_KEY && !b.toolbar.addr_focused) {
    int vk = vk_from_cui(ev->key);
    if (vk) {
      int mods = ((ev->mods & CUI_MOD_SHIFT) ? 1 : 0) |
                 ((ev->mods & CUI_MOD_CTRL) ? 2 : 0) |
                 ((ev->mods & CUI_MOD_ALT) ? 4 : 0) |
                 ((ev->mods & CUI_MOD_SUPER) ? 8 : 0);
      square_send_key(t.engine, vk, ev->down ? 1 : 0, mods);
      return true;
    }
  }
  return false;
}

static void render_page(Browser& b, float logical_w, float logical_h) {
  if (b.tabs.empty() || !b.ui) return;
  float content_h = std::max(1.0f, logical_h - kToolbarHeight);
  int w = std::max(1, (int)std::lround(logical_w * b.density));
  int h = std::max(1, (int)std::lround(content_h * b.density));
  bool resized = false;
  if (w != b.pixel_w || h != b.pixel_h) {
    if (b.page_texture) cui_image_destroy(b.ui, b.page_texture);
    b.pixel_w = w; b.pixel_h = h;
    b.bgra.resize((size_t)w * (size_t)h * 4);
    b.rgba.resize((size_t)w * (size_t)h * 4);
    b.page_texture = cui_image_create(b.ui, w, h, b.rgba.data());
    resized = true;
  }
  b.page_top = kToolbarHeight;
  if (b.tab().viewport_w != w || b.tab().viewport_h != h) {
    square_set_viewport(b.tab().engine, w, h);
    b.tab().viewport_w = w;
    b.tab().viewport_h = h;
  }
  if (std::fabs(b.tab().hidpi - b.density) > 1e-4f) {
    square_set_hidpi_scale_factor(b.tab().engine, b.density);
    b.tab().hidpi = b.density;
  }
  uint64_t version = square_get_frame_version(b.tab().engine);
  if ((resized || version != b.tab().rendered_frame) &&
      square_render_bgra(b.tab().engine, b.bgra.data(), w * 4, h)) {
    size_t n = (size_t)w * (size_t)h;
    for (size_t i = 0; i < n; ++i) {
      b.rgba[i * 4 + 0] = b.bgra[i * 4 + 2];
      b.rgba[i * 4 + 1] = b.bgra[i * 4 + 1];
      b.rgba[i * 4 + 2] = b.bgra[i * 4 + 0];
      b.rgba[i * 4 + 3] = b.bgra[i * 4 + 3];
    }
    cui_image_update(b.ui, b.page_texture, 0, 0, w, h, b.rgba.data(), w * 4);
    b.tab().rendered_frame = version;
  }
  cui_image_opts opts{};
  opts.width = CUI_FILL;
  opts.height = CUI_FILL;
  cui_image_ex(b.ui, b.page_texture, &opts);
}

static void frame(cui_ctx* ui, void* user) {
  Browser& b = *(Browser*)user;
  b.ui = ui;
  if (!b.toolbar.ui) cui_ui_attach(b.toolbar, ui);
  cui_set_input_hook(ui, input_hook, &b);
  cui_vec2 size = cui_viewport_size(ui);
  b.density = std::max(1.0f, cui_dpi_scale(ui));
  b.toolbar.ui_scale = 1.0f;
  int ew = std::max(1, (int)std::lround(size.x * b.density));
  int eh = std::max(1, (int)std::lround(std::max(1.0f, size.y - kToolbarHeight) * b.density));
  for (auto& t : b.tabs) {
    if (t.viewport_w != ew || t.viewport_h != eh) {
      square_set_viewport(t.engine, ew, eh);
      t.viewport_w = ew;
      t.viewport_h = eh;
    }
    if (std::fabs(t.hidpi - b.density) > 1e-4f) {
      square_set_hidpi_scale_factor(t.engine, b.density);
      t.hidpi = b.density;
    }
  }

  std::vector<const char*> titles;
  titles.reserve(b.tabs.size());
  bool loading = false;
  for (Tab& t : b.tabs) {
    int state = square_get_state(t.engine);
    loading |= state != SQ_STATE_READY && state != SQ_STATE_ERROR && state != SQ_STATE_IDLE;
    if (state != t.last_state && (state == SQ_STATE_READY || state == SQ_STATE_ERROR)) {
      const char* title = square_get_title(t.engine);
      if (title && *title) t.title = title;
    }
    t.last_state = state;
    const char* url = square_get_url(t.engine);
    if (url && *url) record_page_navigation(t, url);
    titles.push_back(t.title.c_str());
  }
  b.toolbar.load_progress = b.tabs.empty() ? 0.f : square_get_progress(b.tab().engine);

  // Favicons: mirror each tab's icon pixels into the toolbar so the tab strip
  // can draw them. Growing the vector is safe here; the UI module owns texture
  // creation and drops orphaned entries when tabs close. get_favicon_version()
  // is a cheap counter, so pixels are copied only when the icon changed.
  if (b.toolbar.tab_favicons.size() < b.tabs.size())
    b.toolbar.tab_favicons.resize(b.tabs.size());
  for (size_t i = 0; i < b.tabs.size(); i++) {
    CUIBrowserUI::TabFavicon& f = b.toolbar.tab_favicons[i];
    uint64_t ver = get_favicon_version(b.tabs[i].engine);
    if (ver == f.ver) continue;
    f.ver = ver;
    int fw = 0, fh = 0;
    int need = get_favicon(b.tabs[i].engine, nullptr, 0, &fw, &fh);
    if (need <= 0) { f.rgba.clear(); f.w = f.h = 0; continue; }
    std::vector<uint8_t> pix((size_t)need);
    int got = get_favicon(b.tabs[i].engine, pix.data(), (size_t)need, &fw, &fh);
    if (got != need || fw <= 0 || fh <= 0) { f.rgba.clear(); f.w = f.h = 0; continue; }
    f.rgba.swap(pix);
    f.w = fw;
    f.h = fh;
  }

#ifdef __ANDROID__
  if (b.toolbar.addr_focused) {
    char ime[2048];
    if (square_android_ime_text(ime, (int)sizeof ime) && strcmp(ime, b.ime_last) != 0) {
      std::strncpy(b.toolbar.address, ime, sizeof(b.toolbar.address) - 1);
      b.toolbar.address[sizeof(b.toolbar.address) - 1] = '\0';
      strcpy(b.ime_last, ime);
    }
    if (square_android_ime_enter()) {
      navigate(b.tab(), b.toolbar.address);
      b.toolbar.addr_focused = false;
      cui_ui_blur(b.toolbar);
    }
  }
#endif

  if (!b.toolbar.addr_focused && !b.tabs.empty()) {
    std::strncpy(b.toolbar.address, b.tab().url.c_str(), sizeof(b.toolbar.address) - 1);
    b.toolbar.address[sizeof(b.toolbar.address) - 1] = '\0';
  }
  cui_ui_begin_frame(b.toolbar);
  CUIToolbarAction action = cui_ui_toolbar(b.toolbar, (int)b.tabs.size(), titles.data(), b.active,
                                           loading, can_back(b.tab()), can_forward(b.tab()));
  if (action == CUI_ACTION_NAVIGATE) {
    navigate(b.tab(), b.toolbar.address);
    b.toolbar.addr_focused = false;
  } else if (action == CUI_ACTION_BACK && can_back(b.tab())) {
    Tab& t = b.tab(); t.url = t.history[--t.history_pos]; square_load_url(t.engine, t.url.c_str());
  } else if (action == CUI_ACTION_FORWARD && can_forward(b.tab())) {
    Tab& t = b.tab(); t.url = t.history[++t.history_pos]; square_load_url(t.engine, t.url.c_str());
  } else if (action == CUI_ACTION_RELOAD) {
    square_load_url(b.tab().engine, b.tab().url.c_str());
  } else if (action == CUI_ACTION_NEW_TAB) {
    create_tab(b);
  } else if (action == CUI_ACTION_TAB_CLOSED && b.toolbar.tab_close_index != (size_t)-1) {
    close_tab(b, b.toolbar.tab_close_index);
  } else if (action == CUI_ACTION_TAB_SWITCHED && b.toolbar.tab_switch_index != (size_t)-1) {
    b.active = b.toolbar.tab_switch_index;
  } else if (action == CUI_ACTION_SETTINGS) {
    navigate(b.tab(), "browser:settings");
  }
#ifdef __ANDROID__
  if (b.toolbar.addr_focused && !b.kb_shown) {
    b.kb_shown = true;
    strcpy(b.ime_last, b.toolbar.address);
    square_android_show_keyboard(b.toolbar.address);
  } else if (!b.toolbar.addr_focused && b.kb_shown) {
    b.kb_shown = false;
    square_android_hide_keyboard();
  }
#endif
  render_page(b, size.x, size.y);
}

} // namespace

int main() {
#ifdef __ANDROID__
  setenv("SSL_CERT_DIR", "/system/etc/security/cacerts", 0);
#endif
  Browser browser;
  create_tab(browser);
  cui_app_desc desc{};
  desc.title = "Square Browser";
  desc.width = 420;
  desc.height = 820;
  desc.min_width = 320;
  desc.min_height = 480;
  desc.continuous = true;
  desc.renderer = CUI_RENDERER_OPENGL;
  desc.theme = CUI_THEME_DARK;
  int result = cui_app_run(&desc, frame, &browser);
  if (browser.ui && browser.page_texture) cui_image_destroy(browser.ui, browser.page_texture);
  for (Tab& t : browser.tabs) square_destroy(t.engine);
  return result;
}

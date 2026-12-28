#include "cui_browser_ui.h"

#include <cmath>
#include <cstring>
#include <algorithm>
#include <cstdio>
#include <new>

#define SQUARE_REMOTE_BROWSER 1 /* remote-instance backend, see square.h */
#include <square.h>

// X11 / Win32 virtual-key -> CUI key mapping (shared by both platforms)

static bool is_modifier_vk(int vk) {
    switch (vk) {
        case 16: case 17: case 18:                       /* Shift, Ctrl, Alt */
        case 91: case 92:                                /* Win keys */
        case 160: case 161: case 162:                    /* L/R Shift */
        case 163: case 164: case 165: return true;       /* L/R Ctrl, L/R Alt */
        default: return false;
    }
}

static int cui_key_from_vk(int vk) {
    switch (vk) {
        case 8:   return CUI_KEY_BACKSPACE;
        case 9:   return CUI_KEY_TAB;
        case 13:  return CUI_KEY_ENTER;
        case 27:  return CUI_KEY_ESCAPE;
        case 32:  return CUI_KEY_SPACE;
        case 33:  return CUI_KEY_PAGE_UP;
        case 34:  return CUI_KEY_PAGE_DOWN;
        case 35:  return CUI_KEY_END;
        case 36:  return CUI_KEY_HOME;
        case 37:  return CUI_KEY_LEFT;
        case 38:  return CUI_KEY_UP;
        case 39:  return CUI_KEY_RIGHT;
        case 40:  return CUI_KEY_DOWN;
        case 46:  return CUI_KEY_DELETE;
        case 'A': case 'B': case 'C': case 'D': case 'E':
        case 'F': case 'G': case 'H': case 'I': case 'J':
        case 'K': case 'L': case 'M': case 'N': case 'O':
        case 'P': case 'Q': case 'R': case 'S': case 'T':
        case 'U': case 'V': case 'W': case 'X': case 'Y':
        case 'Z': return CUI_KEY_A + (vk - 'A');
        case '0': return CUI_KEY_0;
        case '1': return CUI_KEY_1;
        case '2': return CUI_KEY_2;
        case '3': return CUI_KEY_3;
        case '4': return CUI_KEY_4;
        case '5': return CUI_KEY_5;
        case '6': return CUI_KEY_6;
        case '7': return CUI_KEY_7;
        case '8': return CUI_KEY_8;
        case '9': return CUI_KEY_9;
        case 186: return CUI_KEY_SEMICOLON;
        case 187: return CUI_KEY_EQUAL;
        case 188: return CUI_KEY_COMMA;
        case 189: return CUI_KEY_MINUS;
        case 190: return CUI_KEY_PERIOD;
        case 191: return CUI_KEY_SLASH;
        case 192: return CUI_KEY_GRAVE;
        case 219: return CUI_KEY_LEFT_BRACKET;
        case 220: return CUI_KEY_BACKSLASH;
        case 221: return CUI_KEY_RIGHT_BRACKET;
        case 222: return CUI_KEY_APOSTROPHE;
        case 112: return CUI_KEY_F1;
        case 113: return CUI_KEY_F2;
        case 114: return CUI_KEY_F3;
        case 115: return CUI_KEY_F4;
        case 116: return CUI_KEY_F5;
        case 117: return CUI_KEY_F6;
        case 118: return CUI_KEY_F7;
        case 119: return CUI_KEY_F8;
        case 120: return CUI_KEY_F9;
        case 121: return CUI_KEY_F10;
        case 122: return CUI_KEY_F11;
        case 123: return CUI_KEY_F12;
        default:  return CUI_KEY_NONE;
    }
}

// Init / shutdown / resize

void cui_ui_init(CUIBrowserUI& cui) {
    cui.external_context = false;
    cui.sw = cui_sw_create();
    cui_sw_set_incremental(cui.sw, true);

    cui_ctx_desc desc{};
    desc.renderer = cui_sw_iface(cui.sw);
    desc.theme = CUI_THEME_DARK;
    desc.accent = CUI_ACCENT_BLUE;
    cui.ui = cui_create(&desc);

    cui_ui_resize(cui, cui.buffer_w, cui.buffer_h);
}

void cui_ui_attach(CUIBrowserUI& cui, cui_ctx* ui) {
    cui.external_context = true;
    cui.ui = ui;
    cui.sw = nullptr;
    cui.buffer = nullptr;
    cui.buffer_w = cui.buffer_h = cui.stride = 0;
}

void cui_ui_shutdown(CUIBrowserUI& cui) {
    if (cui.ui && !cui.external_context) cui_destroy(cui.ui);
    cui.ui = nullptr;
    if (cui.sw) { cui_sw_destroy(cui.sw); cui.sw = nullptr; }
    if (cui.buffer) { delete[] cui.buffer; cui.buffer = nullptr; }
    cui.buffer_w = 0;
    cui.buffer_h = 0;
    cui.stride = 0;
}

void cui_ui_resize(CUIBrowserUI& cui, int w, int h) {
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384 ||
        (uint64_t)w * (uint64_t)h > 64ull * 1024 * 1024) return;
    if (w == cui.buffer_w && h == cui.buffer_h) return;

    int old_w = cui.buffer_w;
    int old_h = cui.buffer_h;
    int old_stride = old_w * 4;
    uint8_t* newbuf = new (std::nothrow) uint8_t[(size_t)w * (size_t)h * 4]();
    if (!newbuf) return;
    if (cui.buffer && old_w > 0 && old_h > 0) {
        int cpw = std::min(old_w, w);
        int cph = std::min(old_h, h);
        for (int y = 0; y < cph; y++) {
            memcpy(newbuf + (size_t)y * cui.stride,
                   cui.buffer + (size_t)y * old_stride,
                   (size_t)cpw * 4);
        }
        delete[] cui.buffer;
    }
    cui.buffer = newbuf;
    cui.buffer_w = w;
    cui.buffer_h = h;
    cui.stride = w * 4;

    if (cui.ui) {
        cui_set_viewport(cui.ui, (float)w, (float)h, cui.ui_scale);
    }
}

void cui_ui_set_scale(CUIBrowserUI& cui, float scale) {
    if (!(scale >= 1.0f)) scale = 1.0f;
    if (scale > 5.0f) scale = 5.0f;
    cui.ui_scale = scale;
    if (cui.ui && cui.buffer_w > 0 && cui.buffer_h > 0) {
        cui_set_viewport(cui.ui, (float)cui.buffer_w, (float)cui.buffer_h, scale);
    }
}

// Frame lifecycle

float cui_ui_begin_frame(CUIBrowserUI& cui) {
    double now = cui.ui ? cui_time(cui.ui) : 0.0;
    double dt = (cui.last_time > 0.0) ? (now - cui.last_time) : (1.0 / 60.0);
    if (dt <= 0.0) dt = 1.0 / 60.0;
    if (dt > 0.25) dt = 0.25;
    cui.last_time = now;

    if (!cui.external_context) cui_begin_frame(cui.ui, (float)dt);
    return (float)dt;
}

CUIToolbarAction cui_ui_toolbar(CUIBrowserUI& cui,
                                int tab_count,
                                const char* const* tab_titles,
                                size_t active_tab,
                                bool any_loading,
                                bool can_back,
                                bool can_forward) {
    CUIToolbarAction action = CUI_ACTION_NONE;
    cui.tab_switch_index = (size_t)-1;
    cui.tab_close_index = (size_t)-1;

    // Remember tab state
    cui.tab_titles.clear();
    for (int i = 0; i < tab_count; i++) {
        cui.tab_titles.push_back(tab_titles[i] ? tab_titles[i] : "");
    }
    cui.active_tab = (active_tab < (size_t)tab_count) ? active_tab : 0;
    cui.any_loading = any_loading;

    // Toolbar column: dark background, full width, fixed height
    cui_color bg = CUI_TOKEN_COLOR(CUI_TOKEN_BACKGROUND);  // dark ~#101820
    cui_box col{};
    col.dir = CUI_COLUMN;
    col.width = CUI_FILL;
    col.height = CUI_PX(kToolbarHeight);
    col.bg = bg;
    col.pad = 0;
    col.gap = 0;
    cui_box_begin(cui.ui, &col);

    // Tab strip row
    cui_box tabs_row{};
    tabs_row.height = CUI_PX(36);
    tabs_row.pad_left = 8;
    tabs_row.pad_top = 4;
    tabs_row.gap = 5;
    tabs_row.align = CUI_ALIGN_CENTER;
    cui_row_begin(cui.ui, &tabs_row);

    cui_scroll_opts tab_scroll{};
    tab_scroll.id = "browser-tabs";
    tab_scroll.width = CUI_FILL;
    tab_scroll.height = CUI_FILL;
    tab_scroll.horizontal = true;
    tab_scroll.gap = 4;
    cui_scroll_begin(cui.ui, &tab_scroll);

    cui_id active_tab_id = 0;
    // Existing tabs live in a horizontal viewport so the controls stay within
    // the screen even when the browser has many tabs.
    for (size_t i = 0; i < cui.tab_titles.size(); i++) {
        cui_push_id_int(cui.ui, (int)i);

        bool act = (i == cui.active_tab);
        const char* title = cui.tab_titles[i].c_str();
        std::string label = (title && *title) ? title : "New Tab";
        if (cui.any_loading && act) label = "⟳ " + label;

        cui_button_opts bopts{};
        bopts.variant = act ? CUI_BUTTON_PRIMARY : CUI_BUTTON_GHOST;
        bopts.size = CUI_SIZE_SM;
        bopts.selected = act;
        if (cui_button_ex(cui.ui, label.c_str(), &bopts)) {
            if (!act) {
                action = CUI_ACTION_TAB_SWITCHED;
                cui.tab_switch_index = i;
            }
        }
        if (act) active_tab_id = cui_last_id(cui.ui);

        // Close button (small x)
        cui_button_opts copts{};
        copts.size = CUI_SIZE_SM;
        copts.tooltip = "Close tab";
        if (cui_icon_button_ex(cui.ui, CUI_ICON_X, &copts)) {
            cui.tab_close_index = i;
            action = CUI_ACTION_TAB_CLOSED;
        }

        cui_pop_id(cui.ui);
    }
    cui_scroll_end(cui.ui);
    if (active_tab_id) cui_scroll_reveal(cui.ui, "browser-tabs", active_tab_id);

    // Keep New Tab outside the scroll area so it remains reachable at any tab count.
    cui_button_opts ntopts{};
    ntopts.variant = CUI_BUTTON_GHOST;
    ntopts.size = CUI_SIZE_SM;
    ntopts.tooltip = "New tab (Ctrl+T)";
    if (cui_button_ex(cui.ui, "+", &ntopts)) {
        action = CUI_ACTION_NEW_TAB;
    }

    cui_box_end(cui.ui);

    // Gap between tab strip and address row
    cui_gap(cui.ui, 3);

    // Address row
    cui_box addr_row{};
    addr_row.height = CUI_PX(34);
    addr_row.gap = 5;
    addr_row.align = CUI_ALIGN_CENTER;
    cui_row_begin(cui.ui, &addr_row);

    // Back button
    cui_button_opts bopts2{};
    bopts2.size = CUI_SIZE_SM;
    bopts2.disabled = !can_back;
    bopts2.tooltip = can_back ? "Back (Alt+Left)" : nullptr;
    if (cui_icon_button_ex(cui.ui, CUI_ICON_ARROW_LEFT, &bopts2)) {
        action = CUI_ACTION_BACK;
    }

    // Reload button
    cui_button_opts ropts{};
    ropts.size = CUI_SIZE_SM;
    ropts.tooltip = "Reload (Ctrl+R / F5)";
    if (cui_icon_button_ex(cui.ui, CUI_ICON_REFRESH_CW, &ropts)) {
        action = CUI_ACTION_RELOAD;
    }

    // Address field: search field with magnifier icon and placeholder
    cui_input_opts aopts{};
    aopts.placeholder = "Search or type a URL";
    aopts.icon = CUI_ICON_SEARCH;
    aopts.size = CUI_SIZE_MD;
    aopts.width = CUI_FILL;
    int flags = cui_search_ex(cui.ui, "address", cui.address, sizeof(cui.address), &aopts);

    // Track focus changes. A focus request is only made by tapping the field.
    if (flags & CUI_FOCUSED) cui.addr_focused = true;

    // Restore focus after rebuilding a frame only while the address field still
    // owns it; tapping a different control or the page must be allowed to blur.
    if (cui.addr_focused && (flags & CUI_FOCUSED)) {
        cui_id addr_id = cui_make_id(cui.ui, "address");
        if (cui_focused_id(cui.ui) != addr_id) cui_focus_id(cui.ui, addr_id);
    }

    // Enter submitted → navigate
    if (flags & CUI_SUBMITTED) {
        cui.addr_focused = false;
        action = CUI_ACTION_NAVIGATE;
    }

    // Gear / settings button at the far right
    cui_button_opts gopts{};
    gopts.size = CUI_SIZE_SM;
    gopts.tooltip = "Settings";
    if (cui_icon_button_ex(cui.ui, CUI_ICON_SETTINGS, &gopts)) {
        action = CUI_ACTION_SETTINGS;
    }

    cui_box_end(cui.ui);

    cui_box_end(cui.ui);

    cui.last_action = action;
    return action;
}

void cui_ui_render(CUIBrowserUI& cui) {
    if (cui.external_context) return;
    cui_end_frame(cui.ui);

    const cui_draw_data* dd = cui_get_draw_data(cui.ui);
    if (!dd) return;

    // Render CUI into the buffer. The sw renderer clears the target buffer,
    // then draws CUI primitives. Our toolbar column fills the full width and
    // kToolbarHeight height with the dark background; the area below is left
    // for the engine frame to overwrite.
    cui_sw_render(cui.sw, dd, cui.buffer, cui.buffer_w, cui.buffer_h,
                  cui.stride, CUI_SW_BGRA);
}

// Input feeding

void cui_ui_input_mouse_move(CUIBrowserUI& cui, float x_px, float y_px) {
    if (cui.ui) cui_input_mouse_move(cui.ui, x_px / cui.ui_scale, y_px / cui.ui_scale);
}
void cui_ui_input_mouse_button(CUIBrowserUI& cui, int button, bool down) {
    if (!cui.ui) return;
    cui_mouse_button b = CUI_MOUSE_LEFT;
    if (button == 2) b = CUI_MOUSE_RIGHT;
    else if (button == 3) b = CUI_MOUSE_MIDDLE;
    cui_input_mouse_button(cui.ui, b, down);
}
void cui_ui_input_scroll(CUIBrowserUI& cui, float dx, float dy) {
    if (cui.ui) cui_input_scroll(cui.ui, dx, dy);
}
void cui_ui_input_cui_key(CUIBrowserUI& cui, int key, bool down, int mods) {
    if (!cui.ui) return;
    int cm = 0;
    if (mods & 1) cm |= CUI_MOD_SHIFT;
    if (mods & 2) cm |= CUI_MOD_CTRL;
    if (mods & 4) cm |= CUI_MOD_ALT;
    if (key <= CUI_KEY_NONE || key >= CUI_KEY_COUNT) {
        /* A modifier on its own: report the changed modifier state, so that
           Ctrl+A after a Ctrl release is not read as Ctrl still held. */
        cui_input_key(cui.ui, CUI_KEY_NONE, down, cm);
        return;
    }
    cui_input_key(cui.ui, (cui_key)key, down, cm);
}

void cui_ui_input_key(CUIBrowserUI& cui, int key, bool down, int mods) {
    if (!cui.ui) return;
    int ck = cui_key_from_vk(key);
    if (ck == CUI_KEY_NONE) {
        if (is_modifier_vk(key)) cui_ui_input_cui_key(cui, CUI_KEY_NONE, down, mods);
        return;
    }
    cui_ui_input_cui_key(cui, ck, down, mods);
}

void cui_ui_blur(CUIBrowserUI& cui) {
    if (cui.ui) cui_focus_id(cui.ui, 0);
}
void cui_ui_input_text(CUIBrowserUI& cui, const char* utf8) {
    if (cui.ui && utf8) cui_input_text(cui.ui, utf8);
}
void cui_ui_input_focus(CUIBrowserUI& cui, bool focused) {
    if (cui.ui) cui_input_focus(cui.ui, focused);
}
void cui_ui_input_mouse_leave(CUIBrowserUI& cui) {
    if (cui.ui) cui_input_mouse_leave(cui.ui);
}

bool cui_ui_is_over_toolbar(const CUIBrowserUI& cui, float x_px, float y_px) {
    return y_px >= 0.0f && y_px < kToolbarHeight * cui.ui_scale;
}

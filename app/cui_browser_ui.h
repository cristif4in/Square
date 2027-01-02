#pragma once

#include <cui/cui.h>
#include <cui/cui_render.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Toolbar actions returned by cui_ui_toolbar(). The platform code acts on them.
enum CUIToolbarAction {
    CUI_ACTION_NONE = 0,
    CUI_ACTION_NAVIGATE,      // address bar submitted (Enter / Go)
    CUI_ACTION_BACK,
    CUI_ACTION_FORWARD,
    CUI_ACTION_RELOAD,
    CUI_ACTION_NEW_TAB,
    CUI_ACTION_CLOSE_TAB,
    CUI_ACTION_SETTINGS,      // "More options" dropdown -> Settings
    CUI_ACTION_TAB_SWITCHED,  // active tab changed
    CUI_ACTION_TAB_CLOSED,    // tab close clicked
};

// Shared CUI browser state. Owned by the platform file, passed to the UI module.
struct CUIBrowserUI {
    // CUI context + software renderer
    cui_ctx*    ui = nullptr;
    cui_sw_renderer* sw = nullptr;
    bool        external_context = false;

    // Render target buffer (BGRA, top-down, 4 bytes/pixel), owned here.
    uint8_t*    buffer = nullptr;
    int         buffer_w = 0;
    int         buffer_h = 0;
    int         stride = 0;

    // UI scale from square_get_setting("ui.scale")
    float       ui_scale = 1.0f;

    // Address bar
    char        address[2048] = "";
    bool        addr_focused = false;
    size_t      caret = 0;

    // "More options" dropdown open state; the Android input hook reads it.
    bool        more_menu_open = false;

    // Tabs: titles, mirrored from the platform's tab list
    std::vector<std::string> tab_titles;
    size_t active_tab = 0;
    bool   any_loading = false;

    float  load_progress = 0.f;
    float  load_shown = 0.f;

    // Per-tab favicons, parallel to tab_titles. The platform polls
    // get_favicon_version() and copies pixels into `rgba`/`w`/`h` only when the
    // engine icon changed; cui_ui_toolbar owns the cached `tex` and recreates it
    // only when `ver` changed. Shrinking the tab list destroys the orphaned
    // textures there, so the platform only ever grows this vector.
    struct TabFavicon {
        std::vector<uint8_t> rgba; // RGBA source pixels (platform-set)
        int w = 0, h = 0;
        cui_texture tex = 0;       // cached texture, owned by the UI module
        uint64_t ver = 0;          // engine favicon version rgba was copied at
        uint64_t tex_ver = 0;      // version the cached texture was built from
    };
    std::vector<TabFavicon> tab_favicons;

    // Last frame's action
    CUIToolbarAction last_action = CUI_ACTION_NONE;

    // Set by cui_ui_toolbar when a tab button was clicked: index of the tab to switch to
    size_t tab_switch_index = (size_t)-1;
    // Set by cui_ui_toolbar when a tab close button was clicked: index of the tab to close
    size_t tab_close_index = (size_t)-1;

    // Frame timing
    double last_time = 0.0;
};

void cui_ui_init(CUIBrowserUI& cui);
// Attach to a context owned by cui_app; frame lifecycle and presentation stay external.
void cui_ui_attach(CUIBrowserUI& cui, cui_ctx* ui);
void cui_ui_shutdown(CUIBrowserUI& cui);
void cui_ui_resize(CUIBrowserUI& cui, int w, int h);
// Change the interface scale (1.0 = 100%). Updates CUI's viewport at once, so
// the change shows without a window resize.
void cui_ui_set_scale(CUIBrowserUI& cui, float scale);

// Call once per frame before building UI. Returns delta time in seconds.
float cui_ui_begin_frame(CUIBrowserUI& cui);

// Build the browser toolbar with CUI components. Returns the action to take.
// `tab_count`, `tab_titles`, `active_tab`, `any_loading` are the
// current tab state (copied in each frame).
CUIToolbarAction cui_ui_toolbar(CUIBrowserUI& cui,
                                int tab_count,
                                const char* const* tab_titles,
                                size_t active_tab,
                                bool any_loading,
                                bool can_back,
                                bool can_forward);

// Render the built UI into cui.buffer using the software renderer.
// Must be called after cui_ui_toolbar().
void cui_ui_render(CUIBrowserUI& cui);

// Feed a platform input event to CUI. Call from the platform's event loop
// before cui_ui_begin_frame / cui_ui_toolbar. x, y are in pixels; they are
// converted to logical points using cui.ui_scale.
void cui_ui_input_mouse_move(CUIBrowserUI& cui, float x_px, float y_px);
void cui_ui_input_mouse_button(CUIBrowserUI& cui, int button, bool down);
void cui_ui_input_scroll(CUIBrowserUI& cui, float dx, float dy);
// key is a platform virtual-key code (Win32 VK_*, X11 vk); it is mapped here.
void cui_ui_input_key(CUIBrowserUI& cui, int key, bool down, int mods);
// key is already a CUI_KEY_* value (X11 key symbols are mapped by the caller).
void cui_ui_input_cui_key(CUIBrowserUI& cui, int key, bool down, int mods);
// Take the keyboard away from the address field (e.g. a click on the page).
void cui_ui_blur(CUIBrowserUI& cui);
void cui_ui_input_text(CUIBrowserUI& cui, const char* utf8);
void cui_ui_input_focus(CUIBrowserUI& cui, bool focused);
void cui_ui_input_mouse_leave(CUIBrowserUI& cui);

// Query: is the pointer currently over the CUI toolbar area? x, y are in pixels.
bool cui_ui_is_over_toolbar(const CUIBrowserUI& cui, float x_px, float y_px);

// The toolbar height in logical points: two rows (tab strip + nav bar) plus
// the column's padding. Platform code offsets the page by this constant.
constexpr float kToolbarHeight = 96.0f;

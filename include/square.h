/*
 *  Square Browser Engine — public C API  (v1.0)
 *  Square is a from-scratch browser engine:
 *    - HTML5 parser, CSS parser + cascade (selectors, custom properties)
 *    - layout: block / inline / flexbox / grid / absolute positioning
 *    - software rasterizer: gradients, rounded corners, shadows,
 *      anti-aliased glyphs (embedded Inter), PNG/JPEG/WebP images, SVG
 *    - JavaScript: embedded QuickJS + DOM/Web API bindings
 *    - networking: HTTP/1.1 + TLS (OpenSSL on Linux, Schannel on Windows)
 *      with gzip, chunked encoding, redirects, cookies
 *    - multi-threaded by default: a worker pool sized to the machine
 *      (all cores) drives resource fetching, image decoding and JS tasks
 *
 *  The engine builds as a shared library (libsquare.so / square.dll).
 *  The "square" application is a thin window shell that uses
 *  Square exclusively through this header.
 */
#ifndef SQUARE_H
#define SQUARE_H

#include <stddef.h>
#include <stdint.h>

#if defined(SQUARE_REMOTE_BROWSER)
/* Browser host build: square_* is implemented locally by the remote
 * instance shim (app/remote_instance.cpp) and forwarded to per-tab engine
 * processes -- plain symbols, no dllimport/dllexport. */
#  define SQRL_API
#elif defined(_WIN32)
#  ifdef SQUARE_BUILD_DLL
#    define SQRL_API __declspec(dllexport)
#  else
#    define SQRL_API __declspec(dllimport)
#  endif
#else
#  define SQRL_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct square_instance square_instance;

/* logging */
enum { SQ_LOG_DEBUG = 0, SQ_LOG_INFO = 1, SQ_LOG_WARN = 2, SQ_LOG_ERROR = 3 };
typedef void (*square_log_fn)(void* userdata, int level, const char* message);

/* instance state
 * lifecycle of the current page load:
 *   IDLE -> CONNECTING -> DOCUMENT -> STYLES -> ASSETS -> SCRIPT -> READY
 *                                              \--> ERROR (fatal)      */
enum {
  SQ_STATE_IDLE = 0,
  SQ_STATE_CONNECTING = 1,  /* resolving / TLS / requesting main document */
  SQ_STATE_DOCUMENT = 2,    /* main document downloading / parsing       */
  SQ_STATE_STYLES = 3,      /* stylesheets downloading / parsing         */
  SQ_STATE_ASSETS = 4,      /* images & other subresources loading       */
  SQ_STATE_SCRIPT = 5,      /* javascript executing                      */
  SQ_STATE_READY = 6,       /* page rendered; engine keeps living and
                                 repaints when late assets/timers land    */
  SQ_STATE_ERROR = 7        /* fatal (DNS / TLS / HTTP failure)          */
};
typedef void (*square_state_fn)(void* userdata, int state, float progress,
                                const char* info);

/* debug telemetry snapshot (updated only while SQUARE_DEBUG is enabled) */
typedef struct square_debug_stats {
  uint64_t nav_gen;
  uint64_t frames_painted;
  uint64_t frame_time_us;
  uint64_t frame_time_max_us;
  uint64_t layout_time_us;
  uint64_t paint_time_us;
  uint64_t js_time_us;
  uint64_t html_parse_us;
  uint64_t css_parse_us;
  uint64_t html_bytes_parsed;
  uint64_t css_bytes_parsed;
  int32_t  dom_nodes;
  int32_t  dom_elements;
  uint64_t doc_loaded_us;
  uint64_t parsed_us;
  uint64_t styles_us;
  uint64_t first_paint_us;
  uint64_t dcl_us;
  uint64_t load_us;
  uint64_t ready_us;
} square_debug_stats;

/* instance management */
SQRL_API square_instance* square_create(void);
SQRL_API void             square_destroy(square_instance* inst);

/* Viewport in output-device pixels; default 1280x800. The layout viewport in
 * CSS pixels is derived from the device size, HiDPI scale, page zoom and the
 * document's viewport meta initial-scale (see square_get_viewport). Safe to
 * change between paints. */
SQRL_API void square_set_viewport(square_instance* inst, int width, int height);
/* Layout viewport size in CSS pixels (what the document is laid out at). */
SQRL_API void square_get_viewport(square_instance* inst, int* out_w, int* out_h);

/* Viewport scale controls. device_pixel_ratio is hidpi * page_zoom; page zoom
 * is clamped to [0.1, 10] and changes the layout dimensions (relayout). */
SQRL_API void  square_set_hidpi_scale_factor(square_instance* inst, float scale_factor);
SQRL_API float square_get_hidpi_scale_factor(square_instance* inst);
SQRL_API float square_get_device_pixel_ratio(square_instance* inst);
SQRL_API void  square_set_page_zoom(square_instance* inst, float zoom);
SQRL_API float square_get_page_zoom(square_instance* inst);

/* Pinch zoom (visual viewport), independent of layout: scales and translates
 * the painted frame without relayout. Centers and pan deltas are in
 * output-device pixels relative to the viewport origin. Scale is clamped to
 * [1, max_pinch_zoom] and ignored when the viewport meta sets
 * user-scalable=no. square_pinch_pan stores the delta it could not consume in
 * remaining_x/remaining_y so the caller can chain it to scrolling. */
SQRL_API void square_set_pinch_zoom(square_instance* inst, float zoom,
                                    float center_x, float center_y);
SQRL_API void square_pinch_zoom_by(square_instance* inst, float magnification,
                                   float center_x, float center_y);
SQRL_API void square_reset_pinch_zoom(square_instance* inst);
SQRL_API void square_pinch_pan(square_instance* inst, float dx, float dy,
                               float* remaining_x, float* remaining_y);

/* Current visual viewport (layout CSS px except device_pixel_ratio). */
typedef struct square_visual_viewport {
  float offset_left;
  float offset_top;
  float width;
  float height;
  float page_left;
  float page_top;
  float scale;
  float device_pixel_ratio;
} square_visual_viewport;
SQRL_API void square_get_visual_viewport(square_instance* inst,
                                         square_visual_viewport* out);

/* default UA mimics a modern browser on the host OS */
SQRL_API void square_set_user_agent(square_instance* inst, const char* ua);

SQRL_API void square_set_log_callback(square_instance* inst, square_log_fn fn, void* ud);
SQRL_API void square_set_state_callback(square_instance* inst, square_state_fn fn, void* ud);

/* host settings shared by built-in pages; values are stored as strings */
SQRL_API void        square_set_setting(square_instance* inst, const char* key, const char* value);
SQRL_API const char* square_get_setting(square_instance* inst, const char* key);

/* number of worker threads in the engine pool (>= 2, scales with cores) */
SQRL_API int  square_get_thread_count(square_instance* inst);

/* navigation */
/* async: returns immediately, work happens on the engine's page thread */
SQRL_API void square_load_url(square_instance* inst, const char* url);
SQRL_API void square_load_html(square_instance* inst, const char* html_utf8,
                               const char* base_url);
SQRL_API void square_stop(square_instance* inst);

/* page info */
SQRL_API int         square_get_state(square_instance* inst);
SQRL_API float       square_get_progress(square_instance* inst);
SQRL_API void        square_wait_state(square_instance* inst, int state, int timeout_ms);
SQRL_API const char* square_get_title(square_instance* inst);
SQRL_API const char* square_get_url(square_instance* inst); /* final URL */
/* Site icon (favicon) of the current document. Discovery follows the HTML
 * standard: <link rel~="icon|shortcut|apple-touch-icon|fluid-icon"> hrefs in
 * document order (largest declared size first within a rel rank), falling
 * back to /favicon.ico at the document origin. Fetching/decoding happens in
 * the background. Returns the icon's total size in bytes (w*h*4) once an
 * icon is available, or 0 while it is absent or still loading. The out_w and
 * out_h parameters receive the pixel dimensions when an icon is available. Pass buf=NULL to
 * query size only; otherwise buf receives the RGBA pixels (straight alpha,
 * top-down) and cap must be at least the returned size for a full copy. The
 * icon is replaced on navigation. */
SQRL_API int get_favicon(square_instance* inst, uint8_t* buf, size_t cap,
                         int* out_w, int* out_h);
/* Monotonic version of the site icon, bumped whenever it is replaced or
 * cleared. Poll this (cheap) and call get_favicon() only when it changed,
 * instead of copying pixels every frame. */
SQRL_API uint64_t get_favicon_version(square_instance* inst);
SQRL_API int         square_get_page_size(square_instance* inst, int* out_w, int* out_h);
SQRL_API void        square_get_debug_stats(square_instance* inst, square_debug_stats* out);
/* Monotonic latest-frame version for embedded renderer hosts. */
SQRL_API uint64_t    square_get_frame_version(square_instance* inst);

/* rendering
 * BGRA (little-endian ARGB), top-down rows, straight alpha.
 * Thread-safe: may be called from any thread; renders the newest layout.
 * dst_h_px bounds the destination height: if the engine's last frame is
 * taller (the viewport was just resized), only the first dst_h_px rows are
 * copied — without this, a window shrink overflows the caller's buffer.
 * Returns 1 on success, 0 when nothing has been parsed yet. */
SQRL_API int  square_render_bgra(square_instance* inst, uint8_t* dst,
                                 int dst_stride_bytes, int dst_h_px);
/* Scroll the viewport. y is in page pixels, clamped to [0, page_height - viewport_height].
 * Repaints the frame only (no relayout) — cheap enough for wheel events. */
SQRL_API void square_set_scroll(square_instance* inst, int y);
SQRL_API int  square_get_scroll(square_instance* inst); /* current scroll offset */
/* Scrollbar interaction (appearance is drawn by the engine, CSS-customizable
 * via the scrollbar pseudo-elements and scrollbar-width/scrollbar-color).
 * square_scrollbar_hit: 1 when viewport x is over the scrollbar.
 * square_scrollbar_drag: place the thumb center at viewport y (returns scroll). */
SQRL_API int  square_scrollbar_hit(square_instance* inst, int viewport_x);
SQRL_API int  square_scrollbar_drag(square_instance* inst, int viewport_y);
/* Keyboard delivery to the focused page element: vk is a Win32 virtual-key
 * code, down=1 for keydown / 0 for keyup, mods bits 1=shift 2=ctrl 4=alt
 * 8=meta. Returns 1 when the dispatched event was default-prevented.
 * square_focus_next: sequential (Tab) focus navigation, reverse=1 for
 * Shift+Tab; returns 1 when focus moved to an element. */
SQRL_API int  square_send_key(square_instance* inst, int vk, int down, int mods);
SQRL_API int  square_focus_next(square_instance* inst, int reverse);
/* Save a PNG. full_page=0 -> viewport, 1 -> whole document height.
 * Returns 1 on success. */
SQRL_API int  square_save_png(square_instance* inst, const char* path,
                              int full_page);

/* interaction
 * Feed pointer input; drives :hover styles, click listeners and link
 * navigation. Coordinates are CSS px relative to the viewport.
 * square_send_click returns 1 when the click triggered a navigation. */
SQRL_API void square_send_mouse_move(square_instance* inst, float x, float y);
SQRL_API void square_send_mouse_down(square_instance* inst, float x, float y, int button);
SQRL_API void square_send_mouse_leave(square_instance* inst);
/* The pointer shape the page wants at viewport x, y: 0 = arrow, 1 = hand
 * (link, button, select), 2 = I-beam (selectable text, input, textarea). */
SQRL_API int  square_cursor_at(square_instance* inst, float x, float y);
SQRL_API int  square_send_click(square_instance* inst, float x, float y, int button);

#ifdef __cplusplus
}
#endif
#endif /* SQUARE_H */

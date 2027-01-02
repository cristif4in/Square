/* Square_platform.cpp engine instance, QuickJS bindings, JS, prelude, page load pipeline + event loop, square_platform_api.cpp remaining bindings, public C API, input, Not installed publicly, engine-internal only */
#pragma once

#include "square_internal.h"
#include "viewport.h"
#include "zoom_viewport.h"

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

#include "../thirdparty/quickjs/quickjs.h"

#include <cstdlib>
#include <list>
#include <memory>
#include <unordered_set>

namespace sqrl {

/* general performance: the image cache is bounded by an LRU policy so
 * long-running sessions on image-heavy pages (galleries, infinite scroll)
 * don't accumulate every decoded image forever. When the map exceeds
 * kImageCacheMaxEntries, the least-recently-used entries are evicted and
 * their underlying gfx pixels freed by gfx id on eviction.
 * The default cap is 256 decoded images (~256 MB worst case for typical
 * 1MP photos), overridable via SQRL_IMAGE_CACHE_MAX env var. */
struct ImageCache : ImageCacheView {
  std::mutex mtx;
  std::unordered_map<std::string, ImageInfo> map;
  std::unordered_set<std::string> requested;
  std::string base_url;
  std::function<void(const std::string&)> request_fetch;   /* lazy load hook */
  /* LRU bookkeeping: a doubly-linked list of url strings ordered by last
   * access. lru_head is the least-recently-used, lru_tail is the most.
   * We use std::list for O(1) splice and an unordered_map url -> iterator
   * for O(1) lookup. */
  using LruIt = std::list<std::string>::iterator;
  std::list<std::string> lru_order;
  std::unordered_map<std::string, LruIt> lru_pos;
  size_t max_entries = 256;
  uint64_t generation = 1;
  ImageCache() {
    const char* e = getenv("SQRL_IMAGE_CACHE_MAX");
    if (e) { long v = atol(e); if (v > 0) max_entries = (size_t)v; }
  }
  void touch_lru(const std::string& key) {
    auto pit = lru_pos.find(key);
    if (pit != lru_pos.end()) {
      lru_order.splice(lru_order.end(), lru_order, pit->second);
    } else {
      lru_order.push_back(key);
      lru_pos[key] = std::prev(lru_order.end());
    }
  }
  void evict_oldest() {
    while (lru_order.size() > max_entries && !lru_order.empty()) {
      std::string old_key = lru_order.front();
      lru_order.pop_front();
      lru_pos.erase(old_key);
      auto mit = map.find(old_key);
      if (mit != map.end()) {
        if (mit->second.gfx_id > 0) image_cache_remove(mit->second.gfx_id);
        map.erase(mit);
      }
      requested.erase(old_key);
    }
  }
  ImageInfo find(const std::string& raw_url) override {
    std::string key = resolve(raw_url);
    std::function<void(const std::string&)> fetch_fn;
    {
      std::lock_guard<std::mutex> lk(mtx);
      auto it = map.find(key);
      if (it != map.end()) {
        touch_lru(key);
        return it->second;
      }
      if (!requested.insert(key).second) return ImageInfo{};
      fetch_fn = request_fetch; /* snapshot under lock; invoked unlocked */
      if (!fetch_fn) { requested.erase(key); return ImageInfo{}; }
    }
    fetch_fn(key);
    return ImageInfo{};
  }
  /* Preload scanner entry point: atomically claim raw_url only if it has
   * no cached ImageInfo (decoded or failed) and no fetch is already in
   * flight. Returns true when a new fetch was scheduled. */
  bool request(const std::string& raw_url) {
    std::string key = resolve(raw_url);
    std::function<void(const std::string&)> fetch_fn;
    {
      std::lock_guard<std::mutex> lk(mtx);
      auto it = map.find(key);
      if (it != map.end()) {
        touch_lru(key);
        return false;
      }
      if (!requested.insert(key).second) return false;
      fetch_fn = request_fetch;
      if (!fetch_fn) { requested.erase(key); return false; }
    }
    fetch_fn(key);
    return true;
  }
  void set_base_url(const std::string& u) {
    std::lock_guard<std::mutex> lk(mtx);
    base_url = u;
  }
  std::string resolve(const std::string& raw) {
    if (raw.rfind("data:", 0) == 0 || raw.rfind("http://", 0) == 0 ||
        raw.rfind("https://", 0) == 0 || raw.rfind("file:", 0) == 0)
      return raw;
    std::string base;
    { std::lock_guard<std::mutex> lk(mtx); base = base_url; }
    return url_resolve(base, raw);
  }
  uint64_t current_generation() {
    std::lock_guard<std::mutex> lk(mtx);
    return generation;
  }
  void put(const std::string& resolved, ImageInfo info, uint64_t expected_generation = 0) {
    std::lock_guard<std::mutex> lk(mtx);
    if (expected_generation && expected_generation != generation) {
      if (info.gfx_id > 0) image_cache_remove(info.gfx_id);
      return;
    }
    auto old = map.find(resolved);
    if (old != map.end() && old->second.gfx_id > 0 &&
        old->second.gfx_id != info.gfx_id)
      image_cache_remove(old->second.gfx_id);
    map[resolved] = std::move(info);
    requested.erase(resolved); /* cached/failed result now owns the claim */
    touch_lru(resolved);
    evict_oldest();
  }
  void clear() {
    std::lock_guard<std::mutex> lk(mtx);
    ++generation;
    for (const auto& entry : map)
      if (entry.second.gfx_id > 0) image_cache_remove(entry.second.gfx_id);
    map.clear();
    requested.clear();
    lru_order.clear();
    lru_pos.clear();
  }
};

struct Timer {
  int id = 0;
  double when = 0;      /* ms epoch from engine start */
  int interval = 0;     /* 0 = one-shot */
  JSValue fn;
};

/* Shared ownership: the JS-thread queue (Instance::fetches), the pool
 * worker publishing its result, and pump_fetches each hold a reference.
 * Navigation teardown / destroy drop the queue's reference and free the
 * callback exactly once, but never delete the object while a worker may
 * still be about to write its result into it. */
struct PendingFetch {
  JSValue callback;        /* JS function(status:int, body:string, err:string) */
  std::atomic<bool> done{false};
  std::atomic<bool> cancelled{false};
  uint32_t signal_id = 0;
  int status = 0;
  std::string err;
  std::vector<uint8_t> body;
};

int default_fetch_threads();
int default_decode_threads();

struct ViewTransitionState {
  double started_at_ms = 0;
  double duration_ms = 250;
  bool active = false;
  struct Snap { float x = 0, y = 0, w = 0, h = 0; bool valid = false; };
  std::unordered_map<std::string, Snap> old_snaps;
  std::unordered_map<std::string, Snap> new_snaps;
};

struct Instance {
  std::mutex mtx;                 /* protects doc/root_box/state */
  std::recursive_mutex doc_mtx;   /* serializes DOM tree access (JS thread vs layout); recursive so page JS invoked under doc_mtx (e.g. focus sync in square_send_click) may re-enter bindings on the same thread instead of self-deadlocking */
  std::atomic<int> state{SQ_STATE_IDLE};
  std::atomic<float> progress{0.f};
  std::atomic<bool> cancel{false};
  std::atomic<bool> dirty{false}; /* DOM/style changed to relayout */
  std::atomic<bool> force_full_style{false}; /* :hover changed: descendants need full restyle */
  std::atomic<int> loading{0};    /* pending resource fetches */
  Viewport viewport;               /* device rect, HiDPI/page zoom, viewport meta */
  ZoomViewport zoom_vp;            /* pinch/visual viewport transform */
  int vw = 1280, vh = 800;         /* layout viewport size in CSS px */
  std::atomic<int> scroll_y{0};   /* current scroll offset (page coords); UI + page threads */
  std::atomic<bool> visual_update_pending{false}; /* layout/scroll/viewport invalidated observers */
  std::atomic<bool> has_visual_observers{false};  /* page uses Resize/IntersectionObserver or matchMedia */
#if defined(_WIN32)
  std::string ua = "Square/1.0 (Windows NT 10.0; Win64; x64)";
#elif defined(__APPLE__)
  std::string ua = "Square/1.0 (Macintosh; Intel Mac OS X 10_15_7)";
#else
  std::string ua = "Square/1.0 (X11; Linux x86_64)";
#endif
  square_state_fn state_fn = nullptr;
  void* state_ud = nullptr;

  ThreadPool pool;        /* network/subresource fetches */
  ThreadPool decode_pool; /* CPU image decode, kept off fetch workers */
  CookieJar jar;
  ImageCache images;
  ViewTransitionState view_transition;

  /* DOM wrapper identity and pseudo state belong to this document. */
  std::mutex node_registry_mtx;
  std::unordered_map<int64_t, Node*> node_registry;
  std::unordered_map<Node*, int64_t> node_ids;
  int64_t next_node_id = 1;
  Node* document_node = nullptr;

  Document* doc = nullptr;
  Box* root_box = nullptr;
  std::string page_title;
  std::string final_url;
  /* Favicon of the current document (schedule_favicon_lookup in
   * square_platform.cpp). Pixels are copied out of the gfx cache once and
   * kept here; favicon_epoch increments on every navigation so a fetch that
   * lands after the next page started cannot publish a stale icon. */
  std::mutex favicon_mtx;
  std::vector<uint8_t> favicon_rgba;
  int favicon_w = 0, favicon_h = 0;
  std::atomic<uint64_t> favicon_epoch{0};
  /* Bumped whenever favicon_rgba is replaced (publish) or cleared (nav), so
   * hosts can poll get_favicon_version() and copy pixels only on change. */
  std::atomic<uint64_t> favicon_ver{0};
  std::atomic<bool> favicon_inflight{false}; /* a favicon fetch job is running */
  bool favicon_rescan_done = false; /* page thread: one late <link rel=icon> rescan per navigation */
  /* Unforgeable-as-capability flag for the built-in settings page: set
   * only by the native loader in page_main (browser:settings branch) and
   * cleared on every other document load. Never derived from final_url,
   * which page JS can rewrite via history.pushState. */
  std::atomic<bool> settings_trusted{false};
  std::string final_script_url;
  std::string pending_html;      /* for load_html */

  Surface latest;                 /* latest composited frame (device-sized) */
  Surface layout_surface;         /* layout-resolution paint target (layout CSS px) */
  std::mutex paint_mtx;
  std::atomic<uint64_t> frame_version{0}; /* increments whenever latest pixels may change */
  int page_h = 0;

  std::thread page_thread;    /* guarded by page_thread_mtx */
  std::mutex page_thread_mtx; /* serializes page_thread join/assign */
  std::thread nav_thread;     /* navigation join/start thread; guarded by nav_thread_mtx, joined in square_destroy */
  std::mutex nav_thread_mtx;
  bool page_running = false;

  /* graveyard: DOM nodes removed/replaced stay alive until page teardown
     (old layout boxes/frags may still reference them) */
  std::vector<Node*> graveyard;
  std::mutex dirty_mtx;
  std::vector<Node*> dirty_nodes;
  TextSelection sel;
  bool sel_dragging = false;
  std::atomic<bool> sel_dirty{false};
  bool press_valid = false;
  float press_x = 0, press_y = 0;
  int64_t press_node_id = 0;

  /* JS */
  JSRuntime* rt = nullptr;
  JSContext* jctx = nullptr;
  std::mutex js_mtx;
  std::vector<Timer> timers;
  int next_timer_id = 1;
  std::vector<std::shared_ptr<PendingFetch>> fetches; /* js_mtx */
  std::unordered_map<uint32_t, std::vector<std::weak_ptr<PendingFetch>>> fetch_signals; /* js_mtx */
  int module_loads_inflight = 0; /* js_mtx; module_loader fetches in flight, counted toward the fetch cap in js_fetch_start */
  /* Dynamically inserted subresources (HTML "insertion steps" for script,
   * link and style elements created by page JS). Fetches run on the pool;
   * execution/application and load/error events run on the JS thread from
   * the pumps in square_platform_js.cpp, mirroring the spec's split between
   * its network/renderer-compositor loading and main-thread execution.
   * Tasks are shared_ptrs: a pool job may still be in flight when a
   * navigation clears the queues, and the job's own reference keeps the
   * task alive until it drops the result. The element is re-resolved by
   * node id at pump time, never trusted across a navigation. */
  struct PendingScript {
    int64_t node_id = 0;
    std::string url;          /* resolved; empty for inline scripts */
    std::string code;         /* inline code, or fetched body once done */
    bool is_module = false;
    bool ordered = false;     /* async=false: execute in insertion order */
    uint64_t seq = 0;         /* insertion order among dynamic scripts */
    bool done = false;        /* guarded by js_mtx */
    bool ok = false;          /* fetch succeeded and body is script, not HTML */
    int status = 0;
  };
  struct PendingStyle {
    int64_t node_id = 0;
    std::string url;
    bool done = false;        /* guarded by js_mtx */
    bool ok = false;
    int status = 0;
    std::string body;
  };
  std::vector<std::shared_ptr<PendingScript>> dyn_scripts;  /* js_mtx */
  std::vector<std::shared_ptr<PendingStyle>> dyn_styles;    /* js_mtx */
  std::unordered_set<Node*> dyn_script_started;  /* "already started" flag: a script element executes at most once */
  std::unordered_set<Node*> dyn_style_started;
  uint64_t dyn_script_seq = 0;        /* js_mtx */
  uint64_t dyn_next_ordered_seq = 0;  /* seq of the next ordered script allowed to run; 0 = none outstanding */
  bool window_load_fired = false;     /* JS thread only */
  std::vector<JSValue> pending_rejections; /* unhandled-rejection reports awaiting dispatch (js_mtx) */
  double js_epoch = 0;
  int js_scroll_y = 0; /* last __sq_scroll_y synced into the JS context (JS thread) */
  bool js_viewport_valid = false;
  int js_vw = -1, js_vh = -1;
  float js_dpr = 1;
  float js_vv_x = 0, js_vv_y = 0, js_vv_w = 0, js_vv_h = 0, js_vv_scale = 1;
  float js_vv_page_left = 0, js_vv_page_top = 0;
  float js_vv_dpr = 1;
  bool js_ready = false;
  std::vector<JSValue> raf_queue;
  int raf_id = 1;
  std::unordered_map<int, JSValue> raf_map;
  std::unordered_map<std::string, std::string> local_storage;
  std::vector<std::string> console_log;

  /* stats */
  std::atomic<int> resources_loaded{0};

  /* input / navigation queue */
  std::mutex nav_mtx;
  std::string nav_request;
  bool nav_pending = false;
  struct QueuedClick {
    int node_id;
    float x, y;
  };
  std::vector<QueuedClick> click_queue;   /* guarded by js_mtx */
  float mouse_x = -1, mouse_y = -1;
  bool mouse_valid = false;
  int same_url_hops = 0;               /* reload-loop guard */
  std::atomic<bool> nav_busy{false};   /* a navigation join/start is in flight */
  std::atomic<bool> destroying{false}; /* set by square_destroy before joining nav/page threads */

  Instance() : pool(default_fetch_threads()), decode_pool(default_decode_threads()) {
    zoom_vp.resize_unscaled_viewport((float)viewport.device_width_px(),
                                     (float)viewport.device_height_px());
  }
};

/* Install the single-flight image loader used by layout/paint lazy loads and
 * preload scanners. Fetches run on Instance::pool; decoding runs on
 * Instance::decode_pool and commits via image_add_rgba + ImageCache::put. */
void install_image_fetch_hook(Instance* inst);
void request_image_fetch(Instance* inst, const std::string& raw_url);
/* Favicon discovery: scan <link rel*=icon> in the parsed document and fetch
 * the best candidate (plus /favicon.ico) in the background. rescan=true
 * allows one late re-scan per navigation (called at the READY transition). */
void schedule_favicon_lookup(Instance* inst, bool rescan);

/* Internal revision of the latest painted frame; used by the tab IPC loop. */
inline uint64_t square_frame_version(square_instance* inst) {
  const Instance* internal = reinterpret_cast<const Instance*>(inst);
  return internal ? internal->frame_version.load(std::memory_order_acquire) : 0;
}

extern JSClassID node_class_id;

std::string plat_lc(std::string s);
extern std::mutex g_log_mtx;
extern square_log_fn g_log_fn;
extern void* g_log_ud;
/* scheme://host[:port] with default ports normalized; "file://" for file
 * URLs; empty for data:/about:/browser: (opaque origins) */
std::string url_origin(const std::string& url);
/* loopback / RFC1918 / link-local / .local host names */
bool url_is_private_host(const std::string& host);
HttpResult fetch_sync(Instance* inst, std::string url, const char* dest,
                      bool block_private_addrs = false,
                      const std::atomic<bool>* cancel2 = nullptr);
HttpResult fetch_sync(Instance* inst, const std::string& url);
double now_ms();
void node_finalizer(JSRuntime* rt, JSValue val);
int64_t node_id_for(Instance* inst, Node* n);
JSValue wrap_node(JSContext* ctx, Node* n);
Node* unwrap_node_ctx(JSContext* ctx, JSValueConst v);
void mark_dirty(Instance* inst);
void mark_dirty_node(Instance* inst, Node* n);
void js_module_cache_clear();
void report_js_exception(Instance* inst);
JSValue js_console_log(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue make_console(Instance* inst);
void refresh_page(Instance* inst);
void discard_document_state(Instance* inst);
/* Snapshot of the viewport/zoom state for public getters and the JS viewport
 * pump. All coordinates are layout/CSS px unless noted. */
struct ViewportState {
  float vv_offset_left = 0, vv_offset_top = 0;
  float vv_width = 0, vv_height = 0;
  float vv_page_left = 0, vv_page_top = 0;
  float vv_scale = 1;
  float vv_dpr = 1;
  float dpr = 1;
  float page_zoom = 1, hidpi = 1, pinch_zoom = 1;
  int layout_w = 1280, layout_h = 800;
  int device_w = 1280, device_h = 800;
  float initial_scale = 1;
  bool user_scalable = true;
};
void viewport_state_snapshot(Instance* inst, ViewportState* out);
/* Parse the document's <meta name="viewport"> (if any) and apply it before
 * initial style/layout, resetting the pinch transform. */
void apply_document_viewport_meta(Instance* inst, Document* doc);
/* Rendering pipeline helpers. *_locked variants require inst->paint_mtx. */
void ensure_layout_surface_locked(Instance* inst, int vw, int vh);
void composite_surfaces(const Viewport& vp, const ZoomViewport& zv, Surface& dst,
                        const Surface& src);
void composite_locked(Instance* inst);
/* Re-composite the existing layout surface after a pinch/zoom/pan change
 * (no relayout) and publish a new frame version. */
void recomposite_current(Instance* inst);
/* Re-run the hit test at the last pointer position after a layout change, so
 * :hover follows the element that is now under a still pointer. */
void sqrl_refresh_hover(Instance* inst);
Node* event_hover_target(Node* hit);
bool event_set_hover(Instance* inst, Node* hit);
int event_cursor_at(Instance* inst, Node* hit);
void page_main(Instance* inst, std::string url);
void fire_queued_clicks(Instance* inst);
void sqrl_graveyard_sweep(Instance* inst); /* free removed subtrees no longer referenced; called after relayout */
void set_state_public(Instance* inst, int st, float progress, const char* info);

JSValue js_create_element(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_create_text(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_create_comment(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_append_child(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_insert_before(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_remove_child(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_child_index(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_child_nodes(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_parent(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_first(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_last(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_next(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_prev(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_node_type(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_tag(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_get_attr(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_set_attr(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_remove_attr(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_has_attr(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_set_text(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_get_text(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_set_inner_html(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_get_inner_html(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_get_by_id(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_query_selector_all(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_mark_dirty(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_set_timeout(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_set_interval(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_clear_timeout(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_request_animation_frame(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_cancel_animation_frame(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_local_storage_get(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_local_storage_set(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_local_storage_remove(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_get_setting(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_set_setting(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);

extern const char* k_js_prelude;
extern const char* k_js_prelude_tail;
extern const char* ctx_doc_key;
char* module_normalize(JSContext* ctx, const char* base_name, const char* name, void* opaque);
JSModuleDef* module_loader(JSContext* ctx, const char* module_name, void* opaque);
void pump_fetches(Instance* inst);
void pump_rejections(Instance* inst);
void pump_raf(Instance* inst);
void fire_timers(Instance* inst);
/* Dynamically inserted scripts/stylesheets: maybe_start is called from the
 * DOM insertion hooks (square_platform_dom.cpp) on the JS thread; the pumps
 * run on the JS thread from the page_main event loop and execute/apply in
 * insertion semantics, firing load/error on the element. */
void dyn_resource_maybe_start(Instance* inst, Node* n);
bool pump_dynamic_scripts(Instance* inst);
bool pump_dynamic_styles(Instance* inst);
bool pump_window_load(Instance* inst);
void dyn_resources_reset(Instance* inst);
/* True when a response body is an HTML document (error/challenge page)
 * rather than a script: shared by the static script loop and the dynamic
 * script loader so both refuse to eval markup identically. */
bool looks_like_html_document(const std::string& code, const std::string& ctype);

JSValue js_fetch_start(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_fetch_cancel(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
JSValue js_attr_names(JSContext* ctx, JSValueConst t, int argc, JSValueConst* argv);
JSValue js_remove_all_children(JSContext* ctx, JSValueConst t, int argc, JSValueConst* argv);
JSValue js_matches(JSContext* ctx, JSValueConst t, int argc, JSValueConst* argv);
JSValue js_ns_uri(JSContext* ctx, JSValueConst t, int argc, JSValueConst* argv);
JSValue js_doc_ptr(JSContext* ctx, JSValueConst t, int argc, JSValueConst* argv);
JSValue js_html_element(JSContext* ctx, JSValueConst t, int argc, JSValueConst* argv);
JSValue js_body_element(JSContext* ctx, JSValueConst t, int argc, JSValueConst* argv);
JSValue js_head_element(JSContext* ctx, JSValueConst t, int argc, JSValueConst* argv);
JSValue js_get_title_fn(JSContext* ctx, JSValueConst t, int argc, JSValueConst* argv);
JSValue js_set_title_fn(JSContext* ctx, JSValueConst t, int argc, JSValueConst* argv);
JSValue js_rect_of(JSContext* ctx, JSValueConst t, int argc, JSValueConst* argv);
JSValue js_perf_now(JSContext* ctx, JSValueConst t, int argc, JSValueConst* argv);
JSValue js_scroll_set(JSContext* ctx, JSValueConst t, int argc, JSValueConst* argv);
JSValue js_visual_observers_changed(JSContext* ctx, JSValueConst t, int argc, JSValueConst* argv);
JSValue js_set_focus(JSContext* ctx, JSValueConst t, int argc, JSValueConst* argv);
JSValue js_get_focus(JSContext* ctx, JSValueConst t, int argc, JSValueConst* argv);
JSValue js_start_view_transition(JSContext* ctx, JSValueConst t, int argc, JSValueConst* argv);
JSValue js_navigate_to(JSContext* ctx, JSValueConst t, int argc, JSValueConst* argv);
JSValue js_history_url(JSContext* ctx, JSValueConst t, int argc, JSValueConst* argv);
JSValue js_cookie_get(JSContext* ctx, JSValueConst t, int argc, JSValueConst* argv);
JSValue js_cookie_set(JSContext* ctx, JSValueConst t, int argc, JSValueConst* argv);

} /* namespace sqrl */

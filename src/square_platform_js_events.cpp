/* JS event loop pumps and asynchronous resource delivery. */
#include "square_platform_internal.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <unordered_map>

namespace sqrl {

void report_js_exception(Instance* inst) {
  JSContext* ctx = inst->jctx;
  if (!ctx) return;
  JSValue exc = JS_GetException(ctx);
  std::string m;
  const char* msg = JS_ToCString(ctx, exc);
  if (msg) {
    m = msg;
    JS_FreeCString(ctx, msg);
  } else {
    /* string conversion itself threw (Symbol, throwing toString, ...):
     * clear that pending exception so it does not leak to the caller,
     * then fall back to the exception's .message property */
    JSValue stray = JS_GetException(ctx);
    JS_FreeValue(ctx, stray);
    JSValue mv = JS_GetPropertyStr(ctx, exc, "message");
    if (!JS_IsException(mv)) {
      const char* ms = JS_ToCString(ctx, mv);
      if (ms) { m = ms; JS_FreeCString(ctx, ms); }
      else { JSValue stray2 = JS_GetException(ctx); JS_FreeValue(ctx, stray2); }
    } else {
      JSValue stray2 = JS_GetException(ctx);
      JS_FreeValue(ctx, stray2);
    }
    JS_FreeValue(ctx, mv);
  }
  if (m.empty()) m = "(exception)";
  std::string st_str;
  {
    JSValue stack = JS_GetPropertyStr(ctx, exc, "stack");
    if (JS_IsException(stack)) {
      JSValue stray = JS_GetException(ctx);
      JS_FreeValue(ctx, stray);
    } else if (!JS_IsUndefined(stack)) {
      const char* st = JS_ToCString(ctx, stack);
      if (st) { st_str = st; JS_FreeCString(ctx, st); }
      else { JSValue stray = JS_GetException(ctx); JS_FreeValue(ctx, stray); }
    }
    JS_FreeValue(ctx, stack);
  }
  engine_log(3, "[js error] %s%s", m.c_str(), st_str.c_str());
  /* notify page error handlers (the prelude dispatcher never throws and
   * guards re-entry; anything escaping it is discarded, not re-reported) */
  {
    JSValue g = JS_GetGlobalObject(ctx);
    JSValue fn = JS_GetPropertyStr(ctx, g, "__sq_dispatch_error");
    if (JS_IsFunction(ctx, fn)) {
      JSValue dup = JS_DupValue(ctx, exc);
      JSValue r;
      { PerfScope jsp(g_perf.js_us, perf_js_depth());
        r = JS_Call(ctx, fn, JS_UNDEFINED, 1, &dup);
      }
      JS_FreeValue(ctx, dup);
      if (JS_IsException(r)) { JSValue e2 = JS_GetException(ctx); JS_FreeValue(ctx, e2); }
      JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, g);
  }
  JS_FreeValue(ctx, exc);
}

/* dispatch queued unhandled-rejection reports to page listeners */
void pump_rejections(Instance* inst) {
  JSContext* ctx = inst->jctx;
  if (!ctx) return;
  std::vector<JSValue> pending;
  {
    std::lock_guard<std::mutex> lk(inst->js_mtx);
    pending.swap(inst->pending_rejections);
  }
  if (pending.empty()) return;
  JSValue g = JS_GetGlobalObject(ctx);
  JSValue fn = JS_GetPropertyStr(ctx, g, "__sq_dispatch_unhandled_rejection");
  bool have_fn = JS_IsFunction(ctx, fn);
  JS_FreeValue(ctx, g);
  for (JSValue reason : pending) {
    if (have_fn) {
      JSValue r;
      { PerfScope jsp(g_perf.js_us, perf_js_depth());
        r = JS_Call(ctx, fn, JS_UNDEFINED, 1, &reason);
      }
      if (JS_IsException(r)) { JSValue e2 = JS_GetException(ctx); JS_FreeValue(ctx, e2); }
      JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, reason);
  }
  JS_FreeValue(ctx, fn);
}

static void fire_timer(Instance* inst, Timer& t) {
  JSContext* ctx = inst->jctx;
  if (!JS_IsFunction(ctx, t.fn)) return;
  JSValue r;
  { PerfScope jsp(g_perf.js_us, perf_js_depth());
    r = JS_Call(ctx, t.fn, JS_UNDEFINED, 0, nullptr);
  }
  if (JS_IsException(r)) report_js_exception(inst);
  JS_FreeValue(ctx, r);
}

void pump_fetches(Instance* inst) {
  JSContext* ctx = inst->jctx;
  std::vector<std::shared_ptr<PendingFetch>> done;
  {
    std::lock_guard<std::mutex> lk(inst->js_mtx);
    for (auto it = inst->fetches.begin(); it != inst->fetches.end();) {
      if ((*it)->done) {
        done.push_back(*it);
        it = inst->fetches.erase(it);
      } else ++it;
    }
  }
  for (auto& t : done) { /* local shared_ptrs keep each task alive through its callback */
    JSValue args[3];
    args[0] = JS_NewInt32(ctx, t->status);
    std::string body(t->body.begin(), t->body.end());
    args[1] = JS_NewStringLen(ctx, body.c_str(), body.size());
    args[2] = JS_NewStringLen(ctx, t->err.c_str(), t->err.size());
    if (JS_IsFunction(ctx, t->callback)) {
      JSValue r;
      { PerfScope jsp(g_perf.js_us, perf_js_depth());
        r = JS_Call(ctx, t->callback, JS_UNDEFINED, 3, args);
      }
      if (JS_IsException(r)) report_js_exception(inst);
      JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, args[0]);
    JS_FreeValue(ctx, args[1]);
    JS_FreeValue(ctx, args[2]);
    JS_FreeValue(ctx, t->callback);
    /* task object released when the loop's shared_ptr copy dies */
  }
}

/* Resolve a queued dynamic resource's element by node id at pump time.
 * The registry is cleared on navigation (ids restart), so a stale id either
 * misses or — belt and braces — must still hang under the current document
 * root. Elements removed before their load finished are dropped without
 * executing, matching the spec's "removing during load" rule. */
static Node* dyn_resolve_node(Instance* inst, int64_t node_id) {
  Node* n = nullptr;
  {
    std::lock_guard<std::mutex> lk(inst->node_registry_mtx);
    auto it = inst->node_registry.find(node_id);
    if (it != inst->node_registry.end()) n = it->second;
  }
  if (!n || !inst->doc || !inst->doc->root) return nullptr;
  for (Node* a = n; a; a = a->parent)
    if (a == inst->doc->root) return n;
  return nullptr;
}

static void dyn_fire_element_event(Instance* inst, Node* n, const char* type) {
  JSContext* ctx = inst->jctx;
  if (!ctx || !n) return;
  JSValue g = JS_GetGlobalObject(ctx);
  JSValue fn = JS_GetPropertyStr(ctx, g, "__sqFireElementEvent");
  if (JS_IsFunction(ctx, fn)) {
    JSValue target = wrap_node(ctx, n);
    JSValue ev_type = JS_NewString(ctx, type);
    JSValue args[2] = {target, ev_type}; /* JS_Call borrows its arguments */
    JSValue r;
    { PerfScope jsp(g_perf.js_us, perf_js_depth());
      r = JS_Call(ctx, fn, JS_UNDEFINED, 2, args);
    }
    if (JS_IsException(r)) report_js_exception(inst);
    else JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, target);
    JS_FreeValue(ctx, ev_type);
  }
  JS_FreeValue(ctx, fn);
  JS_FreeValue(ctx, g);
}

/* Execute fetched dynamic scripts on the JS thread. Async scripts run as
 * soon as their fetch lands; ordered (async=false) scripts run strictly in
 * insertion order. js_mtx is never held across JS execution: handlers may
 * call fetch/setTimeout/appendChild, which take it (see fire_queued_clicks).
 * Returns true if anything ran, so the event loop's idle accounting sees it. */
bool pump_dynamic_scripts(Instance* inst) {
  JSContext* ctx = inst->jctx;
  if (!ctx || !inst->rt) return false;
  bool executed_any = false;
  for (;;) {
    std::vector<std::shared_ptr<Instance::PendingScript>> ready;
    {
      std::lock_guard<std::mutex> lk(inst->js_mtx);
      for (auto it = inst->dyn_scripts.begin(); it != inst->dyn_scripts.end();) {
        Instance::PendingScript* t = it->get();
        bool executable = t->done && (!t->ordered || t->seq == inst->dyn_next_ordered_seq);
        if (executable) {
          ready.push_back(*it);
          it = inst->dyn_scripts.erase(it);
        } else ++it;
      }
      /* advance the ordered cursor past the batch just taken (the queue is
       * in insertion order, so the first remaining ordered task is next) */
      inst->dyn_next_ordered_seq = 0;
      for (auto& t : inst->dyn_scripts)
        if (t->ordered) { inst->dyn_next_ordered_seq = t->seq; break; }
    }
    if (ready.empty()) break;
    for (auto& t : ready) {
      Node* n = dyn_resolve_node(inst, t->node_id);
      if (!n || !t->ok) {
        engine_log(2, "[script] dynamic load failed (status %d): %s", t->status,
                   t->url.empty() ? "<inline>" : t->url.c_str());
        if (n) dyn_fire_element_event(inst, n, "error");
        executed_any = true;
        continue;
      }
      engine_log(1, "[script] eval dynamic %s (%d bytes, %s)",
                 t->url.empty() ? "<inline>" : t->url.c_str(), (int)t->code.size(),
                 t->is_module ? "module" : "classic");
      if (!t->url.empty()) inst->final_script_url = t->url;
      {
        JSValue g = JS_GetGlobalObject(ctx);
        JSValue cs = wrap_node(ctx, n);
        if (JS_IsException(cs)) cs = JS_NULL;
        JS_SetPropertyStr(ctx, g, "__sq_current_script", cs);
        JS_FreeValue(ctx, g);
      }
      const char* fname = t->url.empty() ? "<inline>" : t->url.c_str();
      JSValue jv;
      { PerfScope jsp(g_perf.js_us, perf_js_depth());
        jv = JS_Eval(ctx, t->code.c_str(), t->code.size(), fname,
                     t->is_module ? JS_EVAL_TYPE_MODULE : JS_EVAL_TYPE_GLOBAL);
      }
      {
        JSValue g = JS_GetGlobalObject(ctx);
        JS_SetPropertyStr(ctx, g, "__sq_current_script", JS_NULL);
        JS_FreeValue(ctx, g);
      }
      if (JS_IsException(jv)) report_js_exception(inst);
      JS_FreeValue(ctx, jv);
      JSContext* job_ctx = nullptr;
      while (JS_IsJobPending(inst->rt)) {
        PerfScope jsp(g_perf.js_us, perf_js_depth());
        if (JS_ExecutePendingJob(inst->rt, &job_ctx) <= 0) break;
      }
      dyn_fire_element_event(inst, n, "load");
      executed_any = true;
    }
    /* load handlers may have inserted (and completed) more scripts */
  }
  return executed_any;
}

bool pump_dynamic_styles(Instance* inst) {
  if (!inst->jctx) return false;
  std::vector<std::shared_ptr<Instance::PendingStyle>> ready;
  {
    std::lock_guard<std::mutex> lk(inst->js_mtx);
    for (auto it = inst->dyn_styles.begin(); it != inst->dyn_styles.end();) {
      if ((*it)->done) {
        ready.push_back(*it);
        it = inst->dyn_styles.erase(it);
      } else ++it;
    }
  }
  if (ready.empty()) return false;
  int vw = 0, vh = 0;
  {
    std::lock_guard<std::mutex> lk(inst->mtx);
    vw = inst->vw; vh = inst->vh;
  }
  for (auto& t : ready) {
    Node* n = dyn_resolve_node(inst, t->node_id);
    if (!n) continue;
    if (t->ok && inst->doc && !t->body.empty()) {
      css_parse_stylesheet(t->body, &inst->doc->sheet, vw, vh);
      inst->dirty = true;
    }
    dyn_fire_element_event(inst, n, t->ok ? "load" : "error");
  }
  return true;
}

/* Window `load` fires once, after every subresource the page inserted is
 * done — the same point the spec dispatches it. Firing it unconditionally
 * right after DOMContentLoaded (the old behavior) told loaders that
 * loading had finished before their dynamically inserted bundle had even
 * been fetched. */
bool pump_window_load(Instance* inst) {
  if (!inst->jctx || inst->window_load_fired) return false;
  if (inst->loading > 0) return false;
  {
    std::lock_guard<std::mutex> lk(inst->js_mtx);
    if (!inst->dyn_scripts.empty() || !inst->dyn_styles.empty()) return false;
  }
  if (getenv("SQRL_NO_DCL")) return false;
  inst->window_load_fired = true; /* before dispatch: handlers may insert more */
  const char* winload = "globalThis.__sq_window_load && globalThis.__sq_window_load();";
  JSValue r;
  { PerfScope jsp(g_perf.js_us, perf_js_depth());
    r = JS_Eval(inst->jctx, winload, strlen(winload), "<windowload>", JS_EVAL_TYPE_GLOBAL);
  }
  if (JS_IsException(r)) report_js_exception(inst);
  JS_FreeValue(inst->jctx, r);
  perf_milestone(g_perf.load_us);
  return true;
}

void dyn_resources_reset(Instance* inst) {
  std::lock_guard<std::mutex> lk(inst->js_mtx);
  inst->dyn_scripts.clear();
  inst->dyn_styles.clear();
  inst->dyn_script_started.clear();
  inst->dyn_style_started.clear();
  inst->dyn_script_seq = 0;
  inst->dyn_next_ordered_seq = 0;
  inst->window_load_fired = false;
}

static bool viewport_float_diff(float a, float b, float eps) {
  return std::fabs(a - b) > eps;
}

void pump_raf(Instance* inst) {
  JSContext* ctx = inst->jctx;
  if (!ctx) return;
  std::unordered_map<int, JSValue> fire;
  {
    std::lock_guard<std::mutex> lk(inst->js_mtx);
    fire.swap(inst->raf_map);
  }
  for (auto& [id, fn] : fire) {
    if (JS_IsFunction(ctx, fn)) {
      JSValue ts = JS_NewFloat64(ctx, now_ms() - inst->js_epoch);
      JSValue r;
      { PerfScope jsp(g_perf.js_us, perf_js_depth());
        r = JS_Call(ctx, fn, JS_UNDEFINED, 1, &ts);
      }
      if (JS_IsException(r)) report_js_exception(inst);
      JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, fn);
  }
  /* Push the current layout viewport, DPR, pinch/visual viewport and scroll
   * values into the JS globals, then dispatch any changed events. */
  ViewportState vps;
  viewport_state_snapshot(inst, &vps);
  int scroll_y = inst->scroll_y.load(std::memory_order_relaxed);
  bool valid = inst->js_viewport_valid;
  bool layout_changed = !valid || inst->js_vw != vps.layout_w || inst->js_vh != vps.layout_h;
  bool dpr_changed = !valid || viewport_float_diff(inst->js_dpr, vps.dpr, 1e-5f);
  bool vv_geom_changed = !valid ||
      viewport_float_diff(inst->js_vv_w, vps.vv_width, 1e-4f) ||
      viewport_float_diff(inst->js_vv_h, vps.vv_height, 1e-4f) ||
      viewport_float_diff(inst->js_vv_scale, vps.vv_scale, 1e-5f) ||
      viewport_float_diff(inst->js_vv_dpr, vps.vv_dpr, 1e-5f);
  bool vv_offset_changed = !valid ||
      viewport_float_diff(inst->js_vv_x, vps.vv_offset_left, 1e-4f) ||
      viewport_float_diff(inst->js_vv_y, vps.vv_offset_top, 1e-4f) ||
      viewport_float_diff(inst->js_vv_page_left, vps.vv_page_left, 1e-4f) ||
      viewport_float_diff(inst->js_vv_page_top, vps.vv_page_top, 1e-4f);
  bool scroll_changed = !valid || scroll_y != inst->js_scroll_y;

  if (layout_changed || dpr_changed || vv_geom_changed || vv_offset_changed ||
      scroll_changed) {
    JSValue g = JS_GetGlobalObject(ctx);
    auto setnum = [&](const char* name, double v) {
      JS_SetPropertyStr(ctx, g, name, JS_NewFloat64(ctx, v));
    };
    if (layout_changed) {
      setnum("__sq_vw", (double)vps.layout_w);
      setnum("__sq_vh", (double)vps.layout_h);
    }
    if (dpr_changed) setnum("__sq_dpr", (double)vps.dpr);
    if (vv_geom_changed || vv_offset_changed) {
      setnum("__sq_vv_x", (double)vps.vv_offset_left);
      setnum("__sq_vv_y", (double)vps.vv_offset_top);
      setnum("__sq_vv_w", (double)vps.vv_width);
      setnum("__sq_vv_h", (double)vps.vv_height);
      setnum("__sq_vv_page_left", (double)vps.vv_page_left);
      setnum("__sq_vv_page_top", (double)vps.vv_page_top);
      setnum("__sq_vv_scale", (double)vps.vv_scale);
      setnum("__sq_vv_dpr", (double)vps.vv_dpr);
    }
    if (scroll_changed) setnum("__sq_scroll_y", (double)scroll_y);
    JSValue fn = JS_GetPropertyStr(ctx, g, "__sq_dispatch_viewport_event");
    auto send = [&](const char* target, const char* type) {
      if (!JS_IsFunction(ctx, fn)) return;
      JSValue args[2] = {JS_NewString(ctx, target), JS_NewString(ctx, type)};
      JSValue r;
      { PerfScope jsp(g_perf.js_us, perf_js_depth());
        r = JS_Call(ctx, fn, JS_UNDEFINED, 2, args);
      }
      if (JS_IsException(r)) report_js_exception(inst);
      JS_FreeValue(ctx, r);
      JS_FreeValue(ctx, args[0]);
      JS_FreeValue(ctx, args[1]);
    };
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
    inst->js_scroll_y = scroll_y;
    if (layout_changed || dpr_changed) send("window", "resize");
    if (vv_geom_changed) send("visualViewport", "resize");
    if (vv_offset_changed) send("visualViewport", "scroll");
    if (scroll_changed) send("window", "scroll");
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, g);
    /* Layout/DPR/zoom changes also invalidate media queries and observers. */
    if (layout_changed || dpr_changed || vv_geom_changed || vv_offset_changed)
      inst->visual_update_pending.store(true, std::memory_order_relaxed);
  }
  if (!inst->has_visual_observers.load(std::memory_order_relaxed) ||
      !inst->visual_update_pending.exchange(false, std::memory_order_relaxed))
    return;
  static const char* obs_code =
    "globalThis.__sq_pump_observers && globalThis.__sq_pump_observers();";
  JSValue r;
  { PerfScope jsp(g_perf.js_us, perf_js_depth());
    r = JS_Eval(ctx, obs_code, strlen(obs_code), "<observers>", JS_EVAL_TYPE_GLOBAL);
  }
  if (JS_IsException(r)) report_js_exception(inst);
  JS_FreeValue(ctx, r);
}

void fire_timers(Instance* inst) {
  std::vector<int> due;
  double now = now_ms();
  {
    std::lock_guard<std::mutex> lk(inst->js_mtx);
    for (auto& t : inst->timers)
      if (t.when <= now) due.push_back(t.id);
  }
#ifdef LAYOUT_DEBUG
  if (!due.empty()) engine_log(1, "[timer] firing %d timers", (int)due.size());
#endif
  for (int id : due) {
    if (inst->cancel) break;
    JSValue fn = JS_UNDEFINED;
    int interval = 0;
    {
      std::lock_guard<std::mutex> lk(inst->js_mtx);
      for (auto it = inst->timers.begin(); it != inst->timers.end(); ++it) {
        if (it->id == id) {
          interval = it->interval;
          if (interval > 0) {
            it->when = now_ms() + interval;
            fn = JS_DupValue(inst->jctx, it->fn);
          } else {
            fn = it->fn;              /* take ownership */
            inst->timers.erase(it);
          }
          break;
        }
      }
    }
    Timer tmp;
    tmp.fn = fn;
    if (JS_IsFunction(inst->jctx, fn)) fire_timer(inst, tmp);
    JS_FreeValue(inst->jctx, fn);
  }
}


} // namespace sqrl

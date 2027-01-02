#include "square_platform_internal.h"
#include "square_content_internal.h" /* lc/trim */

#include <algorithm>
#include <cmath>
#include <limits>
#include <chrono>
#include <cctype>
#include <cstring>
#include <exception>
#include <functional>
#include <new>
#include <unordered_map>
#include <utility>

namespace sqrl {

std::string url_origin(const std::string& url) {
  /* blob: URLs inherit the origin of the document that created them:
   * blob:https://example.com/<uuid> has origin https://example.com. An
   * empty/opaque origin must never be manufactured for them, or it would
   * compare equal to every other opaque origin (data:, browser:, ...). */
  if (url.size() > 5) {
    std::string pfx = url.substr(0, 5);
    for (auto& c : pfx) c = (char)tolower((unsigned char)c);
    if (pfx == "blob:") return url_origin(url.substr(5));
  }
  std::string sch, host, port, pq;
  if (!url_split(url, &sch, &host, &port, &pq)) return std::string();
  for (auto& c : sch) c = (char)tolower((unsigned char)c);
  for (auto& c : host) c = (char)tolower((unsigned char)c);
  if (sch == "file") return "file://";
  if (sch != "http" && sch != "https") return std::string();
  int p = 0;
  for (char c : port)
    if (c >= '0' && c <= '9' && p <= 65535) p = p * 10 + (c - '0'); /* clamp: no signed overflow */
  if (p == 0) p = sch == "https" ? 443 : 80;
  if ((sch == "http" && p == 80) || (sch == "https" && p == 443))
    return sch + "://" + host;
  return sch + "://" + host + ":" + std::to_string(p);
}

/* Lowercased scheme of a URL ("https", "browser", ...), "" if none. */
static std::string url_scheme_lower(const std::string& url) {
  /* Browsers strip tab/LF/CR anywhere in a URL and leading C0/space before
   * scheme parsing ("java\tscript:" is a javascript: URL). Mirror that for
   * policy comparisons so mixed-case/obfuscated schemes cannot slip past. */
  std::string cleaned;
  cleaned.reserve(url.size());
  for (char c : url)
    if (c != '\t' && c != '\n' && c != '\r') cleaned.push_back(c);
  size_t start = 0;
  while (start < cleaned.size() && (unsigned char)cleaned[start] <= 0x20) start++;
  std::string sch, host, port, pq, out;
  if (url_split(cleaned.substr(start), &sch, &host, &port, &pq)) out = sch;
  else {
    size_t colon = cleaned.find(':', start);
    if (colon == std::string::npos) return std::string();
    out = cleaned.substr(start, colon - start);
  }
  for (auto& c : out) c = (char)tolower((unsigned char)c);
  return out;
}

/* Central document-navigation scheme policy, shared by js_navigate_to()
 * (location.href/forms) and the native link-click dispatch: only http(s)
 * navigates freely; file:/blob:/about: only from the same scheme class;
 * internal browser: pages only from the settings document; everything
 * else (javascript:, data:, unknown schemes) is refused. */
static bool url_nav_scheme_blocked(const std::string& target_sch, const std::string& cur_sch,
                                   bool is_settings) {
  if (target_sch == "http" || target_sch == "https") return false;
  if (target_sch == "file") return cur_sch != "file";
  if (target_sch == "blob") return cur_sch != "blob";
  if (target_sch == "about") return cur_sch != "about";
  if (target_sch == "browser") return !is_settings;
  return true;
}

/* inet_aton-style numeric IPv4: 1 to 4 parts, each decimal, octal (0...) or
 * hex (0x...). Browsers/OS resolvers accept "2130706433", "0x7f000001" and
 * "127.1", so a plain string-prefix check can be walked around. */
static bool parse_ipv4_numeric(const std::string& h, uint32_t* out) {
  uint32_t parts[4] = {0, 0, 0, 0};
  int n = 0;
  size_t p = 0;
  while (p < h.size()) {
    if (n >= 4) return false;
    int base = 10;
    if (p + 1 < h.size() && h[p] == '0' && (h[p + 1] == 'x' || h[p + 1] == 'X')) {
      base = 16;
      p += 2;
    } else if (h[p] == '0') {
      base = 8;
    }
    uint64_t v = 0;
    size_t digits = 0;
    while (p < h.size() && h[p] != '.') {
      char c = h[p];
      int d = (c >= '0' && c <= '9') ? c - '0'
              : (base == 16 && c >= 'a' && c <= 'f') ? c - 'a' + 10
              : (base == 16 && c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
      if (d < 0 || d >= base) return false;
      v = v * (uint64_t)base + (uint64_t)d;
      if (v > 0xffffffffull) return false;
      p++;
      digits++;
    }
    if (digits == 0) return false;
    parts[n++] = (uint32_t)v;
    if (p < h.size()) {
      p++; /* dot */
      if (p >= h.size()) return false;
    }
  }
  if (n == 1) {
    *out = parts[0];
  } else if (n == 2) {
    if (parts[1] > 0xffffff) return false;
    *out = (parts[0] << 24) | parts[1];
  } else if (n == 3) {
    if (parts[1] > 0xff || parts[2] > 0xffff) return false;
    *out = (parts[0] << 24) | (parts[1] << 16) | parts[2];
  } else {
    for (int i = 1; i < 4; i++)
      if (parts[i] > 0xff) return false;
    *out = (parts[0] << 24) | (parts[1] << 16) | (parts[2] << 8) | parts[3];
  }
  return true;
}

bool url_is_private_host(const std::string& host_in) {
  std::string h = host_in;
  for (auto& c : h) c = (char)tolower((unsigned char)c);
  while (!h.empty() && h.back() == '.') h.pop_back(); /* "localhost." is loopback */
  if (h.size() > 2 && h.front() == '[' && h.back() == ']') h = h.substr(1, h.size() - 2);
  if (h.empty()) return true;
  if (h == "localhost" || h == "localhost.localdomain" ||
      (h.size() > 10 && h.compare(h.size() - 10, 10, ".localhost") == 0))
    return true;
  if (h.find(':') != std::string::npos) {
    /* IPv6 literal */
    if (h == "::" || h == "::1") return true;
    if (h.rfind("::ffff:", 0) == 0) {
      std::string tail = h.substr(7);
      uint32_t v4 = 0;
      bool ok = parse_ipv4_numeric(tail, &v4);
      if (!ok) {
        /* ::ffff:7f00:1 form: two hex groups make the IPv4 address */
        size_t c = tail.rfind(':');
        if (c != std::string::npos && c > 0) {
          std::string a = tail.substr(0, c), b2 = tail.substr(c + 1);
          bool hexok = !a.empty() && !b2.empty() && a.size() <= 4 && b2.size() <= 4;
          uint32_t hi = 0, lo = 0;
          for (char c2 : a) {
            int d = (c2 >= '0' && c2 <= '9') ? c2 - '0'
                    : (c2 >= 'a' && c2 <= 'f') ? c2 - 'a' + 10
                    : (c2 >= 'A' && c2 <= 'F') ? c2 - 'A' + 10 : -1;
            if (d < 0) { hexok = false; break; }
            hi = hi * 16 + (uint32_t)d;
          }
          for (char c2 : b2) {
            int d = (c2 >= '0' && c2 <= '9') ? c2 - '0'
                    : (c2 >= 'a' && c2 <= 'f') ? c2 - 'a' + 10
                    : (c2 >= 'A' && c2 <= 'F') ? c2 - 'A' + 10 : -1;
            if (d < 0) { hexok = false; break; }
            lo = lo * 16 + (uint32_t)d;
          }
          if (hexok) {
            v4 = (hi << 16) | lo;
            ok = true;
          }
        }
      }
      if (ok) {
        unsigned b0 = (v4 >> 24) & 0xff, b1 = (v4 >> 16) & 0xff;
        if (b0 == 0 || b0 == 10 || b0 == 127 || (b0 == 192 && b1 == 168) ||
            (b0 == 169 && b1 == 254) || (b0 == 172 && b1 >= 16 && b1 <= 31))
          return true;
      }
      return false;
    }
    /* fc00::/7 unique local, fe80::/10 link local, fec0::/10 site local */
    if (h.rfind("fc", 0) == 0 || h.rfind("fd", 0) == 0) return true;
    if (h.rfind("fe8", 0) == 0 || h.rfind("fe9", 0) == 0 || h.rfind("fea", 0) == 0 ||
        h.rfind("feb", 0) == 0 || h.rfind("fec", 0) == 0 || h.rfind("fed", 0) == 0 ||
        h.rfind("fee", 0) == 0 || h.rfind("fef", 0) == 0)
      return true;
    return false;
  }
  /* suspicious dotted names (for example 127.0.0.1.nip.io): keep the cheap
   * prefix checks even though a real IP is caught below */
  if (h.rfind("127.", 0) == 0 || h.rfind("10.", 0) == 0 || h.rfind("192.168.", 0) == 0 ||
      h.rfind("169.254.", 0) == 0)
    return true;
  if (h.rfind("172.", 0) == 0) {
    size_t dot = h.find('.', 4);
    int second = 0;
    for (size_t i = 4; i < dot; i++)
      if (h[i] >= '0' && h[i] <= '9') second = second * 10 + (h[i] - '0');
    if (second >= 16 && second <= 31) return true;
  }
  if (h.size() > 6 && h.compare(h.size() - 6, 6, ".local") == 0) return true;
  uint32_t v4 = 0;
  if (parse_ipv4_numeric(h, &v4)) {
    unsigned b0 = (v4 >> 24) & 0xff, b1 = (v4 >> 16) & 0xff;
    if (b0 == 0 || b0 == 10 || b0 == 127) return true;
    if (b0 == 169 && b1 == 254) return true;
    if (b0 == 192 && b1 == 168) return true;
    if (b0 == 172 && b1 >= 16 && b1 <= 31) return true;
    if (b0 == 100 && b1 >= 64 && b1 <= 127) return true; /* CGNAT */
    return false;
  }
  return false;
}

void set_state_public(Instance* inst, int st, float progress, const char* info) {
  inst->state = st;
  if (st == SQ_STATE_READY) perf_milestone(g_perf.ready_us);
  if (inst->state_fn) inst->state_fn(inst->state_ud, st, progress, info ? info : "");
}

namespace {
std::mutex g_settings_mtx;
std::unordered_map<std::string, std::string> g_settings{{"ui.scale", "1.0"}};

std::string settings_get(const std::string& key) {
  std::lock_guard<std::mutex> lk(g_settings_mtx);
  auto it = g_settings.find(key);
  return it == g_settings.end() ? std::string() : it->second;
}

void settings_set(const std::string& key, const std::string& value) {
  if (key.size() > 512) return;
  std::string v = value.size() > 4096 ? value.substr(0, 4096) : value;
  std::lock_guard<std::mutex> lk(g_settings_mtx);
  if (v.empty()) g_settings.erase(key);
  else g_settings[key] = v;
}
/* Only the built-in browser:settings page may touch host settings. The
 * check is the per-instance capability granted by the native settings
 * loader in page_main -- NOT the final_url string, which page JS can
 * rewrite (history.pushState) to impersonate the settings page. The URL
 * prefix test remains as defense in depth; by itself it proves nothing. */
bool ctx_is_settings_page(JSContext* ctx) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  if (!inst || !inst->settings_trusted.load()) return false;
  std::string u;
  { std::lock_guard<std::mutex> lk(inst->mtx); u = inst->final_url; }
  static const char k[] = "browser:settings";
  const size_t n = sizeof(k) - 1;
  if (u.size() < n || u.compare(0, n, k) != 0) return false;
  if (u.size() == n) return true;
  return u[n] == '/' || u[n] == '?' || u[n] == '#';
}
} /* namespace */

JSValue js_get_setting(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  if (!ctx_is_settings_page(ctx))
    return JS_ThrowTypeError(ctx, "settings are only available on browser:settings");
  const char* key = argc > 0 ? JS_ToCString(ctx, argv[0]) : nullptr;
  std::string value = key ? settings_get(key) : std::string();
  if (key) JS_FreeCString(ctx, key);
  return JS_NewStringLen(ctx, value.c_str(), value.size());
}

JSValue js_set_setting(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  if (!ctx_is_settings_page(ctx))
    return JS_ThrowTypeError(ctx, "settings are only available on browser:settings");
  const char* key = argc > 0 ? JS_ToCString(ctx, argv[0]) : nullptr;
  const char* value = argc > 1 ? JS_ToCString(ctx, argv[1]) : nullptr;
  if (key) settings_set(key, value ? value : "");
  if (key) JS_FreeCString(ctx, key);
  if (value) JS_FreeCString(ctx, value);
  return JS_UNDEFINED;
}

JSValue js_attr_names(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Node* n = argc > 0 ? unwrap_node_ctx(ctx, argv[0]) : nullptr;
  JSValue arr = JS_NewArray(ctx);
  if (!n) return arr;
  int i = 0;
  for (auto& a : n->attrs) JS_SetPropertyUint32(ctx, arr, i++, JS_NewStringLen(ctx, a.name.c_str(), a.name.size()));
  return arr;
}

JSValue js_remove_all_children(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  Node* n = argc > 0 ? unwrap_node_ctx(ctx, argv[0]) : nullptr;
  if (n) {
    for (Node* c : n->children) { sqrl_forget_nodes(c); c->parent = nullptr; inst->graveyard.push_back(c); }
    n->children.clear();
    mark_dirty(inst);
  }
  return JS_UNDEFINED;
}

static bool selector_matches_public(Node* n, const char* sel) {
  Selector parsed;
  if (!css_parse_selector_public(sel, &parsed)) return false;
  return selector_matches(n, parsed);
}

JSValue js_matches(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Node* n = argc > 0 ? unwrap_node_ctx(ctx, argv[0]) : nullptr;
  const char* sel = argc > 1 ? JS_ToCString(ctx, argv[1]) : nullptr;
  if (!n || !sel) {
    if (sel) JS_FreeCString(ctx, sel);
    return JS_FALSE;
  }
  bool r = selector_matches_public(n, sel);
  JS_FreeCString(ctx, sel);
  return JS_NewBool(ctx, r);
}

JSValue js_ns_uri(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Node* n = argc > 0 ? unwrap_node_ctx(ctx, argv[0]) : nullptr;
  if (n && n->ns == "svg") return JS_NewString(ctx, "http://www.w3.org/2000/svg");
  if (n && n->type == N_ELEMENT) return JS_NewString(ctx, "http://www.w3.org/1999/xhtml");
  return JS_NewString(ctx, "");
}

JSValue js_doc_ptr(JSContext* ctx, JSValueConst, int, JSValueConst*) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  return wrap_node(inst->jctx, inst->doc ? inst->doc->root : nullptr);
}

JSValue js_html_element(JSContext* ctx, JSValueConst, int, JSValueConst*) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  return wrap_node(inst->jctx, inst->doc ? inst->doc->html : nullptr);
}
JSValue js_body_element(JSContext* ctx, JSValueConst, int, JSValueConst*) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  return wrap_node(inst->jctx, inst->doc ? inst->doc->body : nullptr);
}
JSValue js_head_element(JSContext* ctx, JSValueConst, int, JSValueConst*) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  return wrap_node(inst->jctx, inst->doc ? inst->doc->head : nullptr);
}
JSValue js_get_title_fn(JSContext* ctx, JSValueConst, int, JSValueConst*) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  return JS_NewStringLen(ctx, inst->page_title.c_str(), inst->page_title.size());
}
JSValue js_set_title_fn(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  const char* t = argc > 0 ? JS_ToCString(ctx, argv[0]) : "";
  if (t) {
    { std::lock_guard<std::mutex> lk(inst->mtx); inst->page_title = std::string(t).substr(0, 4096); }
    JS_FreeCString(ctx, t);
  }
  return JS_UNDEFINED;
}
JSValue js_perf_now(JSContext* ctx, JSValueConst, int, JSValueConst*) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  return JS_NewFloat64(ctx, now_ms() - inst->js_epoch);
}
/* window.scrollTo/scrollBy backend: vertical page scroll, clamped by
 * square_set_scroll to the laid-out page height */
JSValue js_scroll_set(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  if (inst && argc > 0) {
    double y = 0;
    if (JS_ToFloat64(ctx, &y, argv[0]) == 0 && std::isfinite(y)) {
      y = std::max((double)std::numeric_limits<int>::min(),
                   std::min((double)std::numeric_limits<int>::max(), y));
      square_set_scroll((square_instance*)inst, (int)y);
    }
  }
  return JS_UNDEFINED;
}
/* page registered a Resize/IntersectionObserver or matchMedia list: run the
 * observer pump on the next rendering update instead of polling from JS */
JSValue js_visual_observers_changed(JSContext* ctx, JSValueConst, int, JSValueConst*) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  if (inst) {
    inst->has_visual_observers.store(true, std::memory_order_relaxed);
    inst->visual_update_pending.store(true, std::memory_order_relaxed);
  }
  return JS_UNDEFINED;
}
/* JS focus()/blur() backend: updates the native :focus target (g_focus_node)
 * and dirties the old/new elements so styles recompute */
JSValue js_set_focus(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  Node* n = (argc > 0 && !JS_IsNull(argv[0])) ? unwrap_node_ctx(ctx, argv[0]) : nullptr;
  Node* prev = g_focus_node;
  g_focus_node = n;
  if (inst && g_focus_node != prev) {
    if (prev) mark_dirty_node(inst, prev);
    if (g_focus_node) mark_dirty_node(inst, g_focus_node);
  }
  return JS_UNDEFINED;
}
JSValue js_get_focus(JSContext* ctx, JSValueConst, int, JSValueConst*) {
  return g_focus_node ? wrap_node(ctx, g_focus_node) : JS_NULL;
}

/* document.startViewTransition(callback) -> Promise<ViewTransition>
 *
 * Implements the View Transitions API JS surface. The engine:
 *   1) captures the bounding rects of every element with a non-empty
 *      `view-transition-name` (the "old" snapshot set),
 *   2) calls the user's callback (which may mutate the DOM),
 *   3) triggers a relayout (mark_dirty),
 *   4) captures the "new" snapshot set after layout settles,
 *   5) animates an opacity/crossfade between old and new for the duration
 *      specified by ::view-transition-old/new rules (default 250ms).
 *
 * The returned promise resolves with a ViewTransition-like object exposing
 * finished/updateCallbackDone/skipTransition(). The actual pixel crossfade
 * is performed by the painting step while inst->vt_active is true. */
JSValue js_start_view_transition(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  if (!inst || !inst->doc || argc < 1 || !JS_IsFunction(ctx, argv[0]))
    return JS_ThrowTypeError(ctx, "startViewTransition requires a callback");
  /* snapshot old: walk the document, collect rects of every element whose
   * cs has a view-transition-name. */
  auto collect = [](Document* doc) {
    std::unordered_map<std::string, ViewTransitionState::Snap> snaps;
    std::function<void(Node*)> walk = [&](Node* n) {
      if (n->type == N_ELEMENT && n->cs && !n->cs->view_transition_name.empty() && n->box) {
        ViewTransitionState::Snap s;
        s.x = n->box->x; s.y = n->box->y; s.w = n->box->w; s.h = n->box->h;
        s.valid = true;
        snaps[n->cs->view_transition_name] = s;
      }
      for (Node* c : n->children) walk(c);
    };
    if (doc->root) walk(doc->root);
    return snaps;
  };
  inst->view_transition.old_snaps = collect(inst->doc);
  inst->view_transition.started_at_ms = now_ms();
  /* read duration override from stylesheet ::view-transition-old/new rules;
   * pick the largest 'duration' value found across the rules. */
  double dur_ms = 250;
  for (auto& vt : inst->doc->sheet.view_transition_rules) {
    for (auto& d : vt.decls) {
      if (lc(trim(d.prop)) == "duration") {
        std::string v = lc(trim(d.value));
        float sec = (float)atof(v.c_str());
        if (sec > 0) dur_ms = std::max(dur_ms, (double)(sec * 1000.f));
      }
    }
  }
  inst->view_transition.duration_ms = dur_ms;
  inst->view_transition.active = true;
  /* invoke the user callback synchronously (its DOM mutations will trigger
   * mark_dirty internally via the DOM bindings). */
  JSValue ret;
  { PerfScope jsp(g_perf.js_us, perf_js_depth());
    ret = JS_Call(ctx, argv[0], JS_UNDEFINED, 0, nullptr);
  }
  if (JS_IsException(ret)) {
    /* swallow: the transition still plays out from the old snapshot */
    JS_FreeValue(ctx, ret);
    JS_ThrowInternalError(ctx, "view transition callback threw");
    return JS_EXCEPTION;
  }
  JS_FreeValue(ctx, ret);
  /* mark dirty to trigger relayout so we can capture the new snapshot */
  mark_dirty(inst);
  /* The new snapshot will be captured on the next paint pass (after layout
   * settles) by the platform's view-transition paint hook. We expose a tiny
   * shim object so JS code can chain .finished etc. */
  JSValue vtObj = JS_NewObject(ctx);
  /* ready/finished resolve immediately in this simplified implementation,
   * the actual crossfade animation is driven by the paint loop reading
   * instance state, not by these promises. */
  JSValue ready_promise;
  { PerfScope jsp(g_perf.js_us, perf_js_depth());
    ready_promise = JS_Eval(ctx, "Promise.resolve()", 17, "<ready>", JS_EVAL_TYPE_GLOBAL);
  }
  JS_SetPropertyStr(ctx, vtObj, "finished", JS_DupValue(ctx, ready_promise));
  JS_SetPropertyStr(ctx, vtObj, "updateCallbackDone", JS_DupValue(ctx, ready_promise));
  JS_SetPropertyStr(ctx, vtObj, "ready", ready_promise);
  JS_SetPropertyStr(ctx, vtObj, "skipTransition",
                    JS_NewCFunction(ctx, [](JSContext* c, JSValueConst, int, JSValueConst*) -> JSValue {
                      Instance* inst = (Instance*)JS_GetContextOpaque(c);
                      if (inst) inst->view_transition.active = false;
                      return JS_UNDEFINED;
                    }, "skipTransition", 0));
  return vtObj;
}
JSValue js_rect_of(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  Node* n = argc > 0 ? unwrap_node_ctx(ctx, argv[0]) : nullptr;
  JSValue arr = JS_NewArray(ctx);
  float x = 0, y = 0, w = 0, h = 0;
  if (n && n->box) {
    x = n->box->x;
    y = n->box->y;
    w = n->box->w;
    h = n->box->h;
  }
  JS_SetPropertyUint32(ctx, arr, 0, JS_NewFloat64(ctx, x));
  JS_SetPropertyUint32(ctx, arr, 1, JS_NewFloat64(ctx, y));
  JS_SetPropertyUint32(ctx, arr, 2, JS_NewFloat64(ctx, w));
  JS_SetPropertyUint32(ctx, arr, 3, JS_NewFloat64(ctx, h));
  return arr;
}
JSValue js_cookie_get(JSContext* ctx, JSValueConst, int, JSValueConst*) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  if (!inst) return JS_NewString(ctx, "");
  /* host of the document (cookie jar matches by host); HttpOnly cookies are
   * not visible to scripts, Secure cookies are shown on https pages only */
  std::string sch, host, port, path;
  url_split(inst->final_url, &sch, &host, &port, &path);
  std::string v = inst->jar.get(host, sch == "https", true);
  return JS_NewStringLen(ctx, v.c_str(), v.size());
}

JSValue js_cookie_set(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  if (!inst || argc < 1) return JS_UNDEFINED;
  const char* v = JS_ToCString(ctx, argv[0]);
  if (v && *v) {
    std::string sch, host, port, path;
    url_split(inst->final_url, &sch, &host, &port, &path);
    inst->jar.store(host, v, true);
  }
  if (v) JS_FreeCString(ctx, v);
  return JS_UNDEFINED;
}

JSValue js_navigate_to(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  const char* u = argc > 0 ? JS_ToCString(ctx, argv[0]) : nullptr;
  if (inst && u && *u) {
    std::string cur_url;
    { std::lock_guard<std::mutex> lk(inst->mtx); cur_url = inst->final_url; }
    std::string target = url_resolve(cur_url, u);
    /* javascript:/data: are not page loads; refuse them as document targets.
     * blob: may only be navigated to from a blob: page (a web page must not
     * turn its own script into a document), and internal browser: pages are
     * reachable from JS only from the settings document itself. Scheme
     * checks are case-insensitive. */
    std::string target_sch = url_scheme_lower(target);
    std::string cur_sch = url_scheme_lower(cur_url);
    bool bad = url_nav_scheme_blocked(target_sch, cur_sch, ctx_is_settings_page(ctx));
    for (unsigned char ch : target)
      if (ch < 0x20 || ch == 0x7f) bad = true;
    if (bad) {
      JS_FreeCString(ctx, u);
      return JS_UNDEFINED;
    }
    /* a stack trace per navigation is expensive: only when debugging */
    if (getenv("SQRL_DBG_NAV")) {
      JSValue st;
      { PerfScope jsp(g_perf.js_us, perf_js_depth());
        st = JS_Eval(ctx, "new Error().stack", 17, "<navstack>", JS_EVAL_TYPE_GLOBAL);
      }
      const char* stk = JS_IsException(st) ? "(?)" : JS_ToCString(ctx, st);
      engine_log(1, "[js] navigation to: %s\nstack: %s", target.c_str(), stk ? stk : "?");
      if (!JS_IsException(st)) JS_FreeCString(ctx, stk);
      JS_FreeValue(ctx, st);
    }
    std::lock_guard<std::mutex> nlk(inst->nav_mtx);
    inst->nav_request = target;
    inst->nav_pending = true;
  }
  if (u) JS_FreeCString(ctx, u);
  return JS_UNDEFINED;
}

/* history.pushState()/replaceState(): same-document URL update. Resolves
 * against the current URL, stores it as the document URL (so the address
 * bar, read via square_get_url(), and relative resolution follow it) and
 * returns the resolved URL for the prelude's location object. */
JSValue js_history_url(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  const char* u = argc > 0 ? JS_ToCString(ctx, argv[0]) : nullptr;
  if (!inst || !u || !*u || ctx_is_settings_page(ctx)) {
    if (u) JS_FreeCString(ctx, u);
    return JS_UNDEFINED;
  }
  std::string cur_url;
  { std::lock_guard<std::mutex> lk(inst->mtx); cur_url = inst->final_url; }
  std::string resolved = url_resolve(cur_url, u);
  JS_FreeCString(ctx, u);
  /* A page may only rewrite its URL inside its own origin. Letting it claim
   * another origin (or browser:/file:) would spoof the address bar and, since
   * fetch and localStorage derive the page origin from final_url, let the page
   * read that origin's data. An empty origin is opaque: it is never equal to
   * another empty origin, except for a same-scheme rewrite within the same
   * opaque class (e.g. data: -> data: path change) -- and never for the
   * privileged browser:/javascript: schemes. This is what stops a blob:/data:
   * page from pushState-ing itself to browser:settings. */
  std::string cur_origin = url_origin(cur_url);
  std::string new_origin = url_origin(resolved);
  std::string cur_sch = url_scheme_lower(cur_url);
  std::string new_sch = url_scheme_lower(resolved);
  bool same_origin = !cur_origin.empty() && cur_origin == new_origin;
  bool empty_same_scheme = cur_origin.empty() && new_origin.empty() &&
                           !cur_sch.empty() && cur_sch == new_sch &&
                           new_sch != "browser" && new_sch != "javascript";
  if (!same_origin && !empty_same_scheme) {
    return JS_NewStringLen(ctx, cur_url.c_str(), cur_url.size());
  }
  { std::lock_guard<std::mutex> lk(inst->mtx); inst->final_url = resolved; }
  if (inst->doc) inst->doc->base_url = resolved;
  return JS_NewStringLen(ctx, resolved.c_str(), resolved.size());
}

JSValue make_console(Instance* inst) {
  JSContext* ctx = inst->jctx;
  JSValue con = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, con, "log", JS_NewCFunction(ctx, js_console_log, "log", 1));
  JS_SetPropertyStr(ctx, con, "info", JS_NewCFunction(ctx, js_console_log, "info", 1));
  JS_SetPropertyStr(ctx, con, "warn", JS_NewCFunction(ctx, js_console_log, "warn", 1));
  JS_SetPropertyStr(ctx, con, "error", JS_NewCFunction(ctx, js_console_log, "error", 1));
  JS_SetPropertyStr(ctx, con, "debug", JS_NewCFunction(ctx, js_console_log, "debug", 1));
  JS_SetPropertyStr(ctx, con, "trace", JS_NewCFunction(ctx, js_console_log, "trace", 1));
  JS_SetPropertyStr(ctx, con, "table", JS_NewCFunction(ctx, js_console_log, "table", 1));
  JS_SetPropertyStr(ctx, con, "dir", JS_NewCFunction(ctx, js_console_log, "dir", 1));
  return con;
}

/* finish a fetch that never reaches the network: resolves the promise with
 * an error. Unlike fetch_sync these calls are refused before any socket is
 * opened (file access, private addresses, bad schemes). */
static JSValue fetch_reject_early(JSContext* ctx, Instance* inst, JSValueConst cb,
                                  const std::string& err) {
  /* The queue is hard-bounded here as well as at real fetch sites: a page
   * looping invalid fetch() calls in one task allocates nothing per call
   * once the cap is reached (dropped rejections simply never settle). */
  {
    std::lock_guard<std::mutex> lk(inst->js_mtx);
    if (inst->fetches.size() >= 64) return JS_UNDEFINED;
  }
  auto task = std::make_shared<PendingFetch>();
  task->callback = JS_DupValue(ctx, cb);
  task->status = 0;
  task->err = err;
  task->done = true;
  {
    std::lock_guard<std::mutex> lk(inst->js_mtx);
    if (inst->fetches.size() < 64) inst->fetches.push_back(task);
  }
  return JS_UNDEFINED;
}

JSValue js_fetch_start(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  const char* urlc = argc > 0 ? JS_ToCString(ctx, argv[0]) : nullptr;
  if (!urlc) return JS_ThrowTypeError(ctx, "fetch(url)");
  std::string url = urlc;
  JS_FreeCString(ctx, urlc);
  JSValueConst cb = argc > 1 ? argv[1] : JS_UNDEFINED;
  uint32_t signal_id = 0;
  if (argc > 2 && JS_ToUint32(ctx, &signal_id, argv[2]) < 0) return JS_EXCEPTION;
  std::string doc_url;
  {
    /* the page thread rewrites final_url under this lock on navigation */
    std::lock_guard<std::mutex> lk(inst->mtx);
    doc_url = inst->final_url;
  }
  if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0 &&
      url.rfind("file:", 0) != 0 && url.rfind("data:", 0) != 0)
    url = url_resolve(doc_url, url);

  /* control characters would be written into the request headers verbatim
   * (CR/LF = header injection), so refuse them outright */
  for (unsigned char ch : url)
    if (ch < 0x20 || ch == 0x7f)
      return fetch_reject_early(ctx, inst, cb, "invalid URL");

  std::string tsch, thost, tport, tpath;
  if (!url_split(url, &tsch, &thost, &tport, &tpath))
    return fetch_reject_early(ctx, inst, cb, "unsupported URL");
  for (auto& c : tsch) c = (char)tolower((unsigned char)c);
  if (tsch != "http" && tsch != "https" && tsch != "file" && tsch != "data")
    return fetch_reject_early(ctx, inst, cb, "unsupported URL scheme");
  std::string doc_prefix = doc_url.substr(0, std::min<size_t>(doc_url.size(), 5));
  for (auto& c : doc_prefix) c = (char)tolower((unsigned char)c);
  bool doc_is_file = doc_prefix == "file:";
  /* Local files are readable only by pages that are themselves local files.
   * A remote page could otherwise read any file the user can read. */
  if (tsch == "file" && !doc_is_file)
    return fetch_reject_early(ctx, inst, cb, "local file access is blocked for web pages");
  std::string doc_origin = url_origin(doc_url);
  /* A public web page must not reach loopback / LAN services on the user's
   * machine. Pages that are themselves served from a local address may. */
  bool doc_is_private = false;
  {
    std::string dsch, dhost, dport, dpq;
    if (url_split(doc_url, &dsch, &dhost, &dport, &dpq)) doc_is_private = url_is_private_host(dhost);
  }
  if (!doc_is_file && !doc_is_private && (tsch == "http" || tsch == "https") &&
      url_origin(url) != doc_origin && url_is_private_host(thost))
    return fetch_reject_early(ctx, inst, cb, "request to a local address is blocked");

  /* cap outstanding requests so a page cannot flood the worker pool */
  {
    bool too_many = false;
    {
      std::lock_guard<std::mutex> lk(inst->js_mtx);
      too_many = inst->fetches.size() >= 64;
    }
    if (too_many) return fetch_reject_early(ctx, inst, cb, "too many pending requests");
  }

  auto task = std::make_shared<PendingFetch>();
  task->callback = JS_DupValue(ctx, cb);
  task->signal_id = signal_id;
  inst->loading++;
  Instance* capt = inst;
  std::string u = url;
  bool doc_file = doc_is_file, doc_private = doc_is_private;
  {
    std::lock_guard<std::mutex> lk(inst->js_mtx);
    inst->fetches.push_back(task);
    if (signal_id) inst->fetch_signals[signal_id].push_back(task);
  }
  capt->pool.submit([capt, u, doc_origin, task, doc_file, doc_private]() {
    HttpResult r = fetch_sync(capt, u, "fetch", !doc_file && !doc_private,
                              &task->cancelled);
    std::string err = r.err;
    std::vector<uint8_t> body = std::move(r.body);
    int status = r.status;
    /* A redirect can point at a local service. The resolved-IP guard in the
     * socket layer already rejects every hop that resolves non-public; the
     * hostname-string check on the final URL below is defense in depth. */
    if (err.empty() && r.ok && !doc_file && !doc_private) {
      std::string fsch, fhost, fport, fpq;
      if (url_split(r.final_url.empty() ? u : r.final_url, &fsch, &fhost, &fport, &fpq) &&
          url_is_private_host(fhost)) {
        body.clear();
        status = 0;
        err = "request to a local address is blocked";
      }
    }
    /* Same-origin policy: a response from another origin is readable only
     * when it carries a matching Access-Control-Allow-Origin header. */
    if (err.empty() && r.ok) {
      std::string final_origin = url_origin(r.final_url.empty() ? u : r.final_url);
      if (!final_origin.empty() && final_origin != doc_origin) {
        std::string acao = trim(r.header("access-control-allow-origin"));
        if (acao != "*" && acao != doc_origin) {
          body.clear();
          status = 0;
          err = "blocked by CORS policy";
        }
      }
    }
    {
      std::lock_guard<std::mutex> lk(capt->js_mtx);
      task->status = status;
      task->err = err;
      task->body = std::move(body);
      task->done = true;
      if (task->signal_id) {
        auto it = capt->fetch_signals.find(task->signal_id);
        if (it != capt->fetch_signals.end()) {
          auto& tasks = it->second;
          tasks.erase(std::remove_if(tasks.begin(), tasks.end(), [&](const auto& weak) {
            auto pending = weak.lock();
            return !pending || pending.get() == task.get();
          }), tasks.end());
          if (tasks.empty()) capt->fetch_signals.erase(it);
        }
      }
    }
    capt->loading--;
  });
  return JS_UNDEFINED;
}

JSValue js_fetch_cancel(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  uint32_t signal_id = 0;
  if (!inst || argc < 1 || JS_ToUint32(ctx, &signal_id, argv[0]) < 0)
    return JS_UNDEFINED;
  if (!signal_id) return JS_UNDEFINED;
  std::lock_guard<std::mutex> lk(inst->js_mtx);
  auto it = inst->fetch_signals.find(signal_id);
  if (it != inst->fetch_signals.end()) {
    for (auto& weak : it->second)
      if (auto task = weak.lock()) task->cancelled = true;
    inst->fetch_signals.erase(it);
  }
  return JS_UNDEFINED;
}


} /* namespace sqrl */

using namespace sqrl;
static Instance* as_inst(square_instance* p) { return (Instance*)p; }

/* Host input arrives in output/device pixels. Hit testing, selection and
 * scrollbar interactions run in layout CSS pixels, so undo the pinch
 * transform (ZoomViewport) and the non-pinch viewport scale. */
static void output_to_layout(Instance* inst, float x, float y, float* lx, float* ly) {
  if (!inst) {
    if (lx) *lx = x;
    if (ly) *ly = y;
    return;
  }
  std::lock_guard<std::mutex> lk(inst->mtx);
  float vs = inst->viewport.viewport_scale();
  if (!(vs > 0.0f)) vs = 1.0f;
  if (lx) *lx = inst->zoom_vp.inverse_x(x) / vs;
  if (ly) *ly = inst->zoom_vp.inverse_y(y) / vs;
}

static int scrollbar_hit_layout_x(Instance* inst, float layout_x) {
  if (!inst || !inst->doc || !inst->root_box) return 0;
  float ty = 0, th = 0;
  float w = scrollbar_metrics(inst->doc, (float)inst->vh, (float)inst->page_h,
                              (float)inst->scroll_y, &ty, &th);
  if (w <= 0) return 0;
  return layout_x >= (float)inst->vw - w ? 1 : 0;
}

square_instance* square_create(void) {
  net_init();
  Instance* inst = new Instance();
  set_state_public(inst, SQ_STATE_IDLE, 0, "");
  return (square_instance*)inst;
}

void square_destroy(square_instance* p) {
  Instance* inst = as_inst(p);
  if (!inst) return;
  inst->destroying = true;
  inst->cancel = true;
  /* Join the navigation thread first: it owns any in-flight join/start of
   * page_thread (serialized by page_thread_mtx). Joining nav_thread without
   * holding either mutex it may need avoids deadlock, and once both joins
   * return no thread can touch inst before it is deleted below. */
  {
    std::lock_guard<std::mutex> lk(inst->nav_thread_mtx);
    if (inst->nav_thread.joinable()) inst->nav_thread.join();
  }
  {
    std::lock_guard<std::mutex> lk(inst->page_thread_mtx);
    if (inst->page_thread.joinable()) inst->page_thread.join();
  }
  /* Drain pool workers before freeing any JS state or member: they capture
   * this Instance* and a shared_ptr<PendingFetch> and lock js_mtx to publish
   * results. ThreadPool's destructor would wait too, but members declared
   * after the pool (js_mtx, fetches) are destroyed before it. */
  inst->pool.wait_idle();
  /* Fetch workers submit decode jobs before finishing, so drain the decode
   * pool only after the fetch pool is idle. */
  inst->decode_pool.wait_idle();
  /* free JS values first, then context, then runtime */
  if (inst->jctx) {
    for (auto& t : inst->timers) JS_FreeValue(inst->jctx, t.fn);
    inst->timers.clear();
    for (auto& [id, fn] : inst->raf_map) JS_FreeValue(inst->jctx, fn);
    inst->raf_map.clear();
    {
      std::lock_guard<std::mutex> lk(inst->js_mtx);
      for (auto& f : inst->fetches) {
        if (f) {
          f->cancelled = true;
          JS_FreeValue(inst->jctx, f->callback);
        }
      }
      inst->fetches.clear(); /* workers (already drained) held shared_ptrs */
      inst->fetch_signals.clear();
    }
    for (auto& rv : inst->pending_rejections) JS_FreeValue(inst->jctx, rv);
    inst->pending_rejections.clear();
    JS_FreeContext(inst->jctx);
    inst->jctx = nullptr;
  }
  if (inst->rt) {
    JS_RunGC(inst->rt);
    JS_FreeRuntime(inst->rt);
    inst->rt = nullptr;
  }
  discard_document_state(inst);
  {
    std::lock_guard<std::mutex> plk(inst->paint_mtx);
    inst->latest.free_pix();
    inst->layout_surface.free_pix();
  }
  inst->images.clear();
  delete inst;
}

void square_set_viewport(square_instance* p, int width, int height) {
  Instance* inst = as_inst(p);
  if (!inst || width <= 0 || height <= 0) return;
  bool changed = false;
  {
    std::lock_guard<std::mutex> lk(inst->mtx);
    std::lock_guard<std::mutex> plk(inst->paint_mtx);
    int old_dw = inst->viewport.device_width_px();
    int old_dh = inst->viewport.device_height_px();
    int old_vw = inst->vw, old_vh = inst->vh;
    inst->viewport.set_device_size((float)width, (float)height);
    int dw = inst->viewport.device_width_px();
    int dh = inst->viewport.device_height_px();
    inst->zoom_vp.resize_unscaled_viewport((float)dw, (float)dh);
    inst->vw = inst->viewport.layout_width_px();
    inst->vh = inst->viewport.layout_height_px();
    changed = old_dw != dw || old_dh != dh || old_vw != inst->vw || old_vh != inst->vh;
  }
  if (changed) {
    if (inst->doc) inst->dirty = true;
    inst->frame_version.fetch_add(1, std::memory_order_release);
    inst->visual_update_pending.store(true, std::memory_order_relaxed);
  }
}

void square_get_viewport(square_instance* p, int* out_w, int* out_h) {
  Instance* inst = as_inst(p);
  if (!inst) return;
  std::lock_guard<std::mutex> lk(inst->mtx);
  if (out_w) *out_w = inst->vw;
  if (out_h) *out_h = inst->vh;
}

void square_set_hidpi_scale_factor(square_instance* p, float scale_factor) {
  Instance* inst = as_inst(p);
  if (!inst) return;
  bool changed = false;
  {
    std::lock_guard<std::mutex> lk(inst->mtx);
    std::lock_guard<std::mutex> plk(inst->paint_mtx);
    float old_hidpi = inst->viewport.hidpi_scale_factor();
    int old_vw = inst->vw, old_vh = inst->vh;
    inst->viewport.set_hidpi_scale_factor(scale_factor);
    int dw = inst->viewport.device_width_px();
    int dh = inst->viewport.device_height_px();
    inst->zoom_vp.resize_unscaled_viewport((float)dw, (float)dh);
    inst->vw = inst->viewport.layout_width_px();
    inst->vh = inst->viewport.layout_height_px();
    changed = old_vw != inst->vw || old_vh != inst->vh ||
              std::fabs(inst->viewport.hidpi_scale_factor() - old_hidpi) > 1e-6f;
  }
  if (changed) {
    if (inst->doc) inst->dirty = true;
    inst->frame_version.fetch_add(1, std::memory_order_release);
    inst->visual_update_pending.store(true, std::memory_order_relaxed);
  }
}

float square_get_hidpi_scale_factor(square_instance* p) {
  Instance* inst = as_inst(p);
  if (!inst) return 1.0f;
  std::lock_guard<std::mutex> lk(inst->mtx);
  return inst->viewport.hidpi_scale_factor();
}

float square_get_device_pixel_ratio(square_instance* p) {
  Instance* inst = as_inst(p);
  if (!inst) return 1.0f;
  std::lock_guard<std::mutex> lk(inst->mtx);
  return inst->viewport.device_pixel_ratio();
}

void square_set_page_zoom(square_instance* p, float zoom) {
  Instance* inst = as_inst(p);
  if (!inst) return;
  bool changed = false;
  {
    std::lock_guard<std::mutex> lk(inst->mtx);
    std::lock_guard<std::mutex> plk(inst->paint_mtx);
    if (inst->viewport.set_page_zoom(zoom)) {
      inst->vw = inst->viewport.layout_width_px();
      inst->vh = inst->viewport.layout_height_px();
      changed = true;
    }
  }
  if (changed) {
    if (inst->doc) inst->dirty = true;
    inst->frame_version.fetch_add(1, std::memory_order_release);
    inst->visual_update_pending.store(true, std::memory_order_relaxed);
  }
}

float square_get_page_zoom(square_instance* p) {
  Instance* inst = as_inst(p);
  if (!inst) return 1.0f;
  std::lock_guard<std::mutex> lk(inst->mtx);
  return inst->viewport.page_zoom();
}

static void apply_pinch_zoom_locked(Instance* inst, float target, float center_x,
                                    float center_y) {
  float maxz = inst->viewport.max_pinch_zoom();
  if (!inst->viewport.user_scalable()) maxz = 1.0f;
  if (!(maxz >= 1.0f)) maxz = 1.0f;
  if (!std::isfinite(target)) target = 1.0f;
  if (target < 1.0f) target = 1.0f;
  if (target > maxz) target = maxz;
  if (target <= 1.0f + 1e-4f)
    inst->zoom_vp.reset();
  else
    inst->zoom_vp.set_zoom(target, center_x, center_y);
}

static bool pinch_changed(const Instance* inst, float old_scale, float old_tx,
                          float old_ty) {
  return std::fabs(inst->zoom_vp.zoom_factor() - old_scale) > 1e-5f ||
         std::fabs(inst->zoom_vp.offset_x() - old_tx) > 1e-3f ||
         std::fabs(inst->zoom_vp.offset_y() - old_ty) > 1e-3f;
}

static void finish_pinch_locked(Instance* inst, bool changed) {
  if (!changed) return;
  composite_locked(inst);
  inst->frame_version.fetch_add(1, std::memory_order_release);
  inst->visual_update_pending.store(true, std::memory_order_relaxed);
}

void square_set_pinch_zoom(square_instance* p, float zoom, float center_x,
                           float center_y) {
  Instance* inst = as_inst(p);
  if (!inst) return;
  std::lock_guard<std::mutex> lk(inst->mtx);
  std::lock_guard<std::mutex> plk(inst->paint_mtx);
  float os = inst->zoom_vp.zoom_factor();
  float ox = inst->zoom_vp.offset_x();
  float oy = inst->zoom_vp.offset_y();
  apply_pinch_zoom_locked(inst, zoom, center_x, center_y);
  finish_pinch_locked(inst, pinch_changed(inst, os, ox, oy));
}

void square_pinch_zoom_by(square_instance* p, float magnification, float center_x,
                          float center_y) {
  Instance* inst = as_inst(p);
  if (!inst) return;
  if (!std::isfinite(magnification) || magnification <= 0.0f) return;
  std::lock_guard<std::mutex> lk(inst->mtx);
  std::lock_guard<std::mutex> plk(inst->paint_mtx);
  float os = inst->zoom_vp.zoom_factor();
  float ox = inst->zoom_vp.offset_x();
  float oy = inst->zoom_vp.offset_y();
  float target = os * magnification;
  apply_pinch_zoom_locked(inst, target, center_x, center_y);
  finish_pinch_locked(inst, pinch_changed(inst, os, ox, oy));
}

void square_reset_pinch_zoom(square_instance* p) {
  Instance* inst = as_inst(p);
  if (!inst) return;
  std::lock_guard<std::mutex> lk(inst->mtx);
  std::lock_guard<std::mutex> plk(inst->paint_mtx);
  float os = inst->zoom_vp.zoom_factor();
  float ox = inst->zoom_vp.offset_x();
  float oy = inst->zoom_vp.offset_y();
  inst->zoom_vp.reset();
  finish_pinch_locked(inst, pinch_changed(inst, os, ox, oy));
}

void square_pinch_pan(square_instance* p, float dx, float dy, float* remaining_x,
                      float* remaining_y) {
  Instance* inst = as_inst(p);
  if (!inst) {
    if (remaining_x) *remaining_x = dx;
    if (remaining_y) *remaining_y = dy;
    return;
  }
  float rx = dx, ry = dy;
  bool changed = false;
  {
    std::lock_guard<std::mutex> lk(inst->mtx);
    std::lock_guard<std::mutex> plk(inst->paint_mtx);
    float os = inst->zoom_vp.zoom_factor();
    float ox = inst->zoom_vp.offset_x();
    float oy = inst->zoom_vp.offset_y();
    inst->zoom_vp.pan_with_device_scroll(dx, dy, &rx, &ry);
    changed = pinch_changed(inst, os, ox, oy);
    finish_pinch_locked(inst, changed);
  }
  if (remaining_x) *remaining_x = rx;
  if (remaining_y) *remaining_y = ry;
}

void square_get_visual_viewport(square_instance* p, square_visual_viewport* out) {
  if (!out) return;
  memset(out, 0, sizeof(*out));
  Instance* inst = as_inst(p);
  if (!inst) return;
  ViewportState vps;
  viewport_state_snapshot(inst, &vps);
  out->offset_left = vps.vv_offset_left;
  out->offset_top = vps.vv_offset_top;
  out->width = vps.vv_width;
  out->height = vps.vv_height;
  out->page_left = vps.vv_page_left;
  out->page_top = vps.vv_page_top;
  out->scale = vps.vv_scale;
  out->device_pixel_ratio = vps.vv_dpr;
}

void square_set_user_agent(square_instance* p, const char* ua) {
  Instance* inst = as_inst(p);
  if (inst && ua) inst->ua = ua;
}

void square_set_log_callback(square_instance* p, square_log_fn fn, void* ud) {
  std::lock_guard<std::mutex> lk(g_log_mtx);
  g_log_fn = fn;
  g_log_ud = ud;
}

void square_set_state_callback(square_instance* p, square_state_fn fn, void* ud) {
  Instance* inst = as_inst(p);
  if (!inst) return;
  inst->state_fn = fn;
  inst->state_ud = ud;
}

void square_set_setting(square_instance* p, const char* key, const char* value) {
  (void)p;
  if (!key) return;
  settings_set(key, value ? value : "");
}

const char* square_get_setting(square_instance* p, const char* key) {
  (void)p;
  static thread_local std::string out;
  out = key ? settings_get(key) : std::string();
  return out.c_str();
}

int square_get_thread_count(square_instance* p) {
  Instance* inst = as_inst(p);
  return inst ? inst->pool.thread_count() : 0;
}

void square_get_debug_stats(square_instance* p, square_debug_stats* out) {
  if (!out) return;
  memset(out, 0, sizeof(*out));
  if (!perf_debug_enabled()) return;
  Instance* inst = as_inst(p);
  if (!inst) return;
  out->nav_gen = g_perf.nav_gen.load(std::memory_order_relaxed);
  out->frames_painted = g_perf.frames.load(std::memory_order_relaxed);
  out->frame_time_us = g_perf.frame_us.load(std::memory_order_relaxed);
  out->frame_time_max_us = g_perf.frame_max_us.exchange(0, std::memory_order_relaxed);
  out->layout_time_us = g_perf.layout_us.load(std::memory_order_relaxed);
  out->paint_time_us = g_perf.paint_us.load(std::memory_order_relaxed);
  out->js_time_us = g_perf.js_us.load(std::memory_order_relaxed);
  out->html_parse_us = g_perf.html_parse_us.load(std::memory_order_relaxed);
  out->css_parse_us = g_perf.css_parse_us.load(std::memory_order_relaxed);
  out->html_bytes_parsed = g_perf.html_bytes.load(std::memory_order_relaxed);
  out->css_bytes_parsed = g_perf.css_bytes.load(std::memory_order_relaxed);
  uint64_t nav_start = g_perf.nav_start_us.load(std::memory_order_relaxed);
  auto rel = [nav_start](const std::atomic<uint64_t>& v) -> uint64_t {
    uint64_t t = v.load(std::memory_order_relaxed);
    if (!t || !nav_start) return 0;
    return t <= nav_start ? 1 : t - nav_start;
  };
  out->doc_loaded_us = rel(g_perf.doc_loaded_us);
  out->parsed_us = rel(g_perf.parsed_us);
  out->styles_us = rel(g_perf.styles_us);
  out->first_paint_us = rel(g_perf.first_paint_us);
  out->dcl_us = rel(g_perf.dcl_us);
  out->load_us = rel(g_perf.load_us);
  out->ready_us = rel(g_perf.ready_us);
  int32_t nodes = 0, elements = 0;
  {
    std::unique_lock<std::recursive_mutex> dlk(inst->doc_mtx, std::try_to_lock);
    if (dlk.owns_lock()) {
      Document* doc = nullptr;
      { std::lock_guard<std::mutex> lk(inst->mtx); doc = inst->doc; }
      if (doc && doc->root) {
        std::vector<Node*> stack;
        stack.push_back(doc->root);
        while (!stack.empty()) {
          Node* n = stack.back();
          stack.pop_back();
          if (!n) continue;
          nodes++;
          if (n->type == N_ELEMENT) elements++;
          for (Node* c : n->children) stack.push_back(c);
        }
      }
      g_perf.dom_nodes.store((uint64_t)nodes, std::memory_order_relaxed);
      g_perf.dom_elements.store((uint64_t)elements, std::memory_order_relaxed);
    } else {
      nodes = (int32_t)g_perf.dom_nodes.load(std::memory_order_relaxed);
      elements = (int32_t)g_perf.dom_elements.load(std::memory_order_relaxed);
    }
  }
  out->dom_nodes = nodes;
  out->dom_elements = elements;
}

uint64_t square_get_frame_version(square_instance* p) {
  Instance* inst = as_inst(p);
  return inst ? inst->frame_version.load(std::memory_order_acquire) : 0;
}

/* page thread runs with a large stack: JS<->binding recursion can go deep */
struct StackThreadWrapper {
  std::function<void()> fn;
  static void* entry(void* self) {
    StackThreadWrapper* w = (StackThreadWrapper*)self;
    w->fn();
    delete w;
    return nullptr;
  }
};
#ifdef _WIN32
static DWORD WINAPI stack_thread_entry(LPVOID self) {
  return (DWORD)(uintptr_t)StackThreadWrapper::entry(self);
}
static void run_with_big_stack(std::function<void()> fn, std::thread& out) {
  StackThreadWrapper* w = new StackThreadWrapper{std::move(fn)};
  HANDLE h = CreateThread(nullptr, 64ull * 1024 * 1024, stack_thread_entry, w, 0, nullptr);
  if (!h) {
    /* Never drop the work silently: a failed big-stack thread would leave
     * the tab permanently IDLE with no log. Fall back to a regular thread. */
    engine_log(2, "[engine] big-stack CreateThread failed (%lu), using default stack",
               (unsigned long)GetLastError());
    std::function<void()> local = std::move(w->fn);
    delete w;
    out = std::thread(std::move(local));
    return;
  }
  out = std::thread([h]() { WaitForSingleObject(h, INFINITE); CloseHandle(h); });
}
#else
static void* stack_thread_posix(void* self) { return StackThreadWrapper::entry(self); }
static void run_with_big_stack(std::function<void()> fn, std::thread& out) {
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 64ull * 1024 * 1024);
  StackThreadWrapper* w = new StackThreadWrapper{std::move(fn)};
  pthread_t tid;
  if (pthread_create(&tid, &attr, stack_thread_posix, w) != 0) {
    engine_log(2, "[engine] big-stack pthread_create failed, using default stack");
    pthread_attr_destroy(&attr);
    std::function<void()> local = std::move(w->fn);
    delete w;
    out = std::thread(std::move(local));
    return;
  }
  pthread_attr_destroy(&attr);
  out = std::thread([tid]() { void* r; pthread_join(tid, &r); (void)r; });
}
#endif

/* An allocation failure (or any other escaping C++ exception) on the page
 * thread used to reach terminate() and kill the whole process. Report it as
 * a failed load instead. */
static void run_page_thread(Instance* inst, std::function<void()> fn, std::thread& out) {
  run_with_big_stack([inst, fn = std::move(fn)]() {
    try {
      fn();
    } catch (const std::bad_alloc&) {
      engine_log(3, "[engine] out of memory while loading a page");
      set_state_public(inst, SQ_STATE_ERROR, 0, "out of memory");
    } catch (const std::exception& e) {
      engine_log(3, "[engine] page thread exception: %s", e.what());
      set_state_public(inst, SQ_STATE_ERROR, 0, e.what());
    }
  }, out);
}

static void show_loading_placeholder(Instance* inst);

void sqrl::discard_document_state(Instance* inst) {
  if (!inst) return;
  std::lock_guard<std::recursive_mutex> doclk(inst->doc_mtx);
  std::lock_guard<std::mutex> lk(inst->mtx);
  if (inst->doc) {
    font_clear_webfaces(inst->doc->font_scope_id);
    transitions_forget(inst->doc);
  }
  if (inst->root_box) {
    free_box_tree(inst->root_box);
    inst->root_box = nullptr;
  }
  delete inst->doc;
  inst->doc = nullptr;
  inst->document_node = nullptr;
  for (Node* n : inst->graveyard) node_free(n);
  inst->graveyard.clear();
}

static void page_thread_entry(Instance* inst, std::string url, bool as_html) {
  g_focus_node = nullptr; /* new document: drop :focus */
  /* this entry path never grants the settings capability (only page_main's
   * native browser:settings branch does); drop any stale grant */
  inst->settings_trusted = false;
  if (as_html) {
    discard_document_state(inst);
    perf_note_nav_start();
    /* build a fake document from html string */
    { std::lock_guard<std::mutex> lk(inst->mtx);
      inst->final_url = url.empty() ? "file:///local.html" : url; }
    std::string html_snapshot;
    { std::lock_guard<std::mutex> lk(inst->mtx); html_snapshot = inst->pending_html; }
    perf_milestone(g_perf.doc_loaded_us);
    inst->doc = html_parse_document(html_snapshot);
    if (!inst->doc) {
      engine_log(3, "parse failed: document could not be created");
      set_state_public(inst, SQ_STATE_ERROR, 0, "document parse failed");
      return;
    }
    inst->doc->font_scope_id = font_new_scope();
    apply_document_viewport_meta(inst, inst->doc);
    perf_milestone(g_perf.parsed_us);
    inst->doc->base_url = inst->final_url;
    inst->images.clear();
    inst->images.set_base_url(inst->final_url);
    install_image_fetch_hook(inst);
    { std::lock_guard<std::mutex> lk(inst->mtx); inst->page_title = inst->doc->title; }
    set_state_public(inst, SQ_STATE_DOCUMENT, 0.2f, "parsed");
    /* styles inline only */
    std::function<void(Node*)> scan = [&](Node* n) {
      if (n->type == N_ELEMENT && n->tag == "style")
        for (Node* c : n->children)
          if (c->type == N_TEXT) css_parse_stylesheet(c->data, &inst->doc->sheet, inst->vw, inst->vh);
      for (Node* c : n->children) scan(c);
    };
    if (inst->doc->root) scan(inst->doc->root);
    perf_milestone(g_perf.styles_us);
    { std::lock_guard<std::recursive_mutex> lk(inst->doc_mtx); refresh_page(inst); }
    /* images async */
    std::unordered_set<std::string> img_urls;
    std::function<void(Node*)> scan_imgs = [&](Node* n) {
      if (n->type == N_ELEMENT && n->tag == "img") {
        const std::string* src = n->attr("src");
        if (src && !src->empty() && src->rfind("data:", 0) != 0)
          img_urls.insert(inst->images.resolve(*src));
      }
      for (Node* c : n->children) scan_imgs(c);
    };
    if (inst->doc->root) scan_imgs(inst->doc->root);
    for (const auto& iu : img_urls) request_image_fetch(inst, iu);
    /* still run JS if present */
    set_state_public(inst, SQ_STATE_ASSETS, 0.6f, "assets");
    double last = now_ms();
    while (!inst->cancel) {
      {
        std::lock_guard<std::recursive_mutex> lk(inst->doc_mtx);
        if (inst->dirty) refresh_page(inst);
        if (inst->loading <= 0 && now_ms() - last > 400) {
          refresh_page(inst);
          set_state_public(inst, SQ_STATE_READY, 1.f, "ready");
        }
      }
      if (inst->state == SQ_STATE_READY && inst->loading <= 0 && !inst->dirty)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      else
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
    return;
  }
  /* page loop: navigate in-place when a link click requested a new URL */
  std::string cur = url;
  for (int hop = 0; hop < 64; hop++) {
    engine_log(1, "[engine] page thread loading %.120s", cur.c_str());
    show_loading_placeholder(inst);
    page_main(inst, cur);
    if (inst->cancel) break;
    std::string next;
    {
      std::lock_guard<std::mutex> nlk(inst->nav_mtx);
      if (inst->nav_pending) {
        next = inst->nav_request;
        inst->nav_request.clear();
        inst->nav_pending = false;
      }
    }
    if (next.empty()) break;
    /* guard: a page that hard-reloads itself endlessly (broken polyfill),
     * allow at most 2 consecutive same-URL hops */
    if (next == cur) {
      inst->same_url_hops++;
      if (inst->same_url_hops >= 2) {
        engine_log(2, "[nav] same-URL reload loop detected, stopping");
        inst->nav_pending = false;
        break;
      }
    } else {
      inst->same_url_hops = 0;
    }
    /* reset per-page state and tear down the previous JS runtime.
     * doc_mtx is held so the UI thread cannot enter a JS binding or hit-test
     * the old tree while the context and boxes are being freed (that race is
     * what a click during a redirect could hit). */
    std::lock_guard<std::recursive_mutex> doclk(inst->doc_mtx);
    inst->cancel = false;
    inst->dirty = false;
    inst->loading = 0;
    {
      std::lock_guard<std::mutex> lk(inst->js_mtx);
      inst->click_queue.clear();
      /* release JS-held refs BEFORE freeing the context/runtime */
      for (auto& t : inst->timers) JS_FreeValue(inst->jctx, t.fn);
      for (auto& v : inst->raf_queue) JS_FreeValue(inst->jctx, v);
      for (auto& kv : inst->raf_map) JS_FreeValue(inst->jctx, kv.second);
      /* Free each callback exactly once (here, or in pump_fetches for tasks
       * already popped). Do not delete the tasks: in-flight pool workers
       * hold shared_ptrs and will write their results into the orphaned
       * objects when they finish, long after this teardown. */
      for (auto& pf : inst->fetches) {
        if (pf) {
          pf->cancelled = true;
          JS_FreeValue(inst->jctx, pf->callback);
        }
      }
      inst->timers.clear();
      inst->fetches.clear();
      inst->fetch_signals.clear();
      for (auto& rv : inst->pending_rejections) JS_FreeValue(inst->jctx, rv);
      inst->pending_rejections.clear();
      inst->raf_queue.clear();
      inst->raf_map.clear();
      inst->js_ready = false;
      if (inst->jctx) {
        JS_FreeContext(inst->jctx);
        inst->jctx = nullptr;
      }
      if (inst->rt) {
        JS_RunGC(inst->rt);
        JS_FreeRuntime(inst->rt);
        inst->rt = nullptr;
      }
    }
    {
      std::lock_guard<std::mutex> lk(inst->node_registry_mtx);
      inst->node_registry.clear();
      inst->node_ids.clear();
      inst->next_node_id = 1;
    }
    g_hover_node = nullptr;
    for (Node* n : inst->graveyard) node_free(n);
    inst->graveyard.clear();
    if (inst->root_box) {
      free_box_tree(inst->root_box);
      inst->root_box = nullptr;
    }
    cur = next;
    inst->frame_version.fetch_add(1, std::memory_order_release);
  }
}

static void show_loading_placeholder(Instance* inst) {
  std::lock_guard<std::mutex> lk(inst->mtx);
  std::lock_guard<std::mutex> plk(inst->paint_mtx);
  if (inst->root_box) {
    free_box_tree(inst->root_box);
    inst->root_box = nullptr;
  }
  inst->page_h = inst->vh;
  inst->scroll_y = 0;
  /* Drop the previous document's layout pixels so a stray recomposite cannot
   * flash them at the new device/zoom scale. */
  inst->layout_surface.free_pix();
  int dw = inst->viewport.device_width_px();
  int dh = inst->viewport.device_height_px();
  if (dw <= 0 || dh <= 0) return;
  Surface& s = inst->latest;
  if (!s.pix || s.w != dw || s.h != dh) {
    s.free_pix();
    s.alloc(dw, dh);
  }
  if (!s.pix) return;
  const uint32_t bg = 0xFF202124u;
  for (int y = 0; y < s.h; y++) {
    uint32_t* row = s.row32(y);
    for (int x = 0; x < s.w; x++) row[x] = bg;
  }
  inst->frame_version.fetch_add(1, std::memory_order_release);
}

static void navigate_begin(Instance* inst, const std::function<void()>& start) {
  /* Runs on inst->nav_thread (a member thread, never detached): signal the
   * old page to exit, join it, then start the new page thread. The CALLING
   * (UI) thread never blocks on the old page exiting. square_destroy() sets
   * destroying and joins nav_thread before page_thread -- and long before
   * delete inst -- so this thread can neither touch a freed Instance nor
   * race a second join() on the same std::thread object. */
  if (!inst || inst->destroying.load()) return;
  if (inst->nav_busy.exchange(true)) return; /* a navigation is already in flight: drop */
  {
    std::lock_guard<std::mutex> lk(inst->nav_thread_mtx);
    if (inst->destroying.load()) { inst->nav_busy = false; return; }
    if (inst->nav_thread.joinable()) inst->nav_thread.join(); /* finished predecessor */
    inst->nav_thread = std::thread([inst, start]() {
      if (inst->destroying.load()) { inst->nav_busy = false; return; }
      inst->cancel = true;
      {
        std::lock_guard<std::mutex> lk(inst->page_thread_mtx);
        if (inst->page_thread.joinable()) inst->page_thread.join();
      }
      if (inst->destroying.load()) { inst->nav_busy = false; return; }
      inst->cancel = false;
      inst->dirty = false;
      inst->loading = 0;
      show_loading_placeholder(inst);
      if (inst->destroying.load()) { inst->nav_busy = false; return; }
      {
        std::lock_guard<std::mutex> lk(inst->page_thread_mtx);
        if (!inst->destroying.load()) start(); /* page_thread assign, serialized vs destroy's join */
      }
      inst->nav_busy = false;
    });
  }
}

static std::string normalize_input_url(const std::string& raw) {
  size_t b = raw.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return raw;
  size_t e = raw.find_last_not_of(" \t\r\n");
  std::string u = raw.substr(b, e - b + 1);
  std::string lower;
  for (char c : u) lower.push_back((char)tolower((unsigned char)c));
  { /* javascript: URLs never load as documents (address-bar self-XSS) */
    std::string cleaned;
    for (char c : lower)
      if (c != '\t' && c != '\n' && c != '\r') cleaned.push_back(c);
    if (cleaned.rfind("javascript:", 0) == 0) return "about:blank";
  }
  if (lower.rfind("http://", 0) == 0 || lower.rfind("https://", 0) == 0 ||
      lower.rfind("file://", 0) == 0 || lower.rfind("data:", 0) == 0 ||
      lower.rfind("about:", 0) == 0 || lower.rfind("blob:", 0) == 0 ||
      lower.rfind("browser:", 0) == 0)
    return u;
  size_t host_end = lower.find_first_of(":/?#");
  std::string host_lower = lower.substr(0, host_end == std::string::npos ? lower.size() : host_end);
  bool digits_only = !host_lower.empty();
  for (char c : host_lower)
    if (c != '.' && (c < '0' || c > '9')) { digits_only = false; break; }
  if (digits_only || host_lower == "localhost" ||
      host_lower.rfind("localhost:", 0) == 0 ||
      lower.rfind("::1", 0) == 0 || lower.rfind("[::1]", 0) == 0)
    return "http://" + u;
  if (host_lower.rfind("www.", 0) == 0) return "https://" + u;
  return "https://www." + u;
}

void square_load_url(square_instance* p, const char* url) {
  Instance* inst = as_inst(p);
  if (!inst || !url) return;
  std::string u = normalize_input_url(url);
  navigate_begin(inst, [inst, u]() {
    run_page_thread(inst, [inst, u]() { page_thread_entry(inst, u, false); }, inst->page_thread);
  });
}

namespace sqrl { Node* g_hover_node = nullptr; } /* :hover target (declared in square_internal.h) */
namespace sqrl { Node* g_focus_node = nullptr; } /* :focus target */
using sqrl::g_hover_node;

/* Iterative topmost-first hit test with an explicit heap stack: deeply
 * nested pages must not overflow the UI thread's (small) call stack.
 * Stage 0 pushes children (kids before out-of-flow, each in reverse paint
 * order via LIFO), stage 1 tests the box itself, stage 2 resumes a frag
 * whose inline-box subtree missed and yields the frag's fallback node. */
static Node* hit_test_box(Box* b, float x, float y) {
  if (!b) return nullptr;
  struct Frame { Box* box; int stage; Node* frag_fallback; };
  std::vector<Frame> stack;
  stack.push_back({b, 0, nullptr});
  while (!stack.empty()) {
    Frame fr = stack.back();
    stack.pop_back();
    if (fr.stage == 2) return fr.frag_fallback;
    Box* cur = fr.box;
    if (fr.stage == 0) {
      stack.push_back({cur, 1, nullptr});
      for (Box* o : cur->out_of_flow) stack.push_back({o, 0, nullptr});
      for (Box* k : cur->kids) stack.push_back({k, 0, nullptr});
      continue;
    }
    bool pushed_deep = false;
    for (size_t i = cur->frags.size(); i-- > 0;) {
      InlineFrag& f = cur->frags[i];
      if (f.kind == InlineFrag::F_BR) continue;
      const Rect* rr = f.kind == InlineFrag::F_TEXT ? nullptr : &f.rect;
      float rx = f.kind == InlineFrag::F_TEXT ? f.run.x : rr->x;
      float ry = f.kind == InlineFrag::F_TEXT ? f.run.y - f.run.size : rr->y;
      float rw = f.kind == InlineFrag::F_TEXT ? f.run.width : rr->w;
      float rh = f.kind == InlineFrag::F_TEXT ? f.run.size * 1.4f : rr->h;
      if (x >= rx && x < rx + rw && y >= ry && y < ry + rh) {
        if (f.kind == InlineFrag::F_BOX && f.box) {
          stack.push_back({cur, 2, f.node ? f.node : cur->node});
          stack.push_back({f.box, 0, nullptr});
          pushed_deep = true;
          break;
        }
        return f.node ? f.node : cur->node;
      }
    }
    if (pushed_deep) continue;
    if (x >= cur->x && x < cur->x + cur->w && y >= cur->y && y < cur->y + cur->h) return cur->node;
  }
  return nullptr;
}

static Node* hit_test_page(Instance* inst, float x, float y) {
  if (!inst->root_box) return nullptr;
  return hit_test_box(inst->root_box, x, y);
}

static bool hit_text_pos(Box* b, float px, float py, Node** tn, int* off) {
  if (!b) return false;
  /* iterative preorder (self frags, then kids, then out-of-flow) so deep
   * nesting cannot overflow the calling thread's stack */
  std::vector<Box*> stack{b};
  while (!stack.empty()) {
    Box* cur = stack.back();
    stack.pop_back();
    for (auto& f : cur->frags) {
      if (f.kind != InlineFrag::F_TEXT || !f.node || f.node->type != N_TEXT) continue;
      if (px >= f.rect.x && px <= f.rect.x + f.rect.w && py >= f.rect.y - 2 &&
          py <= f.rect.y + f.rect.h + 2) {
        std::vector<GlyphPos> g;
        if (f.run.font) font_shape(f.run.font, f.run.text.c_str(), f.run.spacing, &g, f.run.wspace);
        int k = 0;
        while (k < (int)g.size() && f.run.x + g[k].x < px) k++;
        if (k > (int)f.run.text.size()) k = (int)f.run.text.size();
        *tn = f.node;
        *off = (int)(f.run.src_off + (size_t)k);
        return true;
      }
    }
    for (size_t i = cur->out_of_flow.size(); i-- > 0;) stack.push_back(cur->out_of_flow[i]);
    for (size_t i = cur->kids.size(); i-- > 0;) stack.push_back(cur->kids[i]);
  }
  return false;
}

SQRL_API void square_send_mouse_move(square_instance* p, float x, float y) {
  Instance* inst = as_inst(p);
  if (!inst) return;
  std::lock_guard<std::recursive_mutex> doclk(inst->doc_mtx);
  float lx = x, ly = y;
  output_to_layout(inst, x, y, &lx, &ly);
  inst->mouse_x = lx;
  inst->mouse_y = ly;
  inst->mouse_valid = true;
  if (scrollbar_hit_layout_x(inst, lx)) {
    /* over the scrollbar: no page hover */
    if (g_hover_node) { g_hover_node = nullptr; inst->dirty = true; }
    return;
  }
  Node* hit = hit_test_page(inst, lx, ly + inst->scroll_y); /* screen y -> page y */
  if (inst->sel_dragging) {
    Node* tn = nullptr;
    int toff = 0;
    if (inst->root_box && hit_text_pos(inst->root_box, lx, ly + inst->scroll_y, &tn, &toff)) {
      if (tn != inst->sel.focus || toff != inst->sel.focus_off) {
        inst->sel.focus = tn;
        inst->sel.focus_off = toff;
        inst->sel_dirty = true;
      }
    }
  }
  /* Update :hover and mark the page dirty immediately (no timer tick). */
  event_set_hover(inst, hit);
}

SQRL_API void square_send_mouse_leave(square_instance* p) {
  Instance* inst = as_inst(p);
  if (!inst) return;
  std::lock_guard<std::recursive_mutex> doclk(inst->doc_mtx);
  inst->mouse_valid = false;
  if (g_hover_node) {
    g_hover_node = nullptr;
    inst->dirty = true;
  }
}

/* :hover and :focus must never point at a node that leaves the document:
 * the next style pass would read freed memory. Walk up from the target, so a
 * target deeper in the removed subtree is caught too. */
namespace sqrl {
void sqrl_forget_nodes(Node* removed) {
  if (!removed) return;
  for (Node* a = g_hover_node; a; a = a->parent)
    if (a == removed) { g_hover_node = nullptr; break; }
  for (Node* a = g_focus_node; a; a = a->parent)
    if (a == removed) { g_focus_node = nullptr; break; }
}

/* Free graveyard subtrees that nothing references any more: no JS wrapper
 * (node registry), no text-selection endpoint. Called from refresh_page
 * after relayout, when the rebuilt box tree no longer points at removed
 * nodes, so a repeatedly-removing page stays memory-bounded. Subtrees JS
 * still holds wrappers for are kept until navigation teardown. */
void sqrl_graveyard_sweep(Instance* inst) {
  if (!inst || inst->graveyard.size() <= 256) return;
  std::lock_guard<std::recursive_mutex> doclk(inst->doc_mtx);
  std::lock_guard<std::mutex> rlk(inst->node_registry_mtx);
  std::vector<Node*> keep;
  keep.reserve(inst->graveyard.size());
  for (Node* root : inst->graveyard) {
    bool referenced = false;
    std::vector<Node*> stack{root};
    while (!stack.empty() && !referenced) {
      Node* n = stack.back();
      stack.pop_back();
      if (!n) continue;
      if (n == inst->sel.anchor || n == inst->sel.focus) { referenced = true; break; }
      if (inst->node_ids.find(n) != inst->node_ids.end()) { referenced = true; break; }
      for (Node* c : n->children) stack.push_back(c);
    }
    if (referenced) keep.push_back(root);
    else node_free(root);
  }
  inst->graveyard.swap(keep);
}

static Instance* g_synth_inst = nullptr;   /* last synthetic pass */
static float g_synth_x = 0, g_synth_y = 0;
static int g_synth_hops = 0;

/* The synthetic mouse move: after a layout change under a still pointer, the
 * element at the pointer can be a different one. Re-run the hit test there and
 * move :hover, so the newly exposed element gets its hover style at once. */
void sqrl_refresh_hover(Instance* inst) {
  if (!inst || !inst->mouse_valid) return;
  /* A :hover rule that moves the element out from under the pointer can go
   * back and forth forever. Three hops per pointer position, then stop. */
  bool same_pos = g_synth_inst == inst && inst->mouse_x == g_synth_x && inst->mouse_y == g_synth_y;
  if (!same_pos) {
    g_synth_inst = inst;
    g_synth_x = inst->mouse_x;
    g_synth_y = inst->mouse_y;
    g_synth_hops = 0;
  }
  if (g_synth_hops >= 3) return;
  /* mouse_x/mouse_y are layout CSS px; use the internal helper so the
   * layout->device conversion of the public hit test is not re-applied. */
  if (scrollbar_hit_layout_x(inst, inst->mouse_x)) {
    if (g_hover_node) { g_hover_node = nullptr; inst->dirty = true; }
    return;
  }
  Node* hit = hit_test_page(inst, inst->mouse_x, inst->mouse_y + inst->scroll_y);
  if (event_set_hover(inst, hit)) g_synth_hops++;
}
} /* namespace sqrl */

SQRL_API int square_cursor_at(square_instance* p, float x, float y) {
  Instance* inst = as_inst(p);
  if (!inst) return 0;
  std::lock_guard<std::recursive_mutex> doclk(inst->doc_mtx);
  float lx = x, ly = y;
  output_to_layout(inst, x, y, &lx, &ly);
  if (scrollbar_hit_layout_x(inst, lx)) return 0;
  return event_cursor_at(inst, hit_test_page(inst, lx, ly + inst->scroll_y));
}

/* ev.preventDefault(), sets defaultPrevented on the event object (this);
 * a no-op while a passive listener is being invoked (set by dispatch) */
namespace sqrl {
static JSValue js_ev_prevent_default(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {
  JSValue p = JS_GetPropertyStr(ctx, this_val, "_passiveNow");
  bool passive = JS_ToBool(ctx, p) > 0;
  JS_FreeValue(ctx, p);
  if (!passive) JS_SetPropertyStr(ctx, this_val, "defaultPrevented", JS_TRUE);
  return JS_UNDEFINED;
}
/* ev.stopPropagation(), marks the event so propagation stops after the
 * current node's listeners finish */
static JSValue js_ev_stop_propagation(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {
  JS_SetPropertyStr(ctx, this_val, "_propagationStopped", JS_TRUE);
  return JS_UNDEFINED;
}
/* ev.stopImmediatePropagation(), also skips this node's remaining listeners */
static JSValue js_ev_stop_immediate_propagation(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {
  JS_SetPropertyStr(ctx, this_val, "_propagationStopped", JS_TRUE);
  JS_SetPropertyStr(ctx, this_val, "_immediateStopped", JS_TRUE);
  return JS_UNDEFINED;
}
} /* namespace sqrl */

/* fire click listeners on the JS thread. js_mtx guards only the queue itself;
 * it is never held while page JS runs, because a handler that calls
 * setTimeout/fetch/requestAnimationFrame would otherwise self-deadlock. */
namespace sqrl {
void fire_queued_clicks(Instance* inst) {
  std::vector<Instance::QueuedClick> q;
  {
    std::lock_guard<std::mutex> lk(inst->js_mtx);
    q.swap(inst->click_queue);
  }
  if (q.empty() || !inst->jctx) return;
  JSContext* ctx = inst->jctx;
  JSValue g = JS_GetGlobalObject(ctx);
  JSValue fn = JS_GetPropertyStr(ctx, g, "__sqDispatch");
  for (auto& c : q) {
    Node* n = nullptr;
    {
      std::lock_guard<std::mutex> lk(inst->node_registry_mtx);
      auto it = inst->node_registry.find(c.node_id);
      if (it != inst->node_registry.end()) n = it->second;
    }
    if (!n) continue;
    /* navigation target? (link href) */
    std::string nav;
    for (Node* cur = n; cur; cur = cur->parent) {
      if (cur->type == N_ELEMENT && cur->tag == "a") {
        const std::string* href = cur->attr("href");
        if (href && !href->empty() && url_scheme_lower(*href) != "javascript" &&
            href->rfind("#", 0) != 0) {
          /* same scheme blocks as js_navigate_to: this native dispatch sets
           * nav_request directly and must not bypass them */
          std::string cand = url_resolve(inst->final_url, *href);
          std::string cand_sch = url_scheme_lower(cand);
          bool blocked = url_nav_scheme_blocked(cand_sch, url_scheme_lower(inst->final_url),
                                                ctx_is_settings_page(ctx));
          for (unsigned char ch : cand)
            if (ch < 0x20 || ch == 0x7f) blocked = true;
          if (!blocked) nav = cand;
        }
        break;
      }
    }
    bool prevented = false;
    if (!JS_IsUndefined(fn) && !JS_IsException(fn)) {
      /* one dispatch at the target; the JS dispatcher runs the capture,
       * target and bubble phases itself */
      JSValue ev = JS_NewObject(ctx);
      JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, "click"));
      JS_SetPropertyStr(ctx, ev, "clientX", JS_NewFloat64(ctx, c.x));
      JS_SetPropertyStr(ctx, ev, "clientY", JS_NewFloat64(ctx, c.y));
      JS_SetPropertyStr(ctx, ev, "button", JS_NewInt32(ctx, 0));
      JS_SetPropertyStr(ctx, ev, "bubbles", JS_TRUE);
      JS_SetPropertyStr(ctx, ev, "cancelable", JS_TRUE);
      JS_SetPropertyStr(ctx, ev, "composed", JS_TRUE);
      JS_SetPropertyStr(ctx, ev, "defaultPrevented", JS_FALSE);
      JS_SetPropertyStr(ctx, ev, "preventDefault",
                        JS_NewCFunction(ctx, js_ev_prevent_default, "preventDefault", 0));
      JS_SetPropertyStr(ctx, ev, "stopPropagation",
                        JS_NewCFunction(ctx, js_ev_stop_propagation, "stopPropagation", 0));
      JS_SetPropertyStr(ctx, ev, "stopImmediatePropagation",
                        JS_NewCFunction(ctx, js_ev_stop_immediate_propagation, "stopImmediatePropagation", 0));
      JSValue target = wrap_node(ctx, n);
      JSValue args[2] = {target, ev}; /* JS_Call borrows its arguments */
      JSValue r;
      { PerfScope jsp(g_perf.js_us, perf_js_depth());
        r = JS_Call(ctx, fn, JS_UNDEFINED, 2, args);
      }
      JS_FreeValue(ctx, target);
      if (JS_IsException(r)) report_js_exception(inst);
      else JS_FreeValue(ctx, r);
      JSValue dp = JS_GetPropertyStr(ctx, ev, "defaultPrevented");
      prevented = JS_ToBool(ctx, dp) > 0;
      JS_FreeValue(ctx, dp);
      JS_FreeValue(ctx, ev);
    }
    /* default action: follow links unless the page prevented it */
    if (!prevented && !nav.empty()) {
      std::lock_guard<std::mutex> nlk(inst->nav_mtx);
      inst->nav_request = nav;
      inst->nav_pending = true;
    }
  }
  JS_FreeValue(ctx, fn);
  JS_FreeValue(ctx, g);
}

} /* namespace sqrl */

SQRL_API void square_send_mouse_down(square_instance* p, float x, float y, int button) {
  Instance* inst = as_inst(p);
  if (!inst || button != 0) return;
  std::lock_guard<std::recursive_mutex> doclk(inst->doc_mtx);
  float lx = x, ly = y;
  output_to_layout(inst, x, y, &lx, &ly);
  if (scrollbar_hit_layout_x(inst, lx)) return;
  inst->press_valid = true;
  inst->press_x = lx;
  inst->press_y = ly;
  Node* tn = nullptr;
  int toff = 0;
  if (inst->root_box && hit_text_pos(inst->root_box, lx, ly + inst->scroll_y, &tn, &toff)) {
    inst->sel.anchor = tn;
    inst->sel.anchor_off = toff;
    inst->sel.focus = tn;
    inst->sel.focus_off = toff;
    inst->sel_dragging = true;
    inst->sel_dirty = true;
  } else {
    inst->sel_dragging = false;
    if (inst->sel.anchor) {
      inst->sel = TextSelection{};
      inst->sel_dirty = true;
    }
  }
}

// Hey i don't even know what's going on here.. but it is working.

SQRL_API int square_send_click(square_instance* p, float x, float y, int button) {
  Instance* inst = as_inst(p);
  if (!inst || button != 0) return 0;
  int nav_started = 0;
  bool was_dragging = inst->sel_dragging;
  bool is_click = false;
  {
    std::lock_guard<std::recursive_mutex> doclk(inst->doc_mtx);
    float lx = x, ly = y;
    output_to_layout(inst, x, y, &lx, &ly);
    if (scrollbar_hit_layout_x(inst, lx)) return 0;
    if (was_dragging) {
      inst->sel_dragging = false;
      float dx = lx - inst->press_x, dy = ly - inst->press_y;
      is_click = !inst->press_valid || (dx * dx + dy * dy <= 9.f);
      if (is_click) inst->sel = TextSelection{};
      inst->sel_dirty = true;
    } else {
      is_click = true;
    }
    inst->press_valid = false;
    if (is_click) {
      Node* hit = hit_test_page(inst, lx, ly + inst->scroll_y); /* screen y -> page y */
      Node* n = nullptr;
      for (Node* cur = hit; cur; cur = cur->parent) {
        if (cur->type == N_ELEMENT) { n = cur; break; }
      }
      if (n) {
        /* --- focus tracking (:focus / :focus-within) --- */
        bool focusable = n->tag == "input" || n->tag == "button" || n->tag == "select" ||
                         n->tag == "textarea" || n->tag == "option" || n->tag == "label" ||
                         n->attr("tabindex");
        Node* prev_focus = g_focus_node;
        g_focus_node = focusable ? n : nullptr;
        if (g_focus_node != prev_focus) {
          if (prev_focus) mark_dirty_node(inst, prev_focus);
          if (g_focus_node) mark_dirty_node(inst, g_focus_node);
          /* fire blur/focus events and sync JS-side activeElement state.
           * js_mtx is taken only to read jctx: a blur/focus handler may call
           * setTimeout, which takes js_mtx again. */
          JSContext* jc = nullptr;
          {
            std::lock_guard<std::mutex> jlk(inst->js_mtx);
            jc = inst->jctx;
          }
          if (jc) {
            const char* sync_code = "globalThis.__sq_native_focus_changed && globalThis.__sq_native_focus_changed();";
            JSValue sv;
            { PerfScope jsp(g_perf.js_us, perf_js_depth());
              sv = JS_Eval(jc, sync_code, strlen(sync_code), "<focus>", JS_EVAL_TYPE_GLOBAL);
            }
            if (JS_IsException(sv)) { JSValue e2 = JS_GetException(jc); JS_FreeValue(jc, e2); }
            JS_FreeValue(jc, sv);
          }
        }
        /* --- label click forwards to its control (for= or nested) --- */
        Node* ctrl = n;
        if (n->tag == "label") {
          const std::string* forid = n->attr("for");
          Node* target = nullptr;
          if (forid && !forid->empty() && inst->doc && inst->doc->body) {
            /* iterative preorder scan for the labelled control */
            std::vector<Node*> stack{inst->doc->body};
            while (!stack.empty() && !target) {
              Node* m = stack.back();
              stack.pop_back();
              if (m->type == N_ELEMENT) {
                const std::string* ida = m->attr("id");
                if (ida && *ida == *forid) { target = m; break; }
              }
              for (size_t i = m->children.size(); i-- > 0;) stack.push_back(m->children[i]);
            }
          } else {
            for (Node* k : n->children)
              if (k->type == N_ELEMENT && (k->tag == "input" || k->tag == "select" ||
                                           k->tag == "textarea")) { target = k; break; }
          }
          if (target) ctrl = target;
        }
        /* --- native checkbox / radio toggle (works without JS listeners) --- */
        if (ctrl->tag == "input") {
          const std::string* ta = ctrl->attr("type");
          std::string t = ta ? *ta : "text";
          if (t == "checkbox") {
            if (ctrl->attr("checked"))
              ctrl->remove_attr("checked");
            else
              ctrl->set_attr("checked", "");
            mark_dirty_node(inst, ctrl);
          } else if (t == "radio") {
            const std::string* nm = ctrl->attr("name");
            if (nm && inst->doc && inst->doc->body) {
              /* iterative walk: uncheck same-name radios */
              std::vector<Node*> stack{inst->doc->body};
              while (!stack.empty()) {
                Node* m = stack.back();
                stack.pop_back();
                if (m->type == N_ELEMENT && m->tag == "input" && m != ctrl) {
                  const std::string* mt = m->attr("type");
                  const std::string* mn = m->attr("name");
                  if (mt && *mt == "radio" && mn && *mn == *nm && m->attr("checked")) {
                    m->remove_attr("checked");
                    mark_dirty_node(inst, m);
                  }
                }
                for (size_t i = m->children.size(); i-- > 0;) stack.push_back(m->children[i]);
              }
            }
            ctrl->set_attr("checked", "");
            mark_dirty_node(inst, ctrl);
          }
        }
        std::lock_guard<std::mutex> lk(inst->js_mtx);
        int64_t id = node_id_for(inst, n);
        if (id) {
          /* clientX/clientY are layout CSS viewport coordinates. */
          inst->click_queue.push_back({(int)id, lx, ly});
          inst->dirty = true;
        }
      }
    }
  }
  /* did a queued click already request navigation? (may happen on re-entry) */
  {
    std::lock_guard<std::mutex> nlk(inst->nav_mtx);
    if (inst->nav_pending) nav_started = 1;
  }
  return nav_started;
}

void square_load_html(square_instance* p, const char* html_utf8, const char* base_url) {
  Instance* inst = as_inst(p);
  if (!inst || !html_utf8) return;
  { std::lock_guard<std::mutex> lk(inst->mtx); inst->pending_html = html_utf8; }
  std::string base = base_url ? base_url : "";
  navigate_begin(inst, [inst, base]() {
    run_page_thread(inst, [inst, base]() { page_thread_entry(inst, base, true); }, inst->page_thread);
  });
}

void square_stop(square_instance* p) {
  Instance* inst = as_inst(p);
  if (inst) inst->cancel = true;
}

int square_get_state(square_instance* p) {
  Instance* inst = as_inst(p);
  return inst ? inst->state.load() : SQ_STATE_IDLE;
}

float square_get_progress(square_instance* p) {
  Instance* inst = as_inst(p);
  return inst ? inst->progress.load() : 0.f;
}

void square_wait_state(square_instance* p, int state, int timeout_ms) {
  Instance* inst = as_inst(p);
  if (!inst) return;
  auto start = std::chrono::steady_clock::now();
  while (inst->state.load() != state) {
    if (inst->state.load() == SQ_STATE_ERROR && state != SQ_STATE_ERROR) return;
    if (timeout_ms >= 0 &&
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start)
                .count() > timeout_ms)
      return;
    std::this_thread::sleep_for(std::chrono::milliseconds(4));
  }
}

/* Borrowed-string getters: snapshot under the instance lock into a
 * thread-local buffer (valid until the next call on the same thread).
 * Returning inst->page_title.c_str() directly raced with the page thread
 * reassigning the string on navigation/title changes. */
const char* square_get_title(square_instance* p) {
  Instance* inst = as_inst(p);
  if (!inst) return "";
  thread_local std::string copy;
  std::lock_guard<std::mutex> lk(inst->mtx);
  copy = inst->page_title;
  return copy.c_str();
}

const char* square_get_url(square_instance* p) {
  Instance* inst = as_inst(p);
  if (!inst) return "";
  thread_local std::string copy;
  std::lock_guard<std::mutex> lk(inst->mtx);
  copy = inst->final_url;
  return copy.c_str();
}

int get_favicon(square_instance* p, uint8_t* buf, size_t cap, int* out_w, int* out_h) {
  Instance* inst = as_inst(p);
  if (!inst) return 0;
  std::lock_guard<std::mutex> lk(inst->favicon_mtx);
  if (inst->favicon_rgba.empty()) return 0;
  size_t need = inst->favicon_rgba.size();
  if (buf && need > 0) {
    size_t n = need < cap ? need : cap;
    memcpy(buf, inst->favicon_rgba.data(), n);
  }
  if (out_w) *out_w = inst->favicon_w;
  if (out_h) *out_h = inst->favicon_h;
  return (int)need;
}

uint64_t get_favicon_version(square_instance* p) {
  Instance* inst = as_inst(p);
  if (!inst) return 0;
  return inst->favicon_ver.load(std::memory_order_relaxed);
}

int square_get_page_size(square_instance* p, int* out_w, int* out_h) {
  Instance* inst = as_inst(p);
  if (!inst) return 0;
  std::lock_guard<std::mutex> lk(inst->mtx);
  if (out_w) *out_w = inst->vw;
  if (out_h) *out_h = inst->page_h > 0 ? inst->page_h : inst->vh;
  return inst->root_box ? 1 : 0;
}

/* repaint at a given scroll offset (shared by set_scroll and scrollbar drag).
 * Fast path: blit-scroll, shift the already-rendered content and repaint only
 * the exposed strip instead of rasterizing the whole page on every scroll. */
static void apply_scroll(Instance* inst, int y) {
  std::lock_guard<std::recursive_mutex> doclk(inst->doc_mtx);
  std::lock_guard<std::mutex> lk(inst->mtx);
  PerfFrameTimer ft;
  int vh = inst->vh;
  int scroll_max = inst->page_h - vh;
  if (scroll_max < 0) scroll_max = 0;
  int new_y = std::max(0, std::min(y, scroll_max));
  /* scroll snapping: when the root has scroll-snap-type, snap to the nearest
   * aligned descendant (start/center/end) */
  if (inst->root_box && inst->doc && inst->doc->body && inst->doc->body->cs &&
      inst->doc->body->cs->snap_type) {
    float best = -1;
    float bestd = 1e9f;
    std::function<void(Box*)> scan = [&](Box* k) {
      if (k->node && k->node->cs && k->node->cs->snap_align) {
        float cand = k->y;
        if (k->node->cs->snap_align == 2) cand = k->y + k->h / 2 - vh / 2.f;
        else if (k->node->cs->snap_align == 3) cand = k->y + k->h - vh;
        cand = std::max(0.f, std::min(cand, (float)scroll_max));
        float d2 = fabsf(cand - (float)new_y);
        if (d2 < bestd) { bestd = d2; best = cand; }
      }
      for (Box* kk : k->kids) scan(kk);
      for (Box* kk : k->out_of_flow) scan(kk);
    };
    scan(inst->root_box);
    if (best >= 0 && bestd < vh * 0.5f) new_y = (int)best;
  }
  std::lock_guard<std::mutex> plk(inst->paint_mtx);
  int prev_y = inst->scroll_y;
  if (!inst->doc || !inst->root_box) {
    inst->scroll_y = new_y;
    if (new_y != prev_y) inst->visual_update_pending.store(true, std::memory_order_relaxed);
    return;
  }
  ensure_layout_surface_locked(inst, inst->vw, inst->vh);
  int dy = new_y - prev_y;
  /* sticky/fixed boxes track the viewport: blitting would smear them */
  bool has_viewport_boxes = false;
  {
    std::function<void(Box*)> scan = [&](Box* b) {
      if (has_viewport_boxes || !b) return;
      if (b->cs && (b->cs->position == P_STICKY || b->cs->position == P_FIXED))
        has_viewport_boxes = true;
      for (Box* k : b->kids)
        if (!has_viewport_boxes) scan(k);
      for (Box* o : b->out_of_flow)
        if (!has_viewport_boxes) scan(o);
    };
    scan(inst->root_box);
  }
  float sbw = scrollbar_metrics(inst->doc, (float)vh, (float)inst->page_h, (float)prev_y,
                                nullptr, nullptr);
  int sbwi = (int)sbw + ((sbw - (float)(int)sbw) > 0.f ? 1 : 0);
  int content_w = inst->vw - sbwi; /* blit only left of the scrollbar */
  inst->scroll_y = new_y;
  if (dy != 0) inst->visual_update_pending.store(true, std::memory_order_relaxed);
  Surface& s = inst->layout_surface;
  if (!s.pix) {
    inst->frame_version.fetch_add(1, std::memory_order_release);
    return;
  }
  if (dy != 0 && !has_viewport_boxes && dy > -vh && dy < vh && content_w > 0) {
    int row_bytes = content_w * 4;
    if (dy > 0) {
      for (int r = 0; r < vh - dy; r++)  /* content moves up: src rows ahead */
        memcpy(s.row32(r), s.row32(r + dy), row_bytes);
    } else {
      for (int r = vh - 1; r >= -dy; r--) /* content moves down: src rows behind */
        memcpy(s.row32(r), s.row32(r + dy), row_bytes);
    }
    Rect strip;
    if (dy > 0)
      strip = {0, (float)(vh - dy), (float)content_w, (float)dy};
    else
      strip = {0, 0, (float)content_w, (float)(-dy)};
    paint_document(inst->doc, inst->root_box, &s, &inst->images, (float)inst->scroll_y,
                   nullptr, &strip);
  } else {
    paint_document(inst->doc, inst->root_box, &s, &inst->images, (float)inst->scroll_y);
  }
  /* The painted surface is layout-resolution; refresh the device-resolution
   * output under the current viewport scale and visual (pinch) transform. */
  composite_locked(inst);
  inst->frame_version.fetch_add(1, std::memory_order_release);
  ft.commit();
}

/* returns 1 when viewport x (output-device px) is inside the page scrollbar */
SQRL_API int square_scrollbar_hit(square_instance* p, int viewport_x) {
  Instance* inst = as_inst(p);
  if (!inst) return 0;
  float lx = (float)viewport_x, ly = 0.0f;
  output_to_layout(inst, (float)viewport_x, 0.0f, &lx, &ly);
  std::lock_guard<std::mutex> lk(inst->mtx);
  return scrollbar_hit_layout_x(inst, lx);
}

/* scrollbar drag: place the thumb center at viewport y (output-device px);
 * returns the new scroll offset in layout CSS px. */
SQRL_API int square_scrollbar_drag(square_instance* p, int viewport_y) {
  Instance* inst = as_inst(p);
  if (!inst) return 0;
  float lx = 0.0f, ly = (float)viewport_y;
  output_to_layout(inst, 0.0f, (float)viewport_y, &lx, &ly);
  int target_scroll = 0;
  {
    std::lock_guard<std::mutex> lk(inst->mtx);
    if (!inst->doc || !inst->root_box) return 0;
    float ty = 0, th = 0;
    float w = scrollbar_metrics(inst->doc, (float)inst->vh, (float)inst->page_h,
                                (float)inst->scroll_y, &ty, &th);
    if (w <= 0) return inst->scroll_y.load();
    float track_h = (float)inst->vh;
    float max_travel = track_h - th;
    if (max_travel < 1) return inst->scroll_y.load();
    float frac = (ly - th / 2) / max_travel;
    if (frac < 0) frac = 0;
    if (frac > 1) frac = 1;
    int scroll_max = inst->page_h - inst->vh;
    if (scroll_max < 0) scroll_max = 0;
    target_scroll = (int)(frac * scroll_max);
  }
  apply_scroll(inst, target_scroll);
  return inst->scroll_y.load();
}

SQRL_API void square_set_scroll(square_instance* p, int y) {
  Instance* inst = as_inst(p);
  if (!inst) return;
  apply_scroll(inst, y); /* repaint-only (no relayout) */
}

/* Dispatch a keyboard event to the focused element (via the prelude's
 * __sq_handle_key); returns 1 when the event was default-prevented */
SQRL_API int square_send_key(square_instance* p, int vk, int down, int mods) {
  Instance* inst = as_inst(p);
  if (!inst) return 0;
  std::lock_guard<std::recursive_mutex> doclk(inst->doc_mtx);
  JSContext* ctx = nullptr;
  {
    /* never keep js_mtx while a key handler runs (see fire_queued_clicks) */
    std::lock_guard<std::mutex> jlk(inst->js_mtx);
    ctx = inst->jctx;
  }
  if (!ctx) return 0;
  JSValue g = JS_GetGlobalObject(ctx);
  JSValue fn = JS_GetPropertyStr(ctx, g, "__sq_handle_key");
  int prevented = 0;
  if (JS_IsFunction(ctx, fn)) {
    JSValue args[3] = {JS_NewInt32(ctx, vk), JS_NewInt32(ctx, down), JS_NewInt32(ctx, mods)};
    JSValue r;
    { PerfScope jsp(g_perf.js_us, perf_js_depth());
      r = JS_Call(ctx, fn, JS_UNDEFINED, 3, args);
    }
    for (auto& a : args) JS_FreeValue(ctx, a);
    if (JS_IsException(r)) report_js_exception(inst);
    else { prevented = JS_ToBool(ctx, r) > 0; JS_FreeValue(ctx, r); }
  }
  JS_FreeValue(ctx, fn);
  JS_FreeValue(ctx, g);
  return prevented;
}

/* Sequential (Tab / Shift+Tab) focus navigation via the prelude */
SQRL_API int square_focus_next(square_instance* p, int reverse) {
  Instance* inst = as_inst(p);
  if (!inst) return 0;
  std::lock_guard<std::recursive_mutex> doclk(inst->doc_mtx);
  JSContext* ctx = nullptr;
  {
    std::lock_guard<std::mutex> jlk(inst->js_mtx);
    ctx = inst->jctx;
  }
  if (!ctx) return 0;
  JSValue g = JS_GetGlobalObject(ctx);
  JSValue fn = JS_GetPropertyStr(ctx, g, "__sq_focus_next");
  int moved = 0;
  if (JS_IsFunction(ctx, fn)) {
    JSValue arg = JS_NewBool(ctx, reverse);
    JSValue r;
    { PerfScope jsp(g_perf.js_us, perf_js_depth());
      r = JS_Call(ctx, fn, JS_UNDEFINED, 1, &arg);
    }
    JS_FreeValue(ctx, arg);
    if (JS_IsException(r)) report_js_exception(inst);
    else { moved = JS_ToBool(ctx, r) > 0; JS_FreeValue(ctx, r); }
  }
  JS_FreeValue(ctx, fn);
  JS_FreeValue(ctx, g);
  return moved;
}

SQRL_API int square_get_scroll(square_instance* p) {
  Instance* inst = as_inst(p);
  return inst ? inst->scroll_y.load() : 0;
}

int square_render_bgra(square_instance* p, uint8_t* dst, int dst_stride, int dst_h_px) {
  Instance* inst = as_inst(p);
  if (!inst || !dst || dst_stride <= 0 || dst_h_px <= 0) return 0;
  std::lock_guard<std::mutex> plk(inst->paint_mtx);
  if (!inst->latest.pix || inst->latest.w <= 0) return 0;
  int copy_w = std::min(dst_stride / 4, inst->latest.w);
  int rows = std::min(inst->latest.h, dst_h_px > 0 ? dst_h_px : 0);
  for (int y = 0; y < rows; y++) {
    memcpy(dst + (size_t)y * dst_stride, inst->latest.row32(y), copy_w * 4);
  }
  return 1;
}

int square_save_png(square_instance* p, const char* path, int full_page) {
  Instance* inst = as_inst(p);
  if (!inst || !path) return 0;
  std::lock_guard<std::recursive_mutex> doclk(inst->doc_mtx);
  std::lock_guard<std::mutex> lk(inst->mtx);
  std::lock_guard<std::mutex> plk(inst->paint_mtx);
  if (!inst->doc || !inst->doc->body) return 0;
  int w = inst->vw;
  /* ensure layout fresh */
  style_tree(inst->doc, inst->vw, inst->vh);
  if (inst->root_box) free_box_tree(inst->root_box);
  inst->root_box = layout_document(inst->doc, inst->vw, inst->vh, &inst->images, true);
  inst->page_h = inst->root_box ? (int)layout_page_height(inst->root_box) : inst->vh;
  int h = full_page ? std::max(std::min(inst->page_h, 30000), inst->vh) : inst->vh;
  Surface s;
  s.alloc(w, h);
  if (!s.pix) return 0;
  engine_log(1, "[save] root=%p kids=%zu h=%.0f page_h=%d", (void*)inst->root_box,
             inst->root_box ? inst->root_box->kids.size() : 0,
             inst->root_box ? inst->root_box->h : 0.f, inst->page_h);
  /* honor the current scroll offset (clamped to the fresh layout) */
  int scroll_max = inst->page_h - h;
  if (scroll_max < 0) scroll_max = 0;
  if (inst->scroll_y > scroll_max) inst->scroll_y = scroll_max;
  paint_document(inst->doc, inst->root_box, &s, &inst->images, (float)inst->scroll_y);
  inst->frame_version.fetch_add(1, std::memory_order_release);
  bool ok = gfx_write_png(path, s.pix, w, h, s.stride);
  s.free_pix();
  /* optional DOM/computed-style dump for diagnostics */
  if (getenv("SQRL_DUMP_DOM") && inst->doc && inst->doc->body) {
    int dumped = 0, limit = 500;
    const char* lim = getenv("SQRL_DUMP_DOM_LIMIT");
    if (lim) limit = atoi(lim);
    float hit_x = -1, hit_y = -1;
    const char* hit = getenv("SQRL_DUMP_HIT");
    if (hit) sscanf(hit, "%f,%f", &hit_x, &hit_y);
    std::function<void(Node*, int)> dump = [&](Node* n, int depth) {
      if (dumped >= limit || !n) return;
      if (n->type == N_ELEMENT && n->cs) {
        bool hit_this = hit_x >= 0 && n->box && hit_x >= n->box->x && hit_x < n->box->x + n->box->w &&
                        hit_y >= n->box->y && hit_y < n->box->y + n->box->h;
        if (hit && !hit_this) { for (Node* k : n->children) dump(k, depth + 1); return; }
        ComputedStyle* c = n->cs;
        const std::string* cls = n->attr("class");
        std::string cl = cls ? *cls : "";
        if (cl.size() > 90) cl = cl.substr(0, 90) + "…";
        char buf[512];
        snprintf(buf, sizeof(buf),
                 "[%2d] %s.%s disp=%d pos=%d bg=rgba(%d,%d,%d,%d) col=rgba(%d,%d,%d,%d) "
                 "fs=%.0f fw=%d op=%.2f box=%s",
                 depth, n->tag.c_str(), cl.c_str(), (int)c->display, (int)c->position,
                 c->bg_color.r, c->bg_color.g, c->bg_color.b, c->bg_color.a, c->color.r,
                 c->color.g, c->color.b, c->color.a, c->font_size, (int)c->font_weight,
                 c->opacity, n->box ? "Y" : "N");
        std::string line = buf;
        if (n->box)
          snprintf(buf, sizeof(buf), " x=%.0f y=%.0f w=%.0f h=%.0f", n->box->x, n->box->y,
                   n->box->w, n->box->h);
        else
          buf[0] = 0;
        line += buf;
        if (c->display == D_FLEX || c->display == D_INLINE_FLEX ||
            c->display == D_INLINE_FLEX_BOX) {
          snprintf(buf, sizeof(buf), " flex-dir=%d wrap=%d justify=%d ai=%d grow=%.1f gapr=%.1f",
                   (int)c->flex_dir, (int)c->flex_wrap, (int)c->justify,
                   (int)c->align, c->flex_grow,
                   c->gap_row.unit == L_PX ? c->gap_row.val : -1.f);
          line += buf;
        }
        if (c->display == D_GRID) {
          snprintf(buf, sizeof(buf), " grid cols=%zu rows=%zu", c->grid_cols.size(),
                   c->grid_rows.size());
          line += buf;
        }
        engine_log(1, "%s", line.c_str());
        dumped++;
      }
      for (Node* k : n->children) dump(k, depth + 1);
    };
    engine_log(1, "=== DOM DUMP (limit %d) ===", limit);
    dump(inst->doc->body, 0);
  }
  return ok ? 1 : 0;
}

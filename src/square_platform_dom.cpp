#include "square_platform_internal.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cctype>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <unordered_set>
#ifndef _WIN32
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace sqrl {

JSClassID node_class_id = 0;

typedef struct {
  Node* node;
} NodeSlot;

void node_finalizer(JSRuntime* rt, JSValue val) {
  (void)rt;
  NodeSlot* slot = (NodeSlot*)JS_GetOpaque(val, node_class_id);
  if (slot) {
    /* C side owns nodes; slot just references */
    delete slot;
  }
}

int64_t node_id_for(Instance* inst, Node* n) {
  if (!inst || !n) return 0;
  std::lock_guard<std::mutex> lk(inst->node_registry_mtx);
  auto it = inst->node_ids.find(n);
  if (it != inst->node_ids.end()) return it->second;
  int64_t id = inst->next_node_id++;
  inst->node_ids[n] = id;
  inst->node_registry[id] = n;
  return id;
}

JSValue wrap_node(JSContext* ctx, Node* n) {
  if (!n) return JS_NULL;
  JSValue obj = JS_NewObjectClass(ctx, node_class_id);
  if (JS_IsException(obj)) return obj;
  NodeSlot* slot = new NodeSlot{n};
  JS_SetOpaque(obj, slot);
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  if (!inst) return JS_ThrowInternalError(ctx, "missing engine instance");
  int64_t id;
  {
    std::lock_guard<std::mutex> lk(inst->node_registry_mtx);
    /* one stable identity per node so JS wrappers share listener keys */
    auto it = inst->node_ids.find(n);
    if (it != inst->node_ids.end()) {
      id = it->second;
    } else {
      id = inst->next_node_id++;
      inst->node_ids[n] = id;
      inst->node_registry[id] = n;
    }
  }
  JS_SetPropertyStr(ctx, obj, "_ptr", JS_NewInt64(ctx, id));
  return obj;
}

Node* unwrap_node_ctx(JSContext* ctx, JSValueConst v) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  if (!inst) return nullptr;
  NodeSlot* slot = (NodeSlot*)JS_GetOpaque(v, node_class_id);
  if (slot) return slot->node;
  if (JS_IsNumber(v)) {
    int64_t id = 0;
    JS_ToInt64(ctx, &id, v);
    std::lock_guard<std::mutex> lk(inst->node_registry_mtx);
    auto it = inst->node_registry.find(id);
    return it != inst->node_registry.end() ? it->second : nullptr;
  }
  if (JS_IsString(v)) {
    const char* s = JS_ToCString(ctx, v);
    bool is_doc = s && strcmp(s, "__document__") == 0;
    if (s) JS_FreeCString(ctx, s);
    if (is_doc) return inst->document_node;
  }
  return nullptr;
}
#define unwrap_node(v) unwrap_node_ctx(ctx, (v))

void mark_dirty(Instance* inst) {
  inst->dirty = true;
}

void mark_dirty_node(Instance* inst, Node* n) {
  inst->dirty = true;
  if (n) {
    std::lock_guard<std::mutex> lk(inst->dirty_mtx);
    inst->dirty_nodes.push_back(n);
  }
}

JSValue js_create_element(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  const char* tag = argc > 0 ? JS_ToCString(ctx, argv[0]) : "div";
  const char* ns = argc > 1 ? JS_ToCString(ctx, argv[1]) : nullptr;
  if (!tag) return JS_ThrowTypeError(ctx, "bad tag");
  Node* n = new Node();
  n->type = N_ELEMENT;
  n->tag = plat_lc(tag);
  if (ns && strstr(ns, "svg")) {
    n->ns = "svg";
    n->in_svg = true;
  }
  JS_FreeCString(ctx, tag);
  if (ns) JS_FreeCString(ctx, ns);
  mark_dirty(inst);
  return wrap_node(ctx, n);
}

JSValue js_create_text(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  const char* data = argc > 0 ? JS_ToCString(ctx, argv[0]) : "";
  Node* n = new Node();
  n->type = N_TEXT;
  n->data = data ? data : "";
  if (data) JS_FreeCString(ctx, data);
  mark_dirty(inst);
  return wrap_node(ctx, n);
}

JSValue js_create_comment(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  const char* data = argc > 0 ? JS_ToCString(ctx, argv[0]) : "";
  Node* n = new Node();
  n->type = N_COMMENT;
  n->data = data ? data : "";
  if (data) JS_FreeCString(ctx, data);
  mark_dirty(inst);
  return wrap_node(ctx, n);
}

/* dynamically inserted subresources
 * The HTML spec triggers a script/link/style load from the "insertion
 * steps" when the element becomes connected (or when src/href is set on an
 * already-connected element). These hooks are the Square equivalent: every
 * JS-driven insertion funnels through js_append_child/js_insert_before (the
 * prelude routes appendChild/insertBefore/append/insertAdjacentHTML there),
 * and attribute/text mutation funnels through js_set_attr/js_set_text.
 * Parser-inserted elements never pass here (the parser links nodes directly
 * and page_main handles them), and innerHTML-inserted scripts are excluded
 * below, matching the spec's rule that fragment-parsed scripts never run.
 * Fetches are submitted to the pool; execution/application happens on the
 * JS thread in pump_dynamic_scripts/pump_dynamic_styles. */

static bool dyn_connected(Instance* inst, Node* n) {
  if (!inst || !n || !inst->doc || !inst->doc->root) return false;
  for (Node* a = n; a; a = a->parent)
    if (a == inst->doc->root) return true;
  return false;
}

static std::string dyn_element_text(Node* n) {
  std::string out;
  if (!n) return out;
  for (Node* c : n->children)
    if (c->type == N_TEXT) out += c->data;
  return out;
}

static std::string dyn_snapshot_base(Instance* inst) {
  std::lock_guard<std::mutex> lk(inst->mtx);
  return inst->final_url;
}

static void dyn_maybe_start_script(Instance* inst, Node* n) {
  if (!dyn_connected(inst, n)) return;
  const std::string* type = n->attr("type");
  std::string t = type ? plat_lc(*type) : std::string();
  /* same type classification as the static script loop in page_main:
   * rocket-loader's mangled "...-module" suffix counts as a module */
  bool is_module = !t.empty() && t.size() >= 6 && t.compare(t.size() - 6, 6, "module") == 0;
  bool is_js = t.empty() || t.find("javascript") != std::string::npos || is_module;
  if (!is_js) return;
  const std::string* src = n->attr("src");
  std::string url, inline_code;
  if (src && !src->empty()) {
    if (src->find("rocket-loader") != std::string::npos) return;
    url = url_resolve(dyn_snapshot_base(inst), *src);
  } else {
    inline_code = dyn_element_text(n);
    /* empty for now: not started. Setting text later re-enters via the
     * js_set_text/append hooks, as in the spec's prepare-the-script steps */
    if (inline_code.empty()) return;
  }
  auto task = std::make_shared<Instance::PendingScript>();
  task->node_id = node_id_for(inst, n);
  task->url = url;
  task->code = inline_code;
  task->is_module = is_module;
  /* Dynamically created scripts are async by default; async=false (IDL
   * reflected by the prelude as the sentinel attr async="false") joins the
   * ordered queue. Inline scripts run at the next pump regardless. */
  const std::string* async_attr = n->attr("async");
  task->ordered = !url.empty() && async_attr && *async_attr == "false";
  if (url.empty()) { task->done = true; task->ok = true; }
  {
    std::lock_guard<std::mutex> lk(inst->js_mtx);
    if (inst->dyn_script_started.count(n)) return; /* already started: executes at most once */
    inst->dyn_script_started.insert(n);
    task->seq = ++inst->dyn_script_seq;
    if (task->ordered && inst->dyn_next_ordered_seq == 0)
      inst->dyn_next_ordered_seq = task->seq;
    inst->dyn_scripts.push_back(task);
  }
  if (!url.empty()) {
    inst->loading++;
    std::string u = url;
    inst->pool.submit_priority([inst, task, u]() {
      HttpResult r = fetch_sync(inst, u, "script");
      bool ok = r.ok && r.status < 400;
      std::string code;
      if (ok) code.assign(r.body.begin(), r.body.end());
      if (ok && looks_like_html_document(code, r.header("Content-Type"))) ok = false;
      {
        std::lock_guard<std::mutex> lk(inst->js_mtx);
        task->status = r.status;
        if (ok) task->code = std::move(code);
        task->ok = ok;
        task->done = true;
      }
      inst->loading--;
    });
  }
}

static bool dyn_rel_is_stylesheet(const std::string& rel) {
  size_t i = 0;
  while (i < rel.size()) {
    while (i < rel.size() && isspace((unsigned char)rel[i])) i++;
    size_t s = i;
    while (i < rel.size() && !isspace((unsigned char)rel[i])) i++;
    if (plat_lc(rel.substr(s, i - s)) == "stylesheet") return true;
  }
  return false;
}

static void dyn_maybe_start_style_link(Instance* inst, Node* n) {
  if (!dyn_connected(inst, n)) return;
  const std::string* rel = n->attr("rel");
  const std::string* href = n->attr("href");
  if (!rel || !href || href->empty() || !dyn_rel_is_stylesheet(*rel)) return;
  {
    std::lock_guard<std::mutex> lk(inst->js_mtx);
    if (inst->dyn_style_started.count(n)) return;
    inst->dyn_style_started.insert(n);
  }
  auto task = std::make_shared<Instance::PendingStyle>();
  task->node_id = node_id_for(inst, n);
  task->url = url_resolve(dyn_snapshot_base(inst), *href);
  {
    std::lock_guard<std::mutex> lk(inst->js_mtx);
    inst->dyn_styles.push_back(task);
  }
  inst->loading++;
  std::string u = task->url;
  inst->pool.submit_priority([inst, task, u]() {
    HttpResult r = fetch_sync(inst, u, "style");
    bool ok = r.ok && r.status < 400;
    {
      std::lock_guard<std::mutex> lk(inst->js_mtx);
      task->status = r.status;
      if (ok) task->body.assign(r.body.begin(), r.body.end());
      task->ok = ok;
      task->done = true;
    }
    inst->loading--;
  });
}

static void dyn_maybe_apply_style_element(Instance* inst, Node* n) {
  if (!dyn_connected(inst, n) || !inst->doc) return;
  std::string text = dyn_element_text(n);
  if (text.empty()) return; /* text set later re-enters via the hooks */
  {
    std::lock_guard<std::mutex> lk(inst->js_mtx);
    if (inst->dyn_style_started.count(n)) return;
    inst->dyn_style_started.insert(n);
  }
  int vw, vh;
  {
    std::lock_guard<std::mutex> lk(inst->mtx);
    vw = inst->vw; vh = inst->vh;
  }
  /* Append-only sheet model: rules are parsed once at insertion. Later
   * text mutation of the same element is not re-parsed (that would need a
   * per-sheet rule store); this covers the createElement/style/text/
   * appendChild pattern every real stylesheet injector uses. */
  css_parse_stylesheet(text, &inst->doc->sheet, vw, vh);
  inst->dirty = true;
}

void dyn_resource_maybe_start(Instance* inst, Node* n) {
  if (!inst || !n) return;
  if (n->type == N_TEXT) {
    Node* p = n->parent;
    if (p && p->type == N_ELEMENT && (p->tag == "script" || p->tag == "style"))
      dyn_resource_maybe_start(inst, p);
    return;
  }
  if (n->type != N_ELEMENT) return;
  if (n->tag == "script") dyn_maybe_start_script(inst, n);
  else if (n->tag == "link") dyn_maybe_start_style_link(inst, n);
  else if (n->tag == "style") dyn_maybe_apply_style_element(inst, n);
}

/* Walk an inserted subtree: scripts/links/styles become connected with it.
 * include_scripts=false implements the spec rule for innerHTML/fragment
 * insertion, where scripts are marked already-started and never execute
 * (stylesheets and styles still apply). */
static void dyn_scan_inserted(Instance* inst, Node* x, bool include_scripts) {
  if (!inst || !x) return;
  if (x->type == N_TEXT) {
    Node* p = x->parent;
    if (p && p->type == N_ELEMENT &&
        (p->tag == "style" || (include_scripts && p->tag == "script")))
      dyn_resource_maybe_start(inst, p);
    return;
  }
  if (x->type == N_ELEMENT) {
    if (x->tag == "script") {
      if (include_scripts) dyn_maybe_start_script(inst, x);
    } else if (x->tag == "link") {
      dyn_maybe_start_style_link(inst, x);
    } else if (x->tag == "style") {
      dyn_maybe_apply_style_element(inst, x);
    }
  }
  for (Node* c : x->children) dyn_scan_inserted(inst, c, include_scripts);
}

JSValue js_append_child(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  if (argc < 2) return JS_ThrowTypeError(ctx, "appendChild(parent, child)");
  Node* parent = unwrap_node(argv[0]);
  Node* child = unwrap_node(argv[1]);
  if (!parent || !child) return JS_ThrowTypeError(ctx, "bad node");
  if (child->parent) {
    auto& sibs = child->parent->children;
    sibs.erase(std::remove(sibs.begin(), sibs.end(), child), sibs.end());
  }
  child->parent = parent;
  parent->children.push_back(child);
mark_dirty_node(inst, parent);
  dyn_scan_inserted(inst, child, true);
  return JS_DupValue(ctx, argv[1]);
}

JSValue js_insert_before(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  if (argc < 2) return JS_ThrowTypeError(ctx, "insertBefore(parent, child, ref?)");
  Node* parent = unwrap_node(argv[0]);
  Node* child = unwrap_node(argv[1]);
  Node* ref = argc > 2 && !JS_IsNull(argv[2]) ? unwrap_node(argv[2]) : nullptr;
  if (!parent || !child) return JS_ThrowTypeError(ctx, "bad node");
  if (child == parent || ref == child) return JS_DupValue(ctx, argv[1]); /* DOM no-op */
  if (child->parent) {
    auto& sibs = child->parent->children;
    sibs.erase(std::remove(sibs.begin(), sibs.end(), child), sibs.end());
  }
  child->parent = parent;
  auto it = std::find(parent->children.begin(), parent->children.end(), ref);
  if (ref && it != parent->children.end())
    parent->children.insert(it, child);
  else
    parent->children.push_back(child);
mark_dirty_node(inst, parent);
  dyn_scan_inserted(inst, child, true);
  return JS_DupValue(ctx, argv[1]);
}

JSValue js_remove_child(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  if (argc < 2) return JS_ThrowTypeError(ctx, "removeChild(parent, child)");
  Node* parent = unwrap_node(argv[0]);
  Node* child = unwrap_node(argv[1]);
  if (!parent || !child) return JS_ThrowTypeError(ctx, "bad node");
  auto& sibs = parent->children;
  sibs.erase(std::remove(sibs.begin(), sibs.end(), child), sibs.end());
  child->parent = nullptr;
mark_dirty_node(inst, parent);
  return JS_DupValue(ctx, argv[1]);
}

JSValue js_child_index(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  if (argc < 1) return JS_NewInt32(ctx, -1);
  Node* n = unwrap_node(argv[0]);
  if (!n) return JS_NewInt32(ctx, -1);
  return JS_NewInt32(ctx, n->child_index());
}

JSValue js_child_nodes(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  if (argc < 1) return JS_ThrowTypeError(ctx, "childNodes(node)");
  Node* n = unwrap_node(argv[0]);
  if (!n) return JS_NewArray(ctx);
  JSValue arr = JS_NewArray(ctx);
  int i = 0;
  for (Node* c : n->children) {
    JS_SetPropertyUint32(ctx, arr, i++, wrap_node(ctx, c));
  }
  return arr;
}

static JSValue js_relative(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, int which) {
  if (argc < 1) return JS_NULL;
  Node* n = unwrap_node(argv[0]);
  if (!n) return JS_NULL;
  switch (which) {
    case 0: return wrap_node(ctx, n->parent);
    case 1: {
      for (Node* c : n->children)
        if (c->type == N_ELEMENT || c->type == N_TEXT) return wrap_node(ctx, c);
      return JS_NULL;
    }
    case 2: {
      for (int i = (int)n->children.size() - 1; i >= 0; i--) {
        Node* c = n->children[i];
        if (c->type == N_ELEMENT || c->type == N_TEXT) return wrap_node(ctx, c);
      }
      return JS_NULL;
    }
    case 3: {
      if (!n->parent) return JS_NULL;
      int idx = n->child_index();
      if (idx < 0) return JS_NULL;
      for (int i = idx + 1; i < (int)n->parent->children.size(); i++) {
        Node* c = n->parent->children[i];
        if (c->type == N_ELEMENT || c->type == N_TEXT) return wrap_node(ctx, c);
      }
      return JS_NULL;
    }
    case 4: {
      if (!n->parent) return JS_NULL;
      int idx = n->child_index();
      for (int i = idx - 1; i >= 0; i--) {
        Node* c = n->parent->children[i];
        if (c->type == N_ELEMENT || c->type == N_TEXT) return wrap_node(ctx, c);
      }
      return JS_NULL;
    }
  }
  return JS_NULL;
}

JSValue js_parent(JSContext* c, JSValueConst t, int argc, JSValueConst* a) { return js_relative(c, t, argc, a, 0); }
JSValue js_first(JSContext* c, JSValueConst t, int argc, JSValueConst* a) { return js_relative(c, t, argc, a, 1); }
JSValue js_last(JSContext* c, JSValueConst t, int argc, JSValueConst* a) { return js_relative(c, t, argc, a, 2); }
JSValue js_next(JSContext* c, JSValueConst t, int argc, JSValueConst* a) { return js_relative(c, t, argc, a, 3); }
JSValue js_prev(JSContext* c, JSValueConst t, int argc, JSValueConst* a) { return js_relative(c, t, argc, a, 4); }

JSValue js_node_type(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Node* n = argc > 0 ? unwrap_node(argv[0]) : nullptr;
  if (!n) return JS_NewInt32(ctx, 0);
  switch (n->type) {
    case N_ELEMENT: return JS_NewInt32(ctx, 1);
    case N_TEXT: return JS_NewInt32(ctx, 3);
    case N_COMMENT: return JS_NewInt32(ctx, 8);
    case N_DOCUMENT: return JS_NewInt32(ctx, 9);
    case N_DOCTYPE: return JS_NewInt32(ctx, 10);
  }
  return JS_NewInt32(ctx, 0);
}

JSValue js_tag(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Node* n = argc > 0 ? unwrap_node(argv[0]) : nullptr;
  if (!n) return JS_NewString(ctx, "");
  if (n->type == N_TEXT) return JS_NewString(ctx, "#text");
  if (n->type == N_COMMENT) return JS_NewString(ctx, "#comment");
  if (n->type == N_DOCUMENT) return JS_NewString(ctx, "#document");
  std::string t = n->tag;
  if (n->ns == "svg") {
    /* svg tags keep camelCase for some elements */
    static const char* camel[] = {"lineargradient", "radialgradient", "clippath", "textpath",
                                  "feblend", "fecolormatrix", "fecomposite", "feconvolvematrix",
                                  "fediffuselighting", "fedisplacementmap", "fedistantlight",
                                  "fedropshadow", "feflood", "fefunca", "fefuncb", "fefuncg",
                                  "fefuncr", "fegaussianblur", "femerge", "femergenode",
                                  "femorphology", "feoffset", "fepointlight", "fespecularlighting",
                                  "fespotlight", "fetile", "feturbulence", "foreignobject", nullptr};
    for (int i = 0; camel[i]; i++)
      if (t == camel[i]) {
        /* camelcase it */
        std::string out;
        bool up = false;
        for (char ch : t) {
          if (ch == '-') { up = true; continue; }
          out += up ? (char)toupper((unsigned char)ch) : ch;
          up = false;
        }
        return JS_NewStringLen(ctx, out.c_str(), out.size());
      }
  }
  return JS_NewStringLen(ctx, t.c_str(), t.size());
}

/* HTML attribute names are case-insensitive (stored lowercase); SVG names
 * are case-sensitive (viewBox, preserveAspectRatio, ...). Set used to
 * lowercase while get did not, so setAttribute('data-Foo', v) followed by
 * getAttribute('data-Foo') returned null here but the value in browsers --
 * the direct cause of ".substring of null" crashes in page code. */
static std::string attr_key(Node* n, const char* name) {
  if (!name) return "";
  if (n && (n->ns == "svg" || n->in_svg)) return name;
  return plat_lc(name);
}

JSValue js_get_attr(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Node* n = argc > 0 ? unwrap_node(argv[0]) : nullptr;
  const char* name = argc > 1 ? JS_ToCString(ctx, argv[1]) : nullptr;
  if (!n || !name) {
    if (name) JS_FreeCString(ctx, name);
    return JS_NULL;
  }
  const std::string* v = n->attr(attr_key(n, name).c_str());
  JSValue r = v ? JS_NewStringLen(ctx, v->c_str(), v->size()) : JS_NULL;
  JS_FreeCString(ctx, name);
  return r;
}

JSValue js_set_attr(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  Node* n = argc > 0 ? unwrap_node(argv[0]) : nullptr;
  const char* name = argc > 1 ? JS_ToCString(ctx, argv[1]) : nullptr;
  const char* val = argc > 2 ? JS_ToCString(ctx, argv[2]) : "";
  if (!n || !name) {
    if (name) JS_FreeCString(ctx, name);
    if (val) JS_FreeCString(ctx, val);
    return JS_UNDEFINED;
  }
#ifdef LAYOUT_DEBUG
  if (getenv("SQRL_PROBE")) fprintf(stderr, "[probe] set_attr node=%p name=%s\n", (void*)n, name);
#endif
  std::string key = attr_key(n, name);
  n->set_attr(key, val ? val : "");
  JS_FreeCString(ctx, name);
  if (val) JS_FreeCString(ctx, val);
mark_dirty_node(inst, n);
  /* src/href/rel/type set on an already-connected script/link starts its
   * load (the prelude's src/href setters and setAttribute all land here) */
  if (n->type == N_ELEMENT &&
      (key == "src" || key == "href" || key == "rel" || key == "type"))
    dyn_resource_maybe_start(inst, n);
  return JS_UNDEFINED;
}

JSValue js_remove_attr(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  Node* n = argc > 0 ? unwrap_node(argv[0]) : nullptr;
  const char* name = argc > 1 ? JS_ToCString(ctx, argv[1]) : nullptr;
  if (n && name) {
    n->remove_attr(attr_key(n, name));
mark_dirty_node(inst, n);
  }
  if (name) JS_FreeCString(ctx, name);
  return JS_UNDEFINED;
}

JSValue js_has_attr(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Node* n = argc > 0 ? unwrap_node(argv[0]) : nullptr;
  const char* name = argc > 1 ? JS_ToCString(ctx, argv[1]) : nullptr;
  bool has = n && name && n->attr(attr_key(n, name).c_str()) != nullptr;
  if (name) JS_FreeCString(ctx, name);
  return JS_NewBool(ctx, has);
}

JSValue js_set_text(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  Node* n = argc > 0 ? unwrap_node(argv[0]) : nullptr;
  const char* val = argc > 1 ? JS_ToCString(ctx, argv[1]) : "";
  if (n) {
    if (n->type == N_TEXT) {
      n->data = val ? val : "";
    } else {
      /* replace children with single text node (graveyard, not freed) */
      for (Node* c : n->children) { sqrl_forget_nodes(c); c->parent = nullptr; inst->graveyard.push_back(c); }
      n->children.clear();
      if (val && *val) {
        Node* t = new Node();
        t->type = N_TEXT;
        t->data = val;
        t->parent = n;
        n->children.push_back(t);
      }
    }
mark_dirty_node(inst, n);
    /* text set on a connected script/style (directly, or via its text node
     * child) is its insertion point when it was appended empty */
    dyn_resource_maybe_start(inst, n->type == N_TEXT ? n->parent : n);
  }
  if (val) JS_FreeCString(ctx, val);
  return JS_UNDEFINED;
}

JSValue js_get_text(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Node* n = argc > 0 ? unwrap_node(argv[0]) : nullptr;
  if (!n) return JS_NewString(ctx, "");
  std::string out;
  std::function<void(Node*)> walk = [&](Node* x) {
    if (x->type == N_TEXT) out += x->data;
    for (Node* c : x->children) walk(c);
  };
  if (n->type == N_TEXT) out = n->data;
  else walk(n);
  return JS_NewStringLen(ctx, out.c_str(), out.size());
}

JSValue js_set_inner_html(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  Node* n = argc > 0 ? unwrap_node(argv[0]) : nullptr;
  const char* val = argc > 1 ? JS_ToCString(ctx, argv[1]) : "";
  if (n) {
    for (Node* c : n->children) { sqrl_forget_nodes(c); c->parent = nullptr; inst->graveyard.push_back(c); }
    n->children.clear();
    if (val && *val) {
      std::vector<Node*> frag = html_parse_fragment(val);
      for (Node* c : frag) {
        c->parent = n;
        n->children.push_back(c);
      }
      /* fragment-inserted styles/links apply; scripts never execute */
      for (Node* c : frag) dyn_scan_inserted(inst, c, false);
    }
mark_dirty_node(inst, n);
  }
  if (val) JS_FreeCString(ctx, val);
  return JS_UNDEFINED;
}

JSValue js_get_inner_html(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Node* n = argc > 0 ? unwrap_node(argv[0]) : nullptr;
  if (!n) return JS_NewString(ctx, "");
  std::string out = serialize_html(n);
  return JS_NewStringLen(ctx, out.c_str(), out.size());
}

JSValue js_get_by_id(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  const char* id = argc > 0 ? JS_ToCString(ctx, argv[0]) : nullptr;
  if (!id) return JS_NULL;
  Node* found = nullptr;
  if (inst->doc && inst->doc->root) {
    std::function<void(Node*)> walk = [&](Node* x) {
      if (found) return;
      if (x->type == N_ELEMENT) {
        const std::string* v = x->attr("id");
        if (v && *v == id) {
          found = x;
          return;
        }
      }
      for (Node* c : x->children) walk(c);
    };
    walk(inst->doc->root);
  }
  JS_FreeCString(ctx, id);
  return found ? wrap_node(ctx, found) : JS_NULL;
}

JSValue js_query_selector_all(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  Node* scope = argc > 0 ? unwrap_node(argv[0]) : nullptr;
  const char* sel = argc > 1 ? JS_ToCString(ctx, argv[1]) : nullptr;
  JSValue arr = JS_NewArray(ctx);
  if (!sel) return arr;
  Selector parsed;
  if (!css_parse_selector_public(sel, &parsed)) {
    JS_FreeCString(ctx, sel);
    return arr;
  }
  Node* start = scope ? scope : (inst->doc ? inst->doc->root : nullptr);
  if (start) {
    bool scope_is_elem = scope != nullptr;
    int i = 0;
    std::function<void(Node*)> walk = [&](Node* x) {
      if (x->type == N_ELEMENT && (!scope_is_elem || x != scope) && selector_matches(x, parsed)) {
        JS_SetPropertyUint32(ctx, arr, i++, wrap_node(ctx, x));
      }
      for (Node* c : x->children) walk(c);
    };
    walk(start);
  }
  JS_FreeCString(ctx, sel);
  return arr;
}

JSValue js_mark_dirty(JSContext* ctx, JSValueConst, int, JSValueConst*) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  mark_dirty(inst);
  return JS_UNDEFINED;
}

static JSValue timer_set(JSContext* ctx, int argc, JSValueConst* argv, bool is_interval) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  if (argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_NewInt32(ctx, 0);
  double delay = 0;
  if (argc > 1) JS_ToFloat64(ctx, &delay, argv[1]);
  std::lock_guard<std::mutex> lk(inst->js_mtx);
  /* a script loop can otherwise queue timers without limit */
  if (inst->timers.size() >= 2048) return JS_NewInt32(ctx, 0);
  Timer t;
  t.id = inst->next_timer_id++;
  t.when = now_ms() + std::max(0.0, delay);
  t.interval = is_interval ? std::max(0.0, delay) : 0;
  t.fn = JS_DupValue(ctx, argv[0]);
  inst->timers.push_back(t);
#ifdef LAYOUT_DEBUG
  engine_log(1, "[timer] set id=%d delay=%.1f interval=%d", t.id, delay, t.interval);
#endif
  return JS_NewInt32(ctx, t.id);
}

JSValue js_set_timeout(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  return timer_set(ctx, argc, argv, false);
}

JSValue js_set_interval(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  return timer_set(ctx, argc, argv, true);
}

JSValue js_clear_timeout(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  int32_t id = 0;
  if (argc > 0) JS_ToInt32(ctx, &id, argv[0]);
  std::lock_guard<std::mutex> lk(inst->js_mtx);
  for (auto it = inst->timers.begin(); it != inst->timers.end(); ++it) {
    if (it->id == id) {
      JS_FreeValue(ctx, it->fn);
      inst->timers.erase(it);
      break;
    }
  }
  return JS_UNDEFINED;
}

JSValue js_request_animation_frame(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  if (argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_NewInt32(ctx, 0);
  std::lock_guard<std::mutex> lk(inst->js_mtx);
  int id = inst->raf_id++;
  inst->raf_map[id] = JS_DupValue(ctx, argv[0]);
  return JS_NewInt32(ctx, id);
}

JSValue js_cancel_animation_frame(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  int32_t id = 0;
  if (argc > 0) JS_ToInt32(ctx, &id, argv[0]);
  std::lock_guard<std::mutex> lk(inst->js_mtx);
  auto it = inst->raf_map.find(id);
  if (it != inst->raf_map.end()) {
    JS_FreeValue(ctx, it->second);
    inst->raf_map.erase(it);
  }
  return JS_UNDEFINED;
}

/* Storage is split per site: the map key carries the document origin, so one
 * site can never read a key that another site stored in the same tab. */
static std::string ls_scoped_key(Instance* inst, const char* k) {
  return url_origin(inst->final_url) + "\x01" + k;
}

JSValue js_local_storage_get(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  const char* k = argc > 0 ? JS_ToCString(ctx, argv[0]) : nullptr;
  if (!k) return JS_NULL;
  std::string key = ls_scoped_key(inst, k);
  auto it = inst->local_storage.find(key);
  JSValue r = it != inst->local_storage.end() ? JS_NewStringLen(ctx, it->second.c_str(), it->second.size()) : JS_NULL;
  JS_FreeCString(ctx, k);
  return r;
}

JSValue js_local_storage_set(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  const char* k = argc > 0 ? JS_ToCString(ctx, argv[0]) : nullptr;
  const char* v = argc > 1 ? JS_ToCString(ctx, argv[1]) : "";
  /* size caps: storage lives in memory for the whole session */
  bool ok = k && strlen(k) <= 256 && (!v || strlen(v) <= 1000000);
  if (ok) {
    std::string key = ls_scoped_key(inst, k);
    if (inst->local_storage.size() >= 4096 && !inst->local_storage.count(key)) ok = false;
    else inst->local_storage[key] = v ? v : "";
  }
  if (k) JS_FreeCString(ctx, k);
  if (v) JS_FreeCString(ctx, v);
  return JS_UNDEFINED;
}

JSValue js_local_storage_remove(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  const char* k = argc > 0 ? JS_ToCString(ctx, argv[0]) : nullptr;
  if (k) {
    inst->local_storage.erase(ls_scoped_key(inst, k));
    JS_FreeCString(ctx, k);
  }
  return JS_UNDEFINED;
}

} /* namespace sqrl */

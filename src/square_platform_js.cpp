/* JS runtime: QuickJS wiring, module loader, DOM/Web API prelude, event loop */
#include "square_platform_internal.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cctype>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <unordered_set>
#include <vector>
#ifndef _WIN32
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

/* Prelude, event loop) */

namespace sqrl {


char* module_normalize(JSContext* ctx, const char* base_name, const char* name, void* opaque) {
  Instance* inst = (Instance*)opaque;
  std::string base = base_name;
  std::string rel = name;
  std::string resolved;
  if (rel.rfind("http://", 0) == 0 || rel.rfind("https://", 0) == 0 ||
      rel.rfind("file:", 0) == 0 || rel.rfind("data:", 0) == 0)
    resolved = rel;
  else {
    std::string base_dir = base;
    size_t slash = base.rfind('/');
    if (slash != std::string::npos) base_dir = base.substr(0, slash + 1);
    resolved = url_resolve(base_dir, rel);
  }
  (void)inst;
  return js_strdup(ctx, resolved.c_str());
}

static std::unordered_map<std::string, std::string> g_module_cache;
static std::deque<std::string> g_module_cache_order; /* insertion order for eviction */
static const size_t kModuleCacheMaxEntries = 128;
/* module bytecode cache: keyed by URL + a version tag; the disk cache is
 * written via temp+rename so a crash doesn't leave a corrupt .sqbc
 * (parse+compile of a 200 KB bundle costs ~30-60 ms, reading cached
 * bytecode ~1-3 ms). */
static std::unordered_map<std::string, std::vector<uint8_t>> g_module_bytecode;
static std::deque<std::string> g_module_bytecode_order;
static size_t g_module_bytecode_bytes = 0;
static const size_t kBytecodeCacheMaxEntries = 256;
static const size_t kBytecodeCacheMaxBytes = 32 * 1024 * 1024;
static std::mutex g_bytecode_mtx;
static const char* k_bytecode_version_tag = "sqbc2"; /* bumped: invalidates prefix-keyed blobs */

static std::mutex g_module_mtx;
void js_module_cache_clear() {
  std::lock_guard<std::mutex> lk(g_module_mtx);
  g_module_cache.clear();
  g_module_cache_order.clear();
  std::lock_guard<std::mutex> blk(g_bytecode_mtx);
  g_module_bytecode.clear();
  g_module_bytecode_order.clear();
  g_module_bytecode_bytes = 0;
}

/* Bounded insert helpers (oldest-first eviction): a page importing many
 * unique module URLs must not grow these process-global caches without
 * limit. Both lock their own mutex; callers must not hold it. */
static void module_cache_put(const std::string& key, const std::string& code) {
  std::lock_guard<std::mutex> lk(g_module_mtx);
  bool is_new = g_module_cache.find(key) == g_module_cache.end();
  g_module_cache[key] = code;
  if (is_new) g_module_cache_order.push_back(key);
  while (g_module_cache_order.size() > kModuleCacheMaxEntries) {
    g_module_cache.erase(g_module_cache_order.front());
    g_module_cache_order.pop_front();
  }
}

static bool bytecode_cache_get(const std::string& key, std::vector<uint8_t>* out) {
  std::lock_guard<std::mutex> lk(g_bytecode_mtx);
  auto it = g_module_bytecode.find(key);
  if (it == g_module_bytecode.end()) return false;
  *out = it->second;
  return true;
}

static void bytecode_cache_put(const std::string& key, const std::vector<uint8_t>& blob) {
  std::lock_guard<std::mutex> lk(g_bytecode_mtx);
  auto it = g_module_bytecode.find(key);
  if (it != g_module_bytecode.end()) {
    g_module_bytecode_bytes -= it->second.size();
    it->second = blob;
  } else {
    g_module_bytecode[key] = blob;
    g_module_bytecode_order.push_back(key);
  }
  g_module_bytecode_bytes += blob.size();
  while (g_module_bytecode_order.size() > kBytecodeCacheMaxEntries ||
         g_module_bytecode_bytes > kBytecodeCacheMaxBytes) {
    std::string old = g_module_bytecode_order.front();
    g_module_bytecode_order.pop_front();
    auto oit = g_module_bytecode.find(old);
    if (oit != g_module_bytecode.end()) {
      g_module_bytecode_bytes -= oit->second.size();
      g_module_bytecode.erase(oit);
    }
  }
}

/* disk cache: dir from SQRL_BYTECODE_CACHE_DIR, file <sha1(version+URL+full source)>.sqbc;
 * self-contained sha1 avoids an openssl dependency. */
static void sha1_bytes(const uint8_t* m, size_t n, uint8_t out[20]) {
  uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
  uint64_t bits = (uint64_t)n * 8;
  /* pad: append 0x80, then zeros, then 8-byte big-endian length, total multiple of 64 */
  std::vector<uint8_t> buf(m, m + n);
  buf.push_back(0x80);
  while (buf.size() % 64 != 56) buf.push_back(0);
  for (int i = 7; i >= 0; i--) buf.push_back((uint8_t)((bits >> (i * 8)) & 0xFF));
  for (size_t off = 0; off < buf.size(); off += 64) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
      w[i] = ((uint32_t)buf[off + i * 4] << 24) | ((uint32_t)buf[off + i * 4 + 1] << 16) |
             ((uint32_t)buf[off + i * 4 + 2] << 8) | ((uint32_t)buf[off + i * 4 + 3]);
    }
    for (int i = 16; i < 80; i++) {
      uint32_t v = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
      w[i] = (v << 1) | (v >> 31);
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; i++) {
      uint32_t f, k;
      if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999; }
      else if (i < 40) { f = b ^ c ^ d;            k = 0x6ED9EBA1; }
      else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
      else             { f = b ^ c ^ d;            k = 0xCA62C1D6; }
      uint32_t t = ((a << 5) | (a >> 27)) + f + e + k + w[i];
      e = d; d = c; c = (b << 30) | (b >> 2); b = a; a = t;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
  }
  for (int i = 0; i < 5; i++) {
    out[i * 4]     = (uint8_t)((h[i] >> 24) & 0xFF);
    out[i * 4 + 1] = (uint8_t)((h[i] >> 16) & 0xFF);
    out[i * 4 + 2] = (uint8_t)((h[i] >> 8) & 0xFF);
    out[i * 4 + 3] = (uint8_t)((h[i]) & 0xFF);
  }
}

static std::string bytecode_cache_path(const std::string& url, const std::string& code) {
  const char* dir = getenv("SQRL_BYTECODE_CACHE_DIR");
  if (!dir || !*dir) return {};
  /* Hash the FULL source: a 4 KB prefix key lets a changed tail silently
   * execute stale (or planted) bytecode for this URL. */
  std::string key = std::string(k_bytecode_version_tag) + "|" + url + "|" + code;
  uint8_t digest[20];
  sha1_bytes((const uint8_t*)key.data(), key.size(), digest);
  static const char hex[] = "0123456789abcdef";
  std::string hexstr;
  hexstr.reserve(40);
  for (int i = 0; i < 20; i++) {
    hexstr.push_back(hex[digest[i] >> 4]);
    hexstr.push_back(hex[digest[i] & 0xF]);
  }
  std::string path = dir;
  if (path.back() != '/') path.push_back('/');
  path += hexstr + ".sqbc";
  return path;
}

static bool sparkplug_disk_load(const std::string& url, const std::string& code,
                                std::vector<uint8_t>* out) {
  std::string path = bytecode_cache_path(url, code);
  if (path.empty()) return false;
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return false;
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (sz <= 0 || sz > 64 * 1024 * 1024) { fclose(f); return false; }
  out->resize((size_t)sz);
  size_t rd = fread(out->data(), 1, (size_t)sz, f);
  fclose(f);
  if (rd != (size_t)sz) { out->clear(); return false; }
  return true;
}

struct DiskCacheEntry { std::string path; uint64_t size; uint64_t mtime; };

/* Bound the on-disk cache: evict oldest .sqbc files past 512 entries or
 * 256 MB total. Called after each successful store. */
static void sparkplug_disk_prune(const std::string& path) {
  size_t slash = path.find_last_of('/');
  if (slash == std::string::npos) return;
  std::string dir = path.substr(0, slash + 1);
  std::vector<DiskCacheEntry> entries;
#ifdef _WIN32
  WIN32_FIND_DATAA fd;
  HANDLE h = FindFirstFileA((dir + "*.sqbc").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return;
  do {
    uint64_t sz = ((uint64_t)fd.nFileSizeHigh << 32) | (uint64_t)fd.nFileSizeLow;
    uint64_t mt = ((uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32) |
                  (uint64_t)fd.ftLastWriteTime.dwLowDateTime;
    entries.push_back({dir + fd.cFileName, sz, mt});
  } while (FindNextFileA(h, &fd));
  FindClose(h);
#else
  DIR* d = opendir(dir.c_str());
  if (!d) return;
  while (struct dirent* e = readdir(d)) {
    std::string name = e->d_name;
    if (name.size() < 5 || name.compare(name.size() - 5, 5, ".sqbc") != 0) continue;
    std::string full = dir + name;
    struct stat st;
    if (stat(full.c_str(), &st) != 0) continue;
    entries.push_back({full, (uint64_t)st.st_size, (uint64_t)st.st_mtime});
  }
  closedir(d);
#endif
  std::sort(entries.begin(), entries.end(),
            [](const DiskCacheEntry& a, const DiskCacheEntry& b) { return a.mtime < b.mtime; });
  uint64_t total = 0;
  for (auto& e : entries) total += e.size;
  size_t count = entries.size();
  for (auto& e : entries) {
    if (count <= 512 && total <= 256ull * 1024 * 1024) break;
    if (remove(e.path.c_str()) == 0) { count--; total -= e.size; }
    else break;
  }
}

static void sparkplug_disk_store(const std::string& url, const std::string& code,
                                 const std::vector<uint8_t>& blob) {
  std::string path = bytecode_cache_path(url, code);
  if (path.empty()) return;
  /* write to a temp file then rename, so a crash mid-write doesn't leave a
   * corrupt .sqbc that the next run would try to read. */
  std::string tmp = path + ".tmp";
  remove(tmp.c_str()); /* drop any pre-planted symlink at the temp path */
  FILE* f = fopen(tmp.c_str(), "wbx"); /* exclusive create: never follow a symlink */
  if (!f) return;
  size_t wr = fwrite(blob.data(), 1, blob.size(), f);
  fclose(f);
  if (wr == blob.size()) {
    /* rename is portable via <cstdio>; unlink the temp on failure. On
     * Windows, unlink isn't always available so we use remove() instead. */
    if (rename(tmp.c_str(), path.c_str()) != 0) remove(tmp.c_str());
    else sparkplug_disk_prune(path);
  } else {
    remove(tmp.c_str());
  }
}

/* Module-load policy, mirroring js_fetch_start/fetch_sync. Enforced at the
 * top of module_loader -- before the (process-global) module and bytecode
 * caches are consulted -- so a cache entry populated under a trusted
 * document (file:, private host) cannot be replayed to a public page, and
 * file:/data: specifiers or private hosts are rejected even on a cache hit.
 * The resolved-IP check itself stays in fetch_sync/the socket layer; this
 * is the same early string/policy gate js_fetch_start applies. */
struct ModulePolicy {
  bool doc_is_file = false;
  bool doc_is_private = false;
  bool trusted = false; /* file document or private-host document */
  std::string doc_origin;
};

static bool module_policy_check(Instance* inst, const std::string& url,
                                ModulePolicy* pol, std::string* err) {
  if (!inst) { *err = "module loader has no instance"; return false; }
  std::string doc_url;
  {
    std::lock_guard<std::mutex> lk(inst->mtx);
    doc_url = inst->final_url;
  }
  std::string dsch, dhost, dport, dpq;
  bool have_doc = url_split(doc_url, &dsch, &dhost, &dport, &dpq);
  pol->doc_is_file = have_doc && plat_lc(dsch) == "file";
  pol->doc_is_private = have_doc && url_is_private_host(dhost);
  pol->trusted = pol->doc_is_file || pol->doc_is_private;
  pol->doc_origin = url_origin(doc_url);
  for (unsigned char ch : url) {
    if (ch < 0x20 || ch == 0x7f) { *err = "invalid module URL"; return false; }
  }
  std::string sch, host, port, pq;
  if (!url_split(url, &sch, &host, &port, &pq)) { *err = "unsupported module URL"; return false; }
  sch = plat_lc(sch);
  if (sch != "http" && sch != "https" && sch != "file" && sch != "data") {
    *err = "unsupported module URL scheme";
    return false;
  }
  if (sch == "file" && !pol->doc_is_file) {
    *err = "local file access is blocked for web pages";
    return false;
  }
  if (sch == "data" && !pol->doc_is_file) {
    *err = "data: module imports are blocked for web pages";
    return false;
  }
  if ((sch == "http" || sch == "https") && !pol->trusted && url_is_private_host(host)) {
    *err = "request to a local address is blocked";
    return false;
  }
  return true;
}

JSModuleDef* module_loader(JSContext* ctx, const char* module_name, void* opaque) {
  Instance* inst = (Instance*)opaque;
  std::string url = module_name;
  ModulePolicy policy;
  std::string policy_err;
  if (!module_policy_check(inst, url, &policy, &policy_err)) {
    JS_ThrowReferenceError(ctx, "%s", policy_err.c_str());
    return nullptr;
  }
  /* Cache entries are namespaced by policy context: a module fetched under a
   * trusted document (file:/private host) or validated against one origin's
   * CORS rules must never be served to a differently-trusted document. */
  std::string cache_key = policy.trusted ? ("T\x01" + url)
                                         : ("G\x01" + policy.doc_origin + "\x01" + url);
  std::string code;
  {
    std::lock_guard<std::mutex> lk(g_module_mtx);
    auto it = g_module_cache.find(cache_key);
    if (it != g_module_cache.end()) code = it->second;
  }
  if (code.empty()) {
    /* Count against the same outstanding-request cap as js_fetch_start. */
    {
      bool too_many = false;
      {
        std::lock_guard<std::mutex> lk(inst->js_mtx);
        too_many = inst->fetches.size() + (size_t)inst->module_loads_inflight >= 64;
        if (!too_many) inst->module_loads_inflight++;
      }
      if (too_many) {
        JS_ThrowReferenceError(ctx, "too many pending requests");
        return nullptr;
      }
    }
    HttpResult r = fetch_sync(inst, url, "script", !policy.trusted);
    {
      std::lock_guard<std::mutex> lk(inst->js_mtx);
      inst->module_loads_inflight--;
    }
    if (!r.ok || r.status >= 400) {
      JS_ThrowReferenceError(ctx, "could not load module %s: %s", url.c_str(), r.err.c_str());
      return nullptr;
    }
    code.assign(r.body.begin(), r.body.end());
    {
      std::string ctype = r.header("Content-Type");
      std::string head = code.substr(0, 40);
      if (ctype.find("text/html") != std::string::npos ||
          head.rfind("<!DOCTYPE", 0) == 0 || head.rfind("<!doctype", 0) == 0 ||
          head.rfind("<html", 0) == 0) {
        JS_ThrowReferenceError(ctx, "module %s returned HTML (blocked or 404 page)", url.c_str());
        return nullptr;
      }
    }
    /* Cross-origin module responses require a matching
     * Access-Control-Allow-Origin (ES modules are CORS-mode fetches). */
    if (!policy.trusted && !policy.doc_origin.empty()) {
      std::string final_origin = url_origin(r.final_url.empty() ? url : r.final_url);
      if (!final_origin.empty() && final_origin != policy.doc_origin) {
        std::string acao = r.header("access-control-allow-origin");
        size_t ab = acao.find_first_not_of(" \t");
        size_t ae = acao.find_last_not_of(" \t");
        acao = ab == std::string::npos ? std::string() : acao.substr(ab, ae - ab + 1);
        if (acao != "*" && acao != policy.doc_origin) {
          JS_ThrowReferenceError(ctx, "module %s blocked by CORS policy", url.c_str());
          return nullptr;
        }
      }
    }
    module_cache_put(cache_key, code);
#ifdef LAYOUT_DEBUG
    engine_log(1, "[module] loaded %s (%d bytes)", url.c_str(), (int)code.size());
#endif
  }
  JSValue func;
  /* baseline interpreter improvement: try the bytecode cache first. We
   * prepend a 5-byte version tag to each cached blob so an upgrade of
   * QuickJS or our loader logic invalidates stale entries automatically. */
  std::vector<uint8_t> cached_bc;
  bytecode_cache_get(cache_key, &cached_bc);
  /* Persistent disk bytecode is trusted only for trusted documents
   * (file:/private-host): a shared cache directory must not be able to
   * plant bytecode that a public page then deserializes. Guarded loads
   * use the in-memory cache only (keyed by full-source hash below). */
  if (cached_bc.empty() && policy.trusted) {
    std::vector<uint8_t> disk_bc;
    if (sparkplug_disk_load(cache_key, code, &disk_bc) && !disk_bc.empty() &&
        disk_bc.size() >= 6 && memcmp(disk_bc.data(), k_bytecode_version_tag, 5) == 0) {
      cached_bc = std::move(disk_bc);
      bytecode_cache_put(cache_key, cached_bc);
    }
  }
  if (!cached_bc.empty() && cached_bc.size() >= 6 &&
      memcmp(cached_bc.data(), k_bytecode_version_tag, 5) == 0) {
    /* tag matches, hydrate directly from bytecode, skipping the parser
     * and the bytecode compiler. JS_ReadObject with JS_READ_OBJ_BYTECODE
     * returns the module function object ready for JS_EvalFunction. */
    const uint8_t* body = cached_bc.data() + 5;
    size_t body_len = cached_bc.size() - 5;
    func = JS_ReadObject(ctx, body, body_len, JS_READ_OBJ_BYTECODE);
    if (JS_IsException(func)) {
      /* bytecode was incompatible (e.g. QuickJS minor version changed at
       * runtime), fall through to recompile from source. */
      func = JS_NULL;
    }
  } else {
    func = JS_NULL;
  }
  if (JS_IsNull(func) || JS_IsException(func)) {
    { PerfScope jsp(g_perf.js_us, perf_js_depth());
      func = JS_Eval(ctx, code.c_str(), code.size(), url.c_str(),
                     JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    }
    if (JS_IsException(func)) return nullptr;
    /* serialize the compiled module to the bytecode cache for next time */
    size_t bc_size = 0;
    uint8_t* bc = JS_WriteObject(ctx, &bc_size, func, JS_WRITE_OBJ_BYTECODE);
    if (bc && bc_size > 0) {
      std::vector<uint8_t> blob;
      blob.reserve(5 + bc_size);
      blob.insert(blob.end(), k_bytecode_version_tag, k_bytecode_version_tag + 5);
      blob.insert(blob.end(), bc, bc + bc_size);
      js_free(ctx, bc);
      bytecode_cache_put(cache_key, blob);
      /* sparkplug: persist to disk (trusted documents only, see above) */
      if (policy.trusted) sparkplug_disk_store(cache_key, code, blob);
    } else if (bc) {
      js_free(ctx, bc);
    }
  }
  if (JS_IsException(func)) return nullptr;
  JSModuleDef* m = (JSModuleDef*)JS_VALUE_GET_PTR(func);
  JS_FreeValue(ctx, func);
  return m;
}

const char* ctx_doc_key = "__document__";

const char* k_js_prelude = R"PRELUDE(
/* window/self aliases: the engine exposes globals on globalThis */
if (typeof window === 'undefined') {
  globalThis.window = globalThis;
  globalThis.self = globalThis;
  globalThis.top = globalThis;
  globalThis.parent = globalThis;
  globalThis.frames = globalThis;
}
(function() {
"use strict";
// Node handles are opaque objects with .ptr = unique id; C primitives global
const C = globalThis.__sq;

let nodeCounter = 1;
const nodeMap = new Map(); // ptr -> JS wrapper

function wrap(ptr) {
  if (ptr === null || ptr === undefined) return null;
  /* cache by numeric node id so the same node always yields the same
   * wrapper object (native handles arrive as fresh objects each call) */
  let key = ptr;
  if (typeof ptr === 'object' && (typeof ptr._ptr === 'number' || typeof ptr._ptr === 'string'))
    key = ptr._ptr;
  let w = nodeMap.get(key);
  if (!w) { w = makeWrapper(ptr); nodeMap.set(key, w); }
  return w;
}

function makeWrapper(ptr) {
  const handler = {
    get(target, prop) { return Reflect.get(target, prop); }
  };
  const w = new SQNode(ptr);
  return w;
}

class SQStyle {
  constructor(node) {
    this._node = node;
    this._props = {};
    this._load();
  }
  _load() {
    const css = C.attr(this._node._ptr, 'style');
    this._props = {};
    if (css) {
      for (const decl of css.split(';')) {
        const i = decl.indexOf(':');
        if (i < 0) continue;
        const name = decl.slice(0, i).trim();
        const val = decl.slice(i + 1).trim();
        if (name) this._props[name] = val;
      }
    }
  }
  _save() {
    const parts = [];
    for (const k in this._props) parts.push(k + ': ' + this._props[k]);
    C.setAttr(this._node._ptr, 'style', parts.join('; '));
  }
  setProperty(name, val, prio) {
    name = String(name);
    if (val === null || val === undefined || val === '') delete this._props[name];
    else this._props[name] = String(val);
    this._save();
  }
  removeProperty(name) { delete this._props[name]; this._save(); }
  getPropertyValue(name) { return this._props[name] || ''; }
  item(i) { return Object.keys(this._props)[i] || ''; }
  get length() { return Object.keys(this._props).length; }
  get cssText() {
    const parts = [];
    for (const k in this._props) parts.push(k + ': ' + this._props[k]);
    return parts.join('; ');
  }
  set cssText(v) {
    this._props = {};
    if (v) {
      for (const decl of String(v).split(';')) {
        const i = decl.indexOf(':');
        if (i < 0) continue;
        this._props[decl.slice(0, i).trim()] = decl.slice(i + 1).trim();
      }
    }
    this._save();
  }
}

class SQClassList {
  constructor(node) { this._node = node; }
  _arr() {
    const c = C.attr(this._node._ptr, 'class');
    return c ? c.split(/\s+/).filter(x => x) : [];
  }
  _save(a) { C.setAttr(this._node._ptr, 'class', a.join(' ')); }
  add(...names) { const a = this._arr(); for (const n of names) if (!a.includes(n)) a.push(n); this._save(a); }
  remove(...names) { this._save(this._arr().filter(n => !names.includes(n))); }
  toggle(n, force) {
    const a = this._arr();
    const has = a.includes(n);
    if (force === undefined ? !has : force) { if (!has) a.push(n); this._save(a); return true; }
    this._save(a.filter(x => x !== n)); return false;
  }
  contains(n) { return this._arr().includes(n); }
  get length() { return this._arr().length; }
  item(i) { return this._arr()[i] || null; }
  toString() { return this._arr().join(' '); }
}

class SQNode {
  constructor(ptr) {
    // C bindings pass either an id (number/string) or the raw handle object
    while (ptr && typeof ptr === 'object' && ptr._ptr !== undefined && !(ptr instanceof SQNode === false && ptr.nodeType === undefined)) {
      if (typeof ptr._ptr === 'object' && ptr._ptr !== null && ptr._ptr._ptr !== undefined) { ptr = ptr._ptr; continue; }
      if (typeof ptr._ptr === 'number' || typeof ptr._ptr === 'string' || ptr._ptr === null) { ptr = ptr._ptr; }
      break;
    }
    this._ptr = ptr;
  }
  get nodeType() { return C.nodeType(this._ptr); }
  get tagName() {
    const t = C.tag(this._ptr);
    if (typeof t !== 'string') return t;
    /* SVG elements keep their adjusted case (foreignObject, ...); HTML uppercases */
    return C.nsUri(this._ptr) === 'http://www.w3.org/2000/svg' ? t : t.toUpperCase();
  }
  get nodeName() { return C.tag(this._ptr); }
  get namespaceURI() { return C.nsUri(this._ptr); }
  get parentNode() { return wrap(C.parent(this._ptr)); }
  get parentElement() { return wrap(C.parent(this._ptr)); }
  get firstChild() { return wrap(C.firstChild(this._ptr)); }
  get lastChild() { return wrap(C.lastChild(this._ptr)); }
  get nextSibling() { return wrap(C.nextSibling(this._ptr)); }
  get previousSibling() { return wrap(C.prevSibling(this._ptr)); }
  get ownerDocument() { return document; }
  get isConnected() { return true; }
  get childNodes() {
    const arr = C.childNodes(this._ptr);
    const out = [];
    for (let i = 0; i < arr.length; i++) out.push(wrap(arr[i]));
    out.item = (i) => out[i] || null;
    return out;
  }
  get children() {
    const out = [];
    for (const c of this.childNodes) if (c.nodeType === 1) out.push(c);
    out.item = (i) => out[i] || null;
    return out;
  }
  get childElementCount() { return this.children.length; }
  get firstElementChild() { const c = this.children; return c[0] || null; }
  get lastElementChild() { const c = this.children; return c[c.length - 1] || null; }
  get textContent() { return C.getText(this._ptr); }
  set textContent(v) {
    if (this.nodeType === 3) C.setText(this._ptr, String(v));
    else {
      C.removeAll(this._ptr);
      if (v !== '' && v !== null && v !== undefined) this.appendChild(document.createTextNode(String(v)));
    }
  }
  /* <template> content: exposed as a fragment holding the template's children
   * (moving it into a document imports the nodes) */
  get content() {
    const f = new SQFragment();
    if (this.nodeType === 1 && String(this.tagName || '').toLowerCase() === 'template') {
      for (const c of this.childNodes) f._fragment.push(c);
    }
    return f;
  }
  get innerHTML() { return C.getHtml(this._ptr); }
  set innerHTML(v) { C.setHtml(this._ptr, String(v)); }
  get outerHTML() { return C.getHtml(this._ptr); }
  get id() { return C.attr(this._ptr, 'id') || ''; }
  /* common URL attributes as properties. Browsers return "" (never null) for
   * a present element with no attribute, so code like `el.src.substring(5)`
   * in page bootstrap scripts cannot crash. Undefined is kept only for tags
   * that do not have the property at all. */
  get href() { return this._is_tag('a') || this._is_tag('link') || this._is_tag('area') ||
                    this._is_tag('base')
                    ? (C.attr(this._ptr, 'href') || '') : undefined; }
  set href(v) { if (v !== undefined) C.setAttr(this._ptr, 'href', String(v)); }
  get src() { return this._is_tag('img') || this._is_tag('script') || this._is_tag('iframe') ||
                    this._is_tag('video') || this._is_tag('audio') || this._is_tag('source') ||
                    this._is_tag('embed') || this._is_tag('track') || this._is_tag('input')
                    ? (C.attr(this._ptr, 'src') || '') : undefined; }
  set src(v) { if (v !== undefined) C.setAttr(this._ptr, 'src', String(v)); }
  /* more reflected string properties, same ""-not-null rule, tag-gated */
  get action() { return this._is_tag('form') ? (C.attr(this._ptr, 'action') || '') : undefined; }
  set action(v) { if (v !== undefined) C.setAttr(this._ptr, 'action', String(v)); }
  get cite() { return this._is_tag('blockquote') || this._is_tag('q') ||
                     this._is_tag('del') || this._is_tag('ins')
                     ? (C.attr(this._ptr, 'cite') || '') : undefined; }
  set cite(v) { if (v !== undefined) C.setAttr(this._ptr, 'cite', String(v)); }
  get data() { return this._is_tag('object') ? (C.attr(this._ptr, 'data') || '') : undefined; }
  set data(v) { if (v !== undefined) C.setAttr(this._ptr, 'data', String(v)); }
  get poster() { return this._is_tag('video') ? (C.attr(this._ptr, 'poster') || '') : undefined; }
  set poster(v) { if (v !== undefined) C.setAttr(this._ptr, 'poster', String(v)); }
  get name() { return this._is_tag('form') || this._is_tag('input') || this._is_tag('button') ||
                     this._is_tag('select') || this._is_tag('textarea') || this._is_tag('iframe') ||
                     this._is_tag('object') || this._is_tag('a') || this._is_tag('area') ||
                     this._is_tag('map') || this._is_tag('meta') || this._is_tag('param') ||
                     this._is_tag('frame')
                     ? (C.attr(this._ptr, 'name') || '') : undefined; }
  set name(v) { if (v !== undefined) C.setAttr(this._ptr, 'name', String(v)); }
  get type() {
    if (this._is_tag('button')) return C.attr(this._ptr, 'type') || 'submit';
    if (this._is_tag('input')) return C.attr(this._ptr, 'type') || 'text';
    if (this._is_tag('script') || this._is_tag('link') || this._is_tag('style') ||
        this._is_tag('embed') || this._is_tag('object') || this._is_tag('source') ||
        this._is_tag('track'))
      return C.attr(this._ptr, 'type') || '';
    return undefined;
  }
  set type(v) { if (v !== undefined) C.setAttr(this._ptr, 'type', String(v)); }
  _is_tag(t) { return this.nodeType === 1 && String(this.tagName || '').toLowerCase() === t; }
  /* shadow tree: JS-side fragment attached to the element; contents are
   * queryable from script but not painted by the layout engine */
  attachShadow(init) {
    if (this._shadowRoot) return this._shadowRoot;
    this._shadowRoot = new SQShadowRoot(this, init && init.mode ? init.mode : 'open');
    return this._shadowRoot;
  }
  get shadowRoot() {
    if (!this._shadowRoot) return null;
    return this._shadowRoot.mode === 'closed' ? null : this._shadowRoot;
  }
  set id(v) { C.setAttr(this._ptr, 'id', String(v)); }
  get className() { return C.attr(this._ptr, 'class') || ''; }
  set className(v) { C.setAttr(this._ptr, 'class', String(v)); }
  get style() {
    if (!this._style) this._style = new SQStyle(this);
    return this._style;
  }
  get classList() {
    if (!this._classList) this._classList = new SQClassList(this);
    return this._classList;
  }
  get dataset() {
    if (!this._dataset) {
      const self = this;
      this._dataset = new Proxy({}, {
        get(t, k) {
          const v = C.attr(self._ptr, 'data-' + kebab(k));
          return v === null ? undefined : v;
        },
        set(t, k, v) { C.setAttr(self._ptr, 'data-' + kebab(k), String(v)); return true; },
        deleteProperty(t, k) { C.removeAttr(self._ptr, 'data-' + kebab(k)); return true; },
        has(t, k) { return C.attr(self._ptr, 'data-' + kebab(k)) !== null; }
      });
    }
    return this._dataset;
  }
  getAttribute(name) { return C.attr(this._ptr, String(name)); }
  /* Dialog, popover and fullscreen are implemented in the page shim. The
   * open attribute remains the source of truth so CSS and selectors update
   * through the regular native attribute mutation path. */
  get open() { return this.hasAttribute('open'); }
  set open(v) { if (v) this.setAttribute('open', ''); else this.removeAttribute('open'); }
  show() {
    if (String(this.tagName || '').toLowerCase() !== 'dialog') throw new TypeError('show() is only valid on dialog');
    this.open = true;
    this.dispatchEvent(new SQEvent('beforetoggle', { cancelable: true }));
    this.dispatchEvent(new SQEvent('toggle'));
  }
  showModal() {
    if (String(this.tagName || '').toLowerCase() !== 'dialog') throw new TypeError('showModal() is only valid on dialog');
    if (this.open) throw new Error('dialog is already open');
    this.setAttribute('open', '');
    this.setAttribute('data-sq-modal', '');
    this.dispatchEvent(new SQEvent('beforetoggle', { cancelable: true }));
    this.dispatchEvent(new SQEvent('toggle'));
    const first = this.querySelector('[autofocus]');
    if (first && first.focus) first.focus(); else if (this.focus) this.focus();
  }
  close(value) {
    if (String(this.tagName || '').toLowerCase() !== 'dialog') throw new TypeError('close() is only valid on dialog');
    if (!this.open) return;
    this.returnValue = value === undefined ? '' : String(value);
    this.removeAttribute('open');
    this.removeAttribute('data-sq-modal');
    this.dispatchEvent(new SQEvent('close'));
  }
  showPopover() {
    if (!this.hasAttribute('popover')) throw new TypeError('element is not a popover');
    if (this.open) return;
    this.setAttribute('open', '');
    this.dispatchEvent(new SQEvent('toggle'));
  }
  hidePopover() {
    if (!this.hasAttribute('popover')) throw new TypeError('element is not a popover');
    if (!this.open) return;
    this.removeAttribute('open');
    this.dispatchEvent(new SQEvent('toggle'));
  }
  togglePopover(force) {
    const next = force === undefined ? !this.open : !!force;
    if (next) this.showPopover(); else this.hidePopover();
    return this.open;
  }
  requestFullscreen() {
    this.setAttribute('data-sq-fullscreen', '');
    document.fullscreenElement = this;
    this.dispatchEvent(new SQEvent('fullscreenchange'));
    document.dispatchEvent(new SQEvent('fullscreenchange'));
    return Promise.resolve();
  }
  /* deep clone implemented on the JS side (attributes copied by name) */
  cloneNode(deep) {
    const self = this;
    const nt = this.nodeType;
    if (nt === 3) return document.createTextNode(this.textContent || '');
    if (nt === 8) return document.createComment(this.textContent || '');
    if (nt !== 1) {
      const f = new SQFragment();
      if (deep) for (const c of this.childNodes) f._fragment.push(c.cloneNode(true));
      return f;
    }
    const el = document.createElement(this.tagName);
    for (const name of C.attrs(this._ptr)) {
      const v = C.attr(self._ptr, name);
      if (v !== null) C.setAttr(el._ptr, name, v);
    }
    if (deep) {
      for (const c of this.childNodes) el.appendChild(c.cloneNode(true));
    }
    return el;
  }
  setAttribute(name, val) { C.setAttr(this._ptr, String(name), val === null || val === undefined ? '' : String(val)); }
  removeAttribute(name) { C.removeAttr(this._ptr, String(name)); }
  hasAttribute(name) { return C.attr(this._ptr, String(name)) !== null; }
  hasAttributes() { return C.attrs(this._ptr).length > 0; }
  getAttributeNames() { return C.attrs(this._ptr); }
  appendChild(child) {
    if (child && child._fragment) {
      for (const c of child._fragment) this.appendChild(c);
      child._fragment = [];
      return child;
    }
    /* reflect async=false on scripts so the native insertion hook can run
     * them in insertion order instead of on arrival (the default) */
    if (child && typeof child.async === 'boolean' && !child.async) {
      try { C.setAttr(child._ptr, 'async', 'false'); } catch (e) {}
    }
    C.append(this._ptr, child._ptr);
    return child;
  }
  insertBefore(child, ref) {
    if (child && child._fragment) {
      for (const c of child._fragment) this.insertBefore(c, ref);
      child._fragment = [];
      return child;
    }
    if (child && typeof child.async === 'boolean' && !child.async) {
      try { C.setAttr(child._ptr, 'async', 'false'); } catch (e) {}
    }
    if (ref && ref._ptr !== undefined && C.parent(ref._ptr) !== null && ptrEq(C.parent(ref._ptr), this._ptr)) {
      C.insertBefore(this._ptr, child._ptr, ref._ptr);
    } else {
      C.append(this._ptr, child._ptr);
    }
    return child;
  }
  removeChild(child) { C.remove(this._ptr, child._ptr); return child; }
  insertAdjacentHTML(position, html) {
    const p = C.parent(this._ptr);
    if ((position === 'beforebegin' || position === 'afterend') && p === null) return;
    /* parse into a detached temp element, then move the nodes into place */
    const tmp = document.createElement('div');
    C.setHtml(tmp._ptr, String(html == null ? '' : html));
    const arr = C.childNodes(tmp._ptr);
    for (let i = 0; i < arr.length; i++) {
      const k = new SQNode(arr[i]);
      if (position === 'beforeend') {
        C.append(this._ptr, k._ptr);
      } else if (position === 'afterbegin') {
        C.insertBefore(this._ptr, k._ptr, C.firstChild(this._ptr));
      } else if (position === 'afterend') {
        C.insertBefore(p, k._ptr, C.nextSibling(this._ptr));
      } else if (position === 'beforebegin') {
        C.insertBefore(p, k._ptr, this._ptr);
      }
    }
  }
  insertAdjacentElement(position, el) {
    const p = C.parent(this._ptr);
    if ((position === 'beforebegin' || position === 'afterend') && p === null) return null;
    if (!el || el._ptr === undefined) return null;
    if (position === 'beforeend') C.append(this._ptr, el._ptr);
    else if (position === 'afterbegin') C.insertBefore(this._ptr, el._ptr, C.firstChild(this._ptr));
    else if (position === 'afterend') C.insertBefore(p, el._ptr, C.nextSibling(this._ptr));
    else if (position === 'beforebegin') C.insertBefore(p, el._ptr, this._ptr);
    return el;
  }
  insertAdjacentText(position, text) {
    const t = document.createTextNode(String(text == null ? '' : text));
    this.insertAdjacentElement(position, t);
    return t;
  }
  append(...nodes) { for (const n of nodes) this.appendChild(typeof n === 'object' ? n : document.createTextNode(String(n))); }
  prepend(...nodes) { for (const n of nodes.reverse()) this.insertBefore(typeof n === 'object' ? n : document.createTextNode(String(n)), this.firstChild); }
  remove() { const p = C.parent(this._ptr); if (p !== null) C.remove(p, this._ptr); }
  replaceChild(nu, old) { this.insertBefore(nu, old); this.removeChild(old); return old; }
  replaceWith(...nodes) {
    const p = C.parent(this._ptr);
    if (p === null) return;
    for (const n of nodes) {
      const real = typeof n === 'object' ? n : document.createTextNode(String(n));
      p.insertBefore(real, this);
    }
    p.removeChild(this);
  }
  contains(other) {
    let cur = other;
    while (cur) {
      if (cur === this) return true;
      cur = cur.parentNode;
    }
    return false;
  }
  closest(sel) {
    let cur = this;
    while (cur) {
      if (cur.matches && cur.matches(sel)) return cur;
      cur = cur.parentElement;
    }
    return null;
  }
  matches(sel) {
    return C.matches(this._ptr, String(sel));
  }
  querySelector(sel) {
    const all = C.querySelectorAll(this._ptr, String(sel));
    return all.length ? wrap(all[0]) : null;
  }
  querySelectorAll(sel) {
    const all = C.querySelectorAll(this._ptr, String(sel));
    const out = [];
    for (const p of all) out.push(wrap(p));
    out.item = (i) => out[i] || null;
    return out;
  }
  addEventListener(type, fn, opts) { addEventListenerImpl(this, type, fn, opts); }
  removeEventListener(type, fn, opts) { removeEventListenerImpl(this, type, fn, opts); }
  dispatchEvent(ev) { return dispatchImpl(this, ev); }
  /* viewport-relative rect (C.rect is in page coordinates) */
  getBoundingClientRect() {
    const r = C.rect(this._ptr);
    const top = r[1] - (globalThis.__sq_scroll_y || 0);
    return { x: r[0], y: top, width: r[2], height: r[3], top: top, left: r[0], right: r[0] + r[2], bottom: top + r[3], toJSON(){} };
  }
  get offsetWidth() { return C.rect(this._ptr)[2]; }
  get offsetHeight() { return C.rect(this._ptr)[3]; }
  /* identity / equality / tree position */
  isSameNode(other) {
    if (other === this) return true;
    return !!(other && this._ptr !== null && this._ptr !== undefined && other._ptr === this._ptr);
  }
  isEqualNode(other) {
    if (!other || other.nodeType !== this.nodeType) return false;
    if (other === this || this.isSameNode(other)) return true;
    if (this.nodeType === 3 || this.nodeType === 8)
      return String(this.textContent || '') === String(other.textContent || '');
    if (this.nodeType === 1) {
      if (String(this.tagName || '') !== String(other.tagName || '')) return false;
      const an = this.getAttributeNames ? this.getAttributeNames() : [];
      if (!other.getAttributeNames || an.length !== other.getAttributeNames().length) return false;
      for (const n of an) if (this.getAttribute(n) !== other.getAttribute(n)) return false;
    }
    const ac = this.childNodes || [], bc = other.childNodes || [];
    if (ac.length !== bc.length) return false;
    for (let i = 0; i < ac.length; i++) if (!ac[i].isEqualNode || !ac[i].isEqualNode(bc[i])) return false;
    return true;
  }
  compareDocumentPosition(other) {
    if (!other) throw new TypeError('compareDocumentPosition: node expected');
    if (this.isSameNode(other)) return 0;
    const contains = (anc, node) => { let c = node; while (c) { if (c === anc || (anc && node && anc._ptr !== null && anc._ptr !== undefined && c._ptr === anc._ptr)) return true; c = c.parentNode; } return false; };
    if (contains(other, this)) return 16; /* other contains this */
    if (contains(this, other)) return 32; /* this contains other */
    const chain = (n) => { const a = []; let c = n; while (c) { a.push(c); c = c.parentNode; } return a.reverse(); };
    const a = chain(this), b = chain(other);
    if (!a.length || !b.length || a[0] !== b[0]) return 1 | 64 | 4; /* disconnected */
    let i = 0;
    while (i < a.length && i < b.length && a[i] === b[i]) i++;
    const parent = a[i - 1];
    const kids = parent ? [].slice.call(parent.childNodes || []) : [];
    return kids.indexOf(b[i]) < kids.indexOf(a[i]) ? 2 : 4; /* preceding / following */
  }
  getRootNode() {
    let cur = this;
    while (cur && cur.parentNode) cur = cur.parentNode;
    return cur || this;
  }
  focus() {
    try {
      if (this.nodeType !== 1 || !__sqIsFocusable(this)) return;
      if (document._activeElement === this) return;
      const old = document._activeElement || null;
      document._activeElement = this;
      try { if (globalThis.__sq_set_focus) globalThis.__sq_set_focus(this._ptr); } catch (e) {}
      if (old && old !== this) {
        __sqDispatchFocus(old, 'blur', this, false);
        __sqDispatchFocus(old, 'focusout', this, true);
      }
      __sqDispatchFocus(this, 'focus', old, false);
      __sqDispatchFocus(this, 'focusin', old, true);
    } catch (e) {}
  }
  blur() {
    try {
      if (document._activeElement !== this) return;
      document._activeElement = null;
      try { if (globalThis.__sq_set_focus) globalThis.__sq_set_focus(null); } catch (e) {}
      __sqDispatchFocus(this, 'blur', null, false);
      __sqDispatchFocus(this, 'focusout', null, true);
    } catch (e) {}
  }
  /* activation behavior: dispatch a click, then follow the default action
   * for anchors and submit buttons (unless a handler prevented it) */
  click() {
    const ev = new SQEvent('click', { bubbles: true, cancelable: true });
    ev.target = this;
    try { dispatchImpl(this, ev); } catch (e) {}
    if (ev.defaultPrevented) return;
    try {
      const tag = String(this.tagName || '').toLowerCase();
      if ((tag === 'a' || tag === 'area')) {
        const href = this.getAttribute ? this.getAttribute('href') : null;
        if (href) globalThis.__sq_navigate(href);
      } else if (tag === 'button' || tag === 'input') {
        const ty = String(this.type || '').toLowerCase();
        const popTarget = this.getAttribute ? this.getAttribute('popovertarget') : null;
        if (popTarget) {
          const pop = document.getElementById(popTarget);
          if (pop && pop.togglePopover) pop.togglePopover();
        }
        const form = this.closest ? this.closest('form') : null;
        if (form && (ty === 'submit' || ty === 'image')) form.submit();
      } else if (tag === 'label') {
        let target = this.control || null;
        if (!target) {
          const id = this.getAttribute ? this.getAttribute('for') : null;
          if (id) target = document.getElementById(id);
        }
        if (target && target !== this && target.click) target.click();
      }
    } catch (e) {}
  }
  scrollIntoView(options) {
    try {
      const r = this.getBoundingClientRect();
      if (!r || (!r.width && !r.height)) return;
      const block = options && options.block ? String(options.block) : 'start';
      const cur = globalThis.__sq_scroll_y || 0;
      const vh = globalThis.innerHeight || 0;
      let target;
      if (block === 'center') target = cur + r.top - Math.max(0, (vh - r.height) / 2);
      else if (block === 'end' || block === 'nearest') target = cur + r.bottom - vh;
      else target = cur + r.top;
      if (typeof globalThis.__sq_scroll_set === 'function')
        globalThis.__sq_scroll_set(Math.max(0, target));
    } catch (e) {}
  }
  /* inner-container scrolling is not modeled: delegate the delta to the
   * window scroller so calls at least move the right way */
  scrollTo(x, y) {
    let top = 0;
    if (x && typeof x === 'object') top = typeof x.top === 'number' ? x.top : 0;
    else if (typeof y === 'number') top = y;
    try { globalThis.scrollBy(0, top); } catch (e) {}
  }
  scrollBy(x, y) {
    let dy = 0;
    if (x && typeof x === 'object') dy = typeof x.top === 'number' ? x.top : 0;
    else if (typeof y === 'number') dy = y;
    try { globalThis.scrollBy(0, dy); } catch (e) {}
  }
  scroll() { this.scrollTo.apply(this, arguments); }
  submit() {
    if (String(this.tagName || '').toLowerCase() === 'form') __sqSubmitForm(this);
  }
  requestSubmit() { this.submit(); }
  get value() { return this.getAttribute('value') || ''; }
  set value(v) { this.setAttribute('value', v); }
  get checked() { return this.hasAttribute('checked'); }
  set checked(v) { if (v) this.setAttribute('checked', ''); else this.removeAttribute('checked'); }
  get disabled() { return this.hasAttribute('disabled'); }
  set disabled(v) { if (v) this.setAttribute('disabled', ''); else this.removeAttribute('disabled'); }
  get hidden() { return this.hasAttribute('hidden'); }
  set hidden(v) { if (v) this.setAttribute('hidden', ''); else this.removeAttribute('hidden'); }
}

function kebab(k) {
  return String(k).replace(/[A-Z]/g, m => '-' + m.toLowerCase());
}
function ptrEq(a, b) {
  return a === b || (a && b && a.ptr === b.ptr);
}

// fragment
class SQFragment extends SQNode {
  constructor() { super('__fragment__'); this._fragment = []; this._ptr = null; this.nodeTypeValue = 11; }
  get nodeType() { return 11; }
  /* fragments live JS-side; traversal and insertion operate on _fragment */
  get childNodes() { return this._fragment.slice(); }
  get firstChild() { return this._fragment[0] || null; }
  get lastChild() { return this._fragment[this._fragment.length - 1] || null; }
  get textContent() { return this._fragment.map(c => c.textContent || '').join(''); }
  appendChild(child) {
    if (child && child._fragment) {
      for (const c of child._fragment) this.appendChild(c);
      child._fragment = [];
      return child;
    }
    this._fragment.push(child);
    return child;
  }
  insertBefore(child, ref) {
    if (child && child._fragment) {
      for (const c of child._fragment) this.insertBefore(c, ref);
      child._fragment = [];
      return child;
    }
    const i = ref ? this._fragment.indexOf(ref) : -1;
    if (i < 0) this._fragment.push(child);
    else this._fragment.splice(i, 0, child);
    return child;
  }
  removeChild(child) {
    const i = this._fragment.indexOf(child);
    if (i >= 0) this._fragment.splice(i, 1);
    return child;
  }
}

// events
const eventListeners = new Map(); // key: nodeptr + type -> Set<fn>

function listenerKey(node, type) {
  let p = (node && node._ptr !== undefined) ? node._ptr : node;
  if (p !== null && typeof p === 'object' && p._ptr !== undefined) p = p._ptr;
  let k;
  try { k = String(p); } catch (e) { k = 'obj#' + (node && node.__uid ? node.__uid : Math.random()); }
  return k + '\u0000' + type;
}
function __sqCaptureOf(opts) {
  return typeof opts === 'boolean' ? opts : !!(opts && opts.capture);
}
function __sqListenerEntry(fn, opts) {
  const o = opts && typeof opts === 'object' ? opts : null;
  return { fn: fn, capture: __sqCaptureOf(opts), once: !!(o && o.once), passive: !!(o && o.passive) };
}
function __sqRemoveListenerEntry(current, type, entry) {
  if (current === globalThis) {
    const s = listeners.get(type);
    if (s) s.delete(entry);
    return;
  }
  if (current && current._listeners instanceof Map) {
    const s = current._listeners.get(type);
    if (s) s.delete(entry);
    return;
  }
  const s = eventListeners.get(listenerKey(current, type));
  if (s) s.delete(entry);
}
function addEventListenerImpl(node, type, fn, opts) {
  if (typeof fn !== 'function') return;
  const e = __sqListenerEntry(fn, opts);
  const k = listenerKey(node, type);
  if (!eventListeners.has(k)) eventListeners.set(k, new Set());
  const s = eventListeners.get(k);
  for (const x of s) if (x.fn === fn && x.capture === e.capture) return; /* duplicate */
  s.add(e);
}
function removeEventListenerImpl(node, type, fn, opts) {
  const k = listenerKey(node, type);
  const s = eventListeners.get(k);
  if (!s) return;
  const cap = __sqCaptureOf(opts);
  for (const x of [...s]) if (x.fn === fn && x.capture === cap) s.delete(x);
}
/* Full propagation dispatch: capture (window..parent), target, then bubble
 * (parent..window) when ev.bubbles. Works for SQEvent instances and for the
 * plain event objects built by the native click dispatcher. */
function dispatchImpl(node, ev) {
  if (!node || !ev || !ev.type) return true;
  if (!ev.target) ev.target = node;
  const tgt = ev.target;
  if (typeof ev.composedPath !== 'function')
    ev.composedPath = function () { return (ev._path || []).slice(); };
  const path = [];
  const seen = new Set();
  let cur = tgt;
  while (cur && !seen.has(cur)) {
    seen.add(cur);
    path.push(cur);
    if (cur === globalThis) break;
    cur = cur.parentNode || null;
  }
  const top = path[path.length - 1];
  if (top && top !== globalThis && top.nodeType === 9) path.push(globalThis);
  ev._path = path.slice();
  const stopped = () => !!(ev._propagationStopped || ev._immediateStopped);
  const invokeAt = (current, phase) => {
    ev.currentTarget = current;
    ev.eventPhase = phase;
    let entries = [];
    if (current === globalThis) {
      const s = listeners.get(ev.type);
      if (s) entries = [...s];
    } else if (current && current._listeners instanceof Map) {
      const s = current._listeners.get(ev.type);
      if (s) entries = [...s];
    } else {
      const s = eventListeners.get(listenerKey(current, ev.type));
      if (s) entries = [...s];
    }
    for (const e of entries) {
      if (ev._immediateStopped) return true;
      if (phase === 1 && !e.capture) continue;
      if (phase === 3 && e.capture) continue;
      if (e.once) __sqRemoveListenerEntry(current, ev.type, e);
      if (e.passive) ev._passiveNow = true;
      try { e.fn.call(current, ev); } catch (err) { try { console.error(err && err.stack || err); } catch (_) {} }
      ev._passiveNow = false;
      if (ev._immediateStopped) return true;
    }
    if (phase !== 1 && current) {
      let prop = null;
      try { prop = current['on' + ev.type]; } catch (err) { prop = null; }
      if (typeof prop === 'function') {
        try { prop.call(current, ev); } catch (err) { try { console.error(err && err.stack || err); } catch (_) {} }
      }
    }
    return !!ev._immediateStopped;
  };
  let halted = false;
  for (let i = path.length - 1; i >= 1 && !halted; i--) {
    halted = invokeAt(path[i], 1);
    if (stopped()) halted = true;
  }
  if (!halted) halted = invokeAt(tgt, 2);
  if (!halted && ev.bubbles) {
    for (let i = 1; i < path.length; i++) {
      halted = invokeAt(path[i], 3);
      if (stopped()) { halted = true; break; }
    }
  }
  ev.currentTarget = null;
  ev.eventPhase = 0;
  return !(ev.cancelable && ev.defaultPrevented);
}

class SQEvent {
  constructor(type, init) {
    init = init || {};
    this.type = String(type === undefined ? '' : type);
    this.detail = init.detail !== undefined ? init.detail : null;
    this.bubbles = !!init.bubbles;
    this.cancelable = !!init.cancelable;
    this.composed = !!init.composed;
    this.defaultPrevented = false;
    this.target = null;
    this.currentTarget = null;
    this.eventPhase = 0;
    this.timeStamp = Date.now();
    this.isTrusted = false;
    this._propagationStopped = false;
    this._immediateStopped = false;
    this._passiveNow = false;
    this._path = [];
  }
  preventDefault() { if (this.cancelable && !this._passiveNow) this.defaultPrevented = true; }
  stopPropagation() { this._propagationStopped = true; }
  stopImmediatePropagation() { this._propagationStopped = true; this._immediateStopped = true; }
  composedPath() { return this._path ? this._path.slice() : (this.target ? [this.target] : []); }
  /* legacy init-style constructors, still used by polyfills */
  initEvent(type, bubbles, cancelable) {
    this.type = String(type);
    this.bubbles = !!bubbles;
    this.cancelable = !!cancelable;
    this.defaultPrevented = false;
    this._propagationStopped = false;
    this._immediateStopped = false;
    return this;
  }
  initCustomEvent(type, bubbles, cancelable, detail) {
    this.initEvent(type, bubbles, cancelable);
    this.detail = detail;
    return this;
  }
}
class SQCustomEvent extends SQEvent {
  constructor(type, init) { super(type, init); }
}
function __sqModState(init, key) {
  return { Alt: !!init.altKey, Control: !!init.ctrlKey, Meta: !!init.metaKey, Shift: !!init.shiftKey }[key] || false;
}
class SQMouseEvent extends SQEvent {
  constructor(type, init) {
    init = init || {};
    super(type, init);
    this.clientX = init.clientX || 0; this.clientY = init.clientY || 0;
    this.screenX = init.screenX || 0; this.screenY = init.screenY || 0;
    this.button = init.button || 0; this.buttons = init.buttons || 0;
    this.altKey = !!init.altKey; this.ctrlKey = !!init.ctrlKey;
    this.shiftKey = !!init.shiftKey; this.metaKey = !!init.metaKey;
    this.relatedTarget = init.relatedTarget || null;
    this.movementX = init.movementX || 0; this.movementY = init.movementY || 0;
  }
  getModifierState(key) { return __sqModState(this, key); }
}
class SQPointerEvent extends SQMouseEvent {
  constructor(type, init) {
    init = init || {};
    super(type, init);
    this.pointerId = init.pointerId || 0;
    this.pointerType = init.pointerType || 'mouse';
    this.isPrimary = init.isPrimary !== undefined ? !!init.isPrimary : true;
    this.width = init.width || 0; this.height = init.height || 0;
    this.pressure = init.pressure || 0;
  }
}
class SQKeyboardEvent extends SQEvent {
  constructor(type, init) {
    init = init || {};
    super(type, init);
    this.key = init.key !== undefined ? String(init.key) : '';
    this.code = init.code !== undefined ? String(init.code) : '';
    this.location = init.location || 0;
    this.repeat = !!init.repeat;
    this.isComposing = false;
    this.altKey = !!init.altKey; this.ctrlKey = !!init.ctrlKey;
    this.shiftKey = !!init.shiftKey; this.metaKey = !!init.metaKey;
  }
  getModifierState(key) { return __sqModState(this, key); }
}
class SQFocusEvent extends SQEvent {
  constructor(type, init) {
    init = init || {};
    super(type, init);
    this.relatedTarget = init.relatedTarget || null;
  }
}
class SQInputEvent extends SQEvent {
  constructor(type, init) {
    init = init || {};
    super(type, init);
    this.data = init.data !== undefined ? init.data : null;
    this.inputType = init.inputType || '';
    this.isComposing = false;
  }
}
globalThis.Event = SQEvent;
globalThis.CustomEvent = SQCustomEvent;
globalThis.UIEvent = SQEvent;
globalThis.MouseEvent = SQMouseEvent;
globalThis.PointerEvent = SQPointerEvent;
globalThis.KeyboardEvent = SQKeyboardEvent;
globalThis.FocusEvent = SQFocusEvent;
globalThis.InputEvent = SQInputEvent;

/* focus system helpers */
function __sqIsFocusable(el) {
  if (!el || el.nodeType !== 1) return false;
  if (el.hasAttribute && el.hasAttribute('disabled')) return false;
  const ti = el.getAttribute ? el.getAttribute('tabindex') : null;
  if (ti !== null && ti !== undefined && ti !== '') return true;
  const tag = String(el.tagName || '').toLowerCase();
  if (tag === 'a' || tag === 'area')
    return !!(el.getAttribute && el.getAttribute('href') !== null);
  if (tag === 'input' || tag === 'select' || tag === 'textarea' || tag === 'button') {
    const ty = String((el.getAttribute && el.getAttribute('type')) || '').toLowerCase();
    return ty !== 'hidden';
  }
  if (tag === 'iframe') return true;
  const ce = el.getAttribute ? el.getAttribute('contenteditable') : null;
  if (ce !== null && ce !== undefined && String(ce).toLowerCase() !== 'false') return true;
  return false;
}
function __sqIsSequentiallyFocusable(el) {
  if (!__sqIsFocusable(el)) return false;
  const ti = el.getAttribute ? el.getAttribute('tabindex') : null;
  if (ti !== null && ti !== undefined && String(ti).trim() !== '') {
    const n = parseInt(ti, 10);
    if (!isNaN(n)) return n >= 0;
  }
  return true;
}
function __sqDispatchFocus(el, type, related, bubbles) {
  try { dispatchImpl(el, new SQFocusEvent(type, { bubbles: bubbles, cancelable: false, relatedTarget: related || null })); } catch (e) {}
}
/* sync JS-side focus state after the native click-focus path changed it */
globalThis.__sq_native_focus_changed = function () {
  try {
    let next = null;
    if (globalThis.__sq_get_focus) {
      const raw = globalThis.__sq_get_focus();
      if (raw) next = wrap(raw);
    }
    const prev = document._activeElement || null;
    if (prev === next) return;
    document._activeElement = next;
    if (prev) {
      __sqDispatchFocus(prev, 'blur', next, false);
      __sqDispatchFocus(prev, 'focusout', next, true);
    }
    if (next) {
      __sqDispatchFocus(next, 'focus', prev, false);
      __sqDispatchFocus(next, 'focusin', prev, true);
    }
  } catch (e) {}
};
globalThis.__sq_focus_next = function (reverse) {
  try {
    const all = [].slice.call(document.getElementsByTagName('*'));
    const list = all.filter(__sqIsSequentiallyFocusable);
    const positives = list.filter((e) => {
      const t = e.getAttribute('tabindex');
      return t !== null && parseInt(t, 10) > 0;
    });
    positives.sort((a, b) => parseInt(a.getAttribute('tabindex'), 10) - parseInt(b.getAttribute('tabindex'), 10));
    const ordered = positives.concat(list.filter((e) => positives.indexOf(e) < 0));
    if (!ordered.length) return false;
    const cur = document._activeElement || null;
    const idx = ordered.indexOf(cur);
    let nextIdx;
    if (reverse) nextIdx = idx <= 0 ? ordered.length - 1 : idx - 1;
    else nextIdx = (idx < 0 || idx + 1 >= ordered.length) ? 0 : idx + 1;
    const target = ordered[nextIdx];
    if (target && target.focus) { target.focus(); return true; }
  } catch (e) {}
  return false;
};
function __sqKeyInfo(vk, mods) {
  const shift = !!(mods & 1);
  const named = {
    8: ['Backspace', 'Backspace'], 9: ['Tab', 'Tab'], 13: ['Enter', 'Enter'],
    16: ['Shift', 'ShiftLeft'], 17: ['Control', 'ControlLeft'], 18: ['Alt', 'AltLeft'],
    27: ['Escape', 'Escape'], 32: [' ', 'Space'], 33: ['PageUp', 'PageUp'],
    34: ['PageDown', 'PageDown'], 35: ['End', 'End'], 36: ['Home', 'Home'],
    37: ['ArrowLeft', 'ArrowLeft'], 38: ['ArrowUp', 'ArrowUp'],
    39: ['ArrowRight', 'ArrowRight'], 40: ['ArrowDown', 'ArrowDown'],
    45: ['Insert', 'Insert'], 46: ['Delete', 'Delete'], 91: ['Meta', 'MetaLeft'],
    93: ['ContextMenu', 'ContextMenu'],
  };
  if (named[vk]) return { key: named[vk][0], code: named[vk][1], printable: vk === 32 };
  if (vk >= 112 && vk <= 123) { const f = 'F' + (vk - 111); return { key: f, code: f, printable: false }; }
  if (vk >= 65 && vk <= 90) {
    const ch = String.fromCharCode(vk);
    return { key: shift ? ch : ch.toLowerCase(), code: 'Key' + ch, printable: true };
  }
  if (vk >= 48 && vk <= 57) {
    const d = String.fromCharCode(vk);
    const shifted = { '1': '!', '2': '@', '3': '#', '4': '$', '5': '%', '6': '^', '7': '&', '8': '*', '9': '(', '0': ')' };
    return { key: shift ? shifted[d] : d, code: 'Digit' + d, printable: true };
  }
  const oem = {
    186: [';', 'Semicolon', ':'], 187: ['=', 'Equal', '+'], 188: [',', 'Comma', '<'],
    189: ['-', 'Minus', '_'], 190: ['.', 'Period', '>'], 191: ['/', 'Slash', '?'],
    192: ['`', 'Backquote', '~'], 219: ['[', 'BracketLeft', '{'], 220: ['\\', 'Backslash', '|'],
    221: [']', 'BracketRight', '}'], 222: ["'", 'Quote', '"'],
  };
  if (oem[vk]) return { key: shift ? oem[vk][2] : oem[vk][0], code: oem[vk][1], printable: true };
  return { key: 'Unidentified', code: '', printable: false };
}
/* native key forwarding entry point (mods: 1 shift, 2 ctrl, 4 alt, 8 meta);
 * returns true when the keydown/keyup was default-prevented */
globalThis.__sq_handle_key = function (vk, down, mods) {
  try {
    const target = document.activeElement || document.body;
    if (!target) return false;
    const info = __sqKeyInfo(vk | 0, mods | 0);
    const modsObj = {
      shiftKey: !!(mods & 1), ctrlKey: !!(mods & 2), altKey: !!(mods & 4), metaKey: !!(mods & 8),
    };
    const ev = new SQKeyboardEvent(down ? 'keydown' : 'keyup', Object.assign({}, modsObj, {
      bubbles: true, cancelable: true, key: info.key, code: info.code, repeat: false,
    }));
    dispatchImpl(target, ev);
    const prevented = !!ev.defaultPrevented;
    if (!prevented) {
      if (down && info.printable && !(mods & 2) && !(mods & 8)) {
        dispatchImpl(target, new SQKeyboardEvent('keypress', Object.assign({}, modsObj, {
          bubbles: true, cancelable: true, key: info.key, code: info.code,
        })));
      }
      const tag = String(target.tagName || '').toLowerCase();
      if (down && info.key === 'Enter' && (tag === 'a' || tag === 'button' || tag === 'input')) {
        if (target.click) target.click();
      } else if (!down && info.key === ' ' && (tag === 'button' || tag === 'input')) {
        const ty = String(target.type || '').toLowerCase();
        if (tag === 'button' || ty === 'button' || ty === 'submit' || ty === 'checkbox' || ty === 'radio') {
          if (target.click) target.click();
        }
      }
    }
    return prevented;
  } catch (e) { return false; }
};

// document
class SQDocument extends SQNode {
  constructor() { super(globalThis.__sq_doc_ptr); }
  get nodeType() { return 9; }
  get documentElement() { return wrap(C.documentElement()); }
  get body() { return wrap(C.bodyElement()); }
  get activeElement() {
    try {
      if (globalThis.__sq_get_focus) {
        const raw = globalThis.__sq_get_focus();
        if (raw) return wrap(raw);
      }
    } catch (e) {}
    return this._activeElement || this.body;
  }
  get head() { return wrap(C.headElement()); }
  /* document.scripts/images/forms/links: HTMLCollection-ish arrays. Page
   * bootstraps do Array.from(document.scripts); without this it throws
   * "cannot read property 'Symbol.iterator' of undefined". */
  get scripts() { return this.getElementsByTagName('script'); }
  get images() { return this.getElementsByTagName('img'); }
  get forms() { return this.getElementsByTagName('form'); }
  get links() { return this.getElementsByTagName('a'); }
  /* standard Document properties apps expect; defaultView in particular is
   * how Closure-style bundles reach window.devicePixelRatio */
  get defaultView() { return globalThis.window; }
  get fullscreenEnabled() { return true; }
  exitFullscreen() {
    const old = this.fullscreenElement || null;
    if (old) old.removeAttribute('data-sq-fullscreen');
    this.fullscreenElement = null;
    if (old) old.dispatchEvent(new SQEvent('fullscreenchange'));
    this.dispatchEvent(new SQEvent('fullscreenchange'));
    return Promise.resolve();
  }
  get currentScript() {
    const raw = globalThis.__sq_current_script;
    if (!raw) return null;
    let el = null;
    try { el = wrap(raw); } catch (e) { el = null; }
    if (!el) return null;
    /* Script elements are more useful than plain nodes: `.src` must be a
     * string (not null) and `.type`/`.async`/`.defer` are read by loaders. */
    try {
      if (!el.__sq_script_props) {
        Object.defineProperty(el, '__sq_script_props', { value: true });
        Object.defineProperty(el, 'src', {
          configurable: true,
          get() { return C.attr(this._ptr, 'src') || ''; }
        });
        Object.defineProperty(el, 'type', {
          configurable: true,
          get() { return C.attr(this._ptr, 'type') || ''; }
        });
        Object.defineProperty(el, 'async', { configurable: true, value: false });
        Object.defineProperty(el, 'defer', { configurable: true, value: false });
      }
    } catch (e) {}
    return el;
  }
  get visibilityState() { return 'visible'; }
  get hidden() { return false; }
  get characterSet() { return 'UTF-8'; }
  get charset() { return 'UTF-8'; }
  get contentType() { return 'text/html'; }
  get compatMode() { return 'CSS1Compat'; }
  get readyState() { return globalThis.__sq_ready_state || 'loading'; }
  hasFocus() { return true; }
  execCommand() { return false; }
  createRange() { return new SQRange(); }
  getSelection() { return globalThis.getSelection ? globalThis.getSelection() : null; }
  importNode(node, deep) {
    if (!node || typeof node.cloneNode !== 'function')
      throw new TypeError('importNode: node expected');
    return node.cloneNode(!!deep);
  }
  adoptNode(node) {
    if (!node) throw new TypeError('adoptNode: node expected');
    if (node.parentNode) node.parentNode.removeChild(node);
    return node;
  }
  /* deepest element whose layout box contains the viewport point, topmost
   * first (approximated from layout boxes; later/deeper paint order wins) */
  elementsFromPoint(x, y) {
    const px = Number(x) || 0;
    const py = (Number(y) || 0) + (globalThis.__sq_scroll_y || 0);
    let all = [];
    try { all = [].slice.call(this.getElementsByTagName('*')); } catch (e) { return []; }
    const hits = [];
    for (const el of all) {
      try {
        const r = C.rect(el._ptr);
        if (r[2] > 0 && r[3] > 0 && px >= r[0] && px < r[0] + r[2] && py >= r[1] && py < r[1] + r[3]) {
          let depth = 0, a = el;
          while (a) { depth++; a = a.parentNode; }
          hits.push({ el: el, depth: depth, area: r[2] * r[3], order: hits.length });
        }
      } catch (e) {}
    }
    hits.sort((p, q) => (q.depth - p.depth) || (p.area - q.area) || (q.order - p.order));
    return hits.map((h) => h.el);
  }
  elementFromPoint(x, y) {
    const els = this.elementsFromPoint(x, y);
    return els.length ? els[0] : null;
  }
  get fonts() {
    return this._fonts || (this._fonts = {
      ready: Promise.resolve(), status: 'loaded',
      add() {}, 'delete'() {}, clear() {}, has() { return false; }, forEach() {},
      check() { return true; }, addEventListener() {}, removeEventListener() {},
    });
  }
  get title() { return C.title(); }
  set title(v) { C.setTitle(String(v)); }
  get location() { return globalThis.location; }
  get URL() { return globalThis.location.href; }
  get cookie() { return globalThis.__sq_cookie_get ? globalThis.__sq_cookie_get() : ''; }
  set cookie(v) { if (globalThis.__sq_cookie_set) globalThis.__sq_cookie_set(String(v)); }
  get documentURI() { return globalThis.location.href; }
  get baseURI() { return globalThis.location.href; }
  get referrer() { return globalThis.__sq_referrer || ''; }
  /* minimal CSSOM list: viewport-units polyfills walk
   * document.styleSheets, so expose an empty list (the engine handles vh/vw
   * natively and the polyfill then has nothing to patch). */
  get styleSheets() { return this._sheets || (this._sheets = []); }
  createElement(tag) {
    const el = wrap(C.createElement(String(tag)));
    try { if (globalThis.customElements) globalThis.customElements.upgrade(el); } catch (e) {}
    return el;
  }
  createElementNS(ns, tag) { return wrap(C.createElement(String(tag), String(ns))); }
  createTextNode(t) { return wrap(C.createTextNode(String(t))); }
  createComment(t) { return wrap(C.createComment(String(t || ''))); }
  createDocumentFragment() { return new SQFragment(); }
  /* DOM walker: pre-collects the subtree in document order; the filter
   * argument is accepted and ignored (callers pass NodeFilter constants) */
  __make_walker(root) {
    const nodes = [];
    (function collect(n) {
      if (!n) return;
      nodes.push(n);
      const kids = n.childNodes;
      for (let i = 0; i < kids.length; i++) collect(kids[i]);
    })(root);
    let idx = -1;
    return {
      root: root, currentNode: root,
      nextNode() { idx++; return idx < nodes.length ? nodes[idx] : null; },
      previousNode() { idx--; return idx >= 0 ? nodes[idx] : null; },
      firstChild() { return nodes[0] || null; },
      lastChild() { return nodes[nodes.length - 1] || null; },
      parentNode() { return root.parentNode; },
    };
  }
  createTreeWalker(root) { return this.__make_walker(root); }
  createNodeIterator(root) { return this.__make_walker(root); }
  /* inert document factory: real detached elements, never attached to the page */
  get implementation() {
    if (!this._impl) {
      const self = this;
      this._impl = {
        createHTMLDocument(title) {
          const html = document.createElement('html');
          const head = document.createElement('head');
          const body = document.createElement('body');
          html.appendChild(head);
          html.appendChild(body);
          return {
            documentElement: html, head: head, body: body,
            title: title || '', nodeType: 9, nodeValue: null,
            createElement: (t) => document.createElement(t),
            createElementNS: (ns, t) => document.createElementNS(ns, t),
            createTextNode: (t) => document.createTextNode(t),
            createComment: (t) => document.createComment(t),
            createDocumentFragment: () => new SQFragment(),
            createEvent: (t) => self.createEvent(t),
            appendChild(n) { html.appendChild(n); return n; },
            removeChild(n) { html.removeChild(n); return n; },
            getElementById() { return null; },
            getElementsByTagName() { return []; },
            getElementsByClassName() { return []; },
            querySelector() { return null; },
            querySelectorAll() { return []; },
            addEventListener() {}, removeEventListener() {}, dispatchEvent() { return true; },
          };
        },
        hasFeature() { return true; },
      };
    }
    return this._impl;
  }
  createEvent(type) {
    const t = String(type).toLowerCase().replace(/events$/, '');
    if (t === 'customevent') return new SQCustomEvent('custom', {});
    return new SQEvent(t, {});
  }
  getElementById(id) { return wrap(C.getElementById(String(id))); }
  getElementsByTagName(tag) {
    const out = [];
    for (const p of C.querySelectorAll(null, String(tag).toLowerCase())) out.push(wrap(p));
    out.item = (i) => out[i] || null;
    return out;
  }
  getElementsByClassName(cls) {
    const out = [];
    for (const p of C.querySelectorAll(null, '.' + String(cls))) out.push(wrap(p));
    out.item = (i) => out[i] || null;
    return out;
  }
  querySelector(sel) {
    const all = C.querySelectorAll(null, String(sel));
    return all.length ? wrap(all[0]) : null;
  }
  querySelectorAll(sel) {
    const out = [];
    for (const p of C.querySelectorAll(null, String(sel))) out.push(wrap(p));
    out.item = (i) => out[i] || null;
    return out;
  }
  addEventListener(type, fn, opts) { addEventListenerImpl(this, type, fn, opts); }
  removeEventListener(type, fn) { removeEventListenerImpl(this, type, fn); }
  dispatchEvent(ev) { return dispatchImpl(this, ev); }
  /* View Transitions API: document.startViewTransition(cb) -> ViewTransition
   * The native side captures before/after snapshots of every element tagged
   * with `view-transition-name` and animates a crossfade between them. The
   * returned object exposes finished/updateCallbackDone/skipTransition(). */
  startViewTransition(cb) {
    if (typeof cb !== 'function') {
      const p = Promise.reject(new TypeError('startViewTransition requires a function'));
      return { finished: p, updateCallbackDone: p, ready: p, skipTransition() {} };
    }
    return globalThis.__sq_start_view_transition(cb);
  }
}

// window / globals
class SQLocation {
  constructor(href) {
    const m = /^([a-z]+):\/\/([^\/?#]+)([^?#]*)(\?[^#]*)?(#.*)?$/.exec(href) || [null, 'https:', '', '/', '', ''];
    /* internal _href, assigning this.href would recurse into the setter */
    this._href = href;
    this.protocol = m[1] === 'file' ? 'file:' : m[1] + ':';
    this.host = m[2];
    this.hostname = m[2].split(':')[0];
    this.port = m[2].includes(':') ? m[2].split(':')[1] : '';
    this.pathname = m[3] || '/';
    this.search = m[4] || '';
    this.hash = m[5] || '';
    this.origin = this.protocol + '//' + m[2];
  }
  assign(u) { globalThis.__sq_navigate(u); }
  replace(u) { globalThis.__sq_navigate(u); }
  reload() { globalThis.__sq_navigate(this._href); }
  get href() { return this._href; }
  set href(u) {
    const cur = this._href;
    const next = String(u);
    if (next === cur) return; /* same-URL href assignment is a no-op */
    globalThis.__sq_navigate(next);
  }
  toString() { return this._href; }
}

class SQStorage {
  constructor(getter, setter, remover) { this._g = getter; this._s = setter; this._r = remover; }
  getItem(k) { return this._g(String(k)); }
  setItem(k, v) { this._s(String(k), String(v)); }
  removeItem(k) { this._r(String(k)); }
  clear() {}
  key(i) { return null; }
  get length() { return 0; }
}

/* media query evaluation shared with the CSS engine (same env-driven
 * scheme/motion flags); supports width/height ranges, media types and the
 * prefers-* feature queries */
function __sq_eval_media(q) {
  q = String(q).trim().replace(/^@media\s+/i, '');
  if (!q || /^all$/i.test(q)) return true;
  let negate = false;
  if (/^not\s+/i.test(q)) { negate = true; q = q.replace(/^not\s+/i, ''); }
  const scheme = globalThis.__sq_color_scheme || 'light';
  const reduced = globalThis.__sq_reduced_motion || 'no-preference';
  let ok = true;
  const parts = q.split(/\s+and\s+/i);
  for (let part of parts) {
    part = part.trim().replace(/^\(/, '').replace(/\)$/, '');
    if (!part) continue;
    let val = false;
    const m = part.match(/^([\w-]+)\s*:\s*(.+)$/);
    if (m) {
      const name = m[1].toLowerCase();
      const v = m[2].trim().toLowerCase();
      if (name === 'prefers-color-scheme') val = v === scheme;
      else if (name === 'prefers-reduced-motion') val = v === reduced;
      else if (name === 'hover') val = v === 'hover';
      else if (name === 'pointer') val = v === 'fine' || v === 'none';
      else if (name === 'any-hover') val = v === 'hover';
      else if (name === 'any-pointer') val = v === 'fine' || v === 'none';
      else if (name === 'orientation') val = v === 'landscape' ? innerWidth >= innerHeight : innerWidth < innerHeight;
      else if (name === 'grid') val = false;
      else if (name === 'resolution' || name === 'color' || name === 'color-index') val = true;
      else if (/^(min|max)-(width|height|aspect-ratio|resolution)$/.test(name)) {
        const n = parseFloat(v);
        const isw = name.endsWith('width');
        if (!isNaN(n)) {
          val = name.startsWith('min') ? (isw ? innerWidth >= n : innerHeight >= n)
                                       : (isw ? innerWidth <= n : innerHeight <= n);
        }
      }
    } else if (/^(min|max)-(width|height)\s*:/i.test(part)) {
      const mm = part.match(/^(min|max)-(width|height)\s*:\s*([\d.]+)(px|em|rem)?$/i);
      if (mm) {
        const n = parseFloat(mm[3]) * (mm[4] && /^(em|rem)$/i.test(mm[4]) ? 16 : 1);
        const isw = /^width$/i.test(mm[2]);
        val = /^min/i.test(mm[1]) ? (isw ? innerWidth >= n : innerHeight >= n)
                                  : (isw ? innerWidth <= n : innerHeight <= n);
      }
    } else {
      val = /^(screen|all)$/i.test(part);
    }
    ok = ok && val;
    if (!ok) break;
  }
  return negate ? !ok : ok;
}

const __mediaLists = new Map(); /* query string -> SQMediaQueryList */
class SQMediaQueryList {
  constructor(q) {
    this.media = String(q);
    this._matches = __sq_eval_media(q);
    this._ls = new Set();
    this._onchange = null;
    if (globalThis.__sq_visual_observers_changed) globalThis.__sq_visual_observers_changed();
  }
  get matches() { return this._matches; }
  addListener(fn) { if (typeof fn === 'function') this._ls.add(fn); }
  removeListener(fn) { this._ls.delete(fn); }
  addEventListener(t, fn) { if (t === 'change' && typeof fn === 'function') this._ls.add(fn); }
  removeEventListener(t, fn) { this._ls.delete(fn); }
  dispatchEvent() { return true; }
  set onchange(fn) { this._onchange = fn; }
  get onchange() { return this._onchange; }
  __refresh() {
    const now = __sq_eval_media(this.media);
    if (now === this._matches) return;
    this._matches = now;
    const ev = { type: 'change', matches: now, media: this.media, target: this };
    if (this._onchange) { try { this._onchange(ev); } catch (e) {} }
    for (const fn of [...this._ls]) { try { fn(ev); } catch (e) {} }
  }
}

const listeners = new Map();
function winListeners() { return listeners; }

function addEventListenerImpl2(type, fn, opts) {
  if (typeof fn !== 'function') return;
  const e = __sqListenerEntry(fn, opts);
  if (!listeners.has(type)) listeners.set(type, new Set());
  const s = listeners.get(type);
  for (const x of s) if (x.fn === fn && x.capture === e.capture) return;
  s.add(e);
}
function removeEventListenerImpl2(type, fn, opts) {
  const s = listeners.get(type);
  if (!s) return;
  const cap = __sqCaptureOf(opts);
  for (const x of [...s]) if (x.fn === fn && x.capture === cap) s.delete(x);
}

// navigator
const navigator = {
  userAgent: globalThis.__sq_ua,
  language: 'en-US',
  languages: ['en-US', 'en'],
  platform: 'Win32',
  hardwareConcurrency: globalThis.__sq_threads,
  deviceMemory: 8,
  maxTouchPoints: 0,
  vendor: 'Square',
  appVersion: '5.0',
  appName: 'Square',
  product: 'Square',
  onLine: true,
  cookieEnabled: true,
  webdriver: false,
  plugins: [],
  mimeTypes: [],
  javaEnabled() { return false; },
  sendBeacon(url, data) {
    try {
      if (typeof fetch === 'function')
        fetch(String(url), { method: 'POST', keepalive: true, body: data === undefined ? null : data })
          .catch(function () {});
    } catch (e) {}
    return true;
  },
  connection: {
    effectiveType: '4g', rtt: 50, downlink: 10, saveData: false,
    addEventListener() {}, removeEventListener() {}
  },
  userAgentData: {
    brands: [
      { brand: 'Square', version: '1' }
    ],
    mobile: false, platform: 'Windows',
    getHighEntropyValues() {
      return Promise.resolve({
        architecture: 'x86', bitness: '64', model: '', platform: 'Windows',
        platformVersion: '10.0.0', uaFullVersion: '1.0.0.0',
        fullVersionList: [{ brand: 'Square', version: '1.0.0.0' }]
      });
    },
    toJSON() { return { brands: this.brands, mobile: this.mobile, platform: this.platform }; }
  },
  clipboard: { writeText() {}, readText() { return Promise.resolve(''); } }
};

// MessageChannel: ports deliver via setTimeout 0
class SQMessagePort {
  constructor() { this.onmessage = null; this._other = null; this.started = false; }
  postMessage(data) {
    const other = this._other;
    setTimeout(() => {
      if (other && other.onmessage) other.onmessage({ data: structuredCloneShim(data), ports: [] });
    }, 0);
  }
  start() { this.started = true; }
  close() {}
}
function structuredCloneShim(v) {
  if (v === null || typeof v !== 'object') return v;
  try { return JSON.parse(JSON.stringify(v)); } catch (e) { return v; }
}
class SQMessageChannel {
  constructor() {
    this.port1 = new SQMessagePort();
    this.port2 = new SQMessagePort();
    this.port1._other = this.port2;
    this.port2._other = this.port1;
  }
}

// MutationObserver: records are produced by the C-binding wrappers below
const __mutObservers = new Set();
let __mutDeliverScheduled = false;
class MutationObserver {
  constructor(cb) {
    this._cb = cb;
    this._obs = new Map(); /* target -> {childList, attributes, characterData, subtree} */
    this._records = [];
    __mutObservers.add(this);
  }
  observe(target, options) {
    if (!target || target._ptr === undefined) return;
    this._obs.set(target, {
      childList: !!(options && options.childList),
      attributes: !!(options && options.attributes) || !!(options && options.attributeFilter),
      attributeFilter: (options && options.attributeFilter) || null,
      attributeOldValue: !!(options && options.attributeOldValue),
      characterData: !!(options && options.characterData),
      subtree: !!(options && options.subtree),
    });
  }
  unobserve(target) { this._obs.delete(target); }
  disconnect() { this._obs.clear(); this._records.length = 0; }
  takeRecords() { const r = this._records; this._records = []; return r; }
}
function __mut_descendant(anc, node) {
  let p = node;
  while (p) {
    if (p === anc) return true;
    p = p.parentNode;
  }
  return false;
}
function __mut_delivery() {
  __mutDeliverScheduled = false;
  for (const ob of __mutObservers) {
    if (!ob._records.length) continue;
    const recs = ob._records;
    ob._records = [];
    try { ob._cb(recs, ob); } catch (e) {}
  }
}
/* called by the binding wrappers after each DOM change; matching follows the
 * target/subtree + type options of each observer */
function __sq_notify_mutation(type, target, opts) {
  if (!__mutObservers.size) return;
  const added = opts && opts.added ? opts.added : [];
  const removed = opts && opts.removed ? opts.removed : [];
  for (const ob of __mutObservers) {
    for (const [t, o] of ob._obs) {
      const inScope = t === target || (o.subtree && __mut_descendant(t, target));
      if (!inScope) continue;
      const typeOk = (type === 'childList' && o.childList) ||
                     (type === 'attributes' && o.attributes) ||
                     (type === 'characterData' && o.characterData);
      if (!typeOk) continue;
      if (type === 'attributes' && o.attributeFilter &&
          (!opts || !opts.attributeName || o.attributeFilter.indexOf(opts.attributeName) < 0)) continue;
      ob._records.push({
        type: type,
        target: target,
        addedNodes: added,
        removedNodes: removed,
        previousSibling: null,
        nextSibling: null,
        attributeName: opts && opts.attributeName ? opts.attributeName : null,
        oldValue: opts && opts.oldValue !== undefined ? opts.oldValue : null,
      });
    }
  }
  if (!__mutDeliverScheduled) {
    __mutDeliverScheduled = true;
    setTimeout(__mut_delivery, 0);
  }
}
let __obsAny = false;
const __obsResize = [];
const __obsIntersect = [];
function __sqRectOf(node) {
  if (!node || node._ptr === undefined || node._ptr === null) return { x: 0, y: 0, width: 0, height: 0, top: 0, left: 0, right: 0, bottom: 0 };
  const r = C.rect(node._ptr);
  return { x: r[0], y: r[1], width: r[2], height: r[3], top: r[1], left: r[0], right: r[0] + r[2], bottom: r[1] + r[3] };
}
function __sqRectEq(a, b) {
  return !!a && !!b && a.x === b.x && a.y === b.y && a.width === b.width && a.height === b.height;
}
class ResizeObserver {
  constructor(cb) {
    this._cb = cb;
    this._targets = new Map();
    __obsResize.push(this);
  }
  observe(target) {
    if (!target || target._ptr === undefined || target._ptr === null) return;
    this._targets.set(target, null);
    __obsAny = true;
    if (globalThis.__sq_visual_observers_changed) globalThis.__sq_visual_observers_changed();
  }
  unobserve(target) { this._targets.delete(target); }
  disconnect() { this._targets.clear(); }
}
class IntersectionObserver {
  constructor(cb, options) {
    this._cb = cb;
    this._targets = new Map();
    this._pending = [];
    let th = options && options.threshold;
    if (th === undefined || th === null) th = 0;
    if (!Array.isArray(th)) th = [th];
    this._thresholds = th.map(Number).filter(n => n >= 0 && n <= 1).sort((a, b) => a - b);
    if (!this._thresholds.length) this._thresholds = [0];
    this.thresholds = this._thresholds.slice();
    this.root = (options && options.root) || null;
    this.rootMargin = (options && options.rootMargin) || '0px';
    __obsIntersect.push(this);
  }
  observe(target) {
    if (!target || target._ptr === undefined || target._ptr === null) return;
    this._targets.set(target, null);
    __obsAny = true;
    if (globalThis.__sq_visual_observers_changed) globalThis.__sq_visual_observers_changed();
  }
  unobserve(target) { this._targets.delete(target); }
  disconnect() { this._targets.clear(); this._pending.length = 0; }
  takeRecords() { const r = this._pending; this._pending = []; return r; }
}
globalThis.__sq_pump_observers = function() {
  if (globalThis.__sq_pump_media) globalThis.__sq_pump_media();
  if (!__obsAny) return;
  const jobs = [];
  for (const ro of __obsResize) {
    const entries = [];
    for (const [t, last] of ro._targets) {
      const r = __sqRectOf(t);
      if (!__sqRectEq(r, last)) {
        ro._targets.set(t, r);
        entries.push({
          target: t,
          contentRect: { x: 0, y: 0, width: r.width, height: r.height, top: 0, left: 0, right: r.width, bottom: r.height },
          borderBoxSize: [{ inlineSize: r.width, blockSize: r.height }],
          contentBoxSize: [{ inlineSize: r.width, blockSize: r.height }],
          devicePixelContentBoxSize: [{ inlineSize: r.width, blockSize: r.height }]
        });
      }
    }
    if (entries.length) jobs.push([ro._cb, entries, ro]);
  }
  const vw = globalThis.innerWidth || 0;
  const vh = globalThis.innerHeight || 0;
  const sy = globalThis.__sq_scroll_y || 0;
  const root = { x: 0, y: sy, width: vw, height: vh, top: sy, left: 0, right: vw, bottom: sy + vh };
  for (const io of __obsIntersect) {
    const entries = [];
    for (const [t, lastKey] of io._targets) {
      const r = __sqRectOf(t);
      const ix = Math.max(0, Math.min(r.right, root.right) - Math.max(r.left, root.left));
      const iy = Math.max(0, Math.min(r.bottom, root.bottom) - Math.max(r.top, root.top));
      const isect = ix > 0 && iy > 0;
      const area = r.width * r.height;
      const ratio = isect && area > 0 ? (ix * iy) / area : 0;
      let key = isect ? '1' : '0';
      for (const th of io._thresholds) if (th > 0 && ratio >= th) key += '|' + th;
      if (key !== lastKey) {
        io._targets.set(t, key);
        const rx = Math.max(r.left, root.left);
        const ry = Math.max(r.top, root.top);
        entries.push({
          target: t,
          isIntersecting: isect,
          intersectionRatio: ratio,
          intersectionRect: { x: rx, y: ry, width: ix, height: iy, top: ry, left: rx, right: rx + ix, bottom: ry + iy },
          boundingClientRect: r,
          rootBounds: root,
          time: globalThis.performance.now()
        });
      }
    }
    if (entries.length) jobs.push([io._cb, entries, io]);
  }
  for (const [cb, entries, obs] of jobs) {
    queueMicrotask(() => { try { cb(entries, obs); } catch (e) { console.error(e && e.stack || e); } });
  }
};
class PerformanceObserver {
  constructor(cb) { this._cb = cb; }
  observe() {}
  disconnect() {}
  takeRecords() { return []; }
}

class AbortController {
  constructor() {
    this.signal = {
      aborted: false,
      reason: undefined,
      onabort: null,
      addEventListener() {},
      removeEventListener() {},
      throwIfAborted() { if (this.aborted) throw new Error('AbortError'); }
    };
  }
  abort(reason) { this.signal.aborted = true; this.signal.reason = reason; }
}

class URLSearchParamsShim {
  constructor(init) {
    this._m = new Map();
    if (typeof init === 'string') {
      const q = init[0] === '?' ? init.slice(1) : init;
      for (const pair of q.split('&')) {
        if (!pair) continue;
        const i = pair.indexOf('=');
        const k = i < 0 ? pair : pair.slice(0, i);
        const v = i < 0 ? '' : pair.slice(i + 1);
        this._m.set(decodeURIComponent(k.replace(/\+/g, ' ')), decodeURIComponent(v.replace(/\+/g, ' ')));
      }
    }
  }
  get(k) { return this._m.has(k) ? this._m.get(k) : null; }
  set(k, v) { this._m.set(k, String(v)); }
  has(k) { return this._m.has(k); }
  append(k, v) { if (!this._m.has(k)) this._m.set(k, String(v)); }
  delete(k) { this._m.delete(k); }
  forEach(fn) { for (const [k, v] of this._m) fn(v, k); }
  toString() {
    const parts = [];
    for (const [k, v] of this._m) parts.push(encodeURIComponent(k) + '=' + encodeURIComponent(v));
    return parts.join('&');
  }
  *entries() { yield* this._m.entries(); }
  *[Symbol.iterator]() { yield* this._m.entries(); }
}

class URLShim {
  constructor(url, base) {
    const u = base ? new URLShim(base).resolve(url) : url;
    const m = /^([a-z]+):\/\/([^\/?#]+)([^?#]*)(\?[^#]*)?(#.*)?$/.exec(u) || [null, 'https:', '', '/', '', ''];
    this.href = u;
    this.protocol = m[1] + ':';
    this.host = m[2];
    this.hostname = m[2].split(':')[0];
    this.port = m[2].includes(':') ? m[2].split(':')[1] : '';
    this.pathname = m[3] || '/';
    this.search = m[4] || '';
    this.hash = m[5] || '';
    this.origin = this.protocol + '//' + m[2];
  }
  resolve(rel) {
    if (/^[a-z]+:\/\//.test(rel) || rel.startsWith('data:')) return rel;
    if (rel.startsWith('//')) return this.protocol + rel;
    if (rel.startsWith('/')) return this.origin + rel;
    const dir = this.pathname.slice(0, this.pathname.lastIndexOf('/') + 1);
    return this.origin + dir + rel;
  }
  toString() { return this.href; }
  static createObjectURL() { return ''; }
  static revokeObjectURL() {}
}

// forms (GET submission)
function __sqFormElements(form) {
  const out = [];
  const walk = (n) => {
    for (const c of n.children) {
      const tg = String(c.tagName || '').toLowerCase();
      if (tg === 'input' || tg === 'select' || tg === 'textarea' || tg === 'button') out.push(c);
      walk(c);
    }
  };
  walk(form);
  return out;
}
function __sqFormQueryString(form) {
  const parts = [];
  for (const el of __sqFormElements(form)) {
    const name = el.getAttribute('name');
    if (!name || el.disabled) continue;
    const tg = String(el.tagName || '').toLowerCase();
    const ty = String(el.getAttribute('type') || '').toLowerCase();
    if (tg === 'button' || ty === 'submit' || ty === 'image' || ty === 'reset' || ty === 'file') continue;
    let val;
    if (tg === 'select') {
      const opts = el.querySelectorAll('option');
      let chosen = null;
      for (const o of opts) { if (o.hasAttribute('selected')) { chosen = o; break; } }
      if (!chosen && opts.length) chosen = opts[0];
      val = chosen ? chosen.getAttribute('value') : '';
      if (val === null || val === undefined) val = chosen ? chosen.textContent : '';
    } else if (tg === 'textarea') {
      val = el.textContent;
    } else if (ty === 'checkbox' || ty === 'radio') {
      if (!el.checked) continue;
      val = el.getAttribute('value');
      if (val === null || val === undefined || val === '') val = 'on';
    } else {
      val = el.value;
    }
    parts.push(encodeURIComponent(name) + '=' + encodeURIComponent(val === null || val === undefined ? '' : String(val)));
  }
  return parts.join('&');
}
function __sqSubmitForm(form) {
  if (form.__sqSubmitting) return;
  form.__sqSubmitting = true;
  try {
    const method = String(form.getAttribute('method') || 'get').toLowerCase();
    if (method === 'post') console.warn('Form POST is not supported; submitting as GET');
    let action = form.getAttribute('action');
    if (!action) action = globalThis.location.href;
    action = new URLShim(action, globalThis.location.href).href;
    const qs = __sqFormQueryString(form);
    const hi = action.indexOf('#');
    if (hi >= 0) {
      let pre = action.slice(0, hi);
      if (qs) pre += (pre.includes('?') ? '&' : '?') + qs;
      action = pre + action.slice(hi);
    } else if (qs) {
      action += (action.includes('?') ? '&' : '?') + qs;
    }
    globalThis.__sq_navigate(action);
  } finally { form.__sqSubmitting = false; }
}
function __sqClickDefault(node, ev) {
  if (!ev || ev.defaultPrevented) return;
  const el = ev.target || node;
  if (!el || el._ptr === undefined) return;
  /* synthetic events may target plain JS objects; only real elements have
   * getAttribute, and calling it blindly threw an empty TypeError on click */
  if (typeof el.getAttribute !== 'function') return;
  const tg = String(el.tagName || '').toLowerCase();
  const ty = String(el.getAttribute('type') || '').toLowerCase();
  const isSubmit = (tg === 'button' && (ty === '' || ty === 'submit')) ||
    (tg === 'input' && (ty === 'submit' || ty === 'image'));
  if (!isSubmit) return;
  let f = el;
  while (f) {
    if (String(f.tagName || '').toLowerCase() === 'form') break;
    f = f.parentElement;
  }
  if (f) {
    ev.preventDefault();
    __sqSubmitForm(f);
  }
}

// install globals
const document = new SQDocument();
globalThis.document = document;
globalThis.Node = SQNode;
globalThis.Element = SQNode;
globalThis.HTMLElement = SQNode;
globalThis.HTMLIFrameElement = SQNode;
globalThis.HTMLFormElement = SQNode;
globalThis.HTMLInputElement = SQNode;
globalThis.HTMLSelectElement = SQNode;
globalThis.HTMLTextAreaElement = SQNode;
globalThis.HTMLButtonElement = SQNode;
/* remaining DOM interface aliases: scripts reference them for instanceof
 * checks and prototype patching even where the engine models nodes generically */
for (const n of ['CharacterData', 'Text', 'Comment', 'CDATASection', 'ProcessingInstruction',
                 'DocumentType', 'ShadowRoot', 'HTMLTemplateElement', 'HTMLHtmlElement',
                 'HTMLHeadElement', 'HTMLBodyElement', 'HTMLDivElement', 'HTMLSpanElement',
                 'HTMLAnchorElement', 'HTMLImageElement', 'HTMLScriptElement',
                 'HTMLStyleElement', 'HTMLLinkElement', 'HTMLMetaElement', 'HTMLTitleElement',
                 'HTMLUnknownElement', 'HTMLOptionElement', 'HTMLOptGroupElement',
                 'HTMLCanvasElement', 'HTMLVideoElement', 'HTMLAudioElement',
                 'HTMLMediaElement', 'HTMLUListElement', 'HTMLOListElement', 'HTMLLIElement',
                 'HTMLTableElement', 'HTMLTableRowElement', 'HTMLTableCellElement',
                 'HTMLTableSectionElement', 'HTMLLabelElement', 'HTMLFieldSetElement',
                 'HTMLLegendElement', 'HTMLH1Element', 'HTMLH2Element', 'HTMLH3Element',
                 'HTMLH4Element', 'HTMLH5Element', 'HTMLH6Element', 'HTMLParagraphElement',
                 'HTMLPreElement', 'HTMLBRElement', 'HTMLHRElement', 'HTMLDataElement',
                 'HTMLDataListElement', 'HTMLDetailsElement', 'HTMLDialogElement',
                 'HTMLEmbedElement', 'HTMLObjectElement', 'HTMLParamElement',
                 'HTMLProgressElement', 'HTMLQuoteElement', 'HTMLSlotElement',
                 'HTMLSourceElement', 'HTMLTrackElement', 'HTMLMapElement',
                 'HTMLAreaElement', 'HTMLBaseElement', 'HTMLModElement', 'HTMLTimeElement',
                 'SVGSVGElement', 'SVGElement', 'SVGPathElement', 'SVGGElement']) {
  if (!globalThis[n]) globalThis[n] = SQNode;
}
globalThis.Document = SQDocument;
globalThis.DocumentFragment = SQFragment;
globalThis.Event = SQEvent;
globalThis.CustomEvent = SQCustomEvent;
/* DOM event constructor aliases: polyfills probe `window.MouseEvent` etc.
 * and take alternate (patching) code paths when one is missing */
for (const n of ['UIEvent', 'MouseEvent', 'KeyboardEvent', 'FocusEvent', 'WheelEvent',
                 'PointerEvent', 'InputEvent', 'CompositionEvent', 'TouchEvent',
                 'DragEvent', 'AnimationEvent', 'TransitionEvent', 'MessageEvent',
                 'ProgressEvent', 'ErrorEvent', 'HashChangeEvent', 'PopStateEvent',
                 'StorageEvent', 'BeforeUnloadEvent']) {
  if (!globalThis[n]) {
    globalThis[n] = class extends SQEvent {
      constructor(type, init) { super(type, init); }
    };
  }
}
globalThis.MessageChannel = SQMessageChannel;
globalThis.MutationObserver = MutationObserver;
globalThis.IntersectionObserver = IntersectionObserver;
globalThis.ResizeObserver = ResizeObserver;
globalThis.PerformanceObserver = PerformanceObserver;
globalThis.AbortController = AbortController;
globalThis.URL = URLShim;
globalThis.URLSearchParams = URLSearchParamsShim;
globalThis.navigator = navigator;
globalThis.location = new SQLocation(globalThis.__sq_url);
globalThis.localStorage = new SQStorage(
  (k) => globalThis.__sq_ls_get(k),
  (k, v) => globalThis.__sq_ls_set(k, v),
  (k) => globalThis.__sq_ls_remove(k));
globalThis.sessionStorage = globalThis.localStorage;
globalThis.matchMedia = (q) => {
  const key = String(q);
  let mql = __mediaLists.get(key);
  if (!mql) { mql = new SQMediaQueryList(key); __mediaLists.set(key, mql); }
  return mql;
};
/* re-evaluate cached query lists (called alongside the observer pump) */
globalThis.__sq_pump_media = function () {
  for (const mql of __mediaLists.values()) mql.__refresh();
};
/* computed style reader: inline styles take precedence, sensible defaults
 * cover the properties scripts commonly read */
globalThis.getComputedStyle = (el, pseudo) => {
  const inline = el && el.style ? el.style : null;
  const defaults = {
    fontSize: '16px', fontFamily: 'Roboto, Arial, sans-serif', fontWeight: '400',
    fontStyle: 'normal', lineHeight: 'normal', color: 'rgb(0, 0, 0)',
    display: 'block', position: 'static', visibility: 'visible', opacity: '1',
    width: 'auto', height: 'auto', margin: '0px', padding: '0px',
  };
  const camel = (p) => String(p).replace(/-([a-z])/g, (_, c) => c.toUpperCase());
  const read = (p) => {
    const k = camel(p);
    if (inline) { try { const v = inline[k]; if (v) return String(v); } catch (e) {} }
    return defaults[k] !== undefined ? defaults[k] : '';
  };
  return new Proxy({}, {
    get(t, k) {
      if (k === 'getPropertyValue') return (p) => read(p);
      if (typeof k === 'string' && /^[a-zA-Z]+$/.test(k)) return read(k);
      return undefined;
    },
  });
};
globalThis.performance = {
  now: () => globalThis.__sq_perf_now(),
  timeOrigin: 0,
  mark(){}, measure(){},
  getEntries(){ return []; },
  getEntriesByType(){ return []; },
  getEntriesByName(){ return []; },
  clearMarks(){}, clearMeasures(){}, clearResourceTimings(){},
  timing: { navigationStart: 0, loadEventEnd: 0, domContentLoadedEventEnd: 0, fetchStart: 0, responseEnd: 0 },
  navigation: { type: 0, redirectCount: 0 }
};
globalThis.EventTarget = class {
  constructor() { this._listeners = new Map(); }
  addEventListener(t, f, o) {
    if (typeof f !== 'function') return;
    const e = __sqListenerEntry(f, o);
    if (!this._listeners.has(t)) this._listeners.set(t, new Set());
    const s = this._listeners.get(t);
    for (const x of s) if (x.fn === f && x.capture === e.capture) return;
    s.add(e);
  }
  removeEventListener(t, f, o) {
    const s = this._listeners.get(t);
    if (!s) return;
    const cap = __sqCaptureOf(o);
    for (const x of [...s]) if (x.fn === f && x.capture === cap) s.delete(x);
  }
  dispatchEvent(ev) { return dispatchImpl(this, ev); }
};
/* prototype-only alias: polyfills patch Window.prototype */
globalThis.Window = globalThis.Window || function Window() {};
globalThis.Window.prototype = globalThis;
globalThis.addEventListener = (t, f, o) => addEventListenerImpl2(t, f, o);
globalThis.removeEventListener = (t, f, o) => removeEventListenerImpl2(t, f, o);
globalThis.dispatchEvent = (ev) => dispatchImpl(globalThis, ev);
globalThis.innerWidth = globalThis.__sq_vw;
globalThis.innerHeight = globalThis.__sq_vh;
globalThis.outerWidth = globalThis.__sq_vw;
globalThis.outerHeight = globalThis.__sq_vh;
globalThis.screen = {
  width: globalThis.__sq_vw, height: globalThis.__sq_vh,
  availWidth: globalThis.__sq_vw, availHeight: globalThis.__sq_vh,
  colorDepth: 24, pixelDepth: 24,
  orientation: { type: 'landscape-primary', angle: 0 },
};
globalThis.screenX = 0;
globalThis.screenY = 0;
globalThis.screenLeft = 0;
globalThis.screenTop = 0;
globalThis.devicePixelRatio = 1;
globalThis.visualViewport = {
  width: globalThis.__sq_vw, height: globalThis.__sq_vh,
  offsetLeft: 0, offsetTop: 0, pageLeft: 0, pageTop: 0,
  scale: 1, devicePixelRatio: 1,
  addEventListener() {}, removeEventListener() {}, dispatchEvent() { return true; }
};
/* CSS namespace: page bootstraps and many libraries touch CSS.escape /
 * CSS.supports unconditionally. Provide a real implementation rather than
 * leaving the global undefined. */
const __sq_css_props = new Set([
  'display', 'position', 'top', 'right', 'bottom', 'left', 'float', 'clear',
  'width', 'height', 'min-width', 'min-height', 'max-width', 'max-height',
  'margin', 'margin-top', 'margin-right', 'margin-bottom', 'margin-left',
  'padding', 'padding-top', 'padding-right', 'padding-bottom', 'padding-left',
  'border', 'border-radius', 'border-color', 'border-style', 'border-width',
  'background', 'background-color', 'background-image', 'background-position',
  'background-size', 'background-repeat', 'color', 'font', 'font-family',
  'font-size', 'font-weight', 'font-style', 'line-height', 'letter-spacing',
  'text-align', 'text-decoration', 'text-transform', 'white-space',
  'overflow', 'overflow-x', 'overflow-y', 'visibility', 'opacity', 'z-index',
  'box-shadow', 'box-sizing', 'transform', 'transform-origin', 'transition',
  'animation', 'flex', 'flex-direction', 'flex-wrap', 'flex-grow',
  'flex-shrink', 'flex-basis', 'justify-content', 'align-items',
  'align-content', 'align-self', 'gap', 'row-gap', 'column-gap', 'grid',
  'grid-template-columns', 'grid-template-rows', 'grid-area', 'grid-column',
  'grid-row', 'order', 'content', 'cursor', 'pointer-events', 'user-select',
  'object-fit', 'object-position', 'filter', 'backdrop-filter', 'clip-path',
  'aspect-ratio', 'inset', 'outline', 'resize', 'appearance', 'will-change',
  'contain', 'isolation', 'mix-blend-mode', 'text-overflow', 'word-break',
  'word-wrap', 'overflow-wrap', 'scroll-behavior', 'touch-action'
]);
const CSS = {
  escape(value) {
    const s = String(value);
    let out = '';
    for (let i = 0; i < s.length; i++) {
      const ch = s.charCodeAt(i);
      const c = s.charAt(i);
      if (ch === 0) { out += '\uFFFD'; continue; }
      if ((ch >= 1 && ch <= 31) || ch === 127 ||
          (i === 0 && ch >= 48 && ch <= 57) ||
          (i === 1 && ch >= 48 && ch <= 57 && s.charCodeAt(0) === 45)) {
        out += '\\' + ch.toString(16) + ' ';
        continue;
      }
      if (ch >= 128 || c === '-' || c === '_' ||
          (ch >= 48 && ch <= 57) || (ch >= 65 && ch <= 90) || (ch >= 97 && ch <= 122)) {
        out += c;
      } else {
        out += '\\' + c;
      }
    }
    return out;
  },
  supports(prop, value) {
    if (value === undefined) return true; /* condition-text form */
    const p = String(prop).trim().toLowerCase().replace(/^-[a-z]+-/, '');
    if (p.startsWith('--')) return true;
    return __sq_css_props.has(p);
  },
  registerProperty(def) { return def; },
  addPropertyObserver() {},
};
globalThis.CSS = CSS;
globalThis.CSSStyleSheet = globalThis.CSSStyleSheet || class CSSStyleSheet {
  constructor() { this.cssRules = []; }
  insertRule(rule) { this.cssRules.push(rule); return this.cssRules.length - 1; }
  deleteRule() {}
  replaceSync() {}
  replace() { return Promise.resolve(this); }
  get styleSheet() { return this; }
};
globalThis.scrollTo = function (x, y) {
  let top = 0;
  if (x && typeof x === 'object') top = typeof x.top === 'number' ? x.top : 0;
  else if (typeof y === 'number') top = y;
  else if (typeof x === 'number') top = 0;
  if (typeof globalThis.__sq_scroll_set === 'function')
    globalThis.__sq_scroll_set(Math.max(0, top));
};
globalThis.scrollBy = function (x, y) {
  let dy = 0;
  if (x && typeof x === 'object') dy = typeof x.top === 'number' ? x.top : 0;
  else if (typeof y === 'number') dy = y;
  globalThis.scrollTo(0, (globalThis.__sq_scroll_y || 0) + dy);
};
globalThis.scroll = globalThis.scrollTo;
Object.defineProperty(globalThis, 'scrollY', { configurable: true, get: () => globalThis.__sq_scroll_y || 0 });
Object.defineProperty(globalThis, 'pageYOffset', { configurable: true, get: () => globalThis.__sq_scroll_y || 0 });
Object.defineProperty(globalThis, 'scrollX', { configurable: true, get: () => 0 });
Object.defineProperty(globalThis, 'pageXOffset', { configurable: true, get: () => 0 });
globalThis.alert = () => {};
/* window.open: no popup support, so navigate this tab (an absent open()
 * made page code throw "not a function"); blank targets just return window */
globalThis.open = (u) => {
  if (u !== undefined && u !== null && String(u) !== '' && String(u) !== 'about:blank') {
    try { globalThis.__sq_navigate(String(u)); } catch (e) {}
  }
  return globalThis;
};
globalThis.print = () => {};
globalThis.find = () => false;
globalThis.postMessage = (msg) => {
  try {
    const ev = new SQEvent('message');
    ev.data = msg;
    ev.origin = globalThis.location ? globalThis.location.origin : '';
    ev.source = globalThis;
    const ls = listeners.get('message');
    if (ls) for (const e of [...ls]) { try { e.fn.call(globalThis, ev); } catch (err) {} }
    if (typeof globalThis.onmessage === 'function') { try { globalThis.onmessage(ev); } catch (e) {} }
  } catch (e) {}
};
globalThis.confirm = () => false;
globalThis.prompt = () => null;
function __sqSetHistoryUrl(url) {
  if (url === undefined || url === null) return;
  let abs = '';
  try { abs = globalThis.__sq_history_url ? globalThis.__sq_history_url(String(url)) : ''; } catch (e) {}
  /* The engine decides; an empty answer means the new URL is another origin
   * (or a forbidden scheme). Keep the current URL instead of trusting the
   * page's own string, which could spoof the location. */
  if (typeof abs !== 'string' || !abs) return;
  globalThis.__sq_url = abs;
  const loc = globalThis.location;
  if (loc) {
    const nu = new URLShim(abs);
    loc._href = abs;
    loc.protocol = nu.protocol; loc.host = nu.host; loc.hostname = nu.hostname;
    loc.port = nu.port; loc.pathname = nu.pathname; loc.search = nu.search;
    loc.hash = nu.hash; loc.origin = nu.origin;
  }
}
globalThis.history = {
  state: null,
  length: 1,
  scrollRestoration: 'auto',
  pushState(s, t, url) { this.state = s; __sqSetHistoryUrl(url); },
  replaceState(s, t, url) { this.state = s; __sqSetHistoryUrl(url); },
  back() {}, forward() {}, go() {}
};
globalThis.window = globalThis;
globalThis.self = globalThis;
globalThis.top = globalThis;
globalThis.parent = globalThis;
globalThis.frames = globalThis;
globalThis.crypto = {
  getRandomValues(arr) {
    for (let i = 0; i < arr.length; i++) arr[i] = (Math.random() * 256) | 0;
    return arr;
  },
  randomUUID() {
    return 'xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx'.replace(/[xy]/g, c => {
      const r = (Math.random() * 16) | 0;
      return (c === 'x' ? r : (r & 3) | 8).toString(16);
    });
  }
};
globalThis.btoa = (s) => { /* base64 encode */
  const chars = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
  let out = '';
  const bytes = [];
  for (let i = 0; i < s.length; i++) {
    let c = s.charCodeAt(i);
    if (c > 255) { bytes.push(0xe0 | (c >> 12), 0x80 | ((c >> 6) & 63), 0x80 | (c & 63)); }
    else bytes.push(c);
  }
  for (let i = 0; i < bytes.length; i += 3) {
    const b = [bytes[i] || 0, bytes[i + 1] || 0, bytes[i + 2] || 0];
    out += chars[b[0] >> 2] + chars[((b[0] & 3) << 4) | (b[1] >> 4)];
    out += i + 1 < bytes.length ? chars[((b[1] & 15) << 2) | (b[2] >> 6)] : '=';
    out += i + 2 < bytes.length ? chars[b[2] & 63] : '=';
  }
  return out;
};
globalThis.atob = (s) => {
  const chars = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
  let out = '';
  let val = 0, bits = 0;
  for (const c of String(s)) {
    const i = chars.indexOf(c);
    if (i < 0) continue;
    val = (val << 6) | i;
    bits += 6;
    if (bits >= 8) { bits -= 8; out += String.fromCharCode((val >> bits) & 255); }
  }
  return out;
};
globalThis.TextEncoder = class {
  encode(s) {
    const utf8 = unescape(encodeURIComponent(String(s)));
    const arr = new Uint8Array(utf8.length);
    for (let i = 0; i < utf8.length; i++) arr[i] = utf8.charCodeAt(i);
    return arr;
  }
};
globalThis.TextDecoder = class {
  decode(arr) {
    let s = '';
    const u8 = arr instanceof Uint8Array ? arr : new Uint8Array(arr || []);
    for (let i = 0; i < u8.length; i++) s += String.fromCharCode(u8[i]);
    try { return decodeURIComponent(escape(s)); } catch (e) { return s; }
  }
};
/* setInterval is a native C binding now; clearInterval aliases clearTimeout */
globalThis.clearInterval = (id) => globalThis.clearTimeout(id);
globalThis.requestIdleCallback = (fn) => setTimeout(() => fn({ didTimeout: false, timeRemaining: () => 50 }), 1);
globalThis.cancelIdleCallback = (id) => clearTimeout(id);
globalThis.queueMicrotask = globalThis.queueMicrotask || ((fn) => Promise.resolve().then(fn));
globalThis.structuredClone = structuredCloneShim;
globalThis.SQDocument = SQDocument;
globalThis.__sq_wrap = wrap;
globalThis.__sq_event_listeners = listeners;

// Intl polyfill (QuickJS lacks it; enough for i18n libraries)
if (typeof globalThis.Intl === 'undefined') {
  class NumberFormatPolyfill {
    constructor(locale, opts) { this._locale = (locale && String(locale)) || 'en-US'; this._opts = opts || {}; }
    format(n) {
      const num = Number(n);
      if (isNaN(num)) return 'NaN';
      const min = this._opts.minimumFractionDigits;
      const max = this._opts.maximumFractionDigits;
      let s;
      if (min !== undefined || max !== undefined) {
        const mn = min === undefined ? 0 : min;
        const mx = max === undefined ? 3 : max;
        s = num.toLocaleString('en-US', { minimumFractionDigits: mn, maximumFractionDigits: mx });
      } else s = num.toLocaleString('en-US');
      const cur = this._opts.currency;
      if (this._opts.style === 'currency' && cur) {
        const sym = { USD: '$', EUR: '\u20ac', GBP: '\u00a3', RON: 'lei' }[cur] || cur + ' ';
        return sym + s;
      }
      return s;
    }
    formatToParts(n) { return [{ type: 'integer', value: this.format(n) }]; }
    resolvedOptions() { return { locale: this._locale, ...this._opts }; }
    static supportedLocalesOf() { return []; }
  }
  class DateTimeFormatPolyfill {
    constructor(locale, opts) { this._opts = opts || {}; }
    format(d) {
      try { return new Date(d).toLocaleString('en-US', this._opts); } catch (e) { return String(d); }
    }
    resolvedOptions() { return { locale: 'en-US', ...this._opts }; }
    static supportedLocalesOf() { return []; }
  }
  class PluralRulesPolyfill {
    constructor(locale, opts) { this._opts = opts || {}; }
    select(n) {
      const num = Number(n);
      if (this._opts.type === 'ordinal') {
        const v = num % 100;
        if (v === 11 || v === 12 || v === 13) return 'other';
        const d = num % 10;
        if (d === 1) return 'one';
        if (d === 2) return 'two';
        if (d === 3) return 'few';
        return 'other';
      }
      if (num === 1) return 'one';
      return 'other';
    }
    resolvedOptions() { return { locale: 'en-US', ...this._opts }; }
    static supportedLocalesOf() { return []; }
  }
  class CollatorPolyfill {
    compare(a, b) { a = String(a); b = String(b); return a < b ? -1 : a > b ? 1 : 0; }
    resolvedOptions() { return { locale: 'en-US' }; }
    static supportedLocalesOf() { return []; }
  }
  class LocalePolyfill {
    constructor(tag, opts) { this._tag = String(tag); this.baseName = this._tag; this.language = this._tag.split('-')[0]; }
    toString() { return this._tag; }
    maximize() { return new LocalePolyfill(this._tag); }
    minimize() { return new LocalePolyfill(this._tag); }
  }
  globalThis.Intl = {
    NumberFormat: NumberFormatPolyfill,
    DateTimeFormat: DateTimeFormatPolyfill,
    PluralRules: PluralRulesPolyfill,
    Collator: CollatorPolyfill,
    Locale: LocalePolyfill,
    getCanonicalLocales: (l) => Array.isArray(l) ? l.map(String) : [String(l)]
  };
}

// document readiness lifecycle
globalThis.__sq_ready_state = 'loading';
try {
  Object.defineProperty(document, 'readyState', {
    get: () => globalThis.__sq_ready_state,
    configurable: true
  });
} catch (e) {}
globalThis.__sq_dom_content_loaded = function() {
  globalThis.__sq_ready_state = 'interactive';
  try {
    dispatchImpl(document, new SQEvent('DOMContentLoaded', { bubbles: true, cancelable: false }));
  } catch (e) { console.error(e && e.stack || e); }
};
globalThis.__sq_window_load = function() {
  globalThis.__sq_ready_state = 'complete';
  try {
    dispatchImpl(globalThis, new SQEvent('load'));
  } catch (e) { console.error(e && e.stack || e); }
};
/* uncaught JS exceptions and unhandled promise rejections reach page
 * handlers (window.onerror / 'error' and 'unhandledrejection' listeners);
 * the engine logs them separately, and these dispatchers never throw */
globalThis.__sq_dispatch_error = function(exc) {
  if (globalThis.__sq_err_dispatching) return;
  globalThis.__sq_err_dispatching = true;
  try {
    const ev = new SQEvent('error');
    ev.message = exc && exc.message ? String(exc.message) : String(exc === undefined ? '' : exc);
    ev.filename = '';
    ev.lineno = 0;
    ev.colno = 0;
    ev.error = exc;
    if (typeof globalThis.onerror === 'function') {
      try { globalThis.onerror(ev.message, ev.filename, ev.lineno, ev.colno, exc); } catch (e) {}
    }
    const ls = listeners.get('error');
    if (ls) for (const e of [...ls]) { try { e.fn.call(globalThis, ev); } catch (err) {} }
  } catch (e) {}
  globalThis.__sq_err_dispatching = false;
};
globalThis.__sq_dispatch_unhandled_rejection = function(reason) {
  if (globalThis.__sq_err_dispatching) return;
  try {
    const ev = new SQEvent('unhandledrejection');
    ev.reason = reason;
    ev.promise = null;
    const ls = listeners.get('unhandledrejection');
    if (ls) for (const e of [...ls]) { try { e.fn.call(globalThis, ev); } catch (err) {} }
    if (typeof globalThis.onunhandledrejection === 'function') {
      try { globalThis.onunhandledrejection(ev); } catch (e) {}
    }
  } catch (e) {}
};
/* expose internals for the C click dispatcher */
globalThis.__sqDispatch = function(node, ev) {
  let el = node;
  try {
    /* the native dispatcher passes a raw node handle; normalize it to the
     * cached JS wrapper so ancestor traversal works */
    if (el && el._ptr !== undefined && typeof el.parentNode === 'undefined') el = wrap(el);
  } catch (e) {}
  const r = dispatchImpl(el, ev);
  try { __sqClickDefault(el, ev); } catch (e) { console.error(e && e.stack || e); }
  return r;
};

/* native dispatcher for element load/error events (dynamic scripts and
 * stylesheets): resolves the raw handle to the cached wrapper and runs the
 * full capture/target dispatch, which invokes onload/onerror properties
 * and addEventListener handlers exactly like a parser-driven load */
globalThis.__sqFireElementEvent = function(node, type) {
  let el = node;
  try {
    if (el && el._ptr !== undefined && typeof el.parentNode === 'undefined') el = wrap(el);
  } catch (e) {}
  if (!el) return;
  try {
    dispatchImpl(el, new SQEvent(type, { bubbles: false, cancelable: false }));
  } catch (e) { console.error(e && e.stack || e); }
};

globalThis.NodeFilter = {
  SHOW_ALL: 0xFFFFFFFF, SHOW_ELEMENT: 0x1, SHOW_ATTRIBUTE: 0x2, SHOW_TEXT: 0x4,
  SHOW_CDATA_SECTION: 0x8, SHOW_COMMENT: 0x80, SHOW_DOCUMENT: 0x100,
  SHOW_DOCUMENT_TYPE: 0x200, SHOW_DOCUMENT_FRAGMENT: 0x400,
  FILTER_ACCEPT: 1, FILTER_REJECT: 2, FILTER_SKIP: 3
};
const __NodeC = { ELEMENT_NODE: 1, ATTRIBUTE_NODE: 2, TEXT_NODE: 3, CDATA_SECTION_NODE: 4,
  ENTITY_REFERENCE_NODE: 5, ENTITY_NODE: 6, PROCESSING_INSTRUCTION_NODE: 7, COMMENT_NODE: 8,
  DOCUMENT_NODE: 9, DOCUMENT_TYPE_NODE: 10, DOCUMENT_FRAGMENT_NODE: 11, NOTATION_NODE: 12,
  DOCUMENT_POSITION_DISCONNECTED: 1, DOCUMENT_POSITION_PRECEDING: 2,
  DOCUMENT_POSITION_FOLLOWING: 4, DOCUMENT_POSITION_CONTAINS: 16,
  DOCUMENT_POSITION_CONTAINED_BY: 32, DOCUMENT_POSITION_IMPLEMENTATION_SPECIFIC: 64 };
try { Object.assign(document.constructor.prototype, __NodeC); } catch (e) {}
try { Object.assign(Object.getPrototypeOf(document.body) || {}, __NodeC); } catch (e) {}
globalThis.Node = globalThis.Node || __NodeC;
try { for (const k in __NodeC) { if (globalThis.Node[k] === undefined) globalThis.Node[k] = __NodeC[k]; } } catch (e) {}

/* custom elements registry: registered classes upgrade matching elements.
 * Stamping mirrors the constructor contract, if the class exposes a
 * template (static or prototype getter) and the element carries no
 * server-rendered children, the template content is cloned into it. */
globalThis.customElements = globalThis.customElements || (function () {
  const defs = new Map();
  const pending = new Map();
  function stamp(el, ctor) {
    let tmpl = null;
    try { tmpl = ctor.template; } catch (e) {}
    if (!tmpl) { try { tmpl = ctor.prototype && ctor.prototype.template; } catch (e) {} }
    if (tmpl && tmpl.content && el.children && el.children.length === 0) {
      for (const c of tmpl.content.childNodes) el.appendChild(c.cloneNode(true));
    }
  }
  function upgradeEl(el) {
    try {
      const name = String(el.tagName || '').toLowerCase();
      const ctor = defs.get(name);
      if (!ctor || el.__sq_upgraded) return;
      el.__sq_upgraded = true;
      try { new ctor(); } catch (e) {}
      stamp(el, ctor);
    } catch (e) {}
  }
  function upgradeAll(name) {
    try {
      const els = document.getElementsByTagName(name);
      for (let i = 0; i < els.length; i++) upgradeEl(els[i]);
    } catch (e) {}
  }
  return {
    define(name, ctor) {
      const key = String(name).toLowerCase();
      defs.set(key, ctor);
      upgradeAll(key);
      const w = pending.get(key);
      if (w) { pending.delete(key); w(); }
    },
    get(name) { return defs.get(String(name).toLowerCase()); },
    upgrade(el) { if (el) upgradeEl(el); },
    whenDefined(name) {
      const key = String(name).toLowerCase();
      if (defs.has(key)) return Promise.resolve();
      return new Promise((resolve) => {
        const w = pending.get(key) || (() => {});
        pending.set(key, () => { w(); resolve(); });
      });
    },
  };
})();

/* Web Animations API stub: element.animate(keyframes, options) */
function __sqAnimation() {
  let finish_resolve = null;
  const finished = new Promise(function (r) { finish_resolve = r; });
  const a = {
    currentTime: 0, effect: null, finished: finished,
    id: '', pending: false, playState: 'finished', playbackRate: 1, replaceState: 'active',
    startTime: 0, timeline: null,
    cancel() {}, commitStyles() {}, finish() { if (finish_resolve) finish_resolve(); },
    pause() {}, play() {}, persist() {}, reverse() {}, updatePlaybackRate() {},
    addEventListener() {}, removeEventListener() {}, onfinish: null, oncancel: null
  };
  setTimeout(function () { if (finish_resolve) finish_resolve(); }, 0);
  return a;
}
try {
  const __elProto = Object.getPrototypeOf(document.body);
  if (__elProto && !__elProto.animate) {
    __elProto.animate = function () { return __sqAnimation(); };
  }
} catch (e) {}

/* Fetch API primitives (Headers / Request / Response)
 * Page bootstraps and many analytics bundles construct a Request before
 * calling fetch; without these they throw "Request is not defined". */
class SQHeaders {
  constructor(init) {
    this._m = new Map();
    if (init instanceof SQHeaders) init.forEach((v, k) => this.set(k, v));
    else if (Array.isArray(init)) init.forEach(p => this.append(p[0], p[1]));
    else if (init && typeof init === 'object') for (const k in init) this.set(k, init[k]);
  }
  get(n) { const v = this._m.get(String(n).toLowerCase()); return v === undefined ? null : v; }
  set(n, v) { this._m.set(String(n).toLowerCase(), String(v)); }
  append(n, v) {
    n = String(n).toLowerCase();
    const prev = this._m.get(n);
    this._m.set(n, prev ? prev + ', ' + String(v) : String(v));
  }
  has(n) { return this._m.has(String(n).toLowerCase()); }
  'delete'(n) { this._m.delete(String(n).toLowerCase()); }
  forEach(cb, thisArg) { for (const [k, v] of this._m) cb.call(thisArg, v, k, this); }
  entries() { return this._m.entries(); }
  keys() { return this._m.keys(); }
  values() { return this._m.values(); }
  getSetCookie() { const v = this.get('set-cookie'); return v === null ? [] : [v]; }
  [Symbol.iterator]() { return this._m.entries(); }
}
class SQRequest {
  constructor(input, init) {
    init = init || {};
    const base = (input && typeof input === 'object' && 'url' in input) ? input : null;
    let url = base ? String(base.url) : String(input == null ? '' : input);
    if (url && !/^[a-z][a-z0-9+.-]*:/i.test(url) && globalThis.location) {
      try { url = new URLShim(url, globalThis.location.href).href; } catch (e) {}
    }
    this.url = url;
    this.method = String(init.method || (base && base.method) || 'GET').toUpperCase();
    const h = init.headers || (base && base.headers);
    this.headers = h instanceof SQHeaders ? h : new SQHeaders(h);
    this.body = ('body' in init) ? init.body : ((base && base.body) || null);
    this.mode = init.mode || (base && base.mode) || 'cors';
    this.credentials = init.credentials || (base && base.credentials) || 'same-origin';
    this.cache = init.cache || 'default';
    this.redirect = init.redirect || 'follow';
    this.referrer = init.referrer || 'about:client';
    this.referrerPolicy = init.referrerPolicy || '';
    this.integrity = init.integrity || '';
    this.keepalive = !!init.keepalive;
    this.signal = init.signal || (base && base.signal) || null;
    this.destination = '';
    this.isHistoryNavigation = false;
  }
  clone() { return new SQRequest(this); }
}
class SQResponse {
  constructor(body, init) {
    init = init || {};
    this._body = body == null ? '' : String(body);
    this.status = init.status === undefined ? 200 : init.status;
    this.ok = this.status >= 200 && this.status < 300;
    this.statusText = init.statusText || '';
    this.headers = init.headers instanceof SQHeaders ? init.headers : new SQHeaders(init.headers);
    this.url = init.url || '';
    this.redirected = !!init.redirected;
    this.type = init.type || 'default';
    this.bodyUsed = false;
  }
  get body() {
    const text = this._body;
    const chunks = [];
    for (let i = 0; i < text.length; i += 65536) chunks.push(text.substr(i, 65536));
    let pos = 0;
    return {
      locked: false,
      getReader() {
        return {
          read() {
            return Promise.resolve(pos < chunks.length
              ? { done: false, value: chunks[pos++] }
              : { done: true, value: undefined });
          },
          cancel() { pos = chunks.length; },
          releaseLock() {}
        };
      },
      cancel() { pos = chunks.length; }
    };
  }
  text() { this.bodyUsed = true; return Promise.resolve(this._body); }
  json() {
    this.bodyUsed = true;
    try { return Promise.resolve(JSON.parse(this._body || 'null')); }
    catch (e) { return Promise.reject(e); }
  }
  arrayBuffer() {
    this.bodyUsed = true;
    const u = new Uint8Array(this._body.length);
    for (let i = 0; i < this._body.length; i++) u[i] = this._body.charCodeAt(i) & 255;
    return Promise.resolve(u.buffer);
  }
  blob() {
    this.bodyUsed = true;
    return Promise.resolve({ size: this._body.length, type: this.headers.get('content-type') || '' });
  }
  clone() { return new SQResponse(this._body, this); }
}
globalThis.Headers = SQHeaders;
globalThis.Request = SQRequest;
globalThis.Response = SQResponse;

/* XMLHttpRequest over fetch (async; enough for analytics/beacons/SPF) */
globalThis.XMLHttpRequest = function () {
  this.readyState = 0; this.status = 0; this.statusText = ''; this.responseText = '';
  this.response = ''; this.responseType = ''; this.responseURL = '';
  this.onload = null; this.onerror = null; this.onabort = null; this.onreadystatechange = null;
  this.withCredentials = false; this._headers = {}; this._method = 'GET'; this._url = '';
  this._async = true; this.timeout = 0; this.upload = { addEventListener() {} };
};
globalThis.XMLHttpRequest.prototype = {
  UNSENT: 0, OPENED: 1, HEADERS_RECEIVED: 2, LOADING: 3, DONE: 4,
  open(method, url, async) {
    this._method = String(method || 'GET').toUpperCase();
    this._url = String(url || '');
    this._async = async !== false;
    this._setReady(1);
  },
  setRequestHeader(k, v) { this._headers[String(k)] = String(v); },
  _setReady(n) {
    this.readyState = n;
    try { if (this.onreadystatechange) this.onreadystatechange({ target: this, type: 'readystatechange' }); } catch (e) {}
  },
  abort() { this._setReady(4); if (this.onabort) this.onabort({ target: this, type: 'abort' }); },
  getAllResponseHeaders() { return ''; },
  getResponseHeader() { return null; },
  overrideMimeType() {},
  addEventListener(type, fn) {
    if (type === 'load') this.onload = fn;
    else if (type === 'error') this.onerror = fn;
    else if (type === 'abort') this.onabort = fn;
    else if (type === 'readystatechange') this.onreadystatechange = fn;
  },
  removeEventListener() {},
  send(body) {
    const self = this;
    const go = typeof fetch === 'function' ? fetch : null;
    if (!go) { self.status = 0; self._setReady(4); if (self.onerror) self.onerror({ target: self }); return; }
    go(self._url, { method: self._method, headers: self._headers, body: self._method === 'GET' || self._method === 'HEAD' ? undefined : (body === undefined ? null : body) })
      .then(function (res) {
        self.status = res.status; self.statusText = res.statusText || '';
        self.responseURL = self._url;
        return res.text().then(function (t) {
          self.responseText = t; self.response = t;
          self._setReady(4);
          if (self.onload) self.onload({ target: self, type: 'load' });
        });
      })
      .catch(function (err) {
        self.status = 0; self._setReady(4);
        if (self.onerror) self.onerror({ target: self, type: 'error' });
      });
  }
};

/* AbortController / AbortSignal (fetch signals, throwIfAborted) */
globalThis.AbortSignal = globalThis.AbortSignal || function AbortSignal() {
  this.aborted = false; this.reason = undefined; this.onabort = null;
  this.addEventListener = function () {}; this.removeEventListener = function () {};
  this.throwIfAborted = function () {
    if (this.aborted) throw (this.reason || new Error('AbortError'));
  };
};
AbortSignal.timeout = function (ms) { return new AbortSignal(); };
AbortSignal.abort = function (reason) {
  const sig = new AbortSignal();
  sig.aborted = true;
  sig.reason = reason || new Error('AbortError');
  return sig;
};
globalThis.AbortController = globalThis.AbortController || function AbortController() {
  const sig = new AbortSignal();
  this.signal = sig;
  this.abort = function (reason) {
    if (sig.aborted) return;
    sig.aborted = true;
    sig.reason = reason || new Error('AbortError');
    if (sig.onabort) try { sig.onabort({ target: sig, type: 'abort' }); } catch (e) {}
  };
};

/* Image constructor */
globalThis.Image = function (w, h) {
  const img = document.createElement('img');
  if (w) img.width = w;
  if (h) img.height = h;
  return img;
};

/* Range and Selection: endpoint-based (container node + offset) ranges
 * over the live DOM; text extraction works across inline boundaries for
 * the common cases (same-node and ancestor/descendant endpoints). */
class SQRange {
  constructor() {
    this.startContainer = document.body || document.documentElement;
    this.startOffset = 0;
    this.endContainer = this.startContainer;
    this.endOffset = 0;
  }
  get collapsed() { return this.startContainer === this.endContainer && this.startOffset === this.endOffset; }
  get commonAncestorContainer() {
    const chain = [];
    let c = this.startContainer;
    while (c) { chain.push(c); c = c.parentNode; }
    let e = this.endContainer;
    while (e) { if (chain.indexOf(e) >= 0) return e; e = e.parentNode; }
    return document.body;
  }
  setStart(node, offset) { this.startContainer = node; this.startOffset = offset | 0; }
  setEnd(node, offset) { this.endContainer = node; this.endOffset = offset | 0; }
  _indexOf(node) {
    const p = node && node.parentNode;
    if (!p || !p.childNodes) return 0;
    return [].slice.call(p.childNodes).indexOf(node);
  }
  setStartBefore(node) { this.setStart(node.parentNode || node, this._indexOf(node)); }
  setStartAfter(node) { this.setStart(node.parentNode || node, this._indexOf(node) + 1); }
  setEndBefore(node) { this.setEnd(node.parentNode || node, this._indexOf(node)); }
  setEndAfter(node) { this.setEnd(node.parentNode || node, this._indexOf(node) + 1); }
  selectNode(node) { this.setStartBefore(node); this.setEndAfter(node); }
  selectNodeContents(node) {
    this.setStart(node, 0);
    this.setEnd(node, node && node.childNodes ? node.childNodes.length : 0);
  }
  collapse(toStart) {
    if (toStart) { this.endContainer = this.startContainer; this.endOffset = this.startOffset; }
    else { this.startContainer = this.endContainer; this.startOffset = this.endOffset; }
  }
  cloneRange() {
    const r = new SQRange();
    r.startContainer = this.startContainer; r.startOffset = this.startOffset;
    r.endContainer = this.endContainer; r.endOffset = this.endOffset;
    return r;
  }
  detach() {}
  compareBoundaryPoints(how, other) {
    if (!other) return 0;
    if (this.startContainer === other.startContainer) {
      const d = (how === 1 || how === 3) ? this.startOffset - other.startOffset
                                         : this.endOffset - other.endOffset;
      return d < 0 ? -1 : d > 0 ? 1 : 0;
    }
    try {
      const pos = this.startContainer.compareDocumentPosition(other.startContainer);
      return (pos & 2) ? -1 : 1;
    } catch (e) { return 0; }
  }
  intersectsNode(node) {
    if (!node || !this.commonAncestorContainer) return false;
    const ca = this.commonAncestorContainer;
    return node === ca || ca.contains(node) || node.contains(ca);
  }
  toString() {
    try {
      if (this.startContainer === this.endContainer) {
        if (this.startContainer.nodeType === 3)
          return String(this.startContainer.textContent || '').slice(this.startOffset, this.endOffset);
        const kids = this.startContainer.childNodes || [];
        let s = '';
        for (let i = this.startOffset; i < this.endOffset && i < kids.length; i++)
          s += kids[i].textContent || '';
        return s;
      }
      let s = '';
      const sc = this.startContainer, ec = this.endContainer;
      if (sc.nodeType === 3) s += String(sc.textContent || '').slice(this.startOffset);
      else {
        const kids = sc.childNodes || [];
        for (let i = this.startOffset; i < kids.length; i++) s += kids[i].textContent || '';
      }
      const ca = this.commonAncestorContainer;
      if (ca && ca !== sc && ca !== ec && ca.childNodes) {
        const kids = [].slice.call(ca.childNodes);
        const si = kids.indexOf(sc), ei = kids.indexOf(ec);
        if (si >= 0 && ei > si)
          for (let i = si + 1; i < ei; i++) s += kids[i].textContent || '';
        /* descendant endpoints: middle text comes through the slices below */
        if (si < 0 || ei < 0) s += ca.textContent || '';
      }
      if (ec.nodeType === 3) s += String(ec.textContent || '').slice(0, this.endOffset);
      else {
        const kids = ec.childNodes || [];
        for (let i = 0; i < this.endOffset && i < kids.length; i++) s += kids[i].textContent || '';
      }
      return s;
    } catch (e) { return ''; }
  }
  cloneContents() {
    const f = document.createDocumentFragment();
    const t = this.toString();
    if (t) f.appendChild(document.createTextNode(t));
    return f;
  }
  deleteContents() {
    if (this.startContainer === this.endContainer && this.startContainer.nodeType === 3) {
      const t = String(this.startContainer.textContent || '');
      this.startContainer.textContent = t.slice(0, this.startOffset) + t.slice(this.endOffset);
      this.endOffset = this.startOffset;
    }
  }
  extractContents() {
    const f = this.cloneContents();
    this.deleteContents();
    return f;
  }
  insertNode(node) {
    const p = this.startContainer;
    if (!p) return;
    if (p.nodeType === 3) {
      const par = p.parentNode;
      if (!par) return;
      const nx = p.nextSibling;
      if (nx) par.insertBefore(node, nx); else par.appendChild(node);
      return;
    }
    if (p.childNodes) {
      const kids = [].slice.call(p.childNodes);
      const ref = kids[this.startOffset] || null;
      if (ref) p.insertBefore(node, ref); else p.appendChild(node);
      if (this.endContainer === p) this.endOffset++;
    }
  }
  surroundContents(node) {
    if (node) node.appendChild(this.cloneContents());
    this.deleteContents();
  }
  createContextualFragment(html) {
    const t = document.createElement('div');
    t.innerHTML = String(html);
    const f = document.createDocumentFragment();
    const kids = [].slice.call(t.childNodes || []);
    for (const k of kids) f.appendChild(k);
    return f;
  }
  _rectElement() {
    let n = this.startContainer;
    while (n && n.nodeType !== 1) n = n.parentNode;
    return n;
  }
  getBoundingClientRect() {
    const el = this._rectElement();
    if (el && el.getBoundingClientRect) return el.getBoundingClientRect();
    return { x: 0, y: 0, top: 0, left: 0, right: 0, bottom: 0, width: 0, height: 0 };
  }
  getClientRects() {
    const arr = [this.getBoundingClientRect()];
    arr.item = (i) => arr[i] || null;
    return arr;
  }
}
globalThis.Range = SQRange;

class SQSelection {
  constructor() {
    this._range = null;
    this.anchorNode = null; this.anchorOffset = 0;
    this.focusNode = null; this.focusOffset = 0;
  }
  get rangeCount() { return this._range ? 1 : 0; }
  get isCollapsed() { return !this._range || this._range.collapsed; }
  get type() { return !this._range ? 'None' : (this._range.collapsed ? 'Caret' : 'Range'); }
  _sync() {
    if (!this._range) { this.anchorNode = null; this.anchorOffset = 0; this.focusNode = null; this.focusOffset = 0; return; }
    this.anchorNode = this._range.startContainer; this.anchorOffset = this._range.startOffset;
    this.focusNode = this._range.endContainer; this.focusOffset = this._range.endOffset;
  }
  addRange(range) { if (!range) return; this._range = range; this._sync(); }
  removeRange(range) { if (!range || this._range === range) this.removeAllRanges(); }
  removeAllRanges() { this._range = null; this._sync(); }
  getRangeAt(index) {
    if (index !== 0 || !this._range) throw new RangeError('getRangeAt: no range at index ' + index);
    return this._range;
  }
  collapse(node, offset) {
    const r = new SQRange();
    if (node) r.setStart(node, offset || 0);
    r.collapse(true);
    this.addRange(r);
  }
  setPosition(node, offset) { this.collapse(node, offset); }
  collapseToStart() { if (this._range) { this._range.collapse(true); this._sync(); } }
  collapseToEnd() { if (this._range) { this._range.collapse(false); this._sync(); } }
  extend(node, offset) {
    if (!this._range) { this.collapse(node, offset); return; }
    this._range.setEnd(node, offset || 0);
    this._sync();
  }
  setBaseAndExtent(anchorNode, anchorOffset, focusNode, focusOffset) {
    const r = new SQRange();
    r.setStart(anchorNode, anchorOffset || 0);
    r.setEnd(focusNode, focusOffset || 0);
    this.addRange(r);
  }
  selectAllChildren(node) {
    const r = new SQRange();
    r.selectNodeContents(node);
    this.addRange(r);
  }
  deleteFromDocument() { if (this._range) this._range.deleteContents(); }
  containsNode(node, allowPartial) {
    if (!this._range || !node) return false;
    const ca = this._range.commonAncestorContainer;
    if (ca && ca.contains && ca.contains(node)) return true;
    return !!(allowPartial && ca && node.contains && node.contains(ca));
  }
  toString() { return this._range ? this._range.toString() : ''; }
}
globalThis.Selection = SQSelection;
const __sqSelection = new SQSelection();
globalThis.getSelection = function () { return __sqSelection; };

/* DOMParser: parse a string into a new document (detached nodes from a
 * fragment parse; HTML documents get synthesized html/head/body). */
class SQDOMParser {
  parseFromString(str, mime) {
    const text = String(str === null || str === undefined ? '' : str);
    const type = String(mime || 'text/html').toLowerCase();
    const tmp = document.createElement('div');
    tmp.innerHTML = text;
    const kids = [].slice.call(tmp.childNodes || []);
    if (type === 'text/html') {
      const doc = document.implementation.createHTMLDocument('');
      for (const k of kids) doc.body.appendChild(k);
      /* the factory document's query helpers are inert stubs; delegate
       * them to the parsed body so the returned document is queryable */
      try {
        doc.querySelector = (s) => doc.body.querySelector(s);
        doc.querySelectorAll = (s) => doc.body.querySelectorAll(s);
        doc.getElementById = (id) => {
          try { return doc.body.querySelector('#' + String(id)); } catch (e) { return null; }
        };
        doc.getElementsByTagName = (t) => doc.body.getElementsByTagName(t);
      } catch (e) {}
      return doc;
    }
    let root = null;
    for (const k of kids) if (k.nodeType === 1) { root = k; break; }
    return {
      nodeType: 9, nodeValue: null, title: '',
      documentElement: root, head: null, body: null,
      createElement: (t) => document.createElement(t),
      createElementNS: (ns, t) => document.createElementNS(ns, t),
      createTextNode: (t) => document.createTextNode(t),
      createComment: (t) => document.createComment(t),
      createDocumentFragment: () => document.createDocumentFragment(),
      getElementById: (id) => {
        if (!root) return null;
        try {
          if (root.id === String(id)) return root;
          return root.querySelector ? root.querySelector('#' + String(id)) : null;
        } catch (e) { return null; }
      },
      getElementsByTagName: (t) => root ? root.getElementsByTagName(t) : [],
      querySelector: (s) => root ? root.querySelector(s) : null,
      querySelectorAll: (s) => root ? root.querySelectorAll(s) : [],
      addEventListener() {}, removeEventListener() {}, dispatchEvent() { return true; },
    };
  }
}
globalThis.DOMParser = SQDOMParser;

/* XMLSerializer: serialize a node (or document) back to markup; elements
 * go through outerHTML, which carries canonical SVG casing. */
class SQXMLSerializer {
  serializeToString(node) {
    if (!node) throw new TypeError('XMLSerializer.serializeToString: node expected');
    if (node.nodeType === 9)
      return node.documentElement ? this.serializeToString(node.documentElement) : '';
    if (node.nodeType === 3 || node.nodeType === 8) {
      const t = String(node.textContent || '');
      if (node.nodeType === 8) return '<!--' + t + '-->';
      return t.replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;');
    }
    if (node.nodeType === 1 && typeof node.outerHTML === 'string') return node.outerHTML;
    let out = '';
    const kids = node.childNodes || [];
    for (const k of kids) out += this.serializeToString(k);
    return out;
  }
}
globalThis.XMLSerializer = SQXMLSerializer;
globalThis.elementFromPoint = (x, y) => document.elementFromPoint(x, y);
globalThis.__sqListenersKey = listenerKey;
class SQShadowRoot extends SQFragment {
  constructor(host, mode) {
    super();
    this.host = host;
    this.mode = mode || 'open';
  }
  get innerHTML() {
    let out = '';
    for (const c of this._fragment) out += c.outerHTML !== undefined ? c.outerHTML : c.textContent || '';
    return out;
  }
  set innerHTML(v) {
    this._fragment.length = 0;
    const tmp = document.createElement('div');
    tmp.innerHTML = v;
    for (const c of tmp.childNodes) this._fragment.push(c);
  }
}
globalThis.ShadowRoot = SQShadowRoot;
globalThis.DocumentFragment = globalThis.DocumentFragment || SQFragment;

class SQReadableStream {
  constructor(start) {
    this._chunks = [];
    this._closed = false;
    this._err = null;
    const ctrl = {
      enqueue: (c) => { this._chunks.push(c); },
      close: () => { this._closed = true; },
      error: (e) => { this._err = e || new Error('stream error'); },
    };
    if (typeof start === 'function') { try { start(ctrl); } catch (e) { this._err = e; } }
    else if (start && typeof start.start === 'function') { try { start.start(ctrl); } catch (e) { this._err = e; } }
  }
  getReader() {
    const self = this;
    return {
      _i: 0,
      read() {
        return new Promise((resolve, reject) => {
          if (self._err) { reject(self._err); return; }
          if (self._i < self._chunks.length) resolve({ done: false, value: self._chunks[self._i++] });
          else resolve({ done: true, value: undefined });
        });
      },
      cancel() { self._chunks.length = 0; self._closed = true; },
      releaseLock() {},
    };
  }
  cancel() { this._chunks.length = 0; this._closed = true; }
  get locked() { return false; }
}
globalThis.ReadableStream = SQReadableStream;

/* mutation notification: wrap the C DOM bindings so MutationObserver
 * observers see childList / attributes / characterData changes */
(function () {
  const W = (p) => { try { return p === null || p === undefined ? null : wrap(p); } catch (e) { return null; } };
  const wrapMut = (name, notify) => {
    const orig = C[name];
    if (typeof orig !== 'function') return;
    C[name] = function () {
      const info = { old: null };
      try { info.old = notify.before ? notify.before.apply(null, arguments) : null; } catch (e) {}
      const r = orig.apply(this, arguments);
      try { notify.after(r, arguments, info); } catch (e) {}
      return r;
    };
  };
  wrapMut('append', {
    after(r, args) { __sq_notify_mutation('childList', W(args[0]), { added: [W(args[1])] }); },
  });
  wrapMut('insertBefore', {
    after(r, args) { __sq_notify_mutation('childList', W(args[0]), { added: [W(args[1])] }); },
  });
  wrapMut('remove', {
    before(parent, child) { return W(child); },
    after(r, args, info) { __sq_notify_mutation('childList', W(args[0]), { removed: [info.old] }); },
  });
  wrapMut('removeAll', {
    before(parent) { return W(parent).childNodes.slice(); },
    after(r, args, info) { __sq_notify_mutation('childList', W(args[0]), { removed: info.old }); },
  });
  wrapMut('setText', {
    after(r, args) { __sq_notify_mutation('characterData', W(args[0]), {}); },
  });
  wrapMut('setAttr', {
    before(node, name) { return C.attr(node, String(name)); },
    after(r, args, info) {
      __sq_notify_mutation('attributes', W(args[0]),
                           { attributeName: String(args[1]), oldValue: info.old });
    },
  });
  wrapMut('removeAttr', {
    before(node, name) { return C.attr(node, String(name)); },
    after(r, args, info) {
      __sq_notify_mutation('attributes', W(args[0]),
                           { attributeName: String(args[1]), oldValue: info.old });
    },
  });
  wrapMut('setHtml', {
    after(r, args) { __sq_notify_mutation('childList', W(args[0]), {}); },
  });
})();
})();

)PRELUDE";

JSValue js_console_log(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  Instance* inst = (Instance*)JS_GetContextOpaque(ctx);
  std::string out;
  for (int i = 0; i < argc; i++) {
    if (i) out += " ";
    /* errors: include stack */
    JSValue stack = JS_GetPropertyStr(ctx, argv[i], "stack");
    if (!JS_IsUndefined(stack) && !JS_IsException(stack)) {
      const char* st = JS_ToCString(ctx, stack);
      if (st) {
        out += st;
        JS_FreeCString(ctx, st);
        JS_FreeValue(ctx, stack);
        continue;
      }
      JSValue stray = JS_GetException(ctx); /* conversion threw: clear it */
      JS_FreeValue(ctx, stray);
    }
    JS_FreeValue(ctx, stack);
    const char* s = JS_ToCString(ctx, argv[i]);
    if (s) {
      out += s;
      JS_FreeCString(ctx, s);
    } else {
      JSValue stray = JS_GetException(ctx); /* conversion threw: clear it */
      JS_FreeValue(ctx, stray);
      JSValue j = JS_JSONStringify(ctx, argv[i], JS_UNDEFINED, JS_UNDEFINED);
      if (!JS_IsException(j)) {
        const char* s2 = JS_ToCString(ctx, j);
        if (s2) out += s2;
        else { JSValue stray2 = JS_GetException(ctx); JS_FreeValue(ctx, stray2); }
        JS_FreeCString(ctx, s2);
      } else {
        JSValue stray2 = JS_GetException(ctx);
        JS_FreeValue(ctx, stray2);
      }
      JS_FreeValue(ctx, j);
    }
  }
  /* a page must not grow the retained log without bound */
  if (out.size() > 8192) out.resize(8192);
  if (inst->console_log.size() < 400) inst->console_log.push_back(out);
  engine_log(1, "[js] %s", out.c_str());
  return JS_UNDEFINED;
}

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
    std::lock_guard<std::mutex> lk(g_reg_mtx);
    auto it = g_node_registry.find(node_id);
    if (it != g_node_registry.end()) n = it->second;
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

void pump_raf(Instance* inst) {
  JSContext* ctx = inst->jctx;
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
  int scroll_y = inst->scroll_y.load(std::memory_order_relaxed);
  if (scroll_y != inst->js_scroll_y) {
    inst->js_scroll_y = scroll_y;
    JSValue g = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, g, "__sq_scroll_y", JS_NewInt32(ctx, scroll_y));
    JS_FreeValue(ctx, g);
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

} /* namespace sqrl */

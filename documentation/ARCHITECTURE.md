# Square Engine Architecture

Square is a from-scratch browser engine written in **C++17** (with C components for QuickJS, vendored decoders and the Flame JIT). It builds as a shared library (`libsquare.so` on Linux, `square.dll` on Windows) that exposes a small C API (`include/square.h`), plus thin executables:

| Artifact | Role |
|---|---|
| `libsquare.so` / `square.dll` | The engine. One `square_instance` = one page/document with its own page thread, thread pools, JS runtime and layout. |
| `square_engine(.exe)` | Headless test harness (loads a URL, waits, saves PNG). Source: `test/engine_main.cpp` (referenced by build scripts; `tools/headless_main.cpp` is the present headless tool). |
| `square_tab_process(.exe)` | Per-tab engine process (`app/tab_main.cpp`): one real `square_instance`, talks to the browser host over stdin/stdout pipes. |
| `square(.exe)` / `square` | Browser host (`app/`): windows, tabs, address bar, CUI-rendered chrome. Never loads the engine directly; every `square_*` call goes through `app/remote_instance.cpp` IPC. |

Everything below is a map; each subsystem has its own document in this folder (see [README.md](README.md)).

---

## 1. Repository map

```
include/square.h            Public C API (opaque square_instance, states, telemetry, input, render)
src/                        Engine sources
  square_internal.h         Shared types: Color, Rect, Length, Node, ComputedStyle, Box, Document, Surface,
                            HttpResult, CookieJar, ThreadPool, RendererBackend, PerfCounters, all gfx/font/image APIs
  square_content.cpp/.h     HTML tokenizer + tree builder + serializer; utility strings/entities
  square_css.cpp            CSS stylesheet tokenizer/parser, selector parsing, media queries, scrollbar rules
  square_css_selectors.cpp  Selector matching (right-to-left, pseudo-classes, attributes)
  square_css_values.cpp     Computed-value parsers (lengths, calc, colors, gradients, transforms, filters)
  square_style.cpp          Declaration application, cascade, inheritance, custom properties, animations,
                            transitions, view-transition rules, cascade entry points
  square_layout_internal.h  Layout contract + internal declarations
  square_layout_common.cpp  Length resolution, style predicates, fonts, intrinsic sizing, box tree helpers
  square_layout_inline.cpp  Inline formatting: flattening, line breaking, fragments
  square_layout_block.cpp   Block flow, layout_element() dispatch, abs/fixed positioning, layout_document()
  square_layout_flex.cpp    Flexbox
  square_layout_grid.cpp    CSS Grid
  square_layout_table.cpp   Tables (anonymous table objects, spans, cell alignment)
  square_layout_paint.cpp   Paint traversal, stacking/clipping/opacity/transforms, scrollbar, document paint,
                            RendererBackend selection, box-tree dumps
  square_font.cpp           Font resolution/cache, embedded Inter, web fonts, HarfBuzz shaping, bidi, metrics
  square_image.cpp          Image decode (stb PNG/JPEG/GIF, libwebp, SVG), image cache
  square_svg.cpp            LunaSVG + PlutoVG SVG rasterizer wrapper
  square_gfx.cpp            Software rasterizer: rounded rects, gradients, shadows, blits, glyphs, paths, PNG
  square_net.cpp            URL utils, HTTP/1.1 + HTTP/2 (via square_h2.h), TLS (OpenSSL/Schannel), gzip/brotli,
                            cookies, ThreadPool
  square_h2.h               Header-only HTTP/2 client + HPACK
  hpack_huff.h              HPACK Huffman table
  square_platform.cpp       Instance, fetch/cache layer, image/iframe fetch hooks, refresh_page(), page_main()
                            pipeline + event loop, perf telemetry, logging
  square_platform_internal.h  Instance/ImageCache/PendingFetch definitions and cross-file declarations
  square_platform_api.cpp   Public C API implementation, input/hit testing/selection, tab-level thread entry
  square_platform_dom.cpp   DOM mutation bindings + dynamic subresource hooks called, from JS
  square_platform_js.cpp    QuickJS setup, JS prelude (DOM/Web API polyfills + bindings), event loop pumps,
                            fetch/timers/rAF/modules/dynamic scripts+styles, console
  EventStateManager.cpp     Hover/focus/cursor/event target helpers
  flame/                    Flame tiered JIT for QuickJS (compiled inside thirdparty/quickjs/quickjs.c)
  assets/                   Built-in browser:settings page and ERR_CONNECTION_TIMED_OUT page (generated .h arrays)
  debuggingtut1.txt         Worked example: debugging a native crash in Flame (good reference for crash triage)
app/
  browser_main.cpp          Host main(), logging plumbing, headless mode, CLI
  browser_win32.cpp         Win32 window/input/paint backend
  browser_x11.cpp           X11 window/input/paint backend
  cui_browser_ui.cpp/.h     Browser chrome rendered with vendored CUI immediate-mode UI
  remote_instance.cpp       Client-side implementation of square_* API over IPC (SQUARE_REMOTE_BROWSER)
  tab_main.cpp              Engine-process main loop
  tab_ipc.h                 IPC framing, Cmd/Msg enums, reader/writer helpers
tools/headless_main.cpp     Simple headless screenshot tool using public API
thirdparty/                 Vendored deps (not documented here): quickjs, harfbuzz, libwebp, zlib, brotli, svg
                            (LunaSVG+PlutoVG), CUI (submodule), fonts, winshim
```

---

## 2. Layered view

```
            Host application (square.exe / square / test harness / embedders)
                                  │  public C API (include/square.h)
                                  ▼
  ┌──────────────────────────────────────────────────────────────────────────────┐
  │ Instance (square_platform*.cpp)                                              │
  │  state machine · navigation · document lifetime · refresh_page() · timers    │
  │  input/hit-testing/selection · frame cache (Surface latest + frame_version)  │
  └───────┬───────────────────────┬────────────────────────┬─────────────────────┘
          │ load pipeline         │ event loop (page thread)│ JS runtime
          ▼                       ▼                         ▼
  ┌───────────────┐   ┌──────────────────────┐   ┌──────────────────────────────┐
  │ fetch layer   │   │ style → layout →     │   │ QuickJS + prelude + bindings │
  │ fetch_sync()  │   │ paint pipeline       │   │ DOM/Web API, fetch, timers,  │
  │ disk cache    │   │                      │   │ rAF, modules, observers      │
  │ image/iframe  │   │ square_style.cpp     │   │ + Flame JIT (inside QuickJS) │
  │ hooks         │   │ square_layout_*.cpp  │   └──────────────────────────────┘
  └───────┬───────┘   │ square_gfx/font/...  │
          ▼           └──────────┬───────────┘
  ┌───────────────┐              ▼
  │ net_http_get  │   ┌──────────────────────┐
  │ HTTP/1.1, h2  │   │ RendererBackend      │──► Surface (BGRA, straight alpha)
  │ TLS, cookies  │   │ CPU backend (only)   │──► square_render_bgra / save_png / IPC frame
  └───────────────┘   └──────────────────────┘
```

### Core data model (all in `src/square_internal.h` unless noted)

| Entity | Meaning |
|---|---|
| `square_instance` / `sqrl::Instance` | One page. Owns viewport, state, pools, cookie jar, image cache, document, box tree, latest painted surface, JS runtime, timers/fetches/rAF, input state. |
| `Document` | Parsed HTML: `root` (`N_DOCUMENT`), `html/head/body`, combined `StyleSheet`, `title`, `base_url`, `root_font_size`, `root_vars`. |
| `Node` | DOM node: type (`N_ELEMENT/TEXT/COMMENT/DOCTYPE`), tag, data, ns (`""`/svg), parent/children, attrs, computed `cs`, `pseudo[2]` (::before/::after), `sel_style` (::selection), `box`, dirty flag, container size `cq_w/h`. |
| `ComputedStyle` | Fully resolved presentation state for an element/pseudo (display, position, sizes, margins/padding/borders, colors, fonts, flex/grid, overflow, transforms, filters, animations, containment, container/anchor/view-transition fields...). |
| `Box` | Layout box generated from a Node. Border-box page coordinates (`x,y,w,h`), content size (`cw,ch`), edges, `kids` (in-flow), `out_of_flow`, `frags` (inline fragments), paint state, grid cell, marker, multicol info. |
| `InlineFrag` / `TextRun` | Laid-out inline content (text runs, inline boxes, replaced items, `<br>`). |
| `Surface` | BGRA pixel buffer (little-endian 0xAARRGGBB), stride bytes, optional `RendererBackend*`. |
| `ImageCache` | URL → `ImageInfo` (decoded gfx id + dimensions), LRU bounded (env `SQRL_IMAGE_CACHE_MAX`, default 256), single-flight fetch claims. |

---

## 3. End-to-end page load (`page_main` in `square_platform.cpp`)

Navigation is asynchronous: `square_load_url` / `square_load_html` / link clicks queue a navigation; a page thread runs `page_main(inst, url)`. States follow `SQ_STATE_IDLE → CONNECTING → DOCUMENT → STYLES → ASSETS → SCRIPT → READY`, or `ERROR`.

1. **Reset per-document state** — clear selection, press state, node registry/ids, dynamic resource queues; drop old image-cache entries; bump `nav_gen`; clear `settings_trusted`.
2. **Fetch document** — special-case `browser:settings` (served from embedded HTML, grants the per-document settings capability), otherwise `fetch_document_timed` with a 30 s wall-clock deadline; on timeout the built-in `ERR_CONNECTION_TIMED_OUT` page is served under the failed URL. Transport failure → `SQ_STATE_ERROR`.
3. **Parse HTML** — `html_parse_document`; set `Document::base_url`, image cache base, title; install single-flight image loader hook (`install_image_fetch_hook`).
4. **Stylesheets** — scan `<link rel=stylesheet>` and `<style>` in document order; fetch externals in parallel on the thread pool; after all land, parse **in document order** (cascade order matters); then fetch/parse one level of `@import`.
5. **Web fonts** — rank `@font-face` `src` candidates (ttf/otf preferred, woff skipped), fetch/register (two attempts) before first layout.
6. **Initial layout** — `refresh_page()` under `doc_mtx` (style tree → layout → paint) so something renders without JS.
7. **Images & iframes** — pre-scan `img/source/input` srcs, inline style and stylesheet `url()` backgrounds; enqueue fetches via the single-flight `ImageCache` (fetched on pool, decoded on `decode_pool`); scan `<iframe src>` and fetch/parse nested documents into the iframe cache (static render).
8. **JavaScript** — create QuickJS runtime (512 MB memory limit, 4 MB max stack, GC threshold default 8 MB, env overrides), install C bindings, evaluate the JS prelude, apply the `fetch()` patch, then evaluate `<script>` elements (inline/external, classic/module) strictly in document order; reject HTTP ≥400, HTML-as-script responses, and skip rocket-loader scripts. Expose `document.currentScript`. Fire `DOMContentLoaded` via `__sq_dom_content_loaded`; `window` `load` is fired later by `pump_window_load` once subresources settle.
9. **Event loop** (runs while the page lives):
   - Each iteration under `doc_mtx`: `pump_fetches`, `pump_rejections`, `pump_dynamic_styles`, `pump_dynamic_scripts`, `fire_timers`, drain QuickJS jobs, `pump_raf`, dispatch queued clicks, `pump_window_load`.
   - If `inst->dirty`: `refresh_page()` (incremental relayout fast path when possible, otherwise full restyle + relayout + paint).
   - Selection dirty → repaint only.
   - Running animations/transitions (or `@starting-style`): every ≥33 ms call `style_reanimate` (keyframe-only update), relayout, repaint.
   - If a navigation was requested, break out (the page thread then starts the next document).
   - Mark `READY` when `loading <= 0` and JS is idle (no timers/fetches/rAF/dynamic scripts/styles) and >250 ms since last activity.
   - Sleeps 2 ms while active, 8 ms when idle (`SQRL_NO_JS` keeps a simple idle loop).

Note: the JS thread *is* the page thread; input arrives on caller threads and is queued (`click_queue`, atomics), DOM access is serialized by `doc_mtx` (recursive).

---

## 4. Style → layout → paint pipeline

### 4.1 Style computation (`CSS.md`)
`style_tree(doc, vw, vh)` clears/recomputes computed styles for the whole tree; `style_subtree`, `style_node_single` are incremental paths. The cascade collects applicable rules from the combined `StyleSheet` (UA + author, in document order), evaluates media and `@container` queries, matches selectors right-to-left, resolves specificity/origin/important, inherits inherited properties, resolves `var()` against custom properties, then applies declarations into `ComputedStyle` via a large `apply_declaration` switch (parsers live in `square_css_values.cpp` / `square_style.cpp`).

### 4.2 Layout (`LAYOUT.md`)
`layout_document(doc, vw, vh, images, resolve_containers)` builds a fresh `Box` tree from the DOM+styles. `layout_element(b, el, lc)` is the recursive dispatcher:

- Caller sets `b->x,b->y,b->w,b->cw`; callee computes height and edges.
- Display dispatches to block (`layout_block_content`), inline sequence (`layout_inline_seq`), flex (`layout_flex_content`), grid (`layout_grid_content`), table (`layout_table_content`), or replaced element intrinsic sizing.
- Percentages, `em/rem/vw/vh/ch`, `calc()`, `min/max/clamp()` resolve through `res_l`/`res_pct_h`; vertical percentages require a definite containing height.
- Out-of-flow children are collected into `Box::out_of_flow` and positioned after in-flow layout (absolute/fixed containing blocks); sticky/relative offsets applied during layout/paint.
- A second style+layout pass resolves `@container` size queries from container sizes recorded on nodes (`cq_w/cq_h`).
- Tree is freed with `free_box_tree` before each relayout.

### 4.3 Paint & compositing (`LAYOUT.md`, `RENDERING.md`)
`paint_document(doc, root, surface, images, scroll_y, selection, clip)` walks the box tree in CSS paint order (background/borders/shadows, then content, then positioned/stacking-context descendants sorted by z-index), applies clipping (overflow, rounded clips, clip rects), transforms (2D matrix; 3D flag), opacity layers and filters, then rasterizes via the selected `RendererBackend`. The only backend is `cpu_renderer_backend()`; `SQRL_RENDERER=auto|cpu|gpu` is accepted and always resolves to CPU today (gpu logs a notice and falls back). The result is stored in `Instance::latest` (BGRA, viewport-sized), guarded by `paint_mtx`; `frame_version` increments whenever pixels change so the host/IPC knows when to copy.

### 4.4 Updating / invalidation
- `mark_dirty` / `mark_dirty_node` set `inst->dirty` and append to `dirty_nodes` (JS DOM mutations, attribute/style changes, resize, viewport change...).
- `refresh_page()` tries an **incremental relayout** when there is a small dirty set, no forced full restyle (`:hover`), not disabled (`SQRL_NO_INCR`), and no active animations: it restyles only the dirty subtrees/ancestors and re-runs `layout_element` up each box's ancestor chain until geometry is unchanged, then repaints. If that is impossible it falls back to a full `style_tree` + `layout_document` + paint.
- `:hover`/`:focus` changes set `force_full_style`, forcing a full restyle.
- Scroll (`square_set_scroll`) and scrollbar drag only update `scroll_y` and repaint — no relayout.
- Text selection repaint flags `sel_dirty`.
- CSS animations/transitions use the cheap `style_reanimate` path (no selector cascade) + relayout + paint, throttled to ~30 fps.
- Removed DOM nodes go to a graveyard (`Instance::graveyard`) until `sqrl_graveyard_sweep` proves no boxes reference them; `sqrl_forget_nodes` clears hover/focus if inside a removed subtree.

---

## 5. JavaScript runtime (`JAVASCRIPT.md`, `FLAME.md`)

- **QuickJS** runtime/context per Instance. C primitives are installed on the global object and mirrored into a `__sq` namespace object; the prelude (`k_js_prelude` in `square_platform_js.cpp`) builds the DOM/Web API surface (`document`, elements, events, `fetch`, `localStorage`, observers, etc.) on top of those primitives.
- DOM nodes are opaque handles backed by `Node*` through a registry (`g_node_registry`, `g_node_ids`, finalizer `node_finalizer`); node pointers must be re-resolved by id across navigation (dynamic resource pumps do this).
- **Threading**: all JS runs on the page thread under `doc_mtx`. Callbacks from input threads are queued; fetches run in pools and results are pumped on the page thread.
- **Scripts**: classically ordered by document order (inline and external interleaved); modules supported via custom loader; dynamically inserted `<script>`/`<link rel=stylesheet>` (by JS) start fetches on the pool and complete on the JS thread through `pump_dynamic_scripts`/`pump_dynamic_styles`.
- **Flame** is compiled inside the QuickJS translation unit (`thirdparty/quickjs/quickjs.c` includes `src/flame/flame_bridge.h` and `flame_all.h`). It observes interpreter execution through hooks (function entry, loop backedges, call sites, binary ops, property loads) and tiers hot bytecode to native code via its own emitter abstraction (x86-64 baseline implemented; ARM64 emitter exists but is less tested; the optimizing tier is referenced in headers but not present in this tree). `SQRL_NO_JIT` disables it globally.

---

## 6. Networking & resources (`NETWORK.md`)

- `fetch_sync(inst, url, dest, block_private_addrs)` in `square_platform.cpp` is the single choke point for subresources (dest = `document`, `style`, `script`, `image`, `font`, `iframe`, ...):
  - relative-URL resolution against `final_url`, control-character rejection;
  - security guards (see §8);
  - `file://` loading plus generated directory indexes, `data:` URLs;
  - on-disk HTTP cache for images under `SQRL_CACHE` dir (default `square_cache`), 2-day max age, 256 MB cap, ETag/Last-Modified revalidation;
  - fetch headers (`User-Agent`, `Accept`, `Accept-Language`, `Sec-Fetch-Dest/Mode/Site`, `Upgrade-Insecure-Requests`);
  - transient CDN block retry (up to 4 attempts with backoff on 429/503/Cloudflare-challenge body signatures; permanent 4xx never retried);
  - per-dest image cache stores for cacheable image responses.
- `net_http_get` (`square_net.cpp`) performs HTTP/1.1 or ALPN-negotiated HTTP/2 over OpenSSL (Linux) or Schannel (Windows), handles gzip/deflate/brotli, chunked transfer, redirects, cookies; `square_h2.h` implements HTTP/2 frames + HPACK in-header.
- Thread pools: `Instance::pool` (fetch workers, default from `SQRL_FETCH_THREADS` or a core-scaled value), `Instance::decode_pool` (image decode, `SQRL_IMAGE_THREADS`). Priority jobs (`submit_priority`) keep styles/fonts/iframes/scripts from queueing behind image fetches.

---

## 7. Concurrency, ownership & lifetime

| Thread / mutex | Notes |
|---|---|
| Page thread (`page_thread`) | Runs `page_main`; owns the JS runtime, DOM mutation, style/layout/paint, and all QuickJS calls. Holds `doc_mtx` around DOM work. |
| Nav thread (`nav_thread`) | Joins the previous page thread and starts the next `page_main` on navigation; serialized by `nav_thread_mtx` / `page_thread_mtx`. |
| Fetch pool / decode pool | Network and image decode. Results published to atomics/shared_ptrs; page thread pumps them. Workers may outlive navigation unless cancelled (`inst->cancel`). |
| Caller threads | Public API calls from the host: `square_render_bgra` copies from `latest` under `paint_mtx`; input calls queue events/atomics; `square_set_viewport` is safe between paints. |
| `mtx` | Protects doc/root_box/state-adjacent fields and `final_url`, `page_title`. |
| `doc_mtx` (recursive) | Serializes DOM tree access between page thread (JS/layout) and input/hit-testing code. |
| `js_mtx` | Protects pending fetch/click/dynamic-resource queues and timer/JS callbacks list (never held while invoking page JS). |
| `dirty_mtx` | Guards `dirty_nodes`. |
| `paint_mtx` | Guards `Surface latest`. |

Memory ownership highlights: `Document` owns the DOM tree; removed nodes are retained in `graveyard` until swept. `Box` trees are owned by the Instance (`root_box`) and recreated per full layout. Computed styles are allocated per element/pseudo and freed with the document. Images are owned by the gfx image store and referenced by integer ids.

---

## 8. Security model (see individual docs for details)

- **Network guard** in `fetch_sync`: web documents cannot load `file://` subresources; requests to private/loopback hostnames from public documents are rejected; non-document loads (and any `fetch()`) set the resolved-IP guard passed to the socket layer, so DNS rebinding to loopback/RFC1918/link-local is rejected at connect time. Top-level navigation is exempt so users can open local/dev sites.
- **Script guard**: HTTP error responses and HTML documents served as scripts are never evaluated (`looks_like_html_document`); source-text URLs must be resolved before fetches.
- **Cookies**: host-only jar; `HttpOnly` cookies hidden from `document.cookie`; `Secure` only on https.
- **Built-in settings page**: settings native functions (`__sq_get_setting`/`__sq_set_setting`) are installed only when `page_main` itself loads `browser:settings`, guarded by an unforgeable `settings_trusted` flag that page JS cannot set.
- **QuickJS resource limits**: 512 MB heap, 4 MB stack (mitigating runaway pages); layout recursion depth guards; font-family name length cap; URL control-character rejection.
- **Renderer**: no GPU path yet; all rasterization is CPU in-process.

---

## 9. Extending the engine (where to touch what)

| Task | Files / steps |
|---|---|
| Add a CSS property | Parse in `square_css_values.cpp` or value parser, apply in `apply_declaration` (`square_style.cpp`) into a `ComputedStyle` field (`square_internal.h`); consume in `square_layout_*.cpp` and/or `square_layout_paint.cpp`. Watch inheritance list in `square_style.cpp`. |
| Add a layout display mode | Add enum to `Display`, parse in `parse_display`; add dispatch in `layout_element` (`square_layout_block.cpp`); add intrinsic-width handling in `square_layout_common.cpp`; add paint handling in `square_layout_paint.cpp`. |
| Add a JS/DOM API | C primitive in `square_platform_dom.cpp`/`square_platform_js.cpp`, register in `page_main` (`setfn(...)`), expose in `k_js_prelude` (or docs in JAVASCRIPT.md). Mark dirty via `js_mark_dirty`/`mark_dirty_node`. |
| Add a resource dest type | Use `fetch_sync(inst, url, dest)`; add `Accept`/cache behavior there; add platform pre-scan/pump. |
| Add a raster primitive | Header declaration in `square_internal.h`, implement in `square_gfx.cpp`, call from `square_layout_paint.cpp`. |
| Add a build source | Update every build script's module list (`build.sh`, `build.bat`, `ci-build.sh`, `build_windows.sh`) — see `build.md`. |

---

## 10. Cross-cutting invariants & known gaps

- `ComputedStyle` is recomputed from scratch on full style passes; incremental restyles only recompute the affected subtrees — stale style pointers are dangerous. `Node::cs`, `pseudo[2]`, `sel_style` are engine-owned.
- `apply_declaration` ordering matters: animation/transition fields and `!important` are resolved during cascade, not layout.
- Layout assumes `Box::cs == Node::cs` for the box's node; type dispatch uses `ComputedStyle::display`.
- Percentage heights/vertical paddings require definite containing sizes; otherwise they collapse to 0/auto per `res_pct_h`.
- Paint is single-threaded and re-rasterizes into the full viewport surface; partial repaint is only via the clip parameter (not a tile cache).
- HTTP/1.1 is keep-alive-less; HTTP/2 supports a single active stream per request in `square_h2.h`.
- No GPU renderer yet; `SQRL_RENDERER=gpu` falls back to CPU.
- `<dialog>`, Popover API and Fullscreen API are listed as missing in README.
- Build scripts reference `test/engine_main.cpp` which is absent in this checkout (use `tools/headless_main.cpp`).

For runtime knobs, environment variables and debug switches see `ENVIRONMENT.md`; for subsystem specifics read the dedicated documents in this folder.

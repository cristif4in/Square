# Architecture

## System in one sentence

A host calls the public C API; each engine instance owns one page and runs its navigation, DOM, styles, layout, JavaScript, and paint lifecycle, while the desktop browser puts each tab in a separate engine process and forwards API calls over pipes.

## Layers and ownership

```text
Browser host (app/) ── IPC ──> tab process (app/tab_main.cpp)
                                   │ square_* C API
                                   ▼
                         Instance (src/square_platform*.cpp)
                  navigation · page thread · DOM · JS · frame
                   ├── fetch workers ──> square_net.cpp
                   ├── style tree ──> square_css.cpp / square_style.cpp
                   ├── box tree ──> square_layout_*.cpp
                   └── paint ──> square_layout_paint.cpp ──> square_gfx.cpp
```

The library can also be embedded directly using `include/square.h`. The browser host is a client of the tab process and does not link to or call the engine implementation directly in the normal process-isolated build.

## Core objects

- `square_instance` is the opaque public handle. Internally it is `sqrl::Instance` (`src/square_platform_internal.h`). It owns the viewport, state, page/navigation threads, worker pools, cookie jar, image cache, document, box tree, latest frame, and JS runtime.
- `Document` owns the parsed DOM root, document metadata, combined stylesheet, base URL, root font size and root custom properties.
- `Node` is an element, text, comment, or doctype. Element nodes keep attributes, parent/children, computed style, pseudo styles, current box pointer, and dirty/observer bookkeeping.
- `ComputedStyle` contains resolved values consumed by layout and paint. CSS strings should not leak into downstream code except where the style model intentionally retains text.
- `Box` is a per-layout snapshot. It refers back to a node and stores border/content geometry, children, out-of-flow children, fragments, and paint metadata. A relayout rebuilds this tree; do not treat boxes as persistent DOM objects.
- `Viewport` (`src/viewport.h/.cpp`) owns the device rect, HiDPI scale, page zoom and viewport-meta description, and derives layout CSS dimensions. `ZoomViewport` (`src/zoom_viewport.h/.cpp`) owns the pinch scale/translation over the unscaled device viewport and derives visual-viewport rectangles. Both are members of `Instance`.
- `Surface` is the BGRA pixel buffer for a painted frame. `Instance::layout_surface` holds layout-resolution paint (`vw x vh` CSS px); `Instance::latest` holds the device-sized composited output (base viewport scale + pinch transform). Both are protected by `paint_mtx`; `frame_version` signals new pixels to hosts.

## Navigation lifecycle

` square_load_url` and `square_load_html` queue work and return. The page thread executes `page_main` in `square_platform.cpp`. Public states are `IDLE → CONNECTING → DOCUMENT → STYLES → ASSETS → SCRIPT → READY`; fatal navigation errors end at `ERROR`.

1. Reset old-document state and advance navigation generation.
2. Fetch the document (or serve the privileged built-in settings page); establish final URL/base URL.
3. Parse HTML into a DOM tree and extract the title.
4. Fetch external stylesheets concurrently, then parse them in document order so cascade order remains stable. Process imports and web fonts.
5. Run initial style/layout/paint so content can appear before scripts finish.
6. Discover and schedule images and iframe documents. Image fetch and decode use separate pools.
7. Create QuickJS, install native bindings and JS prelude, then evaluate document scripts in order. DOMContentLoaded is fired after script execution; load waits for subresources through the event-loop pump.
8. Keep pumping asynchronous fetch results, rejections, dynamic styles/scripts, timers, JS jobs, animation frames, queued clicks, observers, and window load. Dirty DOM/style state triggers refresh and a new frame.

`READY` means the current page has settled according to Square's own idle/resource heuristic. The instance remains alive and can repaint for later input, timers, animation, or resources.

## Style, layout, paint dependency

The normal render path is `style_tree` → `layout_document` → `paint_document`, coordinated by `refresh_page`. Style produces `ComputedStyle`; layout produces a fresh `Box` tree and page height; paint consumes that tree into a surface. A CSS change can affect layout and paint, while a scroll change can repaint without relayout. Selection changes also use a repaint path. Container queries require a measurement pass: record container dimensions, recompute query-dependent styles, and lay out again.

See [CSS.md](CSS.md), [LAYOUT.md](LAYOUT.md), and [RENDERING.md](RENDERING.md) for contracts and limitations.

## Threading and synchronization

- The page thread owns the document lifecycle and runs QuickJS. JS callbacks and DOM mutation are serialized under recursive `doc_mtx`.
- Caller/UI threads may submit navigation, input, viewport, or scroll operations. Input is queued or synchronized through instance state; callers must not hold internal pointers.
- `pool` performs network/subresource work; `decode_pool` performs CPU image decoding. Workers publish results for the page thread to consume rather than editing the DOM.
- `mtx` protects broad instance/document/root-box/state access. `paint_mtx` protects the latest surface. Image cache has its own mutex. Follow the lock order visible in the function being modified; avoid invoking JS or callbacks while holding unrelated locks.
- Nodes detached by JS may be kept in the instance graveyard until teardown because old boxes/fragments can still refer to them during an update.

## Resource and frame flow

The fetch layer resolves URLs against the document base, handles transport/decompression/cookies, and returns bytes. HTML/CSS are parsed on page lifecycle paths. Images are claimed in the image cache to avoid duplicate in-flight work, decoded on the decode pool, then trigger a refresh. Paint writes a viewport-sized BGRA frame; host/IPC clients copy only when frame version changes.

## Extension guide

- New public capability: define ABI in `include/square.h`, implement in `square_platform_api.cpp`, then add IPC command and remote forwarding if browser-host tabs need it.
- New DOM/Web API: bind in `square_platform_js.cpp`; mutation/resource effects belong in `square_platform_dom.cpp`; mark dirty and ensure the page loop observes it.
- New CSS property: add storage/defaults to `ComputedStyle` (`square_internal.h`), parse/apply in CSS values/style code, then consume in layout or paint.
- New layout behavior: add/adjust computed fields first, implement in the relevant layout file, and ensure the paint tree represents the output.
- New image format: connect decode in `square_image.cpp`; retain stable intrinsic dimensions/cache behavior.
- New browser UI behavior: keep it in `app/`; use remote API and IPC rather than reaching into engine internals.

## Boundaries

The raster backend is software CPU today. `SQRL_RENDERER=auto|cpu|gpu` is accepted, but `gpu` logs a fallback. QuickJS is embedded with Square-specific bindings and polyfills; browser standards coverage is selective. The README is the high-level feature summary, while code paths are authoritative for implementation details.

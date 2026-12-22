# Source Map and Change Recipes

This index covers project-owned files outside `thirdparty/`. It groups related files to make ownership clear; the files themselves remain the final authority for exact behavior.

## Top level

- `README.md`: project overview, feature summary, supported build commands.
- `SECURITY.md`: supported versions/security reporting policy.
- `build.sh`, `ci-build.sh`, `build.bat`, `build_windows.sh`: explicit platform build and link commands; see [BUILD.md](BUILD.md).
- `.github/workflows/build.yml`: CI jobs, artifact upload and alpha release logic.
- `include/square.h`: public ABI.
- `tools/headless_main.cpp`: simple public-API screenshot harness.
- `test.txt`: small repository fixture/data file.

## App

- `app/browser_main.cpp`: host entry point, CLI, logging, tab setup.
- `app/browser_win32.cpp`: Windows window/event/paint backend.
- `app/browser_x11.cpp`: Linux X11 backend.
- `app/cui_browser_ui.cpp`, `.h`: browser interface UI and CUI integration.
- `app/remote_instance.cpp`: browser-host implementation of public API through IPC.
- `app/tab_main.cpp`: engine tab process command loop and frame publishing.
- `app/tab_ipc.h`: wire IDs, framing and binary read/write helpers.
- `app/APP.md` does not exist; the older overview is `documentation/APP.md`, and this folder's detailed app guide is [APP_IPC.md](APP_IPC.md).

## Engine core

- `src/square_internal.h`: shared engine data model, core style/DOM/box/surface types and internal function declarations.
- `src/square_platform_internal.h`: instance state, caches, queues, threads and platform cross-file declarations.
- `src/square_platform.cpp`: instance lifecycle, navigation, resource orchestration, refresh and page event loop.
- `src/square_platform_api.cpp`: exported C API implementation and input/hit-testing/selection.
- `src/viewport.h`, `src/viewport.cpp`: browser/layout viewport model: device rect, HiDPI scale, page zoom, viewport-meta parsing (`ViewportDescription`) and derived layout CSS dimensions (`Viewport`).
- `src/zoom_viewport.h`, `src/zoom_viewport.cpp`: pinch/visual viewport model: uniform scale + translation, zoom about a center, clamping to the unscaled viewport, pan with leftover-delta reporting, and the visual rect in CSS pixels (`ZoomViewport`).
- `src/square_platform_dom.cpp`: DOM native mutation and dynamic subresource hooks.
- `src/square_platform_js.cpp`: QuickJS initialization, module loading, native bindings, and JS prelude.
- `src/square_platform_js_events.cpp`: page event-loop JS pumps, timers, fetch delivery, and dynamic script/style completion.
- `src/EventStateManager.cpp`: hover/focus/cursor/event target helpers.

## Content, style, layout and paint

- `src/square_content.cpp`, `src/square_content_internal.h`: HTML parsing, serialization, entities and content helpers.
- `src/square_css_internal.h`: CSS model and parser declarations.
- `src/square_css.cpp`: stylesheet/at-rule/declaration parsing and media/scrollbar rules.
- `src/square_css_selectors.cpp`: selector matching.
- `src/square_css_values.cpp`: typed CSS value parsing.
- `src/square_style_internal.h`, `src/square_style.cpp`: style declarations and cascade/computed style/animation. Check the internal header for declarations/types.
- `src/square_layout_internal.h`: layout helpers and formatting algorithm declarations.
- `src/square_layout_common.cpp`: length resolution, intrinsic measurement, fonts and box helpers.
- `src/square_layout_inline.cpp`: flattening, line formation and inline fragments.
- `src/square_layout_block.cpp`: block flow, dispatch and document layout.
- `src/square_layout_flex.cpp`: flex item sizing and placement.
- `src/square_layout_grid.cpp`: tracks, placement, spans and subgrid handling.
- `src/square_layout_table.cpp`: table structures, sizing and cells.
- `src/square_layout_paint.cpp`: paint traversal, stack/clips/compositing/scrollbar.
- `src/square_gfx_internal.h`, `src/square_gfx.cpp`: rasterizer interfaces and software drawing primitives.

## Network, media and diagnostics

- `src/square_net.cpp`: URL, HTTP/TLS, cookies, compression, pools.
- `src/square_h2.h`, `src/hpack_huff.h`: HTTP/2 and HPACK support.
- `src/square_font.cpp`: font cache, resolution and shaping.
- `src/square_image.cpp`: image sniff/decode/cache integration.
- `src/square_svg.cpp`: SVG rasterization adapter.
- `src/debuggingtut1.txt`: worked native crash-debugging example for Flame.
- `src/flame/*`: Square's Flame JIT implementation and QuickJS bridge; see below.

## Built-in assets

- `src/assets/browser_settings.html`, `browser_settings_html.h`: settings page source and embedded representation.
- `src/assets/ERR_CONNECTION_TIMED_OUT.html`, `err_connection_timed_out_html.h`: timeout page source and embedded representation.
- `src/assets/err_connection_timed_out.png`, `err_connection_timed_out_png.h`: image asset and generated embedded bytes.

When editing an HTML/PNG asset, verify whether the corresponding generated header must be regenerated; platform code may include the header rather than reading the loose asset at runtime.

## Flame JIT files

- `src/flame/flame.h`, `flame_all.h`: public/aggregate Flame interfaces.
- `flame_internal.h`, `flame_bridge.h`: internal data and QuickJS bridge contracts.
- `flame_baseline.c`: baseline compilation/execution support.
- `flame_ic.c`: inline cache machinery.
- `flame_rt.c`: runtime/JIT execution support.
- `flame_emitter.h`, `emitter_x64.c`, `emitter_arm64.c`: architecture-specific code emission.
- `flame_debug.c`: debug support.
- `flame_profiler.c`: profiling support.

Flame is C code compiled into the QuickJS integration path; architecture support and ARM64 verification are called out as incomplete in README. `src/flame` is project code, not the vendored QuickJS tree, but most engine contributors should only touch it for JIT work.

## Change recipes

| Change | Start here | Also inspect |
|---|---|---|
| Add CSS property | `square_internal.h`, `square_css_values.cpp`, `square_style.cpp` | layout or paint consumer, CSS guide |
| Add selector/pseudo | `square_css.cpp`, `square_css_selectors.cpp` | style pseudo collection |
| Fix wrapping/geometry | `square_layout_inline.cpp` or block | common sizing, font metrics, paint fragments |
| Add JS DOM method | `square_platform_js.cpp` | `square_platform_dom.cpp`, event loop dirty handling |
| Add resource type | `square_platform.cpp` | `square_net.cpp`, cache/decode module, JS hook if dynamic |
| Add public operation | `include/square.h`, `square_platform_api.cpp` | IPC files for browser host |
| Change viewport meta/page zoom/HiDPI | `src/viewport.h/.cpp`, `square_platform_api.cpp` | `apply_document_viewport_meta`, `square_platform.cpp` |
| Change pinch/visual viewport | `src/zoom_viewport.h/.cpp` | `square_platform_api.cpp`, `square_platform.cpp` recomposite |
| Change browser tab/UI | `app/*` | IPC/API, relevant OS backend |
| Change pixels/blending | `square_layout_paint.cpp`, `square_gfx.cpp` | layout geometry and frame copy |
| Add translation unit | source file | all explicit source/link lists in build scripts |

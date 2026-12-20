# Square Engine Documentation

This folder is the working map for the Square browser engine. Read `ARCHITECTURE.md` first, then use the topic guides when changing a subsystem. The goal is to explain ownership, data flow, important constraints, and source entry points without requiring a source-tree tour for every task.

## Guide index

- [ARCHITECTURE.md](ARCHITECTURE.md) — layers, core data model, navigation lifecycle, threading, and change paths.
- [CSS.md](CSS.md) — stylesheet parsing, selector matching, cascade, computed values, custom properties, pseudo-elements, and animation.
- [LAYOUT.md](LAYOUT.md) — box-tree contract, sizing, block/inline/flex/grid/table, out-of-flow positioning, containers, and repaint dependencies.
- [RENDERING.md](RENDERING.md) — paint order, clipping, compositing, rasterization, pixels, and output.
- [HTML_DOM.md](HTML_DOM.md) — parser, node model, mutation bindings, and resource discovery.
- [JAVASCRIPT.md](JAVASCRIPT.md) — QuickJS integration, DOM/Web APIs, event loop, timers, fetch, scripts, and observers.
- [NETWORKING.md](NETWORKING.md) — URL handling, HTTP/TLS, HTTP/2, cookies, compression, caches, and asynchronous resources.
- [FONTS_IMAGES.md](FONTS_IMAGES.md) — font resolution/shaping, image decoding/cache, SVG, and intrinsic dimensions.
- [PUBLIC_API.md](PUBLIC_API.md) — embedder API, state transitions, rendering buffers, input, and headless tool.
- [APP_IPC.md](APP_IPC.md) — browser host, per-tab process model, IPC framing, and platform window backends.
- [BUILD.md](BUILD.md) — dependencies, build scripts, outputs, discrepancies, and troubleshooting.
- [SOURCE_MAP.md](SOURCE_MAP.md) — source-by-source index and practical change recipes.

## Reading order by task

- Understand a page load: Architecture → HTML/DOM → Networking → JavaScript.
- Change a CSS property: CSS → Layout or Rendering depending on the property.
- Add a layout feature: Layout → CSS → Rendering.
- Change browser chrome or tabs: App/IPC → Public API.
- Build or diagnose CI: Build → Source map.

## Scope and accuracy

Square is a from-scratch C++17 engine with QuickJS and vendored components. It is not a full standards-complete browser. Support statements here describe the current code paths and the repository README; edge behavior can differ from a major browser. `thirdparty/` is intentionally not documented internally beyond dependency roles.

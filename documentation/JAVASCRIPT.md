# JavaScript Runtime and Web APIs

## Runtime ownership

QuickJS is created per page in `square_platform.cpp`/`square_platform_js.cpp`. The page thread is the JS thread. Bindings and the large JS prelude provide DOM wrappers, events, forms, history/location, fetch-related APIs, timers, observers, and compatibility shims. This is a pragmatic subset, not a claim of full browser compatibility.

## Script flow

The loader installs bindings and prelude, then evaluates classic/module script elements in document order. External script fetches resolve against the document base. The code checks response status/content and skips selected known loader scripts. `document.currentScript` is exposed while evaluating a script. After parser-discovered scripts, DOMContentLoaded is dispatched. Window `load` is delayed until the page loop considers subresources settled.

Dynamic script/style insertion is observed by platform pumps. The page loop handles dynamic resource queues and JS jobs so completions/callbacks return on the page thread. Promise rejections are also pumped and surfaced through logging/events.

## Event loop

The instance loop in `square_platform.cpp` serializes work under `doc_mtx`, then processes fetch callbacks/rejections, dynamic styles/scripts, timers, QuickJS jobs, animation frames, queued clicks, visual observer updates, and window load. Dirty DOM/style state calls `refresh_page`; animation/transition work periodically re-evaluates styles and repaints. The loop sleeps briefly while active and longer while idle.

This is not a standards browser task scheduler. Timing and ordering should be validated against code when adding async APIs. Network workers should publish completion data; JS callbacks must execute through the page-thread pump.

## Bindings and mutations

- `square_platform_js.cpp`: QuickJS lifecycle, global bindings, native callbacks, JS prelude/polyfills, script/module evaluation and event-loop helpers.
- `square_platform_dom.cpp`: DOM operations and hooks for dynamically inserted resource-bearing elements/attributes.
- `square_platform_api.cpp`: host-facing native input and public API helpers that can invoke page behavior.

A DOM mutation must preserve node ownership, mark the right state dirty, and arrange another page-loop pass. Avoid calling QuickJS from a fetch/decode worker.

## Exposed surface and known shims

Viewport globals are live: `innerWidth`, `innerHeight`, `outerWidth`, `outerHeight`, `devicePixelRatio`, `screen.width/height/availWidth/availHeight/orientation` and `visualViewport` (`SQVisualViewport`, an `EventTarget` with live getters `width`, `height`, `offsetLeft`, `offsetTop`, `pageLeft`, `pageTop`, `scale`, `devicePixelRatio`). The page loop pump (`pump_raf`) snapshots the engine viewport state, updates `__sq_vw/vh`, `__sq_dpr`, `__sq_vv_*` and `__sq_scroll_y`, and dispatches `resize`/`scroll` on `window` and `visualViewport` only when the corresponding value changed; layout, DPR and visual-viewport changes also refresh observers and media queries.

The prelude implements common DOM/event/focus/forms/scroll/history behavior and shims for APIs used by pages. `ResizeObserver` and `IntersectionObserver` are present as JS classes driven by native/page visual updates. Some API objects are intentionally no-op or simplified. Examples visible in the prelude include simplified `requestIdleCallback`, animation behavior, `AbortController`/signals, XHR, and popup handling. Inspect the specific binding before assuming cancellation, streaming, security origins, or full event semantics.

## Dialog, popover and fullscreen subset

Elements expose an `open` attribute property. Dialog elements support `show()`, `showModal()`, and `close(value)`. Popover-marked elements (`popover` attribute) support `showPopover()`, `hidePopover()`, and `togglePopover(force)`; a button with `popovertarget` toggles its target. The UA stylesheet hides closed popovers and positions open popovers in the viewport. `requestFullscreen()`/`document.exitFullscreen()` update `document.fullscreenElement`, apply viewport-sized fixed styling, and dispatch `fullscreenchange`.

This is a renderer-level subset: there is no native OS fullscreen transition, modal backdrop/top-layer stacking model, full light-dismiss/focus trap, popover placement algorithm, or complete cancel/ toggle event ordering. Dialog/popover visibility and basic scripted toggling work through normal attribute restyles.

## Debugging

For script failures, distinguish transport/rejection, syntax/evaluation, missing binding, and dirty-refresh issues. Check the `square_platform_js.cpp` pump and native binding registration. `SQRL_NO_JS` disables normal JS work for diagnostic comparison; it is useful for isolating layout/network behavior, not a production feature toggle.

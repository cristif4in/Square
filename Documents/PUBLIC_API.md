# Public C API

## ABI and lifecycle

`include/square.h` is the public C ABI. `square_instance` is opaque; create with `square_create()` and release with `square_destroy()`. The library is C++ internally, but declarations are wrapped in `extern "C"`. On Windows export/import behavior is controlled by `SQUARE_BUILD_DLL`; browser host builds define `SQUARE_REMOTE_BROWSER` because their symbols are implemented by the IPC shim.

One instance represents one page/document. Set viewport, callbacks/settings/user-agent as needed, then call `square_load_url` or `square_load_html`. Navigation is asynchronous. Poll `square_get_state` or wait for a state; retrieve title/final URL/page size/debug stats as needed. Stop/destroy to cancel and join lifecycle work.

## State and callbacks

States are `IDLE`, `CONNECTING`, `DOCUMENT`, `STYLES`, `ASSETS`, `SCRIPT`, `READY`, and `ERROR`. State and logging callbacks report progress/diagnostics. READY is a settled-page heuristic; rendering and page activity continue afterward. Debug stats are meaningful only when `SQUARE_DEBUG` is enabled (per header comment).

## Rendering and input

`square_render_bgra` copies the newest top-down BGRA frame into a caller buffer using caller stride and destination height. `square_save_png` saves viewport or full-page output. `square_set_scroll` updates scroll and repaints. Mouse, click, key, focus traversal, cursor query, and scrollbar APIs route input to engine state. Coordinates are CSS pixels relative to the viewport. Returned click result indicates navigation; key/click results may reflect default prevention or focused dispatch as documented in the header.

Thread safety is function-specific; rendering is documented as callable from any thread, and navigation is asynchronous. Do not retain returned internal string pointers indefinitely across navigation unless the API contract says they are copied.

## Headless executable

`tools/headless_main.cpp` uses only the public API. Usage:

```text
square_engine <url> [out.png] [vw] [vh] [wait_ms]
```

Defaults are `page.png`, 1364×640, and 15000 ms. It logs state changes, waits for READY/ERROR/timeout, pauses briefly, saves the viewport PNG, prints title/final URL, and destroys the instance. The build scripts in this checkout are inconsistent about compiling this tool; see [BUILD.md](BUILD.md).

## Adding an API

Add the declaration and ABI comments in `include/square.h`; implement locally in `square_platform_api.cpp`. If the browser-host process must use it, add an IPC command/result in `app/tab_ipc.h`, handler in `app/tab_main.cpp`, forwarding wrapper in `app/remote_instance.cpp`, and host call site. Preserve payload widths and synchronous sequence/result conventions.

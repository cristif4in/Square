# Browser Application and Tab IPC

## Process model

`app/browser_main.cpp` starts the browser host. Platform-specific window/input/presentation lives in `browser_win32.cpp` and `browser_x11.cpp`; browser interface is built by `cui_browser_ui.cpp/.h` using vendored CUI. The host owns tabs and launches one `square_tab_process` per tab. Each tab process creates one real engine instance and runs `tab_main.cpp`.

`app/remote_instance.cpp` implements the public `square_*` surface for the host. Calls are serialized into IPC messages; the engine process performs them and returns results/frames. This boundary isolates page execution from browser interface and means a host-side feature generally needs a protocol counterpart.

## Protocol

`app/tab_ipc.h` defines message/command IDs, payload helpers and framing. Payloads are compact binary values (fixed-width integers/floats and length-prefixed strings/bytes). Commands include viewport, navigate/load HTML, stop, scroll, mouse/key/focus, cursor/scrollbar queries, PNG save, UA/settings, active state and shutdown. Some interactions use sequence IDs and synchronous `RESULT` messages; frames are asynchronous `MSG_FRAME` messages with dimensions, stride and BGRA bytes. Read the enum and helpers before editing either end.

Viewport/zoom extensions: `CMD_SET_HIDPI` (f32 scale), `CMD_SET_PAGE_ZOOM` (f32 zoom), `CMD_PINCH_ZOOM` (f32 zoom, f32 center_x, f32 center_y), `CMD_PINCH_ZOOM_BY` (f32 magnification, f32 cx, f32 cy), `CMD_PINCH_RESET`, and synchronous `CMD_PINCH_PAN` (seq, f32 dx, f32 dy; reply is `MSG_RESULT` seq, i32 0, f32 remaining_x, f32 remaining_y). `MSG_META` keeps its original fields and appends layout viewport width/height (i32), HiDPI scale, page zoom, device pixel ratio and the visual viewport fields (f32 offset_left, offset_top, width, height, page_left, page_top, scale, device_pixel_ratio); receivers treat these trailing fields as optional. The host shim caches them so viewport/visual-viewport getters return the latest engine values without a round trip.

The tab main loop separates commands that need immediate synchronous replies from queued commands and emits a new frame when its version changes. Only active tabs need continuous frame transmission. Pipe stdin/stdout are protocol channels; diagnostics belong on stderr to avoid corrupting framing.

## Change checklist

For a new cross-process API operation, update the protocol enum and payload shape, add host wrapper/serialization, add tab decode/dispatch, implement engine API, and keep both sides’ command IDs/order consistent. For a host-only interface change, stay in `app/` and use existing remote operations. For rendering changes, distinguish browser interface CUI drawing from engine page rendering.

## Platform backends

Linux uses X11 (`browser_x11.cpp`); Windows uses Win32 (`browser_win32.cpp`). The window backends translate OS events into CUI/host behavior and page API calls. The engine itself also has platform networking branches. Do not put Win32/X11 types into portable public ABI headers.

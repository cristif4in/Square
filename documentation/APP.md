# Square Browser Host Application (`square.exe`)

This document describes the browser shell that lives under `app/`: the host process, the per-tab engine process, the CUI toolbar, the Win32 and X11 window layers, the remote C-API shim, and the built-in pages. It covers only the host/remote layer; engine internals, build scripts, and rendering internals are documented elsewhere.

## 1. Process architecture

The browser is deliberately split in two process kinds:

- **`square` / `square.exe`** — the browser host. It owns windows, the CUI toolbar, tab management, history, input, and the log file. It is compiled with `#define SQUARE_REMOTE_BROWSER 1` (see `include/square.h`) and **does not link `libsquare.so` / `square.dll`**. Every `square_*` symbol it calls resolves to the local implementation in `app/remote_instance.cpp`.
- **`square_tab_process` / `square_tab_process.exe`** — one child process per tab. It links the real engine (`-lsquare` / `square.lib`), creates exactly one real `square_instance` via `square_create()`, and speaks the framed pipe protocol from `app/tab_ipc.h` with the host. It also includes the internal header `../src/square_platform_internal.h` to read `sqrl::square_frame_version(inst)`.

```text
+--------------------------------- square.exe (host) ---------------------------------+
| browser_main.cpp : main(), logging, CLI, headless fallback                          |
|   run_win32() / run_x11() : window, event loop, tabs, history                       |
|   cui_browser_ui.cpp : CUI toolbar (tabs, back/reload, address, settings)           |
|   remote_instance.cpp : square_* C API shim  (SQUARE_REMOTE_BROWSER)                |
|       g_insts[] -> one remote square_instance per tab                               |
+------+------------------------------+-------------------------------+---------------+
       | stdin pipe (host -> tab)     | stdout pipe (tab -> host)     | stderr inherited
       | Cmd frames                   | Msg frames                    | engine/tab logs
       v                              ^                               v
+------------------------------ square_tab_process (one per tab) ---------------------+
| tab_main.cpp                                                                        |
|   reader thread  : stdin frames -> queue                                            |
|   main loop      : Cmd dispatch, CMD_ACTIVE gate, frame diffs, MSG_FRAME             |
|   poller thread  : every 100 ms -> MSG_META / MSG_SETTING / MSG_STATS (debug)       |
|   sync worker    : blocking input calls -> MSG_RESULT                               |
|   one real square_instance (libsquare) + square_frame_version()                     |
+-------------------------------------------------------------------------------------+
```

Per-tab isolation gives crash containment, best-effort OS sandboxing at spawn, and a host that stays responsive because the engine lives behind pipes. The host has no direct access to engine memory; all state (frame, title, URL, scroll, settings, state, telemetry) is a mirror updated by the reader thread in `remote_instance.cpp`.

### 1.1 Remote C API shim (`app/remote_instance.cpp`)

Each host-side `struct square_instance` holds: child handles (`wfd`, `rfd`, `proc`/`job` or `pid`), a `reader` thread, atomics (`dead`, `destroying`, `active`, `cursor_cached`, `scrollbar_hit_cached`), synchronized state under `mtx` (`vw`,`vh`, `ua`, `settings`, callbacks, `state`, `title`, `url`, `page_w/page_h/scroll/threads`, `frame` bytes + `frame_w/frame_h`, `stats` `Telemetry`, process-sampling baselines), and sync-request state (`write_mtx`, `sync_mtx`, `call_mtx`, `sync_cv`, `next_seq`, `pending_seq`, `has_result`, `result_val`). All instances are tracked in `g_reg_mtx` / `g_insts` for `square_telemetry_tick()` and active-tab switching.

All public functions from `include/square.h` are implemented:

- Lifecycle: `square_create` allocates and calls `spawn_tab` (failure is recoverable; `dead` stays true); `square_destroy` removes from registry, sends `CMD_SHUTDOWN`, closes the host write end, waits up to 2 s for exit then kills, joins the reader, closes handles.
- State getters (`square_get_state`, `square_get_title`, `square_get_url`, `square_get_scroll`, `square_get_page_size`, `square_get_viewport`, `square_get_setting`, `square_get_debug_stats`, `square_get_thread_count`, `square_wait_state`) read the local mirror only. `square_wait_state` polls every 10 ms. `square_get_*` string getters return `thread_local std::string` buffers. A dead tab reports `SQ_STATE_ERROR`.
- State setters (`square_set_viewport`, `square_set_user_agent`, `square_set_setting`) update the host mirror and, if alive, forward asynchronously (`CMD_VIEWPORT`, `CMD_SET_UA`, `CMD_SET_SETTING`). They are replayed on respawn.
- Navigation: `square_load_url` / `square_load_html` call `ensure_alive` first (crash recovery), then send `CMD_LOAD_URL` / `CMD_LOAD_HTML`. `square_stop` sends `CMD_STOP`.
- Input: `square_send_mouse_move`, `square_send_mouse_down`, `square_send_mouse_leave`, `square_set_scroll` are fire-and-forget. `square_send_click`, `square_send_key`, `square_focus_next` are synchronous `call_sync` round trips with a 10 s timeout; `square_save_png` uses 120 s. `square_cursor_at`, `square_scrollbar_hit`, and `square_scrollbar_drag` are non-blocking cached queries (see §3).
- `square_render_bgra` copies rows from the mirrored `MSG_FRAME` buffer into the destination (`dst_h_px`, `dst_stride_bytes` are honored; rows clipped). If the instance is not marked active it calls `remote_note_render`, which sends `CMD_ACTIVE 0` to every other registered tab and `CMD_ACTIVE 1` to itself. Returns 0 if no frame has arrived yet.

## 2. Build outputs (brief)

- Linux (`build.sh`): `build/libsquare.so`, `build/square_engine`, `build/square_tab_process`, `build/square` (links X11 + CUI objects).
- Windows (`build.bat mingw|msvc`): `build\square.dll`, `build\square_engine.exe`, `build\square_tab_process.exe`, `build\square.exe` (links `user32`, `gdi32`, `shell32` and compiled CUI objects; no import library for `square.dll`).
- Tab executable lookup: `tab_exe_path()` honors `SQUARE_TAB_EXE`; otherwise `square_tab_process.exe` next to the host executable on Windows, `/proc/self/exe` dir + `square_tab_process` on Linux, fallback `./square_tab_process`.

## 3. IPC protocol (`app/tab_ipc.h`)

Framing on the child's stdin (host -> tab) and stdout (tab -> host):

```
[u32 type][u32 payload_len][payload]        all integers little-endian
```

Payload primitives: `i32`/`u32`/`f32` 4 bytes, `u64`/`f64` 8 bytes, `str` = `[u32 len][bytes, no NUL]`. Helpers: `put_u32/i32/u64/i64/f64/f32/str`, `frame_header(type,len)`, `PayloadReader::{u32,i32,u64,i64,f32,f64,str,bytes,remaining}`. Both reader loops reject payloads larger than `256 MiB` (`256u * 1024 * 1024`). On Windows the tab sets `_O_BINARY` on stdin/stdout; on POSIX both sides ignore `SIGPIPE`.

### 3.1 Cmd types (host -> tab)

| Cmd | Value | Payload | Notes |
|---|---:|---|---|
| `CMD_VIEWPORT` | 1 | `i32 w, i32 h` | accepted only if `1..16384`; reallocates frame buffer |
| `CMD_LOAD_URL` | 2 | `str url` | `square_load_url` |
| `CMD_LOAD_HTML` | 3 | `str base, str html` | host sends base first; tab calls `square_load_html(inst, html, base)` |
| `CMD_STOP` | 4 | empty | `square_stop` |
| `CMD_SCROLL` | 5 | `i32 y` | `square_set_scroll` |
| `CMD_MOUSE_MOVE` | 6 | `f32 x, f32 y` | updates `last_pointer_cmd` |
| `CMD_MOUSE_DOWN` | 7 | `f32 x, f32 y, i32 button` | low-latency pointer down for scrollbar drags |
| `CMD_MOUSE_LEAVE` | 8 | empty | updates `last_pointer_cmd` |
| `CMD_CLICK` | 9 | `u32 seq, f32 x, f32 y, i32 button` | sync -> `MSG_RESULT` |
| `CMD_KEY` | 10 | `u32 seq, i32 vk, i32 down, i32 mods` | sync |
| `CMD_FOCUS_NEXT` | 11 | `u32 seq, i32 reverse` | sync |
| `CMD_CURSOR_AT` | 12 | `u32 seq, f32 x, f32 y` | host sends async with dummy seq |
| `CMD_SCROLLBAR_HIT` | 13 | `u32 seq, i32 x` | host sends async with dummy seq |
| `CMD_SCROLLBAR_DRAG` | 14 | `u32 seq, i32 y` | host sends async with dummy seq |
| `CMD_SAVE_PNG` | 15 | `u32 seq, i32 full_page, str path` | sync |
| `CMD_SET_UA` | 16 | `str ua` | replay on respawn |
| `CMD_SET_SETTING` | 17 | `str key, str value` | replay on respawn |
| `CMD_ACTIVE` | 18 | `i32 active` | only active tab renders/sends frames (default `active = true`) |
| `CMD_SHUTDOWN` | 19 | empty | clean exit |

### 3.2 Msg types (tab -> host)

| Msg | Value | Payload |
|---|---:|---|
| `MSG_FRAME` | 1 | `i32 w, i32 h, i32 stride, BGRA bytes (stride*h)`; `stride == w*4` in tab |
| `MSG_META` | 2 | `i32 state, i32 page_w, i32 page_h, i32 scroll, i32 thread_count, str title, str url` |
| `MSG_STATE` | 3 | `i32 state, f32 progress, str info` (from engine state callback) |
| `MSG_SETTING` | 4 | `str key, str value` (poller reports `ui.scale` changes) |
| `MSG_RESULT` | 5 | `u32 seq, i32 value` |
| `MSG_LOG` | 6 | `i32 level, str message` (engine log forwarding) |
| `MSG_STATS` | 7 | 11×`u64` (`nav_gen, frames_painted, frame_time_us, frame_time_max_us, layout_time_us, paint_time_us, js_time_us, html_parse_us, css_parse_us, html_bytes_parsed, css_bytes_parsed`), 2×`i32` (`dom_nodes, dom_elements`), 7×`u64` (`doc_loaded_us, parsed_us, styles_us, first_paint_us, dcl_us, load_us, ready_us`) |

Host reader validates `MSG_FRAME` (`1<=w,h<=16384`, `stride>=w*4`, full `stride*h` available) and stores the whole frame (including any padding rows/bytes). `MSG_STATS` updates `Telemetry`; the first stats message sets delta baselines (`base_*`) and `worst_frame_us`; later ones update `worst_frame_us = max(...)`. `square_telemetry_tick()` resets baselines and `worst_frame_us` after each 10 s report.

### 3.3 Synchronous request/response sequencing

`call_sync(inst, type, rest, timeout_ms)` in `remote_instance.cpp`:

1. Returns 0 immediately if `dead`.
2. Takes `call_mtx` for the entire round trip (serializes sync calls per tab).
3. Under `sync_mtx`: allocates `seq = next_seq++`, skipping 0 on wrap; sets `pending_seq = seq`, `has_result = false`.
4. Prepends `put_u32(seq)` and calls `send_cmd` (`write_mtx` serializes whole-frame writes).
5. Waits on `sync_cv` until `has_result` or `dead`, up to `timeout_ms`. Returns `result_val` if `has_result`, else 0; clears `pending_seq`/`has_result`.

Reader handling of `MSG_RESULT`: seqs `kSeqCursor` (`0xFFFFFFF0`), `kSeqScrollbarHit` (`0xFFFFFFF1`), `kSeqScrollbarDrag` (`0xFFFFFFF2`) update the async caches (cursor clears `cursor_query_pending`; scrollbar drag result is ignored because scroll arrives via `MSG_META`). Any other seq matching `pending_seq` sets `result_val`/`has_result` and notifies `sync_cv`; non-matching late results are dropped.

`mark_dead` also sets `has_result = true`, `result_val = 0`, and notifies `sync_cv`, so a waiting caller unblocks with 0.

### 3.4 Asynchronous query caching

- `square_cursor_at`: single-flight query, throttled to a new position or ≥200 ms refresh. While `cursor_query_pending`, no new request is sent; returns the last `cursor_cached`.
- `square_scrollbar_hit`: sends `CMD_SCROLLBAR_HIT` with `kSeqScrollbarHit` and immediately returns `scrollbar_hit_cached` (one call behind; never blocks the UI thread on a wedged tab).
- `square_scrollbar_drag`: sends `CMD_SCROLLBAR_DRAG` with `kSeqScrollbarDrag` and immediately returns `square_get_scroll()`.

### 3.5 Threading and locking

**Host side** (`remote_instance.cpp`):
- One `reader` thread per instance owns all reads from `rfd`. It never holds `mtx` while invoking callbacks (`state_fn`, `log_fn`).
- `write_mtx` serializes frame writes via `send_cmd`, which re-checks `dead` under the lock.
- `sync_mtx`/`sync_cv` guard result handoff; `call_mtx` serializes round trips.
- `mtx` guards all mirrored fields; getters copy into `thread_local` strings before unlocking.
- `g_reg_mtx` guards `g_insts`; `cursor_query_mtx` guards the cursor throttle.
- For `square_get_setting(nullptr, key)` the shim returns `""` (null instance), not a global map.

**Tab side** (`tab_main.cpp`):
- `g_write_mtx` serializes all `send_msg` writes to stdout (used by main loop, poller, sync worker, and engine log/state callbacks).
- `reader` thread reads stdin frames and pushes `Item{type,payload}` into `queue` under `q_mtx`, notifying `q_cv`. It stops on EOF, read failure, or oversized frame, setting `eof`.
- Main loop swaps the queue every iteration; commands arrive in FIFO order.
- `sync_queue`/`sync_mtx`/`sync_cv` feed the **sync worker**, so blocking engine input calls (`CMD_CLICK`, `CMD_KEY`, `CMD_FOCUS_NEXT`, `CMD_CURSOR_AT`, `CMD_SCROLLBAR_HIT`, `CMD_SCROLLBAR_DRAG`, `CMD_SAVE_PNG`) never stall command dispatch or frame diffs.
- `poller` thread samples non-blocking getters every 100 ms and sends `MSG_META` on change, `MSG_SETTING` for `ui.scale`, and `MSG_STATS` every 10 iterations when `SQUARE_DEBUG`/`--debug` is enabled.

### 3.6 Frame transfer semantics

- Only when `active` is true does the main loop check `square_frame_version(inst)`; if it differs from `last_frame_version` it calls `square_render_bgra(inst, frame_buf.data(), vw*4, vh)`. BGRA top-down, stride `vw*4`.
- Because a paint can overlap the copy, after copying it re-reads `square_frame_version`; if changed, it re-renders until the copied pixels correspond to one stable revision (loop terminates when version stabilizes). Then it sends `MSG_FRAME` (`w,h,stride` + full buffer) and records the version. `CMD_VIEWPORT` resets `last_frame_version = UINT64_MAX` so the next active iteration sends a fresh frame.
- Host stores the frame under `mtx`; `square_render_bgra` copies it to the CUI buffer below the toolbar. Only the active tab is told `CMD_ACTIVE 1`; hidden tabs keep running (JS/timers/loads) and polling metadata but send no frames until reactivated, at which point the changed version triggers a fresh frame.
- Pointer activity (`CMD_MOUSE_MOVE`/`CMD_MOUSE_LEAVE` or `CMD_MOUSE_DOWN` path) shortens the main-loop wait from 16 ms to 2 ms for 150 ms so `:hover` repaints are forwarded quickly.

### 3.7 EOF, child death, and crash recovery

- If the reader fails (EOF, short read, oversized length), or a `send_cmd` write fails, `mark_dead(inst, "tab process crashed")` runs.
- `mark_dead` is idempotent (`dead.exchange(true)`): sets `state = SQ_STATE_ERROR`, `title = "Tab crashed"` (unless `destroying`), wakes a pending sync call with 0, logs `tab (N) process died; reload to recover. (<why>)` through `host_log` (registered `log_fn` at level 2 or stderr `[tab_process] ...`), and fires `state_fn(SQ_STATE_ERROR, 0.0f, why)` unless destroying.
- Recovery: `ensure_alive` is called by `square_load_url`, `square_load_html`, and `square_save_png`. If dead and not destroying, `spawn_tab` joins/detaches the old reader thread, closes old handles, creates fresh pipes and process, resets telemetry baselines, starts a new reader, then replays `CMD_VIEWPORT`, `CMD_SET_UA` (if non-empty), every stored setting, and `CMD_ACTIVE`. The subsequent load command completes recovery. If spawn fails, `host_log` prints `failed to spawn tab process: <path>` and the load silently no-ops until the next attempt.
- Crash while `destroying` suppresses logs and callbacks.

### 3.8 Spawn handshake and sandboxing

There is **no explicit hello/ack handshake**. The host starts the child, starts `reader_loop`, and immediately streams replay commands; the child constructs its engine, starts its threads, then consumes queued commands in FIFO order. Because pipe writes are ordered, replay arrives before any load the API sends afterward.

- **Windows**: `CreateProcessA` with command line `"<exe>" [--debug]`, `STARTF_USESTDHANDLES` (stdin = child end of host->tab pipe, stdout = child end of tab->host pipe, stderr = host `STD_ERROR_HANDLE`), inheritable only for those two child pipe ends. `CreateJobObjectA` + `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` assigned to the child (no memory cap; comment notes caps wedged loads with the 64 MB-stack page thread and TLS).
- **POSIX (Linux)**: `fork` + `execl(exe, exe, ["--debug"], nullptr)`; child `dup2`s pipes to stdin/stdout, closes fds 3..1024, applies `prctl(PR_SET_NO_NEW_PRIVS, 1)` and lowers `RLIMIT_NOFILE` to 256 if higher; stderr inherited; `_exit(127)` if exec fails.
- Debug propagation: host `--debug` sets `SQUARE_DEBUG=1` in its environment (inherited) and appends `--debug` to the child command line; `tabipc::sq_debug_enabled()` caches `getenv("SQUARE_DEBUG")` (non-empty and not `"0"`).

## 4. Tab process (`app/tab_main.cpp`)

- **Arguments**: only `--debug` is parsed; it sets `SQUARE_DEBUG=1` before anything else. Any other args ignored.
- **Startup**: binary stdin/stdout on Windows or `SIGPIPE` ignored; `square_create()`; registers `state_cb` (sends `MSG_STATE` with `state, f32 progress, str info`) and `log_cb_fwd` (sends `MSG_LOG` with `i32 level, str msg`; engine logs are forwarded because stderr alone bypasses the host log file). Initial viewport 1280×800; `frame_buf` of `vw*vh*4`.
- **Main loop cadence**: waits on `q_cv` for up to 16 ms (2 ms while pointer activity is <150 ms old), drains the whole command queue, dispatches commands, then if `active` checks frame version and sends `MSG_FRAME`. It breaks on `eof` or `CMD_SHUTDOWN`.
- **Poll loop** (thread, every 100 ms): `square_get_state`, `square_get_title`, `square_get_url`, `square_get_page_size`, `square_get_scroll`, `square_get_thread_count`; if any differs from the cached last value, increments `tick_meta` and sends `MSG_META`. Also reads `square_get_setting(inst, "ui.scale")`; on change sends `MSG_SETTING("ui.scale", value)`. With debug enabled, every 10th tick it calls `square_get_debug_stats` and sends `MSG_STATS`.
- **Debug trace**: when debug is enabled, every 313 main-loop iterations (~5 s at 16 ms) it prints `[tab_process] tick iters=... items=... meta=... frames=... active=... last_drain=... state=... title=... url=...` to stderr; also `[tab_process] starting`, `engine created, entering command loop`.
- **Environment**: only `SQUARE_DEBUG` is set/consumed locally; all other `SQRL_*` variables (renderer, color scheme, thread counts, cache directories, debug switches, etc.) are simply inherited from the host environment.
- **Command parsing limits**: `CMD_VIEWPORT` rejects dimensions outside `1..16384`; malformed sync payloads produce no `MSG_RESULT` (the host times out). `CMD_ACTIVE` sets `active = iv != 0`.
- **Shutdown order**: sets `poll_stop`, `stop_sync`, notifies `sync_cv`, calls `square_destroy(inst)`, then joins poller, sync worker, and reader. Note the destroy happens before the poller/sync threads are joined (see §12).

## 5. Browser main (`app/browser_main.cpp`)

- `log_init()` (first statement of `main`): redirects stdout/stderr through a pipe (`CreatePipe`/`_dup2` on Windows, `pipe`/`dup2` on POSIX) to a `log_reader` thread that splits lines up to 65,536 chars, prepends `[YYYY-MM-DD HH:MM:SS.mmm] `, writes to `logs.txt` next to the executable (falls back to CWD `logs.txt`; binary overwrite per run; hard cap `kLogMaxBytes = 10 MiB`, logging stops with `g_log_full`), and mirrors each line to the original console (`g_con_out`, `CONOUT$` fallback). `log_shutdown()` flushes and closes stdout/stderr, joins the reader, closes the file/console.
- `log_cb` prints `[square] <msg>` to stderr and drops `SQ_LOG_DEBUG` unless global `g_debug` (`--debug`). Only the initial tab gets this callback registered (`square_set_log_callback(inst, log_cb, nullptr)`).
- `state_cb(void* win, ...)` exists but is **never registered**; it would have updated the Win32 window title on `SQ_STATE_READY`/`SQ_STATE_ERROR`. Window title updates in practice come from the per-tab polling in the platform files.
- `is_url(s)`: true when a `scheme://` appears at position 0 (colon rules for scheme chars; query-embedded `https://` does not count), or the string starts with `data:`, `about:`, or `browser:`. Local-file / hostname normalization for the startup URL: existing local file -> `file://` + absolute path; `localhost*`, `127.*`, `::1*` -> `http://`; anything else -> `https://`.
- `run_headless(inst, url, vw, vh, out, full_page)`: sets viewport, prints `Square headless: <url> -> <out> (<vw>x<vh>)`, `square_load_url`, `square_wait_state(SQ_STATE_READY, 45000)`, returns 2 on `SQ_STATE_ERROR`, sleeps 1500 ms, calls `square_save_png`; returns 0 with `Saved: ...` or 3 on failure.
- `main`: parses CLI, applies `--debug` via `_putenv`/`setenv`, normalizes URL, `square_create()`, registers `log_cb`, prints `Square Browser 1.0 — engine threads: %d` using `square_get_thread_count(inst)`. Runs `run_win32` on Windows unless headless; on Linux runs `run_x11` only when not headless and `DISPLAY` is set; otherwise runs headless. Finally `square_destroy(inst)`, `log_shutdown()`, returns the code.

## 6. CUI browser UI (`app/cui_browser_ui.{h,cpp}`)

`CUIBrowserUI` owns the CUI context (`cui_ctx* ui`, `cui_sw_renderer* sw`), an owned BGRA top-down buffer (`buffer`, `buffer_w/h`, `stride = w*4`), `ui_scale`, `address[2048]`, `addr_focused` (initially true), `caret`, tab mirror (`tab_titles`, `active_tab`, `any_loading`), `last_action`, `tab_switch_index`, `tab_close_index` (both `(size_t)-1` when unset), and `last_time`. `kToolbarHeight = 68.0f` logical points.

- **Init/teardown**: `cui_ui_init` creates the CUI software renderer with `cui_sw_set_incremental(sw, true)`, theme `CUI_THEME_DARK`, accent `CUI_ACCENT_BLUE`, then resizes. `cui_ui_shutdown` destroys CUI, renderer, and buffer. `cui_ui_resize` reallocates (zero-filled) and preserves the overlapping top-left region; calls `cui_set_viewport(ui, w, h, ui_scale)`. `cui_ui_set_scale` clamps scale to `[1.0, 5.0]` and updates the CUI viewport immediately.
- **Frame**: `cui_ui_begin_frame` computes `dt = now - last_time` (default 1/60, clamped to `(0, 0.25]`) and calls `cui_begin_frame`. `cui_ui_toolbar(...)` builds the widgets and returns a `CUIToolbarAction`. `cui_ui_render` calls `cui_end_frame`, fetches draw data, and `cui_sw_render(..., CUI_SW_BGRA)` into the buffer (clears it, draws the toolbar; the page is drawn over the area below the toolbar afterwards).
- **Toolbar layout** (column, fill width, height `kToolbarHeight`, background token `CUI_TOKEN_BACKGROUND` ~ `#101820`, zero padding/gap):
  1. **Tab strip row** — height 30 px, `pad_left 8`, `pad_top 4`, `gap 4`, vertically centered. For each tab (id scoped with `cui_push_id_int(i)`): a small button (`CUI_SIZE_SM`) with `CUI_BUTTON_PRIMARY` + `selected` when active, `CUI_BUTTON_GHOST` otherwise; label is the tab title or `"New Tab"`, prefixed with `"⟳ "` while `any_loading && active`; clicking an inactive tab yields `CUI_ACTION_TAB_SWITCHED` and `tab_switch_index = i`. Next to it a small `CUI_ICON_X` icon button ("Close tab") setting `tab_close_index` and `CUI_ACTION_TAB_CLOSED`. After all tabs, a `+` ghost button ("New tab (Ctrl+T)") yielding `CUI_ACTION_NEW_TAB`.
  2. 3 px vertical gap.
  3. **Address row** — height 28 px, gap 4, centered, children: Back icon (`CUI_ICON_ARROW_LEFT`, `disabled = !can_back`, tooltip `"Back (Alt+Left)"` when enabled) -> `CUI_ACTION_BACK`; Reload icon (`CUI_ICON_REFRESH_CW`, tooltip `"Reload (Ctrl+R / F5)"`) -> `CUI_ACTION_RELOAD`; address search field (`cui_search_ex(ui, "address", cui.address, sizeof(cui.address), ...)`, placeholder `"Search or type a URL"`, magnifier `CUI_ICON_SEARCH`, `CUI_SIZE_MD`, fill width); gear settings icon (`CUI_ICON_SETTINGS`, tooltip `"Settings"`) -> `CUI_ACTION_SETTINGS`.
- **Action enum** (`CUIToolbarAction`): `CUI_ACTION_NONE`, `NAVIGATE`, `BACK`, `FORWARD`, `RELOAD`, `NEW_TAB`, `CLOSE_TAB`, `SETTINGS`, `TAB_SWITCHED`, `TAB_CLOSED`. Note: the toolbar never creates `FORWARD` (the `can_forward` argument is unused) and never creates `CLOSE_TAB` (tab closing uses `TAB_CLOSED`).
- **Address focus behavior**: `CUI_FOCUSED` sets `addr_focused = true`. While `addr_focused`, every toolbar build re-focuses CUI id `"address"`. `CUI_SUBMITTED` clears `addr_focused` and returns `CUI_ACTION_NAVIGATE`. `cui_ui_blur` focuses id 0.
- **Input mapping**: `cui_ui_input_mouse_move` divides pixel coords by `ui_scale`; button 2 -> right, 3 -> middle; `cui_ui_input_scroll` forwards unscaled (unused by platform loops). `cui_ui_input_cui_key` maps mods bits `1=shift -> CUI_MOD_SHIFT`, `2=ctrl -> CUI_MOD_CTRL`, `4=alt -> CUI_MOD_ALT`; `CUI_KEY_NONE` or out-of-range key reports a bare modifier change. `cui_ui_input_key` maps Win32/X11 virtual-key codes via `cui_key_from_vk` (letters, digits, OEM punctuation, F1–F12, navigation/editing keys, space, Enter, etc.); `is_modifier_vk` forwards Shift/Ctrl/Alt/Win keys as modifier-only events. `cui_ui_input_text` takes UTF-8.
- **Hit test**: `cui_ui_is_over_toolbar(cui, x, y)` ignores `x` and returns `y >= 0 && y < kToolbarHeight * ui_scale`; platforms use `toolbar_px() = round(kToolbarHeight * ui_scale)` as the page/toolbar boundary.

## 7. Host-side tab model and navigation logic

Both platform files define a `Tab` (instance, `title` default `"New Tab"`, `url`, `last_state`, `history`, `hpos`, `stale_url`; Win32 adds `pending_replace`).

- **Win32 history**: `push_history` de-dupes consecutive URLs, truncates forward entries, caps at 128 (erases oldest). `can_back`/`can_forward`; `tab_go(-1/+1)` records `stale_url = square_get_url(inst)`, moves `hpos`, updates address bar, loads history entry. `ui_navigate(url)` normalizes the URL, stores `stale_url`, pushes history, sets `pending_replace = true`, copies to address bar, clears `addr_focused`, calls `square_load_url`. In `render_frame`, when the engine URL changes to a non-empty URL different from `t.url` and `t.stale_url`: with `pending_replace` it replaces `history[hpos]` (redirects), else pushes a new entry; READY/ERROR refreshes `t.title` from `square_get_title` and clears `pending_replace`. Address bar is rewritten from `t.url` whenever the active tab is not being edited.
- **Win32 URL normalization** (`normalize_url`): trim whitespace; empty or `has_scheme` -> as-is; existing local file -> `file:///` + `_fullpath`; `looks_like_host` (no spaces, localhost/127./::1 or contains `.`) -> `http://` for loopback else `https://`; otherwise search `https://duckduckgo.com/?q=<url_encode>` (spaces become `+`). `has_scheme` accepts `scheme://` and prefixes `about:`, `browser:`, `data:`, `file:`, `mailto:`, `javascript:`, `blob:`.
- **Win32 tab ops**: `tab_new` creates an instance, activates it, focuses the address bar, and loads `"<html><body></body></html>"` with base `"about:blank"`. `tab_close(i)` pushes the closed URL (engine URL or `tab.url`, excluding empty/`about:blank`) onto `g_closed_urls` (max 20), calls `square_destroy(dead)` on a **detached thread**, erases the tab, and if none remain calls `DestroyWindow(g_hwnd)`; adjusts `g_active` otherwise and calls `tab_activate`. `tab_reopen` pops `g_closed_urls`, calls `tab_new()`, then `ui_navigate(url)`. `tab_reload` loads `t.url` (or normalized address if empty; first use seeds history).
- **X11 history**: simpler `Tab` with `push_history` (also truncates to `hpos+1`, cap 64), `can_back()`, and `go_back(inst)`; `stale_url` prevents stale metadata from overwriting the typed URL; `tab_close` on the last tab calls `exit(0)` immediately; no closed-tab stack/reopen; no reload history fixups (`CUI_ACTION_RELOAD` calls `square_load_url(cur, t.url)`).

## 8. Windowing: Win32 (`app/browser_win32.cpp`)

- **Window creation** (`run_win32`): pushes initial `Tab` with host's `inst`, stores `g_startup_url`; registers class `SquareBrowserWnd` (`CS_DBLCLKS`, arrow cursor, background brush `RGB(0x10,0x1a,0x24)`, `IDI_APPLICATION` icon); rect client `vw × (vh + kToolbarHeight)` adjusted via `AdjustWindowRect`; creates `WS_OVERLAPPEDWINDOW` titled `"Square Browser"`; `ShowWindow(SW_SHOW)`, `UpdateWindow`; standard `GetMessageW`/`TranslateMessage`/`DispatchMessageW` loop until `WM_QUIT`. Returns 3 if `CreateWindowW` fails.
- **`WM_CREATE`**: stores `g_hwnd`, stores `g_cur_inst()` in `GWLP_USERDATA`, creates font (`Segoe UI` 16), starts `kTimerTick = 1` at 90 ms, `SetFocus(hwnd)`, `cui_ui_init`, `ui_set_cui_clipboard`, sizes CUI to client rect, computes `g_vw = width`, `g_vh = max(50, height - toolbar_px())`, calls `ui_apply_scale`, then `ui_navigate(g_startup_url)`.
- **`WM_SIZE`**: sets `g_vw/g_vh` (min 50 height), sends `square_set_viewport(g_vw, g_vh)` to **all** tabs, `cui_ui_resize(w,h)`, `ui_ensure_dib(w,h)`, invalidates. `ui_ensure_dib` creates a top-down 32-bit `CreateDIBSection`.
- **Rendering (`WM_TIMER`, `render_frame`, `WM_PAINT`)**: Each 90 ms tick (and pointer settle timer) calls `render_frame()`: CUI begin frame, build tab title array, compute `any_loading` (any tab state not IDLE/READY/ERROR), `can_back`, `can_forward`, call `cui_ui_toolbar`, act on the returned action (`NAVIGATE` -> `ui_navigate_current`, `BACK`/`FORWARD` -> `tab_go(±1)`, `RELOAD` -> `tab_reload`, `NEW_TAB` -> `tab_new`, `TAB_CLOSED` -> `tab_close(tab_close_index)`, `TAB_SWITCHED` -> `tab_activate(tab_switch_index)`, `SETTINGS` -> `ui_navigate("browser:settings")`), poll every tab's state/URL/title and update history/address/title as described in §7, `cui_ui_render` (toolbar), then `square_render_bgra(g_cur_inst(), buffer + toolbar_px()*stride, stride, g_vh)`, and `square_telemetry_tick()`. The timer then calls `ui_apply_scale(hwnd)` and `update_pointer_cursor()` and invalidates. `WM_PAINT` `memcpy`s the whole `g_cui.buffer` into `g_dib_bits`, selects the DIB into a memory DC, `BitBlt`s it to the window, `EndPaint`. `WM_ERASEBKGND` returns 1.
- **CUI timer / pointer responsiveness**: `kTimerPointer = 2` (8 ms). `WM_MOUSEMOVE` calls `frame_on_pointer_move()`: updates cursor, repaints at most once per 8 ms, and arms the pointer timer; each pointer tick repaints and updates cursor, and kills itself once `GetTickCount64() - g_last_pointer_activity > 150`.
- **Mouse**: `WM_MOUSEMOVE` tracks leave with `TrackMouseEvent(TME_LEAVE)`; over toolbar (`cui_ui_is_over_toolbar`) it sends `square_send_mouse_leave` once if the pointer was in the page, then feeds CUI move; below toolbar it sets `g_pointer_in_page` and forwards `(x, y - toolbar_px())` via `square_send_mouse_move`, then repaints. `WM_MOUSELEAVE` clears page hover and leaves CUI. `WM_LBUTTONDOWN`: below toolbar clears `addr_focused`, blurs CUI, checks `square_scrollbar_hit(cur, x)`; if hit, `SetFocus(hwnd)`, `SetCapture(hwnd)`, `square_scrollbar_drag(cur, y - toolbar_px())` and returns (note: drags rely on `WM_MOUSEMOVE`? WM_MOUSEMOVE does not check capture or drag state; the captured window keeps receiving WM_MOUSEMOVE but only forwards `square_send_mouse_move`; there is no `WM_LBUTTONUP` release-drag logic beyond click, and `ReleaseCapture` is not called — scrollbar dragging on Win32 is effectively only the initial jump, whereas X11 has `drag_sb`). Otherwise `square_send_mouse_down(cur, x, y - toolbar_px(), 0)`. Over toolbar: sets `addr_focused = true` and feeds CUI mouse-button down. `WM_LBUTTONUP`: over toolbar feeds CUI up; below toolbar `SetFocus(hwnd)` and calls synchronous `square_send_click(cur, x, y - toolbar_px(), 0)`. Right/middle buttons, double-clicks, and `WM_CONTEXTMENU` (returns 0) are not handled.
- **Wheel (`WM_MOUSEWHEEL`)**: converts screen point to client; over toolbar cycles tabs (`delta > 0` previous, else next) and returns; over page computes `scroll_max = max(0, page_h - g_vh)`, adjusts `g_scroll_y -= delta`, clamps, calls `square_set_scroll(g_cur_inst(), g_scroll_y)`, invalidates. Note `g_scroll_y` is a single window-global, not per-tab.
- **Keyboard (`WM_KEYDOWN`)**: shortcuts first: Ctrl+T new tab, Ctrl+Shift+T reopen closed tab, Ctrl+W close active tab, Ctrl+Tab / Ctrl+Shift+Tab cycle tabs, Ctrl+1..9 select tab 1..8 or last (9), Ctrl+R or F5 reload, Alt+Left/Right back/forward, Ctrl+L / Alt+D / F6 focus address bar, Escape (when address focused) blurs, Ctrl+V while address is unfocused focuses it (paste then handled by CUI). If address is focused, keydown goes to `cui_ui_input_key` with mods; otherwise `square_send_key(cur, vk, 1, mods)`; for `VK_TAB` it sends the key and, if the return value (default-prevented) is 0, calls `square_focus_next(cur, shift ? 1 : 0)`. `WM_KEYUP`: recomputes mods with the released modifier forced off, forwards keyup to CUI (if address focused) or `square_send_key(..., 0, mods)`. `WM_CHAR`: only when address focused, encodes BMP UTF-16 unit to UTF-8 (1–3 bytes) and calls `cui_ui_input_text`; control chars ignored. No `WM_IME_*` handling, no surrogate-pair/astral input, no `WM_UNICHAR`.
- **Cursor**: `update_pointer_cursor` maps toolbar cursor from `cui_get_cursor` (hand, text, resize EW/NS, move, not-allowed, default arrow) and page cursor from `square_cursor_at` (`0` arrow, `1` hand, `2` I-beam, `3` wait, `4` cross, `5` size-all, `6` no, `7` sizeWE, `8` sizeNS, `9` help). `WM_SETCURSOR` (client area) calls it and returns TRUE.
- **Clipboard**: `ui_set_cui_clipboard` installs a static `cui_platform_iface` via `cui_set_platform`: `set_clipboard` writes UTF-16 `CF_UNICODETEXT` (`OpenClipboard`/`EmptyClipboard`/`GlobalAlloc`/`SetClipboardData`); `get_clipboard` reads `CF_UNICODETEXT` into a UTF-8 static string, trimming trailing CR/LF (kept alive until next call).
- **Scaling**: `ui_apply_scale(hwnd)` reads `square_get_setting(nullptr, "ui.scale")`, clamps to `[1, 5]`, and if changed calls `cui_ui_set_scale`, recreates the font, recomputes `g_vw/g_vh` and pushes viewport to all tabs. (See §10.3: in the remote host this read cannot see per-tab values.)
- **DPI/theme**: raw pixels; no DPI-awareness manifest, `WM_DPICHANGED`, dark-mode API, or per-monitor handling. Title bar stays `"Square Browser"` because `browser_main`'s `state_cb` is never registered.
- **Teardown (`WM_DESTROY`)**: kills both timers, `cui_ui_shutdown`, deletes DIB/brush, `PostQuitMessage(0)`. Other tabs' instances are not explicitly destroyed on window close; the job object kills child processes and `main()` destroys only the initial tab `inst`.

## 9. Windowing: X11 (`app/browser_x11.cpp`)

- **Setup** (`run_x11`): builds `BrowserUI` (display, window, GC, `XImage* img` borrowing `ui.cui.buffer`, viewport `vw/vh`, `ui_scale`, cached cursors, `drag_sb`, pointer state, tabs/active) with initial `Tab`. Initializes CUI and copies startup URL into `cui.address`; calls `XInitThreads()` and `XOpenDisplay(nullptr)`. If display fails or the default visual is not `TrueColor`, shuts CUI down and falls back to `run_headless(inst, url, vw, vh, "square_page.png", 0)`. Creates a simple window at (40,40), size `vw × (vh + kToolbarHeight)`, selects `ExposureMask | KeyPressMask | KeyReleaseMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask | StructureNotifyMask | FocusChangeMask`, sets name `"Square Browser"`, maps it, creates GC, resizes CUI to `vw × (vh+68)`, calls `ui_navigate(ui, url)`, registers `WM_DELETE_WINDOW`. No handshake with the server beyond mapping.
- **Event loop**: `while (!quit)` drains `XPending` (`XNextEvent`), then updates cursor, renders every iteration, calls `square_telemetry_tick()`, `XFlush`, sleeps `usleep(15000)` (~66 Hz, `ui.last_repaint` recorded via `clock()`). No blocking `XNextEvent` wait; it is a polling render loop. `Expose` does nothing (full redraw happens on every iteration). `ClientMessage` matching `wm_delete` sets `quit`.
- **ConfigureNotify**: on size change updates `win_w/win_h`, `cui_ui_resize`, recomputes `vw = win_w`, `vh = max(50, win_h - (int)kToolbarHeight)` (unscaled here; `render_engine_frame` corrects using the scaled toolbar height each frame) and pushes viewport to all tabs.
- **Rendering/presenting**: after `cui_ui_toolbar` actions and tab polling, `cui_ui_render` draws the toolbar into CUI's buffer; `render_engine_frame` ensures viewport matches `win_w × (win_h - round(68*ui_scale))`, (re)creates `XImage` (`XCreateImage(dpy, DefaultVisual, 24, ZPixmap, 0, (char*)ui.cui.buffer, win_w, win_h, 32, win_w*4)`) after resize, draws the page below the toolbar with `square_render_bgra(cur, buffer + tb*stride, stride, vh)`, and only if that returns 1 calls `XPutImage` for the full window. (Until the first engine frame arrives, CUI is not presented.) Depth/visual assumptions: 32-bit TrueColor BGRX layout matching BGRA buffer; no MIT-SHM/XRender/software vsync.
- **Input — mouse**: `MotionNotify` sets `pointer_x/y` and `pointer_valid`; if `drag_sb`, calls `square_scrollbar_drag(cur, y - 68)` (unscaled offset) and cursor 8; over toolbar feeds CUI move and sets CUI cursor; below toolbar sends `square_send_mouse_move(cur, x, y - kToolbarHeight)` and sets cursor from `square_cursor_at`. `ButtonPress`: if `y < round(kToolbarHeight*ui_scale)` (checked first, for any button) sets `addr_focused = true` and feeds CUI left-button down; else Button1 on scrollbar hit (`square_scrollbar_hit`) clears `addr_focused`, sets `drag_sb = true` and starts `square_scrollbar_drag`; else Button1 clears `addr_focused` and sends `square_send_mouse_down`; Button4/5 scroll the page by `3 * ±40 = ±120 px`, clamped to `[0, max(0, page_h - vh)]`. `ButtonRelease` Button1 clears `drag_sb`; over toolbar feeds CUI up; below toolbar and not a scrollbar drag sends synchronous `square_send_click(cur, x, y - kToolbarHeight, 0)`. No leave-event tracking or `square_send_mouse_leave`, no context menu.
- **Input — keyboard**: `XLookupString` + `XKeysymTo`-free mapping via `x11_key_to_vk` (Win32-style VK codes for Return/Enter, Tab/ISO_Left_Tab `0xFE20`, Escape, BackSpace, Delete, Insert, Home/End/PgUp/PgDn, arrows, Shift/Ctrl/Alt, space, F1–F12, printable ASCII/punctuation) and `x11_key_to_cui_key` (CUI key enum equivalents). Handled shortcuts on `KeyPress`: Ctrl+T new tab, Ctrl+W close active tab, Ctrl+Tab next tab, Ctrl+L focus address. The next branch is `else if (ui.cui.addr_focused || cui_ui_is_over_toolbar(ui.cui, 0, 0))` — since `cui_ui_is_over_toolbar(..., 0, 0)` is always true (`y=0`), **all other key presses go to CUI**, and the page key-forwarding branch below (`x11_key_to_vk`, `square_send_key`, `square_focus_next`) is unreachable in the current code. When routed to CUI, `x11_key_to_cui_key` is sent as keydown and, if `n > 0` and ASCII 32..126, `cui_ui_input_text(buf)` inserts the first byte. `KeyRelease`: if address focused, maps to CUI key up with released modifier cleared; otherwise (page) sends `square_send_key(cur, vk, 0, mods)`. No Ctrl+R/F5/Alt+Left/Back/Escape shortcuts, no Ctrl+Shift+T; IME/XIM is not used.
- **Cursor**: `x11_set_cursor` lazily creates font cursors `XC_left_ptr, XC_hand2, XC_xterm, XC_watch, XC_crosshair, XC_fleur, XC_pirate, XC_sb_h_double_arrow, XC_sb_v_double_arrow, XC_question_arrow` and calls `XDefineCursor` on change; cursor is recomputed every loop from `square_cursor_at` (async cached) or CUI cursor over the toolbar.
- **Focus/clipboard/title**: `FocusIn`/`FocusOut` call `cui_ui_input_focus`. No X11 clipboard/selection integration is installed (`cui_set_platform` is never called), so address-bar copy/cut/paste are unavailable. Window title is updated via `XStoreName(dpy, win, "<title> — Square")` only when the active tab's state transitions to READY or ERROR (title falls back to `"Square"`).
- **Scale**: `ui_apply_scale` mirrors Win32 (reads `square_get_setting(nullptr, "ui.scale")`, clamps 1..5, `cui_ui_set_scale`, updates `vw/vh`, pushes viewport to all tabs).
- **Exit**: on `WM_DELETE_WINDOW`, destroys `XImage`, frees cursors, GC, window, closes display, `cui_ui_shutdown`, returns 0. Tab instances are not destroyed (host exit closes pipes; children see EOF). `tab_close` of the last tab calls `exit(0)` directly.

### 9.1 Platform differences / limitations summary

| Area | Win32 | X11 |
|---|---|---|
| Render cadence | 90 ms timer + 8 ms pointer settle timer; event-driven | busy loop, ~15 ms sleep; renders every iteration |
| Forward navigation | Alt+Right + `tab_go(1)` (no toolbar button) | none (no forward button, no shortcut) |
| Page keyboard input | yes (`WM_KEYDOWN/UP`), Tab focus navigation | effectively no keydowns (always-true toolbar test routes to CUI); keyups only |
| Text input | `WM_CHAR` (BMP; UTF-8 encode), no IME | ASCII 32..126 first byte only; no IME/XIM |
| Clipboard | CF_UNICODETEXT via CUI platform iface | none |
| Scrollbar drag | initial `drag` jump; capture set but no drag/update/release | `drag_sb` tracks motion via `square_scrollbar_drag` |
| Wheel | page scroll, or tab cycling over toolbar | ±120 px page scroll; over toolbar enters toolbar mouse-down branch |
| Tab close last tab | `DestroyWindow` | `exit(0)` |
| Reopen closed tab | Ctrl+Shift+T, stack of 20 | absent |
| History cap | 128 | 64 |
| Window title | stays `"Square Browser"` | updated on active tab READY/ERROR |
| HiDPI | no DPI awareness/events; `ui.scale` only | no Xft/DPI; `ui.scale` only |
| URL entry search | DuckDuckGo fallback | always `https://` fallback |
| Scroll memory | window-global `g_scroll_y` | engine scroll per tab |

## 10. Built-in pages and settings

### 10.1 `browser:settings`

- **Loading**: host toolbar gear action (`CUI_ACTION_SETTINGS`) calls `ui_navigate("browser:settings")`; host URL normalization recognizes `browser:` via `has_scheme`/`is_url`. In the tab's engine, `page_main` clears `settings_trusted = false` for every new document, then checks `is_settings_url(url)` (case-insensitive via `plat_lc`; matches `browser:settings` exactly or followed by `/`, `?`, `#`). If matched it serves `kBrowserSettingsHtml` natively (`ok = true`, status 200, `final_url = "browser:settings"`) and sets `settings_trusted = true`. No network request occurs.
- **Embedded asset**: `src/assets/browser_settings_html.h` defines `static const char kBrowserSettingsHtml[]` as a raw string literal (`R"SETTINGSHTML(...)SETTINGSHTML"`). It is compiled into the engine, independent of `src/assets/browser_settings.html` (which has the same markup/JS logic but a restyled dark CSS theme and differs in details; only the `.h` is served). There is no separate generated byte array for the settings page.
- **Exposed UI**: dark themed page (CSS variables `--bg:#131418`, `--on-surface:#e6e8ee`, `--primary:#8ab4ff`, card `--surface-variant:#1f2229`, etc. in the `.html`; `.h` uses its own flat palette), title "Settings", heading "Settings", subtitle "Browser appearance"; a card with "Interface scale" label, value pill (`#value`, e.g. `100%`), a clickable slider track (`#track` with `.rail`, `#fill`, `#thumb`), tick labels `100% 200% 300% 400% 500%`, a hint ("Scales tabs, the toolbar and the address bar. Page content reflows to fit the remaining space.") and a `Reset to 100%` button (`#reset`). JS constants `MIN=100, MAX=500, STEP=10`; clicking the track maps click x to 100–500%, rounds to nearest 10, renders fill/thumb/label, and calls `__sq_set_setting('ui.scale', String(pct / 100))`; read uses `__sq_get_setting('ui.scale')` clamped to `[1, 5]` (default 1).
- **Settings API and trust**: engine-side settings are a process-global mutex-protected string map `g_settings` initialized with `{"ui.scale", "1.0"}`; `settings_set` ignores keys >512 bytes, truncates values to 4096 bytes, and erases on empty value. `__sq_get_setting` / `__sq_set_setting` are installed as JS globals in every page context, but both call `ctx_is_settings_page(ctx)`, which requires `inst->settings_trusted == true` **and** `final_url` starting with `browser:settings` (exact or `/?#`); otherwise they throw `TypeError("settings are only available on browser:settings")`. The capability is granted only by the native loader branch, cleared at the start of every `page_main`, and cannot be obtained by `history.pushState` URL spoofing (defense-in-depth `pushState` guard also drops trailing grants). This mirrors the host C API `square_set_setting` / `square_get_setting` (`include/square.h`), which in the real engine write/read `g_settings` regardless of instance (`(void)p`).
- **Keys used by the browser**: only `ui.scale`. Host sends `CMD_SET_SETTING` for stored keys on spawn and on `square_set_setting`; tab poller watches `square_get_setting(inst, "ui.scale")` and emits `MSG_SETTING`; host reader stores it in that instance's `settings` map. Host `square_get_setting(inst, key)` returns only from this host-side mirror.

### 10.2 Error page (`ERR_CONNECTION_TIMED_OUT`)

- **Assets**: `src/assets/ERR_CONNECTION_TIMED_OUT.html`; `src/assets/err_connection_timed_out_html.h` is the generated embedded raw-string `kErrConnectionTimedOutHtml` (comment: generated from the `.html`, do not edit by hand); `src/assets/err_connection_timed_out_png.h` embeds the `err_connection_timed_out.png` illustration as `kErrConnectionTimedOutPng[]` with `sizeof` length. All are compiled into the engine (`src/square_platform.cpp`).
- **Trigger**: `fetch_document_timed` starts `fetch_sync` on a worker thread and polls `job->done` every 20 ms with a hard **30 s** deadline; it aborts by setting `inst->cancel = true` (unless the load was already cancelled by user/destroy, which is not treated as timeout), joins the worker, then clears `cancel` so the error document can load on the same instance. Only the **main document** timeout is handled this way; fast failures (DNS/TLS/HTTP failure) set `SQ_STATE_ERROR` with `res.err` and no error page.
- **Serving** (`error_page_html`): resolves the built-in page as `ok = true`, `status = 200`, `final_url = url` (so the address bar keeps the failed URL while the document is the error page). It replaces every `err_connection_timed_out.png` occurrence with a runtime `data:image/png;base64,...` URI, and replaces `<strong>example.com</strong>` with the escaped host parsed from the failed URL (`&`, `<`, `>`, `"` escaped). Logs `document load timed out after 30s: <url>` at level 2.
- **Page content**: title and H1 "This site can't be reached"; line `<strong><host></strong> took too long to respond.`; a Reload button calling `onclick="location.reload()"`; a collapsible `<details><summary>Details</summary>` with troubleshooting paragraphs; footer error code `ERR_CONNECTION_TIMED_OUT`; the error illustration is styled via CSS `filter: brightness(0) saturate(100%) invert(...) ...` and `object-fit`. Dark palette matches the settings page variables. Reload works via engine `location.reload()`.

## 11. CLI, environment, defaults, telemetry

**`square` / `square.exe` flags** (`browser_main.cpp`), parsed left to right; unknown arguments are treated as the URL (last wins):

| Flag | Meaning |
|---|---|
| `--width N` | initial viewport / window client width (default 1280) |
| `--height N` | initial viewport / window client height (default 800) |
| `--headless [OUT]` | force headless; optional next arg not starting with `-` overrides output path |
| `--out PATH` | headless PNG output path (default `square_page.png`) |
| `--full-page` | save whole document height instead of viewport |
| `--debug` | sets `SQUARE_DEBUG=1`; enable verbose tracing, `MSG_STATS`/telemetry, DEBUG engine logs |
| positional | startup URL; default `https://example.com/`; normalized (local file -> `file://`, loopback -> `http://`, else `https://`) |

**`square_tab_process` flags**: `--debug` only (sets `SQUARE_DEBUG=1`).

**Environment variables relevant to the host/remote layer**:

| Variable | Effect |
|---|---|
| `SQUARE_DEBUG` | Read once by `tabipc::sq_debug_enabled()` (non-empty, not `"0"`), by the engine for debug telemetry/verbose logs, and propagated via env + child `--debug`; enables `MSG_STATS`, trace lines, spawn/load logs, 10 s telemetry |
| `SQUARE_TAB_EXE` | Overrides full path of the tab executable in `tab_exe_path()` |
| `SQRL_RENDERER` | Process-level engine renderer choice `auto` (default), `cpu`, or `gpu`; all select the CPU backend (requesting `gpu` logs that GPU drawing is unavailable and falls back to CPU); inherited by tab children |
| `DISPLAY` | On Linux, selects the X11 GUI path; unset forces headless |
| `SQRL_*` (e.g. `SQRL_NO_H2`, `SQRL_COLOR_SCHEME`, `SQRL_REDUCED_MOTION`, `SQRL_FETCH_THREADS`, `SQRL_IMAGE_THREADS`, `SQRL_CACHE`, `SQRL_NO_JS`, `SQRL_GC_THRESHOLD`, `SQRL_DBG_NET`, `SQRL_TLS_DEBUG`, `SQRL_DEBUG`, ...) | Not read by the host directly; inherited unchanged by tab children and consumed by engine modules |

**Defaults**: engine/tab default viewport `1280x800` (host overrides via `CMD_VIEWPORT`); default UA from `square_net.cpp` `kDefaultUA`: `Square/1.0 (Windows NT 10.0; Win64; x64)` on Windows, `Square/1.0 (Macintosh; Intel Mac OS X 10_15_7)` on Apple, `Square/1.0 (X11; Linux x86_64)` otherwise. Host never calls `square_set_user_agent` itself. Toolbar height 68 logical px; initial window 1280×(800+68) client before OS frame.

**Telemetry (`square_telemetry_tick`, declared in `tab_ipc.h`, defined in `remote_instance.cpp`)**: no-op unless debug enabled. First call initializes baselines and returns. Thereafter, at most once per 10 s (`next_report_us = now + 10 s`), it samples the host process and every non-dead registered tab, printing to stderr: `[telemetry] proc host pid=... rss=... priv=... shared=... cpu=...s (x%) disk=r:... w:...`; per live tab `[telemetry] proc tabN pid=...` and either `[telemetry] tabN state=... (no engine stats yet)` or `[telemetry] tabN state=... fps=... frames=... frame_avg=... frame_worst=... layout=... paint=... js=... html=... css=... html_bytes=... css_bytes=... dom_nodes=... dom_elements=... nav=... milestones_ms: doc=... parsed=... styles=... first_paint=... dcl=... load=... ready=... url=<sanitized 120 chars>`; a summary `[telemetry] window=...s tabs=... live=... browser_memory rss=... priv=... shared=...`; and `[telemetry] gpu: N/A (software CPU renderer)`. Frames/deltas are computed against the host's `base_*` snapshots and reset after each report. Process sampling: Windows `K32GetProcessMemoryInfo`/`GetProcessMemoryInfo`, `GetProcessTimes`, `GetProcessIoCounters`; Linux `/proc/<pid>/status`, `/proc/<pid>/stat`, `/proc/<pid>/io`. Telemetry is driven from the platform render loop (each Win32 timer tick / each X11 loop iteration).

## 12. Startup, shutdown, and edge cases

- **Startup (Win32)**: `main` -> log pipe -> CLI/URL -> `square_create()` spawns tab 0 (and starts its reader) -> `run_win32` pushes tab 0, creates window -> `WM_CREATE` initializes CUI, clipboard bridge, sizes/scale, calls `ui_navigate(startup_url)` (pushes history, sets `pending_replace = true`, `square_load_url` -> `CMD_LOAD_URL`) -> `WM_SIZE` pushes viewport to all tabs -> timers start frame rendering. First `MSG_META` arrives within ~100 ms; first `MSG_FRAME` once the engine has painted a frame while active.
- **Startup (Linux/X11)**: CUI init, display/visual checks (fallback headless), window, `ui_navigate(url)`; `run_x11` doesn't call `ui_apply_scale` before the first toolbar build, but `render_engine_frame` sets viewport each frame if the window/toolbar geometry changed. Initial `cui.address` already contains the URL; `tab_activate`/`ui_navigate` clear `addr_focused`, so address bar mirrors `t.url`.
- **Multiple tabs**: each `tab_new` allocates a new host instance (`square_create` spawns a new child). Only the instance passed to `square_render_bgra` is marked active; `remote_note_render` deactivates all others via `CMD_ACTIVE 0` (including tabs that have not yet been rendered and therefore start with `active=true` in both host and child). Inactive tabs send `MSG_META`/`MSG_SETTING`/`MSG_STATS`/logs/state but no frames. Tab switching simply changes `g_active`/`ui.active` and the next rendered frame activates the new tab; the address bar and title update from that tab.
- **Resize**: Win32 `WM_SIZE`/X11 `ConfigureNotify` resize the CUI buffer and push `CMD_VIEWPORT` to **all** tabs (not only active), so hidden tabs reflow immediately. `g_vh` is clamped to at least 50 px; `CMD_VIEWPORT` rejects sizes outside 1..16384; if a shrink races an older in-flight frame, the host `square_render_bgra` clamps to `dst_h_px` and the CUI buffer size, so no overflow. CUI buffer growth preserves the top-left overlap.
- **Scale changes**: settings page writes `ui.scale` in the active tab's engine; tab poller sends `MSG_SETTING`; host reader stores it in that tab's host mirror. The platform's `ui_apply_scale` runs every frame (Win32 timer, X11 loop) but reads `square_get_setting(nullptr, "ui.scale")`, which the remote shim answers with `""` for a null instance, so the clamp resolves to 1.0 and scale changes never propagate to the toolbar/viewports in the current host. Additionally, each tab process has its own engine-global `g_settings`, so `ui.scale` set in one tab is not seen by other tabs' engines.
- **Focus changes**: Win32 uses OS focus (`SetFocus(hwnd)`, `SetCapture`); `WM_KEYDOWN/UP` are delivered to the window regardless; the address-vs-page decision is the `g_cui.addr_focused` flag, toggled by clicks/keyboard shortcuts/Enter/Escape. X11 uses `FocusIn`/`FocusOut` to feed `cui_ui_input_focus`; `addr_focused` similarly gates CUI key/typing.
- **Closing a tab**: Win32/X11 remove the tab immediately and call `square_destroy` on a detached thread (blocking up to 2 s waiting for child exit, so the UI does not block). Host `square_destroy` removes the instance from `g_insts` first, so telemetry and `remote_note_render` no longer see it. Closing the last tab on Win32 destroys the window (process exits; remaining instances are not explicitly destroyed); on X11 it calls `exit(0)`. Tab processes also terminate when the host exits/closes pipes (EOF on stdin -> tab loop exits; Windows job object on host exit).
- **Crash / crash recovery**: reader EOF or write failure -> `mark_dead`; host marks instance `SQ_STATE_ERROR`, title `"Tab crashed"`, logs the indexed message, wakes pending sync calls; UI treats ERROR as not-loading and next `render_frame`/poll picks up title `"Tab crashed"` on READY/ERROR transition. Reload/navigation (`square_load_url` -> `ensure_alive` -> `spawn_tab`) starts a fresh child and replays viewport/UA/settings/active; the new load proceeds. `square_save_png` also respawns. Crash during `square_destroy` is silent.
- **Spawn failure**: `spawn_tab` returns false on pipe/process creation failure; `square_create` still returns a handle (`dead = true`), `ensure_alive` logs `failed to spawn tab process: <path>` and returns false; the UI remains up and retries on the next navigation/reload. Send helpers check `dead` and no-op. If `tab_exe_path` is only a bare filename (`square_tab_process.exe`) and not found in `PATH`/CWD, spawn fails the same way.
- **Threading hazards visible in code**: in `tab_main.cpp` shutdown, `square_destroy(inst)` is called before the poller, sync worker, and reader threads are joined; the poller may still be executing engine getters during/after destroy. On the host, `spawn_tab` joins a previous reader thread; `mark_dead` does not reset `cursor_query_pending`, so if a crash occurs while a cursor query is outstanding, the new child will not be sent further cursor queries until that flag is cleared (it remains stuck true). `remote_note_render` reads `g_insts` under `g_reg_mtx` and then sends commands; a tab destroyed concurrently is protected by `dead` checks (data race window is small; commands to a dead handle check `dead` under `write_mtx`). Host `square_destroy` waits on the child while the reader thread may call `log_fn`/`state_fn`? (`destroying` suppresses state callback, logs suppressed in `mark_dead`; other logs may still arrive until reader exits.)

## 13. Known limitations and code-level observations

- **CPU renderer only**: `SQRL_RENDERER=gpu` is accepted but logs `no GPU backend is available; using CPU fallback`; telemetry always prints `[telemetry] gpu: N/A (software CPU renderer)`. No HTTP/3 mention exists in the host/README (HTTP/2 with HTTP/1.1 fallback is the documented transport).
- **README TODO**: `<dialog>`, Popover API, and Fullscreen API (`showModal()`, `popover`, `requestFullscreen()`) are missing; README notes YouTube does not load yet.
- **No app-layer TODO/FIXME markers** exist under `app/`; limitations are structural ones above: no forward button in CUI, `CUI_ACTION_FORWARD` unused by the toolbar; `CUI_ACTION_CLOSE_TAB` unused; `cui_ui_input_scroll` unused; Win32 scrollbar dragging incomplete (captures mouse but never tracks drag movement or releases capture); Win32 window title never updated from tabs; X11 page keyboard routing dead branch; no X11 clipboard; no IME on either platform; no DPI awareness; no right-click/context menu/double-click handling; no drag-and-drop; single-window model; no tab persistence/session restore, bookmarks, downloads, find-in-page, zoom (only interface scale), reader mode, etc.; telemetry/stats only in debug; `logs.txt` capped at 10 MiB with no rotation; tabs are separate processes but share inherited env and each has duplicated engine state; `ui.scale` host loop reads `nullptr` instance and cannot see `MSG_SETTING`; settings `g_settings` is per engine process so tabs do not share settings.
- **Sandboxing is best-effort**: POSIX only `NO_NEW_PRIVS` + `RLIMIT_NOFILE=256` (no seccomp/namespaces/memory limits); Windows only a kill-on-close Job Object (no memory/CPU limits), and `CreateProcessA` passes an ANSI command line (non-ASCII paths depend on system code page).
- **Protocol limits**: 256 MiB max frame payload each way; sync calls time out at 10 s (click/key/focus) or 120 s (save PNG) and return 0 on timeout; only one sync call in flight per tab; no protocol version field/handshake; `CMD_VIEWPORT` max 16384; cursor refresh throttled 200 ms and one in flight; scrollbar hit is one call behind.
- **Built-in pages**: served only by the engine's native loader (host never loads HTML itself); settings page embedded `.h` differs stylistically from the `.html` file; error page is only for main-document timeout (>30 s), other load failures just set `SQ_STATE_ERROR`.

## 14. Feature → file/function index

| Feature | Location |
|---|---|
| Host CLI, URL-default normalization, logging pipe/`logs.txt`, headless runner | `app/browser_main.cpp`: `main`, `log_init`, `log_reader`, `log_emit`, `log_shutdown`, `exe_dir`, `is_url`, `run_headless`, `log_cb`, `state_cb` (unused) |
| Remote `square_*` shim, spawn, crash recovery, telemetry | `app/remote_instance.cpp`: `square_create/destroy`, `spawn_tab`, `ensure_alive`, `mark_dead`, `reader_loop`, `send_cmd`, `call_sync`, `tab_exe_path`, `remote_note_render`, `square_render_bgra`, `square_cursor_at`, `square_scrollbar_hit/drag`, `square_telemetry_tick`, `sample_process`, `host_log` |
| IPC framing, enums, serialization, `sq_debug_enabled` | `app/tab_ipc.h`: `tabipc::Cmd`, `Msg`, `put_*`, `frame_header`, `PayloadReader` |
| Per-tab process, command/poll/sync loops | `app/tab_main.cpp`: `main`, `send_msg`, `write_all_out`, `read_exact_in`, `log_cb_fwd`, `state_cb`, reader/poller/sync_worker lambdas |
| CUI toolbar, input mapping, focus/scale/render | `app/cui_browser_ui.h` (`CUIBrowserUI`, `CUIToolbarAction`, `kToolbarHeight`), `app/cui_browser_ui.cpp` (`cui_ui_init/shutdown/resize/set_scale/begin_frame/toolbar/render`, `cui_key_from_vk`, `cui_ui_input_*`, `cui_ui_blur`, `cui_ui_is_over_toolbar`) |
| Win32 window, timers, GDI DIB blit, input, clipboard, cursor, tab/history | `app/browser_win32.cpp`: `wnd_proc`, `run_win32`, `render_frame`, `repaint_now`, `frame_on_pointer_move`, `update_pointer_cursor`, `toolbar_cursor`, `page_cursor`, `ui_apply_scale`, `ui_set_cui_clipboard`, `ui_copy_to_clipboard`, `ui_paste_from_clipboard`, `normalize_url`, `ui_navigate`, `tab_go`, `tab_reload`, `tab_new`, `tab_close`, `tab_reopen`, `tab_activate` |
| X11 window, event loop, key/cursor mapping, presentation | `app/browser_x11.cpp`: `run_x11`, `x11_key_to_vk`, `x11_key_to_cui_key`, `x11_set_cursor`, `x11_cursor_shape`, `cui_cursor_kind`, `render_engine_frame`, `ui_apply_scale`, `ui_navigate`, `tab_new`, `tab_close`, `go_back`, `has_url_scheme` |
| Built-in settings page (served header / source HTML) | `src/square_platform.cpp`: `is_settings_url`, `page_main` (settings branch); `src/assets/browser_settings_html.h` (`kBrowserSettingsHtml`), `src/assets/browser_settings.html` |
| Settings JS capability & storage | `src/square_platform_api.cpp`: `ctx_is_settings_page`, `js_get_setting`, `js_set_setting`, `settings_get`, `settings_set`, `g_settings`, `square_set_setting`, `square_get_setting`; `src/square_platform.cpp` installs `__sq_get_setting` / `__sq_set_setting`; `src/square_platform_internal.h`: `settings_trusted` |
| Error page generation/serving | `src/square_platform.cpp`: `fetch_document_timed`, `error_page_html`, `base64_encode_bytes`; `src/assets/ERR_CONNECTION_TIMED_OUT.html`, `src/assets/err_connection_timed_out_html.h` (`kErrConnectionTimedOutHtml`), `src/assets/err_connection_timed_out_png.h` (`kErrConnectionTimedOutPng`) |
| Engine renderer selection (`SQRL_RENDERER`) | `src/square_layout_paint.cpp`: `configured_renderer_backend` |
| Default UA | `src/square_net.cpp`: `kDefaultUA` |
| Frame version accessor used by tab loop | `src/square_platform_internal.h`: `sqrl::square_frame_version` |
| Build targets (`square`, `square_tab_process`, engine lib) | `build.sh`, `build.bat` (see build documentation for details) |
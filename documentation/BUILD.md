# Build System

## Outputs and dependencies

Square is C++17 plus C components. The engine is a shared library (`build/libsquare.so` on Linux, `build/square.dll` on Windows). The app target is `square`/`square.exe`; `square_tab_process` hosts one engine instance; `square_engine` is intended as a public-API headless screenshot tool. Vendored dependencies include QuickJS, CUI, libwebp, zlib, Brotli, HarfBuzz, LunaSVG/PlutoVG and embedded fonts. Do not edit third-party sources for ordinary engine changes.

Linux dependencies: g++, gcc, OpenSSL development headers, zlib development headers, X11 development headers, and EGL/OpenGL development headers (`libegl1-mesa-dev` and `libgl1-mesa-dev` on Ubuntu/Debian). Windows paths use MinGW-w64 or MSVC, with Windows networking/security libraries and vendored codec dependencies. Initialize git submodules when `thirdparty/CUI` is absent:

```bash
git submodule update --init thirdparty/CUI
```

## Build entry points

- `build.sh`: native Linux build; `OUT` can change output directory. Compiles dependencies and engine, links `libsquare.so`, browser tab process, and X11 browser.
- `ci-build.sh`: CI-oriented Linux/MinGW shell build; uses system zlib on Linux and vendored zlib on Windows. The GitHub workflow invokes this script after checking out submodules.
- `build.bat mingw`: Windows MinGW build; `build.bat msvc`: MSVC-labelled path. The file's MinGW path uses GCC/G++ commands even though its header calls MinGW recommended.
- `build_windows.sh`: cross-build from Linux using Zig at `../tools/zig/zig` by default (override with `ZIG`). Output directory is `build-win`.

All scripts compile named source lists directly; there is no generated project/build graph to update. When adding a source translation unit, update each supported script's engine source list and link inputs. `src/viewport.cpp` and `src/zoom_viewport.cpp` are named in the engine source lists and link object lists of `build.bat` (MinGW and MSVC paths), `build.sh`, `build_windows.sh`, and `ci-build.sh`; `.github/workflows/build.yml` has no source list of its own and delegates to `ci-build.sh`.

## Repository discrepancies to know

The checked-in scripts are not fully synchronized:

- `build.sh` and `ci-build.sh` refer to `test/engine_main.cpp`, but this checkout has no `test/` directory. The actual headless source is `tools/headless_main.cpp`.
- `build.bat` MinGW compiles `tools/headless_main.cpp`; its MSVC path still refers to missing `test/engine_main.cpp`.
- `build_windows.sh` also refers to `test/engine_main.cpp`; it builds `app/browser_win32.cpp` and does not provide the native Linux X11 host.
- `build.bat` MinGW section has flags/path assumptions that differ from the POSIX scripts; MSVC compilation is not equivalent to the GCC paths.

Therefore a library/app build may succeed while the intended headless target fails in scripts that unconditionally compile the stale path. Do not “fix” these docs by implying otherwise; update scripts if the build behavior itself is being changed.

## Outputs by script

| Script | Platform | Main outputs | Notes |
|---|---|---|---|
| `build.sh` | Linux | `libsquare.so`, `square_tab_process`, `square` | Attempts stale headless source path. |
| `ci-build.sh` | Linux / MinGW | `libsquare.so` or `square.dll`, tab process, browser | Headless conditionally skipped when stale source absent. |
| `build.bat mingw` | Windows | `square.dll`, `libsquare.a`, engine, tab process, browser | Uses the present `tools/headless_main.cpp`. |
| `build.bat msvc` | Windows | intended same | References missing `test/engine_main.cpp`. |
| `build_windows.sh` | Zig cross-build | Windows DLL and executables | Also references missing test path. |

## CI and release workflow

`.github/workflows/build.yml` checks out submodules, builds Linux and Windows MinGW jobs, runs a local-file smoke test only if the headless executable exists, and uploads artifacts. The release job runs only after both build jobs succeed, on default-branch pushes/manual dispatch, and applies the version/release cadence described in the workflow comments. Pull requests do not publish releases.

## Troubleshooting

- Missing CUI sources: initialize submodules; scripts explicitly stop when `thirdparty/CUI/src` is absent.
- Missing headers/libraries: check platform prerequisites above and whether the script is using system or vendored zlib.
- New source not linked: add it to each explicit `for f in ...` list and corresponding linker object list.
- Engine builds but app fails: inspect CUI/platform libraries and host-specific source selection.
- Headless target fails with missing file: use `tools/headless_main.cpp` or update the stale script reference.
- Windows engine can run but host cannot start: check tab-process executable location and working directory assumptions in `browser_main.cpp`/`remote_instance.cpp`.

## Build guide is descriptive

No build was run while authoring these docs. The script analysis above is based on the checked-in source and commands; environment-specific compiler availability and successful linking remain unverified.

# Square Browser Engine

[![build](https://github.com/cristif4in/Square/actions/workflows/build.yml/badge.svg)](https://github.com/cristif4in/Square/actions/workflows/build.yml)

Square is a from-scratch browser engine written in C++17. It ships as a shared
library (`libsquare.so` on Linux, `square.dll` on Windows).

## google.com in our browser - 06/12/2026
<img width="1298" height="560" alt="image" src="https://github.com/user-attachments/assets/a08b0775-ee43-41e9-813a-6ad81adcfb7a" />

## Youtube.com in our browser (doesn't load because of many missing standard browser stuff).
<img width="1919" height="1010" alt="2" src="https://github.com/user-attachments/assets/86b24f65-a1c9-4bc0-8b3f-5818c00433b5" />

## Ai disclaimer
This project may use the usage of AI in the code but also screenshots and relative stuff to this project.

## SUPPORTED VERSIONS CAN BE FOUND AT THE "Supported Versions" SECTION IN SECURITY.MD, USEFUL FOR WHEN YOU FIND ISSUES BUT AREN'T SURE IF YOUR VERSION IS SUPPORTED SO THAT WAY YOUR ISSUE IS VALID.

## Versioning

Each release adds +11 patch number to the patch section: 1.a.0001 → 1.a.0012 → 1.a.0023 → …
If it would pass 9999/9998, the major goes up and the patch restarts: 1.a.9990 → 2.a.0001 → 2.a.0012. the second letter which right now is ".a" indicates the milestone, which as of now is Alpha. it may change as we reach milestones

## What's powering this browser engine:

- **CSS engine** - tokenizer, selectors (classes/ids/attrs/pseudo-classes/
  `:nth-child`/`:not`), specificity cascade, inheritance, custom properties
- **CSS layout extras** - `position: sticky`, multi-column
  (`column-count`/`column-width`/`column-rule`), container queries
  (`@container` with `container-type`/`container-name`) and
  `content-visibility` (`hidden` with `contain-intrinsic-size` placeholders).
- **Renderer** - software rasterizer: might not run as fast as chromium.
- **JavaScript** - embedded QuickJS + a API layers and additions.
- **Networking** - **HTTP/2** (RFC 7540/7541: ALPN negotiation, HPACK with
  static + with automatic HTTP/1.1 fallback.
  **TLS 1.2/1.3 via OpenSSL** (Linux) or **Schannel** (Windows), certificate
  verification.
- **JIT Engine** - Flame is our own JIT engine, a tiered JIT for QuickJS. ARM64 is currently not fully tested and verified yet.

## Todo

1. Multi-process/sandbox architecture — per-site isolation and crash recovery.
2. Form completeness — FormData, constraint validation (ValidityState, reportValidity(), :invalid), file inputs, date/color input rendering.
3. `<dialog>`, Popover API, Fullscreen API — `showModal()`, `popover` attribute and `requestFullscreen()` are all absent; modals, menus and tooltips on real pages increasingly use them instead of hand-rolled divs.

We recommend reading SECURITY.md before a PR or when you discover a bug or UX issue.

When using, link against `libsquare.so` / `square.dll` (import lib `libsquare.a` included).

## Building (Linux/Windows)
### Linux
```
./build.sh          # needs: g++, libssl-dev, zlib1g-dev, libx11-dev
```
Outputs to `build/`: `libsquare.so`, `square_engine`, `square_browser`.
### Windows
**With MinGW-w64:** `build.bat mingw` (needs zlib dev + pthreads shim is
bundled under `thirdparty/winshim`). MSVC: `build.bat msvc`.

Licensed: project code MIT. Vendored: QuickJS (MIT), HarfBuzz (MIT), stb
(public domain), Inter font (SIL OFL 1.1), zlib (zlib license), LunaSVG +
PlutoVG (MIT).

# Square Browser Engine

[![build](https://github.com/cristif4in/Square/actions/workflows/build.yml/badge.svg)](https://github.com/cristif4in/Square/actions/workflows/build.yml)

Square is a from-scratch browser engine written in C++17. It ships as a shared library (`libsquare.so` on Linux, `square.dll` on Windows).

## Screenshots

<table>
  <tr>
    <td align="center" valign="top" width="50%">
      <img width="520" alt="Google running in Square" src="https://github.com/user-attachments/assets/dfa19123-28fa-46bc-bc66-a0a68b0ca2e3" />
      <br />
      <sub><b>Google.com</b> (06/12/2026)</sub>
    </td>
    <td align="center" valign="top" width="50%">
      <img width="520" alt="YouTube running in Square" src="https://github.com/user-attachments/assets/86b24f65-a1c9-4bc0-8b3f-5818c00433b5" />
      <br />
      <sub><b>YouTube.com</b>: Doesn't load yet because many standard browser features are still missing.</sub>
    </td>
  </tr>
  <tr>
    <td align="center" valign="top" colspan="2">
      <img width="520" alt="Wikipedia running in Square" src="https://github.com/user-attachments/assets/d6704b3a-ecdd-49c3-a16b-9531eaa12be4" />
      <br />
      <sub><b>Wikipedia.org</b> (12/20/2026)</sub>
    </td>
  </tr>
</table>

## What's Powering This Browser Engine

- **CSS engine**: tokenizer, selectors (classes, IDs, attributes, pseudo-classes, `:nth-child`, `:not`), specificity cascade, inheritance, custom properties
- **CSS layout extras**: `position: sticky`, multi-column (`column-count`, `column-width`, `column-rule`), container queries (`@container` with `container-type` and `container-name`), and `content-visibility: hidden` with `contain-intrinsic-size` placeholders
- **Renderer**: software rasterizer. It may not run as fast as Chromium.
- **JavaScript**: embedded QuickJS, plus our own API layers and additions
- **Networking**:
  - **HTTP/2** (RFC 7540/7541) with ALPN negotiation, HPACK header compression, and automatic HTTP/1.1 fallback
  - **TLS 1.2/1.3** via OpenSSL (Linux) or Schannel (Windows), with certificate verification
- **JIT engine**: Flame, our own tiered JIT for QuickJS. ARM64 is not yet fully tested or verified.

## Supported Versions

Supported versions are listed in the **Supported Versions** section of [SECURITY.md](SECURITY.md). Check it before reporting an issue to make sure your version is supported.

## Versioning

Each release adds 11 to the patch number:

`1.a.0001 → 1.a.0012 → 1.a.0023 → …`

If the patch would pass 9999/9998, the major number goes up and the patch restarts:

`1.a.9990 → 2.a.0001 → 2.a.0012`

The second segment (`.a`) marks the milestone. It is currently **Alpha** and may change as milestones are reached.

## Todo

1. rounded border rings with nonzero radii still use the CPU fallback because exact ring coverage needs a dedicated ring shader or stencil mask. (Phrase 3)

## Contributing

Read [SECURITY.md](SECURITY.md) before opening a PR or when you find a bug or UX issue.

## License

Project code is licensed under **MIT**. Vendored dependencies:

| Component | License |
|---|---|
| QuickJS | MIT |
| HarfBuzz | MIT |
| stb | Public domain |
| Inter font | SIL OFL 1.1 |
| zlib | zlib license |
| LunaSVG and PlutoVG | MIT |

## Building

### Linux

```bash
./build.sh
```

**Requires:** `g++`, `libssl-dev`, `zlib1g-dev`, `libx11-dev`

**Outputs to `build/`:** `libsquare.so`, `square_engine`, `square_tab_process`, `square`

### Windows

- **MinGW-w64:** `build.bat mingw` (requires zlib dev headers; a pthreads shim is bundled under `thirdparty/winshim`)
- **MSVC:** `build.bat msvc`

## Linking

When using Square, link against `libsquare.so` (Linux) or `square.dll` (Windows). The import library `libsquare.a` is included.

## Renderer mode

The engine accepts a process-level `SQRL_RENDERER` setting: `auto` (default), `cpu`, or `gpu`.
The current renderer backend is CPU for all three modes; requesting `gpu` logs that GPU drawing
is unavailable and falls back to CPU. The setting is inherited by per-tab engine processes.


## AI Disclaimer

This project may use AI in the code, as well as in screenshots and related material.

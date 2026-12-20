# Networking and Resource Loading

## Module boundaries

`square_net.cpp` owns URL parsing/resolution, HTTP transport, TLS, response framing, decompression, cookies and a worker pool. `square_h2.h` implements the HTTP/2 framing/client and HPACK helpers; `hpack_huff.h` contains Huffman tables. `square_platform.cpp` owns page-level fetch scheduling, cache policy, deadlines, resource-specific integration, and delivery of results into the document/JS event loop.

## Requests

The transport supports HTTP/1.1 and HTTPS, with TLS via OpenSSL on POSIX and Schannel on Windows. HTTPS advertises HTTP/2 via ALPN and uses h2 when negotiated, otherwise HTTP/1.1. `SQRL_NO_H2` disables h2 negotiation. URL resolution handles absolute and relative references and data URLs in the network utility layer. Main document navigation has a wall-clock deadline; the platform layer can show its built-in timeout page on timeout.

Response bodies support chunked transfer framing and gzip/deflate plus Brotli decompression when indicated. The browser does not implement a general browser-grade proxy/cache/service-worker stack. Keep claims scoped to code.

## Cookies and TLS

`CookieJar` stores cookies and constructs request/JS cookie views; secure and HttpOnly restrictions are checked. The implementation is intentionally simpler than a full RFC cookie store, so domain/path/expiry/SameSite behavior should be checked before being relied upon. TLS certificate verification is enabled through platform facilities. Windows uses system Schannel; POSIX links OpenSSL.

## Scheduling and cache flow

Document/style fetches are orchestrated by the page loader. External stylesheets may be fetched concurrently, then parsed in original document order. Image requests use `ImageCache` single-flight claims so multiple references do not duplicate an in-flight fetch; decoded results are cached with a bounded LRU. Image decoding uses a separate pool from network workers. JS `fetch()` requests are queued and callbacks are pumped on the page thread.

Resource completion should update cache/result state and mark visual/document work for the page loop. Worker threads must not mutate the DOM or call JS directly.

## Useful diagnostics

- `SQRL_NO_H2`: isolate HTTP/2 behavior from HTTP/1.1 fallback.
- `SQRL_H2_DEBUG`: print h2 frame/header diagnostics.
- `SQRL_TLS_DEBUG`: print TLS handshake diagnostics.
- `SQRL_IMAGE_CACHE_MAX`: override decoded image entry cap (default 256; positive integer).
- `SQRL_DEBUG`: general engine diagnostics.

Use these for diagnosis; avoid logging credentials, cookies, or response bodies in new debug paths.

/* Tab IPC protocol between the browser host process and a per-tab engine
 * process (square_tab_process). Framing on the child's stdin/stdout pipes:
 *   [u32 type][u32 payload_len][payload]   (little-endian)
 * All payload integers are fixed-width little-endian (host and tab are
 * built for the same target). Strings are [u32 len][bytes, no NUL].
 */
#ifndef SQUARE_TAB_IPC_H
#define SQUARE_TAB_IPC_H

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

namespace tabipc {

/* A frame payload includes three i32 fields before its pixel bytes. Keep the
 * viewport allocation within the payload cap enforced by both readers. */
static constexpr uint32_t kMaxIpcPayloadBytes = 256u * 1024u * 1024u;
static constexpr size_t kFramePayloadHeaderBytes = 12;

enum Cmd : uint32_t {
  CMD_VIEWPORT = 1,   /* i32 w, i32 h */
  CMD_LOAD_URL = 2,   /* str url */
  CMD_LOAD_HTML = 3,  /* str base, str html */
  CMD_STOP = 4,       /* empty */
  CMD_SCROLL = 5,     /* i32 y */
  CMD_MOUSE_MOVE = 6, /* f32 x, f32 y */
  CMD_MOUSE_DOWN = 7, /* f32 x, f32 y, i32 button */
  CMD_MOUSE_LEAVE = 8,/* empty */
  CMD_CLICK = 9,      /* sync: u32 seq, f32 x, f32 y, i32 button -> RESULT */
  CMD_KEY = 10,       /* sync: u32 seq, i32 vk, i32 down, i32 mods -> RESULT */
  CMD_FOCUS_NEXT = 11,/* sync: u32 seq, i32 reverse -> RESULT */
  CMD_CURSOR_AT = 12, /* sync: u32 seq, f32 x, f32 y -> RESULT */
  CMD_SCROLLBAR_HIT = 13,  /* sync: u32 seq, i32 x -> RESULT */
  CMD_SCROLLBAR_DRAG = 14, /* sync: u32 seq, i32 y -> RESULT */
  CMD_SAVE_PNG = 15,  /* sync: u32 seq, i32 full_page, str path -> RESULT */
  CMD_SET_UA = 16,    /* str ua */
  CMD_SET_SETTING = 17, /* str key, str value */
  CMD_ACTIVE = 18,    /* i32 active (only the active tab renders/sends frames) */
  CMD_SHUTDOWN = 19,  /* empty: exit cleanly */
  CMD_SET_HIDPI = 20, /* f32 scale factor */
  CMD_SET_PAGE_ZOOM = 21, /* f32 zoom (clamped 0.1..10) */
  CMD_PINCH_ZOOM = 22,    /* f32 zoom, f32 center_x, f32 center_y (device px) */
  CMD_PINCH_ZOOM_BY = 23, /* f32 magnification, f32 cx, f32 cy */
  CMD_PINCH_RESET = 24,   /* empty */
  CMD_PINCH_PAN = 25,     /* sync: u32 seq, f32 dx, f32 dy -> RESULT seq, 0, f32 rem_x, f32 rem_y */
};

enum Msg : uint32_t {
  MSG_FRAME = 1,   /* i32 w, i32 h, i32 stride, BGRA bytes (stride*h) */
  MSG_META = 2,    /* i32 state, i32 page_w, i32 page_h, i32 scroll,
                      i32 thread_count, str title, str url,
                      optional trailing viewport state:
                      i32 layout_w, i32 layout_h, f32 hidpi, f32 page_zoom,
                      f32 device_pixel_ratio, f32 vv_offset_left, f32 vv_offset_top,
                      f32 vv_width, f32 vv_height, f32 vv_page_left,
                      f32 vv_page_top, f32 vv_scale, f32 vv_dpr */
  MSG_STATE = 3,   /* i32 state, f32 progress, str info */
  MSG_SETTING = 4, /* str key, str value */
  MSG_RESULT = 5,  /* u32 seq, i32 value */
  MSG_LOG = 6,     /* i32 level, str message (engine log forwarding) */
  MSG_STATS = 7,   /* debug telemetry snapshot from the tab poller (tab_main.cpp) */
  MSG_FAVICON = 8, /* u64 ver, i32 w, i32 h, RGBA bytes (w*h*4; no bytes when
                      w=h=0, icon absent/cleared). Pushed by the tab poller
                      whenever the engine favicon version changes, so the host
                      can serve get_favicon()/get_favicon_version() locally. */
};

inline void put_u32(std::string& out, uint32_t v) {
  char b[4] = {(char)(v & 0xff), (char)((v >> 8) & 0xff), (char)((v >> 16) & 0xff),
               (char)((v >> 24) & 0xff)};
  out.append(b, 4);
}
inline void put_i32(std::string& out, int32_t v) { put_u32(out, (uint32_t)v); }
inline void put_u64(std::string& out, uint64_t v) {
  char b[8];
  for (int i = 0; i < 8; i++) b[i] = (char)((v >> (i * 8)) & 0xff);
  out.append(b, 8);
}
inline void put_i64(std::string& out, int64_t v) { put_u64(out, (uint64_t)v); }
inline void put_f64(std::string& out, double v) {
  uint64_t u;
  memcpy(&u, &v, 8);
  put_u64(out, u);
}
inline void put_f32(std::string& out, float v) {
  uint32_t u;
  memcpy(&u, &v, 4);
  put_u32(out, u);
}
inline void put_str(std::string& out, const std::string& s) {
  put_u32(out, (uint32_t)s.size());
  out.append(s);
}
inline std::string frame_header(uint32_t type, uint32_t len) {
  std::string h;
  put_u32(h, type);
  put_u32(h, len);
  return h;
}

struct PayloadReader {
  const uint8_t* p = nullptr;
  size_t n = 0, off = 0;
  PayloadReader() = default;
  PayloadReader(const uint8_t* ptr, size_t len) : p(ptr), n(len) {}
  explicit PayloadReader(const std::string& s)
      : p((const uint8_t*)s.data()), n(s.size()) {}
  bool u32(uint32_t& v) {
    if (off > n || n - off < 4) return false;
    v = (uint32_t)p[off] | ((uint32_t)p[off + 1] << 8) | ((uint32_t)p[off + 2] << 16) |
        ((uint32_t)p[off + 3] << 24);
    off += 4;
    return true;
  }
  bool i32(int32_t& v) { uint32_t u; if (!u32(u)) return false; memcpy(&v, &u, 4); return true; }
  bool u64(uint64_t& v) {
    if (off > n || n - off < 8) return false;
    v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)p[off + i] << (i * 8);
    off += 8;
    return true;
  }
  bool i64(int64_t& v) { uint64_t u; if (!u64(u)) return false; memcpy(&v, &u, 8); return true; }
  bool f32(float& v) { uint32_t u; if (!u32(u)) return false; memcpy(&v, &u, 4); return true; }
  bool f64(double& v) { uint64_t u; if (!u64(u)) return false; memcpy(&v, &u, 8); return true; }
  bool str(std::string& out) {
    uint32_t len;
    if (!u32(len) || off > n || (size_t)len > n - off) return false;
    out.assign((const char*)p + off, len);
    off += len;
    return true;
  }
  bool bytes(size_t count, const uint8_t*& out) {
    if (off > n || count > n - off) return false;
    out = p + off;
    off += count;
    return true;
  }
  size_t remaining() const { return n - off; }
};

/* Debug switch: the host's --debug flag is propagated to
 * tab child processes via the SQUARE_DEBUG environment variable and an
 * explicit --debug argv entry. Verbose tracing (per-tab ticks, reader
 * heartbeats, load traces, engine DEBUG logs) is gated on this; errors
 * and necessary lifecycle lines (spawn failure, tab died) always print. */
inline bool sq_debug_enabled() {
  static const bool on = []() {
    const char* e = getenv("SQUARE_DEBUG");
    return e && *e && !(e[0] == '0' && e[1] == '\0');
  }();
  return on;
}

} /* namespace tabipc */

/* Host-side 10-second debug telemetry report (app/remote_instance.cpp). */
void square_telemetry_tick();

#endif /* SQUARE_TAB_IPC_H */

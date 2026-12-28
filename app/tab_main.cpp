/* Square_tab_process: per-tab engine process. The browser host spawns one of these
 * per tab; it owns exactly one square_instance (the real libsquare engine)
 * and talks to the host over stdin/stdout pipes using tab_ipc.h framing. */

// Copyright @2026 Square Project (by cristif4in)

#include "square.h"
#include "../src/square_platform_internal.h"
#include "tab_ipc.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#  include <fcntl.h> /* _O_BINARY for _setmode below */
#  include <io.h>
#  include <windows.h>
#else
#  include <csignal>
#  include <poll.h>
#  include <unistd.h>
#endif

using namespace tabipc;

static bool write_all_out(const void* buf, size_t n) {
  const char* p = (const char*)buf;
  size_t done = 0;
#ifdef _WIN32
  HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
  while (done < n) {
    DWORD w = 0;
    if (!WriteFile(h, p + done, (DWORD)(n - done), &w, nullptr) || w == 0) return false;
    done += w;
  }
#else
  while (done < n) {
    ssize_t w = ::write(STDOUT_FILENO, p + done, n - done);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return false;
    done += (size_t)w;
  }
#endif
  return true;
}

static bool read_exact_in(void* buf, size_t n) {
  char* p = (char*)buf;
  size_t done = 0;
#ifdef _WIN32
  HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
  while (done < n) {
    DWORD r = 0;
    if (!ReadFile(h, p + done, (DWORD)(n - done), &r, nullptr) || r == 0) return false;
    done += r;
  }
#else
  while (done < n) {
    ssize_t r = ::read(STDIN_FILENO, p + done, n - done);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;
    done += (size_t)r;
  }
#endif
  return true;
}

static std::mutex g_write_mtx;
static bool send_msg(uint32_t type, const std::string& payload) {
  std::lock_guard<std::mutex> lk(g_write_mtx);
  std::string frame = frame_header(type, (uint32_t)payload.size());
  frame += payload;
  return write_all_out(frame.data(), frame.size());
}

static void log_cb_fwd(void*, int level, const char* msg) {
  std::string pl;
  put_i32(pl, level);
  put_str(pl, msg ? msg : "");
  send_msg(MSG_LOG, pl);
}

static void state_cb(void*, int state, float progress, const char* info) {
  std::string pl;
  put_i32(pl, state);
  put_f32(pl, progress);
  put_str(pl, info ? info : "");
  send_msg(MSG_STATE, pl);
}

struct Item { uint32_t type; std::string payload; };

int main(int argc, char** argv) {
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--debug") == 0) {
#ifdef _WIN32
      _putenv("SQUARE_DEBUG=1");
#else
      setenv("SQUARE_DEBUG", "1", 1);
#endif
    }
  }
#ifdef _WIN32
  _setmode(_fileno(stdin), _O_BINARY);
  _setmode(_fileno(stdout), _O_BINARY);
#else
  signal(SIGPIPE, SIG_IGN);
#endif

  if (sq_debug_enabled()) { fprintf(stderr, "[tab_process] starting\n"); fflush(stderr); }
  square_instance* inst = square_create();
  if (!inst) { fprintf(stderr, "[tab_process] square_create failed\n"); return 1; }
  square_set_state_callback(inst, state_cb, nullptr);
  square_set_log_callback(inst, log_cb_fwd, nullptr);
  if (sq_debug_enabled()) { fprintf(stderr, "[tab_process] engine created, entering command loop\n"); fflush(stderr); }

  std::mutex q_mtx;
  std::condition_variable q_cv;
  std::deque<Item> queue;
  std::atomic<bool> eof{false};
  std::thread reader([&]() {
    for (;;) {
      uint8_t hdr[8];
      if (!read_exact_in(hdr, 8)) break;
      uint32_t type = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) |
                      ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
      uint32_t len = (uint32_t)hdr[4] | ((uint32_t)hdr[5] << 8) |
                     ((uint32_t)hdr[6] << 16) | ((uint32_t)hdr[7] << 24);
      if (len > kMaxIpcPayloadBytes) break;
      std::string payload(len, '\0');
      if (len && !read_exact_in(&payload[0], len)) break;
      {
        std::lock_guard<std::mutex> lk(q_mtx);
        queue.push_back(Item{type, std::move(payload)});
      }
      q_cv.notify_one();
    }
    eof = true;
    q_cv.notify_all();
  });

  /* Off-loop workers: the command loop must never block on engine locks. */
  std::atomic<bool> poll_stop{false}, stop_sync{false};
  std::atomic<long> tick_meta{0}; /* declared here: the poller thread below increments it */
  std::mutex sync_mtx;
  std::condition_variable sync_cv;
  std::deque<Item> sync_queue;
  std::thread poller([&]() {
    int last_state = -99, last_pw = -1, last_ph = -1, last_scroll = -99, last_threads = -1;
    std::string last_title("\x01"), last_url("\x01"), last_scale("\x01");
    int last_lw = -1, last_lh = -1;
    float last_hidpi = -1, last_pzoom = -1, last_dpr = -1;
    square_visual_viewport last_vv{};
    bool last_vv_valid = false;
    uint64_t last_fver = UINT64_MAX; /* sentinel: push the favicon state once on the first tick */
    int stats_ticks = 0;
    while (!poll_stop.load()) {
      int state = square_get_state(inst);
      if (poll_stop.load()) break;
      const char* t = square_get_title(inst);
      if (poll_stop.load()) break;
      std::string title = t ? t : "";
      const char* u = square_get_url(inst);
      if (poll_stop.load()) break;
      std::string url = u ? u : "";
      int pw = 0, ph = 0;
      square_get_page_size(inst, &pw, &ph);
      if (poll_stop.load()) break;
      int scroll = square_get_scroll(inst);
      int threads = square_get_thread_count(inst);
      int lw = 0, lh = 0;
      square_get_viewport(inst, &lw, &lh);
      float hidpi = square_get_hidpi_scale_factor(inst);
      float pzoom = square_get_page_zoom(inst);
      float dpr = square_get_device_pixel_ratio(inst);
      square_visual_viewport vv{};
      square_get_visual_viewport(inst, &vv);
      auto fdiff = [](float a, float b) {
        return !(a - b < 1e-4f && b - a < 1e-4f);
      };
      bool vv_changed = !last_vv_valid ||
          fdiff(vv.offset_left, last_vv.offset_left) ||
          fdiff(vv.offset_top, last_vv.offset_top) ||
          fdiff(vv.width, last_vv.width) || fdiff(vv.height, last_vv.height) ||
          fdiff(vv.page_left, last_vv.page_left) || fdiff(vv.page_top, last_vv.page_top) ||
          fdiff(vv.scale, last_vv.scale) ||
          fdiff(vv.device_pixel_ratio, last_vv.device_pixel_ratio);
      if (state != last_state || title != last_title || url != last_url ||
          pw != last_pw || ph != last_ph || scroll != last_scroll || threads != last_threads ||
          lw != last_lw || lh != last_lh || fdiff(hidpi, last_hidpi) ||
          fdiff(pzoom, last_pzoom) || fdiff(dpr, last_dpr) || vv_changed) {
        last_state = state; last_title = title; last_url = url;
        last_pw = pw; last_ph = ph; last_scroll = scroll; last_threads = threads;
        last_lw = lw; last_lh = lh; last_hidpi = hidpi; last_pzoom = pzoom; last_dpr = dpr;
        last_vv = vv; last_vv_valid = true;
        std::string pl;
        put_i32(pl, state); put_i32(pl, pw); put_i32(pl, ph);
        put_i32(pl, scroll); put_i32(pl, threads);
        put_str(pl, title); put_str(pl, url);
        put_i32(pl, lw); put_i32(pl, lh);
        put_f32(pl, hidpi); put_f32(pl, pzoom); put_f32(pl, dpr);
        put_f32(pl, vv.offset_left); put_f32(pl, vv.offset_top);
        put_f32(pl, vv.width); put_f32(pl, vv.height);
        put_f32(pl, vv.page_left); put_f32(pl, vv.page_top);
        put_f32(pl, vv.scale); put_f32(pl, vv.device_pixel_ratio);
        tick_meta++;
        send_msg(MSG_META, pl);
      }
      if (poll_stop.load()) break;
      const char* sc = square_get_setting(inst, "ui.scale");
      std::string scs = sc ? sc : "";
      if (scs != last_scale) {
        last_scale = scs;
        std::string pl;
        put_str(pl, "ui.scale");
        put_str(pl, scs);
        send_msg(MSG_SETTING, pl);
      }
      /* Favicon: mirror the engine icon to the host only when its version
       * changed (the host serves get_favicon()/get_favicon_version() from
       * this cache; w=h=0 with no pixels means absent/cleared). */
      uint64_t fver = get_favicon_version(inst);
      if (fver != last_fver) {
        last_fver = fver;
        int fw = 0, fh = 0;
        std::vector<uint8_t> pix;
        int need = get_favicon(inst, nullptr, 0, &fw, &fh);
        if (need > 0 && fw > 0 && fh > 0 &&
            (uint64_t)fw * (uint64_t)fh * 4u == (uint64_t)need) {
          pix.assign((size_t)need, 0);
          int got = get_favicon(inst, pix.data(), (size_t)need, &fw, &fh);
          if (got != need) { pix.clear(); fw = fh = 0; }
        } else {
          pix.clear();
          fw = fh = 0;
        }
        std::string fpl;
        fpl.reserve(12 + pix.size());
        put_u64(fpl, fver); put_i32(fpl, fw); put_i32(fpl, fh);
        fpl.append((const char*)pix.data(), pix.size());
        send_msg(MSG_FAVICON, fpl);
      }
      if (sq_debug_enabled() && ++stats_ticks >= 10) {
        stats_ticks = 0;
        square_debug_stats st;
        square_get_debug_stats(inst, &st);
        std::string pl;
        put_u64(pl, st.nav_gen);
        put_u64(pl, st.frames_painted);
        put_u64(pl, st.frame_time_us);
        put_u64(pl, st.frame_time_max_us);
        put_u64(pl, st.layout_time_us);
        put_u64(pl, st.paint_time_us);
        put_u64(pl, st.js_time_us);
        put_u64(pl, st.html_parse_us);
        put_u64(pl, st.css_parse_us);
        put_u64(pl, st.html_bytes_parsed);
        put_u64(pl, st.css_bytes_parsed);
        put_i32(pl, st.dom_nodes);
        put_i32(pl, st.dom_elements);
        put_u64(pl, st.doc_loaded_us);
        put_u64(pl, st.parsed_us);
        put_u64(pl, st.styles_us);
        put_u64(pl, st.first_paint_us);
        put_u64(pl, st.dcl_us);
        put_u64(pl, st.load_us);
        put_u64(pl, st.ready_us);
        send_msg(MSG_STATS, pl);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  });
  std::thread sync_worker([&]() {
    for (;;) {
      Item it;
      {
        std::unique_lock<std::mutex> lk(sync_mtx);
        sync_cv.wait(lk, [&]() { return stop_sync.load() || !sync_queue.empty(); });
        if (stop_sync.load() && sync_queue.empty()) break;
        it = std::move(sync_queue.front());
        sync_queue.pop_front();
      }
      if (stop_sync.load()) break;
      PayloadReader r(it.payload);
      uint32_t seq = 0;
      int32_t iv = 0;
      float fx = 0, fy = 0;
      std::string s1;
      auto reply = [&](int v) {
        std::string pl;
        put_u32(pl, seq);
        put_i32(pl, v);
        send_msg(MSG_RESULT, pl);
      };
      switch (it.type) {
        case CMD_CLICK: {
          int32_t btn = 0;
          if (r.u32(seq) && r.f32(fx) && r.f32(fy) && r.i32(btn))
            reply(square_send_click(inst, fx, fy, btn));
          break;
        }
        case CMD_KEY: {
          int32_t vk = 0, down = 0, mods = 0;
          if (r.u32(seq) && r.i32(vk) && r.i32(down) && r.i32(mods))
            reply(square_send_key(inst, vk, down, mods));
          break;
        }
        case CMD_FOCUS_NEXT:
          if (r.u32(seq) && r.i32(iv)) reply(square_focus_next(inst, iv));
          break;
        case CMD_CURSOR_AT:
          if (r.u32(seq) && r.f32(fx) && r.f32(fy)) reply(square_cursor_at(inst, fx, fy));
          break;
        case CMD_SCROLLBAR_HIT:
          if (r.u32(seq) && r.i32(iv)) reply(square_scrollbar_hit(inst, iv));
          break;
        case CMD_SCROLLBAR_DRAG:
          if (r.u32(seq) && r.i32(iv)) reply(square_scrollbar_drag(inst, iv));
          break;
        case CMD_PINCH_PAN: {
          float dx = 0, dy = 0, rx = 0, ry = 0;
          if (r.u32(seq) && r.f32(dx) && r.f32(dy)) {
            square_pinch_pan(inst, dx, dy, &rx, &ry);
            std::string pl;
            put_u32(pl, seq);
            put_i32(pl, 0);
            put_f32(pl, rx);
            put_f32(pl, ry);
            send_msg(MSG_RESULT, pl);
          }
          break;
        }
        case CMD_SAVE_PNG: {
          int32_t full = 0;
          if (r.u32(seq) && r.i32(full) && r.str(s1))
            reply(square_save_png(inst, s1.c_str(), full));
          break;
        }
        default:
          break;
      }
    }
  });

  int vw = 1280, vh = 800;
  square_set_viewport(inst, vw, vh);
  std::vector<uint8_t> frame_buf((size_t)vw * vh * 4, 0);
  uint64_t last_frame_version = UINT64_MAX;
  bool active = true, shutdown = false;
  std::chrono::steady_clock::time_point last_pointer_cmd{};

  std::atomic<long> tick_iters{0}, tick_items{0}, tick_frames{0}; /* tick_meta declared above */
  size_t last_drain = 0;
  while (!eof.load() && !shutdown) {
    if (sq_debug_enabled() && ++tick_iters % 313 == 0) { /* ~5s at the 16ms loop cadence */
      int st = square_get_state(inst);
      const char* tt = square_get_title(inst);
      const char* uu = square_get_url(inst);
      std::string title = tt ? tt : "", url = uu ? uu : "";
      fprintf(stderr, "[tab_process] tick iters=%ld items=%ld meta=%ld frames=%ld active=%d last_drain=%zu state=%d title=%.40s url=%.60s\n",
              (long)tick_iters.load(), (long)tick_items.load(), (long)tick_meta.load(), (long)tick_frames.load(), active ? 1 : 0, last_drain,
              st, title.c_str(), url.c_str());
      fflush(stderr);
    }
    {
      std::unique_lock<std::mutex> lk(q_mtx);
      /* While the pointer is active, poll the frame version quickly so the
       * updated :hover frame is sent as soon as the engine paints it. */
      int wait_ms = 16;
      auto now_tp = std::chrono::steady_clock::now();
      if (active && last_pointer_cmd.time_since_epoch().count() != 0 &&
          now_tp - last_pointer_cmd < std::chrono::milliseconds(150))
        wait_ms = 2;
      q_cv.wait_for(lk, std::chrono::milliseconds(wait_ms),
                    [&]() { return !queue.empty() || eof.load(); });
    }
    std::deque<Item> items;
    {
      std::lock_guard<std::mutex> lk(q_mtx);
      items.swap(queue);
    }
    tick_items += (long)items.size();
    last_drain = items.size();
    for (auto& it : items) {
      PayloadReader r(it.payload);
      uint32_t seq = 0;
      int32_t iv = 0;
      float fx = 0, fy = 0;
      std::string s1, s2;
      auto reply = [&](int v) {
        std::string pl;
        put_u32(pl, seq);
        put_i32(pl, v);
        send_msg(MSG_RESULT, pl);
      };
      if (it.type == CMD_CLICK || it.type == CMD_KEY || it.type == CMD_FOCUS_NEXT ||
          it.type == CMD_CURSOR_AT || it.type == CMD_SCROLLBAR_HIT ||
          it.type == CMD_SCROLLBAR_DRAG || it.type == CMD_SAVE_PNG ||
          it.type == CMD_PINCH_PAN) {
        { std::lock_guard<std::mutex> lk(sync_mtx); sync_queue.push_back(it); }
        sync_cv.notify_one();
        continue;
      }
      switch (it.type) {
        case CMD_VIEWPORT: {
          int32_t w = 0, h = 0;
          if (r.i32(w) && r.i32(h) && w > 0 && w <= 16384 && h > 0 && h <= 16384 &&
              (uint64_t)(uint32_t)w * (uint64_t)(uint32_t)h * 4u <=
                  kMaxIpcPayloadBytes - kFramePayloadHeaderBytes) {
            vw = w; vh = h;
            square_set_viewport(inst, vw, vh);
            frame_buf.assign((size_t)vw * vh * 4, 0);
            last_frame_version = UINT64_MAX;
          }
          break;
        }
        case CMD_LOAD_URL:
          if (r.str(s1)) square_load_url(inst, s1.c_str());
          break;
        case CMD_LOAD_HTML:
          if (r.str(s1) && r.str(s2)) square_load_html(inst, s2.c_str(), s1.c_str());
          break;
        case CMD_STOP: square_stop(inst); break;
        case CMD_SCROLL:
          if (r.i32(iv)) square_set_scroll(inst, iv);
          break;
        case CMD_MOUSE_MOVE:
          if (r.f32(fx) && r.f32(fy)) {
            square_send_mouse_move(inst, fx, fy);
            last_pointer_cmd = std::chrono::steady_clock::now();
          }
          break;
        case CMD_MOUSE_DOWN: {
          int32_t btn = 0;
          if (r.f32(fx) && r.f32(fy) && r.i32(btn)) square_send_mouse_down(inst, fx, fy, btn);
          break;
        }
        case CMD_MOUSE_LEAVE:
          square_send_mouse_leave(inst);
          last_pointer_cmd = std::chrono::steady_clock::now();
          break;
        case CMD_SET_UA:
          if (r.str(s1)) square_set_user_agent(inst, s1.c_str());
          break;
        case CMD_SET_SETTING:
          if (r.str(s1) && r.str(s2)) square_set_setting(inst, s1.c_str(), s2.c_str());
          break;
        case CMD_SET_HIDPI:
          if (r.f32(fx)) square_set_hidpi_scale_factor(inst, fx);
          break;
        case CMD_SET_PAGE_ZOOM:
          if (r.f32(fx)) square_set_page_zoom(inst, fx);
          break;
        case CMD_PINCH_ZOOM: {
          float zoom = 0, cx = 0, cy = 0;
          if (r.f32(zoom) && r.f32(cx) && r.f32(cy))
            square_set_pinch_zoom(inst, zoom, cx, cy);
          break;
        }
        case CMD_PINCH_ZOOM_BY: {
          float mag = 0, cx = 0, cy = 0;
          if (r.f32(mag) && r.f32(cx) && r.f32(cy))
            square_pinch_zoom_by(inst, mag, cx, cy);
          break;
        }
        case CMD_PINCH_RESET:
          square_reset_pinch_zoom(inst);
          break;
        case CMD_ACTIVE:
          if (r.i32(iv)) active = iv != 0;
          break;
        case CMD_SHUTDOWN:
          shutdown = true;
          break;
        default:
          break;
      }
      if (shutdown) break;
    }
    if (shutdown || eof.load()) break;

    if (active && !frame_buf.empty()) {
      uint64_t version = sqrl::square_frame_version(inst);
      if (version != last_frame_version &&
          square_render_bgra(inst, frame_buf.data(), vw * 4, vh) == 1) {
        uint64_t copied_version = sqrl::square_frame_version(inst);
        while (copied_version != version &&
               square_render_bgra(inst, frame_buf.data(), vw * 4, vh) == 1) {
          version = copied_version;
          copied_version = sqrl::square_frame_version(inst);
        }
        std::string pl;
        pl.reserve(12 + frame_buf.size());
        put_i32(pl, vw); put_i32(pl, vh); put_i32(pl, vw * 4);
        pl.append((const char*)frame_buf.data(), frame_buf.size());
        tick_frames++;
        send_msg(MSG_FRAME, pl);
        last_frame_version = version;
      }
    }
  }

  poll_stop = true;
  stop_sync = true;
  sync_cv.notify_all();
  square_destroy(inst);
  if (poller.joinable()) poller.join();
  if (sync_worker.joinable()) sync_worker.join();
  if (reader.joinable()) reader.join();
  return 0;
}

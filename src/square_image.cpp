#include "square_gfx_internal.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <unordered_map>
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_GIF
#define STBI_ONLY_BMP
#define STBI_ONLY_TGA
#define STB_IMAGE_STATIC
#include "../thirdparty/stb_image.h"
/* VP8 lossy + VP8L lossless + alpha, using the vendored libwebp decoder. */
#include "webp/decode.h"

namespace sqrl {

struct StoredImage {
  int w, h;
  std::vector<uint32_t> px;  /* 0xAARRGGBB */
};
static std::mutex g_img_mtx;
static std::unordered_map<int, StoredImage*> g_images;
static std::atomic<int> g_next_image_id{1};

static const int kMaxImgDim = 16384;
static const long long kMaxImgPixels = 40LL * 1024 * 1024;
static const size_t kMaxImgBytes = 64u * 1024 * 1024;
static const int kMaxSvgDepth = 128;

/* NOTE: A deeply nested tag tree can overflow the parser/renderer stack, so reject it up front. */
static bool svg_nesting_ok(const std::string& text, int max_depth) {
  int depth = 0;
  size_t i = 0, n = text.size();
  while (i < n) {
    if (text[i] != '<') { i++; continue; }
    if (i + 1 >= n) break;
    char c1 = text[i + 1];
    if (c1 == '!' || c1 == '?') {
      /* comment / doctype / PI: skip to closing '>' */
      size_t e = text.find('>', i + 2);
      if (e == std::string::npos) break;
      i = e + 1;
      continue;
    }
    bool closing = (c1 == '/');
    size_t j = i + 1 + (closing ? 1 : 0);
    char quote = 0;
    for (; j < n; j++) {
      char c = text[j];
      if (quote) { if (c == quote) quote = 0; }
      else if (c == '"' || c == '\'') quote = c;
      else if (c == '>') break;
    }
    if (j >= n) break;
    size_t k = j;
    while (k > i && (text[k - 1] == ' ' || text[k - 1] == '\t' || text[k - 1] == '\r' ||
                     text[k - 1] == '\n'))
      k--;
    bool self_closing = (k > i && text[k - 1] == '/');
    if (closing) {
      if (depth > 0) depth--;
    } else if (!self_closing) {
      depth++;
      if (depth > max_depth) return false;
    }
    i = j + 1;
  }
  return true;
}

int image_add_rgba(int w, int h, std::vector<uint8_t> rgba) {
  if (w <= 0 || h <= 0 || w > kMaxImgDim || h > kMaxImgDim) return 0;
  long long count_ll = (long long)w * (long long)h;
  if (count_ll <= 0 || count_ll > kMaxImgPixels) return 0;
  size_t count = (size_t)count_ll;
  if (rgba.size() < count * 4) return 0;
  try {
    std::unique_ptr<StoredImage> im(new StoredImage{w, h, {}});
    im->px.resize(count);
    for (size_t i = 0; i < count; i++) {
      uint8_t r = rgba[i * 4], g = rgba[i * 4 + 1], b = rgba[i * 4 + 2], a = rgba[i * 4 + 3];
      im->px[i] = ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
    }
    int id = g_next_image_id.fetch_add(1, std::memory_order_relaxed);
    if (id <= 0) return 0;
    std::lock_guard<std::mutex> lk(g_img_mtx);
    g_images.emplace(id, im.get());
    im.release();
    return id;
  } catch (...) {
    return 0;
  }
}
bool image_decode(const std::vector<uint8_t>& bytes, int* out_gfx_id, int* out_w, int* out_h) {
  if (bytes.empty() || bytes.size() > kMaxImgBytes) return false;
  try {
    int w, h, comp;
    /* decompression-bomb guard: check the declared size before allocating. A
     * tiny file can claim huge dimensions and exhaust memory on decode. */
    {
      int pw = 0, ph = 0;
      bool webp = bytes.size() >= 12 && memcmp(bytes.data(), "RIFF", 4) == 0 &&
                  memcmp(bytes.data() + 8, "WEBP", 4) == 0;
      if (webp) {
        if (!WebPGetInfo(bytes.data(), bytes.size(), &pw, &ph)) return false;
      } else if (bytes.size() <= (size_t)0x7fffffff) {
        int pc = 0;
        stbi_info_from_memory(bytes.data(), (int)bytes.size(), &pw, &ph, &pc);
      }
      if (pw > 0 && ph > 0) {
        if (pw > kMaxImgDim || ph > kMaxImgDim || (long long)pw * ph > kMaxImgPixels) {
          engine_log(2, "[img-decode] rejected %dx%d (too large)", pw, ph);
          return false;
        }
      }
    }
    if (bytes.size() >= 12)
      engine_log(1, "[img-decode] %zu bytes head %02x %02x %02x %02x", bytes.size(), bytes[0],
                 bytes[1], bytes[2], bytes[3]);

    if (bytes.size() >= 12 && memcmp(bytes.data(), "RIFF", 4) == 0 &&
        memcmp(bytes.data() + 8, "WEBP", 4) == 0) {
      int wp_w = 0, wp_h = 0;
      uint8_t* rgba = WebPDecodeRGBA(bytes.data(), bytes.size(), &wp_w, &wp_h);
      if (rgba) {
        if (wp_w <= 0 || wp_h <= 0 || wp_w > kMaxImgDim || wp_h > kMaxImgDim ||
            (long long)wp_w * wp_h > kMaxImgPixels) {
          engine_log(2, "[img-decode] FAIL: webp dimensions %dx%d out of range", wp_w, wp_h);
          WebPFree(rgba);
          return false;
        }
        engine_log(1, "[img-decode] webp ok %dx%d", wp_w, wp_h);
        std::vector<uint8_t> buf;
        try {
          size_t npx = (size_t)wp_w * (size_t)wp_h * 4;
          buf.assign(rgba, rgba + npx);
        } catch (...) {
          WebPFree(rgba);
          return false;
        }
        WebPFree(rgba);
        int id = image_add_rgba(wp_w, wp_h, std::move(buf));
        if (id <= 0) return false;
        if (out_gfx_id) *out_gfx_id = id;
        if (out_w) *out_w = wp_w;
        if (out_h) *out_h = wp_h;
        return true;
      }
      engine_log(1, "[img-decode] FAIL: webp decode error");
      return false;
    }

    if (bytes.size() >= 8 && bytes.size() < 4u * 1024 * 1024) {
      size_t scan = std::min(bytes.size(), (size_t)512);
      bool maybe_svg = false;
      for (size_t i = 0; i + 4 <= scan; i++) {
        if (memcmp(bytes.data() + i, "<svg", 4) == 0 || memcmp(bytes.data() + i, "<SVG", 4) == 0) {
          maybe_svg = true;
          break;
        }
      }
      if (maybe_svg) {
        std::string text(bytes.begin(), bytes.end());
        if (text.empty() || text.size() > 4u * 1024 * 1024 ||
            !svg_nesting_ok(text, kMaxSvgDepth)) {
          engine_log(2, "[img-decode] FAIL: svg rejected (too large or too deeply nested)");
          return false;
        }
        /* intrinsic size: width/height attrs, else viewBox */
        float iw = 0, ih = 0;
        {
          auto find_attr = [&text](const char* name, float* out) -> bool {
            size_t p = text.find(name);
            if (p == std::string::npos) return false;
            p = text.find('=', p + strlen(name));
            if (p == std::string::npos) return false;
            p = text.find('"', p);
            if (p == std::string::npos) return false;
            *out = (float)atof(text.c_str() + p + 1);
            return *out > 0 && std::isfinite(*out);
          };
          float tw = 0, th = 0;
          if (find_attr("width", &tw) && find_attr("height", &th)) {
            iw = tw;
            ih = th;
          } else {
            /* viewBox="minx miny w h" */
            size_t p = text.find("viewBox");
            if (p == std::string::npos) p = text.find("viewbox");
            if (p != std::string::npos) {
              p = text.find('=', p);
              if (p != std::string::npos) {
                p = text.find('"', p);
                if (p != std::string::npos) {
                  float x0, y0, vw2, vh2;
                  if (sscanf(text.c_str() + p + 1, "%f %f %f %f", &x0, &y0, &vw2, &vh2) == 4 ||
                      sscanf(text.c_str() + p + 1, "%f,%f,%f,%f", &x0, &y0, &vw2, &vh2) == 4) {
                    if (vw2 > 0 && vh2 > 0 && std::isfinite(vw2) && std::isfinite(vh2)) {
                      iw = vw2;
                      ih = vh2;
                    }
                  }
                }
              }
            }
          }
        }
        if (!(iw > 0) || !(ih > 0) || !std::isfinite(iw) || !std::isfinite(ih) ||
            iw > kMaxImgDim || ih > kMaxImgDim) {
          iw = 300;
          ih = 150; /* CSS replaced-element default / clamp wild sizes */
        } /* CSS replaced-element default */
        /* rasterize at 2x intrinsic (capped) for crisp downscaling */
        float zoom = 2.0f;
        while ((iw * zoom > 1024 || ih * zoom > 1024) && zoom > 1) zoom *= 0.5f;
        Surface* sv = svg_render(text, iw, ih, Color{0, 0, 0, 255}, zoom);
        if (!sv) return false;
        std::unique_ptr<Surface> sv_guard(sv);
        int sw2 = sv->w, sh2 = sv->h;
        if (sw2 <= 0 || sh2 <= 0 || sw2 > 4096 || sh2 > 4096 || !sv->pix) {
          engine_log(2, "[img-decode] FAIL: svg produced invalid %dx%d surface", sw2, sh2);
          return false;
        }
        std::vector<uint8_t> buf;
        try {
          buf.resize((size_t)sw2 * (size_t)sh2 * 4);
        } catch (...) {
          return false;
        }
        for (int y = 0; y < sh2; y++) {
          uint32_t* row = sv->row32(y);
          if (!row) continue;
          for (int x = 0; x < sw2; x++) {
            uint32_t c = row[x];
            buf[((size_t)y * sw2 + x) * 4 + 0] = (uint8_t)((c >> 16) & 255); /* R */
            buf[((size_t)y * sw2 + x) * 4 + 1] = (uint8_t)((c >> 8) & 255);  /* G */
            buf[((size_t)y * sw2 + x) * 4 + 2] = (uint8_t)(c & 255);         /* B */
            buf[((size_t)y * sw2 + x) * 4 + 3] = (uint8_t)((c >> 24) & 255); /* A */
          }
        }
        sv_guard.reset();
        engine_log(1, "[img-decode] svg ok %dx%d", sw2, sh2);
        int id = image_add_rgba(sw2, sh2, std::move(buf));
        if (id <= 0) return false;
        if (out_gfx_id) *out_gfx_id = id;
        /* the bitmap is rasterized at zoom x, but the intrinsic CSS size
         * stays the unzoomed iw/ih (layout sizes replaced elements from it) */
        if (out_w) *out_w = (int)iw;
        if (out_h) *out_h = (int)ih;
        return true;
      }
    }

    if (bytes.size() > (size_t)0x7fffffff) return false;
    unsigned char* data = stbi_load_from_memory(bytes.data(), (int)bytes.size(), &w, &h, &comp, 4);
    if (!data) {
      engine_log(1, "[img-decode] FAIL: %s", stbi_failure_reason());
      return false;
    }
    if (w <= 0 || h <= 0 || w > kMaxImgDim || h > kMaxImgDim ||
        (long long)w * h > kMaxImgPixels) {
      engine_log(2, "[img-decode] FAIL: decoded dimensions %dx%d out of range", w, h);
      stbi_image_free(data);
      return false;
    }
    engine_log(1, "[img-decode] ok %dx%d first px %02x%02x%02x%02x", w, h, data[0], data[1],
               data[2], data[3]);
    std::vector<uint8_t> rgba;
    try {
      rgba.assign(data, data + (size_t)w * (size_t)h * 4);
    } catch (...) {
      stbi_image_free(data);
      return false;
    }
    stbi_image_free(data);
    int id = image_add_rgba(w, h, std::move(rgba));
    if (id <= 0) return false;
    if (out_gfx_id) *out_gfx_id = id;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return true;
  } catch (...) {
    engine_log(2, "[img-decode] FAIL: decoder exception");
    return false;
  }
}
void image_cache_clear() {
  std::lock_guard<std::mutex> lk(g_img_mtx);
  for (auto& entry : g_images) delete entry.second;
  g_images.clear();
}
bool image_get_pixels(int gfx_id, int* out_w, int* out_h, std::vector<uint8_t>* out_rgba) {
  if (gfx_id <= 0 || !out_rgba) return false;
  std::lock_guard<std::mutex> lk(g_img_mtx);
  auto it = g_images.find(gfx_id);
  if (it == g_images.end()) return false;
  const StoredImage* im = it->second;
  if (!im || im->w <= 0 || im->h <= 0 ||
      im->px.size() < (size_t)im->w * (size_t)im->h)
    return false;
  size_t count = (size_t)im->w * (size_t)im->h;
  out_rgba->resize(count * 4);
  for (size_t i = 0; i < count; i++) {
    uint32_t c = im->px[i]; /* 0xAARRGGBB */
    (*out_rgba)[i * 4 + 0] = (uint8_t)((c >> 16) & 255); /* R */
    (*out_rgba)[i * 4 + 1] = (uint8_t)((c >> 8) & 255);  /* G */
    (*out_rgba)[i * 4 + 2] = (uint8_t)(c & 255);         /* B */
    (*out_rgba)[i * 4 + 3] = (uint8_t)((c >> 24) & 255); /* A */
  }
  if (out_w) *out_w = im->w;
  if (out_h) *out_h = im->h;
  return true;
}
void image_cache_remove(int gfx_id) {
  if (gfx_id <= 0) return;
  std::lock_guard<std::mutex> lk(g_img_mtx);
  auto it = g_images.find(gfx_id);
  if (it == g_images.end()) return;
  delete it->second;
  g_images.erase(it);
}

static inline uint32_t sample_bilinear(const StoredImage& im, float fx, float fy) {
  fx = std::max(-1.f, std::min((float)im.w, fx));
  fy = std::max(-1.f, std::min((float)im.h, fy));
  int x0 = (int)floorf(fx), y0 = (int)floorf(fy);
  float tx = fx - x0, ty = fy - y0;
  auto get = [&](int x, int y) -> uint32_t {
    x = std::max(0, std::min(im.w - 1, x));
    y = std::max(0, std::min(im.h - 1, y));
    return im.px[(size_t)y * im.w + x];
  };
  uint32_t c00 = get(x0, y0), c10 = get(x0 + 1, y0), c01 = get(x0, y0 + 1), c11 = get(x0 + 1, y0 + 1);
  uint32_t out = 0;
  for (int ch = 0; ch < 4; ch++) {
    int shift = ch * 8;
    float v00 = ((c00 >> shift) & 255), v10 = ((c10 >> shift) & 255);
    float v01 = ((c01 >> shift) & 255), v11 = ((c11 >> shift) & 255);
    float v = v00 * (1 - tx) * (1 - ty) + v10 * tx * (1 - ty) + v01 * (1 - tx) * ty + v11 * tx * ty;
    out |= (uint32_t)(v + 0.5f) << shift;
  }
  return out;
}

void gfx_draw_image(Surface& s, int gfx_id, const Rect& dst, const Rect* src_crop,
                    uint8_t fit, const Rect* clip, const RoundedClip* rc, float alpha) {
  if (dst.empty() || !(dst.w > 0) || !(dst.h > 0) || !std::isfinite(dst.w) ||
      !std::isfinite(dst.h) || !std::isfinite(dst.x) || !std::isfinite(dst.y))
    return;
  /* hold the image-store lock for the whole draw: image_cache_clear() frees
   * the stored pixels on teardown, so releasing the lock before sampling
   * would leave a dangling pointer if a paint is still in flight */
  std::lock_guard<std::mutex> lk(g_img_mtx);
  StoredImage* im = nullptr;
  auto image_it = g_images.find(gfx_id);
  if (image_it != g_images.end()) im = image_it->second;
  if (!im || im->w <= 0 || im->h <= 0 || im->px.size() < (size_t)im->w * (size_t)im->h) return;
  float sx0 = 0, sy0 = 0, sw = (float)im->w, sh = (float)im->h;
  Rect draw = dst;
  Rect object_clip = dst;
  const Rect* effective_clip = clip;
  bool fit_none = false;
  if (src_crop && src_crop->w > 0 && src_crop->h > 0) {
    sx0 = src_crop->x; sy0 = src_crop->y; sw = src_crop->w; sh = src_crop->h;
    fit = 0;
  } else if (fit == 1) {
    float scale = std::max(dst.w / sw, dst.h / sh);
    if (!(scale > 0) || !std::isfinite(scale)) return;
    sx0 = (sw - dst.w / scale) / 2;
    sy0 = (sh - dst.h / scale) / 2;
    sw = dst.w / scale;
    sh = dst.h / scale;
    if (sx0 < 0) sx0 = 0;
    if (sy0 < 0) sy0 = 0;
    if (sx0 + sw > im->w) { sw = (float)im->w - sx0; }
    if (sy0 + sh > im->h) { sh = (float)im->h - sy0; }
  } else if (fit == 2) {
    float scale = std::min(dst.w / sw, dst.h / sh);
    draw.w = sw * scale;
    draw.h = sh * scale;
    draw.x = dst.x + (dst.w - draw.w) * 0.5f;
    draw.y = dst.y + (dst.h - draw.h) * 0.5f;
  } else if (fit == 3) {
    fit_none = true;
    draw.w = sw;
    draw.h = sh;
    draw.x = dst.x + (dst.w - draw.w) * 0.5f;
    draw.y = dst.y + (dst.h - draw.h) * 0.5f;
    float clip_x = clip ? clip->x : dst.x;
    float clip_y = clip ? clip->y : dst.y;
    float clip_x1 = clip ? clip->x + clip->w : dst.x + dst.w;
    float clip_y1 = clip ? clip->y + clip->h : dst.y + dst.h;
    float x0 = std::max(dst.x, clip_x);
    float y0 = std::max(dst.y, clip_y);
    float x1 = std::min(dst.x + dst.w, clip_x1);
    float y1 = std::min(dst.y + dst.h, clip_y1);
    object_clip = {x0, y0, std::max(0.f, x1 - x0), std::max(0.f, y1 - y0)};
    effective_clip = &object_clip;
  }
  if (!(sw > 0) || !(sh > 0) || !(draw.w > 0) || !(draw.h > 0) || !std::isfinite(sw) ||
      !std::isfinite(sh) || !std::isfinite(draw.w) || !std::isfinite(draw.h) ||
      !std::isfinite(draw.x) || !std::isfinite(draw.y))
    return;
  if (s.hybrid_gpu_active && !s.hybrid_cpu_synced) {
    bool source_valid = sx0 >= 0 && sy0 >= 0 && sx0 + sw <= (float)im->w &&
                        sy0 + sh <= (float)im->h;
    if ((!rc || !rc->active) && source_valid && s.renderer &&
        s.renderer->draw_image_pixels(&s, im->w, im->h,
                                      (const uint8_t*)im->px.data(),
                                      {sx0, sy0, sw, sh}, draw, effective_clip,
                                      alpha)) return;
    if (s.renderer) s.renderer->flush_to_cpu(&s);
    s.hybrid_gpu_active = false;
    s.hybrid_cpu_synced = true;
  }
  int x0, y0, x1, y1;
  bounds_intersect(draw, effective_clip, &x0, &y0, &x1, &y1, s);
  for (int y = y0; y < y1; y++) {
    uint32_t* row = s.row32(y);
    if (!row) continue;
    float py = y + 0.5f;
    float fy = sy0 + (py - draw.y) * sh / draw.h;
    for (int x = x0; x < x1; x++) {
      float px = x + 0.5f;
      float cov = clip_cov(px, py, effective_clip, rc);
      if (cov <= 0) continue;
      float fx = sx0 + (px - draw.x) * sw / draw.w;
      if (fit_none && (fx < 0 || fy < 0 || fx >= (float)im->w || fy >= (float)im->h)) continue;
      uint32_t sc = sample_bilinear(*im, fx, fy);
      uint32_t src = scale_alpha(sc, alpha * cov);
      row[x] = blend_src_over(row[x], src);
    }
  }
}

} /* namespace sqrl */

/* SVG rasterization backend: LunaSVG + PlutoVG (vendored under
 * thirdparty/svg; compiled from source by the project's build scripts,
 * not through LunaSVG's own CMake/meson build).
 *
 * This replaces the previous hand-written SVG renderer. The entry point
 * keeps its old signature -- serialized SVG text plus a target box in,
 * a fresh ARGB Surface out -- so every caller (inline <svg> painting,
 * CSS background SVGs, <img> decoding) is unchanged. Inline markup
 * arrives via serialize_html(), which emits the parser's canonical SVG
 * tag/attribute casing (viewBox, clipPath, ...), as LunaSVG expects.
 */
#include "square_gfx_internal.h"

#ifndef LUNASVG_BUILD_STATIC
#define LUNASVG_BUILD_STATIC 1
#endif
#include "../thirdparty/svg/include/lunasvg.h"

#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <string>

namespace sqrl {
namespace {

/* Guard against hostile SVG markup: reject oversized documents and deeply
 * nested element trees before handing them to LunaSVG's recursive parser. */
bool svg_text_ok(const std::string& text, int max_depth) {
  if (text.empty() || text.size() > 4u * 1024 * 1024) return false;
  int depth = 0;
  size_t i = 0, n = text.size();
  while (i < n) {
    if (text[i] != '<') { i++; continue; }
    if (i + 1 >= n) break;
    char c1 = text[i + 1];
    if (c1 == '!' || c1 == '?') {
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

/* LunaSVG has no notion of an external currentColor, so seed the root
 * element's `color` presentation attribute with the caller's color
 * (unless the root already carries one). */
std::string with_root_color(const std::string& text, Color cc) {
  std::string low;
  low.resize(text.size());
  for (size_t i = 0; i < text.size(); i++)
    low[i] = (char)tolower((unsigned char)text[i]);
  size_t p = low.find("<svg");
  if (p == std::string::npos) return text;
  size_t e = p + 4;
  bool in_q = false;
  char q = 0;
  for (; e < text.size(); e++) {
    char c = text[e];
    if (in_q) { if (c == q) in_q = false; }
    else if (c == '"' || c == '\'') { in_q = true; q = c; }
    else if (c == '>') break;
  }
  if (e >= text.size()) return text;
  /* an existing color= attribute (preceded by whitespace) wins */
  for (size_t i = p + 4; i + 6 <= e; i++) {
    if (low.compare(i, 6, "color=") == 0) {
      char prev = low[i - 1];
      if (prev == ' ' || prev == '\t' || prev == '\n' || prev == '\r') return text;
    }
  }
  char buf[64];
  snprintf(buf, sizeof(buf), " color=\"rgb(%d,%d,%d)\"", cc.r, cc.g, cc.b);
  size_t insert = e;
  if (insert > p && text[insert - 1] == '/') insert--; /* self-closed root */
  std::string out = text;
  out.insert(insert, buf);
  return out;
}

} /* namespace */

Surface* svg_render(const std::string& svg_text, float w, float h, Color current_color, float zoom) {
  if (!(w > 0) || !(h > 0) || !std::isfinite(w) || !std::isfinite(h)) return nullptr;
  if (!svg_text_ok(svg_text, 128)) return nullptr;
  float z = (zoom > 0 && std::isfinite(zoom)) ? zoom : 1;
  float twf = w * z, thf = h * z;
  if (!std::isfinite(twf) || !std::isfinite(thf) || twf <= 0 || thf <= 0) return nullptr;
  for (int guard = 0; (twf > 4096.f || thf > 4096.f) && guard < 64; guard++) {
    twf *= 0.5f;
    thf *= 0.5f;
  }
  int tw = (int)ceilf(std::min(twf, 4096.f));
  int th = (int)ceilf(std::min(thf, 4096.f));
  tw = std::max(1, std::min(4096, tw));
  th = std::max(1, std::min(4096, th));
  try {
    std::string text = with_root_color(svg_text, current_color);
    auto doc = lunasvg::Document::loadFromData(text.data(), text.size());
    if (!doc) return nullptr;
    lunasvg::Bitmap bmp = doc->renderToBitmap(tw, th);
    if (bmp.isNull()) return nullptr;
    int bw = bmp.width(), bh = bmp.height();
    if (bw <= 0 || bh <= 0 || bw > 4096 || bh > 4096) return nullptr;
    const uint8_t* src = bmp.data();
    int stride = bmp.stride();
    if (!src || stride < bw * 4) return nullptr;
    Surface* out = new Surface();
    out->alloc(bw, bh);
    if (!out->pix) {
      out->free_pix();
      delete out;
      return nullptr;
    }
    /* LunaSVG bitmaps are ARGB32 premultiplied, the same uint32 layout our
     * surfaces and blend helpers use; copy row by row honoring the stride */
    for (int y = 0; y < bh; y++) {
      uint32_t* dst = out->row32(y);
      if (!dst) continue;
      memcpy(dst, src + (size_t)y * stride, (size_t)bw * sizeof(uint32_t));
    }
    return out;
  } catch (...) {
    return nullptr;
  }
}

} /* namespace sqrl */

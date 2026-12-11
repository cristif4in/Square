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
  if (w <= 0 || h <= 0) return nullptr;
  float z = zoom > 0 ? zoom : 1;
  int tw = (int)ceilf(w * z), th = (int)ceilf(h * z);
  while ((tw > 4096 || th > 4096) && tw > 1 && th > 1) { tw /= 2; th /= 2; }
  tw = std::max(1, tw);
  th = std::max(1, th);
  std::string text = with_root_color(svg_text, current_color);
  auto doc = lunasvg::Document::loadFromData(text.data(), text.size());
  if (!doc) return nullptr;
  lunasvg::Bitmap bmp = doc->renderToBitmap(tw, th);
  if (bmp.isNull()) return nullptr;
  Surface* out = new Surface();
  out->alloc(bmp.width(), bmp.height());
  /* LunaSVG bitmaps are ARGB32 premultiplied, the same uint32 layout our
   * surfaces and blend helpers use; copy row by row honoring the stride */
  const uint8_t* src = bmp.data();
  int stride = bmp.stride();
  for (int y = 0; y < bmp.height(); y++)
    memcpy(out->row32(y), src + (size_t)y * stride, (size_t)bmp.width() * sizeof(uint32_t));
  return out;
}

} /* namespace sqrl */

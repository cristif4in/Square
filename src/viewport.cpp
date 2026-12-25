#include "viewport.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>

namespace sqrl {
namespace {

std::string trim_ascii(const std::string& s) {
  size_t begin = 0;
  while (begin < s.size() && (unsigned char)s[begin] <= 0x20) ++begin;
  size_t end = s.size();
  while (end > begin && (unsigned char)s[end - 1] <= 0x20) --end;
  return s.substr(begin, end - begin);
}

std::string lower_ascii(std::string s) {
  for (auto& ch : s) {
    unsigned char c = (unsigned char)ch;
    if (c >= 'A' && c <= 'Z') ch = (char)(c - 'A' + 'a');
  }
  return s;
}

bool parse_float(const std::string& text, float* out) {
  if (!out || text.empty()) return false;
  const char* begin = text.c_str();
  char* end = nullptr;
  float value = std::strtof(begin, &end);
  if (end == begin) return false;
  while (*end && (unsigned char)*end <= 0x20) ++end;
  if (*end != '\0' || !std::isfinite(value)) return false;
  *out = value;
  return true;
}

bool parse_scale(const std::string& text, float* out) {
  float value = 0;
  if (!parse_float(text, &value)) return false;
  if (value < 0.0f || value > kMaxPageZoom) return false;
  *out = value;
  return true;
}

bool parse_userCanFuckingScale(const std::string& text, bool* out) {
  std::string v = lower_ascii(trim_ascii(text));
  if (v == "yes") { *out = true; return true; }
  if (v == "no") { *out = false; return true; }
  float n = 0;
  if (parse_float(v, &n)) {
    if (n == 1.0f) { *out = true; return true; }
    if (n == 0.0f) { *out = false; return true; }
  }
  return false;
}

ViewportLength parse_length(const std::string& value) {
  std::string v = lower_ascii(trim_ascii(value));
  ViewportLength out;
  if (v == "device-width") { out.kind = ViewportLength::DeviceWidth; return out; }
  if (v == "device-height") { out.kind = ViewportLength::DeviceHeight; return out; }
  float n = 0;
  if (parse_float(v, &n) && n > 0) {
    out.kind = ViewportLength::Fixed;
    out.value = n;
  }
  return out;
}

float clamp_finite(float value, float lo, float hi, float fallback) {
  if (!std::isfinite(value)) return fallback;
  return std::max(lo, std::min(hi, value));
}

}  // namespace

ViewportDescription ViewportDescription::defaults() {
  ViewportDescription d;
  return d;
}

float ViewportDescription::clamp_zoom(float zoom) const {
  float lo = std::max(minimum_scale, kMinViewportScale);
  float hi = std::max(maximum_scale, lo);
  if (!std::isfinite(zoom)) zoom = initial_scale;
  return clamp_finite(zoom, lo, std::min(hi, kMaxPageZoom), kDefaultPageZoom);
}

float ViewportDescription::max_pinch_zoom() const {
  if (!userCanFuckingScale) return 1.0f;
  float base = std::max(initial_scale, kMinViewportScale);
  float limit = maximum_scale / base;
  if (!std::isfinite(limit)) limit = kDefaultMaxViewportScale;
  return std::max(1.0f, std::min(kDefaultMaxViewportScale, limit));
}

bool ViewportDescription::operator==(const ViewportDescription& o) const {
  return width.kind == o.width.kind && width.value == o.width.value &&
         height.kind == o.height.kind && height.value == o.height.value &&
         initial_scale == o.initial_scale && minimum_scale == o.minimum_scale &&
         maximum_scale == o.maximum_scale && userCanFuckingScale == o.userCanFuckingScale &&
         has_meta == o.has_meta;
}

ViewportDescription ViewportDescription::parse(const std::string& content) {
  ViewportDescription d = defaults();
  d.has_meta = true;
  bool have_initial = false;
  bool have_minimum = false;
  bool have_maximum = false;
  float initial = d.initial_scale;
  float minimum = d.minimum_scale;
  float maximum = d.maximum_scale;

  size_t pos = 0;
  while (pos <= content.size()) {
    size_t end = content.find_first_of(",;", pos);
    if (end == std::string::npos) end = content.size();
    std::string pair = content.substr(pos, end - pos);
    size_t eq = pair.find('=');
    if (eq != std::string::npos) {
      std::string key = lower_ascii(trim_ascii(pair.substr(0, eq)));
      std::string value = trim_ascii(pair.substr(eq + 1));
      if (key == "initial-scale") {
        float v = 0;
        if (parse_scale(value, &v)) { initial = v; have_initial = true; }
      } else if (key == "minimum-scale") {
        float v = 0;
        if (parse_scale(value, &v)) { minimum = v; have_minimum = true; }
      } else if (key == "maximum-scale") {
        float v = 0;
        if (parse_scale(value, &v)) { maximum = v; have_maximum = true; }
      } else if (key == "user-scalable") {
        bool v = true;
        if (parse_userCanFuckingScale(value, &v)) d.userCanFuckingScale = v;
      } else if (key == "width") {
        d.width = parse_length(value);
      } else if (key == "height") {
        d.height = parse_length(value);
      }
    }
    if (end == content.size()) break;
    pos = end + 1;
  }

  if (have_minimum) d.minimum_scale = std::max(kMinViewportScale, std::min(kMaxPageZoom, minimum));
  if (have_maximum) d.maximum_scale = std::max(kMinViewportScale, std::min(kMaxPageZoom, maximum));
  if (d.minimum_scale > d.maximum_scale) std::swap(d.minimum_scale, d.maximum_scale);
  d.initial_scale = d.clamp_zoom(have_initial ? initial : d.initial_scale);
  return d;
}

Viewport::Viewport() : desc_(ViewportDescription::defaults()) {}

void Viewport::set_device_size(float width, float height) {
  device_w_ = clamp_finite(width, 1.0f, 32768.0f, device_w_);
  device_h_ = clamp_finite(height, 1.0f, 32768.0f, device_h_);
}

int Viewport::device_width_px() const {
  return std::max(1, (int)std::lround(device_w_));
}

int Viewport::device_height_px() const {
  return std::max(1, (int)std::lround(device_h_));
}

void Viewport::set_hidpi_scale_factor(float ratio) {
  hidpi_ = clamp_finite(ratio, 0.1f, 10.0f, hidpi_);
}

bool Viewport::set_page_zoom(float zoom) {
  float next = clamp_finite(zoom, kMinPageZoom, kMaxPageZoom, page_zoom_);
  if (std::fabs(next - page_zoom_) < 1e-6f) return false;
  page_zoom_ = next;
  return true;
}

void Viewport::set_viewport_description(const ViewportDescription& description) {
  desc_ = description;
  desc_.initial_scale = clamp_finite(desc_.initial_scale, kMinViewportScale, kMaxPageZoom,
                                     kDefaultPageZoom);
  desc_.minimum_scale = clamp_finite(desc_.minimum_scale, kMinViewportScale, kMaxPageZoom,
                                     kDefaultMinViewportScale);
  desc_.maximum_scale = clamp_finite(desc_.maximum_scale, desc_.minimum_scale, kMaxPageZoom,
                                     kDefaultMaxViewportScale);
  desc_.initial_scale = desc_.clamp_zoom(desc_.initial_scale);
}

float Viewport::viewport_scale() const {
  float scale = device_pixel_ratio() * initial_scale();
  if (!std::isfinite(scale) || scale < kMinViewportScale) scale = kMinViewportScale;
  return scale;
}

float Viewport::layout_width() const {
  return std::max(1.0f, device_w_ / viewport_scale());
}

float Viewport::layout_height() const {
  return std::max(1.0f, device_h_ / viewport_scale());
}

int Viewport::layout_width_px() const {
  long v = std::lround(layout_width());
  if (v < 1) v = 1;
  if (v > 32768) v = 32768;
  return (int)v;
}

int Viewport::layout_height_px() const {
  long v = std::lround(layout_height());
  if (v < 1) v = 1;
  if (v > 32768) v = 32768;
  return (int)v;
}

}  // namespace sqrl

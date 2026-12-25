/* Browser/layout viewport model: device rect, HiDPI/page zoom and the
 * viewport meta description. The layout viewport size in CSS pixels is derived
 * from the device rect and the non-pinch viewport scale, so resize, HiDPI and
 * page zoom all flow through one calculation. */
#pragma once

#include <cstdint>
#include <string>

namespace sqrl {

constexpr float kMinPageZoom = 0.1f;
constexpr float kMaxPageZoom = 10.0f;
constexpr float kDefaultPageZoom = 1.0f;
constexpr float kDefaultMinViewportScale = 0.1f;
constexpr float kDefaultMaxViewportScale = 10.0f;
constexpr float kMinViewportScale = 0.1f;

struct ViewportLength {
  enum Kind : uint8_t { Auto = 0, DeviceWidth, DeviceHeight, Fixed };
  Kind kind = Auto;
  float value = 0;
};

/* Parsed viewport meta description. Width/height are retained for callers
 * that inspect the description; layout sizing follows the initial-scale
 * model, matching the rest of the viewport scale pipeline. */
struct ViewportDescription {
  ViewportLength width;
  ViewportLength height;
  float initial_scale = 1.0f;
  float minimum_scale = kDefaultMinViewportScale;
  float maximum_scale = kDefaultMaxViewportScale;
  bool userCanFuckingScale = true;
  bool has_meta = false;

  static ViewportDescription defaults();
  static ViewportDescription parse(const std::string& content);
  float clamp_zoom(float zoom) const;
  float max_pinch_zoom() const;
  bool operator==(const ViewportDescription& other) const;
  bool operator!=(const ViewportDescription& other) const { return !(*this == other); }
};

class Viewport {
 public:
  Viewport();

  void set_device_size(float width, float height);
  float device_width() const { return device_w_; }
  float device_height() const { return device_h_; }
  int device_width_px() const;
  int device_height_px() const;

  void set_hidpi_scale_factor(float ratio);
  float hidpi_scale_factor() const { return hidpi_; }

  bool set_page_zoom(float zoom);
  float page_zoom() const { return page_zoom_; }

  void set_viewport_description(const ViewportDescription& description);
  const ViewportDescription& description() const { return desc_; }

  /* Page pixels to device pixels, excluding pinch zoom and meta initial scale. */
  float device_pixel_ratio() const { return hidpi_ * page_zoom_; }
  /* Layout CSS pixels to device pixels, excluding pinch zoom. */
  float viewport_scale() const;
  float initial_scale() const { return desc_.initial_scale; }

  /* Layout viewport in CSS pixels after device rect, scale and initial-scale. */
  float layout_width() const;
  float layout_height() const;
  int layout_width_px() const;
  int layout_height_px() const;

  bool user_scalable() const { return desc_.userCanFuckingScale; }
  float min_pinch_zoom() const { return 1.0f; }
  float max_pinch_zoom() const { return desc_.max_pinch_zoom(); }

 private:
  float device_w_ = 1280.0f;
  float device_h_ = 800.0f;
  float hidpi_ = 1.0f;
  float page_zoom_ = kDefaultPageZoom;
  ViewportDescription desc_;
};

}  // namespace sqrl

/* Pinch/visual viewport model. ZoomViewport tracks a uniform scale and
 * translation over the unscaled device viewport, clamps its visible region to
 * that viewport, pans with leftover delta reporting for scroll chaining, and
 * exposes the visible rectangle in layout CSS pixels for script. */
#pragma once

namespace sqrl {

class ZoomViewport {
 public:
  struct RectF {
    float x = 0, y = 0, w = 0, h = 0;
  };

  ZoomViewport() = default;

  void resize_unscaled_viewport(float width, float height);
  float unscaled_width() const { return unscaled_w_; }
  float unscaled_height() const { return unscaled_h_; }

  float zoom_factor() const { return scale_; }
  bool has_zoom() const { return scale_ > 1.0f + 1e-4f; }
  float offset_x() const { return tx_; }
  float offset_y() const { return ty_; }

  /* Output-device matrix in the rasterizer's [a,b,c,d,e,f] convention:
   * x' = a*x + c*y + e, y' = b*x + d*y + f. */
  void transform_matrix(float out[6]) const;

  void set_zoom(float new_factor, float center_x, float center_y);
  void zoom_by(float magnification, float center_x, float center_y);
  void reset();
  void clamp_to_viewport();

  /* Pan in device pixels. pan() leaves the unconsumed delta in dx/dy. */
  void pan(float& dx, float& dy);
  void pan_with_device_scroll(float dx, float dy, float* remaining_x, float* remaining_y);

  float inverse_x(float output_x) const;
  float inverse_y(float output_y) const;
  float forward_x(float unscaled_x) const;
  float forward_y(float unscaled_y) const;

  RectF rect_relative_to_unscaled_viewport() const;
  RectF visual_rect_css(float viewport_scale) const;

 private:
  void apply_transform(float scale, float tx, float ty);

  float scale_ = 1.0f;
  float tx_ = 0.0f;
  float ty_ = 0.0f;
  float unscaled_w_ = 0.0f;
  float unscaled_h_ = 0.0f;
};

}  // namespace sqrl

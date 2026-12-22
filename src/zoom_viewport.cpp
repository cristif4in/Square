#include "zoom_viewport.h"

#include <algorithm>
#include <cmath>

namespace sqrl {
namespace {
bool finite_positive(float v) { return std::isfinite(v) && v > 0.0f; }
}  // namespace

void ZoomViewport::reset() {
  scale_ = 1.0f;
  tx_ = 0.0f;
  ty_ = 0.0f;
}

void ZoomViewport::resize_unscaled_viewport(float width, float height) {
  unscaled_w_ = finite_positive(width) ? width : 0.0f;
  unscaled_h_ = finite_positive(height) ? height : 0.0f;
  if (scale_ > 1.0f && unscaled_w_ > 0.0f && unscaled_h_ > 0.0f)
    clamp_to_viewport();
  else
    reset();
}

void ZoomViewport::clamp_to_viewport() {
  if (!(scale_ > 1.0f) || !finite_positive(unscaled_w_) || !finite_positive(unscaled_h_)) {
    reset();
    return;
  }
  apply_transform(scale_, tx_, ty_);
}

void ZoomViewport::apply_transform(float scale, float tx, float ty) {
  if (!std::isfinite(scale) || !finite_positive(scale) || scale <= 1.0f ||
      !std::isfinite(tx) || !std::isfinite(ty) ||
      !finite_positive(unscaled_w_) || !finite_positive(unscaled_h_)) {
    reset();
    return;
  }
  /* Inverse-map the unscaled output viewport through the candidate transform,
   * clamp the visible source rectangle to the unscaled viewport, then rebuild
   * the translation from the clamped rectangle. */
  const float rect_w = unscaled_w_ / scale;
  const float rect_h = unscaled_h_ / scale;
  float rect_x = -tx / scale;
  float rect_y = -ty / scale;
  const float max_x = std::max(0.0f, unscaled_w_ - rect_w);
  const float max_y = std::max(0.0f, unscaled_h_ - rect_h);
  rect_x = std::max(0.0f, std::min(max_x, rect_x));
  rect_y = std::max(0.0f, std::min(max_y, rect_y));
  float rebuilt_scale = rect_w > 0.0f ? unscaled_w_ / rect_w : 1.0f;
  if (!std::isfinite(rebuilt_scale) || rebuilt_scale <= 1.0f) {
    reset();
    return;
  }
  scale_ = rebuilt_scale;
  tx_ = -rect_x * rebuilt_scale;
  ty_ = -rect_y * rebuilt_scale;
}

void ZoomViewport::set_zoom(float new_factor, float center_x, float center_y) {
  if (!std::isfinite(new_factor) || !(new_factor > 1.0f) ||
      !finite_positive(unscaled_w_) || !finite_positive(unscaled_h_)) {
    reset();
    return;
  }
  if (!std::isfinite(center_x) || !std::isfinite(center_y)) {
    center_x = unscaled_w_ * 0.5f;
    center_y = unscaled_h_ * 0.5f;
  }
  const float old_factor = scale_ > 1.0f ? scale_ : 1.0f;
  const float magnification = new_factor / old_factor;
  const float next_tx = magnification * tx_ + (1.0f - magnification) * center_x;
  const float next_ty = magnification * ty_ + (1.0f - magnification) * center_y;
  apply_transform(new_factor, next_tx, next_ty);
}

void ZoomViewport::zoom_by(float magnification, float center_x, float center_y) {
  if (!std::isfinite(magnification) || magnification <= 0.0f) return;
  const float current = scale_ > 1.0f ? scale_ : 1.0f;
  set_zoom(current * magnification, center_x, center_y);
}

void ZoomViewport::pan_with_device_scroll(float dx, float dy, float* remaining_x,
                                          float* remaining_y) {
  float rx = std::isfinite(dx) ? dx : 0.0f;
  float ry = std::isfinite(dy) ? dy : 0.0f;
  if (!has_zoom() || !finite_positive(unscaled_w_) || !finite_positive(unscaled_h_)) {
    if (remaining_x) *remaining_x = rx;
    if (remaining_y) *remaining_y = ry;
    return;
  }
  const float view_w = scale_ * unscaled_w_;
  const float view_h = scale_ * unscaled_h_;
  const float max_offset_x = -(view_w - unscaled_w_);
  const float max_offset_y = -(view_h - unscaled_h_);
  const float max_delta_x = tx_ - max_offset_x;
  const float max_delta_y = ty_ - max_offset_y;
  float rem_x = 0.0f, rem_y = 0.0f;
  if (rx < 0.0f) rem_x = std::min(rx - tx_, 0.0f);
  else if (rx > 0.0f) rem_x = std::max(rx - max_delta_x, 0.0f);
  if (ry < 0.0f) rem_y = std::min(ry - ty_, 0.0f);
  else if (ry > 0.0f) rem_y = std::max(ry - max_delta_y, 0.0f);
  apply_transform(scale_, tx_ - rx, ty_ - ry);
  if (remaining_x) *remaining_x = rem_x;
  if (remaining_y) *remaining_y = rem_y;
}

void ZoomViewport::pan(float& dx, float& dy) {
  float rem_x = dx, rem_y = dy;
  pan_with_device_scroll(dx, dy, &rem_x, &rem_y);
  dx = rem_x;
  dy = rem_y;
}

void ZoomViewport::transform_matrix(float out[6]) const {
  if (!out) return;
  out[0] = scale_;
  out[1] = 0.0f;
  out[2] = 0.0f;
  out[3] = scale_;
  out[4] = tx_;
  out[5] = ty_;
}

float ZoomViewport::inverse_x(float output_x) const {
  float s = scale_ > 0.0f ? scale_ : 1.0f;
  return (output_x - tx_) / s;
}

float ZoomViewport::inverse_y(float output_y) const {
  float s = scale_ > 0.0f ? scale_ : 1.0f;
  return (output_y - ty_) / s;
}

float ZoomViewport::forward_x(float unscaled_x) const { return scale_ * unscaled_x + tx_; }

float ZoomViewport::forward_y(float unscaled_y) const { return scale_ * unscaled_y + ty_; }

ZoomViewport::RectF ZoomViewport::rect_relative_to_unscaled_viewport() const {
  RectF r;
  if (!finite_positive(unscaled_w_) || !finite_positive(unscaled_h_)) return r;
  float s = scale_ > 0.0f ? scale_ : 1.0f;
  r.w = unscaled_w_ / s;
  r.h = unscaled_h_ / s;
  r.x = std::max(0.0f, std::min(unscaled_w_ - r.w, -tx_ / s));
  r.y = std::max(0.0f, std::min(unscaled_h_ - r.h, -ty_ / s));
  return r;
}

ZoomViewport::RectF ZoomViewport::visual_rect_css(float viewport_scale) const {
  RectF r = rect_relative_to_unscaled_viewport();
  float s = finite_positive(viewport_scale) ? viewport_scale : 1.0f;
  r.x /= s;
  r.y /= s;
  r.w /= s;
  r.h /= s;
  return r;
}

}  // namespace sqrl

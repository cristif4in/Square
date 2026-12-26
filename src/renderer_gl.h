#pragma once

#include "square_renderer.h"

#if defined(_WIN32) || defined(__MINGW32__)
  #include <windows.h>
  #include <GL/gl.h>
#else
  #define GL_GLEXT_PROTOTYPES 1
  #include <EGL/egl.h>
  #include <GL/gl.h>
#endif

namespace sqrl {

class GlRendererBackend : public RendererBackend {
 public:
  GlRendererBackend();
  ~GlRendererBackend() override;

  const char* name() const override { return "opengl31"; }

  bool initialize(Surface* surface, const RendererConfig& cfg) override;
  void shutdown() override;
  bool resize(Surface* surface, int w, int h) override;
  bool healthy() override;
  RendererCapabilities capabilities() const override;
  bool begin_hybrid_frame(Surface* surface, Color clear) override;
  bool draw_fill_rect(Surface* surface, const Rect& rect, Color color,
                      const float radius[4], const Rect* clip,
                      const RoundedClip* rc, float alpha) override;
  bool draw_ring_rect(Surface* surface, const Rect& rect, const float radius[4],
                      const float widths[4], Color color, const Rect* clip,
                      const RoundedClip* rc, float alpha) override;
  void flush_to_cpu(Surface* surface) override;
  bool draw_surface(Surface*, const Surface*, float, const Rect*, const RoundedClip*) override;
  bool draw_image_pixels(Surface*, int, int, const uint8_t*, const Rect&,
                         const Rect&, const Rect*, float, bool) override;

  void paint_document(Document* doc, Box* root, Surface* surface,
                      ImageCacheView* images, float scroll_y,
                      const TextSelection* selection, const Rect* clip) override;

 private:
#if defined(_WIN32) || defined(__MINGW32__)
  HWND   hwnd_ = nullptr;
  HDC    hdc_ = nullptr;
  HGLRC  hglrc_ = nullptr;
#else
  EGLDisplay display_ = EGL_NO_DISPLAY;
  EGLConfig  config_ = nullptr;
  EGLSurface surface_ = EGL_NO_SURFACE;
  EGLContext context_ = EGL_NO_CONTEXT;
#endif

  GLuint fbo_ = 0;
  GLuint tex_ = 0;
  GLuint vao_ = 0;
  GLuint vbo_ = 0;

  GLuint prog_solid_ = 0;
  GLuint prog_tex_ = 0;
  std::unordered_map<const uint8_t*, GLuint> frame_image_textures_;
  size_t frame_image_bytes_ = 0;

  GLint uni_mvp_solid_ = -1;
  GLint uni_mvp_tex_ = -1;
  GLint uni_tex_tex_ = -1;

  int fw_ = 0, fh_ = 0;
  bool initialized_ = false;
  struct PendingRect { float x,y,w,h; uint8_t r,g,b,a; Rect clip; bool clipped; };
  std::vector<PendingRect> pending_rects_;

  bool make_current();
  bool compile_program(GLuint* out, const char* vs, const char* fs);
  bool setup_shaders();
  bool setup_framebuffer(int w, int h);
  void teardown_framebuffer();

  void ortho_matrix(float* m, float l, float r, float b, float t);
  void draw_solid_rect(float x, float y, float w, float h,
                       uint8_t r, uint8_t g, uint8_t b, uint8_t a);
  void draw_rounded_rect(float x, float y, float w, float h, const float radius[4],
                         uint8_t r, uint8_t g, uint8_t b, uint8_t a);
  void flush_rect_batch();
  void draw_texture(GLuint tex_id, float x, float y, float w, float h,
                    float tx0, float ty0, float tx1, float ty1,
                    uint8_t r, uint8_t g, uint8_t b, uint8_t a);
  void draw_texture_matrix(GLuint tex_id, const float mat[6],
                           float px, float py,
                           uint8_t r, uint8_t g, uint8_t b, uint8_t a);
};

} // namespace sqrl

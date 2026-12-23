#pragma once

#include "square_renderer.h"

#ifdef _WIN32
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

  void paint_document(Document* doc, Box* root, Surface* surface,
                      ImageCacheView* images, float scroll_y,
                      const TextSelection* selection, const Rect* clip) override;

 private:
#ifdef _WIN32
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

  GLint uni_mvp_solid_ = -1;
  GLint uni_mvp_tex_ = -1;
  GLint uni_tex_tex_ = -1;

  int fw_ = 0, fh_ = 0;
  bool initialized_ = false;

  bool make_current();
  bool compile_program(GLuint* out, const char* vs, const char* fs);
  bool setup_shaders();
  bool setup_framebuffer(int w, int h);
  void teardown_framebuffer();

  void ortho_matrix(float* m, float l, float r, float b, float t);
  void draw_solid_rect(float x, float y, float w, float h,
                       uint8_t r, uint8_t g, uint8_t b, uint8_t a);
  void draw_texture(GLuint tex_id, float x, float y, float w, float h,
                    float tx0, float ty0, float tx1, float ty1,
                    uint8_t r, uint8_t g, uint8_t b, uint8_t a);
  void draw_texture_matrix(GLuint tex_id, const float mat[6],
                           float px, float py,
                           uint8_t r, uint8_t g, uint8_t b, uint8_t a);
};

} // namespace sqrl

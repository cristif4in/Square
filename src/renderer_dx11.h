#pragma once
/* you seen that .cpp? this is the .h variant of it lol xd. ok.
 */

#include "square_renderer.h"

#include <d3d11.h>
#include <dxgi.h>

#ifdef _MSC_VER
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#endif

namespace sqrl {

class Dx11RendererBackend : public RendererBackend {
 public:
  Dx11RendererBackend();
  ~Dx11RendererBackend() override;

  const char* name() const override { return "dx11"; }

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
  /* DX11 device / context */
  ID3D11Device* device_ = nullptr;
  ID3D11DeviceContext* ctx_ = nullptr;
  IDXGIAdapter* adapter_ = nullptr;

  /* Render target: Texture2D + RTV */
  ID3D11Texture2D* rt_tex_ = nullptr;
  ID3D11RenderTargetView* rt_view_ = nullptr;

  /* Staging texture for readback */
  ID3D11Texture2D* staging_tex_ = nullptr;

  /* Shaders / input layout / vertex buffer */
  ID3D11VertexShader* vs_solid_ = nullptr;
  ID3D11PixelShader* ps_solid_ = nullptr;
  ID3D11VertexShader* vs_tex_ = nullptr;
  ID3D11PixelShader* ps_tex_ = nullptr;
  ID3D11InputLayout* input_layout_ = nullptr;
  ID3D11InputLayout* input_layout_tex_ = nullptr;
  ID3D11Buffer* vb_ = nullptr;

  /* Constant buffer for MVP */
  ID3D11Buffer* cb_mvp_ = nullptr;

  /* Sampler state */
  ID3D11SamplerState* sampler_ = nullptr;
  std::unordered_map<const uint8_t*, ID3D11ShaderResourceView*> frame_image_textures_;
  size_t frame_image_bytes_ = 0;
  ID3D11BlendState* blend_ = nullptr;
  ID3D11RasterizerState* rasterizer_ = nullptr;

  int rt_w_ = 0, rt_h_ = 0;
  bool initialized_ = false;
  struct PendingRect { float x,y,w,h; uint8_t r,g,b,a; Rect clip; bool clipped; };
  std::vector<PendingRect> pending_rects_;

  /* elves */
  bool create_device();
  bool create_render_target(int w, int h);
  void release_render_target();
  bool create_staging(int w, int h);
  void release_staging();
  bool create_shaders();
  void release_shaders();

  struct Vertex {
    float x, y;   /* position */
    float u, v;   /* texcoord */
    float r, g, b, a;
  };
  /* Largest batch written into the dynamic VB: a rounded rect emits a
   * center + 4 corners * 9 arc points = 37 verts, i.e. 35 triangles = 105
   * vertices. Keep headroom for future primitive changes. */
  static constexpr size_t kVertexBufferVertices = 128;

  bool draw_solid_rect(float x, float y, float w, float h,
                       uint8_t r, uint8_t g, uint8_t b, uint8_t a);
  bool draw_rounded_rect(float x, float y, float w, float h, const float radius[4],
                         uint8_t r, uint8_t g, uint8_t b, uint8_t a);
  void flush_rect_batch();
  bool draw_texture(ID3D11ShaderResourceView* srv, float x, float y, float w, float h,
                    float tx0, float ty0, float tx1, float ty1,
                    uint8_t r, uint8_t g, uint8_t b, uint8_t a);

  bool readback_rgba_to_bgra(uint8_t* dst, int w, int h, int stride);

  ID3D11ShaderResourceView* upload_texture(int w, int h, const uint8_t* bgra);
  void release_upload(ID3D11ShaderResourceView* srv);

};

} // namespace sqrl

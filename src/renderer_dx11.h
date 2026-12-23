#pragma once
/* you seen that .cpp? this is the .h variant of it lol xd. ok.
 */

#include "square_renderer.h"

#include <d3d11.h>
#include <dxgi.h>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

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
  ID3D11Buffer* vb_ = nullptr;

  /* Constant buffer for MVP */
  ID3D11Buffer* cb_mvp_ = nullptr;

  /* Sampler state */
  ID3D11SamplerState* sampler_ = nullptr;

  int rt_w_ = 0, rt_h_ = 0;
  bool initialized_ = false;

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

  bool draw_solid_rect(float x, float y, float w, float h,
                       uint8_t r, uint8_t g, uint8_t b, uint8_t a);
  bool draw_texture(ID3D11ShaderResourceView* srv, float x, float y, float w, float h,
                    float tx0, float ty0, float tx1, float ty1,
                    uint8_t r, uint8_t g, uint8_t b, uint8_t a);

  bool readback_rgba_to_bgra(uint8_t* dst, int w, int h, int stride);

  ID3D11ShaderResourceView* upload_texture(int w, int h, const uint8_t* bgra);
  void release_upload(ID3D11ShaderResourceView* srv);

};

} // namespace sqrl

/* DirectX 11 renderer backend.
 */

#include "renderer_dx11.h"

#include <cstring>
#include <iostream>

namespace sqrl {

/* D3DCompile function pointer (loaded from d3dcompiler_47.dll at runtime). */
typedef HRESULT (WINAPI *PFND3DCOMPILE)(
    LPCVOID pSrcData, SIZE_T SrcDataSize, LPCSTR pSourceName,
    const D3D_SHADER_MACRO* pDefines, ID3DInclude* pInclude,
    LPCSTR pEntrypoint, LPCSTR pTarget, UINT Flags1, UINT Flags2,
    ID3DBlob** ppCode, ID3DBlob** ppErrorMsgs);

static PFND3DCOMPILE p_D3DCompile = nullptr;

/* Compiled at runtime */
static const char* g_vs_solid =
"cbuffer MVP : register(b0) {\n"
"    matrix4x4 mvp;\n"
"}\n"
"struct VS_INPUT {\n"
"    float2 pos : POSITION;\n"
"    float4 col : COLOR;\n"
"};\n"
"struct VS_OUTPUT {\n"
"    float4 pos : SV_POSITION;\n"
"    float4 col : COLOR;\n"
"};\n"
"VS_OUTPUT main(VS_INPUT input) {\n"
"    VS_OUTPUT output;\n"
"    output.pos = mul(float4(input.pos, 0.0f, 1.0f), mvp);\n"
"    output.col = input.col;\n"
"    return output;\n"
"}\n";

static const char* g_ps_solid =
"struct VS_OUTPUT {\n"
"    float4 col : COLOR;\n"
"};\n"
"float4 main(VS_OUTPUT input) : SV_TARGET {\n"
"    return input.col;\n"
"}\n";

static const char* g_vs_tex =
"cbuffer MVP : register(b0) {\n"
"    matrix4x4 mvp;\n"
"}\n"
"struct VS_INPUT {\n"
"    float2 pos : POSITION;\n"
"    float2 uv  : TEXCOORD0;\n"
"    float4 col : COLOR;\n"
"};\n"
"struct VS_OUTPUT {\n"
"    float4 pos : SV_POSITION;\n"
"    float2 uv  : TEXCOORD0;\n"
"    float4 col : COLOR;\n"
"};\n"
"VS_OUTPUT main(VS_INPUT input) {\n"
"    VS_OUTPUT output;\n"
"    output.pos = mul(float4(input.pos, 0.0f, 1.0f), mvp);\n"
"    output.uv  = input.uv;\n"
"    output.col = input.col;\n"
"    return output;\n"
"}\n";

static const char* g_ps_tex =
"Texture2D tex : register(t0);\n"
"SamplerState sam : register(s0);\n"
"struct VS_OUTPUT {\n"
"    float2 uv  : TEXCOORD0;\n"
"    float4 col : COLOR;\n"
"};\n"
"float4 main(VS_OUTPUT input) : SV_TARGET {\n"
"    return tex.Sample(sam, input.uv) * input.col;\n"
"}\n";

/* d3dcompiler47.dll stuff */
static bool load_d3dcompile() {
  if (p_D3DCompile) return true;
  HMODULE mod = GetModuleHandleA("d3dcompiler_47.dll");
  if (!mod) mod = LoadLibraryA("d3dcompiler_47.dll");
  if (!mod) mod = LoadLibraryA("d3dcompiler_46.dll");
  if (!mod) mod = LoadLibraryA("d3dcompiler_43.dll");
  if (!mod) {
    engine_log(2, "[DirectX11.0] d3dcompiler.dll not found; shader compilation unavailable");
    return false;
  }
  p_D3DCompile = (PFND3DCOMPILE)GetProcAddress(mod, "D3DCompile");
  if (!p_D3DCompile) {
    engine_log(2, "[DirectX11.0] D3DCompile entry point not found");
    return false;
  }
  return true;
}

static bool compile_shader(const char* src, const char* entrypoint,
                           const char* target, ID3DBlob** out) {
  if (!p_D3DCompile) return false;
  ID3DBlob* error = nullptr;
  UINT flags = 0x00000001; /* D3DCOMPILE_ENABLE_STRICTNESS */
#ifdef _DEBUG
  flags |= D3DCOMPILE_DEBUG;
#endif
  HRESULT hr = p_D3DCompile(src, strlen(src), nullptr, nullptr, nullptr,
                            entrypoint, target, flags, 0, out, &error);
  if (FAILED(hr)) {
    if (error) {
      const char* msg = (const char*)error->GetBufferPointer();
      engine_log(2, "[dx11] shader compile error: %s", msg);
      error->Release();
    }
    return false;
  }
  if (error) error->Release();
  return true;
}

/* Matrix helpers */
static void ortho_matrix_row_major(float* m, float l, float r, float b, float t) {
  float rl = r - l, tb = t - b;
  if (rl == 0) rl = 1.f;
  if (tb == 0) tb = 1.f;
  /* Row-major matrix for mul(vector, matrix). */
  m[0] = 2.f / rl; m[1] = 0;     m[2] = 0;   m[3] = 0;
  m[4] = 0;        m[5] = 2.f/tb; m[6] = 0;   m[7] = 0;
  m[8] = 0;        m[9] = 0;     m[10] = 1.f; m[11] = 0;
  m[12] = -(r + l) / rl; m[13] = -(t + b) / tb; m[14] = 0; m[15] = 1.f;
}


Dx11RendererBackend::Dx11RendererBackend() = default;
Dx11RendererBackend::~Dx11RendererBackend() { shutdown(); }

/* DEVICE CREATION */
bool Dx11RendererBackend::create_device() {
  UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
#ifdef _DEBUG
  flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif

  D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0 };
  D3D_FEATURE_LEVEL obtained;

  HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                 flags, levels, 1, D3D11_SDK_VERSION,
                                 &device_, &obtained, &ctx_);
  if (FAILED(hr)) {
    engine_log(2, "[dx11] D3D11CreateDevice failed: 0x%08lx", hr);
    return false;
  }
  if (obtained != D3D_FEATURE_LEVEL_11_0) {
    engine_log(2, "[dx11] unexpected feature level %u", obtained);
    return false;
  }

  /* Get DXGI adapter for diagnostics. */
  IDXGIDevice* dxgi_device = nullptr;
  if (SUCCEEDED(device_->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgi_device))) {
    dxgi_device->GetAdapter(&adapter_);
    dxgi_device->Release();
  }

  const char* level_name = "11.0";
  engine_log(1, "[dx11] D3D11 device created: feature level %s", level_name);
  return true;
}

void Dx11RendererBackend::release_staging() {
  if (staging_tex_) { staging_tex_->Release(); staging_tex_ = nullptr; }
}

void Dx11RendererBackend::release_render_target() {
  if (rt_view_) { rt_view_->Release(); rt_view_ = nullptr; }
  if (rt_tex_) { rt_tex_->Release(); rt_tex_ = nullptr; }
}

void Dx11RendererBackend::release_shaders() {
  if (vs_solid_) { vs_solid_->Release(); vs_solid_ = nullptr; }
  if (ps_solid_) { ps_solid_->Release(); ps_solid_ = nullptr; }
  if (vs_tex_) { vs_tex_->Release(); vs_tex_ = nullptr; }
  if (ps_tex_) { ps_tex_->Release(); ps_tex_ = nullptr; }
  if (input_layout_) { input_layout_->Release(); input_layout_ = nullptr; }
  if (vb_) { vb_->Release(); vb_ = nullptr; }
  if (cb_mvp_) { cb_mvp_->Release(); cb_mvp_ = nullptr; }
  if (sampler_) { sampler_->Release(); sampler_ = nullptr; }
}

void Dx11RendererBackend::shutdown() {
  if (!initialized_) return;
  release_staging();
  release_render_target();
  release_shaders();
  if (adapter_) { adapter_->Release(); adapter_ = nullptr; }
  if (ctx_) { ctx_->Release(); ctx_ = nullptr; }
  if (device_) { device_->Release(); device_ = nullptr; }
  initialized_ = false;
  rt_w_ = rt_h_ = 0;
}

bool Dx11RendererBackend::initialize(Surface* surface, const RendererConfig& cfg) {
  if (initialized_) return true;

  if (!create_device()) return false;

  if (surface && surface->w > 0 && surface->h > 0) {
    if (!create_render_target(surface->w, surface->h)) {
      shutdown();
      return false;
    }
    if (!create_staging(surface->w, surface->h)) {
      shutdown();
      return false;
    }
  }

  if (!create_shaders()) {
    shutdown();
    return false;
  }

  initialized_ = true;
  engine_log(1, "[dx11] backend initialized");
  return true;
}

bool Dx11RendererBackend::resize(Surface* surface, int w, int h) {
  if (!initialized_) return false;
  if (w == rt_w_ && h == rt_h_) return true;
  release_staging();
  release_render_target();
  if (!create_render_target(w, h)) return false;
  if (!create_staging(w, h)) return false;
  rt_w_ = w; rt_h_ = h;
  return true;
}

bool Dx11RendererBackend::healthy() {
  if (!initialized_ || !device_ || !ctx_) return false;
  return true; /* DX11 device loss is rare; check on device-removed HRESULT */
}

RendererCapabilities Dx11RendererBackend::capabilities() const {
  RendererCapabilities cap;
  cap.gpu_available = initialized_;
  cap.texture_upload = true;
  cap.readback = true;
  cap.max_texture_size = 4096;
  cap.max_layer_size = 2048;
  cap.backend_name = "dx11";
  return cap;
}

/* Render target                                                        */
bool Dx11RendererBackend::create_render_target(int w, int h) {
  if (w < 1) w = 1;
  if (h < 1) h = 1;

  D3D11_TEXTURE2D_DESC desc = {};
  desc.Width = w;
  desc.Height = h;
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; /* matches Surface BGRA */
  desc.SampleDesc.Count = 1;
  desc.SampleDesc.Quality = 0;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  desc.CPUAccessFlags = 0;
  desc.MiscFlags = 0;

  HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &rt_tex_);
  if (FAILED(hr)) {
    engine_log(2, "[dx11] CreateTexture2D (render target) failed: 0x%08lx", hr);
    return false;
  }

  D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {};
  rtv_desc.Format = desc.Format;
  rtv_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
  hr = device_->CreateRenderTargetView(rt_tex_, &rtv_desc, &rt_view_);
  if (FAILED(hr)) {
    engine_log(2, "[dx11] CreateRenderTargetView failed: 0x%08lx", hr);
    return false;
  }

  rt_w_ = w; rt_h_ = h;
  return true;
}

bool Dx11RendererBackend::create_staging(int w, int h) {
  if (w < 1) w = 1;
  if (h < 1) h = 1;

  D3D11_TEXTURE2D_DESC desc = {};
  desc.Width = w;
  desc.Height = h;
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.SampleDesc.Quality = 0;
  desc.Usage = D3D11_USAGE_STAGING;
  desc.BindFlags = 0;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  desc.MiscFlags = 0;

  HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &staging_tex_);
  if (FAILED(hr)) {
    engine_log(2, "[dx11] CreateTexture2D (staging) failed: 0x%08lx", hr);
    return false;
  }
  return true;
}

/* Shaders                    */
bool Dx11RendererBackend::create_shaders() {
  if (!load_d3dcompile()) {
    engine_log(2, "[dx11] cannot create shaders without D3DCompile");
    return false;
  }

  /* Compile vertex + pixel shaders. */
  ID3DBlob* vs_blob = nullptr;
  ID3DBlob* ps_blob = nullptr;

  if (!compile_shader(g_vs_solid, "main", "vs_4_0", &vs_blob)) return false;
  if (!compile_shader(g_ps_solid, "main", "ps_4_0", &ps_blob)) {
    vs_blob->Release();
    return false;
  }
  HRESULT hr = device_->CreateVertexShader(vs_blob->GetBufferPointer(),
                                           vs_blob->GetBufferSize(),
                                           nullptr, &vs_solid_);
  if (FAILED(hr)) {
    engine_log(2, "[dx11] CreateVertexShader (solid) failed: 0x%08lx", hr);
    vs_blob->Release(); ps_blob->Release();
    return false;
  }
  hr = device_->CreatePixelShader(ps_blob->GetBufferPointer(),
                                  ps_blob->GetBufferSize(),
                                  nullptr, &ps_solid_);
  if (FAILED(hr)) {
    engine_log(2, "[dx11] CreatePixelShader (solid) failed: 0x%08lx", hr);
    vs_blob->Release(); ps_blob->Release();
    return false;
  }

  /* Input layout for solid shader: POSITION (float2) + COLOR (float4). */
  D3D11_INPUT_ELEMENT_DESC layout[] = {
    { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0,
      D3D11_INPUT_PER_VERTEX_DATA, 0 },
    { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 8,
      D3D11_INPUT_PER_VERTEX_DATA, 0 },
  };
  hr = device_->CreateInputLayout(layout, 2, vs_blob->GetBufferPointer(),
                                  vs_blob->GetBufferSize(), &input_layout_);
  if (FAILED(hr)) {
    engine_log(2, "[dx11] CreateInputLayout failed: 0x%08lx", hr);
    vs_blob->Release(); ps_blob->Release();
    return false;
  }

  vs_blob->Release();
  ps_blob->Release();

  /* Texture shader. */
  if (!compile_shader(g_vs_tex, "main", "vs_4_0", &vs_blob)) return false;
  if (!compile_shader(g_ps_tex, "main", "ps_4_0", &ps_blob)) {
    vs_blob->Release();
    return false;
  }
  hr = device_->CreateVertexShader(vs_blob->GetBufferPointer(),
                                   vs_blob->GetBufferSize(),
                                   nullptr, &vs_tex_);
  if (FAILED(hr)) {
    engine_log(2, "[dx11] CreateVertexShader (tex) failed: 0x%08lx", hr);
    vs_blob->Release(); ps_blob->Release();
    return false;
  }
  hr = device_->CreatePixelShader(ps_blob->GetBufferPointer(),
                                  ps_blob->GetBufferSize(),
                                  nullptr, &ps_tex_);
  if (FAILED(hr)) {
    engine_log(2, "[dx11] CreatePixelShader (tex) failed: 0x%08lx", hr);
    vs_blob->Release(); ps_blob->Release();
    return false;
  }

  vs_blob->Release();
  ps_blob->Release();

  /* Vertex buffer (quad). */
  D3D11_BUFFER_DESC vb_desc = {};
  vb_desc.ByteWidth = sizeof(Vertex) * 4;
  vb_desc.Usage = D3D11_USAGE_DYNAMIC;
  vb_desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
  vb_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  hr = device_->CreateBuffer(&vb_desc, nullptr, &vb_);
  if (FAILED(hr)) {
    engine_log(2, "[dx11] CreateBuffer (VB) failed: 0x%08lx", hr);
    return false;
  }

  /* Constant buffer for MVP (4x4 matrix = 64 bytes). */
  D3D11_BUFFER_DESC cb_desc = {};
  cb_desc.ByteWidth = 64; /* 16 floats, 16-byte aligned */
  cb_desc.Usage = D3D11_USAGE_DYNAMIC;
  cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  cb_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  hr = device_->CreateBuffer(&cb_desc, nullptr, &cb_mvp_);
  if (FAILED(hr)) {
    engine_log(2, "[dx11] CreateBuffer (CB) failed: 0x%08lx", hr);
    return false;
  }

  /* Sampler state. */
  D3D11_SAMPLER_DESC samp_desc = {};
  samp_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  samp_desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
  samp_desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
  samp_desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  samp_desc.ComparisonFunc = D3D11_COMPARISON_ALWAYS;
  samp_desc.MaxLOD = D3D11_FLOAT32_MAX;
  hr = device_->CreateSamplerState(&samp_desc, &sampler_);
  if (FAILED(hr)) {
    engine_log(2, "[dx11] CreateSamplerState failed: 0x%08lx", hr);
    return false;
  }

  return true;
}

/* immmediate mode gpu draw callz */

bool Dx11RendererBackend::draw_solid_rect(float x, float y, float w, float h,
                                          uint8_t r, uint8_t g, uint8_t b,
                                          uint8_t a) {
  if (!initialized_) return false;

  ctx_->IASetInputLayout(input_layout_);
  ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  ctx_->VSSetShader(vs_solid_, nullptr, 0);
  ctx_->PSSetShader(ps_solid_, nullptr, 0);
  ctx_->PSSetSamplers(0, 0, nullptr);
  ctx_->PSSetShaderResources(0, 0, nullptr);

  /* MVP matrix: ortho * model. */
  float mvp[16];
  ortho_matrix_row_major(mvp, 0.f, (float)rt_w_, (float)rt_h_, 0.f);
  /* model matrix: scale (w,h) then translate (x,y). Row-major. */
  float model[16] = {
    w, 0, 0, 0,
    0, h, 0, 0,
    0, 0, 1, 0,
    x, y, 0, 1,
  };
  /* mvp = mvp * model (row-major). */
  float m[16];
  for (int i = 0; i < 4; i++) {
    for (int j = 0; j < 4; j++) {
      m[i * 4 + j] =
        mvp[i * 4 + 0] * model[0 * 4 + j] +
        mvp[i * 4 + 1] * model[1 * 4 + j] +
        mvp[i * 4 + 2] * model[2 * 4 + j] +
        mvp[i * 4 + 3] * model[3 * 4 + j];
    }
  }

  /* Update constant buffer. */
  D3D11_MAPPED_SUBRESOURCE mapped;
  if (FAILED(ctx_->Map(cb_mvp_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
    return false;
  memcpy(mapped.pData, m, sizeof(m));
  ctx_->Unmap(cb_mvp_, 0);
  ctx_->VSSetConstantBuffers(0, 1, &cb_mvp_);

  
  float col[4] = {r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f};
  Vertex verts[4] = {
    {-1.f, -1.f, 0.f, 0.f, col[0], col[1], col[2], col[3]},
    { 1.f, -1.f, 0.f, 0.f, col[0], col[1], col[2], col[3]},
    {-1.f,  1.f, 0.f, 0.f, col[0], col[1], col[2], col[3]},
    { 1.f,  1.f, 0.f, 0.f, col[0], col[1], col[2], col[3]},
  };
  if (FAILED(ctx_->Map(vb_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
    return false;
  memcpy(mapped.pData, verts, sizeof(verts));
  ctx_->Unmap(vb_, 0);

  UINT stride = sizeof(Vertex);
  UINT offset = 0;
  ctx_->IASetVertexBuffers(0, 1, &vb_, &stride, &offset);

 
  ctx_->OMSetRenderTargets(1, &rt_view_, nullptr);
  D3D11_VIEWPORT vp = {0, 0, (float)rt_w_, (float)rt_h_, 0.f, 1.f};
  ctx_->RSSetViewports(1, &vp);

  ctx_->Draw(4, 0);
  return true;
}

bool Dx11RendererBackend::draw_texture(ID3D11ShaderResourceView* srv,
                                       float x, float y, float w, float h,
                                       float tx0, float ty0, float tx1, float ty1,
                                       uint8_t r, uint8_t g, uint8_t b,
                                       uint8_t a) {
  if (!initialized_) return false;

  ctx_->IASetInputLayout(input_layout_);
  ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  ctx_->VSSetShader(vs_tex_, nullptr, 0);
  ctx_->PSSetShader(ps_tex_, nullptr, 0);
  ctx_->PSSetSamplers(0, 1, &sampler_);
  ctx_->PSSetShaderResources(0, 1, &srv);

  float mvp[16];
  ortho_matrix_row_major(mvp, 0.f, (float)rt_w_, (float)rt_h_, 0.f);
  float model[16] = {
    w, 0, 0, 0,
    0, h, 0, 0,
    0, 0, 1, 0,
    x, y, 0, 1,
  };
  float m[16];
  for (int i = 0; i < 4; i++) {
    for (int j = 0; j < 4; j++) {
      m[i * 4 + j] =
        mvp[i * 4 + 0] * model[0 * 4 + j] +
        mvp[i * 4 + 1] * model[1 * 4 + j] +
        mvp[i * 4 + 2] * model[2 * 4 + j] +
        mvp[i * 4 + 3] * model[3 * 4 + j];
    }
  }

  D3D11_MAPPED_SUBRESOURCE mapped;
  if (FAILED(ctx_->Map(cb_mvp_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
    return false;
  memcpy(mapped.pData, m, sizeof(m));
  ctx_->Unmap(cb_mvp_, 0);
  ctx_->VSSetConstantBuffers(0, 1, &cb_mvp_);

  float col[4] = {r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f};
  float uvs[4][2] = {
    {tx0, ty1}, {tx1, ty1}, {tx0, ty0}, {tx1, ty0},
  };
  Vertex verts[4] = {
    {-1.f, -1.f, uvs[0][0], uvs[0][1], col[0], col[1], col[2], col[3]},
    { 1.f, -1.f, uvs[1][0], uvs[1][1], col[0], col[1], col[2], col[3]},
    {-1.f,  1.f, uvs[2][0], uvs[2][1], col[0], col[1], col[2], col[3]},
    { 1.f,  1.f, uvs[3][0], uvs[3][1], col[0], col[1], col[2], col[3]},
  };
  if (FAILED(ctx_->Map(vb_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
    return false;
  memcpy(mapped.pData, verts, sizeof(verts));
  ctx_->Unmap(vb_, 0);

  UINT stride = sizeof(Vertex);
  UINT offset = 0;
  ctx_->IASetVertexBuffers(0, 1, &vb_, &stride, &offset);

  ctx_->OMSetRenderTargets(1, &rt_view_, nullptr);
  D3D11_VIEWPORT vp = {0, 0, (float)rt_w_, (float)rt_h_, 0.f, 1.f};
  ctx_->RSSetViewports(1, &vp);

  ctx_->Draw(4, 0);
  return true;
}

/* readback stuff */
bool Dx11RendererBackend::readback_rgba_to_bgra(uint8_t* dst, int w, int h,
                                                int stride) {
  if (!staging_tex_ || !rt_tex_) return false;

  
  ctx_->CopyResource(staging_tex_, rt_tex_);

  D3D11_MAPPED_SUBRESOURCE mapped;
  if (FAILED(ctx_->Map(staging_tex_, 0, D3D11_MAP_READ, 0, &mapped)))
    return false;

  /* staging texture is B8G8R8A8_UNORM, which is already BGRA! Surface is
   * also BGRA. So we can copy row by row directly. */
  int src_row_pitch = (int)mapped.RowPitch;
  for (int y = 0; y < h; y++) {
    const uint8_t* src = (const uint8_t*)mapped.pData + (size_t)y * src_row_pitch;
    uint8_t* dst_row = dst + (size_t)y * stride;
    memcpy(dst_row, src, (size_t)w * 4);
  }

  ctx_->Unmap(staging_tex_, 0);
  return true;
}

/* upload texture (texture upload) 67gbit/s storage thing idk what i am saying */
ID3D11ShaderResourceView* Dx11RendererBackend::upload_texture(int w, int h,
                                                              const uint8_t* bgra) {
  if (!device_) return nullptr;

  D3D11_TEXTURE2D_DESC desc = {};
  desc.Width = w;
  desc.Height = h;
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.SampleDesc.Quality = 0;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  desc.CPUAccessFlags = 0;
  desc.MiscFlags = 0;

  D3D11_SUBRESOURCE_DATA srd = {};
  srd.pSysMem = bgra;
  srd.SysMemPitch = (UINT)w * 4;

  ID3D11Texture2D* tex = nullptr;
  HRESULT hr = device_->CreateTexture2D(&desc, &srd, &tex);
  if (FAILED(hr)) {
    engine_log(2, "[dx11] CreateTexture2D (upload) failed: 0x%08lx", hr);
    return nullptr;
  }

  D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
  srv_desc.Format = desc.Format;
  srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  srv_desc.Texture2D.MipLevels = 1;

  ID3D11ShaderResourceView* srv = nullptr;
  hr = device_->CreateShaderResourceView(tex, &srv_desc, &srv);
  if (FAILED(hr)) {
    engine_log(2, "[dx11] CreateShaderResourceView failed: 0x%08lx", hr);
    tex->Release();
    return nullptr;
  }

  tex->Release(); /* SRV holds a reference */
  return srv;
}

void Dx11RendererBackend::release_upload(ID3D11ShaderResourceView* srv) {
  if (srv) srv->Release();
}


void Dx11RendererBackend::paint_document(Document* doc, Box* root,
                                         Surface* surface,
                                         ImageCacheView* images, float scroll_y,
                                         const TextSelection* sel,
                                         const Rect* clip) {
  if (!doc || !surface || !surface->pix) return;

  if (!initialized_) {
    RendererConfig cfg = renderer_config_from_env();
    if (!initialize(surface, cfg)) {
      engine_log(2, "[dx11] GPU init failed; falling back to CPU");
      cpu_renderer_backend()->paint_document(doc, root, surface, images,
                                             scroll_y, sel, clip);
      return;
    }
  }

  
  if (surface->w != rt_w_ || surface->h != rt_h_)
    resize(surface, surface->w, surface->h);
  if (!healthy()) {
    engine_log(2, "[dx11] device unhealthy; falling back to CPU");
    cpu_renderer_backend()->paint_document(doc, root, surface, images,
                                           scroll_y, sel, clip);
    return;
  }

  /* planned bootstrap:
   * 1. CPU rasterizer fills surface->pix.
   * 2. Upload surface->pix to GPU shader resource view.
   * 3. Render full-screen quad textured with the upload.
   * 4. Read back render target to surface->pix.
   */

  /* Step 1: CPU paint. */
  cpu_renderer_backend()->paint_document(doc, root, surface, images,
                                         scroll_y, sel, clip);

  /* Step 2: Upload to GPU. */
  ID3D11ShaderResourceView* upload_srv =
      upload_texture(surface->w, surface->h, surface->pix);
  if (!upload_srv) {
    /* Upload failed — CPU paint already in surface->pix, so just return. */
    return;
  }

  /* Step 3: Render to render target. */
  ctx_->OMSetRenderTargets(1, &rt_view_, nullptr);
  D3D11_VIEWPORT vp = {0, 0, (float)rt_w_, (float)rt_h_, 0.f, 1.f};
  ctx_->RSSetViewports(1, &vp);
  float clear[4] = {0, 0, 0, 0};
  ctx_->ClearRenderTargetView(rt_view_, clear);

  draw_texture(upload_srv, 0.f, 0.f, (float)surface->w, (float)surface->h,
               0.f, 0.f, 1.f, 1.f, 255, 255, 255, 255);

  /* Step 4: Read back to surface->pix. */
  readback_rgba_to_bgra(surface->pix, surface->w, surface->h, surface->stride);

  /* Restore default render target (unbind our RTV so subsequent calls work). */
  ID3D11RenderTargetView* null_rtv[] = { nullptr };
  ctx_->OMSetRenderTargets(1, null_rtv, nullptr);

  release_upload(upload_srv);
}

/* THE END. */
RendererBackend* dx11_renderer_backend() {
  static Dx11RendererBackend backend;
  return &backend;
}

} // namespace sqrl

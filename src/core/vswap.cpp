#include "core/vswap.h"

#include <windows.h>
#include <d3d11_1.h>
#include <d3dcommon.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>

#include "core/ctxgate.h"
#include "core/display.h"
#include "core/hook.h"
#include "core/log.h"
#include "core/vtidx.h"
#include "dlss/kernels.h"
#include "fg/fg_d3d12.h"

namespace aco {
namespace {

using GetBufferFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, REFIID, void**);
using GetDescFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, DXGI_SWAP_CHAIN_DESC*);

std::mutex g_mu;
std::atomic<UINT> g_req_w{0}, g_req_h{0};
std::atomic<bool> g_active{false};
struct Virtual {
  IDXGISwapChain* sc = nullptr;  // identity only
  ID3D11Texture2D* tex = nullptr;
  ID3D11ShaderResourceView* srv = nullptr;
  UINT w = 0, h = 0;
  DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
} V;

void release_virtual() {
  if (V.srv) V.srv->Release();
  if (V.tex) V.tex->Release();
  V.srv = nullptr;
  V.tex = nullptr;
  V.w = V.h = 0;
}

bool real_desc(IDXGISwapChain* sc, DXGI_SWAP_CHAIN_DESC* d) {
  auto get = reinterpret_cast<GetDescFn>(original(sc, vt::SwapChain_GetDesc));
  return SUCCEEDED(get(sc, d));
}

ID3D11Texture2D* real_buffer(IDXGISwapChain* sc) {
  auto get = reinterpret_cast<GetBufferFn>(original(sc, vt::SwapChain_GetBuffer));
  ID3D11Texture2D* bb = nullptr;
  return SUCCEEDED(get(sc, 0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb))) ? bb : nullptr;
}

DXGI_FORMAT view_format(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return f;
  }
}

// The frame that is presented: Frame Generation's proxy back buffer, else the real one.
ID3D11Texture2D* presented(IDXGISwapChain* sc) {
  if (ID3D11Texture2D* p = fg12_proxy_texture(sc)) return p;
  return real_buffer(sc);
}

// ---- the blit: the crop, scaled with a Catmull-Rom filter (9 bilinear taps) ----
constexpr char kShader[] = R"(
Texture2D<float4> src : register(t0);
SamplerState lin : register(s0);
cbuffer C : register(b0) { float4 rect; float4 size; };  // rect: uv of the crop (x0 y0 x1 y1); size: w h 1/w 1/h
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id) {
  V o;
  float2 t = float2((id << 1) & 2, id & 2);
  o.pos = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
  o.uv = t;
  return o;
}
float4 ps(V i) {
  float2 p = lerp(rect.xy, rect.zw, i.uv) * size.xy;
  float2 t1 = floor(p - 0.5) + 0.5;
  float2 f = p - t1;
  float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
  float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
  float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
  float2 w3 = f * f * (-0.5 + 0.5 * f);
  float2 w12 = w1 + w2;
  float2 t0 = (t1 - 1) * size.zw, t3 = (t1 + 2) * size.zw, t12 = (t1 + w2 / w12) * size.zw;
  float4 r = 0;
  r += src.SampleLevel(lin, float2(t0.x, t0.y), 0) * w0.x * w0.y;
  r += src.SampleLevel(lin, float2(t12.x, t0.y), 0) * w12.x * w0.y;
  r += src.SampleLevel(lin, float2(t3.x, t0.y), 0) * w3.x * w0.y;
  r += src.SampleLevel(lin, float2(t0.x, t12.y), 0) * w0.x * w12.y;
  r += src.SampleLevel(lin, float2(t12.x, t12.y), 0) * w12.x * w12.y;
  r += src.SampleLevel(lin, float2(t3.x, t12.y), 0) * w3.x * w12.y;
  r += src.SampleLevel(lin, float2(t0.x, t3.y), 0) * w0.x * w3.y;
  r += src.SampleLevel(lin, float2(t12.x, t3.y), 0) * w12.x * w3.y;
  r += src.SampleLevel(lin, float2(t3.x, t3.y), 0) * w3.x * w3.y;
  return max(r, 0);
}
)";

struct Blit {
  bool tried = false, ok = false;
  ID3D11Device* dev = nullptr;
  ID3DDeviceContextState* state = nullptr;
  ID3D11VertexShader* vs = nullptr;
  ID3D11PixelShader* ps = nullptr;
  ID3D11Buffer* cb = nullptr;
  ID3D11SamplerState* lin = nullptr;
  ID3D11RasterizerState* rs = nullptr;
  ID3D11DepthStencilState* ds = nullptr;
  ID3D11BlendState* blend = nullptr;
} B;

bool make_blit(ID3D11Device* dev) {
  if (B.tried) return B.ok && B.dev == dev;
  B.tried = true;
  B.dev = dev;
  ID3D11Device1* dev1 = nullptr;
  if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device1), reinterpret_cast<void**>(&dev1)))) return false;
  D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel();
  HRESULT hr = dev1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr, &B.state);
  dev1->Release();
  if (FAILED(hr)) return false;
  std::string vsrc = std::string(kShader) + "\nV main(uint vid : SV_VertexID) { return vs(vid); }\n";
  std::string psrc = std::string(kShader) + "\nfloat4 main(V i) : SV_Target { return ps(i); }\n";
  ID3DBlob* vb = kernels::compile_code(vsrc.data(), vsrc.size(), "aegis_vswap_vs.hlsl", "vs_5_0");
  ID3DBlob* pb = kernels::compile_code(psrc.data(), psrc.size(), "aegis_vswap_ps.hlsl", "ps_5_0");
  if (vb) dev->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), nullptr, &B.vs);
  if (pb) dev->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), nullptr, &B.ps);
  if (vb) vb->Release();
  if (pb) pb->Release();
  D3D11_BUFFER_DESC bd{};
  bd.ByteWidth = 32;
  bd.Usage = D3D11_USAGE_DYNAMIC;
  bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  dev->CreateBuffer(&bd, nullptr, &B.cb);
  D3D11_SAMPLER_DESC sd{};
  sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sd.MaxLOD = D3D11_FLOAT32_MAX;
  dev->CreateSamplerState(&sd, &B.lin);
  D3D11_RASTERIZER_DESC r{};
  r.FillMode = D3D11_FILL_SOLID;
  r.CullMode = D3D11_CULL_NONE;
  dev->CreateRasterizerState(&r, &B.rs);
  D3D11_DEPTH_STENCIL_DESC dsd{};
  dev->CreateDepthStencilState(&dsd, &B.ds);
  D3D11_BLEND_DESC b{};
  b.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  dev->CreateBlendState(&b, &B.blend);
  B.ok = B.vs && B.ps && B.cb && B.lin && B.rs && B.ds && B.blend;
  ACO_LOG("vswap: blit %s", B.ok ? "ready" : "failed");
  return B.ok;
}

void blit(ID3D11Device* dev, ID3D11DeviceContext* imm, ID3D11ShaderResourceView* src, UINT sw, UINT sh,
          ID3D11Texture2D* dst, const float rect[4]) {
  if (!make_blit(dev)) return;
  D3D11_TEXTURE2D_DESC d;
  dst->GetDesc(&d);
  if (!(d.BindFlags & D3D11_BIND_RENDER_TARGET)) return;
  ID3D11DeviceContext1* imm1 = nullptr;
  if (FAILED(imm->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&imm1)))) return;
  ID3D10Multithread* mt = nullptr;
  if (FAILED(imm->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(&mt)))) mt = nullptr;
  if (mt) mt->Enter();
  ++g_ctx_gate_exempt;
  ID3DDeviceContextState* prev = nullptr;
  imm1->SwapDeviceContextState(B.state, &prev);
  ID3D11RenderTargetView* rtv = nullptr;
  D3D11_RENDER_TARGET_VIEW_DESC rd{};
  rd.Format = view_format(d.Format);
  rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
  D3D11_MAPPED_SUBRESOURCE m{};
  if (SUCCEEDED(dev->CreateRenderTargetView(dst, &rd, &rtv)) && SUCCEEDED(imm->Map(B.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
    float c[8] = {rect[0], rect[1], rect[2], rect[3], float(sw), float(sh), 1.0f / float(sw), 1.0f / float(sh)};
    memcpy(m.pData, c, sizeof(c));
    imm->Unmap(B.cb, 0);
    D3D11_VIEWPORT vp{0, 0, float(d.Width), float(d.Height), 0, 1};
    imm->RSSetViewports(1, &vp);
    imm->RSSetState(B.rs);
    imm->OMSetRenderTargets(1, &rtv, nullptr);
    imm->OMSetBlendState(B.blend, nullptr, 0xffffffff);
    imm->OMSetDepthStencilState(B.ds, 0);
    imm->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    imm->IASetInputLayout(nullptr);
    imm->VSSetShader(B.vs, nullptr, 0);
    imm->PSSetShader(B.ps, nullptr, 0);
    imm->PSSetConstantBuffers(0, 1, &B.cb);
    imm->PSSetShaderResources(0, 1, &src);
    imm->PSSetSamplers(0, 1, &B.lin);
    imm->Draw(3, 0);
    ID3D11RenderTargetView* none = nullptr;
    imm->OMSetRenderTargets(1, &none, nullptr);
    ID3D11ShaderResourceView* nsrv = nullptr;
    imm->PSSetShaderResources(0, 1, &nsrv);
  }
  if (rtv) rtv->Release();
  imm1->SwapDeviceContextState(prev, nullptr);
  if (prev) prev->Release();
  --g_ctx_gate_exempt;
  if (mt) {
    mt->Leave();
    mt->Release();
  }
  imm1->Release();
}

}  // namespace

void vswap_request(UINT w, UINT h) {
  if (g_req_w.load() == w && g_req_h.load() == h) return;
  g_req_w = w;
  g_req_h = h;
  ACO_LOG("vswap: %s", w ? "requested" : "released");
  if (w) ACO_LOG("vswap: the game is shown a %ux%u window", w, h);
  display_set_virtual_size(int(w), int(h));
}

bool vswap_active() { return g_active.load(std::memory_order_relaxed); }

bool vswap_size(UINT* w, UINT* h, float* crop_w) {
  std::lock_guard lk(g_mu);
  if (!g_active.load() || !V.sc) return false;
  DXGI_SWAP_CHAIN_DESC d{};
  if (!real_desc(V.sc, &d) || !d.BufferDesc.Height) return false;
  *w = V.w;
  *h = V.h;
  *crop_w = float(d.BufferDesc.Width) * float(V.h) / float(d.BufferDesc.Height);
  return true;
}

bool vswap_resize(IDXGISwapChain* sc, UINT w, UINT h, DXGI_FORMAT f) {
  std::lock_guard lk(g_mu);
  DXGI_SWAP_CHAIN_DESC d{};
  if (!real_desc(sc, &d)) return false;
  if (!w || !h) {  // the window's size, as the game is shown it
    RECT r{};
    GetClientRect(d.OutputWindow, &r);
    if (!w) w = UINT(r.right - r.left);
    if (!h) h = UINT(r.bottom - r.top);
  }
  const DXGI_FORMAT fmt = f == DXGI_FORMAT_UNKNOWN ? d.BufferDesc.Format : f;
  const UINT rw = g_req_w.load(), rh = g_req_h.load();
  if (rw && w == rw && h == rh && fmt == d.BufferDesc.Format) {
    release_virtual();
    ID3D11Texture2D* bb = real_buffer(sc);
    if (!bb) return false;
    D3D11_TEXTURE2D_DESC td;
    bb->GetDesc(&td);
    ID3D11Device* dev = nullptr;
    bb->GetDevice(&dev);
    bb->Release();
    td.Width = w;
    td.Height = h;
    td.BindFlags |= D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = 0;
    td.CPUAccessFlags = 0;
    td.Usage = D3D11_USAGE_DEFAULT;
    HRESULT hr = dev ? dev->CreateTexture2D(&td, nullptr, &V.tex) : E_FAIL;
    if (SUCCEEDED(hr)) {
      D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
      sd.Format = view_format(td.Format);
      sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
      sd.Texture2D.MipLevels = 1;
      hr = dev->CreateShaderResourceView(V.tex, &sd, &V.srv);
    }
    if (dev) dev->Release();
    ACO_LOG("vswap: game's ResizeBuffers %ux%u kept off the swapchain (%ux%u); its frame is ours -> 0x%08lx", w, h,
            d.BufferDesc.Width, d.BufferDesc.Height, hr);
    if (FAILED(hr)) {
      release_virtual();
      g_active = false;
      return false;
    }
    V.sc = sc;
    V.w = w;
    V.h = h;
    V.fmt = fmt;
    g_active = true;
    return true;
  }
  if (g_active.load() && V.sc == sc) {
    release_virtual();
    g_active = false;
    if (w == d.BufferDesc.Width && h == d.BufferDesc.Height && fmt == d.BufferDesc.Format) {
      ACO_LOG("vswap: game back at the swapchain's %ux%u (no ResizeBuffers)", w, h);
      return true;
    }
    ACO_LOG("vswap: game leaves the virtual size for %ux%u (a real ResizeBuffers)", w, h);
  }
  return false;
}

bool vswap_get_buffer(IDXGISwapChain* sc, UINT index, REFIID riid, void** out) {
  std::lock_guard lk(g_mu);
  if (!g_active.load() || V.sc != sc || !V.tex || index != 0 || !out) return false;
  return SUCCEEDED(V.tex->QueryInterface(riid, out));
}

void vswap_adjust_desc(IDXGISwapChain* sc, UINT* w, UINT* h) {
  if (!g_active.load(std::memory_order_relaxed)) return;
  std::lock_guard lk(g_mu);
  if (V.sc != sc || !V.w) return;
  if (w) *w = V.w;
  if (h) *h = V.h;
}

bool vswap_real_size(IDXGISwapChain* sc, UINT* w, UINT* h) {
  DXGI_SWAP_CHAIN_DESC d{};
  if (!real_desc(sc, &d)) return false;
  *w = d.BufferDesc.Width;
  *h = d.BufferDesc.Height;
  return true;
}

void vswap_present(IDXGISwapChain* sc, float crop_x) {
  std::lock_guard lk(g_mu);
  if (!g_active.load() || V.sc != sc || !V.srv) return;
  ID3D11Texture2D* dst = presented(sc);
  if (!dst) return;
  D3D11_TEXTURE2D_DESC d;
  dst->GetDesc(&d);
  const float cw = std::min(float(V.w), float(d.Width) * float(V.h) / float(d.Height));
  const float x0 = std::max(0.0f, std::min(float(V.w) - cw, crop_x));
  const float rect[4] = {x0 / float(V.w), 0.0f, (x0 + cw) / float(V.w), 1.0f};
  ID3D11Device* dev = nullptr;
  dst->GetDevice(&dev);
  ID3D11DeviceContext* imm = nullptr;
  if (dev) dev->GetImmediateContext(&imm);
  if (imm) blit(dev, imm, V.srv, V.w, V.h, dst, rect);
  if (imm) imm->Release();
  if (dev) dev->Release();
  dst->Release();
}

ID3D11Texture2D* vswap_frame(IDXGISwapChain* sc) {
  if (g_active.load()) {
    std::lock_guard lk(g_mu);
    if (V.sc == sc) return presented(sc);
  }
  ID3D11Texture2D* bb = nullptr;
  return SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb))) ? bb : nullptr;
}

}  // namespace aco

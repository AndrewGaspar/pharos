// Are the depth of field and the glow round again with half the pixels in a row? The game's own shaders blur one bright spot at the full width, at half the
// width as the game does it, and at half the width with src/stereo/eye_blur.h. The steps are what such a pass is given usually (1/width, 1/height); what
// the engine really writes shows only the lab's log. Direct3D 11, no window, nothing of the game is written. Run by tools/lab/eye-blur-test.
//   eye-blur-test.exe ShaderDataDX11.bin
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <vector>

#include "stereo/eye_blur.h"

using Microsoft::WRL::ComPtr;
using namespace aco;
#define CHECK(x)                                                                            \
  do {                                                                                      \
    const HRESULT hr_ = (x);                                                                \
    if (FAILED(hr_)) printf("FAILED 0x%08lx line %d: %s\n", hr_, __LINE__, #x), exit(1);     \
  } while (0)
namespace {
ComPtr<ID3D11Device> dev;
ComPtr<ID3D11DeviceContext> ctx;
std::vector<uint8_t> file;
int failed = 0;
constexpr UINT W = 640, H = 360;

void expect(bool ok, const char* what) {
  if (!ok) ++failed;
  printf("  %s: %s\n", what, ok ? "ok" : "FAILED");
}

ComPtr<ID3D11PixelShader> game_shader(uint64_t hash) {
  uint8_t key[12] = {'D', 'X', 'B', 'C'};
  memcpy(key + 4, &hash, 8);
  ComPtr<ID3D11PixelShader> ps;
  for (size_t i = 0; i + 32 < file.size(); ++i) {
    if (file[i] != 'D' || memcmp(&file[i], key, sizeof(key))) continue;
    uint32_t size;
    memcpy(&size, &file[i + 24], 4);
    if (size > file.size() - i) continue;
    CHECK(dev->CreatePixelShader(&file[i], size, nullptr, &ps));
    return ps;
  }
  printf("FAILED: shader %016llx isn't in this file\n", static_cast<unsigned long long>(hash));
  exit(1);
}

struct Picture {
  UINT w = 0;
  ComPtr<ID3D11Texture2D> tex;
  ComPtr<ID3D11ShaderResourceView> srv;
  ComPtr<ID3D11RenderTargetView> rtv;
};
Picture picture(UINT w, const std::function<float(UINT, UINT)>& f = {}) {
  std::vector<float> px;
  for (UINT y = 0; f && y < H; ++y)
    for (UINT x = 0; x < w; ++x) {
      const float v = f(x, y);
      px.insert(px.end(), {v, v, v, 1});
    }
  Picture p{w, {}, {}, {}};
  const D3D11_TEXTURE2D_DESC d{w, H, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, 0};
  const D3D11_SUBRESOURCE_DATA s{px.data(), w * 16, 0};
  CHECK(dev->CreateTexture2D(&d, f ? &s : nullptr, &p.tex));
  CHECK(dev->CreateShaderResourceView(p.tex.Get(), nullptr, &p.srv));
  CHECK(dev->CreateRenderTargetView(p.tex.Get(), nullptr, &p.rtv));
  return p;
}

// How far the light reaches: twice the standard deviation, in pixels of the monitor, and where its middle is.
struct Spot {
  double x, y, sideways, upwards, light;
};
Spot spot(const Picture& p) {
  D3D11_TEXTURE2D_DESC d;
  p.tex->GetDesc(&d);
  d.Usage = D3D11_USAGE_STAGING;
  d.BindFlags = 0;
  d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ComPtr<ID3D11Texture2D> copy;
  CHECK(dev->CreateTexture2D(&d, nullptr, &copy));
  ctx->CopyResource(copy.Get(), p.tex.Get());
  D3D11_MAPPED_SUBRESOURCE m;
  CHECK(ctx->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &m));
  double n = 0, sx = 0, sy = 0, xx = 0, yy = 0;
  const double step = double(W) / p.w;
  for (UINT y = 0; y < H; ++y)
    for (UINT x = 0; x < p.w; ++x) {
      const double v = reinterpret_cast<const float*>(static_cast<const uint8_t*>(m.pData) + y * m.RowPitch)[x * 4], px = (x + .5) * step, py = y + .5;
      n += v, sx += v * px, sy += v * py, xx += v * px * px, yy += v * py * py;
    }
  ctx->Unmap(copy.Get(), 0);
  sx /= n, sy /= n;
  return {sx, sy, 2 * std::sqrt(xx / n - sx * sx), 2 * std::sqrt(yy / n - sy * sy), n * step};
}

struct Pass {
  uint64_t hash;
  std::vector<float> block;  // as the engine gives it
};
Picture draw(const Pass& pass, UINT w, bool cure, const std::vector<std::pair<UINT, const Picture*>>& in) {
  auto block = pass.block;
  const eye_blur::Pass* known = eye_blur::find(pass.hash);
  if (!known || known->size != block.size() * 4) printf("FAILED: not in the table, or another size\n"), exit(1);
  if (!eye_blur::plausible(*known, reinterpret_cast<const uint8_t*>(block.data()), UINT(block.size() * 4), w, H)) printf("FAILED: its steps are called too long\n"), exit(1);
  if (cure && !eye_blur::halve(*known, reinterpret_cast<uint8_t*>(block.data()), UINT(block.size() * 4))) printf("FAILED: not halved\n"), exit(1);
  const D3D11_BUFFER_DESC bd{UINT(block.size() * 4), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
  const D3D11_SUBRESOURCE_DATA s{block.data(), 0, 0};
  ComPtr<ID3D11Buffer> cb;
  CHECK(dev->CreateBuffer(&bd, &s, &cb));
  Picture out = picture(w);
  ctx->OMSetRenderTargets(1, out.rtv.GetAddressOf(), nullptr);
  for (auto [slot, p] : in) ctx->PSSetShaderResources(slot, 1, p->srv.GetAddressOf());
  const D3D11_VIEWPORT vp{0, 0, float(w), float(H), 0, 1};
  ctx->RSSetViewports(1, &vp);
  ctx->PSSetConstantBuffers(eye_blur::slot, 1, cb.GetAddressOf());
  ctx->PSSetShader(game_shader(pass.hash).Get(), nullptr, 0);
  ctx->Draw(3, 0);
  ID3D11ShaderResourceView* none = nullptr;
  for (auto [slot, p] : in) ctx->PSSetShaderResources(slot, 1, &none);
  return out;
}

// A light 8 pixels of the monitor wide and high, a little off the middle.
Picture light(UINT w) {
  const UINT step = W / w;
  return picture(w, [=](UINT x, UINT y) { return x * step >= 304 && x * step < 312 && y >= 172 && y < 180 ? 1.f : 0.f; });
}

using Blur = std::function<Spot(UINT w, bool cure)>;
void compare(const char* name, const Blur& blur, double tolerance) {
  const Spot full = blur(W, false), wide = blur(W / 2, false), cured = blur(W / 2, true);
  printf("%s: sideways x upwards, pixels of the monitor: full width %.1f x %.1f, half %.1f x %.1f, half with the cure %.1f x %.1f\n", name, full.sideways, full.upwards,
         wide.sideways, wide.upwards, cured.sideways, cured.upwards);
  expect(std::fabs(full.sideways / full.upwards - 1) < tolerance, "round at the full width");
  // The light itself is 8 pixels wide: only what the blur adds to it doubles.
  auto added = [](const Spot& s) { return std::sqrt(s.sideways * s.sideways - 4 * 64 / 12.0); };
  expect(std::fabs(added(wide) / added(full) / 2 - 1) < 0.12, "blurred twice as wide at half the width without the cure");
  expect(std::fabs(cured.sideways / full.sideways - 1) < tolerance && std::fabs(cured.upwards / full.upwards - 1) < 0.02, "as wide and as high with the cure");
  expect(std::fabs(cured.x - full.x) < 1 && std::fabs(cured.y - full.y) < 0.1, "in the same place");
  expect(std::fabs(cured.light / full.light - 1) < 0.05, "as much light");
}

Spot glow(uint64_t hash, int taps, float spacing, UINT w, bool cure) {
  auto steps = [&](float x, float y) {
    std::vector<float> b(taps * 8);
    float sum = 0;
    for (int i = 0; i < taps; ++i) {
      const float at = float(i - taps / 2), weight = std::exp(-at * at / (taps * taps / 18.f));
      b[i * 4] = at * spacing * x, b[i * 4 + 1] = at * spacing * y;
      for (int c = 0; c < 4; ++c) b[(taps + i) * 4 + c] = weight;
      sum += weight;
    }
    for (int i = taps * 4; i < taps * 8; ++i) b[i] /= sum;
    return b;
  };
  const Picture from = light(w), once = draw({hash, steps(1.f / w, 0)}, w, cure, {{86, &from}});
  return spot(draw({hash, steps(0, 1.f / H)}, w, cure, {{86, &once}}));
}

// `sharp`: where the block has its focus, metres (0: the same radius everywhere). The light lies `away` metres from the
// camera that draws, which stands `back` metres behind the game's.
Spot field(const uint64_t (&hash)[3], float radius, UINT w, bool cure, float sharp = 0, float away = 1, float back = 0) {
  // Three directions 120 degrees apart: together a hexagon. A distance block that gives every place the same radius.
  std::vector<float> b(16);
  for (int i = 0; i < 3; ++i) {
    const float a = (90 + 120.f * i) * 3.14159265f / 180;
    b[i * 4] = std::cos(a) / w, b[i * 4 + 1] = std::sin(a) / H;
  }
  b[12] = -radius * sharp, b[13] = radius, b[14] = 1;
  if (back && !eye_blur::move_focus(reinterpret_cast<uint8_t*>(b.data()), 64, back)) printf("FAILED: the focus isn't moved\n"), exit(1);
  const Picture from = light(w), depth = picture(w, [=](UINT, UINT) { return away; });
  const Picture a = draw({hash[0], b}, w, cure, {{86, &depth}, {99, &from}});
  const Picture c = draw({hash[1], b}, w, cure, {{86, &depth}, {99, &from}, {100, &a}});
  return spot(draw({hash[2], b}, w, cure, {{86, &depth}, {99, &a}, {100, &c}}));
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) return 2;
  std::ifstream in(argv[1], std::ios::binary);
  file.assign(std::istreambuf_iterator<char>(in), {});
  CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx));
  ComPtr<IDXGIDevice> dxgi;
  ComPtr<IDXGIAdapter> adapter;
  CHECK(dev.As(&dxgi));
  CHECK(dxgi->GetAdapter(&adapter));
  DXGI_ADAPTER_DESC desc;
  CHECK(adapter->GetDesc(&desc));
  printf("driver: %ls\n", desc.Description);

  constexpr char hlsl[] = "void main(uint i : SV_VertexID, out float4 p : SV_Position, out float4 t : TEXCOORD0) {"
                          "  t = float4(i & 1 ? 2 : 0, i & 2 ? 2 : 0, 0, 0); p = float4(t.x * 2 - 1, 1 - t.y * 2, 0, 1); }";
  ComPtr<ID3DBlob> code, errors;
  CHECK(D3DCompile(hlsl, sizeof(hlsl) - 1, nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &code, &errors));
  ComPtr<ID3D11VertexShader> vs;
  CHECK(dev->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &vs));
  ctx->VSSetShader(vs.Get(), nullptr, 0);
  ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  D3D11_RASTERIZER_DESC rd{};
  rd.FillMode = D3D11_FILL_SOLID, rd.CullMode = D3D11_CULL_NONE, rd.DepthClipEnable = TRUE;
  ComPtr<ID3D11RasterizerState> rs;
  CHECK(dev->CreateRasterizerState(&rd, &rs));
  ctx->RSSetState(rs.Get());
  // The game's own order: s0 takes the nearest pixel, s2 filters.
  for (UINT slot : {0u, 2u}) {
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = slot ? D3D11_FILTER_MIN_MAG_MIP_LINEAR : D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX, sd.ComparisonFunc = D3D11_COMPARISON_NEVER, sd.MaxAnisotropy = 1;
    ComPtr<ID3D11SamplerState> s;
    CHECK(dev->CreateSamplerState(&sd, &s));
    ctx->PSSetSamplers(slot, 1, s.GetAddressOf());
  }

  printf("which pictures, which blocks\n");
  bool half = true, full = true;
  for (auto [w, h] : {std::pair{3840u, 2160u}, {2560u, 1440u}, {5120u, 1440u}, {3440u, 1440u}, {1920u, 1200u}})
    for (UINT by = 1; h / by >= 3; by *= 2)  // rounded up and down
      for (UINT up : {0u, 1u}) {
        auto part = [&](UINT n, UINT d) { return (n + up * (d - 1)) / d; };
        half &= eye_blur::half_as_wide(part(w / 2, by), part(h, by), float(w) / h);
        full &= !eye_blur::half_as_wide(part(w, by), part(h, by), float(w) / h);
      }
  expect(half, "each level of half the width is known as such, down to 3 rows");
  expect(full, "none of the full width is");
  expect(!eye_blur::half_as_wide(0, 0, 1.78f) && !eye_blur::half_as_wide(1024, 1024, 1.78f), "nor no picture, nor a square one");
  float wrong[120]{};
  auto fits = [&](float v) { return wrong[4] = v, eye_blur::plausible(*eye_blur::find(eye_blur::passes[7].hash), reinterpret_cast<const uint8_t*>(wrong), sizeof(wrong), 1920, 2160); };
  expect(fits(14.f / 1920) && !fits(1) && !fits(-3000) && !fits(NAN) && !fits(INFINITY), "a step of 14 pixels fits; 1, -3000, not a number and infinity don't");

  constexpr auto& p = eye_blur::passes;  // depth of field 0..5: two of each step; glow 6..8
  for (float radius : {6.f, 20.f})
    for (int kind : {0, 1}) {
      char name[80];
      snprintf(name, sizeof(name), "depth of field, shaders %d, radius %.0f", kind, radius);
      compare(name, [&](UINT w, bool cure) { return field({p[kind].hash, p[2 + kind].hash, p[4 + kind].hash}, radius, w, cure); }, 0.12);
    }
  for (float spacing : {1.f, 2.f}) {
    char name[80];
    snprintf(name, sizeof(name), "glow, 15 steps of %.0f", spacing);
    compare(name, [&](UINT w, bool cure) { return glow(p[7].hash, 15, spacing, w, cure); }, 0.12);
    snprintf(name, sizeof(name), "glow, 7 steps of %.0f", spacing);
    compare(name, [&](UINT w, bool cure) { return glow(p[8].hash, 7, spacing, w, cure); }, 0.12);
  }
  // The person's cutscene: a face 1.5 m from the game's camera, drawn from 1.02 m farther back.
  for (int kind : {0, 1}) {
    const uint64_t hash[]{p[kind].hash, p[2 + kind].hash, p[4 + kind].hash};
    auto size = [&](float away, float back) { return field(hash, 20, W, false, 1.5f, away, back).sideways; };
    const double game = size(1.5f, 0), left = size(2.52f, 0), moved = size(2.52f, 1.02f), sky = size(3000, 0), sky_moved = size(3000, 1.02f);
    printf("depth of field, shaders %d: a face 1.5 m away %.1f wide; from 1.02 m farther back %.1f, with the focus moved %.1f; the background %.1f and %.1f\n", kind, game,
           left, moved, sky, sky_moved);
    expect(std::fabs(moved / game - 1) < .01 && left > 1.3 * game, "the head window keeps the face sharp");
    expect(std::fabs(sky_moved / sky - 1) < .02, "and the background as soft");
  }
  float block[16]{};
  auto moves = [&](float a, float b2, float back) {
    float m = 0;
    block[12] = a, block[13] = b2;
    return eye_blur::move_focus(reinterpret_cast<uint8_t*>(block), 64, back) && eye_blur::focus_of(reinterpret_cast<uint8_t*>(block), 64, &m) ? m : -1;
  };
  expect(std::fabs(moves(-30, 20, 1) - 2.5f) < 1e-4 && std::fabs(moves(30, -20, -1) - .5f) < 1e-4 && std::fabs(moves(-30, 20, -3) - .1f) < 1e-4, "farther, nearer, and never behind the camera");
  expect(moves(0, 20, 1) < 0 && moves(20, 20, 1) < 0 && moves(-30, 0, 1) < 0 && moves(NAN, 20, 1) < 0, "a block without a focus stays");
  printf(failed ? "FAILED: %d\n" : "PASSED\n", failed);
  return failed != 0;
}

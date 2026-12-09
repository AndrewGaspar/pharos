// Build with MinGW C++20, -Isrc -static -ld3d11 -ld3dcompiler. Runs without a game or swapchain.
#include "dlss/color_blit.h"
#include "fg/d3d11-region.h"

#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

using aco::FgSceneRegion;
using Microsoft::WRL::ComPtr;

namespace {
constexpr UINT width = 1280, height = 720;
constexpr FgSceneRegion active{111, 49, 1040, 576};

bool test_regions() {
  using aco::matched_fg_scene_region;
  using aco::raster_scene_region;
  const auto fractional = raster_scene_region(110.8, 49.22, 1040.4, 575.9, width, height);
  const auto full = matched_fg_scene_region({}, {}, width, height);
  FgSceneRegion moved = active;
  ++moved.x;
  return fractional == active && full == FgSceneRegion{0, 0, width, height} &&
         matched_fg_scene_region(active, active, width, height) == active &&
         !matched_fg_scene_region(active, moved, width, height) &&
         !matched_fg_scene_region(active, {}, width, height) &&
         !matched_fg_scene_region(active, active, 0, 0) && !matched_fg_scene_region({}, {}, 0, 0) &&
         !raster_scene_region(-2, 0, width, height, width, height) &&
         !raster_scene_region(0, 0, width, height + 2, width, height) &&
         !raster_scene_region(0, 0, 0, height, width, height) &&
         !raster_scene_region(std::numeric_limits<double>::infinity(), 0, width, height, width, height);
}

ComPtr<ID3D11Texture2D> texture(ID3D11Device* device, UINT w, UINT h, const uint32_t* pixels = nullptr,
                              bool read = false, DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM, UINT bind = 0) {
  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = w;
  desc.Height = h;
  desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
  desc.Format = format;
  desc.Usage = read ? D3D11_USAGE_STAGING : D3D11_USAGE_DEFAULT;
  desc.CPUAccessFlags = read ? D3D11_CPU_ACCESS_READ : 0;
  desc.BindFlags = bind;
  D3D11_SUBRESOURCE_DATA data{pixels, w * 4, 0};
  ComPtr<ID3D11Texture2D> result;
  device->CreateTexture2D(&desc, pixels ? &data : nullptr, &result);
  return result;
}

std::vector<uint32_t> contents(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* src, UINT w, UINT h) {
  D3D11_TEXTURE2D_DESC desc{};
  src->GetDesc(&desc);
  auto staging = texture(dev, w, h, nullptr, true, desc.Format);
  if (!staging) return {};
  ctx->CopyResource(staging.Get(), src);
  D3D11_MAPPED_SUBRESOURCE map{};
  if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map))) return {};
  std::vector<uint32_t> pixels(size_t(w) * h);
  for (UINT y = 0; y < h; ++y)
    memcpy(pixels.data() + y * w, static_cast<const uint8_t*>(map.pData) + y * map.RowPitch, w * 4);
  ctx->Unmap(staging.Get(), 0);
  return pixels;
}

std::vector<uint32_t> scene(unsigned eye, unsigned square_x) {
  std::vector<uint32_t> pixels(active.width * active.height, eye ? 0xff283537u : 0xff312732u);
  for (unsigned y = 200; y < 344; ++y)
    std::fill_n(pixels.begin() + y * active.width + square_x, 144, 0xffffffffu);
  // A motionless HUD marker is inside the fitted scene.
  for (unsigned y = 29; y < 49; ++y) std::fill_n(pixels.begin() + y * active.width + 43, 40, 0xff4ac6f9u);
  return pixels;
}

bool test_eye(ID3D11Device* device, ID3D11DeviceContext* context, unsigned eye) {
  const auto rendered_scene = scene(eye, 420 + 96 * eye);
  const auto interpolated_scene = scene(eye, 372 + 96 * eye);
  std::vector<uint32_t> rendered(width * height, 0xff000000u);
  // A separate marker overlaps a black bar. The entire outside region is copied verbatim.
  for (unsigned y = 6; y < 20; ++y) std::fill_n(rendered.begin() + y * width + 8, 33, 0xffa4f080u);
  for (unsigned y = 0; y < active.height; ++y)
    std::copy_n(rendered_scene.data() + y * active.width, active.width,
                rendered.data() + (y + active.y) * width + active.x);
  auto full = texture(device, width, height, rendered.data());
  auto cropped = texture(device, active.width, active.height);
  auto generation = texture(device, active.width, active.height, interpolated_scene.data());
  auto composed = texture(device, width, height);
  if (!full || !cropped || !generation || !composed) return false;
  aco::copy_scene_region(context, cropped.Get(), full.Get(), active);
  if (contents(device, context, cropped.Get(), active.width, active.height) != rendered_scene) return false;
  aco::place_scene_region(context, composed.Get(), full.Get(), generation.Get(), active);
  auto output = contents(device, context, composed.Get(), width, height);
  if (output.size() != rendered.size() || contents(device, context, full.Get(), width, height) != rendered) return false;
  unsigned changed_inside = 0, changed_outside = 0, wrong_inside = 0;
  for (unsigned y = 0; y < height; ++y)
    for (unsigned x = 0; x < width; ++x) {
      const unsigned index = y * width + x;
      if (x < active.x || x >= active.x + active.width || y < active.y || y >= active.y + active.height) {
        changed_outside += output[index] != rendered[index];
      } else {
        changed_inside += output[index] != rendered[index];
        wrong_inside += output[index] != interpolated_scene[(y - active.y) * active.width + x - active.x];
      }
    }
  std::printf("eye %u scene changed %u, scene mismatched %u, outside changed %u\n", eye, changed_inside,
              wrong_inside, changed_outside);
  return changed_inside == 2 * 48 * 144 && !wrong_inside && !changed_outside;
}

bool test_bgra_swatches(ID3D11Device* device, ID3D11DeviceContext* ctx, unsigned w, unsigned h, bool resize) {
  const unsigned src_w = resize ? w / 2 : w, src_h = resize ? h / 2 : h;
  constexpr uint32_t rgba[] = {0x832910e1, 0xaa8732cd, 0x54c75c1c};
  constexpr uint32_t bgra[] = {0x83e11029, 0xaacd3287, 0x541c5cc7};
  std::vector<uint32_t> swatches(src_w * src_h);
  for (unsigned y = 0; y < src_h; ++y)
    for (unsigned x = 0; x < src_w; ++x) swatches[y * src_w + x] = rgba[x * 3 / src_w];
  auto source = texture(device, src_w, src_h, swatches.data(), false, DXGI_FORMAT_R8G8B8A8_UNORM,
                        D3D11_BIND_SHADER_RESOURCE);
  auto target = texture(device, w, h, nullptr, false, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_RENDER_TARGET);
  if (!source || !target) return false;
  ComPtr<ID3D11ShaderResourceView> srv;
  ComPtr<ID3D11RenderTargetView> rtv;
  if (FAILED(device->CreateShaderResourceView(source.Get(), nullptr, &srv)) ||
      FAILED(device->CreateRenderTargetView(target.Get(), nullptr, &rtv))) return false;
  constexpr auto& code = aco::kernels::kColorBlit;
  ComPtr<ID3DBlob> vertex, pixel;
  if (FAILED(D3DCompile(code, sizeof(code) - 1, "blit", nullptr, nullptr, "vsmain", "vs_5_0", 0, 0, &vertex, nullptr)) ||
      FAILED(D3DCompile(code, sizeof(code) - 1, "blit", nullptr, nullptr, "psmain", "ps_5_0", 0, 0, &pixel, nullptr)))
    return false;
  ComPtr<ID3D11VertexShader> vs;
  ComPtr<ID3D11PixelShader> ps;
  if (FAILED(device->CreateVertexShader(vertex->GetBufferPointer(), vertex->GetBufferSize(), nullptr, &vs)) ||
      FAILED(device->CreatePixelShader(pixel->GetBufferPointer(), pixel->GetBufferSize(), nullptr, &ps))) return false;
  D3D11_SAMPLER_DESC sampling{};
  sampling.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  sampling.AddressU = sampling.AddressV = sampling.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampling.ComparisonFunc = D3D11_COMPARISON_ALWAYS;
  sampling.MaxLOD = D3D11_FLOAT32_MAX;
  ComPtr<ID3D11SamplerState> sampler;
  if (FAILED(device->CreateSamplerState(&sampling, &sampler))) return false;
  D3D11_VIEWPORT viewport{0, 0, float(w), float(h), 0, 1};
  ctx->ClearState();
  ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
  ctx->RSSetViewports(1, &viewport);
  ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ctx->VSSetShader(vs.Get(), nullptr, 0);
  ctx->PSSetShader(ps.Get(), nullptr, 0);
  ctx->PSSetShaderResources(0, 1, srv.GetAddressOf());
  ctx->PSSetSamplers(0, 1, sampler.GetAddressOf());
  ctx->Draw(3, 0);
  ctx->ClearState();
  const auto result = contents(device, ctx, target.Get(), w, h);
  if (result.size() != size_t(w) * h) return false;
  unsigned mismatch = 0;
  for (unsigned i = 0; i < 3; ++i)
    mismatch += result[(h / 2) * w + (2 * i + 1) * w / 6] != bgra[i];
  std::printf("RGBA %ux%u to BGRA %ux%u: %u of 3 swatches mismatched\n", src_w, src_h, w, h, mismatch);
  return mismatch == 0;
}
}  // namespace

int main() {
  if (const char* output = std::getenv("DLSSG_OUT")) std::freopen(output, "w", stdout);
  if (!test_regions()) return std::puts("FAIL region guards"), 1;
  std::puts("Bounds, full extent, fractional, mixed and minimized controls passed");
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                               &device, nullptr, &context)))
    return std::puts("FAIL device"), 1;
  const bool valid = test_eye(device.Get(), context.Get(), 0) && test_eye(device.Get(), context.Get(), 1) &&
                     test_bgra_swatches(device.Get(), context.Get(), width, height, false) &&
                     test_bgra_swatches(device.Get(), context.Get(), active.width, active.height, true);
  return valid ? 0 : 1;
}

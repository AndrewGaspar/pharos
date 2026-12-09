// Build with MinGW C++20, -Isrc -static -ld3d11. Runs against DXVK without a game or swapchain.
#include "fg/d3d11-region.h"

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
                              bool read = false) {
  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = w;
  desc.Height = h;
  desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
  desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.Usage = read ? D3D11_USAGE_STAGING : D3D11_USAGE_DEFAULT;
  desc.CPUAccessFlags = read ? D3D11_CPU_ACCESS_READ : 0;
  D3D11_SUBRESOURCE_DATA data{pixels, w * 4, 0};
  ComPtr<ID3D11Texture2D> result;
  device->CreateTexture2D(&desc, pixels ? &data : nullptr, &result);
  return result;
}

std::vector<uint32_t> contents(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* src, UINT w, UINT h) {
  auto staging = texture(dev, w, h, nullptr, true);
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
  return test_eye(device.Get(), context.Get(), 0) && test_eye(device.Get(), context.Get(), 1) ? 0 : 1;
}

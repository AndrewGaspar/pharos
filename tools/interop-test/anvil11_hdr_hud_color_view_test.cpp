#include "ports/anvil11_hdr_hud_views.h"

#include <wrl/client.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {
using anvil11::hdr::hud::native_color_array_view;
using Microsoft::WRL::ComPtr;

constexpr UINT kWidth = 1280, kHeight = 720;
constexpr auto kFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr D3D11_TEXTURE2D_DESC kColor{kWidth, kHeight, 1, 1, kFormat, {2, 0}, D3D11_USAGE_DEFAULT,
                                    D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
constexpr auto kAlias = [] {
  D3D11_RENDER_TARGET_VIEW_DESC view{};
  view.Format = kFormat;
  view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY;
  view.Texture2DMSArray = {0, 1};
  return view;
}();
static_assert(D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY == 7);

constexpr bool texture_variant(auto edit) {
  auto texture = kColor;
  edit(texture);
  return native_color_array_view(texture, kAlias, kWidth, kHeight);
}

constexpr bool view_variant(auto edit) {
  auto view = kAlias;
  edit(view);
  return native_color_array_view(kColor, view, kWidth, kHeight);
}

static_assert(native_color_array_view(kColor, kAlias, kWidth, kHeight));
static_assert(!texture_variant([](auto& d) { d.Width--; }));
static_assert(!texture_variant([](auto& d) { d.Height++; }));
static_assert(!texture_variant([](auto& d) { d.ArraySize = 2; }));
static_assert(!texture_variant([](auto& d) { d.MipLevels = 2; }));
static_assert(!texture_variant([](auto& d) { d.SampleDesc.Count = 4; }));
static_assert(!texture_variant([](auto& d) { d.SampleDesc.Quality = 1; }));
static_assert(!texture_variant([](auto& d) { d.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS; }));
static_assert(!texture_variant([](auto& d) { d.Usage = D3D11_USAGE_STAGING; }));
static_assert(!view_variant([](auto& d) { d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY; }));
static_assert(!view_variant([](auto& d) { d.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB; }));
static_assert(!view_variant([](auto& d) { d.Texture2DMSArray.FirstArraySlice = 1; }));
static_assert(!view_variant([](auto& d) { d.Texture2DMSArray.ArraySize = 2; }));

void require(bool ok, const char* operation) {
  if (ok) return;
  std::fprintf(stderr, "FAIL: %s\n", operation);
  std::exit(1);
}
}  // namespace

int main() {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                     D3D11_SDK_VERSION, &device, nullptr, &context)), "D3D11 software device");
  UINT levels = 0;
  auto multisample = kColor;
  require(device->CheckMultisampleQualityLevels(kFormat, multisample.SampleDesc.Count, &levels) == S_OK, "check RGBA8 2x MSAA");
  if (!levels) {
    std::puts("This D3D11 device exposes no RGBA8 2x MSAA. Checking driver alias semantics at 4x.");
    multisample.SampleDesc.Count = 4;
    require(device->CheckMultisampleQualityLevels(kFormat, multisample.SampleDesc.Count, &levels) == S_OK && levels,
            "check RGBA8 4x MSAA");
  }
  ComPtr<ID3D11Texture2D> source, resolved, staging;
  require(device->CreateTexture2D(&multisample, nullptr, &source) == S_OK, "1280x720 RGBA8 MSAA texture");
  auto desc = kColor;
  desc.SampleDesc.Count = 1;
  require(device->CreateTexture2D(&desc, nullptr, &resolved) == S_OK, "resolve target");
  desc.Usage = D3D11_USAGE_STAGING;
  desc.BindFlags = 0;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  require(device->CreateTexture2D(&desc, nullptr, &staging) == S_OK, "staging texture");
  ComPtr<ID3D11RenderTargetView> plain, alias;
  require(device->CreateRenderTargetView(source.Get(), nullptr, &plain) == S_OK &&
          device->CreateRenderTargetView(source.Get(), &kAlias, &alias) == S_OK, "create equivalent real RTVs");
  D3D11_RENDER_TARGET_VIEW_DESC actual_view{};
  alias->GetDesc(&actual_view);
  D3D11_TEXTURE2D_DESC actual_texture{};
  source->GetDesc(&actual_texture);
  require(native_color_array_view(actual_texture, actual_view, kWidth, kHeight) == (multisample.SampleDesc.Count == 2),
          "real array alias must meet the exact 2x admission guard");

  const auto clear = [&](ID3D11RenderTargetView* view) {
    const float purple[]{1, 0, 1, 1};
    context->ClearRenderTargetView(view, purple);
    context->ResolveSubresource(resolved.Get(), 0, source.Get(), 0, kFormat);
    context->CopyResource(staging.Get(), resolved.Get());
    D3D11_MAPPED_SUBRESOURCE map{};
    require(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map) == S_OK && map.pData && map.RowPitch >= 4 * kWidth,
            "read the resolved color");
    std::vector<uint8_t> bytes(size_t(4) * kWidth * kHeight);
    for (UINT y = 0; y < kHeight; ++y)
      std::memcpy(bytes.data() + size_t(4) * kWidth * y, static_cast<const uint8_t*>(map.pData) + size_t(map.RowPitch) * y,
                  size_t(4) * kWidth);
    context->Unmap(staging.Get(), 0);
    return bytes;
  };
  const auto expected = clear(plain.Get());
  const float black[]{0, 0, 0, 0};
  context->ClearRenderTargetView(plain.Get(), black);
  require(clear(alias.Get()) == expected && expected[0] == 255 && expected[1] == 0 && expected[2] == 255 && expected[3] == 255,
          "RTV alias clear resolves to the identical nonblack image");
  std::printf("One-slice RGBA8 MSAA RTV matches Texture2DMS clear over %zu bytes. Descriptor negatives passed.\n", expected.size());
}

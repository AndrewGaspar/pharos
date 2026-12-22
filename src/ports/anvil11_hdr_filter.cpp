#include "ports/anvil11_hdr_filter.h"

#include <utility>

#include "ports/anvil11_sr.h"

namespace anvil11::hdr {
namespace {
using Microsoft::WRL::ComPtr;

constexpr UINT kConstantSlot = 5;
constexpr SceneFilter kFilters[] = {
    {0x88136cb38cc19618, 1, DXGI_FORMAT_R8_UNORM, true, 48, true, "eagle vision", false},
    {0x8d904efddae3b016, 1, DXGI_FORMAT_R8_UNORM, true, 48, true, "eagle vision (vignette)", false},
    {0xb0d6961abb1e5f53, 2, DXGI_FORMAT_R8_UNORM, true, 560, false, "map", false},
    {0x851eff48eb8672cb, 1, DXGI_FORMAT_R8G8B8A8_UNORM, false, 16, true, "cross-fade", true},
    {0xe3cb46fac391268b, 0, DXGI_FORMAT_UNKNOWN, false, 64, true, "fade", false},
};
}  // namespace

const char kFadeFilter[] = R"(
Texture2D<float4> Scene : register(t0);
Texture2D<float4> Stored : register(t1);
SamplerState SceneSampler : register(s0);
SamplerState StoredSampler : register(s1);
cbuffer Fade : register(b5) { float4 Amount; };
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
  float3 scene = Scene.SampleLevel(SceneSampler, uv, 0).rgb;
  return float4(max(lerp(scene, Stored.SampleLevel(StoredSampler, uv, 0).rgb, Amount.x), 0), 1);
}
)";

const SceneFilter* scene_filter(uint64_t pixel_shader) {
  for (const auto& filter : kFilters)
    if (filter.shader == pixel_shader) return &filter;
  return nullptr;
}

bool copy_texture(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* source,
                  ComPtr<ID3D11Texture2D>& copy, ComPtr<ID3D11ShaderResourceView>& view) {
  D3D11_TEXTURE2D_DESC want{}, have{};
  source->GetDesc(&want);
  if (copy) copy->GetDesc(&have);
  if (!view || have.Width != want.Width || have.Height != want.Height || have.Format != want.Format) {
    want.Usage = D3D11_USAGE_DEFAULT;
    want.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    want.CPUAccessFlags = want.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11ShaderResourceView> srv;
    if (FAILED(device->CreateTexture2D(&want, nullptr, &texture)) ||
        FAILED(device->CreateShaderResourceView(texture.Get(), nullptr, &srv)))
      return false;
    copy = std::move(texture);
    view = std::move(srv);
  }
  context->CopyResource(copy.Get(), source);
  return true;
}

bool FilterDraw::capture(ID3D11Device* device, ID3D11DeviceContext* context, const SceneFilter& filter,
                         ID3D11PixelShader* shader, Extent scene) {
  ComPtr<ID3D11Texture2D> mask;
  if (filter.mask_slot) {
    D3D11_TEXTURE2D_DESC desc{};
    ComPtr<ID3D11ShaderResourceView> view;
    ComPtr<ID3D11Resource> resource;
    context->PSGetShaderResources(filter.mask_slot, 1, &view);
    if (!view) return false;
    view->GetResource(&resource);
    if (FAILED(resource.As(&mask))) return false;
    mask->GetDesc(&desc);
    if ((filter.mask_full && Extent{desc.Width, desc.Height} != scene) || desc.Format != filter.mask_format ||
        desc.ArraySize != 1 || desc.MipLevels != 1 || desc.SampleDesc.Count != 1)
      return false;
  }
  ComPtr<ID3D11Buffer> constants;
  context->PSGetConstantBuffers(kConstantSlot, 1, &constants);
  if (!constants) return false;
  D3D11_BUFFER_DESC buffer{}, have{};
  constants->GetDesc(&buffer);
  if (buffer.ByteWidth != filter.constant_size) return false;
  if (constants_) constants_->GetDesc(&have);
  if (have.ByteWidth != buffer.ByteWidth) {
    const D3D11_BUFFER_DESC own{buffer.ByteWidth, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    ComPtr<ID3D11Buffer> next;
    if (FAILED(device->CreateBuffer(&own, nullptr, &next))) return false;
    constants_ = std::move(next);
  }
  sr::InternalScope internal;
  if (mask && !copy_texture(device, context, mask.Get(), mask_, mask_srv_)) return false;
  context->CopyResource(constants_.Get(), constants.Get());
  ID3D11SamplerState* samplers[kSamplers]{};
  context->PSGetSamplers(0, kSamplers, samplers);
  for (UINT i = 0; i < kSamplers; ++i) samplers_[i].Attach(samplers[i]);
  shader_ = shader;
  filter_ = &filter;
  return true;
}

void FilterDraw::bind(ID3D11DeviceContext* context) const {
  ID3D11SamplerState* samplers[kSamplers];
  for (UINT i = 0; i < kSamplers; ++i) samplers[i] = samplers_[i].Get();
  context->PSSetShader(shader_.Get(), nullptr, 0);
  context->PSSetSamplers(0, kSamplers, samplers);
  context->PSSetConstantBuffers(kConstantSlot, 1, constants_.GetAddressOf());
  if (filter_->mask_slot) context->PSSetShaderResources(filter_->mask_slot, 1, mask_srv_.GetAddressOf());
}

}  // namespace anvil11::hdr

#pragma once
#include <d3dcompiler.h>

#include <initializer_list>

#include "core/log.h"
#include "ports/anvil12_eyes_hook.h"

// What the parts that draw something of their own share. All of it goes past the base's hooks.
namespace anvil12::eyes {
inline constexpr auto readable = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, writes = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

inline ComPtr<ID3D12Resource> texture(UINT w, UINT h, DXGI_FORMAT f, bool written, D3D12_RESOURCE_STATES state) {
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, d.Width = w, d.Height = h, d.DepthOrArraySize = d.MipLevels = 1, d.Format = f, d.SampleDesc.Count = 1;
  if (written) d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_DEFAULT};
  ComPtr<ID3D12Resource> r;
  real<&ID3D12Device::CreateCommittedResource>(g_device.Get(), &where, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r));
  return r;
}
inline void change(ID3D12GraphicsCommandList* list, std::initializer_list<ID3D12Resource*> all, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
  D3D12_RESOURCE_BARRIER x[4]{};
  UINT n = 0;
  for (auto* r : all) x[n++].Transition = {r, 0, a, b};
  real<&ID3D12GraphicsCommandList::ResourceBarrier>(list, n, x);
}
template <size_t N>
ComPtr<ID3D12PipelineState> compute_pipeline(const char (&hlsl)[N], const char* name, ID3D12RootSignature* root) {
  static const auto compile = [] {
    const auto dll = LoadLibraryW(L"d3dcompiler_47.dll");
    return dll ? reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(dll, "D3DCompile")) : nullptr;
  }();
  ComPtr<ID3DBlob> code, errors;
  ComPtr<ID3D12PipelineState> made;
  if (!compile || FAILED(compile(hlsl, N - 1, name, nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors)))
    return ACO_LOG("eyes: the shader for %s can't be compiled: %s", name, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "no compiler"), nullptr;
  D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
  d.pRootSignature = root, d.CS = {code->GetBufferPointer(), code->GetBufferSize()};
  if (const HRESULT hr = real<&ID3D12Device::CreateComputePipelineState>(g_device.Get(), &d, IID_PPV_ARGS(&made)); FAILED(hr)) ACO_LOG("eyes: no pipeline for %s: 0x%08lx", name, hr);
  return made;
}
inline DXGI_FORMAT read_as(DXGI_FORMAT f) {  // depth and motion textures are often made without a type
  switch (f) {
    case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return f;
  }
}
// One table of `srvs` and then `uavs`, and `constants` numbers.
inline ComPtr<ID3D12RootSignature> compute_root(UINT srvs, UINT uavs, UINT constants) {
  const D3D12_DESCRIPTOR_RANGE ranges[2]{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, srvs, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, uavs, 0, 0, srvs}};
  D3D12_ROOT_PARAMETER p[2]{};
  p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, p[0].DescriptorTable = {2, ranges};
  p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, p[1].Constants = {0, 0, constants};
  const D3D12_ROOT_SIGNATURE_DESC d{2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  const auto encode = reinterpret_cast<decltype(&D3D12SerializeRootSignature)>(system_export("D3D12SerializeRootSignature"));
  ComPtr<ID3DBlob> bytes;
  ComPtr<ID3D12RootSignature> root;
  if (encode && SUCCEEDED(encode(&d, D3D_ROOT_SIGNATURE_VERSION_1_0, &bytes, nullptr)))
    real<&ID3D12Device::CreateRootSignature>(g_device.Get(), 0u, bytes->GetBufferPointer(), bytes->GetBufferSize(), IID_PPV_ARGS(&root));
  return root;
}
}  // namespace anvil12::eyes

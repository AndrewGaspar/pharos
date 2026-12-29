// Stands in for the NVIDIA driver's _nvngx.dll in tools/lab/eyes-test: the few Direct3D 12 calls that the second eye's base follows, and a
// "DLSS" that needs a history of its own: half this picture, half the last result, and a little of the motion texture.
#include <d3d12.h>
#include <nvsdk_ngx_defs.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <string>

using Microsoft::WRL::ComPtr;
namespace {
using L = ID3D12GraphicsCommandList;
// NVSDK_NGX_Parameter as Microsoft's compiler lays it out (src/dlss/ngx.cpp).
struct Parameters {
  void* const* table;
  std::map<std::string, UINT64> values;
};
template <class T>
void set(Parameters* p, const char* name, T v) {
  UINT64 bits{};
  memcpy(&bits, &v, sizeof(v));
  p->values[name] = bits;
}
template <class T>
NVSDK_NGX_Result get(const Parameters* p, const char* name, T* v) {
  const auto i = p->values.find(name);
  if (i == p->values.end()) return NVSDK_NGX_Result_FAIL_InvalidParameter;
  memcpy(v, &i->second, sizeof(*v));
  return NVSDK_NGX_Result_Success;
}
void reset(Parameters* p) { p->values.clear(); }
template <class T>
void* setter() { return reinterpret_cast<void*>(set<T>); }
template <class T>
void* getter() { return reinterpret_cast<void*>(get<T>); }
void* const slots[] = {setter<void*>(), setter<void*>(), setter<void*>(), setter<int>(), setter<unsigned>(), setter<double>(), setter<float>(), setter<UINT64>(),
                       getter<void*>(), getter<void*>(), getter<void*>(), getter<int>(), getter<unsigned>(), getter<double>(), getter<float>(), getter<UINT64>(), reinterpret_cast<void*>(reset)};

constexpr UINT turns = 8, views = 4;
struct Feature {
  unsigned handle{};  // what the caller holds points here
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12RootSignature> root;
  ComPtr<ID3D12PipelineState> state;
  ComPtr<ID3D12Resource> history;
  ComPtr<ID3D12DescriptorHeap> heap;
  UINT width, height, turn{}, step;
};
void change(L* l, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
  D3D12_RESOURCE_BARRIER x{};
  x.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
  l->ResourceBarrier(1, &x);
}
template <class T>
T value(const NVSDK_NGX_Parameter* p, const char* name) {
  T v{};
  get(reinterpret_cast<const Parameters*>(p), name, &v);
  return v;
}
}  // namespace
#define EXPORT extern "C" __declspec(dllexport)
EXPORT NVSDK_NGX_Result NVSDK_NGX_D3D12_AllocateParameters(NVSDK_NGX_Parameter** out) {
  *out = reinterpret_cast<NVSDK_NGX_Parameter*>(new Parameters{slots, {}});
  return NVSDK_NGX_Result_Success;
}
EXPORT NVSDK_NGX_Result NVSDK_NGX_D3D12_DestroyParameters(NVSDK_NGX_Parameter* p) {
  delete reinterpret_cast<Parameters*>(p);
  return NVSDK_NGX_Result_Success;
}
EXPORT NVSDK_NGX_Result NVSDK_NGX_D3D12_CreateFeature(L* list, NVSDK_NGX_Feature id, NVSDK_NGX_Parameter* params, NVSDK_NGX_Handle** out) {
  // EYES_NGX_FAILS=N: the Nth feature can't be made.
  static const int fails = getenv("EYES_NGX_FAILS") ? atoi(getenv("EYES_NGX_FAILS")) : 0;
  static std::atomic<int> made;
  if (++made == fails) return NVSDK_NGX_Result_FAIL_OutOfGPUMemory;
  auto* f = new Feature;
  f->width = value<unsigned>(params, NVSDK_NGX_Parameter_OutWidth), f->height = value<unsigned>(params, NVSDK_NGX_Parameter_OutHeight);
  if ((id != NVSDK_NGX_Feature_SuperSampling && id != NVSDK_NGX_Feature_RayReconstruction) || !f->width || !f->height || !value<int>(params, NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags) || FAILED(list->GetDevice(IID_PPV_ARGS(&f->device))))
    return delete f, NVSDK_NGX_Result_FAIL_InvalidParameter;
  auto* d = f->device.Get();
  std::ifstream file("temporal.dxil", std::ios::binary);
  const std::string cs{std::istreambuf_iterator<char>(file), {}};
  const D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 2}};
  D3D12_ROOT_PARAMETER p[2]{};
  p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, p[0].DescriptorTable = {2, ranges};
  p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, p[1].Constants = {0, 0, 1};
  const D3D12_ROOT_SIGNATURE_DESC rd{2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ComPtr<ID3DBlob> blob;
  D3D12_COMPUTE_PIPELINE_STATE_DESC c{};
  c.CS = {cs.data(), cs.size()};
  D3D12_RESOURCE_DESC t{};
  t.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, t.Width = f->width, t.Height = f->height, t.DepthOrArraySize = t.MipLevels = 1;
  t.Format = DXGI_FORMAT_R32G32B32A32_FLOAT, t.SampleDesc.Count = 1, t.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_DEFAULT};
  const D3D12_DESCRIPTOR_HEAP_DESC h{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, turns * views, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)) ||
      FAILED(d->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&f->root))) || (c.pRootSignature = f->root.Get(), false) ||
      FAILED(d->CreateComputePipelineState(&c, IID_PPV_ARGS(&f->state))) || FAILED(d->CreateDescriptorHeap(&h, IID_PPV_ARGS(&f->heap))) ||
      FAILED(d->CreateCommittedResource(&where, D3D12_HEAP_FLAG_NONE, &t, D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr, IID_PPV_ARGS(&f->history))))
    return delete f, NVSDK_NGX_Result_FAIL_PlatformError;
  f->step = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  // Something on the list that made it: a feature whose list never ran stays without this.
  change(list, f->history.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  *out = reinterpret_cast<NVSDK_NGX_Handle*>(f);
  return NVSDK_NGX_Result_Success;
}
EXPORT NVSDK_NGX_Result NVSDK_NGX_D3D12_EvaluateFeature(L* list, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* params, void*) {
  auto* f = reinterpret_cast<Feature*>(const_cast<NVSDK_NGX_Handle*>(handle));
  const UINT first = f->turn++ % turns * views;
  const auto cpu = [&](UINT i) { return D3D12_CPU_DESCRIPTOR_HANDLE{f->heap->GetCPUDescriptorHandleForHeapStart().ptr + (first + i) * f->step}; };
  auto* colour = value<ID3D12Resource*>(params, NVSDK_NGX_Parameter_Color);
  auto* motion = value<ID3D12Resource*>(params, NVSDK_NGX_Parameter_MotionVectors);
  auto* output = value<ID3D12Resource*>(params, NVSDK_NGX_Parameter_Output);
  if (!colour || !motion || !output) return NVSDK_NGX_Result_FAIL_InvalidParameter;
  f->device->CreateShaderResourceView(colour, nullptr, cpu(0)), f->device->CreateShaderResourceView(motion, nullptr, cpu(1));
  f->device->CreateUnorderedAccessView(output, nullptr, nullptr, cpu(2)), f->device->CreateUnorderedAccessView(f->history.Get(), nullptr, nullptr, cpu(3));
  ID3D12DescriptorHeap* heaps[] = {f->heap.Get()};
  list->SetDescriptorHeaps(1, heaps);
  list->SetComputeRootSignature(f->root.Get());
  list->SetPipelineState(f->state.Get());
  list->SetComputeRootDescriptorTable(0, {f->heap->GetGPUDescriptorHandleForHeapStart().ptr + first * f->step});
  list->SetComputeRoot32BitConstant(1, value<int>(params, NVSDK_NGX_Parameter_Reset), 0);
  // The real one changes the game's textures on the way too, and changes them back.
  change(list, motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  list->Dispatch((f->width + 7) / 8, (f->height + 7) / 8, 1);
  change(list, motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  D3D12_RESOURCE_BARRIER x{D3D12_RESOURCE_BARRIER_TYPE_UAV};
  list->ResourceBarrier(1, &x);
  return NVSDK_NGX_Result_Success;
}
EXPORT NVSDK_NGX_Result NVSDK_NGX_D3D12_ReleaseFeature(NVSDK_NGX_Handle* handle) {
  delete reinterpret_cast<Feature*>(handle);
  return NVSDK_NGX_Result_Success;
}

// Stands in for the NVIDIA driver's _nvngx.dll in tools/lab/eyes-test: the few Direct3D 12 calls that the second eye's base follows, and a
// "DLSS" that needs a history of its own: half this picture, half the last result, and a little of the motion texture. And a "DLSS Frame Generation",
// also with a history of its own: what lies between two pictures is a mixture of them. It marks its pictures, and with EYES_CHECK=N every pixel whose motion
// or depth isn't that of its picture, moved by N pixels.
#include <d3d12.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_defs_dlssg.h>
#include <wrl/client.h>

#include <atomic>
#include <cmath>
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

constexpr UINT turns = 32, views = 5;  // at 6x a frame takes five turns
struct Told {  // as in anvil12_eyes_test.cpp
  float to_clip[16], from_clip[16], to_before[16], from_before[16], place[3], up[3], right[3], ahead[3], near_plane, far_plane, tall, shape;
  UINT calls, reset;
};
struct Feature {
  int generator{};  // 1, 2, ...: one of the generators, in the order they were made
  Told told{};
  float shift{}, shift_before{};  // of the picture, as the matrices say
  unsigned handle{};  // what the caller holds points here
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12RootSignature> root;
  ComPtr<ID3D12PipelineState> state;
  ComPtr<ID3D12Resource> history;
  ComPtr<ID3D12DescriptorHeap> heap;
  UINT width, height, turn{}, step;
  unsigned made_for{};  // pictures between two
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
std::atomic<int> g_generators, g_evaluations;
Feature* g_last[2];  // the generators made last
int setting(const char* name) { return getenv(name) ? atoi(getenv(name)) : 0; }
NVSDK_NGX_Result generate(L* list, Feature* f, const NVSDK_NGX_Parameter* params) {
  // EYES_NGX_STOPS=N: the Nth evaluation fails.
  static const int stops = setting("EYES_NGX_STOPS"), check = getenv("EYES_CHECK") ? setting("EYES_CHECK") : 9999;
  if (++g_evaluations == stops) return NVSDK_NGX_Result_FAIL_PlatformError;
  auto* picture = value<ID3D12Resource*>(params, NVSDK_NGX_DLSSG_Parameter_Backbuffer);
  auto* motion = value<ID3D12Resource*>(params, NVSDK_NGX_DLSSG_Parameter_MVecs);
  auto* depth = value<ID3D12Resource*>(params, NVSDK_NGX_DLSSG_Parameter_Depth);
  auto* output = value<ID3D12Resource*>(params, NVSDK_NGX_DLSSG_Parameter_OutputInterpolated);
  const UINT index = value<UINT>(params, NVSDK_NGX_DLSSG_Parameter_MultiFrameIndex), count = value<UINT>(params, NVSDK_NGX_DLSSG_Parameter_MultiFrameCount);
  if (!picture || !motion || !depth || !output || !index || index > count) return NVSDK_NGX_Result_FAIL_InvalidParameter;
  // As the real one (Origins, 310.9.16): fewer pictures than it was made for, but not more. EYES_NGX_EXACT=1: just as many, as another library might want it.
  static const bool exact = setting("EYES_NGX_EXACT") != 0;
  if (count > f->made_for || (exact && count != f->made_for)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
  const auto d = picture->GetDesc(), o = output->GetDesc();
  if (d.Width != f->width || d.Height != f->height || o.Width != f->width || o.Height != f->height || value<float>(params, NVSDK_NGX_DLSSG_Parameter_MvecScaleX) != float(motion->GetDesc().Width) ||
      !value<UINT>(params, NVSDK_NGX_DLSSG_Parameter_DepthInverted) || !value<UINT>(params, NVSDK_NGX_DLSSG_Parameter_CameraMotionIncluded))
    return NVSDK_NGX_Result_FAIL_InvalidParameter;
  auto& t = f->told;
  const auto matrix = [&](const char* name, float (&to)[16]) { if (auto* m = value<void*>(params, name)) memcpy(to, m, 64); };
  matrix(NVSDK_NGX_DLSSG_Parameter_CameraViewToClip, t.to_clip), matrix(NVSDK_NGX_DLSSG_Parameter_ClipToCameraView, t.from_clip);
  matrix(NVSDK_NGX_DLSSG_Parameter_ClipToPrevClip, t.to_before), matrix(NVSDK_NGX_DLSSG_Parameter_PrevClipToClip, t.from_before);
  const auto three = [&](float (&to)[3], const char* x, const char* y, const char* z) { to[0] = value<float>(params, x), to[1] = value<float>(params, y), to[2] = value<float>(params, z); };
  three(t.place, NVSDK_NGX_DLSSG_Parameter_CameraPosX, NVSDK_NGX_DLSSG_Parameter_CameraPosY, NVSDK_NGX_DLSSG_Parameter_CameraPosZ);
  three(t.up, NVSDK_NGX_DLSSG_Parameter_CameraUpX, NVSDK_NGX_DLSSG_Parameter_CameraUpY, NVSDK_NGX_DLSSG_Parameter_CameraUpZ);
  three(t.right, NVSDK_NGX_DLSSG_Parameter_CameraRightX, NVSDK_NGX_DLSSG_Parameter_CameraRightY, NVSDK_NGX_DLSSG_Parameter_CameraRightZ);
  three(t.ahead, NVSDK_NGX_DLSSG_Parameter_CameraFwdX, NVSDK_NGX_DLSSG_Parameter_CameraFwdY, NVSDK_NGX_DLSSG_Parameter_CameraFwdZ);
  t.near_plane = value<float>(params, NVSDK_NGX_DLSSG_Parameter_CameraNear), t.far_plane = value<float>(params, NVSDK_NGX_DLSSG_Parameter_CameraFar);
  t.tall = value<float>(params, NVSDK_NGX_DLSSG_Parameter_CameraFOV), t.shape = value<float>(params, NVSDK_NGX_DLSSG_Parameter_CameraAspectRatio);
  t.reset = value<UINT>(params, NVSDK_NGX_DLSSG_Parameter_Reset), ++t.calls;
  const UINT first = f->turn++ % turns * views;
  const auto cpu = [&](UINT i) { return D3D12_CPU_DESCRIPTOR_HANDLE{f->heap->GetCPUDescriptorHandleForHeapStart().ptr + (first + i) * f->step}; };
  ID3D12Resource* in[] = {picture, motion, depth};
  for (UINT i = 0; i < 3; ++i) f->device->CreateShaderResourceView(in[i], nullptr, cpu(i));
  f->device->CreateUnorderedAccessView(output, nullptr, nullptr, cpu(3)), f->device->CreateUnorderedAccessView(f->history.Get(), nullptr, nullptr, cpu(4));
  ID3D12DescriptorHeap* heaps[] = {f->heap.Get()};
  list->SetDescriptorHeaps(1, heaps), list->SetComputeRootSignature(f->root.Get()), list->SetPipelineState(f->state.Get());
  list->SetComputeRootDescriptorTable(0, {f->heap->GetGPUDescriptorHandleForHeapStart().ptr + first * f->step});
  // EYES_CHECK=8888: motion and depth have to be moved as the matrices say that the picture is, and motion has to know how it was moved in the frame before.
  if (index == 1) f->shift_before = f->shift, f->shift = t.to_clip[8] / (2 * t.to_clip[11]);
  const bool told = check == 8888;
  const int c[4] = {int(t.reset), int(index), int(count), told ? -int(std::lround(f->shift * float(motion->GetDesc().Width))) : f->generator % 2 || check == 9999 ? check : -check};  // the left eye's is made first
  const float step = told && !t.reset ? f->shift_before - f->shift : 0;
  list->SetComputeRoot32BitConstants(1, 4, c, 0), list->SetComputeRoot32BitConstants(1, 1, &step, 4);
  list->Dispatch((f->width + 7) / 8, (f->height + 7) / 8, 1);
  D3D12_RESOURCE_BARRIER x{D3D12_RESOURCE_BARRIER_TYPE_UAV};
  list->ResourceBarrier(1, &x);
  return NVSDK_NGX_Result_Success;
}
}  // namespace
#define EXPORT extern "C" __declspec(dllexport)
EXPORT NVSDK_NGX_Result NVSDK_NGX_D3D12_AllocateParameters(NVSDK_NGX_Parameter** out) {
  *out = reinterpret_cast<NVSDK_NGX_Parameter*>(new Parameters{slots, {}});
  return NVSDK_NGX_Result_Success;
}
EXPORT NVSDK_NGX_Result NVSDK_NGX_D3D12_GetCapabilityParameters(NVSDK_NGX_Parameter** out) {
  NVSDK_NGX_D3D12_AllocateParameters(out);
  set<unsigned>(reinterpret_cast<Parameters*>(*out), NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, getenv("EYES_NGX_MOST") ? unsigned(setting("EYES_NGX_MOST")) : 5u);
  return NVSDK_NGX_Result_Success;
}
EXPORT BOOL standin_told(int eye, void* out) {
  if (!g_last[eye]) return FALSE;
  memcpy(out, &g_last[eye]->told, sizeof(Told));
  return TRUE;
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
  const bool generator = id == NVSDK_NGX_Feature_FrameGeneration;
  f->width = value<unsigned>(params, generator ? NVSDK_NGX_Parameter_Width : NVSDK_NGX_Parameter_OutWidth), f->height = value<unsigned>(params, generator ? NVSDK_NGX_Parameter_Height : NVSDK_NGX_Parameter_OutHeight);
  if (generator) {
    f->generator = ++g_generators, f->made_for = value<unsigned>(params, NVSDK_NGX_DLSSG_Parameter_MultiFrameCount);
    if (f->made_for > (getenv("EYES_NGX_MOST") ? unsigned(setting("EYES_NGX_MOST")) : 5u)) return delete f, NVSDK_NGX_Result_FAIL_InvalidParameter;
    printf("generator %d made: %ux%u, motion %ux%u, format %u, %u between\n", f->generator, f->width, f->height, value<unsigned>(params, NVSDK_NGX_DLSSG_Parameter_InternalWidth),
           value<unsigned>(params, NVSDK_NGX_DLSSG_Parameter_InternalHeight), value<unsigned>(params, NVSDK_NGX_DLSSG_Parameter_BackbufferFormat), value<unsigned>(params, NVSDK_NGX_DLSSG_Parameter_MultiFrameCount));
    fflush(stdout);
  }
  if ((id != NVSDK_NGX_Feature_SuperSampling && id != NVSDK_NGX_Feature_RayReconstruction && !generator) || !f->width || !f->height || (!generator && !value<int>(params, NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags)) || FAILED(list->GetDevice(IID_PPV_ARGS(&f->device))))
    return delete f, NVSDK_NGX_Result_FAIL_InvalidParameter;
  auto* d = f->device.Get();
  std::ifstream file(generator ? "between.dxil" : "temporal.dxil", std::ios::binary);
  const std::string cs{std::istreambuf_iterator<char>(file), {}};
  const D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, generator ? 3u : 2u, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, generator ? 3u : 2u}};
  D3D12_ROOT_PARAMETER p[2]{};
  p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, p[0].DescriptorTable = {2, ranges};
  p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, p[1].Constants = {0, 0, 5};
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
  if (generator) g_last[(f->generator - 1) % 2] = f;
  *out = reinterpret_cast<NVSDK_NGX_Handle*>(f);
  return NVSDK_NGX_Result_Success;
}
EXPORT NVSDK_NGX_Result NVSDK_NGX_D3D12_EvaluateFeature(L* list, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* params, void*) {
  auto* f = reinterpret_cast<Feature*>(const_cast<NVSDK_NGX_Handle*>(handle));
  if (f->generator) return generate(list, f, params);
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
  auto* f = reinterpret_cast<Feature*>(handle);
  for (auto& l : g_last)
    if (l == f) l = nullptr;
  delete f;
  return NVSDK_NGX_Result_Success;
}

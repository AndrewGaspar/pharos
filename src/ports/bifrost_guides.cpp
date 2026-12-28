#include "ports/bifrost_guides.h"

#include <d3dcompiler.h>
#include <nvsdk_ngx_defs.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <utility>
#include <vector>

#include "core/hook.h"
#include "core/kept.h"
#include "core/log.h"
#include "dlss/ngx.h"
#include "ports/bifrost_dual.h"
#include "ports/bifrost_present.h"
#include "ports/bifrost_scene.h"
#include "ports/common.h"

using Microsoft::WRL::ComPtr;
namespace port {
extern const size_t create_root, compute_pso, graphics_pso, draw, set_pso, set_targets, topology, viewports, scissors;
}
namespace bifrost::guides {
namespace {
constexpr GUID record_tag{0x7d0e4c13, 0x52a8, 0x4d6e, {0x9c, 0x07, 0x3e, 0x61, 0xb8, 0x25, 0xaf, 0x90}};
std::atomic<bool> running{true};

// What one command list carries to its submission.
struct Record final : IUnknown {
  std::atomic<ULONG> refs{1};
  int which{};
  Eye eye;
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (id != __uuidof(IUnknown)) return E_NOINTERFACE;
    *out = static_cast<IUnknown*>(this);
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    const auto n = --refs;
    if (!n) delete this;
    return n;
  }
};
Record* record_of(ID3D12Object* list) {
  IUnknown* held{};
  UINT size = sizeof(held);
  if (FAILED(list->GetPrivateData(record_tag, &size, &held)) || !held) return nullptr;
  held->Release();  // the list keeps it
  return static_cast<Record*>(held);
}
Record* record_for(ID3D12GraphicsCommandList* list, int which) {
  auto* record = record_of(list);
  if (!record) {
    record = new Record;
    const bool kept = SUCCEEDED(list->SetPrivateDataInterface(record_tag, record));
    record->Release();
    if (!kept) return nullptr;
  }
  record->which = which;
  return record;
}

// One set per eye is enough: the generator reads it on the queue that wrote it, before the next frame's commands.
struct Own {
  ComPtr<ID3D12Resource> motion, depth, picture;
  ComPtr<ID3D12DescriptorHeap> target;  // the picture's render target view
};
std::mutex making;  // the textures and pipelines below
auto& own = aco::kept<std::array<Own, 2>>();
bool fits(const ComPtr<ID3D12Resource>& texture, UINT width, UINT height, DXGI_FORMAT format) {
  if (!texture) return false;
  const auto d = texture->GetDesc();
  return d.Width == width && d.Height == height && d.Format == format;
}
bool ready(ID3D12Device* dev, ComPtr<ID3D12Resource>& texture, UINT width, UINT height, DXGI_FORMAT format,
           D3D12_RESOURCE_FLAGS flags) {
  if (fits(texture, width, height, format)) return true;
  retire(texture);
  return SUCCEEDED(make_texture(dev, width, height, format, flags, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                texture.GetAddressOf()));
}

std::mutex handing;  // from the submitting thread to the presenting one
auto& latest = aco::kept<std::array<Eye, 2>>();

ComPtr<ID3DBlob> compile(const char* code, size_t length, const char* entry, const char* profile) {
  const auto dll = LoadLibraryW(L"d3dcompiler_47.dll");  // stays loaded
  const auto fn = dll ? reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(dll, "D3DCompile")) : nullptr;
  ComPtr<ID3DBlob> out, errors;
  if (!fn || FAILED(fn(code, length, "bifrost_guides", nullptr, nullptr, entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3,
                       0, &out, &errors)))
    ACO_LOG("Bifrost: compiling %s for frame generation failed: %s", entry,
            errors ? static_cast<const char*>(errors->GetBufferPointer()) : "no compiler");
  return out;
}

// DLSS's motion vectors times MV.Scale are pixels towards the previous frame. Stored as parts of the picture, as
// Valhalla's are, so that one MvecScale (the render size) serves both.
const char convert_hlsl[] = R"(
Texture2D<float4> motionIn : register(t0);
Texture2D<float4> depthIn : register(t1);
RWTexture2D<float2> motionOut : register(u0);
RWTexture2D<float> depthOut : register(u1);
cbuffer Constants : register(b0) {
  uint2 size; uint2 motionSize;
  float2 scale; uint2 motionBase;
  uint2 depthBase; uint2 unused;
}
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
  uint2 p = id.xy;
  if (any(p >= size)) return;
  uint2 m = all(motionSize == size) ? p : min(uint2((p + .5) * float2(motionSize) / float2(size)), motionSize - 1);
  motionOut[p] = motionIn.Load(int3(motionBase + m, 0)).xy * scale;
  depthOut[p] = depthIn.Load(int3(depthBase + p, 0)).x;
})";
struct Constants {
  UINT size[2], motion_size[2];
  float scale[2];
  UINT motion_base[2], depth_base[2], unused[2];
};
constexpr UINT constant_count = sizeof(Constants) / 4, views_per_use = 4, uses = 32;
struct Convert {
  ComPtr<ID3D12RootSignature> root;
  ComPtr<ID3D12PipelineState> pso;
  ComPtr<ID3D12DescriptorHeap> heap;
  UINT stride{}, next{};
  Moment used[uses];  // when the GPU is done with each use's views
  bool failed{}, waited{};
};
auto& convert = aco::kept<Convert>();

bool open_convert(ID3D12Device* dev) {
  if (convert.pso) return true;
  if (convert.failed) return false;
  convert.failed = true;  // until everything below has worked
  D3D12_DESCRIPTOR_RANGE ranges[2]{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 2}};
  D3D12_ROOT_PARAMETER params[2]{};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  params[0].DescriptorTable = {2, ranges};
  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[1].Constants = {0, 0, constant_count};
  D3D12_ROOT_SIGNATURE_DESC signature{2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  const auto encode = reinterpret_cast<decltype(&D3D12SerializeRootSignature)>(
      GetProcAddress(port::system_library(L"d3d12.dll"), "D3D12SerializeRootSignature"));
  ComPtr<ID3DBlob> bytes;
  const auto code = compile(convert_hlsl, sizeof(convert_hlsl) - 1, "main", "cs_5_0");
  if (!code || !encode || FAILED(encode(&signature, D3D_ROOT_SIGNATURE_VERSION_1_0, &bytes, nullptr))) return false;
  ComPtr<ID3D12RootSignature> root;
  if (FAILED(aco::orig<HRESULT WINAPI(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**)>(dev, port::create_root)(
          dev, 0, bytes->GetBufferPointer(), bytes->GetBufferSize(), IID_PPV_ARGS(&root))))
    return false;
  D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
  desc.pRootSignature = root.Get();
  desc.CS = {code->GetBufferPointer(), code->GetBufferSize()};
  ComPtr<ID3D12PipelineState> pso;
  if (FAILED(aco::orig<HRESULT WINAPI(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**)>(
          dev, port::compute_pso)(dev, &desc, IID_PPV_ARGS(&pso))))
    return false;
  D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, views_per_use * uses,
                                  D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  if (FAILED(dev->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&convert.heap)))) return false;
  convert.stride = dev->GetDescriptorHandleIncrementSize(heap.Type);
  convert.root = root;
  convert.pso = pso;
  convert.failed = false;
  return true;
}
// A depth or motion texture is often made typeless: the format to read it with.
DXGI_FORMAT readable(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    default: return f;
  }
}
bool plain_texture(const D3D12_RESOURCE_DESC& d) {
  return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.SampleDesc.Count == 1 && d.DepthOrArraySize == 1 &&
         !(d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
}

const char picture_hlsl[] = R"(
Texture2D<float4> scenePicture : register(t1, space4);
cbuffer Display : register(b0, space4) { float4 adjustment; }
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(float2((id << 1) & 2, id & 2) * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 ps(float4 pos : SV_Position) : SV_Target {
  float4 c = scenePicture.Load(int3(int2(pos.xy), 0));
  // The interface pass ends with the player's gamma and contrast, which the generator must see here too. Odd values
  // change nothing.
  if (all(adjustment.xy > .1) && all(adjustment.xy < 10))
    c.rgb = pow(abs((c.rgb - .5) * adjustment.y + .5), adjustment.x);
  return c;
}
// In HDR10 the scene is in PQ, and the interface pass rolls it off from 90 % of the maximum luminance in nits.
static const float m1 = 2610. / 16384., m2 = 2523. / 32., c1 = 3424. / 4096., c2 = 2413. / 128., c3 = 2392. / 128.;
float4 hdr10(float4 pos : SV_Position) : SV_Target {
  float4 c = scenePicture.Load(int3(int2(pos.xy), 0));
  float most = adjustment.w;
  if (!(most >= 50 && most <= 10000)) return c;
  float3 e = pow(saturate(c.rgb), 1 / m2), nits = pow(saturate(max(e - c1, 0) / (c2 - c3 * e)), 1 / m1) * 10000;
  float knee = .9 * most, rest = .1 * most;
  nits = nits < knee ? nits : most - rest * exp((knee - nits) / rest);
  float3 n = pow(saturate(nits / 10000), m1);
  return float4(pow((c1 + c2 * n) / (1 + c3 * n), m2), c.a);
})";
struct PicturePipeline {
  ComPtr<ID3D12RootSignature> root;  // the game's own, kept so that its address stays its own
  DXGI_FORMAT format{};
  bool hdr10{};
  ComPtr<ID3D12PipelineState> pso;  // null: it couldn't be made
};
auto& picture_pipelines = aco::kept<std::vector<PicturePipeline>>();
ID3D12PipelineState* picture_pipeline(ID3D12Device* dev, ID3D12RootSignature* root, DXGI_FORMAT format, bool hdr10) {
  for (const auto& p : picture_pipelines)
    if (p.root.Get() == root && p.format == format && p.hdr10 == hdr10) return p.pso.Get();
  static const auto vs = compile(picture_hlsl, sizeof(picture_hlsl) - 1, "vs", "vs_5_1"),
                    sdr_ps = compile(picture_hlsl, sizeof(picture_hlsl) - 1, "ps", "ps_5_1"),
                    hdr10_ps = compile(picture_hlsl, sizeof(picture_hlsl) - 1, "hdr10", "ps_5_1");
  const auto& ps = hdr10 ? hdr10_ps : sdr_ps;
  PicturePipeline made{root, format, hdr10, {}};
  if (vs && ps) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root;
    d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    d.SampleDesc.Count = 1;
    d.SampleMask = ~0u;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = format;
    const auto hr = aco::orig<HRESULT WINAPI(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**)>(
        dev, port::graphics_pso)(dev, &d, IID_PPV_ARGS(&made.pso));
    if (FAILED(hr)) ACO_LOG("Bifrost: the pipeline for the picture without the interface failed (0x%08lx)", hr);
  }
  picture_pipelines.push_back(made);
  return picture_pipelines.back().pso.Get();
}
bool ready_picture(ID3D12Device* dev, Own& mine, UINT width, UINT height, DXGI_FORMAT format) {
  if (fits(mine.picture, width, height, format) && mine.target) return true;
  if (!ready(dev, mine.picture, width, height, format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) return false;
  // A render target view is read when it is bound, so the heap can be rewritten at once.
  D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  if (!mine.target && FAILED(dev->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&mine.target)))) return false;
  dev->CreateRenderTargetView(mine.picture.Get(), nullptr, mine.target->GetCPUDescriptorHandleForHeapStart());
  return true;
}
}  // namespace

bool wanted() {
  static const bool on = supported && option(L"fg", L"enabled", 0) != 0;
  return on;
}
void run(bool on) { running.store(on, std::memory_order_relaxed); }
UINT64 next_call() {
  static std::atomic<UINT64> calls{};
  return ++calls;
}

void inputs(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Parameter* params, int flags, int which, UINT64 call) {
  if (!wanted() || !running.load(std::memory_order_relaxed)) return;
  aco::ngx::Params p(const_cast<NVSDK_NGX_Parameter*>(params));
  ID3D12Resource *motion{}, *depth{}, *output{};
  if (!p.get(NVSDK_NGX_Parameter_MotionVectors, &motion) || !motion || !p.get(NVSDK_NGX_Parameter_Depth, &depth) ||
      !depth || !p.get(NVSDK_NGX_Parameter_Output, &output) || !output)
    return;
  const auto md = motion->GetDesc(), dd = depth->GetDesc(), od = output->GetDesc();
  const auto number = [&](const char* name, UINT fallback) {
    UINT v{};
    return p.get(name, &v) ? v : fallback;
  };
  const auto real = [&](const char* name, float fallback) {
    float v{};
    return p.get(name, &v) ? v : fallback;
  };
  UINT width = number(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, 0),
       height = number(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, 0);
  if (!width || !height) width = UINT(dd.Width), height = dd.Height;
  Constants c{};
  c.size[0] = width, c.size[1] = height;
  const bool low = flags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
  c.motion_size[0] = low ? width : UINT(od.Width), c.motion_size[1] = low ? height : od.Height;
  c.motion_base[0] = number(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, 0);
  c.motion_base[1] = number(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y, 0);
  c.depth_base[0] = number(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, 0);
  c.depth_base[1] = number(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, 0);
  const float mv_x = real(NVSDK_NGX_Parameter_MV_Scale_X, 1), mv_y = real(NVSDK_NGX_Parameter_MV_Scale_Y, 1);
  c.scale[0] = (mv_x != 0 ? mv_x : 1) / float(c.motion_size[0]);  // 0 means 1, as in NVIDIA's helper
  c.scale[1] = (mv_y != 0 ? mv_y : 1) / float(c.motion_size[1]);
  const bool usable = plain_texture(md) && plain_texture(dd) && c.motion_base[0] + c.motion_size[0] <= md.Width &&
                      c.motion_base[1] + c.motion_size[1] <= md.Height && c.depth_base[0] + width <= dd.Width &&
                      c.depth_base[1] + height <= dd.Height;
  Eye eye;
  eye.call = call;
  eye.width = width;
  eye.height = height;
  eye.jitter[0] = real(NVSDK_NGX_Parameter_Jitter_Offset_X, 0);
  eye.jitter[1] = real(NVSDK_NGX_Parameter_Jitter_Offset_Y, 0);
  int reset{};
  eye.reset = p.get(NVSDK_NGX_Parameter_Reset, &reset) && reset;
  eye.motion_jittered = flags & NVSDK_NGX_DLSS_Feature_Flags_MVJittered;
  eye.depth_inverted = flags & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
  static std::atomic<unsigned> logged{};
  if (logged.load(std::memory_order_relaxed) < 4 && logged.fetch_add(1) < 4)
    ACO_LOG("Bifrost: the game's DLSS call, %s eye: %ux%u, flags 0x%x, motion %llux%u format %d scale %.4g %.4g, "
            "depth %llux%u format %d, jitter %.4f %.4f%s",
            which ? "right" : "left", width, height, unsigned(flags), md.Width, md.Height, int(md.Format), mv_x, mv_y,
            dd.Width, dd.Height, int(dd.Format), eye.jitter[0], eye.jitter[1], usable ? "" : ": not usable");
  if (!usable) return;

  dual::Internal internal;
  ComPtr<ID3D12Device> dev;
  if (FAILED(list->GetDevice(IID_PPV_ARGS(&dev)))) return;
  std::lock_guard guard(making);
  auto& mine = own[which];
  if (!open_convert(dev.Get()) ||
      !ready(dev.Get(), mine.motion, width, height, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
      !ready(dev.Get(), mine.depth, width, height, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
    return;
  // 32 uses are 16 frames of both eyes. Should all of them still be in flight, this frame has no guides and isn't generated.
  auto& used = convert.used[convert.next % uses];
  if (used.value && !used.passed() && used.elsewhere()) {  // other views; the old ones stay for the queue the game has left
    ComPtr<ID3D12DescriptorHeap> heap;
    const auto desc = convert.heap->GetDesc();
    if (FAILED(dev->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)))) return;
    convert.heap.Detach();
    convert.heap = heap;
    for (auto& u : convert.used) u = {};
  }
  if (used.value && !used.passed()) {
    if (!std::exchange(convert.waited, true)) ACO_LOG("Bifrost: %u conversions for frame generation are still in flight: a frame is left out", uses);
    return;
  }
  used = in_use_now();
  const UINT first = views_per_use * (convert.next++ % uses);
  auto cpu = convert.heap->GetCPUDescriptorHandleForHeapStart();
  auto gpu = convert.heap->GetGPUDescriptorHandleForHeapStart();
  cpu.ptr += SIZE_T(first) * convert.stride;
  gpu.ptr += UINT64(first) * convert.stride;
  for (const auto& [texture, format] : {std::pair{motion, md.Format}, std::pair{depth, dd.Format}}) {
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = readable(format);
    view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    view.Texture2D.MipLevels = 1;
    dev->CreateShaderResourceView(texture, &view, cpu);
    cpu.ptr += convert.stride;
  }
  for (auto* texture : {mine.motion.Get(), mine.depth.Get()}) {
    dev->CreateUnorderedAccessView(texture, nullptr, nullptr, cpu);
    cpu.ptr += convert.stride;
  }
  for (auto* texture : {mine.motion.Get(), mine.depth.Get()})
    transition(list, texture, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  auto* heap = convert.heap.Get();
  list->SetDescriptorHeaps(1, &heap);
  list->SetComputeRootSignature(convert.root.Get());
  list->SetPipelineState(convert.pso.Get());
  list->SetComputeRootDescriptorTable(0, gpu);
  list->SetComputeRoot32BitConstants(1, constant_count, &c, 0);
  list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
  for (auto* texture : {mine.motion.Get(), mine.depth.Get()})
    transition(list, texture, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  if (auto* record = record_for(list, which)) {
    eye.motion = mine.motion;
    eye.depth = mine.depth;
    eye.picture = record->eye.picture;
    record->eye = eye;
  }
}

void picture(ID3D12GraphicsCommandList* list, const DrawState& state, UINT scene_width, UINT scene_height, UINT width,
             UINT height, DXGI_FORMAT format, int which, bool hdr10) {
  if (!wanted() || !running.load(std::memory_order_relaxed)) return;
  static std::atomic<bool> odd{};
  if (scene_width != width || scene_height != height) {
    if (!odd.exchange(true))
      ACO_LOG("Bifrost: the interface pass scales the scene (%ux%u to %ux%u): frames are generated with the interface in them",
              scene_width, scene_height, width, height);
    return;
  }
  if (!state.topology || !state.signature || !state.pso || !state.viewport_count || !state.scissor_count) return;
  dual::Internal internal;
  ComPtr<ID3D12Device> dev;
  if (FAILED(list->GetDevice(IID_PPV_ARGS(&dev)))) return;
  std::lock_guard guard(making);
  auto& mine = own[which];
  auto* pso = picture_pipeline(dev.Get(), state.signature, format, hdr10);
  if (!pso || !ready_picture(dev.Get(), mine, width, height, format)) return;
  // As record_scene does: the game's root signature, tables and heaps stay bound, the rest is put back.
  auto bind_pso = aco::orig<void WINAPI(ID3D12GraphicsCommandList*, ID3D12PipelineState*)>(list, port::set_pso);
  auto bind_topology =
      aco::orig<void WINAPI(ID3D12GraphicsCommandList*, D3D12_PRIMITIVE_TOPOLOGY)>(list, port::topology);
  auto bind_targets = aco::orig<void WINAPI(ID3D12GraphicsCommandList*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL,
                                            const D3D12_CPU_DESCRIPTOR_HANDLE*)>(list, port::set_targets);
  auto viewport =
      aco::orig<void WINAPI(ID3D12GraphicsCommandList*, UINT, const D3D12_VIEWPORT*)>(list, port::viewports);
  auto scissor = aco::orig<void WINAPI(ID3D12GraphicsCommandList*, UINT, const D3D12_RECT*)>(list, port::scissors);
  const auto target = mine.target->GetCPUDescriptorHandleForHeapStart();
  D3D12_VIEWPORT vp{0, 0, float(width), float(height), 0, 1};
  D3D12_RECT rect{0, 0, LONG(width), LONG(height)};
  transition(list, mine.picture.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
  bind_pso(list, pso);
  bind_targets(list, 1, &target, FALSE, nullptr);
  bind_topology(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  viewport(list, 1, &vp);
  scissor(list, 1, &rect);
  aco::orig<void WINAPI(ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT)>(list, port::draw)(list, 3, 1, 0, 0);
  viewport(list, state.viewport_count, state.viewports);
  scissor(list, state.scissor_count, state.scissors);
  bind_topology(list, state.topology);
  bind_targets(list, state.num_targets, state.targets, FALSE, state.depth.ptr ? &state.depth : nullptr);
  bind_pso(list, state.pso);
  transition(list, mine.picture.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  if (auto* record = record_for(list, which)) record->eye.picture = mine.picture;
  static std::atomic<bool> logged{};
  if (!logged.exchange(true))
    ACO_LOG("Bifrost: the picture without the interface is copied for frame generation, %ux%u format %d%s", width, height,
            int(format), hdr10 ? " in HDR10" : "");
}

void submitted(ID3D12CommandList* list) {
  if (!wanted()) return;
  const auto* record = record_of(list);
  if (!record) return;
  std::lock_guard guard(handing);
  auto& eye = latest[record->which];
  auto shown = record->eye.picture ? record->eye.picture : eye.picture;
  if (record->eye.call) eye = record->eye;
  eye.picture = shown;
}
void clear(ID3D12GraphicsCommandList* list) {
  if (wanted() && record_of(list)) list->SetPrivateDataInterface(record_tag, nullptr);
}
void take(Eye (&eyes)[2]) {
  std::lock_guard guard(handing);
  for (int i = 0; i < 2; ++i) eyes[i] = std::exchange(latest[i], {});
}
}  // namespace bifrost::guides

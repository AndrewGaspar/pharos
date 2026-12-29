#include <d3d12.h>
#include <nvsdk_ngx_defs_dlssg.h>
#include <wrl/client.h>

#include <atomic>
#include <climits>
#include <cstring>
#include <sstream>
#include <vector>

#include "core/hook.h"
#include "core/hyprland.h"
#include "core/startup_splash.h"
#include "dlss/ngx.h"
#include "ports/bifrost_present.h"
#include "ports/bifrost_backend.h"
#include "ports/bifrost_composite.h"
#include "ports/bifrost_resources.h"
#include "ports/bifrost_replay.h"
#include "ports/bifrost_eye.h"
#include "ports/bifrost_dual.h"
#include "ports/bifrost_lists.h"
#include "ports/bifrost_scale.h"
#if defined(PORT_MIRAGE)
#include "ports/bifrost_game_ngx.h"
#include "ports/fanous_window.h"
#endif
#include "ports/common.h"

using namespace aco;
using Microsoft::WRL::ComPtr;
namespace port {
extern const size_t create_queue;
extern const size_t create_root, graphics_pso, compute_pso, create_list, set_pso, reset_list;
extern const size_t create_library, stream_pso, load_graphics, load_compute, load_stream;
}  // namespace port
namespace {
HMODULE system_d3d12() {
  static HMODULE mod = port::system_library(L"d3d12.dll");
  return mod;
}
template <typename Fn>
Fn real(const char* name) {
  auto mod = system_d3d12();
  return mod ? reinterpret_cast<Fn>(GetProcAddress(mod, name)) : nullptr;
}

void check_features(ID3D12Device* dev) {
#if defined(PORT_MIRAGE)
  return;  // the game starts NGX itself, and the mod has no upscaler of its own here yet
#endif
  bifrost::dual::Internal internal;
  // On another vendor NGX is never loaded (bifrost_backend.cpp logged why); FSR serves both.
  const unsigned vendor = bifrost::adapter_vendor();
  if (vendor && vendor != 0x10de) {
    bifrost::set_ngx_state(0, 0);
    return;
  }
  HMODULE core = ngx::core_module();
  if (!core) {
    ACO_LOG("Bifrost: NGX driver unavailable");
    bifrost::set_ngx_state(0, 0);
    return;
  }
  using Init = NVSDK_NGX_Result (*)(unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version,
                                    const NVSDK_NGX_FeatureCommonInfo*);
  using Caps = NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter**);
  using Destroy = NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter*);
  auto init = reinterpret_cast<Init>(GetProcAddress(core, "NVSDK_NGX_D3D12_Init"));
  auto caps = reinterpret_cast<Caps>(GetProcAddress(core, "NVSDK_NGX_D3D12_GetCapabilityParameters"));
  auto destroy = reinterpret_cast<Destroy>(GetProcAddress(core, "NVSDK_NGX_D3D12_DestroyParameters"));
  if (!init || !caps || !destroy) {
    ACO_LOG("Bifrost: D3D12 NGX API unavailable");
    bifrost::set_ngx_state(0, 0);
    return;
  }
  auto result = init(0x424946524f5354ull, out_dir().c_str(), dev, NVSDK_NGX_Version_API, nullptr);
  if (NVSDK_NGX_FAILED(result)) {
    ACO_LOG("Bifrost: NGX init %s", ngx::result_str(result));
    bifrost::set_ngx_state(0, 0);
    return;
  }
  NVSDK_NGX_Parameter* params = nullptr;
  result = caps(&params);
  if (NVSDK_NGX_FAILED(result) || !params) {
    ACO_LOG("Bifrost: NGX capabilities %s", ngx::result_str(result));
    bifrost::set_ngx_state(0, 0);
    return;
  }
  int sr = -1, fg = -1;
  ngx::Params p(params);
  p.get(NVSDK_NGX_Parameter_SuperSampling_Available, &sr);
  p.get(NVSDK_NGX_Parameter_FrameGeneration_Available, &fg);
  ACO_LOG("Bifrost: D3D12 NGX capabilities SR=%d FG=%d", sr, fg);
  bifrost::set_ngx_state(sr > 0 ? 1 : 0, fg > 0 ? 1 : 0);
  destroy(params);
}

const GUID root_layout_tag = {0xaaf1f067, 0xa3c3, 0x4b85, {0x86, 0x1f, 0x59, 0x5e, 0x3f, 0xf0, 0x76, 0x39}};

// Both root signature versions expose the same register/space/table-offset
// fields.
template <typename Desc>
std::string layout(const Desc& desc) {
  std::ostringstream s;
  for (UINT i = 0; i < desc.NumParameters; ++i) {
    auto& p = desc.pParameters[i];
    s << " root" << i << "(vis" << p.ShaderVisibility << ")=";
    if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
      for (UINT j = 0; j < p.DescriptorTable.NumDescriptorRanges; ++j) {
        const auto& r = p.DescriptorTable.pDescriptorRanges[j];
        s << (j ? "," : "") << "tubs"[r.RangeType] << r.BaseShaderRegister << "/" << r.RegisterSpace << "+"
          << r.NumDescriptors << "@";
        if (r.OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND)
          s << "append";
        else
          s << r.OffsetInDescriptorsFromTableStart;
      }
    } else if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
      s << "constants:b" << p.Constants.ShaderRegister << "/" << p.Constants.RegisterSpace << "+"
        << p.Constants.Num32BitValues;
    } else {
      s << (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV   ? 'b'
            : p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_SRV ? 't'
                                                               : 'u')
        << p.Descriptor.ShaderRegister << "/" << p.Descriptor.RegisterSpace;
    }
  }
  return s.str();
}

HRESULT WINAPI root_signature(ID3D12Device* dev, UINT node, const void* bytes, SIZE_T size, REFIID iid, void** out) {
  auto hr = orig<decltype(root_signature)>(dev, port::create_root)(dev, node, bytes, size, iid, out);
  if (FAILED(hr) || !out || !*out) return hr;
  static auto decode =
      real<decltype(&D3D12CreateVersionedRootSignatureDeserializer)>("D3D12CreateVersionedRootSignatureDeserializer");
  ComPtr<ID3D12VersionedRootSignatureDeserializer> reader;
  ComPtr<ID3D12RootSignature> root;
  if (!decode || FAILED(decode(bytes, size, IID_PPV_ARGS(&reader))) ||
      FAILED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&root))))
    return hr;
  auto* desc = reader->GetUnconvertedRootSignatureDesc();
  ComPtr<ID3DBlob> eye_signature;
  if (bifrost::eye::enabled()) {
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* legacy{};
    UINT root_index{};
    if (SUCCEEDED(reader->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_0, &legacy)))
      eye_signature = bifrost::eye::camera_root(legacy->Desc_1_0, root_index);
    if (eye_signature) {
      void* replacement = nullptr;
      auto native = orig<decltype(root_signature)>(dev, port::create_root);
      if (SUCCEEDED(native(dev, node, eye_signature->GetBufferPointer(), eye_signature->GetBufferSize(), iid,
                           &replacement))) {
        static_cast<IUnknown*>(*out)->Release();
        *out = replacement;
        root.Reset();
        if (FAILED(static_cast<IUnknown*>(replacement)->QueryInterface(IID_PPV_ARGS(&root)))) return hr;
        bifrost::eye::tag_root(root.Get(), root_index);
        bytes = eye_signature->GetBufferPointer();
        size = eye_signature->GetBufferSize();
      }
    }
  }
  bifrost::remember_root(root.Get(), bytes, size);
  bifrost::read_layout(root.Get(), *desc);
  std::string text;
  if (desc->Version == D3D_ROOT_SIGNATURE_VERSION_1_0)
    text = layout(desc->Desc_1_0);
  else if (desc->Version == D3D_ROOT_SIGNATURE_VERSION_1_1)
    text = layout(desc->Desc_1_1);
  if (!text.empty()) root->SetPrivateData(root_layout_tag, UINT(text.size() + 1), text.c_str());
  return hr;
}

void tag_pipeline(IUnknown* object, const D3D12_SHADER_BYTECODE& code, ID3D12RootSignature* root) {
  auto* entry = port::lookup(code.pShaderBytecode, code.BytecodeLength);
  if (!entry) return;
  ComPtr<ID3D12PipelineState> pso;
  if (FAILED(object->QueryInterface(IID_PPV_ARGS(&pso)))) return;
  port::tag(pso.Get(), entry);
  bifrost::tag_inputs(pso.Get(), root, *entry);
  if (root && !entry->sampled.exchange(true)) {
    UINT size = 0;
    root->GetPrivateData(root_layout_tag, &size, nullptr);
    std::vector<char> text(size);
    if (size && SUCCEEDED(root->GetPrivateData(root_layout_tag, &size, text.data())))
      ACO_LOG("layout %s %s%s", entry->role.c_str(), entry->detail.c_str(), text.data());
  }
}
// Valhalla creates its PSOs through Create*PipelineState only when its pipeline libraries
// (Documents\Assassin's Creed Valhalla\cache\library_*) miss. Once they hold the pipelines, later
// launches load them from the libraries, so loads are tagged the same way as creations.
struct Source {
  const char* name;
  std::atomic<unsigned> calls{}, matched{};
};
Source created_pso{"created"}, loaded_pso{"loaded from a pipeline library"}, stream_pso{"created from a stream"},
    loaded_stream_pso{"loaded from a pipeline library as a stream"};
void counted(Source& source, IUnknown* object) {
  ComPtr<ID3D12PipelineState> pso;
  bool match = object && SUCCEEDED(object->QueryInterface(IID_PPV_ARGS(&pso))) && port::binding(pso.Get());
  const auto n = ++source.calls;
  const auto m = match ? ++source.matched : source.matched.load();
  if (n == 1 || (match && m == 1) || n % 2000 == 0)
    ACO_LOG("Bifrost: pipelines %s: %u, %u recognised", source.name, n, m);
}
void graphics_pipeline(ID3D12Device* dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc, IUnknown* object) {
  tag_pipeline(object, desc.PS, desc.pRootSignature);
  ComPtr<ID3D12PipelineState> pso;
  if (FAILED(object->QueryInterface(IID_PPV_ARGS(&pso)))) return;
  bifrost::tag_hud(dev, pso.Get(), desc);
  auto entry = port::binding(pso.Get());
  if (entry && entry->role == "PS/uicompositing.hlsl/PS_ShadePixel" &&
      entry->detail.starts_with("CompositeTextureInvSrcAlpha,"))
    bifrost::prepare_composite(dev, desc, pso.Get());
}
HRESULT WINAPI graphics(ID3D12Device* dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID iid, void** out) {
  auto hr = orig<decltype(graphics)>(dev, port::graphics_pso)(dev, desc, iid, out);
  if (SUCCEEDED(hr) && out && *out && desc) {
    graphics_pipeline(dev, *desc, static_cast<IUnknown*>(*out));
    counted(created_pso, static_cast<IUnknown*>(*out));
  }
  return hr;
}
HRESULT WINAPI compute(ID3D12Device* dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID iid, void** out) {
  auto hr = orig<decltype(compute)>(dev, port::compute_pso)(dev, desc, iid, out);
  if (SUCCEEDED(hr) && out && *out && desc) tag_pipeline(static_cast<IUnknown*>(*out), desc->CS, desc->pRootSignature);
  return hr;
}

// A pipeline state stream as the equivalent graphics or compute description. Subobjects are
// pointer-aligned {type, payload} pairs; absent ones take the runtime's defaults.
struct StreamPipeline {
  bool compute{}, shader{};
  D3D12_GRAPHICS_PIPELINE_STATE_DESC graphics{};
  D3D12_COMPUTE_PIPELINE_STATE_DESC cs{};
};
constexpr size_t round_up(size_t v, size_t a) { return (v + a - 1) / a * a; }
template <class T>
const T& payload(const char* at) {
  return *reinterpret_cast<const T*>(at + round_up(sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE), alignof(T)));
}
template <class T>
constexpr size_t subobject() {
  return round_up(round_up(sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE), alignof(T)) + sizeof(T), sizeof(void*));
}
void stream_defaults(D3D12_GRAPHICS_PIPELINE_STATE_DESC& g) {
  g.SampleMask = UINT_MAX;
  g.SampleDesc.Count = 1;
  g.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  for (auto& rt : g.BlendState.RenderTarget) {
    rt.SrcBlend = rt.SrcBlendAlpha = D3D12_BLEND_ONE;
    rt.DestBlend = rt.DestBlendAlpha = D3D12_BLEND_ZERO;
    rt.BlendOp = rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rt.LogicOp = D3D12_LOGIC_OP_NOOP;
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  }
  g.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  g.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
  g.RasterizerState.DepthClipEnable = TRUE;
  auto& ds = g.DepthStencilState;
  ds.DepthEnable = TRUE;
  ds.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
  ds.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
  ds.StencilReadMask = ds.StencilWriteMask = 0xff;
  for (auto* face : {&ds.FrontFace, &ds.BackFace}) {
    face->StencilFailOp = face->StencilDepthFailOp = face->StencilPassOp = D3D12_STENCIL_OP_KEEP;
    face->StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
  }
}
bool read_stream(const D3D12_PIPELINE_STATE_STREAM_DESC* desc, StreamPipeline& out) {
  if (!desc || !desc->pPipelineStateSubobjectStream) return false;
  auto& g = out.graphics;
  stream_defaults(g);
  const char* at = static_cast<const char*>(desc->pPipelineStateSubobjectStream);
  const char* end = at + desc->SizeInBytes;
  while (at + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= end) {
    const auto type = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*>(at);
    size_t size = 0;
    switch (type) {
#define SUB(kind, T, ...)                          \
  case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_##kind: \
    size = subobject<T>();                         \
    if (at + size > end) return out.shader;        \
    (__VA_ARGS__)(payload<T>(at));                 \
    break;
      SUB(ROOT_SIGNATURE, ID3D12RootSignature*, [&](auto v) { g.pRootSignature = out.cs.pRootSignature = v; })
      SUB(VS, D3D12_SHADER_BYTECODE, [&](auto v) { g.VS = v; })
      SUB(PS, D3D12_SHADER_BYTECODE, [&](auto v) { g.PS = v, out.shader = true; })
      SUB(DS, D3D12_SHADER_BYTECODE, [&](auto v) { g.DS = v; })
      SUB(HS, D3D12_SHADER_BYTECODE, [&](auto v) { g.HS = v; })
      SUB(GS, D3D12_SHADER_BYTECODE, [&](auto v) { g.GS = v; })
      SUB(CS, D3D12_SHADER_BYTECODE, [&](auto v) { out.cs.CS = v, out.compute = out.shader = true; })
      SUB(STREAM_OUTPUT, D3D12_STREAM_OUTPUT_DESC, [&](auto v) { g.StreamOutput = v; })
      SUB(BLEND, D3D12_BLEND_DESC, [&](const auto& v) { g.BlendState = v; })
      SUB(SAMPLE_MASK, UINT, [&](auto v) { g.SampleMask = v; })
      SUB(RASTERIZER, D3D12_RASTERIZER_DESC, [&](auto v) { g.RasterizerState = v; })
      SUB(DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC, [&](auto v) { g.DepthStencilState = v; })
      SUB(INPUT_LAYOUT, D3D12_INPUT_LAYOUT_DESC, [&](auto v) { g.InputLayout = v; })
      SUB(IB_STRIP_CUT_VALUE, D3D12_INDEX_BUFFER_STRIP_CUT_VALUE, [&](auto v) { g.IBStripCutValue = v; })
      SUB(PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE, [&](auto v) { g.PrimitiveTopologyType = v; })
      SUB(RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY, [&](const auto& v) {
        g.NumRenderTargets = v.NumRenderTargets;
        for (UINT i = 0; i < 8; ++i) g.RTVFormats[i] = v.RTFormats[i];
      })
      SUB(DEPTH_STENCIL_FORMAT, DXGI_FORMAT, [&](auto v) { g.DSVFormat = v; })
      SUB(SAMPLE_DESC, DXGI_SAMPLE_DESC, [&](auto v) { g.SampleDesc = v; })
      SUB(NODE_MASK, UINT, [&](auto v) { g.NodeMask = out.cs.NodeMask = v; })
      SUB(CACHED_PSO, D3D12_CACHED_PIPELINE_STATE, [&](auto v) { g.CachedPSO = out.cs.CachedPSO = v; })
      SUB(FLAGS, D3D12_PIPELINE_STATE_FLAGS, [&](auto v) { g.Flags = out.cs.Flags = v; })
      // DESC1 is DESC followed by DepthBoundsTestEnable.
      SUB(DEPTH_STENCIL1, D3D12_DEPTH_STENCIL_DESC1,
          [&](const auto& v) { memcpy(&g.DepthStencilState, &v, sizeof(g.DepthStencilState)); })
      SUB(VIEW_INSTANCING, D3D12_VIEW_INSTANCING_DESC, [](const auto&) {})
      SUB(AS, D3D12_SHADER_BYTECODE, [](const auto&) {})
      SUB(MS, D3D12_SHADER_BYTECODE, [](const auto&) {})
#undef SUB
      default:
        // A newer subobject of unknown size: keep what has been read.
        return out.shader;
    }
    at += size;
  }
  return out.shader;
}
void stream_pipeline(ID3D12Device* dev, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, IUnknown* object) {
  StreamPipeline p;
  if (!read_stream(desc, p)) return;
  if (p.compute)
    tag_pipeline(object, p.cs.CS, p.cs.pRootSignature);
  else
    graphics_pipeline(dev, p.graphics, object);
}
HRESULT WINAPI stream(ID3D12Device2* dev, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID iid, void** out) {
  auto hr = orig<decltype(stream)>(dev, port::stream_pso)(dev, desc, iid, out);
  if (SUCCEEDED(hr) && out && *out) {
    stream_pipeline(dev, desc, static_cast<IUnknown*>(*out));
    counted(stream_pso, static_cast<IUnknown*>(*out));
  }
  return hr;
}
ComPtr<ID3D12Device> library_device(ID3D12PipelineLibrary* library) {
  ComPtr<ID3D12Device> dev;
  library->GetDevice(IID_PPV_ARGS(&dev));
  return dev;
}
HRESULT WINAPI load_graphics(ID3D12PipelineLibrary* library, LPCWSTR name, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc,
                             REFIID iid, void** out) {
  auto hr = orig<decltype(load_graphics)>(library, port::load_graphics)(library, name, desc, iid, out);
  if (SUCCEEDED(hr) && out && *out && desc) {
    if (auto dev = library_device(library)) graphics_pipeline(dev.Get(), *desc, static_cast<IUnknown*>(*out));
    counted(loaded_pso, static_cast<IUnknown*>(*out));
  }
  return hr;
}
HRESULT WINAPI load_compute(ID3D12PipelineLibrary* library, LPCWSTR name, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
                            REFIID iid, void** out) {
  auto hr = orig<decltype(load_compute)>(library, port::load_compute)(library, name, desc, iid, out);
  if (SUCCEEDED(hr) && out && *out && desc) tag_pipeline(static_cast<IUnknown*>(*out), desc->CS, desc->pRootSignature);
  return hr;
}
HRESULT WINAPI load_stream(ID3D12PipelineLibrary1* library, LPCWSTR name, const D3D12_PIPELINE_STATE_STREAM_DESC* desc,
                           REFIID iid, void** out) {
  auto hr = orig<decltype(load_stream)>(library, port::load_stream)(library, name, desc, iid, out);
  if (SUCCEEDED(hr) && out && *out) {
    if (auto dev = library_device(library)) stream_pipeline(dev.Get(), desc, static_cast<IUnknown*>(*out));
    counted(loaded_stream_pso, static_cast<IUnknown*>(*out));
  }
  return hr;
}
HRESULT WINAPI create_library(ID3D12Device1* dev, const void* blob, SIZE_T size, REFIID iid, void** out) {
  auto hr = orig<decltype(create_library)>(dev, port::create_library)(dev, blob, size, iid, out);
  ComPtr<ID3D12PipelineLibrary> library;
  if (SUCCEEDED(hr) && out && *out &&
      SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&library)))) {
    hook_vtable(library.Get(), port::load_graphics, reinterpret_cast<void*>(load_graphics));
    hook_vtable(library.Get(), port::load_compute, reinterpret_cast<void*>(load_compute));
    ComPtr<ID3D12PipelineLibrary1> library1;
    if (SUCCEEDED(library.As(&library1)))
      hook_vtable(library1.Get(), port::load_stream, reinterpret_cast<void*>(load_stream));
  }
  return hr;
}
void observe(ID3D12PipelineState* pso) {
  auto* entry = port::binding(pso);
  if (!entry || entry->bound.exchange(true, std::memory_order_relaxed)) return;
  port::bound(*entry);
  static std::atomic<bool> checked{false};
  if (!checked.exchange(true)) {
    ComPtr<ID3D12Device> dev;
    if (SUCCEEDED(pso->GetDevice(IID_PPV_ARGS(&dev)))) check_features(dev.Get());
  }
}
void WINAPI bind(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso) {
  orig<decltype(bind)>(list, port::set_pso)(list, pso);
  bifrost::bind_inputs(list, pso);
  if (auto* r = bifrost::dual::list(list)) bind(r, pso);
  observe(pso);
}
HRESULT WINAPI reset(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* allocator, ID3D12PipelineState* pso) {
  auto hr = orig<decltype(reset)>(list, port::reset_list)(list, allocator, pso);
  if (SUCCEEDED(hr)) {
    bifrost::dual::reset_list(list, allocator, pso);
    bifrost::eye::allocator(list, allocator);
    bifrost::replay::reset(list);
    bifrost::clear_frame_size(list);
    bifrost::forget_dispatch_camera(list);
    bifrost::reset_inputs(list, pso);
    observe(pso);
  }
  return hr;
}
HRESULT WINAPI create_queue(ID3D12Device* dev, const D3D12_COMMAND_QUEUE_DESC* desc, REFIID iid, void** out) {
  auto hr = orig<decltype(create_queue)>(dev, port::create_queue)(dev, desc, iid, out);
  ComPtr<ID3D12CommandQueue> q;
  if (SUCCEEDED(hr) && out && *out && SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&q))))
    bifrost::observe_queue(q.Get());
  return hr;
}
HRESULT WINAPI command_list(ID3D12Device* dev, UINT node, D3D12_COMMAND_LIST_TYPE type, ID3D12CommandAllocator* a,
                            ID3D12PipelineState* pso, REFIID iid, void** out) {
  auto hr = orig<decltype(command_list)>(dev, port::create_list)(dev, node, type, a, pso, iid, out);
  if (SUCCEEDED(hr) && out && *out) {
    ComPtr<ID3D12GraphicsCommandList> list;
    if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&list)))) {
      hook_vtable(list.Get(), port::set_pso, reinterpret_cast<void*>(bind));
      hook_vtable(list.Get(), port::reset_list, reinterpret_cast<void*>(reset));
      bifrost::observe_commands(list.Get());
      bifrost::dual::make_list(list.Get(), dev, node, type, a, pso);
      bifrost::eye::allocator(list.Get(), a);
      bifrost::replay::reset(list.Get());
      bifrost::reset_inputs(list.Get(), pso);
      observe(pso);
    }
  }
  return hr;
}
}  // namespace

extern "C" BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH && port::active()) {
    // Before the game reads ACValhalla.ini.
    bifrost::scale_preinit();
    // Device creation comes after the splash has already been shown on some launches.
    auto mode = bifrost::option_text(L"stereo", L"mode", L"off");
    if (mode == L"auto" || mode == L"sbs") {
      log_init(PORT_WNAME L".log");
      const auto output = bifrost::option_text(L"stereo", L"output", L"auto");
      aco::display_hint_log(mode == L"auto" ? "auto" : "sbs", output == L"auto" ? "auto" : output == L"sbs" ? "sbs" : "hsbs");
#if !defined(PORT_MIRAGE)  // no stereo artwork for Mirage's splash yet
      start_stereo_splash(module, mode == L"sbs", bifrost::option(L"stereo", L"swap", 0) != 0);
#endif
    }
  }
  return TRUE;
}

extern "C" HRESULT WINAPI bifrost_create(IUnknown* adapter, D3D_FEATURE_LEVEL level, REFIID iid, void** out) {
  static auto fn = real<decltype(&D3D12CreateDevice)>("D3D12CreateDevice");
  if (!fn) return E_NOINTERFACE;
  auto hr = fn(adapter, level, iid, out);
  if (port::active() && SUCCEEDED(hr) && out && *out) {
    ComPtr<ID3D12Device> dev;
    if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&dev)))) {
      log_init(PORT_WNAME L".log");
      bifrost::observe_factory(adapter);
      bifrost::observe_descriptors(dev.Get());
      if (bifrost::dual::enabled()) hook_vtable(dev.Get(), port::create_queue, reinterpret_cast<void*>(create_queue));
      ACO_LOG("Bifrost %s: D3D12 device, requested feature level 0x%x", PORT_VERSION, level);
      bifrost::observe_adapter(dev.Get());
#if defined(PORT_MIRAGE)
      bifrost::observe_game_ngx();
      fanous::window::configure();
#endif
      hook_vtable(dev.Get(), port::create_root, reinterpret_cast<void*>(root_signature));
      hook_vtable(dev.Get(), port::graphics_pso, reinterpret_cast<void*>(graphics));
      hook_vtable(dev.Get(), port::compute_pso, reinterpret_cast<void*>(compute));
      ComPtr<ID3D12Device1> dev1;
      if (SUCCEEDED(dev.As(&dev1))) hook_vtable(dev1.Get(), port::create_library, reinterpret_cast<void*>(create_library));
      ComPtr<ID3D12Device2> dev2;
      if (SUCCEEDED(dev.As(&dev2))) hook_vtable(dev2.Get(), port::stream_pso, reinterpret_cast<void*>(stream));
      hook_vtable(dev.Get(), port::create_list, reinterpret_cast<void*>(command_list));
    }
  }
  return hr;
}

#define FORWARD(name, signature, args)              \
  extern "C" HRESULT WINAPI port_##name signature { \
    static auto fn = real<decltype(&name)>(#name);  \
    return fn ? fn args : E_NOINTERFACE;            \
  }
FORWARD(D3D12CreateRootSignatureDeserializer, (const void* p, SIZE_T n, REFIID i, void** o), (p, n, i, o))
FORWARD(D3D12CreateVersionedRootSignatureDeserializer, (const void* p, SIZE_T n, REFIID i, void** o), (p, n, i, o))
FORWARD(D3D12EnableExperimentalFeatures, (UINT n, const IID* i, void* c, UINT* s), (n, i, c, s))
FORWARD(D3D12GetInterface, (REFCLSID c, REFIID i, void** o), (c, i, o))
FORWARD(D3D12SerializeRootSignature,
        (const D3D12_ROOT_SIGNATURE_DESC* d, D3D_ROOT_SIGNATURE_VERSION v, ID3DBlob** b, ID3DBlob** e), (d, v, b, e))
FORWARD(D3D12SerializeVersionedRootSignature,
        (const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* d, ID3DBlob** b, ID3DBlob** e), (d, b, e))
FORWARD(D3D12GetDebugInterface, (REFIID i, void** o), (i, o))

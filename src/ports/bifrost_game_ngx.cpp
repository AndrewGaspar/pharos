#include "ports/bifrost_timing.h"
#include "ports/bifrost_game_ngx.h"

#include <windows.h>
#include <d3d12.h>
#include <nvsdk_ngx_defs.h>

#include <atomic>
#include <cstring>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

#include "core/log.h"
#include "dlss/ngx.h"
#include "ports/bifrost_backend.h"
#include "ports/bifrost_dual.h"
#include "ports/bifrost_guides.h"
#include "ports/bifrost_lists.h"

namespace bifrost {
namespace {
using namespace aco;
using Create = NVSDK_NGX_Result (*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*,
                                    NVSDK_NGX_Handle**);
using Evaluate = NVSDK_NGX_Result (*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*,
                                      void*);
using Release = NVSDK_NGX_Result (*)(NVSDK_NGX_Handle*);
Create real_create{};
Evaluate real_evaluate{};
Release real_release{};
using Capabilities = NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter**);
using Requirements = NVSDK_NGX_Result (*)(IDXGIAdapter*, const NVSDK_NGX_FeatureDiscoveryInfo*,
                                          NVSDK_NGX_FeatureRequirement*);
Capabilities real_capabilities{};
Requirements real_requirements{};
std::mutex lock;
struct Feature {
  NVSDK_NGX_Handle* right{};  // the right eye's; null in 2D
  int flags{};                // DLSS.Feature.Create.Flags
};
std::map<const NVSDK_NGX_Handle*, Feature> features;  // the game's DLSS features

// Every texture a DLSS evaluation can read or write.
const char* const textures[]{
    NVSDK_NGX_Parameter_Color, NVSDK_NGX_Parameter_Output, NVSDK_NGX_Parameter_Depth,
    NVSDK_NGX_Parameter_MotionVectors, NVSDK_NGX_Parameter_TransparencyMask, NVSDK_NGX_Parameter_ExposureTexture,
    NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask, NVSDK_NGX_Parameter_MotionVectors3D,
    NVSDK_NGX_Parameter_IsParticleMask, NVSDK_NGX_Parameter_AnimatedTextureMask,
    NVSDK_NGX_Parameter_DepthHighRes, NVSDK_NGX_Parameter_Position_ViewSpace,
    NVSDK_NGX_Parameter_RayTracingHitDistance, NVSDK_NGX_Parameter_MotionVectorsReflection,
};

NVSDK_NGX_Result create(ID3D12GraphicsCommandList* list, NVSDK_NGX_Feature id, NVSDK_NGX_Parameter* params,
                        NVSDK_NGX_Handle** out) {
  auto* right = dual::list(list);  // null for Bifrost's own calls
  dual::Internal internal;
  const auto result = real_create(list, id, params, out);
  if (id != NVSDK_NGX_Feature_SuperSampling || NVSDK_NGX_FAILED(result) || !out || !*out) return result;
  ngx::Params p(params);
  Feature made;
  p.get(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, &made.flags);
  if (!right) {
    std::lock_guard guard(lock);
    features[*out] = made;
    return result;
  }
  NVSDK_NGX_Handle* second{};
  const auto other = real_create(right, id, params, &second);
  unsigned width{}, height{}, out_width{}, out_height{};
  p.get(NVSDK_NGX_Parameter_Width, &width);
  p.get(NVSDK_NGX_Parameter_Height, &height);
  p.get(NVSDK_NGX_Parameter_OutWidth, &out_width);
  p.get(NVSDK_NGX_Parameter_OutHeight, &out_height);
  ACO_LOG("Bifrost: the game's DLSS %ux%u -> %ux%u, a second one for the right eye: %s", width, height, out_width,
          out_height, ngx::result_str(other));
  if (NVSDK_NGX_FAILED(other) || !second) return result;
  made.right = second;
  std::lock_guard guard(lock);
  features[*out] = made;
  return result;
}

NVSDK_NGX_Result evaluate(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Handle* feature,
                          const NVSDK_NGX_Parameter* params, void* callback) {
  auto* right = dual::list(list);
  dual::Internal internal;
  Feature known;
  bool upscaler = false;  // the game's own DLSS, not the mod's frame generation
  {
    std::lock_guard guard(lock);
    if (auto i = features.find(feature); i != features.end()) known = i->second, upscaler = true;
  }
  const UINT64 call = upscaler && params ? guides::next_call() : 0;
  if (call) guides::inputs(list, params, known.flags, 0, call);
  const auto result = [&] {
    timing::Scope timed(timing::Site::dlss_left);
    return real_evaluate(list, feature, params, callback);
  }();
  auto* second = known.right;
  if (!right || !params || !second) return result;
  // The parameters are the game's own object: put the right eye's textures in, then its own back.
  ngx::Params p(const_cast<NVSDK_NGX_Parameter*>(params));
  ID3D12Resource* image{};
  if (!p.get(NVSDK_NGX_Parameter_Output, &image) || dual::other(image) == image) return result;  // nowhere to write
  std::vector<std::pair<const char*, ID3D12Resource*>> own;
  const char* shared{};
  for (const char* name : textures) {
    ID3D12Resource* texture{};
    if (!p.get(name, &texture) || !texture) continue;
    auto* other = dual::other(texture);
    if (other == texture) {
      shared = name;
      continue;
    }
    own.emplace_back(name, texture);
    p.set(name, other);
  }
  guides::inputs(right, params, known.flags, 1, call);
  const auto other = [&] {
    timing::Scope timed(timing::Site::dlss_right);
    return real_evaluate(right, second, params, callback);
  }();
  for (auto& [name, texture] : own) p.set(name, texture);
  static std::atomic<unsigned> count{};
  const auto n = ++count;
  if (n <= 3 || n % 1800 == 0 || (NVSDK_NGX_FAILED(other) && n % 60 == 0))
    ACO_LOG("Bifrost: right eye DLSS #%u: %s with %zu textures of its own, shared: %s", n, ngx::result_str(other),
            own.size(), shared ? shared : "none");
  return result;
}

NVSDK_NGX_Result release(NVSDK_NGX_Handle* feature) {
  NVSDK_NGX_Handle* second{};
  {
    std::lock_guard guard(lock);
    if (auto i = features.find(feature); i != features.end()) {
      second = i->second.right;
      features.erase(i);
    }
  }
  dual::Internal internal;
  if (second) real_release(second);
  return real_release(feature);
}

// What the driver tells the game about frame generation (lab only): why its menu does or doesn't offer it.
NVSDK_NGX_Result capabilities(NVSDK_NGX_Parameter** out) {
  const auto result = real_capabilities(out);
  static std::atomic<unsigned> count{};
  if (NVSDK_NGX_FAILED(result) || !out || !*out || ++count > 4) return result;
  ngx::Params p(*out);
  int sr = -1, fg = -1, init = -1, update = -1;
  p.get(NVSDK_NGX_Parameter_SuperSampling_Available, &sr);
  p.get("FrameGeneration.Available", &fg);
  p.get("FrameGeneration.FeatureInitResult", &init);
  p.get("FrameGeneration.NeedsUpdatedDriver", &update);
  ACO_LOG("Bifrost: NGX tells the game: upscaling %d, frame generation %d (init %s, driver update %d)", sr, fg,
          ngx::result_str(NVSDK_NGX_Result(init)), update);
  return result;
}
NVSDK_NGX_Result requirements(IDXGIAdapter* adapter, const NVSDK_NGX_FeatureDiscoveryInfo* info,
                              NVSDK_NGX_FeatureRequirement* out) {
  const auto result = real_requirements(adapter, info, out);
  static std::atomic<unsigned> count{};
  if (info && out && ++count <= 8)
    ACO_LOG("Bifrost: NGX requirements for feature %d: %s, support 0x%x, architecture 0x%x, OS %s", int(info->FeatureID),
            ngx::result_str(result), unsigned(out->FeatureSupported), out->MinHWArchitecture, out->MinOSVersion);
  return result;
}

// Points an export at `to`. Export addresses are 32-bit offsets from the module, so they lead to a
// jump placed within 4 GiB above it. Returns the original function.
void* replace_export(HMODULE module, const char* name, void* to, BYTE*& thunks) {
  auto* base = reinterpret_cast<BYTE*>(module);
  const auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
  const auto dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
  if (!dir.VirtualAddress) return nullptr;
  const auto* exports = reinterpret_cast<IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
  const auto* names = reinterpret_cast<DWORD*>(base + exports->AddressOfNames);
  const auto* ordinals = reinterpret_cast<WORD*>(base + exports->AddressOfNameOrdinals);
  auto* functions = reinterpret_cast<DWORD*>(base + exports->AddressOfFunctions);
  for (DWORD i = 0; i < exports->NumberOfNames; ++i) {
    if (strcmp(reinterpret_cast<const char*>(base + names[i]), name)) continue;
    DWORD& entry = functions[ordinals[i]];
    if (entry >= dir.VirtualAddress && entry < dir.VirtualAddress + dir.Size) return nullptr;  // forwarded
    if (!thunks) {
      for (UINT64 offset = (nt->OptionalHeader.SizeOfImage + 0xffffull) & ~0xffffull; offset < 0xf0000000ull && !thunks;
           offset += 0x10000)
        thunks = static_cast<BYTE*>(VirtualAlloc(base + offset, 0x1000, MEM_COMMIT | MEM_RESERVE,
                                                 PAGE_EXECUTE_READWRITE));
      if (!thunks) return nullptr;
    }
    void* original = base + entry;
    BYTE jump[]{0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xe0};  // mov rax, to; jmp rax
    memcpy(jump + 2, &to, sizeof(to));
    memcpy(thunks, jump, sizeof(jump));
    DWORD old{};
    if (!VirtualProtect(&entry, sizeof(entry), PAGE_READWRITE, &old)) return nullptr;
    entry = DWORD(thunks - base);
    VirtualProtect(&entry, sizeof(entry), old, &old);
    thunks += 16;
    return original;
  }
  return nullptr;
}
}  // namespace

void observe_game_ngx() {
  static std::once_flag once;
  static const bool lab = GetEnvironmentVariableW(L"QUIVER_LAB", nullptr, 0) != 0;
  if (!dual::enabled() && !guides::wanted() && !lab) return;
  std::call_once(once, [] {
    const unsigned vendor = adapter_vendor();
    if (vendor && vendor != 0x10de) return;
    HMODULE core = ngx::core_module();
    if (!core) return;
    // The originals first: a hooked export must never find its original missing.
    real_create = reinterpret_cast<Create>(GetProcAddress(core, "NVSDK_NGX_D3D12_CreateFeature"));
    real_evaluate = reinterpret_cast<Evaluate>(GetProcAddress(core, "NVSDK_NGX_D3D12_EvaluateFeature"));
    real_release = reinterpret_cast<Release>(GetProcAddress(core, "NVSDK_NGX_D3D12_ReleaseFeature"));
    if (!real_create || !real_evaluate || !real_release) {
      ACO_LOG("Bifrost: NGX core without D3D12 DLSS; the game's DLSS can't serve the right eye");
      return;
    }
    BYTE* thunks{};
    if (lab) {
      real_capabilities =
          reinterpret_cast<Capabilities>(GetProcAddress(core, "NVSDK_NGX_D3D12_GetCapabilityParameters"));
      real_requirements = reinterpret_cast<Requirements>(GetProcAddress(core, "NVSDK_NGX_D3D12_GetFeatureRequirements"));
      if (real_capabilities)
        replace_export(core, "NVSDK_NGX_D3D12_GetCapabilityParameters", reinterpret_cast<void*>(capabilities), thunks);
      if (real_requirements)
        replace_export(core, "NVSDK_NGX_D3D12_GetFeatureRequirements", reinterpret_cast<void*>(requirements), thunks);
    }
    if (!dual::enabled() && !guides::wanted()) return;
    const bool ok = replace_export(core, "NVSDK_NGX_D3D12_CreateFeature", reinterpret_cast<void*>(create), thunks) &&
                    replace_export(core, "NVSDK_NGX_D3D12_EvaluateFeature", reinterpret_cast<void*>(evaluate), thunks) &&
                    replace_export(core, "NVSDK_NGX_D3D12_ReleaseFeature", reinterpret_cast<void*>(release), thunks);
    ACO_LOG("Bifrost: the game's DLSS calls are %s", !ok ? "out of reach" : dual::enabled() ? "followed for the right eye" : "followed for frame generation");
  });
}
}  // namespace bifrost

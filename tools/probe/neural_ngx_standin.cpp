// Stands in for the NVIDIA driver's _nvngx.dll in tools/lab/neural-test, to prove that test without an NVIDIA card or library. It takes the call of DLSS 5 only when
// every value is there with its right type; it loads no library, and its "network" is the picture with its upper left quarter shown twice.
// NEURAL_REFUSES=start|available|create|create-11|evaluate: that step fails, as NVIDIA's may; create-11: with Direct3D 11 only.
#include <d3d11.h>
#include <d3d12.h>
#include <nvsdk_ngx_defs.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

namespace {
struct Value {
  char type;
  UINT64 bits;
};
struct Parameters {  // NVSDK_NGX_Parameter as Microsoft's compiler lays it out (src/dlss/ngx.cpp)
  void* const* table;
  std::map<std::string, Value> values;
};
template <class T, char type>
void set(Parameters* p, const char* name, T v) {
  UINT64 bits{};
  memcpy(&bits, &v, sizeof(v));
  p->values[name] = {type, bits};
}
template <class T>
NVSDK_NGX_Result get(const Parameters* p, const char* name, T* v) {
  const auto i = p->values.find(name);
  if (i == p->values.end()) return NVSDK_NGX_Result_FAIL_InvalidParameter;
  memcpy(v, &i->second.bits, sizeof(*v));
  return NVSDK_NGX_Result_Success;
}
void reset(Parameters* p) { p->values.clear(); }
template <class T, char type>
void* setter() { return reinterpret_cast<void*>(set<T, type>); }
template <class T>
void* getter() { return reinterpret_cast<void*>(get<T>); }
void* const slots[] = {setter<void*, 'p'>(), setter<void*, '2'>(), setter<void*, '1'>(), setter<int, 'i'>(), setter<unsigned, 'u'>(), setter<double, 'd'>(), setter<float, 'f'>(), setter<UINT64, 'l'>(),
                       getter<void*>(), getter<void*>(), getter<void*>(), getter<int>(), getter<unsigned>(), getter<double>(), getter<float>(), getter<UINT64>(), reinterpret_cast<void*>(reset)};
bool refuses(const char* step) { return getenv("NEURAL_REFUSES") && !strcmp(getenv("NEURAL_REFUSES"), step); }
NVSDK_NGX_AppLogCallback g_log;
void say(const std::string& s) { if (g_log) g_log(s.c_str(), NVSDK_NGX_LOGGING_LEVEL_ON, static_cast<NVSDK_NGX_Feature>(18)); }
const Parameters& of(const NVSDK_NGX_Parameter* p) { return *reinterpret_cast<const Parameters*>(p); }
template <class T>
T value(const NVSDK_NGX_Parameter* p, const char* name) { T v{}; get(&of(p), name, &v); return v; }
// "name:type name:type ...": false, and a line in the log, for the first that is missing or of another type.
bool has(const NVSDK_NGX_Parameter* p, const char* names) {
  for (std::string all = names; !all.empty();) {
    const auto end = all.find(' ');
    const std::string one = all.substr(0, end), name = "DLSSNR." + one.substr(0, one.size() - 2);
    all = end == std::string::npos ? "" : all.substr(end + 1);
    const auto i = of(p).values.find(name);
    if (i == of(p).values.end() || i->second.type != one.back()) return say("stand-in: " + name + " is missing or of the wrong type"), false;
  }
  return true;
}
struct Feature {
  unsigned id = 1, width, height;
};
unsigned g_features, g_frames[8], g_resets[8];  // for each feature in the order they were made
NVSDK_NGX_Result create(NVSDK_NGX_Feature which, NVSDK_NGX_Parameter* p, NVSDK_NGX_Handle** out) {
  if (which != 18) return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
  if (refuses("create")) return NVSDK_NGX_Result_FAIL_PlatformError;
  if (!of(p).values.count("DLSSNRGetStatsCallback")) return NVSDK_NGX_Result_FAIL_UnableToInitializeFeature;  // only the capability parameters will do
  if (!has(p, "Width:u Height:u Hint.Render.Preset:i")) return NVSDK_NGX_Result_FAIL_InvalidParameter;
  *out = reinterpret_cast<NVSDK_NGX_Handle*>(new Feature{++g_features, value<unsigned>(p, "DLSSNR.Width"), value<unsigned>(p, "DLSSNR.Height")});
  return NVSDK_NGX_Result_Success;
}
bool frame_ok(const Feature* f, const NVSDK_NGX_Parameter* p, char resource) {
  std::string names;
  for (const char* n : {"Color", "Output", "Depth", "MVec"}) {
    names += std::string(n) + ":" + resource + " ";
    for (const char* s : {"SubrectBaseX", "SubrectBaseY", "SubrectWidth", "SubrectHeight"}) names += std::string(n) + s + ":u ";
    if (!value<void*>(p, (std::string("DLSSNR.") + n).c_str())) return say(std::string("stand-in: no ") + n), false;
  }
  names += "MVecScaleX:f MVecScaleY:f DepthInverted:i Reset:i Enabled:i UICorrection:i Intensity:f LocalToneStrength:f LocalStructureStrength:f Style:u UseAutoMask:i MaskBlendMode:i SkinStructureStrength:f";
  return has(p, names.c_str()) && value<unsigned>(p, "DLSSNR.ColorSubrectWidth") == f->width && value<unsigned>(p, "DLSSNR.OutputSubrectHeight") == f->height &&
         value<float>(p, "DLSSNR.MVecScaleX") == float(value<unsigned>(p, "DLSSNR.MVecSubrectWidth"));
}
NVSDK_NGX_Result __cdecl stats(NVSDK_NGX_Parameter* p) {
  set<UINT64, 'l'>(reinterpret_cast<Parameters*>(p), "SizeInBytes", 123ull << 20);
  return NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result start(const NVSDK_NGX_FeatureCommonInfo* c) {
  g_log = c ? c->LoggingInfo.LoggingCallback : nullptr;
  say("stand-in: this is not NVIDIA's");
  return refuses("start") ? NVSDK_NGX_Result_FAIL_Denied : NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result parameters(NVSDK_NGX_Parameter** out, bool able) {
  auto* p = new Parameters{slots, {}};
  if (able) set<int, 'i'>(p, "DLSSNR.Available", !refuses("available")), set<int, 'i'>(p, "DLSSNR.FeatureInitResult", refuses("available") ? NVSDK_NGX_Result_FAIL_OutOfDate : 1), set<void*, 'p'>(p, "DLSSNRGetStatsCallback", reinterpret_cast<void*>(stats));
  *out = reinterpret_cast<NVSDK_NGX_Parameter*>(p);
  return NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result needs(NVSDK_NGX_FeatureRequirement* out) { out->FeatureSupported = NVSDK_NGX_FeatureSupportResult_Supported, out->MinHWArchitecture = 0x1b0; return NVSDK_NGX_Result_Success; }
}  // namespace
#define EXPORT(T) extern "C" __declspec(dllexport) T
#define BOTH(API, DEVICE)                                                                                                                                                                     \
  EXPORT(NVSDK_NGX_Result) NVSDK_NGX_##API##_Init(unsigned long long, const wchar_t*, DEVICE*, NVSDK_NGX_Version, const NVSDK_NGX_FeatureCommonInfo* c) { return start(c); }                       \
  EXPORT(NVSDK_NGX_Result) NVSDK_NGX_##API##_Init_Ext(unsigned long long, const wchar_t*, DEVICE*, NVSDK_NGX_Version, const NVSDK_NGX_Parameter*) { return start(nullptr); }                       \
  EXPORT(NVSDK_NGX_Result) NVSDK_NGX_##API##_GetCapabilityParameters(NVSDK_NGX_Parameter** out) { return parameters(out, true); }                                                                  \
  EXPORT(NVSDK_NGX_Result) NVSDK_NGX_##API##_AllocateParameters(NVSDK_NGX_Parameter** out) { return parameters(out, false); }                                                                      \
  EXPORT(NVSDK_NGX_Result) NVSDK_NGX_##API##_DestroyParameters(NVSDK_NGX_Parameter* p) { delete reinterpret_cast<Parameters*>(p); return NVSDK_NGX_Result_Success; }                                \
  EXPORT(NVSDK_NGX_Result) NVSDK_NGX_##API##_GetFeatureRequirements(IDXGIAdapter*, const NVSDK_NGX_FeatureDiscoveryInfo*, NVSDK_NGX_FeatureRequirement* out) { return needs(out); }                \
  EXPORT(NVSDK_NGX_Result) NVSDK_NGX_##API##_ReleaseFeature(NVSDK_NGX_Handle* h) { delete reinterpret_cast<Feature*>(h); return NVSDK_NGX_Result_Success; }
EXPORT(int) neural_standin() { return 1; }  // so that nobody takes it for the driver's
// How many frames, and how many of them without history, the nth feature (from 1) has had: does each eye have its own?
EXPORT(void) neural_standin_seen(unsigned n, unsigned* frames, unsigned* resets) { *frames = g_frames[n % 8], *resets = g_resets[n % 8]; }
void seen(const Feature* f, const NVSDK_NGX_Parameter* p) { ++g_frames[f->id % 8], g_resets[f->id % 8] += value<int>(p, "DLSSNR.Reset") != 0; }
BOTH(D3D11, ID3D11Device)
BOTH(D3D12, ID3D12Device)
EXPORT(NVSDK_NGX_Result) NVSDK_NGX_D3D11_CreateFeature(ID3D11DeviceContext*, NVSDK_NGX_Feature f, NVSDK_NGX_Parameter* p, NVSDK_NGX_Handle** h) { return refuses("create-11") ? NVSDK_NGX_Result_FAIL_PlatformError : create(f, p, h); }
EXPORT(NVSDK_NGX_Result) NVSDK_NGX_D3D12_CreateFeature(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature f, NVSDK_NGX_Parameter* p, NVSDK_NGX_Handle** h) { return create(f, p, h); }
EXPORT(NVSDK_NGX_Result) NVSDK_NGX_D3D11_EvaluateFeature(ID3D11DeviceContext* c, const NVSDK_NGX_Handle* h, const NVSDK_NGX_Parameter* p, void*) {
  const auto* f = reinterpret_cast<const Feature*>(h);
  if (refuses("evaluate")) return NVSDK_NGX_Result_FAIL_PlatformError;
  if (!frame_ok(f, p, '1')) return NVSDK_NGX_Result_FAIL_InvalidParameter;
  auto *in = value<ID3D11Resource*>(p, "DLSSNR.Color"), *out = value<ID3D11Resource*>(p, "DLSSNR.Output");
  c->CopyResource(out, in);
  const D3D11_BOX quarter{0, 0, 0, f->width / 2, f->height / 2, 1};
  c->CopySubresourceRegion(out, 0, f->width / 2, f->height / 2, 0, in, 0, &quarter);
  return NVSDK_NGX_Result_Success;
}
EXPORT(NVSDK_NGX_Result) NVSDK_NGX_D3D12_EvaluateFeature(ID3D12GraphicsCommandList* c, const NVSDK_NGX_Handle* h, const NVSDK_NGX_Parameter* p, void*) {
  const auto* f = reinterpret_cast<const Feature*>(h);
  if (refuses("evaluate")) return NVSDK_NGX_Result_FAIL_PlatformError;
  if (!frame_ok(f, p, '2')) return NVSDK_NGX_Result_FAIL_InvalidParameter;
  seen(f, p);
  auto *in = value<ID3D12Resource*>(p, "DLSSNR.Color"), *out = value<ID3D12Resource*>(p, "DLSSNR.Output");
  const auto change = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER x{};
    x.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
    c->ResourceBarrier(1, &x);
  };
  change(in, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE), change(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
  c->CopyResource(out, in);
  // Between two copies into the same texture D3D12 orders nothing by itself.
  change(out, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS), change(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
  D3D12_TEXTURE_COPY_LOCATION to{}, from{};
  to.pResource = out, from.pResource = in;
  const D3D12_BOX quarter{0, 0, 0, f->width / 2, f->height / 2, 1};
  c->CopyTextureRegion(&to, f->width / 2, f->height / 2, 0, &from, &quarter);
  change(in, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE), change(out, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  return NVSDK_NGX_Result_Success;
}

#include "ports/bifrost_backend.h"

#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cwchar>
#include <mutex>

#include "core/log.h"
#include "ports/bifrost_present.h"

using Microsoft::WRL::ComPtr;

namespace bifrost {
namespace {
enum Preference { prefer_auto, prefer_dlss, prefer_fsr };
enum Quality { custom, native, quality, balanced, performance, ultra_performance };
std::atomic<unsigned> vendor{0};
std::atomic<int> ngx_sr{-1}, ngx_fg{-1};
std::atomic<int> sr_pref{prefer_auto}, fg_pref{prefer_auto}, quality_mode{custom};
std::atomic<float> sharpness{0.5f};
std::atomic<bool> options_read{false};
std::mutex log_lock;

Preference preference(const std::wstring& v) {
  if (v == L"dlss") return prefer_dlss;
  if (v == L"fsr") return prefer_fsr;
  return prefer_auto;
}
Quality quality_of(const std::wstring& v) {
  if (v == L"native") return native;
  if (v == L"quality") return quality;
  if (v == L"balanced") return balanced;
  if (v == L"performance") return performance;
  if (v == L"ultra_performance") return ultra_performance;
  return custom;
}
// Before the presenting thread first reads the options (DllMain: scale_preinit), straight from the ini.
void ensure_options() {
  if (!options_read.load(std::memory_order_acquire)) read_backend_options();
}

struct Choice {
  Backend backend;
  const char* why;
};
// Upscaler: auto -> DLSS on an NVIDIA adapter whose NGX is available, else FSR.
Choice resolve_sr() {
  ensure_options();
  const unsigned v = vendor.load();
  const bool nvidia = v == 0x10de;
  switch (sr_pref.load()) {
    case prefer_fsr:
      return {Backend::fsr, "[upscaler] backend=fsr"};
    case prefer_dlss:
      if (v && !nvidia) return {Backend::none, "DLSS needs an NVIDIA GPU; the game's TAA"};
      if (!v) return {Backend::dlss, "adapter not known yet"};
      return {Backend::dlss, ngx_sr.load() == 0 ? "NGX unavailable: the game's TAA" : "NVIDIA adapter"};
    default:
      if (!v) return {Backend::dlss, "adapter not known yet"};
      if (!nvidia) return {Backend::fsr, "not an NVIDIA adapter"};
      if (ngx_sr.load() == 0) return {Backend::fsr, "NGX unavailable on this NVIDIA adapter"};
      return {Backend::dlss, "NVIDIA adapter"};
  }
}
Choice resolve_fg() {
  ensure_options();
  const unsigned v = vendor.load();
  const bool nvidia = v == 0x10de;
  switch (fg_pref.load()) {
    case prefer_fsr:
      return {Backend::fsr, "[fg] backend=fsr"};
    case prefer_dlss:
      if (v && !nvidia) return {Backend::none, "DLSS Frame Generation needs an NVIDIA GPU; frames present normally"};
      if (ngx_fg.load() == 0) return {Backend::none, "DLSS Frame Generation unavailable; frames present normally"};
      return {Backend::dlss, "NVIDIA adapter"};
    default:
      if (v && !nvidia) return {Backend::fsr, "not an NVIDIA adapter"};
      if (ngx_fg.load() == 0) return {Backend::fsr, "DLSS Frame Generation unavailable on this NVIDIA adapter"};
      return {Backend::dlss, "NVIDIA adapter"};
  }
}
const wchar_t* pref_text(int p) { return p == prefer_dlss ? L"dlss" : p == prefer_fsr ? L"fsr" : L"auto"; }
}  // namespace

const char* backend_name(Backend b) {
  switch (b) {
    case Backend::dlss: return "dlss";
    case Backend::fsr: return "fsr";
    default: return "none";
  }
}

void observe_adapter(ID3D12Device* device) {
  if (!device || vendor.load()) return;
  const LUID luid = device->GetAdapterLuid();
  const auto dll = LoadLibraryW(L"dxgi.dll");
  auto make = dll ? reinterpret_cast<decltype(&CreateDXGIFactory1)>(GetProcAddress(dll, "CreateDXGIFactory1")) : nullptr;
  ComPtr<IDXGIFactory4> factory;
  ComPtr<IDXGIAdapter1> adapter;
  DXGI_ADAPTER_DESC1 desc{};
  if (!make || FAILED(make(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter))) ||
      FAILED(adapter->GetDesc1(&desc))) {
    ACO_LOG("Bifrost: the D3D12 adapter's vendor is unknown (DXGI by LUID failed); backends resolve as on NVIDIA");
    return;
  }
  vendor.store(desc.VendorId);
  ACO_LOG("Bifrost: adapter %ls vendor=%04x device=%04x", desc.Description, desc.VendorId, desc.DeviceId);
  if (desc.VendorId != 0x10de)
    ACO_LOG("Bifrost: presenting adapter vendor=%04x is not NVIDIA: NGX is not loaded (DLSS and DLSS Frame "
            "Generation off; [upscaler] and [fg] backend=auto use FSR 3.1); Bifrost uses no NVAPI or Reflex",
            desc.VendorId);
}
unsigned adapter_vendor() { return vendor.load(); }

void set_ngx_state(int sr, int fg) {
  ngx_sr.store(sr);
  ngx_fg.store(fg);
}
int ngx_sr_state() { return ngx_sr.load(); }
int ngx_fg_state() { return ngx_fg.load(); }

void read_backend_options() {
  const int up = preference(option_text(L"upscaler", L"backend", L"auto"));
  const int fg = preference(option_text(L"fg", L"backend", L"auto"));
  const int q = quality_of(option_text(L"upscaler", L"quality", L"custom"));
  float s = wcstof(option_text(L"upscaler", L"fsr_sharpness", L"0.5").c_str(), nullptr);
  if (!(s >= 0.0f)) s = 0.0f;
  s = std::min(s, 1.0f);
  const bool first = !options_read.exchange(true, std::memory_order_acq_rel);
  const int old_up = sr_pref.exchange(up), old_fg = fg_pref.exchange(fg), old_q = quality_mode.exchange(q);
  const float old_s = sharpness.exchange(s);
  if (!first && (old_up != up || old_fg != fg || old_q != q || old_s != s))
    ACO_LOG("Bifrost: options: upscaler backend=%ls quality=%d fsr_sharpness=%.2f, fg backend=%ls", pref_text(up), q, s,
            pref_text(fg));
}

Backend upscaler_backend() {
  static Backend logged = Backend(-1);
  const auto c = resolve_sr();
  if (c.backend != logged) {
    std::lock_guard guard(log_lock);
    if (c.backend != logged) {
      logged = c.backend;
      ACO_LOG("Bifrost: upscaler: backend=%ls -> %s (%s)", pref_text(sr_pref.load()), backend_name(c.backend), c.why);
    }
  }
  return c.backend;
}
Backend fg_backend() {
  static Backend logged = Backend(-1);
  const auto c = resolve_fg();
  if (c.backend != logged) {
    std::lock_guard guard(log_lock);
    if (c.backend != logged) {
      logged = c.backend;
      ACO_LOG("Bifrost: frame generation: backend=%ls -> %s (%s)", pref_text(fg_pref.load()), backend_name(c.backend),
              c.why);
    }
  }
  return c.backend;
}
float fsr_sharpness() {
  ensure_options();
  return sharpness.load();
}
float quality_scale() {
  ensure_options();
  const bool fsr = resolve_sr().backend == Backend::fsr;
  switch (quality_mode.load()) {
    case native: return 1.0f;
    case quality: return fsr ? 1.0f / 1.5f : 0.667f;
    case balanced: return fsr ? 1.0f / 1.7f : 0.58f;
    case performance: return 0.5f;
    case ultra_performance: return fsr ? 1.0f / 3.0f : 0.333f;
    default: return 0.0f;
  }
}
}  // namespace bifrost

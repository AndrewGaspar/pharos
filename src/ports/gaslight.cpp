// Gaslight: the Assassin's Creed Syndicate port (ACS.exe, AnvilNext 2.0, Direct3D 11).
//
// A d3d11.dll proxy, like Aegis: loaded from the game folder (WINEDLLOVERRIDES=d3d11=n,b), it
// forwards to the system d3d11 (DXVK under Proton) and hooks the game's device, its contexts, the
// DXGI factory and the swapchain. It logs (gaslight.log), reads gaslight.ini (the Quiver options
// surface "gaslight"), runs DLSS Super Resolution (ports/gaslight_sr) and, in the Quiver lab,
// records frames for the rendering research in docs/GASLIGHT.md (ports/gaslight_trace, whose
// device and context hooks SR shares).
#include <d3d11.h>
#include <dxgi1_2.h>

#include <atomic>
#include <cstdio>
#include <string>
#include <utility>

#include "core/d3d11_forward.h"
#include "core/hook.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/vtidx.h"
#include "ports/common.h"
#include "ports/gaslight_config.h"
#include "ports/gaslight_sr.h"
#include "ports/gaslight_trace.h"

using namespace aco;
using namespace aco::vt;

namespace {

std::atomic<bool> g_traced{false};
std::atomic<uint64_t> g_presents{0};

void describe_swapchain(IDXGISwapChain* sc, const char* why) {
  DXGI_SWAP_CHAIN_DESC d{};
  if (FAILED(sc->GetDesc(&d))) return;
  RECT r{};
  GetClientRect(d.OutputWindow, &r);
  ACO_LOG("swapchain %p %s: %ux%u fmt=%d buffers=%u swap=%d windowed=%d; window client %ldx%ld",
          static_cast<void*>(sc), why, d.BufferDesc.Width, d.BufferDesc.Height, d.BufferDesc.Format, d.BufferCount,
          d.SwapEffect, d.Windowed, r.right - r.left, r.bottom - r.top);
}

HRESULT STDMETHODCALLTYPE hk_Present(IDXGISwapChain* sc, UINT sync, UINT flags) {
  uint64_t n = g_presents.fetch_add(1) + 1;
  if (n == 1) describe_swapchain(sc, "first present");
  if (n % 64 == 0) gaslight::reload_config();
  gaslight::sr::before_present(sc);
  if (g_traced.load(std::memory_order_relaxed)) gaslight::trace::on_present();
  lab_on_present();
  return orig<decltype(hk_Present)>(sc, SwapChain_Present)(sc, sync, flags);
}

// The game's caller in ACS.exe (an RVA), for the log.
unsigned long long game_caller(void* ret) {
  auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  auto a = reinterpret_cast<uintptr_t>(ret);
  return a >= base ? (unsigned long long)(a - base) : 0;
}

// Called from ACS.exe itself (not DXVK, whose swapchain calls the output's methods too).
bool from_game(void* ret) {
  static const auto [lo, hi] = [] {
    auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    return std::pair<uintptr_t, uintptr_t>{base, base + nt->OptionalHeader.SizeOfImage};
  }();
  auto a = reinterpret_cast<uintptr_t>(ret);
  return a >= lo && a < hi;
}

HRESULT STDMETHODCALLTYPE hk_ResizeBuffers(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags) {
  HRESULT hr = E_FAIL;
  if (!gaslight::sr::resize_buffers(sc, count, w, h, fmt, flags, &hr))
    hr = orig<decltype(hk_ResizeBuffers)>(sc, SwapChain_ResizeBuffers)(sc, count, w, h, fmt, flags);
  if (SUCCEEDED(hr)) describe_swapchain(sc, "resized");
  return hr;
}

std::atomic<int> g_desc_logs{0};
HRESULT STDMETHODCALLTYPE hk_GetDesc(IDXGISwapChain* sc, DXGI_SWAP_CHAIN_DESC* d) {
  HRESULT hr = orig<decltype(hk_GetDesc)>(sc, SwapChain_GetDesc)(sc, d);
  if (SUCCEEDED(hr) && d) {
    UINT w = d->BufferDesc.Width, h = d->BufferDesc.Height;
    gaslight::sr::adjust_desc(sc, &d->BufferDesc.Width, &d->BufferDesc.Height);
    if (g_desc_logs.fetch_add(1) < 8)
      ACO_LOG("swapchain GetDesc %ux%u -> %ux%u for the game (caller 0x%llx)", w, h, d->BufferDesc.Width,
              d->BufferDesc.Height, game_caller(__builtin_return_address(0)));
  }
  return hr;
}

HRESULT STDMETHODCALLTYPE hk_GetDesc1(IDXGISwapChain1* sc, DXGI_SWAP_CHAIN_DESC1* d) {
  HRESULT hr = orig<decltype(hk_GetDesc1)>(sc, SwapChain1_GetDesc1)(sc, d);
  if (SUCCEEDED(hr) && d) gaslight::sr::adjust_desc(sc, &d->Width, &d->Height);
  return hr;
}

HRESULT STDMETHODCALLTYPE hk_GetBuffer(IDXGISwapChain* sc, UINT index, REFIID riid, void** out) {
  if (gaslight::sr::get_buffer(sc, index, riid, out)) return S_OK;
  return orig<decltype(hk_GetBuffer)>(sc, SwapChain_GetBuffer)(sc, index, riid, out);
}

HRESULT STDMETHODCALLTYPE hk_SetFullscreenState(IDXGISwapChain* sc, BOOL fs, IDXGIOutput* o) {
  HRESULT hr = orig<decltype(hk_SetFullscreenState)>(sc, SwapChain_SetFullscreenState)(sc, fs, o);
  ACO_LOG("swapchain SetFullscreenState(%d) -> 0x%08lx (caller 0x%llx)", fs, hr, game_caller(__builtin_return_address(0)));
  return hr;
}

HRESULT STDMETHODCALLTYPE hk_ResizeTarget(IDXGISwapChain* sc, const DXGI_MODE_DESC* want) {
  DXGI_MODE_DESC real{};
  const DXGI_MODE_DESC* m = want;
  if (want) {
    real = *want;
    if (gaslight::sr::real_mode(&real.Width, &real.Height)) m = &real;
  }
  HRESULT hr = orig<decltype(hk_ResizeTarget)>(sc, SwapChain_ResizeTarget)(sc, m);
  ACO_LOG("swapchain ResizeTarget(%ux%u @%u/%u fmt %d) -> 0x%08lx (caller 0x%llx)", m ? m->Width : 0, m ? m->Height : 0,
          m ? m->RefreshRate.Numerator : 0, m ? m->RefreshRate.Denominator : 0, m ? int(m->Format) : 0, hr,
          game_caller(__builtin_return_address(0)));
  return hr;
}

// Display modes (gaslight::sr::show_mode): the game picks its resolution from these.
std::atomic<int> g_mode_logs{0};
template <class Mode>
void show_modes(const char* what, Mode* modes, UINT* n, HRESULT hr, bool game) {
  if (FAILED(hr) || !n || !game) return;
  if (modes)
    for (UINT i = 0; i < *n; ++i) gaslight::sr::show_mode(&modes[i].Width, &modes[i].Height);
  if (g_mode_logs.fetch_add(1) < 12)
    ACO_LOG("output %s: %u modes%s%s (caller 0x%llx)", what, *n, modes ? "" : " (count)",
            modes && gaslight::sr::scaling_modes() ? ", shown scaled" : "", game_caller(__builtin_return_address(0)));
}

HRESULT STDMETHODCALLTYPE hk_GetDisplayModeList(IDXGIOutput* o, DXGI_FORMAT f, UINT flags, UINT* n, DXGI_MODE_DESC* d) {
  HRESULT hr = orig<decltype(hk_GetDisplayModeList)>(o, Output_GetDisplayModeList)(o, f, flags, n, d);
  show_modes("GetDisplayModeList", d, n, hr, from_game(__builtin_return_address(0)));
  return hr;
}

HRESULT STDMETHODCALLTYPE hk_GetDisplayModeList1(IDXGIOutput1* o, DXGI_FORMAT f, UINT flags, UINT* n, DXGI_MODE_DESC1* d) {
  HRESULT hr = orig<decltype(hk_GetDisplayModeList1)>(o, Output1_GetDisplayModeList1)(o, f, flags, n, d);
  show_modes("GetDisplayModeList1", d, n, hr, from_game(__builtin_return_address(0)));
  return hr;
}

template <class Mode, class Fn>
HRESULT closest_mode(const char* what, Fn fn, const Mode* want, Mode* out, bool game) {
  if (!game) return fn(want, out);
  Mode real{};
  if (want) {
    real = *want;
    gaslight::sr::real_mode(&real.Width, &real.Height);
  }
  HRESULT hr = fn(want ? &real : nullptr, out);
  if (SUCCEEDED(hr) && out) {
    UINT w = out->Width, h = out->Height;
    gaslight::sr::show_mode(&out->Width, &out->Height);
    if (g_mode_logs.fetch_add(1) < 12)
      ACO_LOG("output %s(%ux%u) -> %ux%u, shown %ux%u", what, want ? want->Width : 0, want ? want->Height : 0, w, h,
              out->Width, out->Height);
  }
  return hr;
}

HRESULT STDMETHODCALLTYPE hk_FindClosestMatchingMode(IDXGIOutput* o, const DXGI_MODE_DESC* want, DXGI_MODE_DESC* out,
                                                     IUnknown* dev) {
  auto fn = orig<decltype(hk_FindClosestMatchingMode)>(o, Output_FindClosestMatchingMode);
  return closest_mode("FindClosestMatchingMode", [&](const DXGI_MODE_DESC* w, DXGI_MODE_DESC* r) { return fn(o, w, r, dev); },
                      want, out, from_game(__builtin_return_address(0)));
}

HRESULT STDMETHODCALLTYPE hk_FindClosestMatchingMode1(IDXGIOutput1* o, const DXGI_MODE_DESC1* want, DXGI_MODE_DESC1* out,
                                                      IUnknown* dev) {
  auto fn = orig<decltype(hk_FindClosestMatchingMode1)>(o, Output1_FindClosestMatchingMode1);
  return closest_mode("FindClosestMatchingMode1",
                      [&](const DXGI_MODE_DESC1* w, DXGI_MODE_DESC1* r) { return fn(o, w, r, dev); }, want, out,
                      from_game(__builtin_return_address(0)));
}

HRESULT STDMETHODCALLTYPE hk_OutputGetDesc(IDXGIOutput* o, DXGI_OUTPUT_DESC* d) {
  HRESULT hr = orig<decltype(hk_OutputGetDesc)>(o, Output_GetDesc)(o, d);
  if (SUCCEEDED(hr) && d && g_mode_logs.fetch_add(1) < 12) {
    const RECT& r = d->DesktopCoordinates;
    ACO_LOG("output GetDesc: desktop %ldx%ld (caller 0x%llx)", r.right - r.left, r.bottom - r.top,
            game_caller(__builtin_return_address(0)));
  }
  return hr;
}

void install_output_hooks(IDXGIAdapter* adapter) {
  IDXGIOutput* o = nullptr;
  if (FAILED(adapter->EnumOutputs(0, &o)) || !o) {
    ACO_LOG("no output on the adapter: display modes are not scaled");
    return;
  }
  hook_vtable(o, Output_GetDesc, reinterpret_cast<void*>(hk_OutputGetDesc));
  hook_vtable(o, Output_GetDisplayModeList, reinterpret_cast<void*>(hk_GetDisplayModeList));
  hook_vtable(o, Output_FindClosestMatchingMode, reinterpret_cast<void*>(hk_FindClosestMatchingMode));
  IDXGIOutput1* o1 = nullptr;
  if (SUCCEEDED(o->QueryInterface(__uuidof(IDXGIOutput1), reinterpret_cast<void**>(&o1)))) {
    hook_vtable(o1, Output1_GetDisplayModeList1, reinterpret_cast<void*>(hk_GetDisplayModeList1));
    hook_vtable(o1, Output1_FindClosestMatchingMode1, reinterpret_cast<void*>(hk_FindClosestMatchingMode1));
    o1->Release();
  }
  o->Release();
}

void install_swapchain(IDXGISwapChain* sc) {
  describe_swapchain(sc, "created");
  hook_vtable(sc, SwapChain_Present, reinterpret_cast<void*>(hk_Present));
  hook_vtable(sc, SwapChain_ResizeBuffers, reinterpret_cast<void*>(hk_ResizeBuffers));
  hook_vtable(sc, SwapChain_GetDesc, reinterpret_cast<void*>(hk_GetDesc));
  hook_vtable(sc, SwapChain_GetBuffer, reinterpret_cast<void*>(hk_GetBuffer));
  hook_vtable(sc, SwapChain_SetFullscreenState, reinterpret_cast<void*>(hk_SetFullscreenState));
  hook_vtable(sc, SwapChain_ResizeTarget, reinterpret_cast<void*>(hk_ResizeTarget));
  IDXGISwapChain1* sc1 = nullptr;
  if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain1), reinterpret_cast<void**>(&sc1)))) {
    hook_vtable(sc1, SwapChain1_GetDesc1, reinterpret_cast<void*>(hk_GetDesc1));
    sc1->Release();
  }
  gaslight::sr::swapchain_created(sc);
}

HRESULT STDMETHODCALLTYPE hk_CreateSwapChain(IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* desc,
                                             IDXGISwapChain** out) {
  HRESULT hr = orig<decltype(hk_CreateSwapChain)>(f, Factory_CreateSwapChain)(f, dev, desc, out);
  if (SUCCEEDED(hr) && out && *out) install_swapchain(*out);
  return hr;
}

HRESULT STDMETHODCALLTYPE hk_CreateSwapChainForHwnd(IDXGIFactory2* f, IUnknown* dev, HWND hwnd,
                                                    const DXGI_SWAP_CHAIN_DESC1* desc,
                                                    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs, IDXGIOutput* o,
                                                    IDXGISwapChain1** out) {
  HRESULT hr = orig<decltype(hk_CreateSwapChainForHwnd)>(f, Factory2_CreateSwapChainForHwnd)(f, dev, hwnd, desc, fs, o, out);
  if (SUCCEEDED(hr) && out && *out) install_swapchain(*out);
  return hr;
}

void install_factory_hooks(ID3D11Device* dev) {
  IDXGIDevice* dxgi = nullptr;
  IDXGIAdapter* adapter = nullptr;
  IDXGIFactory* factory = nullptr;
  if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi))) &&
      SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
      SUCCEEDED(adapter->GetParent(__uuidof(IDXGIFactory), reinterpret_cast<void**>(&factory)))) {
    hook_vtable(factory, Factory_CreateSwapChain, reinterpret_cast<void*>(hk_CreateSwapChain));
    IDXGIFactory2* f2 = nullptr;
    if (SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&f2)))) {
      hook_vtable(f2, Factory2_CreateSwapChainForHwnd, reinterpret_cast<void*>(hk_CreateSwapChainForHwnd));
      f2->Release();
    }
    install_output_hooks(adapter);
    DXGI_ADAPTER_DESC ad{};
    if (SUCCEEDED(adapter->GetDesc(&ad)))
      ACO_LOG("adapter: %ls vendor=%04x device=%04x", ad.Description, ad.VendorId, ad.DeviceId);
  } else {
    ACO_LOG("failed to reach the DXGI factory from the device");
  }
  if (factory) factory->Release();
  if (adapter) adapter->Release();
  if (dxgi) dxgi->Release();
}

void register_lab_verbs() {
  lab_verb("capture", [](const std::vector<std::string>& args, bool& ok) {
    if (!g_traced) return lab_error(ok, "the frame recorder is off ([trace] enabled)");
    int frames = args.empty() ? 2 : atoi(args[0].c_str());
    bool all = args.size() > 1 && args[1] == "all";
    return json_str(gaslight::trace::arm(frames, all));
  });
  lab_verb("cfg", [](const std::vector<std::string>&, bool&) { return gaslight::config_json(); });
  lab_verb("sr", [](const std::vector<std::string>&, bool&) { return gaslight::sr::status_json(); });
}

}  // namespace

namespace aco {
HMODULE d3d11_system_module() {
  static HMODULE mod = port::system_library(L"d3d11.dll");
  return mod;
}

void d3d11_device_created(ID3D11Device* dev, const char* via) {
  if (!port::active()) return;
  static std::atomic<int> devices{0};
  int n = ++devices;
  if (n == 1) {
    log_init(L"gaslight.log");
    ACO_LOG("Gaslight %s for Assassin's Creed Syndicate", GASLIGHT_VERSION);
    lab_init();
    gaslight::reload_config();
    register_lab_verbs();
  }
  ACO_LOG("device %d: %s, feature level 0x%x", n, via, dev->GetFeatureLevel());
  install_factory_hooks(dev);
  // The recorder's device and context hooks are SR's too; recording itself needs [trace].
  if (n == 1) {
    g_traced = gaslight::config().trace;
    gaslight::trace::install(dev);
    gaslight::sr::install(dev);
  }
}

void d3d11_swapchain_created(IDXGISwapChain* sc) {
  if (port::active()) install_swapchain(sc);
}
}  // namespace aco

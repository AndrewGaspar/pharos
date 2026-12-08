// Gaslight: the Assassin's Creed Syndicate port (ACS.exe, AnvilNext 2.0, Direct3D 11).
//
// A d3d11.dll proxy, like Aegis: loaded from the game folder (WINEDLLOVERRIDES=d3d11=n,b), it
// forwards to the system d3d11 (DXVK under Proton) and hooks the game's device, its contexts, the
// DXGI factory and the swapchain. Phase 1 logs (gaslight.log), reads gaslight.ini (the Quiver
// options surface "gaslight") and, in the Quiver lab, records frames for the rendering research
// in docs/GASLIGHT.md (ports/gaslight_trace).
#include <d3d11.h>
#include <dxgi1_2.h>

#include <atomic>
#include <cstdio>
#include <string>

#include "core/d3d11_forward.h"
#include "core/hook.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/vtidx.h"
#include "ports/common.h"
#include "ports/gaslight_config.h"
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
  if (g_traced.load(std::memory_order_relaxed)) gaslight::trace::on_present();
  lab_on_present();
  return orig<decltype(hk_Present)>(sc, SwapChain_Present)(sc, sync, flags);
}

HRESULT STDMETHODCALLTYPE hk_ResizeBuffers(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags) {
  HRESULT hr = orig<decltype(hk_ResizeBuffers)>(sc, SwapChain_ResizeBuffers)(sc, count, w, h, fmt, flags);
  if (SUCCEEDED(hr)) describe_swapchain(sc, "resized");
  return hr;
}

void install_swapchain(IDXGISwapChain* sc) {
  describe_swapchain(sc, "created");
  hook_vtable(sc, SwapChain_Present, reinterpret_cast<void*>(hk_Present));
  hook_vtable(sc, SwapChain_ResizeBuffers, reinterpret_cast<void*>(hk_ResizeBuffers));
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
  if (gaslight::config().trace) {
    g_traced = true;
    gaslight::trace::install(dev);
  }
}

void d3d11_swapchain_created(IDXGISwapChain* sc) {
  if (port::active()) install_swapchain(sc);
}
}  // namespace aco

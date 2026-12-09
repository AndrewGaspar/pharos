#include "ports/anvil11_fg.h"

#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>

#include "core/config.h"
#include "core/hook.h"
#include "core/log.h"
#include "core/vtidx.h"
#include "dlss/upscaler.h"
#include "fg/color.h"
#include "ports/anvil11_config.h"
#include "ports/anvil11_sr.h"

namespace anvil11::fg {
namespace {
using Microsoft::WRL::ComPtr;

std::atomic<bool> g_capture{false};
std::atomic<bool> g_resized{false};
ComPtr<ID3D11Device> g_device;
IDXGISwapChain* g_chain = nullptr;  // the last chain passed to FG, identity only

bool nvidia_device(ID3D11Device* device) {
  ComPtr<IDXGIDevice> dxgi;
  ComPtr<IDXGIAdapter> adapter;
  DXGI_ADAPTER_DESC desc{};
  return SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) && SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
         SUCCEEDED(adapter->GetDesc(&desc)) && desc.VendorId == 0x10de;
}

bool eligible_chain(IDXGISwapChain* sc) {
  using GetDesc = HRESULT STDMETHODCALLTYPE(IDXGISwapChain*, DXGI_SWAP_CHAIN_DESC*);
  DXGI_SWAP_CHAIN_DESC desc{};
  return SUCCEEDED(aco::orig<GetDesc>(sc, aco::vt::SwapChain_GetDesc)(sc, &desc)) &&
         desc.BufferDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM && desc.SampleDesc.Count == 1 &&
         (desc.SwapEffect == DXGI_SWAP_EFFECT_DISCARD || desc.SwapEffect == DXGI_SWAP_EFFECT_SEQUENTIAL) &&
         aco::fg_color::space(sc, desc.BufferDesc.Format) == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
}
}  // namespace

const aco::Config& settings() {
  // Read by the FG initialisation thread too. Both variants are immutable after construction.
  static const aco::Config on = [] {
    aco::Config c;
    c.fg_mode = "d3d12";
    c.fg_present_thread = 0;
    c.fg_count = 2;
    c.fg_toggle_key = "none";
    c.fg_camera_unjitter = false;
    c.fg_auto_cap = false;
    return c;
  }();
  static const aco::Config off = [] {
    auto c = on;
    c.fg_mode = "off";
    c.fg_enabled = false;
    return c;
  }();
  return g_capture.load(std::memory_order_relaxed) ? on : off;
}

bool capture_enabled() { return g_capture.load(std::memory_order_relaxed); }

void watch(IDXGISwapChain* sc) { aco::fg_color::watch(sc); }
void resize() { g_resized = true; }

bool present(IDXGISwapChain* sc, UINT sync, UINT flags, aco::PFN_RealPresent real, HRESULT* hr, uint64_t frames) {
  if (!config().fg_enabled || sr::stereo_active()) {
    if (g_capture.exchange(false)) aco::fg12_break_history();
    return false;
  }
  if ((flags & (DXGI_PRESENT_TEST | DXGI_PRESENT_DO_NOT_WAIT | DXGI_PRESENT_RESTART)) != 0 ||
      !eligible_chain(sc)) {
    if (g_capture.exchange(false)) aco::fg12_break_history();
    return false;
  }
  if (g_chain != sc) {
    ComPtr<ID3D11Device> device;
    if (FAILED(sc->GetDevice(IID_PPV_ARGS(&device))) ||
        (g_device ? g_device != device : !nvidia_device(device.Get()))) {
      if (g_capture.exchange(false)) aco::fg12_break_history();
      return false;  // this process's FG12 backend belongs to its original NVIDIA device
    }
    g_chain = sc;
    g_device = device;
    aco::fg12_break_history();
    ACO_LOG("fg: attached to the SDR game swapchain, 2x inline");
  }
  if (g_resized.exchange(false)) aco::fg12_break_history();
  g_capture = true;

  aco::FgInputs in{};
  const bool have_inputs = sr::fg_inputs(sc, &in);
  const bool handled = aco::fg12_present(sc, sync, flags, real, hr, frames, &in);
  if (have_inputs) {
    in.mv->Release();
    in.depth->Release();
    in.hudless->Release();
  }
  return handled;
}

}  // namespace anvil11::fg

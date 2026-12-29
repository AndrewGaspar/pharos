#include "ports/anvil11_fg.h"

#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>

#include "core/config.h"
#include "core/function_key.h"
#include "core/hook.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/quiver.h"
#include "core/quiver_mod.h"
#include "core/vtidx.h"
#include "core/waits.h"
#include "dlss/upscaler.h"
#include "fg/color.h"
#include "fg/fg_d3d12.h"
#include "fg/startup_watch.h"
#include "ports/anvil11_config.h"
#include "ports/anvil11_hdr_runtime.h"
#include "ports/anvil11_sr.h"
#ifdef ANVIL11_STEREO_REPLAY
#include "ports/anvil11_stereo.h"
#endif

namespace anvil11::fg {
namespace {
using Microsoft::WRL::ComPtr;

std::atomic<bool> g_capture{false};
std::atomic<bool> g_resized{false};
ComPtr<ID3D11Device> g_device;
uint64_t g_hdr_generation = 0;
hdr::HudPath g_hdr_hud = hdr::HudPath::none;
IDXGISwapChain* g_chain = nullptr;  // the last chain passed to FG, identity only

struct Toggle {
  bool enabled = false, ini_on = false, down = false;
  void update(const anvil11::Config& cfg) {
    if (ini_on != cfg.fg_enabled) {
      ini_on = cfg.fg_enabled;
      enabled = ini_on;
    }
    const int key = aco::function_key(std::string_view(cfg.fg_toggle_key));
    const bool pressed = key && (GetAsyncKeyState(key) & 0x8000);
    if (pressed && !down) {
      enabled = !enabled;
      ACO_LOG("fg: %s toggled Frame Generation %s", cfg.fg_toggle_key.c_str(), enabled ? "on" : "off");
    }
    down = pressed;
  }
} g_toggle;

aco::Config& backend_settings() {
  // Inline evaluation reads this on the render thread. The NGX init thread sees the same
  // immutable initialisation defaults in its own copy, with the backend choice as the port's ini
  // has it when frame generation starts ([fg] backend and [upscaler] fsr_fp16 apply at the next start).
  static thread_local aco::Config settings = [] {
    aco::Config c;
    c.fg_mode = "d3d12";
    c.fg_present_thread = 0;
    c.fg_toggle_key = "none";
    c.fg_camera_unjitter = false;
    c.fg_backend = config().fg_backend;
    c.fsr_fp16 = config().fsr_fp16;
    return c;
  }();
  return settings;
}

bool eligible_chain(IDXGISwapChain* sc) {
  using GetDesc = HRESULT STDMETHODCALLTYPE(IDXGISwapChain*, DXGI_SWAP_CHAIN_DESC*);
  DXGI_SWAP_CHAIN_DESC desc{};
  return SUCCEEDED(aco::orig<GetDesc>(sc, aco::vt::SwapChain_GetDesc)(sc, &desc)) &&
         (desc.BufferDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
          desc.BufferDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM) &&
         desc.SampleDesc.Count == 1 &&
         (desc.SwapEffect == DXGI_SWAP_EFFECT_DISCARD || desc.SwapEffect == DXGI_SWAP_EFFECT_SEQUENTIAL) &&
         aco::fg_color::space(sc, desc.BufferDesc.Format) == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
}

void release_inputs(const aco::FgInputs& in) {
  if (in.mv) in.mv->Release();
  if (in.depth) in.depth->Release();
  if (in.hudless) in.hudless->Release();
}
}  // namespace

const aco::Config& settings() {
  return backend_settings();
}

std::atomic<bool> g_lab_start{false};
void lab_start() { g_lab_start = true; }
// Start NVIDIA's libraries while the logos run, once the upscaler's own start is over. The first complete
// scene is too late: Syndicate creates two devices as it leaves the title, and with a cold shader cache
// they would wait up to 8 s for the start (fg/device_gate.h). FSR has nothing to wait for.
bool start_early(uint64_t frames) {
  static bool done = false;
  if (done || frames < 300 || !dlss_g() || sr::ngx_starting()) return false;
  done = true;
  // Lab: [fg] hold_start=1 leaves it to the fg-start verb, to put the two side by side.
  return !(aco::lab_active() && ini_read(L"fg", L"hold_start", "0") == "1");
}
int bootstrap_delay_ms() { return config().fg_bootstrap_delay_ms; }

bool capture_enabled() {
  return g_capture.load(std::memory_order_relaxed);
}

bool switched_on() { return g_toggle.enabled && !aco::fg12_bootstrap_failed(); }
bool dlss_g() {
  const auto& backend = config().fg_backend;
  // Before the game's device exists the adapter is unknown: go by the upscaler's choice, which the
  // desktop HDR carrier needs to be DLSS anyway.
  if (backend == "fsr") return false;
  return sr::selected_adapter_vendor() ? sr::nvapi_adapter() : sr::upscaler_dlss();
}

void watch(IDXGISwapChain* sc) { aco::fg_color::watch(sc); }
void resize() { g_resized = true; }

// "Frame Generation start" on the options page.
void show_start() {
  const char* text = !g_toggle.enabled                ? "off"
                     : aco::fg12_bootstrap_failed()   ? "not available: see the mod's log"
                     : aco::startup_overdue()         ? "didn't start: restart the game"
                     : aco::fg12_bootstrapping()      ? "starting"
                     : aco::fg12_started()            ? "ready"
                                                      : "not started yet";
  static const char* shown = nullptr;
  if (shown == text) return;
  shown = text;
  quiver_readout(aco::quiver_sdk(), "fg.start", text);
}

bool present(IDXGISwapChain* sc, UINT sync, UINT flags, aco::PFN_RealPresent real, HRESULT* hr, uint64_t frames,
             bool stereo_image, bool hdr_chain) {
  const aco::waits::Scope timer(aco::waits::Site::generate);
  const auto& cfg = config();
  // The desktop HDR carrier hands over finished frames: the present thread shows them (hdr::prepare_present
  // chose this for the frame), and so do SDR frames with [fg] present_thread=1. Everything else presents its
  // generated frames inline: the game's thread then waits half its own frame (docs/FRAME_GENERATION.md).
  const bool threaded = (hdr_chain || sr::present_threaded()) && aco::fg12_proxy_on(sc);
  const auto decline = [] {
    if (g_capture.exchange(false) || g_hdr_generation) aco::fg12_break_history();
    g_hdr_generation = 0;
    return false;
  };
  g_toggle.update(cfg);
  show_start();
  // [fg] backend=dlss needs an NVIDIA adapter; auto and fsr run FSR 3.1 frame interpolation on any
  // vendor (fg_d3d12.cpp decides once, at its start: docs/FSR.md, "Gaslight and Lumiere").
  const bool dlss_only = cfg.fg_backend == "dlss";
  if (g_toggle.enabled && dlss_only && sr::selected_adapter_vendor() != 0x10de) {
    static std::atomic<bool> logged{false};
    if (sr::selected_adapter_vendor() && !logged.exchange(true))
      ACO_LOG("fg: adapter vendor %04x is not NVIDIA: DLSS Frame Generation off ([fg] backend=dlss)",
              sr::selected_adapter_vendor());
  }
  if (!g_toggle.enabled || (dlss_only && sr::selected_adapter_vendor() != 0x10de) || aco::fg12_bootstrap_failed()) {
    return decline();
  }
  // FSR frame generation here is SDR only (as in Pharos): an HDR chain presents normally.
  if (hdr_chain && !dlss_g()) {
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true))
      ACO_LOG("fg: FSR 3.1 frame generation runs on SDR swapchains only: the HDR chain presents normally");
    return decline();
  }
  if ((flags & (DXGI_PRESENT_TEST | DXGI_PRESENT_DO_NOT_WAIT | DXGI_PRESENT_RESTART)) != 0 ||
      (hdr_chain ? (!threaded && !cfg.fg_hudless) || stereo_image : !eligible_chain(sc))) {
    return decline();
  }
  if (hdr_chain && !threaded && hdr::desktop_requested()) return decline();  // starts with the next frame
  if (g_chain != sc) {
    ComPtr<ID3D11Device> device;
    if (FAILED(sc->GetDevice(IID_PPV_ARGS(&device))) || (g_device && g_device != device)) {
      return decline();  // this process's FG12 backend belongs to its original NVIDIA device
    }
    g_chain = sc;
    g_device = device;
    aco::fg12_break_history();
    ACO_LOG("fg: attached to the %s game swapchain %p on D3D11 device %p (%s)", hdr_chain ? "HDR" : "SDR",
            static_cast<void*>(sc), static_cast<void*>(device.Get()), threaded ? "present thread" : "inline");
  }
  if (g_lab_start.exchange(false) || start_early(frames)) aco::fg12_start(sc);
  if (g_resized.exchange(false)) aco::fg12_break_history();
  if (!hdr_chain && g_hdr_generation) aco::fg12_break_history();
  if (!hdr_chain) g_hdr_generation = 0;
  // HDR snapshots belong to the successful HDR SR evaluation. Keep the SDR capture hooks off.
  g_capture = !hdr_chain;
  auto& backend = backend_settings();
  const bool hudless = (hdr_chain && threaded) || cfg.fg_hudless;
  if (backend.fg_hudless != hudless || backend.fg_present_thread != int(threaded) ||
      backend.fg_count != cfg.fg_count ||
      backend.fg_count_min != cfg.fg_count_min || backend.fg_count_max != cfg.fg_count_max ||
      backend.fg_target_hz != float(cfg.fg_target_hz))
    aco::fg12_break_history();
  backend.fg_hudless = hudless;
  backend.fg_present_thread = threaded;
  backend.fg_count = cfg.fg_count;
  backend.fg_count_min = cfg.fg_count_min;
  backend.fg_count_max = cfg.fg_count_max;
  backend.fg_target_hz = float(cfg.fg_target_hz);
  backend.fg_backend = cfg.fg_backend;
  backend.fsr_fp16 = cfg.fsr_fp16;
  backend.fg_trace_presents = cfg.fg_trace_presents;
  backend.fg_trace_shots = cfg.fg_trace_shots;
  if (static unsigned seen = ~0u; aco::lab_active() && seen != config_generation()) {
    // Lab: show only the generated or only the rendered frames, to photograph one kind.
    seen = config_generation();
    backend.fg_show = ini_read(L"fg", L"show", "both");
  }
  backend.reflex_fps_limit = cfg.reflex.fps_limit;

  if (hdr_chain) {
    aco::FgInputs in{};
    aco::FgHdrOverlay overlay{};
    const auto hud = hdr::fg_inputs(sc, in, overlay);
    if (hud == hdr::HudPath::none) return decline();
    if (g_hdr_generation != overlay.generation || g_hdr_hud != hud) aco::fg12_break_history();
    g_hdr_hud = hud;
    g_hdr_generation = overlay.generation;
    sr::InternalScope internal;
    const bool handled = aco::fg12_present(sc, sync, flags, real, hr, frames, &in, threaded ? nullptr : &overlay);
    release_inputs(in);
    return handled;
  }

#ifdef ANVIL11_STEREO_REPLAY
  if (stereo_image) {
    aco::FgStereoInputs pair{};
    ComPtr<ID3D11Texture2D> left, right;
    bool wide = false, swapped = false;
    if (!stereo::fg_colors(sc, left.GetAddressOf(), right.GetAddressOf(), &wide, &swapped) || !sr::fg_stereo_inputs(sc, pair.eye)) {
      if (frames % 300 == 0) ACO_LOG("fg: the packed stereo frame lacks two matching FG snapshots");
      aco::fg12_break_history();
      return false;
    }
    pair.color[0] = left.Get();
    pair.color[1] = right.Get();
    pair.compose = stereo::compose_generated;
    // The present thread's sets hold whole eyes; a scene that fills only part of the screen goes inline.
    const bool whole = pair.eye[0].scene_region == aco::FgSceneRegion{} && pair.eye[1].scene_region == aco::FgSceneRegion{};
    if (threaded && whole) {
      sr::InternalScope internal;
      aco::FgPair queued{};
      queued.wanted = true;
      queued.matched = aco::fg12_stereo_matched(pair);
      queued.wide = wide;
      queued.swap = swapped;
      for (unsigned i = 0; i < 2; ++i) {
        queued.eye[i] = pair.eye[i];
        queued.color[i] = pair.color[i];
      }
      const bool handled = aco::fg12_present_pair(sc, sync, flags, real, hr, frames, queued);
      for (const auto& eye : pair.eye) release_inputs(eye);
      return handled;
    }
    if (threaded) {
      sr::InternalScope internal;
      aco::fg12_flush_proxy(sc);
      backend.fg_present_thread = 0;
    }
    ComPtr<ID3D11Texture2D> overlay[2];
    if (cfg.fg_recompose_hud && cfg.fg_hudless &&
        sr::fg_stereo_overlays(sc, pair.eye[0].frame, pair.eye[0].scene_region, overlay[0].GetAddressOf(),
                              overlay[1].GetAddressOf())) {
      pair.overlay[0] = overlay[0].Get();
      pair.overlay[1] = overlay[1].Get();
      pair.draw_overlay = sr::draw_fg_stereo_overlay;
    }
    const bool handled = aco::fg12_present_stereo(sc, sync, flags, real, hr, frames, pair);
    backend.fg_present_thread = threaded;
    for (const auto& eye : pair.eye) release_inputs(eye);
    return handled;
  }
#endif
  if (sr::stereo_active() || sr::native_fg_stereo()) {
    aco::fg12_break_history();
    return false;
  }
  aco::FgInputs in{};
  sr::fg_inputs(sc, &in);
  const bool handled = aco::fg12_present(sc, sync, flags, real, hr, frames, &in);
  release_inputs(in);
  return handled;
}

}  // namespace anvil11::fg

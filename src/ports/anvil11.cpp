// The Direct3D 11 AnvilNext ports: Gaslight (Assassin's Creed Syndicate, ACS.exe) and Lumiere
// (Assassin's Creed Unity, ACU.exe). Each port is this file, the shared recorder and config, and
// its own SR module (ports/gaslight_sr.cpp, ports/lumiere_sr.cpp) behind ports/anvil11_sr.h.
//
// A d3d11.dll proxy, like Aegis: loaded from the game folder (WINEDLLOVERRIDES=d3d11=n,b), it
// forwards to the system d3d11 (DXVK under Proton) and hooks the game's device, its contexts, the
// DXGI factory and the swapchain. It logs (<port>.log), reads <port>.ini (the Quiver options
// surface of the same name), runs DLSS Super Resolution and, in the Quiver lab, records frames for
// the rendering research in docs/GASLIGHT.md and docs/LUMIERE.md (ports/anvil11_trace, whose
// device and context hooks SR shares).
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <type_traits>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>
#include <utility>

#include "core/d3d11_forward.h"
#include "core/frame_metrics.h"
#include "core/hook.h"
#include "core/hyprland.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/quiver.h"
#include "core/vtidx.h"
#include "core/waits.h"
#include "fg/device_gate.h"
#include "ports/common.h"
#include "ports/anvil11_config.h"
#include "ports/anvil11_coordinates.h"
#include "ports/anvil11_fg.h"
#include "ports/anvil11_hdr_gaslight_modes.h"
#include "ports/anvil11_hdr_runtime.h"
#include "ports/anvil11_hdr_fg_capture.h"
#include "ports/anvil11_profile.h"
#include "ports/anvil11_sr.h"
#include "ports/anvil11_stereo_display.h"
#include "ports/anvil11_trace.h"
#include "reflex/reflex.h"
#ifdef ANVIL11_STEREO_REPLAY
#include "ports/anvil11_stereo.h"
#endif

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

// The game's caller in the game's executable (an RVA), for the log.
unsigned long long game_caller(void* ret) {
  auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  auto a = reinterpret_cast<uintptr_t>(ret);
  return a >= base ? (unsigned long long)(a - base) : 0;
}

extern std::atomic<int> g_desc_out_logs;

// ---- the game's window: what it is told, and nudges that make it pick its display mode again ----
std::atomic<HWND> g_hwnd{nullptr};
constexpr wchar_t kPreviousProc[] = L"Anvil11.PreviousWindowProcedure";
std::atomic<int> g_msg_logs{0};

const char* msg_name(UINT m) {
  switch (m) {
    case WM_SIZE: return "WM_SIZE";
    case WM_MOVE: return "WM_MOVE";
    case WM_DISPLAYCHANGE: return "WM_DISPLAYCHANGE";
    case WM_ACTIVATEAPP: return "WM_ACTIVATEAPP";
    case WM_ACTIVATE: return "WM_ACTIVATE";
    case WM_SETFOCUS: return "WM_SETFOCUS";
    case WM_KILLFOCUS: return "WM_KILLFOCUS";
    case WM_WINDOWPOSCHANGED: return "WM_WINDOWPOSCHANGED";
    case WM_SYSCOMMAND: return "WM_SYSCOMMAND";
    case WM_ENTERSIZEMOVE: return "WM_ENTERSIZEMOVE";
    case WM_EXITSIZEMOVE: return "WM_EXITSIZEMOVE";
    case WM_SHOWWINDOW: return "WM_SHOWWINDOW";
    case WM_SETTINGCHANGE: return "WM_SETTINGCHANGE";
    default: return nullptr;
  }
}

// Live render scale (anvil11::sr::apply_live_scale): a message of ours to the game's window, so the
// mode switch starts on the game's window thread, where the game itself handles display changes.
UINT g_msg_scale = 0;
void request_live_scale() {
  if (g_hwnd && g_msg_scale) PostMessageW(g_hwnd, g_msg_scale, 0, 0);
}

LRESULT CALLBACK hk_WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  const auto previous = reinterpret_cast<WNDPROC>(GetPropW(h, kPreviousProc));
  if (!previous) return DefWindowProcW(h, m, w, l);
  if (m == WM_NCDESTROY) {
    HWND expected = h;
    if (g_hwnd.compare_exchange_strong(expected, nullptr)) anvil11::coordinates::watch(nullptr);
    const LRESULT result = CallWindowProcW(previous, h, m, w, l);
    RemovePropW(h, kPreviousProc);
    return result;
  }
  if (h != g_hwnd.load()) return CallWindowProcW(previous, h, m, w, l);
  if (m == g_msg_scale && g_msg_scale) {
    anvil11::sr::apply_live_scale([h, previous] {
      // What the game does on WM_DISPLAYCHANGE: list the outputs' modes again (shown at the new scale).
      const int sw = GetSystemMetrics(SM_CXSCREEN), shh = GetSystemMetrics(SM_CYSCREEN);
      CallWindowProcW(previous, h, WM_DISPLAYCHANGE, 32, MAKELPARAM(sw, shh));
    });
    return 0;
  }
  if (const char* name = msg_name(m); name && lab_active() && g_msg_logs.fetch_add(1) < 400) {
    RECT r{};
    GetClientRect(h, &r);
    ACO_LOG("window: %s wParam=0x%llx lParam=0x%llx (client %ldx%ld)", name, (unsigned long long)w,
            (unsigned long long)l, r.right - r.left, r.bottom - r.top);
  }
  if (anvil11::profile().window_message) anvil11::profile().window_message(m, &l);
  anvil11::coordinates::window_message(h, m, &l);
  return CallWindowProcW(previous, h, m, w, l);
}

void watch_window(HWND h) {
  if (!h || g_hwnd.load() == h) return;
  const auto previous = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(h, GWLP_WNDPROC));
  if (!previous || previous == hk_WndProc || !SetPropW(h, kPreviousProc, reinterpret_cast<HANDLE>(previous))) return;
  if (!SetWindowLongPtrW(h, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(hk_WndProc))) {
    RemovePropW(h, kPreviousProc);
    return;
  }
  g_hwnd = h;
  anvil11::coordinates::watch(h);
  ACO_LOG("window %p: messages watched (previous procedure %p)", static_cast<void*>(h),
          reinterpret_cast<void*>(previous));
}

std::atomic<IDXGISwapChain*> g_sc{nullptr};  // the game's swapchain (identity)
std::mutex g_owner_mu;
HWND g_render_window = nullptr;  // g_owner_mu
Microsoft::WRL::ComPtr<ID3D11Device> g_render_device;
uint64_t g_render_chain_serial = 0;  // g_owner_mu
std::atomic<uint64_t> g_created_chains{0};
constexpr GUID kChainSerial{0xcd1848b9, 0x0fc0, 0x4d3e, {0x8b, 0x32, 0x67, 0xe1, 0xa5, 0x02, 0x66, 0x5d}};
constexpr GUID kExclusiveSize{0xe57935f1, 0x2266, 0x4fc2, {0xae, 0x67, 0x05, 0x6b, 0x09, 0xe9, 0x8c, 0xa2}};
std::atomic<bool> g_new_present_chain{false};
std::atomic<int> g_occlude{0};        // Presents left to answer DXGI_STATUS_OCCLUDED without presenting
std::atomic<int> g_windowed_lies{0};  // GetFullscreenState calls left to answer "windowed"
std::atomic<int> g_fs_calls{0};

HWND render_window(IDXGISwapChain* sc, DXGI_SWAP_CHAIN_DESC* description = nullptr) {
  using GetDesc = HRESULT STDMETHODCALLTYPE(IDXGISwapChain*, DXGI_SWAP_CHAIN_DESC*);
  DXGI_SWAP_CHAIN_DESC desc{};
  if (FAILED(orig<GetDesc>(sc, SwapChain_GetDesc)(sc, &desc)) || !(desc.BufferUsage & DXGI_USAGE_RENDER_TARGET_OUTPUT) ||
      !anvil11::stereo_display::game_window(desc.OutputWindow) ||
      (GetWindowLongPtrW(desc.OutputWindow, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) return nullptr;
  if (description) *description = desc;
  return desc.OutputWindow;
}

uint64_t chain_serial(IDXGISwapChain* sc) {
  uint64_t value = 0;
  UINT bytes = sizeof(value);
  return SUCCEEDED(sc->GetPrivateData(kChainSerial, &bytes, &value)) && bytes == sizeof(value) ? value : 0;
}

bool select_render_owner(IDXGISwapChain* sc);

inline size_t get_fs_slot() { return SwapChain_SetFullscreenState + 1; }  // IDXGISwapChain: Get follows Set
using GetFullscreenStateFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, BOOL*, IDXGIOutput**);
HRESULT STDMETHODCALLTYPE hk_GetFullscreenState(IDXGISwapChain* sc, BOOL* fs, IDXGIOutput** o) {
  HRESULT hr = reinterpret_cast<GetFullscreenStateFn>(original(sc, get_fs_slot()))(sc, fs, o);
  int n = g_fs_calls.fetch_add(1);
  bool lie = sc == g_sc.load() && SUCCEEDED(hr) && fs && g_windowed_lies.load() > 0 && g_windowed_lies.fetch_sub(1) > 0;
  if (lie) *fs = FALSE;
  if (n < 16 || lie)
    ACO_LOG("swapchain GetFullscreenState -> %d%s (call %d, caller 0x%llx)", fs ? int(*fs) : -1,
            lie ? " (lie: windowed)" : "", n + 1, game_caller(__builtin_return_address(0)));
  return hr;
}

// Nudges by name: the lab verb `sr poke` (docs/GASLIGHT.md, "Live render scale").
std::string poke(const std::string& what, const std::vector<std::string>& args) {
  auto arg = [&](size_t i, long long def) { return args.size() > i ? strtoll(args[i].c_str(), nullptr, 0) : def; };
  if (!g_hwnd || !g_sc.load()) return "no window or swapchain yet";
  RECT r{};
  GetClientRect(g_hwnd, &r);
  const LPARAM client = MAKELPARAM(r.right - r.left, r.bottom - r.top);
  const int sw = GetSystemMetrics(SM_CXSCREEN), shh = GetSystemMetrics(SM_CYSCREEN);
  ACO_LOG("poke: %s", what.c_str());
  if (what == "displaychange") {
    PostMessageW(g_hwnd, WM_DISPLAYCHANGE, WPARAM(arg(0, 32)), MAKELPARAM(arg(1, sw), arg(2, shh)));
  } else if (what == "size") {
    PostMessageW(g_hwnd, WM_SIZE, SIZE_RESTORED, args.size() >= 2 ? MAKELPARAM(arg(0, 0), arg(1, 0)) : client);
  } else if (what == "activateapp") {
    PostMessageW(g_hwnd, WM_ACTIVATEAPP, FALSE, 0);
    PostMessageW(g_hwnd, WM_ACTIVATEAPP, TRUE, 0);
  } else if (what == "activate") {
    PostMessageW(g_hwnd, WM_ACTIVATE, WA_INACTIVE, 0);
    PostMessageW(g_hwnd, WM_ACTIVATE, WA_ACTIVE, 0);
  } else if (what == "focus") {
    PostMessageW(g_hwnd, WM_KILLFOCUS, 0, 0);
    PostMessageW(g_hwnd, WM_SETFOCUS, 0, 0);
  } else if (what == "post") {  // post MSG WPARAM LPARAM
    PostMessageW(g_hwnd, UINT(arg(0, 0)), WPARAM(arg(1, 0)), LPARAM(arg(2, 0)));
  } else if (what == "send") {
    SendMessageW(g_hwnd, UINT(arg(0, 0)), WPARAM(arg(1, 0)), LPARAM(arg(2, 0)));
  } else if (what == "occlude") {
    g_occlude = int(arg(0, 30));
  } else if (what == "lie") {
    g_windowed_lies = int(arg(0, 1));
  } else if (what == "windowed" || what == "fullscreen") {
    BOOL fs = what == "fullscreen";
    if (!on_present([&] {
          if (auto* sc = g_sc.load()) sc->SetFullscreenState(fs, nullptr);
        })) return "no present";
  } else {
    return "unknown: displaychange [bpp w h] | size [w h] | activateapp | activate | focus | post|send MSG W L | "
           "occlude [n] | lie [n] | windowed | fullscreen";
  }
  return "ok";
}

int64_t present_now_us() {
  static const int64_t frequency = [] {
    LARGE_INTEGER value{};
    QueryPerformanceFrequency(&value);
    return value.QuadPart;
  }();
  LARGE_INTEGER now{};
  QueryPerformanceCounter(&now);
  return now.QuadPart / frequency * 1000000 + now.QuadPart % frequency * 1000000 / frequency;
}

void bind_present_device(IDXGISwapChain* sc) {
  using Microsoft::WRL::ComPtr;
  ComPtr<ID3D11Device> device;
  // Reflex needs NVAPI on an NVIDIA adapter: DXVK presents an NVIDIA GPU as another vendor while NVAPI is
  // off, so both the physical and the DXGI vendor must be NVIDIA's (the DLSS rule, docs/FSR.md).
  if (anvil11::sr::nvapi_adapter()) {
    sc->GetDevice(IID_PPV_ARGS(&device));
  } else {
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true))
      ACO_LOG("reflex: presenting adapter (vendor %04x, DXGI %04x) is not an NVIDIA adapter with NVAPI: Reflex off, "
              "NVAPI not loaded ([reflex] fps_limit still holds, on the CPU)",
              anvil11::sr::selected_adapter_vendor(), anvil11::sr::dxgi_adapter_vendor());
  }
  reflex_on_device(device.Get());
}

thread_local bool g_inside_present = false;

// Before a Present outside frame generation: the present thread finishes its queue, and a frame drawn for
// it goes into the swapchain's own buffer.
void flush_presents(IDXGISwapChain* sc) {
  anvil11::sr::InternalScope internal;
  fg12_flush_proxy(sc);
}

// Lab: [debug] waits=1 logs every two seconds what this thread waited for.
void count_waits(IDXGISwapChain* sc) {
  static const bool lab = lab_active();
  if (!lab) return;
  static unsigned seen = ~0u;
  static bool wanted = false;
  if (const unsigned now = anvil11::config_generation(); seen != now) {
    seen = now;
    wanted = anvil11::ini_read(L"debug", L"waits", "0") == "1";
  }
  waits::frame(wanted, !fg12_generating() ? "no generated frames" : fg12_proxy_on(sc) ? "present thread" : "inline");
}

template <typename Present>
HRESULT present_frame(IDXGISwapChain* sc, UINT sync, UINT flags, bool full_image, PFN_RealPresent fg_present,
                      const Present& present) {
  // Some DXGI implementations forward one entry point to the other. Only the outer call
  // represents a game tick. Probe windows and TEST calls never start a sequence.
  if (g_inside_present || fg12_on_present_thread() || (flags & DXGI_PRESENT_TEST) || sc != g_sc.load())
    return present();
  g_inside_present = true;
  struct PresentScope {
    bool& entered;
    ~PresentScope() {
#ifdef ANVIL11_STEREO_REPLAY
      anvil11::stereo::end_present();
#endif
      entered = false;
    }
  } scope{g_inside_present};

  // Partial updates cannot replace both eyes. A successful partial Present clears the pair tag.
  anvil11::hdr_fg_capture::poll();
  if (!full_image) {
#ifdef ANVIL11_STEREO_REPLAY
    anvil11::stereo::invalidate_native_eyes();
#endif
    const auto hdr = anvil11::hdr::prepare_present(sc, false);
    if (FAILED(hdr)) {
      if (anvil11::hdr::fg_configured()) fg12_break_history();
      return hdr;
    }
    anvil11::stereo_display::begin(sc, flags, true);
    anvil11::sr::stream_mono_frame(sc, false);
    flush_presents(sc);
    const auto hdr_ticket = anvil11::hdr_fg_capture::other_present();
    const HRESULT result = present();
    anvil11::hdr_fg_capture::after(hdr_ticket, result);
    anvil11::stereo_display::finish(sc, flags, result);
    fg12_break_history();
    return result;
  }
  const int64_t arrive = present_now_us();
  count_waits(sc);
  static const bool real_clock = GetEnvironmentVariableW(L"QUIVER_VCLOCK", nullptr, 0) == 0;
  if (g_new_present_chain.exchange(false)) {
    if (real_clock) bind_present_device(sc);
    frame_metrics_swapchain();
  }

  const uint64_t n = g_presents.fetch_add(1) + 1;
  if (n == 1) describe_swapchain(sc, "first present");
  anvil11::stereo_display::begin(sc, flags, true);
  DXGI_SWAP_CHAIN_DESC logical_hdr{};
  const bool hdr_chain = anvil11::hdr::logical_desc(sc, logical_hdr);
  const auto hdr_wide = hdr_chain ? anvil11::hdr::update_native_wide(sc, flags) : anvil11::hdr::NativeWideState{};
  if (hdr_wide.changed) {
#ifdef ANVIL11_STEREO_REPLAY
    anvil11::stereo::resize();
#endif
    anvil11::stereo_display::invalidate(sc);
    anvil11::stereo_display::begin(sc, flags, true);
    reflex_on_resize();
    frame_metrics_swapchain();
  }
#ifdef ANVIL11_STEREO_REPLAY
  const bool wants_stereo = hdr_chain
      ? hdr_wide.active && anvil11::stereo_display::requested(sc) == anvil11::stereo_display::Layout::sbs
      : anvil11::stereo::wants_packed_output(sc);
  const bool stereo_image = [&] {
    const waits::Scope timer(waits::Site::replay);
    return (!hdr_chain || anvil11::hdr::native_eyes_configured()) && anvil11::stereo::present(sc, wants_stereo, hdr_chain);
  }();
#else
  const bool wants_stereo = false;
  const bool stereo_image = false;
#endif
  if (n % 64 == 0) anvil11::reload_config();
  const bool hdr_early = hdr_chain && anvil11::hdr::evaluate_early(sc);
  if (hdr_early) {
    const auto hdr = anvil11::hdr::prepare_present(sc, true);
    if (FAILED(hdr)) {
      if (anvil11::hdr::fg_configured()) fg12_break_history();
      anvil11::stereo_display::finish(sc, flags, hdr);
      return hdr;
    }
  }
  {
    const waits::Scope timer(waits::Site::upscale);
    anvil11::sr::before_present(sc, stereo_image, wants_stereo);
  }
  if (hdr_chain && !hdr_early) {
    const auto hdr = anvil11::hdr::prepare_present(sc, true);
    if (FAILED(hdr)) {
      if (hdr_wide.active) anvil11::stereo_display::finish(sc, flags, hdr);
      if (anvil11::hdr::fg_configured()) fg12_break_history();
      return hdr;
    }
  }
  const bool wide = anvil11::sr::full_stream_target(sc);
#ifdef ANVIL11_STEREO_REPLAY
  const bool mono_carrier = wide && !anvil11::stereo::packed_pair(sc);
#else
  const bool mono_carrier = wide;
#endif
  const bool resize_carrier = (flags & (DXGI_PRESENT_DO_NOT_WAIT | DXGI_PRESENT_RESTART)) == 0;
  const bool skip_mono_fg = mono_carrier && !anvil11::sr::stream_mono_frame(sc, resize_carrier);
  if (g_traced.load(std::memory_order_relaxed)) anvil11::trace::on_present();
  lab_on_present();
  if (g_occlude.load() > 0 && g_occlude.fetch_sub(1) > 0) {
    if (hdr_early) anvil11::hdr::submitted_present(sc, DXGI_STATUS_OCCLUDED);
    if (hdr_wide.active) anvil11::hdr::submitted_native_wide(sc, n, flags, DXGI_STATUS_OCCLUDED);
    anvil11::stereo_display::finish(sc, flags, DXGI_STATUS_OCCLUDED);
    return DXGI_STATUS_OCCLUDED;
  }

  auto options = anvil11::config().reflex;
  options.frame_generation_active = fg12_generating();
  options.frame_generation_cap = fg12_auto_cap();
  if (hdr_chain && anvil11::hdr::stream_fg_cpu_pacing(options.frame_generation_active, options.mode, options.limiter) &&
      anvil11::hdr::has_stream_fg_world(sc)) {
    options.mode = "off";
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true))
      ACO_LOG("hdr: using CPU pacing for inline mono stream FG while preserving the real-frame cap");
  }
  if (real_clock) reflex_on_present_begin(sc, options);
  HRESULT result;
  const bool hdr_probe = anvil11::hdr::fg_configured();
  const bool fg_route = hdr_chain ? hdr_probe || anvil11::hdr::desktop_requested() : !hdr_probe;
  if (!fg_route || skip_mono_fg || !real_clock || !fg_present ||
      !anvil11::fg::present(sc, sync, flags, fg_present, &result, n, stereo_image, hdr_chain)) {
    if (skip_mono_fg || !fg_present || (hdr_probe && !hdr_chain)) fg12_break_history();
    flush_presents(sc);
    const int64_t call = present_now_us();
    const auto hdr_ticket = anvil11::hdr_fg_capture::other_present();
    result = present();
    anvil11::hdr_fg_capture::after(hdr_ticket, result);
    if (result == S_OK) {
      frame_metrics_present(FrameKind::alone, arrive, call, present_now_us());
      fg12_note_bootstrap_present();
    }
  }
  if (real_clock) {
    options.frame_generation_active = fg12_generating();
    options.frame_generation_cap = fg12_auto_cap();
    reflex_on_present_end(options, result == S_OK);
  }
  if (hdr_early) {
    anvil11::hdr::submitted_present(sc, result);
    if (result != S_OK && anvil11::hdr::fg_configured()) fg12_break_history();
  }
  if (hdr_wide.active) anvil11::hdr::submitted_native_wide(sc, n, flags, result);
  anvil11::stereo_display::finish(sc, flags, result);
  if (result == S_OK) anvil11::sr::note_successful_present();
  return result;
}

HRESULT STDMETHODCALLTYPE hk_Present(IDXGISwapChain* sc, UINT sync, UINT flags);
HRESULT STDMETHODCALLTYPE driver_present(IDXGISwapChain* sc, UINT sync, UINT flags) {  // also on the present thread
  const waits::Scope timer(waits::Site::present);
  return orig<decltype(hk_Present)>(sc, SwapChain_Present)(sc, sync, flags);
}
HRESULT STDMETHODCALLTYPE hk_Present(IDXGISwapChain* sc, UINT sync, UINT flags) {
  return present_frame(sc, sync, flags, true, driver_present, [&] { return driver_present(sc, sync, flags); });
}

HRESULT STDMETHODCALLTYPE hk_Present1(IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* params) {
  const auto real = orig<decltype(hk_Present1)>(sc, SwapChain1_Present1);
  const bool full_image = !params || (!params->DirtyRectsCount && !params->pScrollRect);
  return present_frame(sc, sync, flags, full_image, nullptr, [&] {
    DXGI_PRESENT_PARAMETERS all{};
    const waits::Scope timer(waits::Site::present);
    return real(sc, sync, flags, !full_image && sc == g_sc.load() && anvil11::sr::full_stream_target(sc) ? &all : params);
  });
}

// Called from the game's executable itself (not DXVK, whose swapchain calls the output's methods too).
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

struct ExclusiveSize {
  UINT width, height;
};

void adjust_startup_desc(IDXGISwapChain* sc, HWND window, BOOL windowed, UINT* w, UINT* h) {
  if (windowed) {
    anvil11::coordinates::planned_client_size(window, w, h);
    return;
  }
  ExclusiveSize native{};
  UINT bytes = sizeof(native);
  if (SUCCEEDED(sc->GetPrivateData(kExclusiveSize, &bytes, &native)) &&
      bytes == sizeof(native) && native.width == *w && native.height == *h)
    anvil11::sr::client_size(native.width, native.height, w, h);
}

HRESULT STDMETHODCALLTYPE hk_ResizeBuffers(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags) {
  const auto resize = orig<decltype(hk_ResizeBuffers)>(sc, SwapChain_ResizeBuffers);
  HRESULT hdr = S_OK;
  if (anvil11::hdr::resize(sc, count, w, h, fmt, flags, from_game(__builtin_return_address(0)), hdr)) {
    if (sc == g_sc.load()) anvil11::fg::resize();
    if (SUCCEEDED(hdr) && sc == g_sc.load()) {
#ifdef ANVIL11_STEREO_REPLAY
      anvil11::stereo::invalidate_native_eyes();
#endif
      if (anvil11::hdr::native_eyes_configured()) anvil11::stereo_display::invalidate(sc);
      anvil11::sr::swapchain_created(sc);
      reflex_on_resize();
      frame_metrics_swapchain();
    }
    return hdr;
  }
  if (sc != g_sc.load()) {
    DXGI_SWAP_CHAIN_DESC desc{};
    const HWND window = !g_sc.load() && from_game(__builtin_return_address(0)) ? render_window(sc, &desc) : nullptr;
    if (window && desc.Windowed && w && h) {
      UINT logical_w = desc.BufferDesc.Width, logical_h = desc.BufferDesc.Height;
      if (anvil11::coordinates::planned_client_size(window, &logical_w, &logical_h) && w == logical_w && h == logical_h) {
        // The game echoed the provisional size before asking for a buffer. Keep the physical
        // buffer native so selecting the renderer applies the scale exactly once.
        w = desc.BufferDesc.Width;
        h = desc.BufferDesc.Height;
      }
    }
    if (window && !desc.Windowed && anvil11::profile().desktop_mode_scaled) {
      // Unity can enter exclusive before requesting a back buffer. Translate only a resolution
      // the game was shown during mode listing, and keep its real buffers at that mode.
      ExclusiveSize native{w, h};
      const bool mapped = w && h && anvil11::sr::real_mode(&native.width, &native.height) &&
                          (native.width != w || native.height != h);
      const HRESULT result = resize(sc, count, native.width, native.height, fmt, flags);
      if (SUCCEEDED(result) && mapped && SUCCEEDED(sc->SetPrivateData(kExclusiveSize, sizeof(native), &native))) {
        anvil11::coordinates::plan_monitor_client(window, native.width, native.height);
        ACO_LOG("swapchain startup exclusive ResizeBuffers %ux%u -> %ux%u", w, h, native.width, native.height);
      } else if (SUCCEEDED(result)) {
        sc->SetPrivateData(kExclusiveSize, 0, nullptr);
        anvil11::coordinates::plan_monitor_client(window, 0, 0);
      }
      return result;
    }
    return resize(sc, count, w, h, fmt, flags);
  }
#ifdef ANVIL11_STEREO_REPLAY
  anvil11::stereo::resize();
#endif
  anvil11::stereo_display::invalidate(sc);
  anvil11::fg::resize();
  HRESULT hr = E_FAIL;
  if (!anvil11::sr::resize_buffers(sc, count, w, h, fmt, flags, &hr))
    hr = resize(sc, count, w, h, fmt, flags);
  if (SUCCEEDED(hr)) {
    reflex_on_resize();
    frame_metrics_swapchain();
    describe_swapchain(sc, "resized");
  }
  return hr;
}

std::atomic<int> g_desc_logs{0};
HRESULT STDMETHODCALLTYPE hk_GetDesc(IDXGISwapChain* sc, DXGI_SWAP_CHAIN_DESC* d) {
  HRESULT hr = orig<decltype(hk_GetDesc)>(sc, SwapChain_GetDesc)(sc, d);
  if (SUCCEEDED(hr) && d && from_game(__builtin_return_address(0)) && anvil11::hdr::logical_desc(sc, *d)) return hr;
  if (SUCCEEDED(hr) && d && sc == g_sc.load()) {
    UINT w = d->BufferDesc.Width, h = d->BufferDesc.Height;
    anvil11::sr::adjust_desc(sc, &d->BufferDesc.Width, &d->BufferDesc.Height);
    if (g_desc_logs.fetch_add(1) < 8)
      ACO_LOG("swapchain GetDesc %ux%u -> %ux%u for the game (caller 0x%llx)", w, h, d->BufferDesc.Width,
              d->BufferDesc.Height, game_caller(__builtin_return_address(0)));
  } else if (SUCCEEDED(hr) && d && !g_sc.load() && from_game(__builtin_return_address(0))) {
    adjust_startup_desc(sc, d->OutputWindow, d->Windowed, &d->BufferDesc.Width, &d->BufferDesc.Height);
  }
  return hr;
}

HRESULT STDMETHODCALLTYPE hk_GetDesc1(IDXGISwapChain1* sc, DXGI_SWAP_CHAIN_DESC1* d) {
  HRESULT hr = orig<decltype(hk_GetDesc1)>(sc, SwapChain1_GetDesc1)(sc, d);
  DXGI_SWAP_CHAIN_DESC logical{};
  if (SUCCEEDED(hr) && d && from_game(__builtin_return_address(0)) && anvil11::hdr::logical_desc(sc, logical)) {
    d->Width = logical.BufferDesc.Width;
    d->Height = logical.BufferDesc.Height;
    d->Format = logical.BufferDesc.Format;
    d->BufferCount = logical.BufferCount;
    d->SwapEffect = logical.SwapEffect;
    return hr;
  }
  if (SUCCEEDED(hr) && d && sc == g_sc.load()) anvil11::sr::adjust_desc(sc, &d->Width, &d->Height);
  else if (SUCCEEDED(hr) && d && !g_sc.load() && from_game(__builtin_return_address(0))) {
    DXGI_SWAP_CHAIN_DESC desc{};
    if (const HWND window = render_window(sc, &desc))
      adjust_startup_desc(sc, window, desc.Windowed, &d->Width, &d->Height);
  }
  return hr;
}

HRESULT STDMETHODCALLTYPE hk_GetBuffer(IDXGISwapChain* sc, UINT index, REFIID riid, void** out) {
  // Claim at the first rendering buffer request, before handing the game a reference that would
  // prevent resizing its real buffers or divert the first frame away from the private target.
  const bool rendering_buffer = index == 0 && out &&
                                (riid == __uuidof(ID3D11Texture2D) || riid == __uuidof(ID3D11Resource));
  Microsoft::WRL::ComPtr<ID3D11Texture2D> logical;
  if (anvil11::hdr::logical_buffer(sc, &logical)) {
    if (index || !out) return DXGI_ERROR_INVALID_CALL;
    if (rendering_buffer) select_render_owner(sc);
    return logical->QueryInterface(riid, out);
  }
  if ((sc == g_sc.load() || (rendering_buffer && select_render_owner(sc))) && anvil11::sr::get_buffer(sc, index, riid, out))
    return S_OK;
  return orig<decltype(hk_GetBuffer)>(sc, SwapChain_GetBuffer)(sc, index, riid, out);
}

HRESULT STDMETHODCALLTYPE hk_SetFullscreenState(IDXGISwapChain* sc, BOOL fs, IDXGIOutput* o) {
  if (fs) anvil11::hdr::leaving_borderless(sc);
  if (anvil11::sr::present_threaded()) fg12_before_resize(sc);
  const bool game = sc == g_sc.load();
  // The driver can send WM_SIZE as it enters fullscreen, before SetFullscreenState returns.
  const bool was_windowed = game && anvil11::coordinates::set_windowed(false);
  HRESULT hr = orig<decltype(hk_SetFullscreenState)>(sc, SwapChain_SetFullscreenState)(sc, fs, o);
  if (hr == S_OK) anvil11::hdr::set_windowed(sc, !fs);
  if (game) anvil11::coordinates::set_windowed(hr == S_OK ? !fs : was_windowed);
  else if (hr == S_OK && !g_sc.load()) {
    sc->SetPrivateData(kExclusiveSize, 0, nullptr);
    DXGI_SWAP_CHAIN_DESC desc{};
    if (const HWND window = render_window(sc, &desc))
      anvil11::coordinates::plan_monitor_client(window, fs ? 0 : desc.BufferDesc.Width, fs ? 0 : desc.BufferDesc.Height);
  }
  ACO_LOG("swapchain SetFullscreenState(%d) -> 0x%08lx (caller 0x%llx)", fs, hr, game_caller(__builtin_return_address(0)));
  return hr;
}

HRESULT STDMETHODCALLTYPE hk_ResizeTarget(IDXGISwapChain* sc, const DXGI_MODE_DESC* want) {
  DXGI_MODE_DESC real{};
  const DXGI_MODE_DESC* m = want;
  if (want && (sc == g_sc.load() || (!g_sc.load() && render_window(sc)))) {
    real = *want;
    if (anvil11::hdr::layout_target(sc, real) || anvil11::sr::real_mode(&real.Width, &real.Height)) m = &real;
  }
  if (anvil11::sr::present_threaded()) fg12_before_resize(sc);
  HRESULT hr = orig<decltype(hk_ResizeTarget)>(sc, SwapChain_ResizeTarget)(sc, m);
  ACO_LOG("swapchain ResizeTarget(%ux%u @%u/%u fmt %d) -> 0x%08lx (caller 0x%llx)", m ? m->Width : 0, m ? m->Height : 0,
          m ? m->RefreshRate.Numerator : 0, m ? m->RefreshRate.Denominator : 0, m ? int(m->Format) : 0, hr,
          game_caller(__builtin_return_address(0)));
  return hr;
}

// Display modes (anvil11::sr::show_mode): the game picks its resolution from these.
std::atomic<int> g_mode_logs{0};
std::atomic<int> g_desc_out_logs{0};
HRESULT STDMETHODCALLTYPE hk_OutputGetDesc(IDXGIOutput* o, DXGI_OUTPUT_DESC* d);
// Enters w x h in a mode list of n entries, once for each refresh rate of the desktop's size dw x dh,
// in place of the smallest modes (the game asked for n entries). The list keeps DXGI's size order.
template <class Mode>
void add_mode(Mode* modes, UINT n, UINT dw, UINT dh, UINT w, UINT h) {
  std::vector<Mode> list(modes, modes + n), added;
  for (const Mode& m : list) {
    if (m.Width == w && m.Height == h) return;
    if (m.Width != dw || m.Height != dh) continue;
    Mode extra = m;
    extra.Width = w;
    extra.Height = h;
    added.push_back(extra);
  }
  const auto area = [](const Mode& m) { return uint64_t(m.Width) * m.Height; };
  size_t kept = 0;  // modes under 720 lines: nobody plays at them
  for (const Mode& m : list) kept += m.Height >= 720;
  if (added.empty() || added.size() > list.size() - kept) {
    ACO_LOG("hdr: no room for %ux%u in the game's mode list (%u modes, %zu refresh rates)", w, h, n, added.size());
    return;
  }
  for (size_t i = 0; i < added.size(); ++i)
    list.erase(std::min_element(list.begin(), list.end(), [&](const Mode& a, const Mode& b) { return area(a) < area(b); }));
  const auto at = std::find_if(list.begin(), list.end(),
                               [&](const Mode& m) { return m.Width > w || (m.Width == w && m.Height > h); });
  list.insert(at, added.begin(), added.end());
  std::copy(list.begin(), list.end(), modes);
  anvil11::sr::enter_mode(w, h, dw, dh);
  ACO_LOG("hdr: %ux%u added to the game's mode list for %ux%u (%zu refresh rates)", w, h, dw, dh, added.size());
}

// Syndicate on a side-by-side display without HDR (HDR has its own rule, headless_startup_modes).
template <class Mode>
void fit_stream_modes(Mode* modes, UINT n, UINT dw, UINT dh, const void* caller) {
  const auto* title = anvil11::profile().game;
  if (!title || !title->hdr_headless_modes_caller || anvil11::hdr::configured() ||
      !anvil11::stereo_display::desktop_full_configured() || !anvil11::sr::packed_stream_client(dw, dh) ||
      !title->hdr_headless_modes_caller(caller)) return;
  if (const unsigned changed = anvil11::hdr::fit_gaslight_stream_modes(std::span<Mode>(modes, n), {dw, dh}))
    ACO_LOG("stereo: %u display modes wider than one eye shown as %ux%u, so the game picks one eye's size", changed,
            dw / 2, dh);
}

template <class Mode>
void show_modes(const char* what, IDXGIOutput* o, Mode* modes, UINT* n, HRESULT hr, void* caller) {
  if (FAILED(hr) || !n || !from_game(caller)) return;
  if (modes) {
    DXGI_OUTPUT_DESC desc{};
    UINT dw = 0, dh = 0;
    const bool described = SUCCEEDED(orig<decltype(hk_OutputGetDesc)>(o, Output_GetDesc)(o, &desc));
    if (described) {
      dw = UINT(desc.DesktopCoordinates.right - desc.DesktopCoordinates.left);
      dh = UINT(desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top);
    }
    std::vector<std::pair<UINT, UINT>> real;
    for (UINT i = 0; i < *n; ++i) real.push_back({modes[i].Width, modes[i].Height});
    static std::atomic<int> size_logs{0};
    if (size_logs.fetch_add(1) < 8) {  // the distinct sizes, with how many modes (refresh rates, scalings) each
      std::string line;
      for (UINT i = 0; i < *n; ++i) {
        UINT k = 0;
        bool first = true;
        for (UINT j = 0; j < *n; ++j) {
          if (modes[j].Width != modes[i].Width || modes[j].Height != modes[i].Height) continue;
          if (j < i) first = false;
          ++k;
        }
        if (first) line += " " + std::to_string(modes[i].Width) + "x" + std::to_string(modes[i].Height) + "(" + std::to_string(k) + ")";
      }
      ACO_LOG("output %s sizes:%s", what, line.c_str());
    }
    if constexpr (std::is_same_v<Mode, DXGI_MODE_DESC>) {
      if (described) anvil11::hdr::headless_startup_modes(desc, *n, modes, caller);
    }
    fit_stream_modes(modes, *n, dw, dh, caller);
    anvil11::sr::begin_modes(dw, dh, real);
    for (UINT i = 0; i < *n; ++i) anvil11::sr::show_mode(&modes[i].Width, &modes[i].Height);
    if (UINT w = 0, h = 0; anvil11::sr::hdr_startup_mode(dw, dh, &w, &h)) add_mode(modes, *n, dw, dh, w, h);
  }
  if (g_mode_logs.fetch_add(1) < 64)
    ACO_LOG("output %s: %u modes%s%s (caller 0x%llx)", what, *n, modes ? "" : " (count)",
            modes && anvil11::sr::scaling_modes() ? ", shown scaled" : "", game_caller(caller));
}

HRESULT STDMETHODCALLTYPE hk_GetDisplayModeList(IDXGIOutput* o, DXGI_FORMAT f, UINT flags, UINT* n, DXGI_MODE_DESC* d) {
  HRESULT hr = orig<decltype(hk_GetDisplayModeList)>(o, Output_GetDisplayModeList)(o, f, flags, n, d);
  show_modes("GetDisplayModeList", o, d, n, hr, __builtin_return_address(0));
  return hr;
}

HRESULT STDMETHODCALLTYPE hk_GetDisplayModeList1(IDXGIOutput1* o, DXGI_FORMAT f, UINT flags, UINT* n, DXGI_MODE_DESC1* d) {
  HRESULT hr = orig<decltype(hk_GetDisplayModeList1)>(o, Output1_GetDisplayModeList1)(o, f, flags, n, d);
  show_modes("GetDisplayModeList1", o, d, n, hr, __builtin_return_address(0));
  return hr;
}

template <class Mode, class Fn>
HRESULT closest_mode(const char* what, Fn fn, const Mode* want, Mode* out, bool game) {
  if (!game) return fn(want, out);
  Mode real{};
  if (want) {
    real = *want;
    anvil11::sr::real_mode(&real.Width, &real.Height);
  }
  HRESULT hr = fn(want ? &real : nullptr, out);
  if (SUCCEEDED(hr) && out) {
    UINT w = out->Width, h = out->Height;
    anvil11::sr::show_mode(&out->Width, &out->Height);
    if (g_mode_logs.fetch_add(1) < 64)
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
  if (SUCCEEDED(hr) && d && g_desc_out_logs.fetch_add(1) < 64) {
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

void observe_swapchain(IDXGISwapChain* sc) {
  if (chain_serial(sc)) return;
  const uint64_t serial = ++g_created_chains;
  if (FAILED(sc->SetPrivateData(kChainSerial, sizeof(serial), &serial))) return;
  // A released chain's value may be reused by another DXGI object.
  IDXGISwapChain* expected = sc;
  g_sc.compare_exchange_strong(expected, nullptr);
  anvil11::stereo_display::created(sc);
  describe_swapchain(sc, "created");
  if (lab_active()) hook_vtable(sc, get_fs_slot(), reinterpret_cast<void*>(hk_GetFullscreenState));
  hook_vtable(sc, SwapChain_Present, reinterpret_cast<void*>(hk_Present));
  hook_vtable(sc, SwapChain_ResizeBuffers, reinterpret_cast<void*>(hk_ResizeBuffers));
  hook_vtable(sc, SwapChain_GetDesc, reinterpret_cast<void*>(hk_GetDesc));
  hook_vtable(sc, SwapChain_GetBuffer, reinterpret_cast<void*>(hk_GetBuffer));
  hook_vtable(sc, SwapChain_SetFullscreenState, reinterpret_cast<void*>(hk_SetFullscreenState));
  hook_vtable(sc, SwapChain_ResizeTarget, reinterpret_cast<void*>(hk_ResizeTarget));
  IDXGISwapChain1* sc1 = nullptr;
  if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain1), reinterpret_cast<void**>(&sc1)))) {
    hook_vtable(sc1, SwapChain1_Present1, reinterpret_cast<void*>(hk_Present1));
    hook_vtable(sc1, SwapChain1_GetDesc1, reinterpret_cast<void*>(hk_GetDesc1));
    sc1->Release();
  }
  // The app can set the DXGI color space before it asks for its first buffer.
  anvil11::fg::watch(sc);
  DXGI_SWAP_CHAIN_DESC desc{};
  if (const HWND window = render_window(sc, &desc); window && desc.Windowed)
    anvil11::coordinates::plan_monitor_client(window, desc.BufferDesc.Width, desc.BufferDesc.Height);
}

bool select_render_owner(IDXGISwapChain* sc) {
  const uint64_t serial = chain_serial(sc);
  const HWND window = serial ? render_window(sc) : nullptr;
  if (!window) return false;
  std::lock_guard lock(g_owner_mu);
  if (sc == g_sc.load()) return true;
  if (serial <= g_render_chain_serial) return false;
  const HWND old_window = g_render_window;
  if (window != old_window && IsWindow(old_window)) return false;

  Microsoft::WRL::ComPtr<ID3D11Device> device;
  if (FAILED(sc->GetDevice(IID_PPV_ARGS(&device))) || (g_render_device && g_render_device != device)) return false;
  if (!g_render_device) {
    g_render_device = device;
    anvil11::trace::install(device.Get());
    anvil11::sr::install(device.Get());
  }
  if (anvil11::profile().game || lab_active()) {
    if (!g_msg_scale) g_msg_scale = RegisterWindowMessageW(L"anvil11.render_scale");
    watch_window(window);
    anvil11::sr::set_live_request(request_live_scale);
  }
  anvil11::sr::swapchain_created(sc);
  anvil11::hdr::watch(sc);
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
  device->GetImmediateContext(&context);
  ACO_LOG("renderer: swapchain %p owns window %p, D3D11 device %p, immediate context %p (chain %llu)",
          static_cast<void*>(sc), static_cast<void*>(window), static_cast<void*>(device.Get()),
          static_cast<void*>(context.Get()), static_cast<unsigned long long>(serial));
  g_render_window = window;
  g_render_chain_serial = serial;
  g_new_present_chain.store(true);
  g_sc.store(sc);
  return true;
}

HRESULT STDMETHODCALLTYPE hk_CreateSwapChain(IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* desc,
                                             IDXGISwapChain** out) {
  if (!g_sc.load() && desc && out && from_game(__builtin_return_address(0)) && anvil11::hdr::create(f, dev, *desc, out)) {
    observe_swapchain(*out);
    return S_OK;
  }
  HRESULT hr = orig<decltype(hk_CreateSwapChain)>(f, Factory_CreateSwapChain)(f, dev, desc, out);
  if (SUCCEEDED(hr) && out && *out) observe_swapchain(*out);
  return hr;
}

HRESULT STDMETHODCALLTYPE hk_CreateSwapChainForHwnd(IDXGIFactory2* f, IUnknown* dev, HWND hwnd,
                                                    const DXGI_SWAP_CHAIN_DESC1* desc,
                                                    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs, IDXGIOutput* o,
                                                    IDXGISwapChain1** out) {
  if (!g_sc.load() && desc && out && !o && (!fs || fs->Windowed) &&
      desc->Scaling == DXGI_SCALING_STRETCH && from_game(__builtin_return_address(0))) {
    DXGI_SWAP_CHAIN_DESC old{};
    old.BufferDesc = {desc->Width, desc->Height, fs ? fs->RefreshRate : DXGI_RATIONAL{}, desc->Format,
                      fs ? fs->ScanlineOrdering : DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED,
                      fs ? fs->Scaling : DXGI_MODE_SCALING_UNSPECIFIED};
    old.SampleDesc = desc->SampleDesc;
    old.BufferUsage = desc->BufferUsage;
    old.BufferCount = desc->BufferCount;
    old.OutputWindow = hwnd;
    old.Windowed = TRUE;
    old.SwapEffect = desc->SwapEffect;
    old.Flags = desc->Flags;
    IDXGISwapChain* physical = nullptr;
    if (anvil11::hdr::create(f, dev, old, &physical)) {
      *out = static_cast<IDXGISwapChain1*>(physical);
      observe_swapchain(*out);
      return S_OK;
    }
  }
  HRESULT hr = orig<decltype(hk_CreateSwapChainForHwnd)>(f, Factory2_CreateSwapChainForHwnd)(f, dev, hwnd, desc, fs, o, out);
  if (SUCCEEDED(hr) && out && *out) observe_swapchain(*out);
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
    if (anvil11::profile().install) anvil11::profile().install();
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

// Keys from inside the game (lab only): `quiver lab call <i> input key VK [hold_ms] [count]`, VK a
// virtual-key code (0x0d Return, 0x20 space, 0x1b Escape, 0x26..0x28 arrows, 0x57 'W'), or
// `input fg`. Unity's title ignores the lab's XTEST keys (docs/LUMIERE.md, "Lab setup"); SendInput
// goes through Wine's own input queue, which the game's DirectInput and raw input read.
std::string input(const std::vector<std::string>& args) {
  if (!g_hwnd) return "no window yet";
  HWND fg = GetForegroundWindow();
  if (fg != g_hwnd) SetForegroundWindow(g_hwnd);
  if (args.empty() || args[0] == "fg")
    return std::string("foreground ") + (fg == g_hwnd ? "was the game" : "set to the game");
  if (args[0] != "key" || args.size() < 2) return "usage: input fg | input key VK [hold_ms] [count]";
  const WORD vk = WORD(strtoul(args[1].c_str(), nullptr, 0));
  const DWORD hold = args.size() > 2 ? DWORD(atoi(args[2].c_str())) : 120;
  const int count = args.size() > 3 ? std::max(1, atoi(args[3].c_str())) : 1;
  const WORD scan = WORD(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
  const bool ext = vk == VK_UP || vk == VK_DOWN || vk == VK_LEFT || vk == VK_RIGHT || vk == VK_INSERT ||
                   vk == VK_DELETE || vk == VK_HOME || vk == VK_END || vk == VK_PRIOR || vk == VK_NEXT;
  UINT sent = 0;
  for (int i = 0; i < count; ++i) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = scan;
    in.ki.dwFlags = ext ? KEYEVENTF_EXTENDEDKEY : 0;
    sent += SendInput(1, &in, sizeof(in));
    Sleep(hold);
    in.ki.dwFlags |= KEYEVENTF_KEYUP;
    sent += SendInput(1, &in, sizeof(in));
    if (i + 1 < count) Sleep(hold);
  }
  ACO_LOG("lab input: key 0x%x (scan 0x%x) x%d, %u events sent, foreground %s", vk, scan, count, sent,
          fg == g_hwnd ? "was the game" : "set to the game");
  return "sent " + std::to_string(sent) + " events";
}

// Reverse engineering in the lab (the person allowed dumping the packed executables' code from a lab
// process, docs/GASLIGHT.md "The game's settings code"): `mem dump` writes the game's loaded image
// (RVA = file offset, unreadable pages as zeros) to the run folder; `mem read ADDR|+RVA [LEN]` returns
// readable bytes as hex. Dumps stay out of the repository.
bool readable(const void* p, size_t n) {
  auto a = reinterpret_cast<uintptr_t>(p);
  const uintptr_t end = a + n;
  while (a < end) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !mbi.Protect)
      return false;
    a = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
  }
  return true;
}

std::string mem(const std::vector<std::string>& args, bool& ok) {
  auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
  const size_t size = nt->OptionalHeader.SizeOfImage;
  if (!args.empty() && args[0] == "dump") {
    std::wstring path = out_dir() + L"\\image.bin";
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return lab_error(ok, "cannot write image.bin");
    std::vector<char> zero(1 << 16, 0);
    size_t off = 0, readable_bytes = 0;
    while (off < size) {
      MEMORY_BASIC_INFORMATION mbi{};
      VirtualQuery(reinterpret_cast<void*>(base + off), &mbi, sizeof(mbi));
      size_t run = std::min(size - off, size_t(reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize - (base + off)));
      if (!run) run = 0x1000;
      const bool ok_read = mbi.State == MEM_COMMIT && mbi.Protect && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS));
      for (size_t done = 0; done < run;) {
        DWORD chunk = DWORD(std::min(run - done, zero.size())), wrote = 0;
        WriteFile(f, ok_read ? reinterpret_cast<const char*>(base + off + done) : zero.data(), chunk, &wrote, nullptr);
        done += chunk;
      }
      if (ok_read) readable_bytes += run;
      off += run;
    }
    CloseHandle(f);
    char buf[200];
    snprintf(buf, sizeof(buf), "image.bin: base 0x%llx, %zu bytes, %zu readable", (unsigned long long)base, size,
             readable_bytes);
    ACO_LOG("lab mem: %s", buf);
    return json_str(buf);
  }
  if (args.size() >= 2 && args[0] == "read") {
    const std::string& a = args[1];
    uintptr_t addr = a[0] == '+' ? base + strtoull(a.c_str() + 1, nullptr, 16) : strtoull(a.c_str(), nullptr, 16);
    size_t n = args.size() > 2 ? std::min<size_t>(strtoul(args[2].c_str(), nullptr, 0), 4096) : 64;
    if (!readable(reinterpret_cast<void*>(addr), n)) return lab_error(ok, "not readable");
    std::string hex;
    char b[4];
    for (size_t i = 0; i < n; ++i) {
      snprintf(b, sizeof(b), "%02x", reinterpret_cast<const unsigned char*>(addr)[i]);
      hex += b;
    }
    return json_str(hex);
  }
  return lab_error(ok, "usage: mem dump | mem read ADDR|+RVA [LEN]");
}

void register_lab_verbs() {
  anvil11::hdr_fg_capture::register_lab();
  lab_verb("mem", [](const std::vector<std::string>& args, bool& ok) { return mem(args, ok); });
  lab_verb("input", [](const std::vector<std::string>& args, bool&) { return json_str(input(args)); });
  lab_verb("capture", [](const std::vector<std::string>& args, bool& ok) {
    if (!g_traced) return lab_error(ok, "the frame recorder is off ([trace] enabled)");
    int frames = args.empty() ? 2 : atoi(args[0].c_str());
    bool all = args.size() > 1 && args[1] == "all";
    return json_str(anvil11::trace::arm(frames, all));
  });
  lab_verb("shaders", [](const std::vector<std::string>& args, bool& ok) {
    if (!g_traced) return lab_error(ok, "the frame recorder is off ([trace] enabled)");
    if (args.empty()) return lab_error(ok, "usage: shaders vs|ps|cs [HASHPREFIX]");
    return json_str(anvil11::trace::shaders(args[0], args.size() > 1 ? args[1] : ""));
  });
  lab_verb("cfg", [](const std::vector<std::string>&, bool&) { return anvil11::config_json(); });
  lab_verb("fg-start", [](const std::vector<std::string>&, bool&) {  // start Frame Generation's D3D12 and NGX now
    anvil11::fg::lab_start();
    return json_str("starting with the next frame");
  });
  lab_verb("hdr", [](const std::vector<std::string>& args, bool& ok) {
    using anvil11::hdr::DumpRequest;
    if (args.empty()) return anvil11::hdr::status();
    if (args[0] == "dump" && args.size() == 1) return anvil11::hdr::status(DumpRequest::pair);
    if (args[0] == "dump" && args.size() == 2 && args[1] == "world-inputs")
      return anvil11::hdr::status(DumpRequest::world_inputs);
    if (args[0] == "dump" && args.size() == 2 && args[1] == "stereo")
      return anvil11::hdr::status(DumpRequest::stereo_pair);
    if (args[0] == "dump" && args.size() == 2 && args[1] == "movie")
      return anvil11::hdr::status(DumpRequest::movie);
    return lab_error(ok, "usage: hdr [dump [world-inputs|stereo|movie]]");
  });
  lab_verb("game", [](const std::vector<std::string>&, bool&) { return anvil11::sr::game_status(); });
  lab_verb("sr", [](const std::vector<std::string>& args, bool&) {
    if (args.size() >= 2 && args[0] == "poke")
      return json_str(poke(args[1], std::vector<std::string>(args.begin() + 2, args.end())));
    if (!args.empty() && args[0] == "probe") return anvil11::sr::probe(args.size() > 1 ? args[1] : "");
    if (!args.empty() && args[0] == "dump") return anvil11::sr::dump();
    if (!args.empty() && args[0] == "cull") return anvil11::sr::cull(args.size() > 1 ? args[1] : "");
    return anvil11::sr::status_json();
  });
}

void configure_process() {
  static std::once_flag once;
  std::call_once(once, [] {
    log_init(PORT_WNAME L".log");
    ACO_LOG("%s %s for %s", PORT_TITLE, PORT_VERSION, PORT_GAME);
    lab_init();
    anvil11::reload_config();
    g_traced = anvil11::config().trace;
    anvil11::trace::configure(g_traced.load());
    register_lab_verbs();
    quiver_init();
    frame_metrics_init();
    anvil11::sr::configure_display();
    anvil11::coordinates::install();
  });
}

}  // namespace

namespace aco {
HMODULE d3d11_system_module() {
  static HMODULE mod = [] {
    const HMODULE m = port::system_library(L"d3d11.dll");
    if (port::active()) device_gate_hook(m), device_gate_hook(GetModuleHandleW(L"dxgi.dll"));
    return m;
  }();
  return mod;
}

void d3d11_device_created(ID3D11Device* dev, const char* via) {
  if (!port::active()) return;
  anvil11::sr::note_first_device(dev);  // before configure_display: the startup render scale's backend
  configure_process();
  static std::atomic<int> devices{0};
  const int n = ++devices;
  ACO_LOG("device %d: %s, feature level 0x%x", n, via, dev->GetFeatureLevel());
  install_factory_hooks(dev);
  anvil11::trace::observe_device(dev);
}

void d3d11_swapchain_created(IDXGISwapChain* sc) {
  if (!port::active()) return;
  // D3D11CreateDeviceAndSwapChain may return a chain without returning the device separately.
  Microsoft::WRL::ComPtr<ID3D11Device> device;
  const bool have_device = SUCCEEDED(sc->GetDevice(IID_PPV_ARGS(&device)));
  if (have_device) anvil11::sr::note_first_device(device.Get());
  configure_process();
  if (have_device) anvil11::trace::observe_device(device.Get());
  observe_swapchain(sc);
}
}  // namespace aco

// The game imports dxgi.dll, so it is mapped by now, and nothing has called it yet.
BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH && port::active()) aco::device_gate_hook(GetModuleHandleW(L"dxgi.dll"));
  return TRUE;
}

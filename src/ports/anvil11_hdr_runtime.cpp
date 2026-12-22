#include "ports/anvil11_hdr_runtime.h"
#include "ports/anvil11_hdr_fg_capture.h"

#include <d3d10.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

#include "core/hook.h"
#include "core/hyprland.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/quiver.h"
#include "core/vtidx.h"
#include "fg/color.h"
#include "fg/fg_d3d12.h"
#include "ports/anvil11_fg.h"
#include "ports/anvil11_hdr_fg.h"
#include "ports/anvil11_config.h"
#include "ports/anvil11_coordinates.h"
#include "ports/anvil11_hdr_compose.h"
#include "ports/anvil11_hdr_filter.h"
#include "ports/anvil11_hdr_gaslight_modes.h"
#include "ports/anvil11_hdr_hud.h"
#include "ports/anvil11_hdr_native_eyes.h"
#include "ports/anvil11_hdr_output.h"
#include "ports/anvil11_hdr_runtime_shaders.h"
#include "ports/anvil11_hdr_scene.h"
#include "ports/anvil11_hdr_sr_shaders.h"
#include "ports/anvil11_profile.h"
#include "ports/anvil11_sr.h"
#include "ports/anvil11_stereo.h"
#include "ports/anvil11_stereo_display.h"
#include "ports/anvil11_trace.h"
#include "ports/lumiere_movie_fit.h"
#include "stereo/record.h"

namespace anvil11::hdr {
namespace {
using Microsoft::WRL::ComPtr;
using aco::orig;
using namespace aco::vt;

constexpr UINT kWidth = kLayoutOutput.width, kHeight = kLayoutOutput.height;
constexpr Extent kUnityPhoneOutput{2868, 1320}, kUnityPhoneAlias{3036, 1320};
constexpr float kPaperWhite = 203, kRequestedPeak = 1000;
constexpr auto kSdr = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr auto kHdr = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr uint64_t kUnity = 0xcebd49b1c7b69643, kSyndicate = 0x24ba79c3ea437f5b;
constexpr uint64_t kGrade = 0xaef3629947b07c15, kHud = 0x72080aafa0b724ff, kCopy = 0x286fe95ae4a8e233;
constexpr uint64_t kMovie = 0xe6114769e6f11784, kMovieVs = 0x11dc3757bbff5a19;
constexpr uint64_t kNativeVs = 0x43503d98618bd5c8, kUnityCopyVs = 0xe3f30cf40f70f0a9;
constexpr uint64_t kHudVs = 0x01a75d1a62893c86e;
constexpr GUID kCarrierTag{0x99c3c559, 0xc3de, 0x4639, {0x91, 0xcc, 0xcc, 0xb4, 0x07, 0x78, 0x45, 0x3d}};
constexpr GUID kTapTag{0x07dfad84, 0x5b0e, 0x4f56, {0xa6, 0x9e, 0x69, 0xce, 0xe8, 0x9c, 0x8d, 0xb0}};

using GetBuffer = HRESULT STDMETHODCALLTYPE(IDXGISwapChain*, UINT, REFIID, void**);
using GetDesc1 = HRESULT STDMETHODCALLTYPE(IDXGISwapChain1*, DXGI_SWAP_CHAIN_DESC1*);
using Resize = HRESULT STDMETHODCALLTYPE(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using FactoryCreate = HRESULT STDMETHODCALLTYPE(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                                 const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using Draw = void STDMETHODCALLTYPE(ID3D11DeviceContext*, UINT, UINT);
using SetViewports = void STDMETHODCALLTYPE(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);

struct SrSurface {
  ComPtr<ID3D11Texture2D> texture;
  ComPtr<ID3D11ShaderResourceView> srv;
  ComPtr<ID3D11RenderTargetView> rtv;
};

struct MovieTexture {
  const void* identity = nullptr;
  UINT width = 0, height = 0, format = 0, view_format = 0, dimension = 0;
};

struct MovieDraw {
  const char* pass = nullptr;
  uint64_t vertex = 0;
  UINT vertices = 0;
  UINT viewport_count = 0, scissor_count = 0;
  D3D11_VIEWPORT viewport{};
  D3D11_RECT scissor{};
  bool scissor_enabled = false, depth = false, extra_target = false, corrected = false;
  D3D11_RENDER_TARGET_BLEND_DESC blend{FALSE, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD,
                                      D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD,
                                      D3D11_COLOR_WRITE_ENABLE_ALL};
  MovieTexture target;
  std::array<MovieTexture, 4> sources{};
};

struct MovieProbe {
  bool armed = false;
  UINT count = 0;
  std::array<MovieDraw, 12> draws{};
};

struct MovieSource {
  FrameKey key;
  ComPtr<ID3D11Texture2D> texture;
};

struct PresentPath {
  const char* name;
  const char* description;
};

constexpr PresentPath kWorld{"world", "scene"}, kWorldAlias{"world_alias", "scene alias"},
                      kHdrSr{"hdr_sr", "scene with SR"},
                      kBootstrapWorld{"hdr_spatial_fg_bootstrap", "scene with spatial HDR during FG initialization"},
                      kMoviePaperWhite{"movie_paper_white", "movie paper-white"},
                      kSdrPaperWhite{"sdr_paper_white", "SDR paper-white"};

struct Carrier final : IUnknown, NativeEyeGraph {
  std::atomic<ULONG> refs{1};
  std::mutex mutex;
  DXGI_SWAP_CHAIN_DESC logical{};
  // The original mono path has equal extents. The experimental route fixes
  // output and render separately once the known canonical client is confirmed.
  HWND window = nullptr;
  Extent output{};
  bool sr_layout = false;
  bool stream_mono = false;
  // `[hdr] desktop`: a local HDR monitor of any size. Its DLSS target is planned once the game fills
  // the monitor (desktop_planned), from the configured render scale and the game's mode list.
  bool desktop = false, desktop_planned = false, desktop_dlss = false;
  float desktop_scale = 1;
  Extent sr_shown{};  // the mode row the game is asked for (Unity's reshaped modes differ from render)
  // Paper white and the highlight ceiling ([hdr] paper_white, peak; 0 = the display's, at most 1000).
  float paper = 203, peak_cap = 0;
  bool stream_sr = false;  // the production DLSS route: a Quiver stream or the desktop
  RenderLayout sr_target = kCanonicalSrLayout;
  bool sr_eval = false;
  bool wide_probe = false, wide_active = false;
  ULONGLONG next_wide_probe = 0;
  bool sr_spatial_hud = false;
  std::atomic<bool> split_client{false};
  Output display;
  bool retired_hdr = false;
  bool failed_to_retire = false;
  DumpRequest dump_next = DumpRequest::none;
  bool dump_world_inputs = false;
  bool dump_sr_inputs = false;
  unsigned last_receipt = 0;
  unsigned dump_receipt = 0;
  uint64_t dump_frame = 0;
  uint64_t dump_sr_frame = 0, dump_sr_generation = 0;
  bool dump_sr_reset = false;
  HudPath dump_hud_path = HudPath::none, sr_hud_path = HudPath::none;
  const char* dump_kind = "none";
  uint64_t generation = 1, number = 0, world_frames = 0, sdr_frames = 0, stock_frames = 0;
  const PresentPath* previous_path = nullptr;
  MovieProbe movie_probe{};
  MovieSource movie_source{};
  FrameKey last_world{};
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> immediate;
  ComPtr<ID3D11DeviceContext1> context;
  ComPtr<ID3DDeviceContextState> isolated;
  ComPtr<ID3D11Texture2D> game;
  ComPtr<ID3D11ShaderResourceView> game_srv;
  FrameKey native_left_key{};
  ComPtr<ID3D11Texture2D> native_left;
  std::array<ComPtr<ID3D11Texture2D>, 2> native_eye_surfaces;
  ComPtr<ID3D11Texture2D> native_backup;
  NativeEyeGraph native_right_graph;
  StereoPair wide_pair;
  StereoStamp wide_pending{};
  uint64_t wide_recorder_serial = 0;
  bool wide_pending_capture = false;
  bool headless_wide = false;
  uint64_t wide_world_frames = 0, wide_movie_frames = 0;
  uint64_t wide_dump_serial = 0;
  ComPtr<ID3D11VertexShader> vs;
  ComPtr<ID3D11PixelShader> world, sdr;
  ComPtr<ID3D11PixelShader> unity_alias;
  SrSurface unity_alias_image;
  FrameKey unity_alias_key{};
  uint64_t unity_alias_frames = 0;
  ComPtr<ID3D11PixelShader> wide_mono;
  ComPtr<ID3D11PixelShader> paper_scaled, stock_scaled;
  ComPtr<ID3D11SamplerState> scale_sampler;
  ComPtr<ID3D11Buffer> constants, scale_size;
  ComPtr<ID3D11RasterizerState> raster;
  ComPtr<ID3D11PixelShader> prefilter, gain_guide, sr_present, sr_spatial_present;
  ComPtr<ID3D11Buffer> sr_constants;
  SrSurface sr_input, sr_gain, sr_output;
  // A full-screen filter in place of the grade copy, and its output-size passes (made on first use).
  FilterChain filters;
  ComPtr<ID3D11PixelShader> fade;
  ComPtr<ID3D11VertexShader> filter_vs;
  ComPtr<ID3D11PixelShader> filter_encode, filter_decode;
  SrSurface filter_code, filter_result, filter_linear;
  uint64_t filter_frames = 0;
  ComPtr<ID3D11ShaderResourceView> sr_hud;
  ComPtr<ID3D11Texture2D> native_hud_snapshot;
  ComPtr<ID3D11ShaderResourceView> native_hud_view;
  uintptr_t native_hud_source = 0;
  uint64_t sr_frames = 0, sr_mirrored = 0, sr_submitted = 0, sr_pending = 0, bootstrap_worlds = 0;
  sr::HdrEvaluation last_sr;
  FrameKey fg_key{};
  HudPath fg_hud_path = HudPath::none;
  uint64_t fg_sources = 0, fg_spatial_sources = 0;
  FgMotion fg_motion;
  SrSurface fg_world, chart_world;
  uint64_t chart_seen = 0, chart_start = 0, fg_chart = 0;
  ComPtr<ID3D11Texture2D> fg_hud;
  ComPtr<ID3D11ShaderResourceView> fg_hud_srv;
  ComPtr<ID3D11PixelShader> fg_export, fg_composite, fg_spatial_composite;
  SrShaderParams fg_params{};

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (id != IID_IUnknown) return E_NOINTERFACE;
    *out = static_cast<IUnknown*>(this);
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG remain = --refs;
    if (!remain) delete this;
    return remain;
  }
};

std::mutex g_owner_mutex;
ComPtr<Carrier> g_owner;
std::atomic<ID3D11DeviceContext*> g_context{nullptr};
// Between the grade and the HUD: full-screen draws may be filters.
std::atomic<bool> g_filters{false};

struct NativeReplay {
  Carrier* owner;
  FrameKey key;
  uint64_t serial;
};
thread_local const NativeReplay* t_native_replay = nullptr;
// The game enumerates modes on the creation thread before it owns a buffer.
thread_local HWND t_headless_startup_window = nullptr;
thread_local HMONITOR t_headless_startup_monitor = nullptr;

template <class T, class Object>
ComPtr<T> get_tag(Object* object, const GUID& tag) {
  IUnknown* found = nullptr;
  UINT size = sizeof(found);
  ComPtr<T> result;
  if (object && SUCCEEDED(object->GetPrivateData(tag, &size, &found)) && size == sizeof(found))
    result.Attach(static_cast<T*>(found));
  return result;
}

ComPtr<Carrier> carrier(IDXGISwapChain* chain) { return configured() ? get_tag<Carrier>(chain, kCarrierTag) : nullptr; }

ComPtr<ID3D11Texture2D> driver_buffer(IDXGISwapChain* chain) {
  ComPtr<ID3D11Texture2D> buffer;
  orig<GetBuffer>(chain, SwapChain_GetBuffer)(chain, 0, IID_PPV_ARGS(&buffer));
  return buffer;
}

bool lab_configured() {
  static const bool enabled = aco::lab_active() && ini_read(L"hdr", L"mono_probe", "0") == "1";
  return enabled;
}

bool lab_stream_geometry() {
  static const bool enabled = lab_configured() && ini_read(L"hdr", L"stream_geometry_probe", "0") == "1";
  return enabled;
}

bool flag_set(const wchar_t* name) {
  wchar_t value[2]{};
  return GetEnvironmentVariableW(name, value, 2) == 1 && value[0] == L'1';
}

bool stream_configured() {
  // Target::Display in quiver-stream-host carries the gamescope display and
  // capture socket. Only the negotiated HDR display sets both HDR flags.
  static const bool enabled = !aco::lab_active() && ini_read(L"hdr", L"stream", "0") == "1" &&
      !aco::display_hint_sbs() && GetEnvironmentVariableW(L"GAMESCOPE_WAYLAND_DISPLAY", nullptr, 0) > 1 &&
      GetEnvironmentVariableW(L"QUIVER_STREAM_CAPTURE_SOCKET", nullptr, 0) > 1 &&
      flag_set(L"ENABLE_GAMESCOPE_WSI") && flag_set(L"PROTON_ENABLE_HDR") && !flag_set(L"DXVK_NO_HDR");
  return enabled;
}

// `[hdr] desktop=1`: native HDR on a local HDR monitor (docs/ANVIL11_HDR.md, "HDR on a desktop
// monitor"). A negotiated Quiver stream and the lab-only probes keep their own routes.
bool desktop_configured() {
  static const bool enabled = ini_read(L"hdr", L"desktop", "0") == "1" && !stream_configured() &&
                              !lab_configured() && !aco::display_hint_sbs();
  return enabled;
}

float ini_nits(const wchar_t* key, float fallback, float low, float high) {
  const auto text = ini_read(L"hdr", key, "");
  char* end = nullptr;
  const float value = text.empty() ? fallback : std::strtof(text.c_str(), &end);
  if (text.empty() || !end || *end || !std::isfinite(value)) return fallback;
  return value == 0 && fallback == 0 ? 0 : std::clamp(value, low, high);
}

// Read once with the carrier. Paper white is where the game's SDR white (and the HUD) lands; the
// peak bounds expanded highlights (0: the display's reported peak, at most 1000 nits).
float paper_white_option() {
  static const float nits = ini_nits(L"paper_white", 203, 80, 500);
  return nits;
}
float peak_option() {
  static const float nits = ini_nits(L"peak", 0, 80, 10000);
  return nits;
}

// The HUD's own white in nits (0: as paper white), as a factor of paper white for the shaders.
const char* hud_scale() {
  static const std::string scale = [] {
    char text[32];
    const float hud = ini_nits(L"hud_white", 0, 80, 500);
    snprintf(text, sizeof(text), "%.4f", desktop_configured() && hud > 0 ? hud / paper_white_option() : 1.0f);
    return std::string(text);
  }();
  return scale.c_str();
}

// How bright the range between paper white and peak is (anvil11_hdr_curve.h). Lower is brighter.
const char* highlight_rolloff() {
  static const char* const value = [] {
    const auto text = ini_read(L"hdr", L"highlights", "standard");
    return text == "soft" ? "4.0" : text == "strong" ? "1.5" : "2.5";
  }();
  return value;
}

const char* env_flag(const wchar_t* name) {
  wchar_t value[8]{};
  const DWORD n = GetEnvironmentVariableW(name, value, 8);
  return !n ? "unset" : n == 1 && value[0] == L'1' ? "1" : n == 1 && value[0] == L'0' ? "0" : "set";
}

bool native_wide_configured() {
  static const bool enabled = lab_configured() && !lab_stream_geometry() &&
      ini_read(L"hdr", L"native_wide_probe", "0") == "1";
  return enabled;
}

bool sr_layout_configured() {
  static const bool enabled = lab_configured() && !lab_stream_geometry() &&
      ini_read(L"hdr", L"sr_layout_probe", "0") == "1";
  return enabled;
}

bool stream_sr_configured() {
  static const bool enabled = (stream_configured() || lab_stream_geometry()) &&
                              ini_read(L"hdr", L"stream_sr", "0") == "1";
  return enabled;
}

bool any_sr_layout_configured() { return sr_layout_configured() || stream_sr_configured() || desktop_configured(); }

bool quiver_wide_configured() {
  static const bool enabled = native_wide_configured() && !sr_layout_configured() && aco::display_hint_sbs() &&
                              ini_read(L"hdr", L"headless_wide_probe", "0") == "1";
  return enabled;
}

bool title_options() {
  const auto& cfg = config();
  const auto stereo_mode = ini_read(L"stereo", L"mode", "off");
  const bool native_wide = native_wide_configured() && !sr_layout_configured() &&
                           (aco::display_hint_sbs() ? quiver_wide_configured()
                                                   : stereo_display::native_full_transport_available()) &&
                           ini_read(L"stereo", L"output", "auto") == "sbs" &&
                           (stereo_mode == "sbs" || stereo_mode == "auto");
  const bool mono = stereo_mode == "off" && !aco::display_hint_sbs() && (!cfg.fg_enabled || fg_configured());
  return !cfg.sr_enabled && cfg.toggle_key == "none" && cfg.fg_toggle_key == "none" &&
         cfg.resolution == "game" && cfg.refresh == "game" && (mono || (native_wide && !cfg.fg_enabled));
}

// The desktop route at startup: stereo, FSR and FSR's frame generation stay SDR-only, so any of them keeps
// the whole session on the normal SDR path (with the reason logged). DLSS and DLSS-G are allowed.
const char* desktop_startup_refusal() {
  const auto& cfg = config();
  if (cfg.fg_enabled && !fg::dlss_g())
    return "the frame generator is FSR 3.1 (SDR-only: use DLSS Frame Generation, or turn frame generation off, for HDR)";
  if (cfg.fg_enabled && !cfg.sr_enabled)
    return "frame generation in HDR needs DLSS or DLAA (turn upscaling on, or frame generation off, for HDR)";
  if (ini_read(L"stereo", L"mode", "off") != "off" || aco::display_hint_sbs())
    return "stereo 3D is on (SDR-only: turn it off for HDR)";
  if (cfg.sr_enabled && !sr::upscaler_dlss())
    return "the upscaler is FSR (HDR upscaling is DLSS-only: DLSS on an NVIDIA GPU, or upscaling off)";
  return nullptr;
}

Extent render_extent(const Carrier& c) { return {c.logical.BufferDesc.Width, c.logical.BufferDesc.Height}; }

// Live checks shared by the readiness and mode-request paths.
bool carrier_options(const Carrier& c) {
  return c.desktop ? ini_read(L"stereo", L"mode", "off") == "off" && !aco::display_hint_sbs() : title_options();
}

float peak_nits(const Carrier& c) {
  const float cap = c.peak_cap > 0 ? c.peak_cap : std::min(c.display.max_nits, kRequestedPeak);
  return std::max(cap, c.paper);
}

// DLAA on the desktop route: NGX evaluates at the native size, without a game mode change.
bool native_eval(const Carrier& c) {
  return c.desktop && c.desktop_planned && c.desktop_dlss && !c.sr_target.split() && !c.split_client.load() &&
         RenderLayout{render_extent(c), c.output} == c.sr_target;
}

bool can_evaluate(const Carrier& c) {
  const bool native = native_eval(c);
  return c.sr_eval && (c.split_client.load() || native) && !c.retired_hdr && c.display.monitor &&
         sr::selected_adapter_vendor() == 0x10de &&
         (native ? sr::stream_hdr_backend_ready(false) : (!c.stream_sr || sr::stream_hdr_backend_ready(true)));
}

// Frame generation on the desktop carrier: DLSS-G on the frames HDR DLSS evaluated, shown by the present thread.
bool threaded_fg(const Carrier& c) {
  return c.desktop && !c.retired_hdr && c.desktop_dlss && c.fg_export && fg::switched_on() && fg::dlss_g();
}

// What the finished frame is drawn into: the present thread's texture while it shows this carrier's frames,
// else the swapchain's buffer. Also when no frame is generated (menus, movies), so the order stays right.
ComPtr<ID3D11Texture2D> present_target(IDXGISwapChain* chain, const Carrier& c) {
  sr::InternalScope internal;
  ComPtr<ID3D11Texture2D> target;
  if (threaded_fg(c)) target.Attach(aco::fg12_ensure_proxy(chain));
  if (target) return target;
  aco::fg12_drop_proxy(chain);
  return driver_buffer(chain);
}

bool wants_fg(const Carrier& c) {
  const auto& cfg = config();
  if (c.desktop) return threaded_fg(c);
  if (!cfg.fg_enabled) return false;
  if (!c.stream_mono) return cfg.fg_hudless;
  if (c.stream_sr && stream_fg_mode(c.sr_target, cfg.fg_count, cfg.fg_hudless)) return true;
  if (c.stream_sr) {
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true))
      ACO_LOG("hdr: stream FG needs 1920x1080, fixed 2x and the pre-HUD scene (count=%d, hudless=%d); presenting real HDR",
              cfg.fg_count, cfg.fg_hudless);
  }
  return false;
}

void setup_hdr_hud(Carrier& c) {
  // The output-size HUD mirror serves a split. DLAA's native HUD is already at the output size.
  if (c.split_client.load() && can_evaluate(c)) {
    std::lock_guard lock(g_owner_mutex);
    if (g_owner.Get() != &c) return;
    const auto render = render_extent(c);
    hud::begin_frame(c.immediate.Get(), c.generation, c.number, render.width, render.height,
                     c.output.width, c.output.height);
  }
}

void end_hdr_hud(Carrier& c) {
  std::lock_guard lock(g_owner_mutex);
  if (g_owner.Get() == &c) hud::end_owner(c.immediate.Get());
}

bool desktop_window(HWND window, UINT width, UINT height, bool startup = false) {
  const auto& title = profile();
  const bool placeholder = startup && width != 0 && height != 0 &&
                           width == title.hdr_startup_width && height == title.hdr_startup_height;
  if ((width != kWidth || height != kHeight) && !placeholder) return false;
  if (!stereo_display::game_window(window)) return false;
  sr::InternalScope internal;
  MONITORINFO desktop{sizeof(desktop)};
  if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONULL), &desktop) ||
      desktop.rcMonitor.right - desktop.rcMonitor.left != kWidth ||
      desktop.rcMonitor.bottom - desktop.rcMonitor.top != kHeight)
    return false;
  if (startup) return true;
  RECT client{};
  return coordinates::monitor_filling_client(window, &client);
}

RenderLayout stream_sr_display(HWND window, bool startup, unsigned* refresh = nullptr) {
  if (refresh) *refresh = 0;
  if (!stereo_display::game_window(window)) return {};
  sr::InternalScope internal;
  RECT client{};
  if (!startup && !coordinates::monitor_filling_client(window, &client)) return {};
  MONITORINFOEXW monitor{};
  monitor.cbSize = sizeof(monitor);
  if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONULL), reinterpret_cast<MONITORINFO*>(&monitor)))
    return {};
  DEVMODEW mode{};
  mode.dmSize = sizeof(mode);
  const auto& bounds = monitor.rcMonitor;
  if (!EnumDisplaySettingsW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &mode) ||
      int64_t(mode.dmPelsWidth) != int64_t(bounds.right) - bounds.left ||
      int64_t(mode.dmPelsHeight) != int64_t(bounds.bottom) - bounds.top) return {};
  static const bool gaslight_phone = !profile().mode_shape &&
      (stream_configured() || (lab_stream_geometry() && ini_read(L"hdr", L"stream_sr_phone_probe", "0") == "1"));
  const auto layout = stream_sr_layout({mode.dmPelsWidth, mode.dmPelsHeight}, mode.dmDisplayFrequency, gaslight_phone);
  if (refresh && layout.split()) *refresh = mode.dmDisplayFrequency;
  return layout;
}

Extent quiver_eye(HWND window, Extent requested, bool startup) {
  if (!quiver_wide_configured() || !stereo_display::game_window(window)) return {};
  sr::InternalScope internal;
  MONITORINFO monitor{sizeof(monitor)};
  if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONULL), &monitor)) return {};
  WINDOWINFO info{sizeof(info)};
  if (!startup && (!GetWindowInfo(window, &info) || !EqualRect(&info.rcClient, &monitor.rcMonitor))) return {};
  const auto& m = monitor.rcMonitor;
  const Extent extent{UINT(m.right - m.left), UINT(m.bottom - m.top)};
  if (!sr::packed_stream_client(extent.width, extent.height)) return {};
  const auto& title = profile();
  return headless_eye_extent(requested, extent, startup ? Extent{title.hdr_startup_width, title.hdr_startup_height} : Extent{});
}

Extent quiver_mono(HWND window, Extent requested, bool startup) {
  if (!stereo_display::game_window(window)) return {};
  sr::InternalScope internal;
  MONITORINFO monitor{sizeof(monitor)};
  if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONULL), &monitor)) return {};
  const auto& rect = monitor.rcMonitor;
  const Extent actual{UINT(rect.right - rect.left), UINT(rect.bottom - rect.top)};
  RECT client{};
  if (!startup && !coordinates::monitor_filling_client(window, &client)) return {};

  // Unity's catalog can give the native phone mode an engine-compatible
  // alias. Reuse the ordinary mode mapping solely when it resolves to
  // this monitor. An unmapped request is never guessed from its aspect.
  if (requested != actual && profile().mode_shape) {
    auto mapped = requested;
    if (sr::real_mode(&mapped.width, &mapped.height) && mapped == actual) requested = mapped;
  }
  const auto& title = profile();
  return mono_stream_extent(requested, actual, startup, {title.hdr_startup_width, title.hdr_startup_height});
}

// The game's window on a desktop HDR monitor: after startup its client fills the monitor and the
// requested buffer is the monitor's size. The monitor's actual mode is the output.
Extent desktop_monitor(HWND window) {
  sr::InternalScope internal;
  MONITORINFO monitor{sizeof(monitor)};
  if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONULL), &monitor)) return {};
  const auto& rect = monitor.rcMonitor;
  return {UINT(rect.right - rect.left), UINT(rect.bottom - rect.top)};
}

Extent desktop_mono(HWND window, Extent requested, bool startup) {
  if (!stereo_display::game_window(window)) return {};
  const auto monitor = desktop_monitor(window);
  sr::InternalScope internal;
  RECT client{};
  if (!startup && !coordinates::monitor_filling_client(window, &client)) return {};
  return desktop_extent(requested, monitor, startup);
}

// The desktop DLSS target while the game still fills a monitor of the planned size.
RenderLayout desktop_sr_display(const Carrier& c, HWND window, unsigned* refresh) {
  if (refresh) *refresh = 0;
  if (!c.desktop_planned || !stereo_display::game_window(window)) return {};
  sr::InternalScope internal;
  RECT client{};
  if (!coordinates::monitor_filling_client(window, &client)) return {};
  MONITORINFOEXW monitor{};
  monitor.cbSize = sizeof(monitor);
  if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONULL), reinterpret_cast<MONITORINFO*>(&monitor)))
    return {};
  DEVMODEW mode{};
  mode.dmSize = sizeof(mode);
  const auto& bounds = monitor.rcMonitor;
  if (!EnumDisplaySettingsW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &mode) ||
      int64_t(mode.dmPelsWidth) != int64_t(bounds.right) - bounds.left ||
      int64_t(mode.dmPelsHeight) != int64_t(bounds.bottom) - bounds.top ||
      Extent{mode.dmPelsWidth, mode.dmPelsHeight} != c.sr_target.output)
    return {};
  if (refresh) *refresh = mode.dmDisplayFrequency;
  return c.sr_target;
}

RenderLayout sr_display(const Carrier& c, HWND window, bool startup, unsigned* refresh) {
  return c.desktop ? desktop_sr_display(c, window, refresh) : stream_sr_display(window, startup, refresh);
}

bool carrier_window(const Carrier& c, Extent eye, bool startup = false) {
  if (c.stream_mono) return quiver_mono(c.window, eye, startup) == eye;
  if (c.desktop) return desktop_mono(c.window, eye, startup) == eye;
  return c.headless_wide ? quiver_eye(c.window, eye, startup) == eye
                         : desktop_window(c.window, eye.width, eye.height, startup);
}

bool desktop_output(ID3D11Device* device, HWND window, bool report = false) {
  const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONULL);
  if (!monitor) return false;
  ComPtr<IDXGIDevice> dxgi;
  ComPtr<IDXGIAdapter> adapter;
  if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) || FAILED(dxgi->GetAdapter(&adapter))) return false;
  for (UINT index = 0; ; ++index) {
    ComPtr<IDXGIOutput> output;
    if (FAILED(adapter->EnumOutputs(index, &output))) return false;
    DXGI_OUTPUT_DESC1 caps{};
    if (query_hdr_display(output.Get(), caps) && caps.Monitor == monitor && caps.MaxLuminance > kPaperWhite)
      return true;
    if (!report) continue;
    // What DXGI says about each output: the reason a desktop launch stays SDR.
    ComPtr<IDXGIOutput6> described;
    caps = {};
    if (SUCCEEDED(output.As(&described)) && SUCCEEDED(described->GetDesc1(&caps)))
      ACO_LOG("hdr: output %u%s: colour space %u (12 = HDR10/PQ), %u bits, peak %.1f nits, attached=%d",
              index, caps.Monitor == monitor ? " (the game's monitor)" : "", UINT(caps.ColorSpace),
              caps.BitsPerColor, caps.MaxLuminance, caps.AttachedToDesktop);
    else
      ACO_LOG("hdr: output %u: IDXGIOutput6::GetDesc1 unavailable", index);
  }
}

ComPtr<ID3DBlob> compile(const char* source, const char* entry, const char* profile) {
  using Compiler = decltype(&D3DCompile);
  static const auto fn = [] {
    const HMODULE module = LoadLibraryW(L"d3dcompiler_47.dll");
    return module ? reinterpret_cast<Compiler>(reinterpret_cast<void*>(GetProcAddress(module, "D3DCompile"))) : nullptr;
  }();
  const D3D_SHADER_MACRO macros[]{{"HIGHLIGHT_ROLLOFF", highlight_rolloff()}, {"HUD_SCALE", hud_scale()}, {nullptr, nullptr}};
  ComPtr<ID3DBlob> code, diagnostics;
  if (fn && FAILED(fn(source, std::strlen(source), nullptr, macros, nullptr, entry, profile, 0, 0, &code, &diagnostics))) {
    if (diagnostics) ACO_LOG("hdr: compile %s: %s", entry, static_cast<const char*>(diagnostics->GetBufferPointer()));
    return {};
  }
  return code;
}

bool game_image(Carrier& c, UINT width, UINT height, DXGI_FORMAT format,
                ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11ShaderResourceView>& srv) {
  D3D11_TEXTURE2D_DESC d{};
  d.Width = width;
  d.Height = height;
  d.Format = format;
  d.ArraySize = d.MipLevels = d.SampleDesc.Count = 1;
  d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  return SUCCEEDED(c.device->CreateTexture2D(&d, nullptr, &tex)) &&
         SUCCEEDED(c.device->CreateShaderResourceView(tex.Get(), nullptr, &srv));
}

bool programs(Carrier& c) {
  ComPtr<ID3D11Device1> device;
  c.device->GetImmediateContext(&c.immediate);
  const D3D_FEATURE_LEVEL fl = c.device->GetFeatureLevel();
  if (FAILED(c.device.As(&device)) || FAILED(c.immediate.As(&c.context)) ||
      FAILED(device->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr, &c.isolated)))
    return false;
  const auto vertex = compile(kVertex, "fullScreenVS", "vs_5_0");
  const auto world = compile(kComposeShader, "composeWorld", "ps_5_0");
  const auto sdr = compile(kComposeShader, "paperWhiteOnly", "ps_5_0");
  if (!vertex || !world || !sdr ||
      FAILED(device->CreateVertexShader(vertex->GetBufferPointer(), vertex->GetBufferSize(), nullptr, &c.vs)) ||
      FAILED(device->CreatePixelShader(world->GetBufferPointer(), world->GetBufferSize(), nullptr, &c.world)) ||
      FAILED(device->CreatePixelShader(sdr->GetBufferPointer(), sdr->GetBufferSize(), nullptr, &c.sdr)))
    return false;
  if (c.stream_mono && profile().scene_fit) {
    const auto alias = compile(kComposeShader, "composeUnityAlias", "ps_5_0");
    if (!alias || FAILED(device->CreatePixelShader(alias->GetBufferPointer(), alias->GetBufferSize(), nullptr,
                                                    &c.unity_alias)))
      ACO_LOG("hdr: Unity phone alias shader unavailable; keeping paper-white fallback");
  }
  D3D11_RASTERIZER_DESC raster{};
  raster.FillMode = D3D11_FILL_SOLID;
  raster.CullMode = D3D11_CULL_NONE;
  raster.DepthClipEnable = TRUE;
  D3D11_BUFFER_DESC constants{16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
  return SUCCEEDED(device->CreateRasterizerState(&raster, &c.raster)) &&
         SUCCEEDED(device->CreateBuffer(&constants, nullptr, &c.constants));
}

bool layout_programs(Carrier& c) {
  const std::string source = std::string(kComposeShader) + kScaleShader;
  const auto paper = compile(source.c_str(), "paperWhiteScaled", "ps_5_0");
  const auto stock = compile(source.c_str(), "stockScaled", "ps_5_0");
  if (!paper || !stock ||
      FAILED(c.device->CreatePixelShader(paper->GetBufferPointer(), paper->GetBufferSize(), nullptr, &c.paper_scaled)) ||
      FAILED(c.device->CreatePixelShader(stock->GetBufferPointer(), stock->GetBufferSize(), nullptr, &c.stock_scaled)))
    return false;
  D3D11_SAMPLER_DESC sampler{};
  sampler.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
  sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampler.MaxAnisotropy = 1;
  sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
  sampler.MaxLOD = D3D11_FLOAT32_MAX;
  D3D11_BUFFER_DESC size{16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
  return SUCCEEDED(c.device->CreateSamplerState(&sampler, &c.scale_sampler)) &&
         SUCCEEDED(c.device->CreateBuffer(&size, nullptr, &c.scale_size));
}

bool filter_programs(Carrier& c) {
  const auto vertex = compile(kFilterVertex, "filterVS", "vs_5_0");
  const auto fade = compile(kFadeFilter, "main", "ps_5_0");
  return vertex && fade &&
         SUCCEEDED(c.device->CreateVertexShader(vertex->GetBufferPointer(), vertex->GetBufferSize(), nullptr, &c.filter_vs)) &&
         SUCCEEDED(c.device->CreatePixelShader(fade->GetBufferPointer(), fade->GetBufferSize(), nullptr, &c.fade));
}

bool sr_programs(Carrier& c) {
  const auto make = [&](const char* entry, ComPtr<ID3D11PixelShader>& shader) {
    const auto code = compile(kSrSceneShaders, entry, "ps_5_0");
    return code && SUCCEEDED(c.device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader));
  };
  const D3D11_BUFFER_DESC constants{sizeof(SrShaderParams), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
  if (c.desktop) {
    if (!make("worldScRgb", c.fg_export)) ACO_LOG("hdr: FG scene shader unavailable; no frame generation in HDR");
  } else if (c.sr_target == kCanonicalSrLayout && fg_configured() &&
      (!make("worldScRgb", c.fg_export) || !make("generatedScRgb", c.fg_composite) ||
       (c.sr_spatial_hud && !make("generatedSpatialHud", c.fg_spatial_composite))))
    ACO_LOG("hdr: FG composition shaders unavailable; keeping real HDR SR presentation");
  return make("prefilter", c.prefilter) && make("prepareGainGuide", c.gain_guide) &&
         make("presentOutput", c.sr_present) &&
         (!c.sr_spatial_hud || make("presentSpatialHud", c.sr_spatial_present)) &&
         make("encodeForFilter", c.filter_encode) && make("decodeFiltered", c.filter_decode) && filter_programs(c) &&
         SUCCEEDED(c.device->CreateBuffer(&constants, nullptr, &c.sr_constants));
}

bool enable_output(IDXGISwapChain* chain, Carrier& c) {
  const bool first = !c.display.monitor;
  const auto buffer = driver_buffer(chain);
  Negotiation receipt;
  const HRESULT hr = enable_scrgb(chain, buffer.Get(), c.display, &receipt);
  if (first || FAILED(hr))
    ACO_LOG("hdr: GetContainingOutput 0x%08lx GetDesc1 0x%08lx space=%u bits=%u peak=%.1f; "
            "CheckColorSpaceSupport(G10 P709) 0x%08lx flags=0x%x SetColorSpace1 0x%08lx",
            receipt.containing, receipt.describe, UINT(receipt.display_space), receipt.bits, receipt.max_nits,
            receipt.check, receipt.support, receipt.set);
  if (SUCCEEDED(hr) && c.display.max_nits > kPaperWhite &&
      MonitorFromWindow(c.logical.OutputWindow, MONITOR_DEFAULTTONULL) == c.display.monitor)
    return true;
  ACO_LOG("hdr: scRGB negotiation rejected (0x%08lx)", hr);
  c.display = {};
  return false;
}

void invalidate_wide_pair(Carrier& c) {
  c.wide_pair.invalidate();
  c.wide_pending = {};
  c.wide_recorder_serial = 0;
  c.wide_pending_capture = false;
}

void fresh_frame(Carrier& c) {
  c.begin({c.generation, ++c.number}, reinterpret_cast<uintptr_t>(c.game.Get()));
  c.unity_alias_key = {};
  c.movie_source = {};
  g_filters = false;
  c.movie_probe.count = 0;
  c.movie_probe.armed = c.dump_next == DumpRequest::movie && profile().scene_fit && !c.wide_active;
  c.native_left.Reset();
  c.native_left_key = {};
  c.sr_hud.Reset();
  c.native_hud_source = 0;
}

HRESULT driver_resize(IDXGISwapChain* chain, const Carrier& c, UINT width, UINT height, DXGI_FORMAT format) {
  aco::fg12_drop_proxy(chain);
  return orig<Resize>(chain, SwapChain_ResizeBuffers)(chain, 2, width, height, format, c.logical.Flags);
}

bool retire_hdr(IDXGISwapChain* chain, Carrier& c) {
  if (c.sr_eval) sr::suspend_hdr_evaluation(chain, c.generation);  // split or DLAA
  if (c.sr_eval && c.split_client.load()) end_hdr_hud(c);
  c.display = {};
  invalidate_wide_pair(c);
  if (c.retired_hdr) return true;
  const auto& d = c.logical.BufferDesc;
  const auto fallback = c.headless_wide && d.Format == kSdr && carrier_window(c, c.output, c.number <= 120)
      ? kNativeSbsOutput : c.output;
  const auto hr = driver_resize(chain, c, fallback.width, fallback.height, d.Format);
  if (FAILED(hr)) {
    if (!c.failed_to_retire)
      ACO_LOG("hdr: native SDR carrier resize failed (0x%08lx); using the SDR image at paper white", hr);
    c.failed_to_retire = true;
    return false;
  }
  ComPtr<IDXGISwapChain3> v3;
  if (SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&v3))))
    v3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
  c.retired_hdr = true;
  c.wide_active = false;
  ++c.generation;
  fresh_frame(c);
  ACO_LOG("hdr: restored native RGBA8 presentation");
  return true;
}

template <class View>
ComPtr<ID3D11Texture2D> texture(View* view) {
  ComPtr<ID3D11Texture2D> result;
  if (!view) return result;
  ComPtr<ID3D11Resource> resource;
  view->GetResource(&resource);
  resource.As(&result);
  return result;
}

bool shape(ID3D11Texture2D* tex, DXGI_FORMAT format, UINT width, UINT height, UINT samples = 1) {
  if (!tex) return false;
  D3D11_TEXTURE2D_DESC d{};
  tex->GetDesc(&d);
  return d.Format == format && d.Width == width && d.Height == height && d.ArraySize == 1 && d.MipLevels == 1 &&
         d.SampleDesc.Count == samples;
}

bool same_output_buffer(const Carrier& c, ID3D11Texture2D* buffer, Extent extent, DXGI_FORMAT format) {
  if (!shape(buffer, format, extent.width, extent.height)) return false;
  D3D11_TEXTURE2D_DESC desc{};
  buffer->GetDesc(&desc);
  if (desc.SampleDesc.Quality || desc.Usage != D3D11_USAGE_DEFAULT || !(desc.BindFlags & D3D11_BIND_RENDER_TARGET))
    return false;
  ComPtr<ID3D11Device> device;
  buffer->GetDevice(&device);
  return device == c.device;
}

bool reusable_output(IDXGISwapChain* chain, const Carrier& c, Extent extent, DXGI_FORMAT format, UINT flags) {
  if (c.output != extent && !(c.headless_wide && extent == kNativeSbsOutput)) return false;
  ComPtr<IDXGISwapChain1> native;
  if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&native)))) return false;
  DXGI_SWAP_CHAIN_DESC1 desc{};
  if (FAILED(orig<GetDesc1>(native.Get(), SwapChain1_GetDesc1)(native.Get(), &desc)) ||
      desc.Width != extent.width || desc.Height != extent.height || desc.Format != format || desc.Flags != flags ||
      desc.BufferCount != 2 || desc.SwapEffect != DXGI_SWAP_EFFECT_FLIP_DISCARD ||
      desc.SampleDesc.Count != 1 || desc.SampleDesc.Quality)
    return false;
  return same_output_buffer(c, driver_buffer(chain).Get(), extent, format);
}

bool whole_sdr_view(ID3D11RenderTargetView* target) {
  D3D11_RENDER_TARGET_VIEW_DESC view{};
  target->GetDesc(&view);
  return view.Format == kSdr &&
         ((view.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D && view.Texture2D.MipSlice == 0) ||
          (view.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY && view.Texture2DArray.MipSlice == 0 &&
           view.Texture2DArray.FirstArraySlice == 0 && view.Texture2DArray.ArraySize == 1));
}

bool typed_input(ID3D11ShaderResourceView* view, DXGI_FORMAT format, D3D11_SRV_DIMENSION dimension) {
  if (!view) return false;
  D3D11_SHADER_RESOURCE_VIEW_DESC d{};
  view->GetDesc(&d);
  return d.Format == format && d.ViewDimension == dimension;
}

bool sdr_2d_mip_zero(ID3D11ShaderResourceView* view) {
  if (!typed_input(view, kSdr, D3D11_SRV_DIMENSION_TEXTURE2D)) return false;
  D3D11_SHADER_RESOURCE_VIEW_DESC d{};
  view->GetDesc(&d);
  return d.Texture2D.MostDetailedMip == 0;
}

enum class BlendMode { opaque, premultiplied, authored };

bool blend_matches(ID3D11DeviceContext* context, BlendMode mode) {
  ComPtr<ID3D11BlendState> blend;
  UINT mask = 0;
  context->OMGetBlendState(&blend, nullptr, &mask);
  if (!(mask & 1)) return false;
  if (!blend) return mode != BlendMode::premultiplied;
  D3D11_BLEND_DESC state{};
  blend->GetDesc(&state);
  const auto& rt = state.RenderTarget[0];
  if (state.AlphaToCoverageEnable || rt.RenderTargetWriteMask != D3D11_COLOR_WRITE_ENABLE_ALL) return false;
  if (mode == BlendMode::authored) return true;
  if (mode == BlendMode::opaque) return !rt.BlendEnable;
  return rt.BlendEnable && rt.SrcBlend == D3D11_BLEND_ONE && rt.DestBlend == D3D11_BLEND_INV_SRC_ALPHA &&
         rt.BlendOp == D3D11_BLEND_OP_ADD;
}

bool full_scissor(ID3D11DeviceContext* context, UINT width, UINT height) {
  ComPtr<ID3D11RasterizerState> state;
  context->RSGetState(&state);
  D3D11_RASTERIZER_DESC draw{};
  if (state) state->GetDesc(&draw);
  if (!draw.ScissorEnable) return true;
  D3D11_RECT rect{};
  UINT n = 0;
  context->RSGetScissorRects(&n, nullptr);
  if (n != 1) return false;
  context->RSGetScissorRects(&n, &rect);
  return n == 1 && rect.left <= 0 && rect.top <= 0 && rect.right >= LONG(width) && rect.bottom >= LONG(height);
}

bool full_view(ID3D11DeviceContext* context, UINT width, UINT height, bool exact = false) {
  UINT n = 1;
  if (exact) {
    context->RSGetViewports(&n, nullptr);
    if (n != 1) return false;
  }
  D3D11_VIEWPORT vp{};
  context->RSGetViewports(&n, &vp);
  return n == 1 && vp.TopLeftX == 0 && vp.TopLeftY == 0 && vp.Width == float(width) &&
         vp.Height == float(height) && (!exact || (vp.MinDepth == 0 && vp.MaxDepth == 1)) &&
         full_scissor(context, width, height);
}

template <class View, class Desc>
MovieTexture movie_texture(View* view, Desc desc) {
  const auto resource = texture(view);
  if (!resource) return {};
  D3D11_TEXTURE2D_DESC texture_desc{};
  resource->GetDesc(&texture_desc);
  view->GetDesc(&desc);
  return {resource.Get(), texture_desc.Width, texture_desc.Height,
          UINT(texture_desc.Format), UINT(desc.Format), UINT(desc.ViewDimension)};
}

MovieDraw* observe_movie_draw(Carrier& c, ID3D11DeviceContext* context, bool bink, uint64_t vertex, UINT vertices) {
  auto& probe = c.movie_probe;
  if (!probe.armed) return nullptr;
  const auto index = probe.count++;
  if (index >= probe.draws.size()) return nullptr;
  auto& draw = probe.draws[index];
  draw = {};
  draw.pass = bink ? "bink" : "copy";
  draw.vertex = vertex;
  draw.vertices = vertices;

  ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
  ComPtr<ID3D11DepthStencilView> depth;
  context->OMGetRenderTargets(UINT(std::size(targets)), targets, &depth);
  draw.depth = depth != nullptr;
  for (UINT i = 0; i < std::size(targets); ++i) {
    ComPtr<ID3D11RenderTargetView> target;
    target.Attach(targets[i]);
    if (!i) draw.target = movie_texture(target.Get(), D3D11_RENDER_TARGET_VIEW_DESC{});
    else draw.extra_target |= target != nullptr;
  }
  ID3D11ShaderResourceView* sources[4]{};
  context->PSGetShaderResources(0, bink ? UINT(std::size(sources)) : 1, sources);
  for (UINT i = 0; i < std::size(sources); ++i) {
    ComPtr<ID3D11ShaderResourceView> source;
    source.Attach(sources[i]);
    draw.sources[i] = movie_texture(source.Get(), D3D11_SHADER_RESOURCE_VIEW_DESC{});
  }

  D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
  D3D11_RECT scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
  draw.viewport_count = UINT(std::size(viewports));
  draw.scissor_count = UINT(std::size(scissors));
  context->RSGetViewports(&draw.viewport_count, viewports);
  context->RSGetScissorRects(&draw.scissor_count, scissors);
  draw.viewport = viewports[0];
  draw.scissor = scissors[0];
  ComPtr<ID3D11RasterizerState> rasterizer;
  context->RSGetState(&rasterizer);
  D3D11_RASTERIZER_DESC raster{};
  if (rasterizer) rasterizer->GetDesc(&raster);
  draw.scissor_enabled = raster.ScissorEnable;
  ComPtr<ID3D11BlendState> blend;
  context->OMGetBlendState(&blend, nullptr, nullptr);
  if (blend) {
    D3D11_BLEND_DESC desc{};
    blend->GetDesc(&desc);
    draw.blend = desc.RenderTarget[0];
  }
  return &draw;
}

void report_movie_probe(const Carrier& c) {
  const auto& probe = c.movie_probe;
  const auto n = std::min<UINT>(probe.count, UINT(probe.draws.size()));
  const auto& d = c.logical.BufferDesc;
  ACO_LOG("hdr: movie probe frame=%llu generation=%llu logical=%p %ux%u output=%ux%u draws=%u/%u",
          static_cast<unsigned long long>(c.number), static_cast<unsigned long long>(c.generation),
          c.game.Get(), d.Width, d.Height, c.output.width, c.output.height, n, probe.count);
  for (UINT i = 0; i < n; ++i) {
    const auto& draw = probe.draws[i];
    const auto& v = draw.viewport;
    const auto& s = draw.scissor;
    const auto& t = draw.target;
    const auto& b = draw.blend;
    ACO_LOG("hdr: movie probe draw=%u %s VS=%016llx vertices=%u corrected=%d "
            "vp=%u %.2f,%.2f %.2fx%.2f [%g,%g] scissor=%d/%u [%ld,%ld,%ld,%ld] "
            "rt0=%p %ux%u format=%u/%u dim=%u depth=%d extra-rt=%d blend=%d rgb=%d/%d/%d alpha=%d/%d/%d mask=%u",
            i, draw.pass, static_cast<unsigned long long>(draw.vertex), draw.vertices, draw.corrected,
            draw.viewport_count, v.TopLeftX, v.TopLeftY, v.Width, v.Height, v.MinDepth, v.MaxDepth,
            draw.scissor_enabled, draw.scissor_count, s.left, s.top, s.right, s.bottom,
            t.identity, t.width, t.height, t.format, t.view_format, t.dimension, draw.depth, draw.extra_target,
            b.BlendEnable, b.SrcBlend, b.DestBlend, b.BlendOp, b.SrcBlendAlpha, b.DestBlendAlpha, b.BlendOpAlpha,
            UINT(b.RenderTargetWriteMask));
    for (UINT slot = 0; slot < draw.sources.size(); ++slot) {
      const auto& input = draw.sources[slot];
      if (input.identity)
        ACO_LOG("hdr: movie probe draw=%u t%u=%p %ux%u format=%u/%u dim=%u", i, slot,
                input.identity, input.width, input.height, input.format, input.view_format, input.dimension);
    }
  }
}

ComPtr<ID3D11RenderTargetView> sole_color_target(ID3D11DeviceContext* context) {
  ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
  ComPtr<ID3D11DepthStencilView> depth;
  context->OMGetRenderTargets(UINT(std::size(targets)), targets, &depth);
  ComPtr<ID3D11RenderTargetView> target;
  target.Attach(targets[0]);
  bool sole = target && !depth;
  for (size_t i = 1; i < std::size(targets); ++i) {
    if (targets[i]) {
      sole = false;
      targets[i]->Release();
    }
  }
  if (!sole) target.Reset();
  return target;
}

bool unity_hdr_split(const Carrier& c) {
  return c.split_client.load() && RenderLayout{render_extent(c), c.output} == c.sr_target;
}

bool mono_carrier(const Carrier& c) { return c.stream_mono || c.desktop; }

MovieSource unity_bink_source(const Carrier& c, ID3D11DeviceContext* context) {
  if (!profile().scene_fit || c.wide_active || c.retired_hdr || !c.logical.Windowed || !c.frame.key.frame ||
      !(unity_hdr_split(c) || mono_carrier(c)) || !blend_matches(context, BlendMode::authored))
    return {};

  const auto target = sole_color_target(context);
  const auto source = texture(target.Get());
  if (!shape(source.Get(), kSdr, kWidth, kHeight) || source == c.game || !whole_sdr_view(target.Get()))
    return {};
  D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
  UINT count = UINT(std::size(viewports));
  context->RSGetViewports(&count, viewports);
  const auto& view = viewports[0];
  if (!count || view.TopLeftX != 0 || view.TopLeftY != 0 || view.Width != kWidth || view.Height != kHeight ||
      view.MinDepth != 0 || view.MaxDepth != 1 || !full_scissor(context, kWidth, kHeight))
    return {};
  // The exact Bink vertex shader spans clip space. Its only constant changes UV orientation.
  ComPtr<ID3D11GeometryShader> geometry;
  context->GSGetShader(&geometry, nullptr, nullptr);
  if (geometry) return {};

  ID3D11ShaderResourceView* raw[4]{};
  context->PSGetShaderResources(0, UINT(std::size(raw)), raw);
  std::array<ComPtr<ID3D11ShaderResourceView>, std::size(raw)> planes;
  for (size_t i = 0; i < planes.size(); ++i) planes[i].Attach(raw[i]);
  constexpr DXGI_FORMAT formats[]{DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UNORM,
                                  DXGI_FORMAT_B8G8R8A8_UNORM};
  constexpr Extent extents[]{kLayoutOutput, {kWidth / 2, kHeight / 2}, {kWidth / 2, kHeight / 2}, {4, 4}};
  for (size_t i = 0; i < planes.size(); ++i) {
    if (!typed_input(raw[i], formats[i], D3D11_SRV_DIMENSION_TEXTURE2D) ||
        !shape(texture(raw[i]).Get(), formats[i], extents[i].width, extents[i].height))
      return {};
    D3D11_SHADER_RESOURCE_VIEW_DESC plane{};
    planes[i]->GetDesc(&plane);
    if (plane.Texture2D.MostDetailedMip != 0) return {};
  }
  return {c.frame.key, source};
}

bool correct_unity_final_copy(Carrier& c, ID3D11DeviceContext* context, const MovieSource& movie) {
  const auto& desc = c.logical.BufferDesc;
  const auto& cfg = config();
  const auto extent = render_extent(c);
  const bool split = unity_hdr_split(c);
  if (c.retired_hdr || !c.logical.Windowed || (!c.desktop && (cfg.sr_enabled || (cfg.fg_enabled && !fg_configured()))) ||
      (extent != kLayoutOutput && !split && !mono_carrier(c)) ||
      c.frame.game_buffer != reinterpret_cast<uintptr_t>(c.game.Get()))
    return false;

  // Unity r94, r96, r105 and r113 place this final copy in the middle third of the logical buffer.
  D3D11_VIEWPORT original_view{};
  UINT view_count = 0;
  context->RSGetViewports(&view_count, nullptr);
  if (view_count != 1) return false;
  context->RSGetViewports(&view_count, &original_view);
  if (original_view.TopLeftX != float(desc.Width / 3) || original_view.TopLeftY != 0 ||
      original_view.Width != float(desc.Width / 3) || original_view.Height != float(desc.Height) ||
      original_view.MinDepth != 0 || original_view.MaxDepth != 1 || !full_scissor(context, desc.Width, desc.Height))
    return false;

  const auto target = sole_color_target(context);
  const auto destination = texture(target.Get());
  if (destination.Get() != c.game.Get() || !shape(destination.Get(), kSdr, desc.Width, desc.Height)) return false;
  if (!whole_sdr_view(target.Get())) return false;

  ComPtr<ID3D11ShaderResourceView> input;
  context->PSGetShaderResources(0, 1, &input);
  const auto source = texture(input.Get());
  if (source == destination || !typed_input(input.Get(), kSdr, D3D11_SRV_DIMENSION_TEXTURE2D))
    return false;
  const bool stream = mono_carrier(c) && !split && extent == c.output && carrier_window(c, extent);
  if (mono_carrier(c) && !split && !stream) return false;
  const bool same_size = shape(source.Get(), kSdr, desc.Width, desc.Height);
  const bool authored_movie = !same_size && (split || stream) && !c.wide_active &&
      movie.key == c.frame.key && source == movie.texture && shape(source.Get(), kSdr, kWidth, kHeight) &&
      blend_matches(context, BlendMode::opaque);
  if (!same_size && !authored_movie) return false;
  D3D11_SHADER_RESOURCE_VIEW_DESC read{};
  input->GetDesc(&read);
  if (read.Texture2D.MostDetailedMip) return false;

  D3D11_VIEWPORT corrected{0, 0, float(desc.Width), float(desc.Height), 0, 1};
  // A desktop monitor of any shape keeps the movie's 16:9 (Lumière's SDR path does the same).
  if (authored_movie && (stream || c.desktop)) {
    const auto fit = fit_movie(desc.Width, desc.Height, kWidth, kHeight);
    corrected = {fit.x, fit.y, fit.width, fit.height, 0, 1};
    // The movie copy is opaque. Clear the area outside its fitted
    // viewport before the game draws the full-size HUD and subtitles.
    sr::InternalScope internal;
    const float black[4]{0, 0, 0, 1};
    context->ClearRenderTargetView(target.Get(), black);
  }
  const auto set_view = orig<SetViewports>(context, Context_RSSetViewports);
  set_view(context, 1, &corrected);
  orig<Draw>(context, Context_Draw)(context, 6, 0);
  set_view(context, 1, &original_view);
  c.frame.final_copy = {c.frame.key, reinterpret_cast<uintptr_t>(source.Get()), c.frame.game_buffer};
  static std::atomic<bool> logged{false}, movie_logged{false}, stream_movie_logged{false}, stream_copy_logged{false};
  if (authored_movie && (stream || c.desktop) && !stream_movie_logged.exchange(true)) {
    ACO_LOG("hdr: fitted Unity Bink 1920x1080 to %.2fx%.2f@%.2f,%.2f in mono stream %ux%u",
            corrected.Width, corrected.Height, corrected.TopLeftX, corrected.TopLeftY, desc.Width, desc.Height);
  } else if (authored_movie && split && !movie_logged.exchange(true)) {
    ACO_LOG("hdr: corrected Unity Bink final-copy viewport from centered third (1920x1080 source -> 1280x720 logical)");
  } else if (same_size && !(stream ? stream_copy_logged : logged).exchange(true)) {
    ACO_LOG("hdr: corrected Unity final-copy viewport from centered third to %ux%u%s",
            desc.Width, desc.Height, stream ? " (mono stream)" : "");
  }
  return true;
}

bool bound_tonemap_inputs(ID3D11DeviceContext* context, uint64_t shader, UINT w, UINT h) {
  std::array<ComPtr<ID3D11ShaderResourceView>, 11> srvs;
  ID3D11ShaderResourceView* raw[11]{};
  context->PSGetShaderResources(0, 11, raw);
  for (size_t i = 0; i < srvs.size(); ++i) srvs[i].Attach(raw[i]);
  if (!shape(texture(raw[0]).Get(), kHdr, w, h) || !shape(texture(raw[1]).Get(), DXGI_FORMAT_R32_FLOAT, 1, 1) ||
      !shape(texture(raw[2]).Get(), kHdr, w, h) || !typed_input(raw[0], kHdr, D3D11_SRV_DIMENSION_TEXTURE2D) ||
      !typed_input(raw[1], DXGI_FORMAT_R32_FLOAT, D3D11_SRV_DIMENSION_TEXTURE2D) ||
      !typed_input(raw[2], kHdr, D3D11_SRV_DIMENSION_TEXTURE2D))
    return false;
  ComPtr<ID3D11Buffer> camera, film;
  context->PSGetConstantBuffers(2, 1, &camera);
  context->PSGetConstantBuffers(5, 1, &film);
  if (!camera || !film) return false;
  D3D11_BUFFER_DESC camera_desc{}, film_desc{};
  camera->GetDesc(&camera_desc);
  film->GetDesc(&film_desc);
  if (camera_desc.ByteWidth < 576 || film_desc.ByteWidth != (shader == kUnity ? 176 : 208)) return false;
  if (shader == kUnity) return true;
  if (!raw[5] || !shape(texture(raw[10]).Get(), DXGI_FORMAT_R32_FLOAT, 11, 1) ||
      !typed_input(raw[10], DXGI_FORMAT_R32_FLOAT, D3D11_SRV_DIMENSION_TEXTURE2D)) return false;
  ComPtr<ID3D11Resource> adaptation;
  ComPtr<ID3D11Buffer> data;
  raw[5]->GetResource(&adaptation);
  if (FAILED(adaptation.As(&data))) return false;
  D3D11_BUFFER_DESC adaptation_desc{};
  data->GetDesc(&adaptation_desc);
  return (adaptation_desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) &&
         adaptation_desc.StructureByteStride == 36 && adaptation_desc.ByteWidth >= 36;
}

bool shaders_for_tap(Carrier& c, UINT w, UINT h) {
  if (shape(c.linear.Get(), kHdr, w, h) && shape(c.grade.Get(), kSdr, w, h)) return true;
  ComPtr<ID3D11Texture2D> linear, grade;
  ComPtr<ID3D11ShaderResourceView> linear_srv, grade_srv;
  ComPtr<ID3D11RenderTargetView> linear_rtv;
  if (!game_image(c, w, h, kHdr, linear, linear_srv) ||
      FAILED(c.device->CreateRenderTargetView(linear.Get(), nullptr, &linear_rtv)) ||
      !game_image(c, w, h, kSdr, grade, grade_srv))
    return false;
  c.linear = std::move(linear);
  c.linear_srv = std::move(linear_srv);
  c.linear_rtv = std::move(linear_rtv);
  c.grade = std::move(grade);
  c.grade_srv = std::move(grade_srv);
  return true;
}

void record_tonemap(Carrier& c, ID3D11DeviceContext* context, ID3D11PixelShader* ps, ID3D11RenderTargetView* rt,
                    ID3D11DepthStencilView* depth, uintptr_t source, uintptr_t target, uint64_t hash, UINT w, UINT h) {
  if (c.frame.tone.target) {
    c.frame.linear_sidecar = 0;
    return;
  }
  const auto tap = get_tag<ID3D11PixelShader>(ps, kTapTag);
  if (!tap || !bound_tonemap_inputs(context, hash, w, h) || !shaders_for_tap(c, w, h)) return;
  // These titles use a single ordinary render target for the witnessed tone-map draw.
  // Keep native VS/IA, samplers, constants, viewport and raster state. Restore PS/OM
  // before the original draw executes, and never redirect the real SDR tone-map target.
  sr::InternalScope internal;
  context->OMSetRenderTargets(1, c.linear_rtv.GetAddressOf(), depth);
  context->PSSetShader(tap.Get(), nullptr, 0);
  orig<Draw>(context, Context_Draw)(context, 3, 0);
  context->PSSetShader(ps, nullptr, 0);
  context->OMSetRenderTargets(1, &rt, depth);
  c.frame.tone = {c.frame.key, source, target};
  c.frame.linear_sidecar = reinterpret_cast<uintptr_t>(c.linear.Get());
  if (native_eyes_configured()) c.recorder_serial = aco::rec_source_serial();
}

void bind_spatial_scale(Carrier& c, Extent output) {
  const float size[]{float(output.width), float(output.height), 0, 0};
  c.context->UpdateSubresource(c.scale_size.Get(), 0, nullptr, size, 0, 0);
  c.context->PSSetConstantBuffers(1, 1, c.scale_size.GetAddressOf());
  c.context->PSSetSamplers(0, 1, c.scale_sampler.GetAddressOf());
}

bool compose(Carrier& c, ID3D11Texture2D* buffer, bool world, bool stock = false) {
  const bool scaled = c.output != render_extent(c);
  ID3D11PixelShader* pixel = world ? c.world.Get() : c.sdr.Get();
  if (scaled) {
    if (!c.sr_layout || world || RenderLayout{render_extent(c), c.output} != c.sr_target ||
        !same_output_buffer(c, buffer, c.output, stock ? kSdr : kHdr))
      return false;
    pixel = stock ? c.stock_scaled.Get() : c.paper_scaled.Get();
  }
  ComPtr<ID3D11RenderTargetView> target;
  if (!pixel || !buffer || FAILED(c.device->CreateRenderTargetView(buffer, nullptr, &target))) return false;
  auto* context = c.context.Get();
  ComPtr<ID3D10Multithread> mt;
  c.device.As(&mt);
  if (mt) mt->Enter();
  sr::InternalScope internal;
  ComPtr<ID3DDeviceContextState> prior;
  context->SwapDeviceContextState(c.isolated.Get(), &prior);
  const float params[4]{c.paper, peak_nits(c)};
  const D3D11_VIEWPORT viewport{0, 0, float(c.output.width), float(c.output.height), 0, 1};
  context->UpdateSubresource(c.constants.Get(), 0, nullptr, params, 0, 0);
  context->RSSetState(c.raster.Get());
  context->RSSetViewports(1, &viewport);
  context->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
  context->IASetInputLayout(nullptr);
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  context->VSSetShader(c.vs.Get(), nullptr, 0);
  context->PSSetShader(pixel, nullptr, 0);
  context->PSSetConstantBuffers(0, 1, c.constants.GetAddressOf());
  if (scaled) bind_spatial_scale(c, c.output);
  ID3D11ShaderResourceView* sources[]{c.linear_srv.Get(), c.grade_srv.Get(), c.hud_srv.Get(), c.game_srv.Get()};
  context->PSSetShaderResources(0, 4, sources);
  orig<Draw>(context, Context_Draw)(context, 3, 0);
  ID3D11ShaderResourceView* none[4]{};
  context->PSSetShaderResources(0, 4, none);
  context->OMSetRenderTargets(0, nullptr, nullptr);
  context->SwapDeviceContextState(prior.Get(), nullptr);
  if (mt) mt->Leave();
  return true;
}

bool present_stock(Carrier& c, ID3D11Texture2D* physical) {
  if (!physical) return false;
  if (c.output != render_extent(c)) return compose(c, physical, false, true);
  c.context->CopyResource(physical, c.game.Get());
  return true;
}

bool sr_surface(Carrier& c, SrSurface& target, Extent extent, bool uav) {
  if (target.texture) return true;
  SrSurface next;
  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = extent.width;
  desc.Height = extent.height;
  desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
  desc.Format = kHdr;
  desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET |
                   (uav ? D3D11_BIND_UNORDERED_ACCESS : 0);
  if (FAILED(c.device->CreateTexture2D(&desc, nullptr, &next.texture)) ||
      FAILED(c.device->CreateShaderResourceView(next.texture.Get(), nullptr, &next.srv)) ||
      FAILED(c.device->CreateRenderTargetView(next.texture.Get(), nullptr, &next.rtv)))
    return false;
  target = std::move(next);
  return true;
}

bool unity_phone_alias(const Carrier& c) {
  if (!c.unity_alias || c.retired_hdr || !c.logical.Windowed || c.output != kUnityPhoneOutput ||
      render_extent(c) != c.output || Extent{c.display.width, c.display.height} != c.output)
    return false;
  auto native = kUnityPhoneAlias;
  return sr::real_mode(&native.width, &native.height) && native == c.output;
}

bool compose_unity_alias(Carrier& c, ID3D11PixelShader* native_shader, ID3D11RenderTargetView* native_rtv) {
  auto* context = c.context.Get();
  D3D11_PRIMITIVE_TOPOLOGY topology{};
  context->IAGetPrimitiveTopology(&topology);
  ComPtr<ID3D11GeometryShader> geometry;
  context->GSGetShader(&geometry, nullptr, nullptr);
  ComPtr<ID3D11Predicate> predicate;
  BOOL predicate_value = FALSE;
  context->GetPredication(&predicate, &predicate_value);
  if (topology != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST || geometry || predicate ||
      (!blend_matches(context, BlendMode::opaque) && !blend_matches(context, BlendMode::premultiplied)))
    return false;
  ID3D11Buffer* stream_out[D3D11_SO_BUFFER_SLOT_COUNT]{};
  context->SOGetTargets(UINT(std::size(stream_out)), stream_out);
  bool writing_stream = false;
  for (auto* buffer : stream_out) {
    if (!buffer) continue;
    writing_stream = true;
    buffer->Release();
  }
  if (writing_stream || !sr_surface(c, c.unity_alias_image, c.output, false)) return false;

  // Run with the native final quad, UV and raster state, over the same black
  // backdrop. The game still performs the original draw into its RGBA8 image.
  ID3D11ShaderResourceView* native_inputs[3]{};
  context->PSGetShaderResources(0, UINT(std::size(native_inputs)), native_inputs);
  ComPtr<ID3D11Buffer> native_cb;
  UINT first = 0, count = 0;
  context->PSGetConstantBuffers1(0, 1, &native_cb, &first, &count);
  const float params[4]{c.paper, peak_nits(c)};
  const float black[4]{};
  ID3D11ShaderResourceView* sources[]{c.linear_srv.Get(), c.grade_srv.Get(), c.hud_srv.Get()};
  sr::InternalScope internal;
  context->ClearRenderTargetView(c.unity_alias_image.rtv.Get(), black);
  context->UpdateSubresource(c.constants.Get(), 0, nullptr, params, 0, 0);
  context->OMSetRenderTargets(1, c.unity_alias_image.rtv.GetAddressOf(), nullptr);
  context->PSSetShader(c.unity_alias.Get(), nullptr, 0);
  context->PSSetConstantBuffers(0, 1, c.constants.GetAddressOf());
  context->PSSetShaderResources(0, UINT(std::size(sources)), sources);
  orig<Draw>(context, Context_Draw)(context, 6, 0);
  context->PSSetShaderResources(0, UINT(std::size(native_inputs)), native_inputs);
  context->PSSetConstantBuffers1(0, 1, native_cb.GetAddressOf(), &first, &count);
  context->PSSetShader(native_shader, nullptr, 0);
  context->OMSetRenderTargets(1, &native_rtv, nullptr);
  for (auto* view : native_inputs) if (view) view->Release();
  return true;
}

void draw_sr_pass(Carrier& c, ID3D11PixelShader* shader, ID3D11RenderTargetView* target, Extent extent,
                  const SrShaderParams& params, ID3D11ShaderResourceView* const (&inputs)[6],
                  bool spatial_scale = false, const FilterDraw* filter = nullptr) {
  auto* context = c.context.Get();
  ComPtr<ID3D10Multithread> mt;
  c.device.As(&mt);
  if (mt) mt->Enter();
  sr::InternalScope internal;
  ComPtr<ID3DDeviceContextState> saved;
  context->SwapDeviceContextState(c.isolated.Get(), &saved);
  const D3D11_VIEWPORT viewport{0, 0, float(extent.width), float(extent.height), 0, 1};
  context->UpdateSubresource(c.sr_constants.Get(), 0, nullptr, &params, 0, 0);
  context->RSSetState(c.raster.Get());
  context->RSSetViewports(1, &viewport);
  context->OMSetRenderTargets(1, &target, nullptr);
  context->IASetInputLayout(nullptr);
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  context->VSSetShader(c.vs.Get(), nullptr, 0);
  context->PSSetShader(shader, nullptr, 0);
  context->PSSetConstantBuffers(0, 1, c.sr_constants.GetAddressOf());
  context->PSSetShaderResources(0, UINT(std::size(inputs)), inputs);
  if (spatial_scale) bind_spatial_scale(c, extent);
  if (filter) {
    context->VSSetShader(c.filter_vs.Get(), nullptr, 0);
    filter->bind(context);
  }
  orig<Draw>(context, Context_Draw)(context, 3, 0);
  ID3D11ShaderResourceView* none[6]{};
  context->PSSetShaderResources(0, UINT(std::size(none)), none);
  context->OMSetRenderTargets(0, nullptr, nullptr);
  context->SwapDeviceContextState(saved.Get(), nullptr);
  if (mt) mt->Leave();
}

bool snapshot_hud(Carrier& c, ID3D11Texture2D* source, ComPtr<ID3D11Texture2D>& saved,
                  ComPtr<ID3D11ShaderResourceView>& saved_view) {
  if (!source) return false;
  D3D11_TEXTURE2D_DESC original{};
  source->GetDesc(&original);
  ComPtr<ID3D11Device> device;
  source->GetDevice(&device);
  if (device != c.device || original.Usage != D3D11_USAGE_DEFAULT || original.Format != kSdr ||
      original.SampleDesc.Count != 2 || original.ArraySize != 1 || original.MipLevels != 1) return false;
  D3D11_TEXTURE2D_DESC cached{};
  if (saved) saved->GetDesc(&cached);
  if (!saved_view || cached.Width != original.Width || cached.Height != original.Height ||
      cached.SampleDesc.Quality != original.SampleDesc.Quality) {
    ComPtr<ID3D11Texture2D> copy;
    ComPtr<ID3D11ShaderResourceView> view;
    original.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    original.MiscFlags = original.CPUAccessFlags = 0;
    if (FAILED(c.device->CreateTexture2D(&original, nullptr, &copy)) ||
        FAILED(c.device->CreateShaderResourceView(copy.Get(), nullptr, &view)))
      return false;
    saved = std::move(copy);
    saved_view = std::move(view);
  }
  sr::InternalScope internal;
  c.immediate->CopyResource(saved.Get(), source);
  return true;
}

// An explicit lab-only transport stimulus shared by the real presentation and the FG world export.
// The original NGX SR output, scene motion/depth, gain guide and UI are left intact.
// A full-screen draw between the grade and the HUD that isn't a plain copy.
void record_filter(Carrier& c, ID3D11DeviceContext* context, ID3D11PixelShader* ps, ID3D11RenderTargetView* rt,
                   ID3D11DepthStencilView* depth, ID3D11Texture2D* source, uint64_t hash, Extent extent,
                   const DrawReceipt& draw) {
  auto& chain = c.filters;
  const auto tone = c.frame.tone.target, grade = c.frame.grade.target;
  if (chain.key != draw.key || draw.source != chain.head || draw.target != (chain.head == tone ? grade : tone)) return;
  chain.head = draw.target;
  const auto* filter = scene_filter(hash);
  if (filter && !filter->highlights) chain.flat = true;
  static std::array<uint64_t, 16> logged{};
  const auto first = [&] {
    for (auto& seen : logged) {
      if (seen == hash) return false;
      if (!seen) return seen = hash, true;
    }
    return false;
  };
  const auto refuse = [&](const char* why) {
    chain.unknown = true;
    if (first())
      ACO_LOG("hdr: full-screen filter %016llx (%s) %s", static_cast<unsigned long long>(hash),
              filter ? filter->name : "unknown", why);
  };
  if (chain.unknown) return;
  if (!filter) return refuse("after the grade: it stays at the render size");
  if (depth || c.wide_active || native_eyes_configured() || unity_phone_alias(c) || chain.count == FilterChain::kMost ||
      !blend_matches(context, BlendMode::opaque)) return refuse("isn't supported in this mode");
  const bool evaluate = can_evaluate(c);
  // Without DLSS an interface scene keeps the paper-white path.
  if (!evaluate && !filter->highlights) return refuse("is shown at paper white without DLSS");
  if (!chain.draws[chain.count].capture(c.device.Get(), context, *filter, filter->clamps ? c.fade.Get() : ps, extent))
    return refuse("has inputs that this version doesn't know");
  if (!chain.count) {
    sr::InternalScope internal;
    if (!copy_texture(c.device.Get(), context, source, chain.grade, chain.grade_srv)) return refuse("could not be copied");
  }
  ++chain.count;
  if (!evaluate && !filter->clamps) {
    // The world's exposed light goes through the same filter: the highlight gain follows the picture.
    if (!c.frame.linear_sidecar || !shape(c.linear.Get(), kHdr, extent.width, extent.height) ||
        !sr_surface(c, c.filter_linear, extent, false)) return refuse("could not filter the exposed light");
    sr::InternalScope internal;
    ComPtr<ID3D11ShaderResourceView> scene;
    context->PSGetShaderResources(0, 1, &scene);
    context->OMSetRenderTargets(1, c.filter_linear.rtv.GetAddressOf(), nullptr);
    context->PSSetShaderResources(0, 1, c.linear_srv.GetAddressOf());
    orig<Draw>(context, Context_Draw)(context, 3, 0);
    context->PSSetShaderResources(0, 1, scene.GetAddressOf());
    context->OMSetRenderTargets(1, &rt, depth);
    std::swap(c.linear, c.filter_linear.texture);
    std::swap(c.linear_srv, c.filter_linear.srv);
    std::swap(c.linear_rtv, c.filter_linear.rtv);
    c.frame.linear_sidecar = reinterpret_cast<uintptr_t>(c.linear.Get());
  }
  if (evaluate && first())
    ACO_LOG("hdr: the game's %s filter runs at %ux%u after DLSS", filter->name, c.output.width, c.output.height);
  if (draw.target == tone) c.frame.grade_copy = {draw.key, grade, tone};
}

ID3D11ShaderResourceView* chart_world(Carrier& c, uint64_t request) {
  if (request != c.chart_seen) {
    c.chart_seen = request;
    c.chart_start = c.number;
  }
  constexpr UINT tile = 96, count = 5;
  if (c.number - c.chart_start >= 8 || c.output.width < count * tile || c.output.height < tile ||
      !sr_surface(c, c.chart_world, c.output, false)) return c.sr_output.srv.Get();
  const UINT x = (c.output.width - count * tile) / 2, y = (c.output.height - tile) / 2;
  // Exact binary16 multiples of 203 nit paper white: 0.5, 1, 2, 3, 4.
  constexpr uint16_t levels[count] = {0x3800, 0x3c00, 0x4000, 0x4200, 0x4400};
  sr::InternalScope scope;
  c.immediate->CopyResource(c.chart_world.texture.Get(), c.sr_output.texture.Get());
  std::array<uint16_t, tile * tile * 4> data;
  for (UINT i = 0; i < count; ++i) {
    for (size_t j = 0; j < data.size(); j += 4) {
      data[j] = data[j+1] = data[j+2] = levels[i];
      // Same RGB on both halves. The signed game SR image often has zero alpha.
      data[j+3] = j < data.size() / 2 ? 0 : 0x3c00;
    }
    const D3D11_BOX box{x + i * tile, y, 0, x + (i+1) * tile, y + tile, 1};
    c.immediate->UpdateSubresource(c.chart_world.texture.Get(), 0, &box, data.data(), tile * 8, 0);
  }
  c.fg_chart = request;
  return c.chart_world.srv.Get();
}

enum class Reconstruction { none, sr, spatial };

// The game's filter over the reconstructed scene, at the output's size. Null leaves the caller's scene.
ID3D11ShaderResourceView* filtered_scene(Carrier& c, const SrShaderParams& params, ID3D11ShaderResourceView* scene) {
  if (!c.filter_vs || !c.filter_encode || !c.filter_decode || !sr_surface(c, c.filter_code, c.output, false) ||
      !sr_surface(c, c.filter_result, c.output, false)) return nullptr;
  ID3D11ShaderResourceView* encode[6]{nullptr, nullptr, nullptr, scene};
  draw_sr_pass(c, c.filter_encode.Get(), c.filter_code.rtv.Get(), c.output, params, encode);
  auto *from = &c.filter_code, *to = &c.filter_result;
  for (UINT i = 0; i < c.filters.count; ++i, std::swap(from, to)) {
    ID3D11ShaderResourceView* code[6]{from->srv.Get()};
    draw_sr_pass(c, nullptr, to->rtv.Get(), c.output, params, code, false, &c.filters.draws[i]);
  }
  ID3D11ShaderResourceView* decode[6]{nullptr, nullptr, nullptr, from->srv.Get()};
  draw_sr_pass(c, c.filter_decode.Get(), to->rtv.Get(), c.output, params, decode);
  return to->srv.Get();
}

Reconstruction compose_sr(IDXGISwapChain* chain, Carrier& c, ID3D11Texture2D* physical) {
  c.last_sr = {};
  if (!can_evaluate(c) || RenderLayout{render_extent(c), c.output} != c.sr_target ||
      !same_output_buffer(c, physical, c.output, kHdr)) return Reconstruction::none;
  if (frame_path(c.frame, true) != FramePath::hdr_world) {
    c.last_sr.status = "missing signed scene or final copy";
    return Reconstruction::none;
  }
  const bool mirror = c.sr_hud && hud::still_ready(c.immediate.Get(), c.generation, c.number) &&
                      typed_input(c.sr_hud.Get(), kSdr, D3D11_SRV_DIMENSION_TEXTURE2DMS) &&
                      shape(texture(c.sr_hud.Get()).Get(), kSdr, c.output.width, c.output.height, 2);
  const bool spatial = !mirror && c.sr_spatial_hud && c.native_hud_view &&
                       c.native_hud_source && c.native_hud_source == c.frame.hud.source;
  if (!mirror && !spatial) {
    c.last_sr.status = "missing current output HUD";
    return Reconstruction::none;
  }
  const auto render = render_extent(c);
  if (!shape(c.linear.Get(), kHdr, render.width, render.height) || !shape(c.grade.Get(), kSdr, render.width, render.height)) {
    c.last_sr.status = "render-sized color rejected";
    return Reconstruction::none;
  }
  static const float hud_white = float(std::atof(hud_scale()));
  const bool filter = c.filters.active(c.frame.key), flat = c.filters.interface_scene(c.frame.key);
  SrShaderParams params{render.width, render.height, c.output.width, c.output.height, 0, 0, c.paper,
                        flat ? c.paper : peak_nits(c)};
  params.hud_scale = flat ? 1 : hud_white;
  ComPtr<ID3D11RenderTargetView> target;
  if (!valid_sr_shader_params(params) || FAILED(c.device->CreateRenderTargetView(physical, nullptr, &target)) ||
      !sr_surface(c, c.sr_input, render, false) || !sr_surface(c, c.sr_gain, c.output, false) ||
      !sr_surface(c, c.sr_output, c.output, true)) {
    c.last_sr.status = "private HDR surfaces unavailable";
    return Reconstruction::none;
  }
  ID3D11ShaderResourceView* prefilter_inputs[6]{c.linear_srv.Get(), filter ? c.filters.grade_srv.Get() : c.grade_srv.Get()};
  draw_sr_pass(c, c.prefilter.Get(), c.sr_input.rtv.Get(), render, params, prefilter_inputs);
  const bool bootstrap = aco::fg12_bootstrapping() && (c.desktop || (c.sr_target == kCanonicalSrLayout && fg_configured()));
  const bool fg = !bootstrap && c.fg_export && (c.desktop || (mirror ? c.fg_composite : c.fg_spatial_composite)) &&
                  wants_fg(c);
  if (bootstrap) {
    // The D3D12 worker owns the NGX gate. Scale the current FP16 scene
    // spatially so the real frame can still use its normal gain guide and HUD.
    if (!c.stock_scaled || !c.scale_sampler || !c.scale_size)
      return Reconstruction::none;
    ID3D11ShaderResourceView* inputs[6]{nullptr, nullptr, nullptr, c.sr_input.srv.Get()};
    draw_sr_pass(c, c.stock_scaled.Get(), c.sr_output.rtv.Get(), c.output, params, inputs, true);
    c.last_sr.status = "spatial HDR during FG initialization";
  } else if (!sr::evaluate_hdr(chain, c.generation, c.sr_target, c.sr_input.texture.Get(), c.sr_output.texture.Get(),
                               c.last_sr, fg ? &c.fg_motion : nullptr)) {
    return Reconstruction::none;
  }
  // The guide compares the jittered scene with its grade at the output's (unjittered) positions.
  params.render_offset_x = c.last_sr.jitter_x;
  params.render_offset_y = c.last_sr.jitter_y;
  ID3D11ShaderResourceView* guide_inputs[6]{nullptr, c.grade_srv.Get(), c.sr_input.srv.Get()};
  SrShaderParams guide = params;
  if (filter) guide.peak_nits = c.paper;  // no guide through a filter: the HUD's blend base clips at paper white
  draw_sr_pass(c, c.gain_guide.Get(), c.sr_gain.rtv.Get(), c.output, guide, guide_inputs);
  c.fg_chart = 0;
  auto* world = c.sr_output.srv.Get();
  if (filter) {
    if (auto* filtered = filtered_scene(c, params, world)) world = filtered;
    ++c.filter_frames;
  }
  const auto chart = fg ? hdr_fg_capture::chart_request.load(std::memory_order_acquire) : 0;
  if (chart && c.fg_motion.frame && c.fg_motion.frame == c.last_sr.frame) world = chart_world(c, chart);
  else if (c.chart_world.texture) c.chart_world = {};
  auto* overlay = mirror ? c.sr_hud.Get() : c.native_hud_view.Get();
  ID3D11ShaderResourceView* present_inputs[6]{nullptr, nullptr, nullptr, world, c.sr_gain.srv.Get(), overlay};
  draw_sr_pass(c, mirror ? c.sr_present.Get() : c.sr_spatial_present.Get(), target.Get(), c.output, params, present_inputs);
  c.sr_hud_path = mirror ? HudPath::output_mirror : HudPath::spatial_native;
  if (bootstrap) {
    ++c.bootstrap_worlds;
    return Reconstruction::spatial;
  }
  if (fg && c.fg_motion.frame && c.fg_motion.frame == c.last_sr.frame &&
      sr_surface(c, c.fg_world, c.output, false) &&
      (c.desktop || snapshot_hud(c, texture(overlay).Get(), c.fg_hud, c.fg_hud_srv))) {
    ID3D11ShaderResourceView* inputs[6]{nullptr, nullptr, nullptr, world};
    draw_sr_pass(c, c.fg_export.Get(), c.fg_world.rtv.Get(), c.output, params, inputs);
    c.fg_params = params;
    c.fg_key = c.frame.key;
    c.fg_hud_path = c.sr_hud_path;
  }
  ++c.sr_frames;
  c.sr_mirrored += mirror;
  if (c.sr_frames == 1)
    ACO_LOG("hdr: first SR scene rendered %ux%u -> %ux%u in FP16 (HUD=%s, unit exposure, HDR frame %llu)",
            render.width, render.height, c.output.width, c.output.height, hud_name(c.sr_hud_path),
            static_cast<unsigned long long>(c.number));
  return Reconstruction::sr;
}

void capture_spatial_hud(Carrier& c, ID3D11Texture2D* source) {
  c.native_hud_source = c.sr_spatial_hud && snapshot_hud(c, source, c.native_hud_snapshot, c.native_hud_view)
                            ? reinterpret_cast<uintptr_t>(source) : 0;
}

bool dump_image(Carrier& c, ID3D11Texture2D* source, const wchar_t* filename) {
  if (!source) return false;
  D3D11_TEXTURE2D_DESC d{};
  source->GetDesc(&d);
  if (d.Format != kHdr && d.Format != kSdr) return false;
  d.BindFlags = d.MiscFlags = 0;
  d.Usage = D3D11_USAGE_STAGING;
  d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ComPtr<ID3D11Texture2D> stage;
  sr::InternalScope internal;
  if (FAILED(c.device->CreateTexture2D(&d, nullptr, &stage))) return false;
  c.immediate->CopyResource(stage.Get(), source);
  D3D11_MAPPED_SUBRESOURCE mapped{};
  if (FAILED(c.immediate->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
  const auto path = aco::out_dir() + L"\\" + filename;
  bool written = false;
  if (FILE* file = _wfopen(path.c_str(), L"wb")) {
    const UINT header[]{d.Width, d.Height, UINT(d.Format)};
    written = std::fwrite(header, sizeof(header), 1, file) == 1;
    const UINT row = d.Width * (d.Format == kHdr ? 8 : 4);
    for (UINT y = 0; y < d.Height && written; ++y)
      written = std::fwrite(static_cast<const BYTE*>(mapped.pData) + size_t(y) * mapped.RowPitch, row, 1, file) == 1;
    written = std::fclose(file) == 0 && written;
    if (written)
      ACO_LOG("hdr: wrote %ls (%ux%u format %u at frame %llu)", filename, d.Width, d.Height, UINT(d.Format),
              static_cast<unsigned long long>(c.number));
  }
  c.immediate->Unmap(stage.Get(), 0);
  return written;
}

bool dump_sr_overlay(Carrier& c) {
  const auto source = c.sr_hud_path == HudPath::spatial_native ? c.native_hud_snapshot : texture(c.sr_hud.Get());
  if (!source) return false;
  const auto extent = c.sr_hud_path == HudPath::spatial_native ? render_extent(c) : c.output;
  ComPtr<ID3D11Texture2D> resolved;
  ComPtr<ID3D11ShaderResourceView> unused;
  if (!game_image(c, extent.width, extent.height, kSdr, resolved, unused)) return false;
  sr::InternalScope internal;
  c.immediate->ResolveSubresource(resolved.Get(), 0, source.Get(), 0, kSdr);
  return dump_image(c, resolved.Get(), L"hdr-sr-hud-resolved.bin");
}

bool native_eye_frame(IDXGISwapChain* chain, const Carrier& c) {
  const auto& cfg = config();
  const auto requested = stereo_display::requested(chain);
  return c.logical.Windowed && !c.retired_hdr && !c.sr_layout && !c.sr_eval && !cfg.sr_enabled && !cfg.fg_enabled &&
         c.display.monitor && c.output == kLayoutOutput && c.output == render_extent(c) &&
         ((!c.headless_wide && requested == stereo_display::Layout::mono) ||
          (c.wide_probe && requested == stereo_display::Layout::sbs)) && carrier_window(c, c.output) &&
         MonitorFromWindow(c.logical.OutputWindow, MONITOR_DEFAULTTONULL) == c.display.monitor;
}

bool current_owner(const Carrier* candidate) {
  const std::lock_guard lock(g_owner_mutex);
  return g_owner.Get() == candidate;
}

// Mod-driven resize preserves the logical game texture and resets only the
// actual flip surface epoch. The next qualified game draw starts new evidence.
bool resize_native_physical(IDXGISwapChain* chain, Carrier& c, Extent extent) {
  if (FAILED(driver_resize(chain, c, extent.width, extent.height, kHdr))) return false;
  c.wide_active = extent == kNativeSbsOutput;
  invalidate_wide_pair(c);
  ++c.generation;
  fresh_frame(c);
  return true;
}

bool native_physical_output(IDXGISwapChain* chain, Carrier& c, Extent extent) {
  return enable_output(chain, c) && Extent{c.display.width, c.display.height} == extent;
}

bool ensure_native_surface(Carrier& c, DXGI_FORMAT format, ComPtr<ID3D11Texture2D>& texture) {
  if (same_output_buffer(c, texture.Get(), c.output, format)) return true;
  ComPtr<ID3D11ShaderResourceView> unused;
  return game_image(c, c.output.width, c.output.height, format, texture, unused);
}

SdrEyeSnapshot capture_wide_sdr(IDXGISwapChain* chain, Carrier& c, OpticalEye eye) {
  if (!c.wide_active || c.dump_next != DumpRequest::stereo_pair || c.output != kLayoutOutput) return {};
  const StereoStamp stamp{chain, c.frame.key, c.frame.key.frame};
  sr::InternalScope internal;
  return snapshot_sdr_eye(c.immediate.Get(), stamp, eye, c.game.Get(), c.output.width, c.output.height);
}

bool stage_native_pair(IDXGISwapChain* chain, Carrier& c, ID3D11Texture2D* physical,
                       const NativeEyePair& pair, bool swapped) {
  if (!c.wide_active || c.wide_pending.chain || pair.stamp.chain != chain || pair.stamp.carrier != c.frame.key ||
      Extent{c.display.width, c.display.height} != kNativeSbsOutput) return false;
  // The native replay serial identifies the recorded draw list. Normalize the
  // presentation counter across frames that have only an authored Bink draw.
  const StereoStamp stamp{chain, pair.stamp.carrier, pair.stamp.carrier.frame};
  const bool world = pair.content == StereoContent::world;
  const StereoEyeImage left{stamp, OpticalEye::left, pair.native[0], pair.eyes[0].Get(), &pair.sdr[0]};
  const StereoEyeImage right{stamp, OpticalEye::right, pair.native[1], pair.eyes[1].Get(), &pair.sdr[1]};
  const bool capture = c.dump_next == DumpRequest::stereo_pair;
  sr::InternalScope internal;
  if (!c.wide_pair.prepare(true, c.immediate.Get(), physical, c.display, stamp, pair.content, left,
                           world ? &right : nullptr, swapped, capture)) return false;
  c.wide_pending = stamp;
  c.wide_recorder_serial = world ? pair.stamp.render_serial : 0;
  c.wide_pending_capture = capture;
  if (world)
    stereo_display::packed(chain, stereo_display::Layout::sbs, left.image, right.image, physical);
  else if (c.headless_wide)
    stereo_display::mirrored_stream(chain, left.image, physical);
  else
    stereo_display::mirrored_native_hdr(chain, left.image, physical);
  return true;
}

bool draw_wide_mono(Carrier& c, ID3D11Texture2D* image, ID3D11Texture2D* physical, DXGI_FORMAT format = kHdr) {
  if (!image || !same_output_buffer(c, physical, kNativeSbsOutput, format)) return false;
  sr::InternalScope internal;
  if (c.headless_wide && same_output_buffer(c, image, kLayoutOutput, format)) {
    stereo::copy_full_pair(c.immediate.Get(), physical, kLayoutOutput.width, image, image, false);
    return SUCCEEDED(c.device->GetDeviceRemovedReason());
  }
  ComPtr<ID3D11ShaderResourceView> source;
  ComPtr<ID3D11RenderTargetView> target;
  if (!c.wide_mono || !same_output_buffer(c, image, c.output, format) ||
      FAILED(c.device->CreateShaderResourceView(image, nullptr, &source)) ||
      FAILED(c.device->CreateRenderTargetView(physical, nullptr, &target))) return false;
  ComPtr<ID3D10Multithread> multithread;
  c.device.As(&multithread);
  if (multithread) multithread->Enter();
  ComPtr<ID3DDeviceContextState> prior;
  c.context->SwapDeviceContextState(c.isolated.Get(), &prior);
  const D3D11_VIEWPORT viewport{0, 0, float(kNativeSbsOutput.width), float(kNativeSbsOutput.height), 0, 1};
  c.context->RSSetState(c.raster.Get());
  c.context->RSSetViewports(1, &viewport);
  c.context->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
  c.context->IASetInputLayout(nullptr);
  c.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  c.context->VSSetShader(c.vs.Get(), nullptr, 0);
  c.context->PSSetShader(c.wide_mono.Get(), nullptr, 0);
  c.context->PSSetShaderResources(0, 1, source.GetAddressOf());
  orig<Draw>(c.context.Get(), Context_Draw)(c.context.Get(), 3, 0);
  ID3D11ShaderResourceView* empty = nullptr;
  c.context->PSSetShaderResources(0, 1, &empty);
  c.context->OMSetRenderTargets(0, nullptr, nullptr);
  c.context->SwapDeviceContextState(prior.Get(), nullptr);
  if (multithread) multithread->Leave();
  return SUCCEEDED(c.device->GetDeviceRemovedReason());
}

bool prepare_stock_present(IDXGISwapChain* chain, Carrier& c, ID3D11Texture2D* physical) {
  if (!c.headless_wide || !same_output_buffer(c, physical, kNativeSbsOutput, kSdr))
    return present_stock(c, physical);
  const bool ready = draw_wide_mono(c, c.game.Get(), physical, kSdr);
  if (ready && carrier_window(c, c.output)) stereo_display::mirrored_stream(chain, c.game.Get(), physical);
  return ready;
}

bool prepare_native_wide_present(IDXGISwapChain* chain, Carrier& c, bool full_image) {
  if (c.wide_pending.chain && full_image) return c.wide_pending.carrier == c.frame.key;
  const auto physical = driver_buffer(chain);
  if (!same_output_buffer(c, physical.Get(), kNativeSbsOutput, kHdr)) return false;
  const auto path = frame_path(c.frame, true);
  const bool cached_left = c.native_left && c.native_left_key == c.frame.key;
  if (!cached_left && (!ensure_native_surface(c, kHdr, c.native_eye_surfaces[0]) ||
                       !compose(c, c.native_eye_surfaces[0].Get(), path == FramePath::hdr_world && c.hud_srv)))
    return false;
  auto* image = cached_left ? c.native_left.Get() : c.native_eye_surfaces[0].Get();
  if (full_image && native_eye_frame(chain, c) && stereo_display::requested(chain) == stereo_display::Layout::sbs &&
      path == FramePath::sdr_paper_white && c.frame.movie == c.frame.key) {
    NativeEyePair movie;
    movie.stamp = {chain, c.frame.key, c.frame.key.frame};
    movie.content = StereoContent::flat_paper_white;
    movie.native[0] = c.frame;
    movie.eyes[0] = image;
    movie.sdr[0] = capture_wide_sdr(chain, c, OpticalEye::left);
    if (stage_native_pair(chain, c, physical.Get(), movie, false)) return true;
  }
  const bool ready = draw_wide_mono(c, image, physical.Get());
  if (ready && c.headless_wide && carrier_window(c, c.output)) stereo_display::mirrored_stream(chain, image, physical.Get());
  return ready;
}

bool dump_wide_pair(const StereoPresent& pair, uint64_t recorder_serial) {
  if (!pair.images) return false;
  const auto stem = L"hdr-native-sbs-" + std::to_wstring(pair.stamp.carrier.generation) + L"-" + std::to_wstring(pair.present_seq);
  const auto path = aco::out_dir() + L"\\" + stem;
  const auto raw = [&](const wchar_t* suffix, const std::vector<uint8_t>& image) {
    FILE* f = _wfopen((path + suffix).c_str(), L"wb");
    if (!f) return false;
    const bool written = std::fwrite(image.data(), 1, image.size(), f) == image.size();
    return std::fclose(f) == 0 && written;
  };
  constexpr std::array suffix{L"-left.raw", L"-right.raw", L"-packed.raw"};
  for (size_t i = 0; i < suffix.size(); ++i)
    if (!raw(suffix[i], (*pair.images)[i])) return false;
  const bool sdr = pair.sdr_images && raw(L"-left-sdr.raw", (*pair.sdr_images)[0]) &&
                   raw(L"-right-sdr.raw", (*pair.sdr_images)[1]);
  FILE* f = _wfopen((path + L".tmp").c_str(), L"wb");
  if (!f) return false;
  const bool written = std::fprintf(f, "{\"mode\":\"%s\",\"layout\":\"sbs\",\"swapped\":%s,\"eye\":[%u,%u],"
                             "\"carrier\":[%u,%u],\"dxgi_format\":%u,\"dxgi_color_space\":%u,\"bytes_per_pixel\":8,"
                             "\"swapchain_epoch\":%llu,\"serial\":%llu,\"recorder_serial\":%llu,"
                             "\"present_seq\":%llu,\"kind\":\"R\",\"index\":0,"
                             "\"result\":\"S_OK\",\"sdr_references\":%s,\"sdr_dxgi_format\":%u,\"raw_stem\":\"%ls\"}\n",
                             pair.content == StereoContent::world ? "world" : "movie", pair.swapped ? "true" : "false",
                             pair.eye_width, pair.height, 2 * pair.eye_width, pair.height,
                             UINT(kHdr), UINT(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709),
                             static_cast<unsigned long long>(pair.stamp.carrier.generation),
                             static_cast<unsigned long long>(pair.stamp.render_serial),
                             static_cast<unsigned long long>(recorder_serial),
                             static_cast<unsigned long long>(pair.present_seq), sdr ? "true" : "false", UINT(kSdr), stem.c_str()) > 0;
  return std::fclose(f) == 0 && written && MoveFileW((path + L".tmp").c_str(), (path + L".json").c_str());
}

// Once the game fills the monitor at its native size, fix the DLSS target from the configured scale
// and the game's mode list (sr::hdr_mode_sizes applies the same scale floor and Unity's reshaped
// rows as SDR DLSS). Below scale 1 the game is asked for that mode through its own settings path,
// as in the Quiver stream; at scale 1 (DLAA) NGX evaluates at the native size.
void plan_desktop(Carrier& c) {
  const bool replan = c.desktop_planned && !c.split_client.load() && c.sr_target.output != c.output;
  if (!c.desktop || !c.desktop_dlss || (c.desktop_planned && !replan) || c.retired_hdr || c.number < 120 ||
      !c.display.monitor || render_extent(c) != c.output || !carrier_window(c, c.output))
    return;
  RenderLayout target{c.output, c.output};
  Extent shown = c.output;
  if (c.desktop_scale < 1) {
    unsigned rw = 0, rh = 0, sw = 0, sh = 0;
    if (sr::hdr_mode_sizes(c.output.width, c.output.height, c.desktop_scale, &rw, &rh, &sw, &sh) && rw && rh) {
      target.render = {rw, rh};
      shown = {sw, sh};
    }
  }
  c.sr_target = target;
  c.sr_shown = target.split() ? shown : target.render;
  c.stream_sr = target.split();
  c.desktop_planned = true;
  if (target.split())
    ACO_LOG("hdr: desktop DLSS plan %ux%u -> %ux%u (game mode %ux%u, scale %.3f); asking the game once NGX is ready",
            target.render.width, target.render.height, target.output.width, target.output.height, shown.width,
            shown.height, c.desktop_scale);
  else
    ACO_LOG("hdr: desktop DLAA plan at %ux%u (scale %.3f): NGX evaluates once it is ready and the game's AA is off",
            target.output.width, target.output.height, c.desktop_scale);
  if (sr::selected_adapter_vendor() && sr::selected_adapter_vendor() != 0x10de)
    ACO_LOG("hdr: HDR DLSS needs an NVIDIA adapter (vendor %04x): the desktop presents native HDR",
            sr::selected_adapter_vendor());
}

}  // namespace

bool configured() {
  return lab_configured() || stream_configured() || desktop_configured();
}

bool desktop_requested() { return desktop_configured(); }

bool native_evaluation(IDXGISwapChain* chain, uint64_t* generation) {
  if (!desktop_configured()) return false;
  const auto c = carrier(chain);
  if (!c) return false;
  std::lock_guard lock(c->mutex);
  if (!native_eval(*c.Get()) || !can_evaluate(*c.Get())) return false;
  if (generation) *generation = c->generation;
  return true;
}

bool desktop_dlss(IDXGISwapChain* chain) {
  if (!desktop_configured()) return false;
  const auto c = carrier(chain);
  if (!c) return false;
  std::lock_guard lock(c->mutex);
  return c->desktop && c->desktop_dlss && c->sr_eval && !c->retired_hdr;
}

bool native_eyes_configured() {
  static const bool opt_in = lab_configured() && !lab_stream_geometry() &&
      (ini_read(L"hdr", L"native_eyes_probe", "0") == "1" || native_wide_configured());
  return opt_in;
}

NativeWideState update_native_wide(IDXGISwapChain* chain, UINT present_flags) {
  if (!native_wide_configured()) return {};
  const auto c = carrier(chain);
  if (!c || !c->wide_probe) return {};
  std::lock_guard lock(c->mutex);
  if (c->headless_wide) return {current_owner(c.Get()) && c->wide_active, false};
  if (!current_owner(c.Get()) || c->retired_hdr || (present_flags & (DXGI_PRESENT_TEST | DXGI_PRESENT_DO_NOT_WAIT | DXGI_PRESENT_RESTART)))
    return {c->wide_active, false};
  const bool wants = native_eye_frame(chain, *c.Get()) && c->logical.Windowed &&
                     stereo_display::requested(chain) == stereo_display::Layout::sbs &&
                     stereo_display::desktop_full_requested() && aco::hypr_display_stereo() == 1;
  if (wants == c->wide_active) return {c->wide_active, false};
  if (wants) {
    const auto now = GetTickCount64();
    if (now < c->next_wide_probe) return {false, false};
    c->next_wide_probe = now + 1000;
    if (!aco::hypr_native_stereo_window(c->window)) return {false, false};
  }
  const Extent target = wants ? kNativeSbsOutput : kLayoutOutput;
  if (!resize_native_physical(chain, *c.Get(), target)) return {c->wide_active, false};
  if (native_physical_output(chain, *c.Get(), target)) {
    ACO_LOG("hdr: native physical scRGB %ux%u, logical eyes %ux%u", target.width, target.height,
            c->output.width, c->output.height);
  } else if (!wants || !resize_native_physical(chain, *c.Get(), kLayoutOutput) ||
             !native_physical_output(chain, *c.Get(), kLayoutOutput)) {
    retire_hdr(chain, *c.Get());
  }
  return {c->wide_active, true};
}

bool native_eye_extent(IDXGISwapChain* chain, Extent& eye) {
  if (!native_eyes_configured()) return false;
  const auto c = carrier(chain);
  if (!c) return false;
  std::lock_guard lock(c->mutex);
  if (!current_owner(c.Get()) || !native_eye_frame(chain, *c.Get())) return false;
  eye = c->output;
  return true;
}

bool replay_native_eyes(IDXGISwapChain* chain, uint64_t recorder_serial, bool (*replay)(void*),
                        void* callback, NativeEyePair& result) {
  result = {};
  if (!native_eyes_configured() || t_native_replay || !replay) return false;
  const auto c = carrier(chain);
  if (!c) return false;
  std::unique_lock lock(c->mutex);
  if (!current_owner(c.Get()) || !native_eye_frame(chain, *c.Get())) return false;
  const FrameKey key = c->frame.key;
  const auto path = c->qualified_path(key, recorder_serial);
  const bool world = path == FramePath::hdr_world && c->hud_srv;
  const bool movie = path == FramePath::sdr_paper_white && c->frame.movie == key;
  if (!world && !movie) return false;

  NativeEyePair pair;
  pair.stamp = {chain, key, recorder_serial};
  pair.content = world ? StereoContent::world : StereoContent::flat_paper_white;
  pair.native[0] = c->frame;
  if (!ensure_native_surface(*c.Get(), kHdr, c->native_eye_surfaces[0])) return false;
  pair.eyes[0] = c->native_eye_surfaces[0];
  if (!pair.eyes[0] ||
      !compose(*c.Get(), pair.eyes[0].Get(), world))
    return false;
  pair.sdr[0] = capture_wide_sdr(chain, *c.Get(), OpticalEye::left);
  if (movie) {
    result = std::move(pair);
    return true;
  }

  if (!ensure_native_surface(*c.Get(), kHdr, c->native_eye_surfaces[1]) ||
      !ensure_native_surface(*c.Get(), kSdr, c->native_backup))
    return false;
  pair.eyes[1] = c->native_eye_surfaces[1];
  const ComPtr<ID3D11Texture2D> logical = c->game, backup = c->native_backup;
  {
    sr::InternalScope internal;
    c->immediate->CopyResource(backup.Get(), logical.Get());
  }
  // Right replay writes the shared logical resource and MSAA HUD. Keep the
  // finished left image for mono presentation even if the right graph fails.
  c->native_left_key = key;
  c->native_left = pair.eyes[0];
  auto left_graph = c->start_replay();
  auto& graph = static_cast<NativeEyeGraph&>(*c.Get());
  graph = std::exchange(c->native_right_graph, NativeEyeGraph{});
  graph.begin(key, left_graph.frame.game_buffer);
  const NativeReplay replay_stamp{c.Get(), key, recorder_serial};
  t_native_replay = &replay_stamp;
  lock.unlock();
  const bool qualified_camera = replay(callback);
  lock.lock();
  t_native_replay = nullptr;

  if (c->frame.key != key || c->game != logical) return false;
  const bool completed = current_owner(c.Get()) && native_eye_frame(chain, *c.Get()) && qualified_camera &&
                         c->qualified_path(key, recorder_serial) == FramePath::hdr_world && c->hud_srv &&
                         compose(*c.Get(), pair.eyes[1].Get(), true);
  if (completed) {
    pair.native[1] = c->frame;
    if (pair.sdr[0].staging) pair.sdr[1] = capture_wide_sdr(chain, *c.Get(), OpticalEye::right);
    pair.exposed = {left_graph.linear, c->linear};
    pair.grade = {left_graph.grade, c->grade};
  }
  {
    sr::InternalScope internal;
    c->immediate->CopyResource(logical.Get(), backup.Get());
  }
  c->native_right_graph = std::exchange(graph, std::move(left_graph));
  if (!completed || FAILED(c->device->GetDeviceRemovedReason())) return false;
  result = std::move(pair);
  return true;
}

bool dump_native_eyes(IDXGISwapChain* chain, const NativeEyePair& pair) {
  if (!native_eyes_configured() || pair.stamp.chain != chain) return false;
  const auto c = carrier(chain);
  if (!c) return false;
  std::lock_guard lock(c->mutex);
  const bool world = pair.content == StereoContent::world;
  if (!current_owner(c.Get()) || c->frame.key != pair.stamp.carrier || !pair.eyes[0] ||
      (world && !pair.eyes[1]))
    return false;
  if (!dump_image(*c.Get(), pair.eyes[0].Get(), L"hdr-private-left.bin") ||
      (world && (!dump_image(*c.Get(), pair.eyes[1].Get(), L"hdr-private-right.bin") ||
                 !dump_image(*c.Get(), pair.exposed[0].Get(), L"hdr-private-left-exposed.bin") ||
                 !dump_image(*c.Get(), pair.exposed[1].Get(), L"hdr-private-right-exposed.bin") ||
                 !dump_image(*c.Get(), pair.grade[0].Get(), L"hdr-private-left-grade.bin") ||
                 !dump_image(*c.Get(), pair.grade[1].Get(), L"hdr-private-right-grade.bin"))))
    return false;
  ACO_LOG("hdr: private %s generation=%llu frame=%llu recorder=%llu extent=%ux%u carrier=mono",
          world ? "world eyes" : "movie eye", static_cast<unsigned long long>(pair.stamp.carrier.generation),
          static_cast<unsigned long long>(pair.stamp.carrier.frame), static_cast<unsigned long long>(pair.stamp.render_serial),
          c->output.width, c->output.height);
  return true;
}

bool pack_native_eyes(IDXGISwapChain* chain, const NativeEyePair& pair, bool swapped) {
  const auto c = carrier(chain);
  if (!c) return false;
  std::lock_guard lock(c->mutex);
  if (!c->wide_active || !current_owner(c.Get()) || !native_eye_frame(chain, *c.Get()) ||
      stereo_display::requested(chain) != stereo_display::Layout::sbs) return false;
  const auto physical = driver_buffer(chain);
  return stage_native_pair(chain, *c.Get(), physical.Get(), pair, swapped);
}

void submitted_native_wide(IDXGISwapChain* chain, uint64_t present_seq, UINT flags, HRESULT result) {
  if (!native_wide_configured()) return;
  const auto c = carrier(chain);
  if (!c) return;
  std::lock_guard lock(c->mutex);
  if (!c->wide_pending.chain) return;
  sr::InternalScope internal;
  auto record = c->wide_pair.submitted(c->immediate.Get(), c->wide_pending, present_seq, flags, true, result);
  if (record) {
    if (record->content == StereoContent::world) ++c->wide_world_frames;
    else ++c->wide_movie_frames;
    if (c->wide_pending_capture) {
      if (dump_wide_pair(*record, c->wide_recorder_serial)) {
        c->wide_dump_serial = present_seq;
        ACO_LOG("hdr: native SBS exact readback committed at Present %llu", static_cast<unsigned long long>(present_seq));
      } else {
        ACO_LOG("hdr: native SBS readback failed at Present %llu", static_cast<unsigned long long>(present_seq));
      }
      c->dump_next = DumpRequest::none;
    }
  }
  c->wide_pending = {};
  c->wide_recorder_serial = 0;
  c->wide_pending_capture = false;
}

bool fg_configured() {
  static const bool enabled = sr_layout_configured() && ini_read(L"hdr", L"sr_eval_probe", "0") == "1" &&
                              ini_read(L"hdr", L"fg_probe", "0") == "1";
  // The negotiated mono stream can keep presenting real HDR while FG is off
  // or its requested multiplier is unavailable. Only a qualified SR frame
  // publishes the motion, depth and HUD samples that permit interpolation.
  return enabled || stream_sr_configured();
}

bool create(IDXGIFactory* factory, IUnknown* device, const DXGI_SWAP_CHAIN_DESC& desc, IDXGISwapChain** chain) {
  if (!configured()) return false;
  const auto& b = desc.BufferDesc;
  const bool desktop = desktop_configured();
  const char* desktop_refusal = desktop ? desktop_startup_refusal() : nullptr;
  const bool native_options = desktop ? !desktop_refusal : title_options();
  const bool borderless = sr::game_startup_borderless();
  const bool headless = quiver_wide_configured();
  const bool mono_stream = stream_configured() || lab_stream_geometry();
  const Extent requested{b.Width, b.Height};
  Extent eye = requested;
  if (mono_stream) eye = quiver_mono(desc.OutputWindow, requested, true);
  else if (desktop) eye = desktop_mono(desc.OutputWindow, requested, true);
  else if (headless) eye = quiver_eye(desc.OutputWindow, requested, true);
  const bool geometry = (mono_stream || headless || desktop) ? eye.width != 0
      : desktop_window(desc.OutputWindow, b.Width, b.Height, true);
  const char* mode = lab_stream_geometry() ? "lab stream geometry" : mono_stream ? "Quiver mono stream"
                     : desktop ? "desktop" : headless ? "Quiver SBS" : "lab desktop";
  if (!native_options || !device || !desc.Windowed || desc.SampleDesc.Count != 1 || desc.SampleDesc.Quality ||
      desc.BufferCount != 1 || desc.SwapEffect != DXGI_SWAP_EFFECT_DISCARD || b.Format != kSdr ||
      !(desc.BufferUsage & DXGI_USAGE_RENDER_TARGET_OUTPUT) || (desc.Flags & ~DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH) ||
      !borderless || !geometry) {
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) {
      ACO_LOG("hdr: startup eligibility declined (%ux%u format=%u buffers=%u swap=%u windowed=%d flags=0x%x "
              "samples=%u native-options=%d verified-borderless=%d geometry=%d, %s)",
              b.Width, b.Height, UINT(b.Format), desc.BufferCount, UINT(desc.SwapEffect), desc.Windowed, desc.Flags,
              desc.SampleDesc.Count, native_options, borderless, geometry, mode);
      if (desktop) {
        const auto monitor = desktop_monitor(desc.OutputWindow);
        ACO_LOG("hdr: HDR output requested; using SDR because %s",
                !native_options ? desktop_refusal
                : !borderless ? "the game did not start in Borderless"
                : !geometry ? "the game's window is not on a monitor it can fill"
                            : "the game's swapchain is not the expected single-buffer RGBA8 window");
        // [graphics] window_mode is applied once the game runs, after this swapchain exists (docs/ANVIL11_HDR.md).
        if (native_options && !borderless)
          ACO_LOG("hdr: %s", ini_read(L"graphics", L"window_mode", "game") == "1"
                  ? "[graphics] window_mode=1 switches this session to Borderless in a few seconds and the game saves it: "
                    "restart the game once more for HDR (Game window mode at startup = Borderless avoids the extra restart)"
                  : "set Game window mode at startup to Borderless and restart the game for HDR");
        if (!geometry)
          ACO_LOG("hdr: startup buffer %ux%u, monitor %ux%u", b.Width, b.Height, monitor.width, monitor.height);
      }
    }
    return false;
  }
  ComPtr<Carrier> c;
  c.Attach(new (std::nothrow) Carrier);
  if (!c) return false;
  c->logical = desc;
  c->logical.BufferDesc.Width = eye.width;
  c->logical.BufferDesc.Height = eye.height;
  c->window = desc.OutputWindow;
  c->output = eye;
  c->stream_mono = mono_stream;
  c->desktop = desktop;
  if (desktop) {  // Quiver streams keep the fixed 203-nit policy
    c->paper = paper_white_option();
    c->peak_cap = peak_option();
  }
  if (desktop) {
    const auto& cfg = config();
    c->desktop_dlss = cfg.sr_enabled;  // DLSS: desktop_startup_refusal turned FSR away
    c->desktop_scale = c->desktop_dlss ? std::clamp(cfg.render_scale(false), 0.25f, 1.0f) : 1.0f;
    c->sr_layout = c->desktop_dlss;
    c->sr_target = {};
  }
  unsigned stream_hz = 0;
  if (stream_sr_configured()) {
    const auto target = stream_sr_display(c->window, true, &stream_hz);
    c->stream_sr = target.split();
    if (c->stream_sr) c->sr_target = target;
  }
  if (stream_sr_configured() && !c->stream_sr) {
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) ACO_LOG("hdr: no recognized stream SR display mode; keeping native HDR");
  }
  if (!desktop) {
    c->sr_layout = sr_layout_configured() || c->stream_sr;
    c->sr_shown = c->sr_target.render;
  }
  c->headless_wide = headless;
  c->wide_probe = headless || (native_wide_configured() && !c->sr_layout && stereo_display::native_full_transport_available());
  if (FAILED(device->QueryInterface(IID_PPV_ARGS(&c->device))) ||
      !desktop_output(c->device.Get(), desc.OutputWindow, desktop)) {
    ACO_LOG("hdr: active HDR output unavailable; retaining SDR swapchain");
    if (desktop)
      ACO_LOG("hdr: HDR requested but the output isn't HDR (PROTON_ENABLE_HDR=%s DXVK_HDR=%s PROTON_ENABLE_WAYLAND=%s "
              "ENABLE_GAMESCOPE_WSI=%s): launch with PROTON_ENABLE_HDR=1 (DXVK's HDR colour spaces) and "
              "PROTON_ENABLE_WAYLAND=1 under a compositor with HDR on for this monitor; using SDR",
              env_flag(L"PROTON_ENABLE_HDR"), env_flag(L"DXVK_HDR"), env_flag(L"PROTON_ENABLE_WAYLAND"),
              env_flag(L"ENABLE_GAMESCOPE_WSI"));
    return false;
  }
  if (c->wide_probe) {
    const auto shader = compile(headless ? kStreamMonoShader : kWideMonoShader, "main", "ps_5_0");
    if (!shader || FAILED(c->device->CreatePixelShader(shader->GetBufferPointer(), shader->GetBufferSize(), nullptr,
                                                       &c->wide_mono)))
      return false;
  }
  ComPtr<IDXGIFactory2> factory2;
  if (FAILED(factory->QueryInterface(IID_PPV_ARGS(&factory2))) || !programs(*c.Get()) ||
      (c->sr_layout && !c->stream_sr && !layout_programs(*c.Get())) ||
      !game_image(*c.Get(), eye.width, eye.height, b.Format, c->game, c->game_srv)) {
    ACO_LOG("hdr: carrier preflight failed; retaining SDR swapchain");
    return false;
  }
  if (c->desktop && c->desktop_dlss) {
    // The target is planned once the game fills the monitor (plan_desktop).
    c->sr_spatial_hud = true;
    c->sr_eval = layout_programs(*c.Get()) && sr_programs(*c.Get());
    if (!c->sr_eval) {
      c->desktop_dlss = c->sr_layout = false;
      ACO_LOG("hdr: HDR DLSS shaders unavailable; the desktop presents native HDR");
    } else {
      ACO_LOG("hdr: desktop HDR DLSS candidate at render scale %.3f; waiting for the game to fill the monitor and NGX",
              c->desktop_scale);
    }
  } else if (c->stream_sr) {
    c->sr_spatial_hud = true;
    c->sr_eval = layout_programs(*c.Get()) && sr_programs(*c.Get());
    if (!c->sr_eval) {
      c->stream_sr = c->sr_layout = false;
      ACO_LOG("hdr: stream SR shaders unavailable; keeping native HDR");
    } else {
      ACO_LOG("hdr: stream SR candidate admitted %ux%u -> %ux%u @%u; waiting for the native game and NGX",
              c->sr_target.render.width, c->sr_target.render.height, c->sr_target.output.width,
              c->sr_target.output.height, stream_hz);
    }
  } else if (c->sr_layout && ini_read(L"hdr", L"sr_eval_probe", "0") == "1") {
    c->sr_spatial_hud = ini_read(L"hdr", L"sr_spatial_hud_probe", "0") == "1";
    c->sr_eval = sr_programs(*c.Get());
    if (!c->sr_eval) ACO_LOG("hdr: HDR SR shaders unavailable; keeping spatial probe");
  }
  DXGI_SWAP_CHAIN_DESC1 native{};
  const Extent actual = headless ? kNativeSbsOutput : eye;
  native.Width = actual.width;
  native.Height = actual.height;
  native.Format = kHdr;
  native.SampleDesc.Count = 1;
  native.BufferUsage = desc.BufferUsage;
  native.BufferCount = 2;
  native.Scaling = DXGI_SCALING_STRETCH;
  native.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  native.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
  native.Flags = desc.Flags;
  ComPtr<IDXGISwapChain1> physical;
  const auto hr = orig<FactoryCreate>(factory2.Get(), Factory2_CreateSwapChainForHwnd)(
      factory2.Get(), c->device.Get(), desc.OutputWindow, &native, nullptr, nullptr, &physical);
  if (FAILED(hr)) {
    ACO_LOG("hdr: FP16 flip carrier creation failed (0x%08lx); retaining SDR swapchain", hr);
    return false;
  }
  if (!native_physical_output(physical.Get(), *c.Get(), actual) ||
      FAILED(physical->SetPrivateDataInterface(kCarrierTag, c.Get())))
    return false;
  c->wide_active = headless;
  if (headless && profile().game && profile().game->hdr_headless_modes_caller) {
    t_headless_startup_window = c->window;
    t_headless_startup_monitor = c->display.monitor;
  }
  fresh_frame(*c.Get());
  *chain = physical.Detach();
  ACO_LOG("hdr: negotiated scRGB %ux%u FP16 flip carrier, logical %ux%u, output peak %.1f nits (%s)",
          actual.width, actual.height, eye.width, eye.height, c->display.max_nits, mode);
  if (desktop)
    ACO_LOG("hdr: desktop HDR: paper white %.0f nits, highlights up to %.0f nits%s", c->paper, peak_nits(*c.Get()),
            c->peak_cap > 0 ? " ([hdr] peak)" : " (the display's peak, at most 1000)");
  return true;
}

bool logical_desc(IDXGISwapChain* chain, DXGI_SWAP_CHAIN_DESC& desc) {
  const auto c = carrier(chain);
  if (!c) return false;
  std::lock_guard lock(c->mutex);
  desc = c->logical;
  return true;
}

bool logical_buffer(IDXGISwapChain* chain, ID3D11Texture2D** buffer) {
  const auto c = carrier(chain);
  if (!c) return false;
  std::lock_guard lock(c->mutex);
  return SUCCEEDED(c->game.CopyTo(buffer));
}

bool sr_layout(IDXGISwapChain* chain, RenderLayout& layout, uint64_t* generation, ID3D11Texture2D** buffer,
               bool* evaluate) {
  if (!any_sr_layout_configured() && !native_wide_configured()) return false;
  const auto c = carrier(chain);
  if (!c || (!c->sr_layout && !c->wide_probe)) return false;
  std::lock_guard lock(c->mutex);
  layout = {render_extent(*c.Get()), c->output};
  if (generation) *generation = c->generation;
  if (buffer) c->game.CopyTo(buffer);
  if (evaluate) *evaluate = can_evaluate(*c.Get());
  return true;
}

bool evaluate_early(IDXGISwapChain* chain) {
  if (!any_sr_layout_configured()) return false;
  const auto c = carrier(chain);
  if (!c || !c->sr_eval) return false;
  if (c->split_client.load()) return true;
  std::lock_guard lock(c->mutex);
  return native_eval(*c.Get());
}

bool layout_game_mode_ready(IDXGISwapChain* chain, RenderLayout* warmup_stream_sr, unsigned* stream_hz, float* scale) {
  if (stream_hz) *stream_hz = 0;
  if (warmup_stream_sr) *warmup_stream_sr = {};
  if (scale) *scale = float(kLayoutQuality.width) / float(kLayoutOutput.width);
  if (!chain || !any_sr_layout_configured()) return false;
  const auto c = carrier(chain);
  if (!c || !c->sr_layout) return false;
  std::lock_guard lock(c->mutex);
  const auto target = c->sr_target;
  if (c->desktop && scale) *scale = c->desktop_scale;
  if (c->retired_hdr || !c->display.monitor || !c->logical.Windowed || c->output != target.output) return false;
  // Unity may first resize to the reshaped row it was shown, then to its client size.
  const auto render = render_extent(*c.Get());
  const bool split = c->split_client.load() && (render == target.render || (c->desktop && render == c->sr_shown));
  if (!c->stream_sr) return split;
  if (c->number < 120 || (!split && render != target.output) || !carrier_options(*c.Get()) ||
      !carrier_window(*c.Get(), target.output)) return false;
  if (stream_hz && sr_display(*c.Get(), c->window, false, stream_hz) != target) return false;
  if (warmup_stream_sr) *warmup_stream_sr = target;
  return sr::stream_hdr_backend_ready(split || sr::stream_hdr_mode_pending(chain));
}

Extent stream_game_mode_target(IDXGISwapChain* chain) {
  if (!(stream_configured() || lab_stream_geometry() || desktop_configured()) || !profile().scene_fit) return {};
  const auto c = carrier(chain);
  if (!c || !mono_carrier(*c.Get())) return {};
  std::lock_guard lock(c->mutex);
  // Unity's normal 1080p mono HDR run has matching native engine targets.
  // For a phone mode, require the confirmed physical and private image sizes
  // before offering the engine the same native resolution through Settings::Apply.
  // A desktop monitor gets the same request (its saved mode may be another size) unless DLSS
  // will ask for its own scaled mode.
  const auto output = c->output;
  const bool desktop_native = c->desktop && (!c->desktop_dlss || (c->desktop_planned && !c->sr_target.split()));
  if (c->number < 120 || c->retired_hdr || !c->logical.Windowed || !c->display.monitor ||
      (output == kLayoutOutput && !c->desktop) || (c->desktop && !desktop_native) ||
      Extent{c->display.width, c->display.height} != output || render_extent(*c.Get()) != output ||
      !carrier_options(*c.Get()) || !carrier_window(*c.Get(), output))
    return {};
  return output;
}

bool layout_client(HWND window, unsigned* width, unsigned* height) {
  if (!window || !width || !height || !any_sr_layout_configured()) return false;
  std::lock_guard lock(g_owner_mutex);
  if (!g_owner || g_owner->window != window || !g_owner->split_client.load()) return false;
  const auto target = g_owner->sr_target;
  if (Extent{*width, *height} != target.output || (g_owner->stream_sr && !sr::stream_hdr_quality_requested()))
    return false;
  *width = target.render.width;
  *height = target.render.height;
  return true;
}

bool layout_target(IDXGISwapChain* chain, DXGI_MODE_DESC& mode) {
  const Extent wanted{mode.Width, mode.Height};
  if (wanted == kLayoutOutput && quiver_wide_configured()) {
    const auto c = carrier(chain);
    if (!c) return false;
    std::lock_guard lock(c->mutex);
    if (!c->headless_wide || !c->logical.Windowed || !carrier_window(*c.Get(), wanted, c->number <= 120)) return false;
    ACO_LOG("hdr: Quiver ResizeTarget logical %ux%u -> carrier %ux%u", wanted.width, wanted.height,
            kNativeSbsOutput.width, kNativeSbsOutput.height);
    mode.Width = kNativeSbsOutput.width;
    mode.Height = kNativeSbsOutput.height;
    return true;
  }
  if (!any_sr_layout_configured()) return false;
  const auto c = carrier(chain);
  if (!c || !c->split_client.load() || wanted != c->sr_target.render) return false;
  mode.Width = c->sr_target.output.width;
  mode.Height = c->sr_target.output.height;
  return true;
}

void headless_startup_modes(const DXGI_OUTPUT_DESC& output, UINT count, DXGI_MODE_DESC* modes, const void* caller) {
  if (!t_headless_startup_monitor || output.Monitor != t_headless_startup_monitor || !output.AttachedToDesktop ||
      !title_options() || !sr::game_startup_borderless() ||
      quiver_eye(t_headless_startup_window, kLayoutOutput, true) != kLayoutOutput) return;
  const auto* title = profile().game;
  if (!title || !title->hdr_headless_modes_caller || !title->hdr_headless_modes_caller(caller)) return;
  const RECT& desktop = output.DesktopCoordinates;
  const Extent actual{UINT(desktop.right - desktop.left), UINT(desktop.bottom - desktop.top)};
  if (fit_gaslight_headless_modes({modes, count}, actual))
    ACO_LOG("hdr: Syndicate startup mode list preserves %u entries, 2560x1080 shown as 1920x1080", count);
  else
    ACO_LOG("hdr: Syndicate startup mode list lacked the unique 60 Hz eye, alternate and carrier entries");
}

void watch(IDXGISwapChain* chain) {
  auto c = carrier(chain);
  std::lock_guard lock(g_owner_mutex);
  if (g_owner && g_owner != c && g_owner->sr_eval) hud::end_owner(g_owner->immediate.Get());
  g_context = c ? c->immediate.Get() : nullptr;
  g_owner = std::move(c);
}

void shader_created(ID3D11Device* device, ID3D11PixelShader* original, const void* bytecode, SIZE_T size, uint64_t hash) {
  if ((hash != kUnity && hash != kSyndicate) || !configured()) return;
  std::vector<uint8_t> bytes;
  if (!linear_tap_shader(bytecode, size, bytes)) {
    ACO_LOG("hdr: retail tone-map signature rejected");
    return;
  }
  ComPtr<ID3D11PixelShader> tap;
  using Create = HRESULT STDMETHODCALLTYPE(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**);
  if (SUCCEEDED(orig<Create>(device, Device_CreatePixelShader)(device, bytes.data(), bytes.size(), nullptr, &tap)) &&
      SUCCEEDED(original->SetPrivateDataInterface(kTapTag, tap.Get())))
    ACO_LOG("hdr: exact exposed-light tap %016llx ready", static_cast<unsigned long long>(hash));
}

bool before_draw(ID3D11DeviceContext* context, UINT count, UINT start) {
  const auto* replay = t_native_replay;
  if (context != g_context.load() || (sr::t_internal && !replay) || start || (count != 3 && count != 4 && count != 6))
    return false;
  if (replay && (!aco::g_rec_replaying || aco::rec_source_serial() != replay->serial)) return false;
  ComPtr<ID3D11PixelShader> ps;
  UINT classes = 0;
  context->PSGetShader(&ps, nullptr, &classes);
  const auto hash = trace::shader_hash(ps.Get());
  const bool known = hash == kUnity || hash == kSyndicate || hash == kGrade || hash == kHud || hash == kCopy || hash == kMovie;
  if (classes || (!known && (replay || count != 3 || !g_filters.load(std::memory_order_relaxed)))) return false;
  ComPtr<ID3D11VertexShader> vs;
  context->VSGetShader(&vs, nullptr, &classes);
  const auto vertex = trace::shader_hash(vs.Get());
  if (classes || (vertex != kNativeVs && vertex != kUnityCopyVs && vertex != kMovieVs && vertex != kHudVs)) return false;
  ComPtr<Carrier> c;
  {
    std::lock_guard lock(g_owner_mutex);
    c = g_owner;
  }
  if (!c || context != c->immediate.Get()) return false;
  std::lock_guard lock(c->mutex);
  if (!c->display.monitor || (replay && (replay->owner != c.Get() || replay->key != c->frame.key))) return false;
  const bool observe_movie = !replay && !c->wide_active && lab_configured();
  if (hash == kMovie && count == 4 && vertex == kMovieVs) {
    if (observe_movie) observe_movie_draw(*c.Get(), context, true, vertex, count);
    if (!replay && (observe_movie || c->stream_mono))
      c->movie_source = unity_bink_source(*c.Get(), context);
    c->frame.movie = c->frame.key;
    if (native_eyes_configured()) c->recorder_serial = aco::rec_source_serial();
    return false;
  }
  const bool unity_copy = hash == kCopy && vertex == kUnityCopyVs && count == 6;
  MovieDraw* movie_copy = observe_movie && (unity_copy || (hash == kCopy && vertex == kNativeVs && count == 3))
                             ? observe_movie_draw(*c.Get(), context, false, vertex, count) : nullptr;
  if (unity_copy && profile().scene_fit) {
    const auto movie = replay ? MovieSource{} : std::exchange(c->movie_source, {});
    if (correct_unity_final_copy(*c.Get(), context, movie)) {
      if (movie_copy) movie_copy->corrected = true;
      return true;
    }
  }
  const auto& d = c->logical.BufferDesc;
  const bool logical_view = full_view(context, d.Width, d.Height);
  const bool alias = !replay && unity_phone_alias(*c.Get());
  const bool alias_view = alias && !logical_view && full_view(context, kUnityPhoneAlias.width, kUnityPhoneAlias.height, true);
  if (!logical_view && !alias_view) return false;
  const Extent extent = alias_view ? kUnityPhoneAlias : render_extent(*c.Get());
  ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
  ComPtr<ID3D11DepthStencilView> depth;
  context->OMGetRenderTargets(UINT(std::size(targets)), targets, &depth);
  ComPtr<ID3D11RenderTargetView> rt;
  rt.Attach(targets[0]);
  bool extra_target = false;
  for (size_t i = 1; i < std::size(targets); ++i)
    if (targets[i]) {
      extra_target = true;
      targets[i]->Release();
    }
  ComPtr<ID3D11ShaderResourceView> input;
  context->PSGetShaderResources(0, 1, &input);
  const auto dst = texture(rt.Get()), src = texture(input.Get());
  if (extra_target || !src || !shape(dst.Get(), kSdr, extent.width, extent.height)) return false;
  if (!whole_sdr_view(rt.Get())) return false;
  if (alias_view && hash == kCopy && !sdr_2d_mip_zero(input.Get())) return false;
  const auto target = reinterpret_cast<uintptr_t>(dst.Get()), source = reinterpret_cast<uintptr_t>(src.Get());
  const DrawReceipt draw{c->frame.key, source, target};
  if ((hash == kUnity || hash == kSyndicate) && count == 3 && vertex == kNativeVs && !depth &&
      blend_matches(context, BlendMode::opaque)) {
    record_tonemap(*c.Get(), context, ps.Get(), rt.Get(), depth.Get(), source, target, hash, extent.width, extent.height);
  } else if (hash == kGrade && vertex == kNativeVs && count == 3 && source == c->frame.tone.target &&
             typed_input(input.Get(), kSdr, D3D11_SRV_DIMENSION_TEXTURE2D) && shape(src.Get(), kSdr, extent.width, extent.height)) {
    c->frame.grade = draw;
    c->filters.begin(c->frame.key, target);
    g_filters = !replay;
  } else if (!known) {
    if (vertex == kNativeVs)
      record_filter(*c.Get(), context, ps.Get(), rt.Get(), depth.Get(), src.Get(), hash, extent, draw);
  } else if (hash == kCopy) {
    if (source == c->frame.grade.target && target == c->frame.tone.target) c->frame.grade_copy = draw;
    if (source == c->filters.head) c->filters.head = target;
    if (target == c->frame.game_buffer && ((vertex == kNativeVs && count == 3) || unity_copy)) {
      c->unity_alias_key = {};
      c->frame.final_copy = draw;
      if (alias && unity_copy && !depth && full_view(context, d.Width, d.Height, true) && sdr_2d_mip_zero(input.Get()) &&
          shape(src.Get(), kSdr, kUnityPhoneAlias.width, kUnityPhoneAlias.height) &&
          shape(c->linear.Get(), kHdr, kUnityPhoneAlias.width, kUnityPhoneAlias.height) &&
          shape(c->grade.Get(), kSdr, kUnityPhoneAlias.width, kUnityPhoneAlias.height) && c->hud_srv &&
          frame_path(c->frame, true) == FramePath::hdr_world &&
          compose_unity_alias(*c.Get(), ps.Get(), rt.Get()))
        c->unity_alias_key = c->frame.key;
    }
  } else if (hash == kHud && vertex == kHudVs && count == 6 && target == c->frame.grade_copy.target && c->grade &&
             typed_input(input.Get(), kSdr, D3D11_SRV_DIMENSION_TEXTURE2DMS) && blend_matches(context, BlendMode::premultiplied) &&
             shape(src.Get(), kSdr, extent.width, extent.height, 2) &&
             shape(c->grade.Get(), kSdr, extent.width, extent.height)) {
    // The game may reuse the earlier grade target. The actual compositing destination
    // immediately before HUD provides its authoritative display-referred image.
    context->CopyResource(c->grade.Get(), dst.Get());
    c->frame.hud = draw;
    c->hud_srv = input;
    g_filters = false;
    if (can_evaluate(*c.Get())) {
      if (c->split_client.load()) c->sr_hud.Attach(hud::learn_composite(context, input.Get(), c->generation, c->number));
      capture_spatial_hud(*c.Get(), src.Get());
      sr::hdr_hud_composited(src.Get());
    }
  }
  return false;
}

FrameKey prepared_world(IDXGISwapChain* chain, HudPath& hud) {
  hud = HudPath::none;
  const auto c = carrier(chain);
  if (!c) return {};
  std::lock_guard lock(c->mutex);
  if (c->retired_hdr || !c->display.monitor || c->last_world.generation != c->generation ||
      c->last_world.frame + 1 != c->number) return {};
  if (c->fg_key != c->last_world || c->fg_hud_path != c->sr_hud_path) return {};
  hud = c->fg_hud_path;
  return c->last_world;
}

namespace {
bool current_fg(const Carrier& c, uint64_t generation, uint64_t render_frame) {
  return wants_fg(c) && c.fg_hud_path != HudPath::none && c.fg_hud_path == c.sr_hud_path &&
         c.fg_key.frame && c.fg_key == c.last_world && c.fg_key.generation == generation &&
         generation == c.generation && c.sr_pending == c.fg_key.frame && c.number == c.fg_key.frame + 1 &&
         c.fg_motion.frame == render_frame && render_frame == c.last_sr.frame && !c.last_sr.reset &&
         can_evaluate(c) && RenderLayout{render_extent(c), c.output} == c.sr_target;
}

bool compose_fg(IDXGISwapChain* chain, uint64_t generation, uint64_t render_frame,
                ID3D11Texture2D* target, ID3D11Texture2D* generated) {
  const auto c = carrier(chain);
  if (!c) return false;
  std::lock_guard lock(c->mutex);
  if (!current_fg(*c.Get(), generation, render_frame) || target == generated ||
      !aco::fg_color::needs_pq(aco::fg_color::space(chain, kHdr), kHdr) ||
      driver_buffer(chain).Get() != target || !same_output_buffer(*c.Get(), target, c->output, kHdr) ||
      !shape(generated, kHdr, c->output.width, c->output.height)) return false;
  ComPtr<ID3D11RenderTargetView> rtv;
  ComPtr<ID3D11ShaderResourceView> srv;
  if (FAILED(c->device->CreateRenderTargetView(target, nullptr, &rtv)) ||
      FAILED(c->device->CreateShaderResourceView(generated, nullptr, &srv))) return false;
  ID3D11ShaderResourceView* inputs[6]{nullptr, nullptr, nullptr, srv.Get(), c->sr_gain.srv.Get(), c->fg_hud_srv.Get()};
  auto* shader = c->fg_hud_path == HudPath::spatial_native ? c->fg_spatial_composite.Get() : c->fg_composite.Get();
  draw_sr_pass(*c.Get(), shader, rtv.Get(), c->output, c->fg_params, inputs);
  return true;
}
}  // namespace

bool has_stream_fg_world(IDXGISwapChain* chain) {
  const auto c = carrier(chain);
  if (!c) return false;
  std::lock_guard lock(c->mutex);
  return c->stream_mono && c->stream_sr && current_fg(*c.Get(), c->generation, c->last_sr.frame);
}

HudPath fg_inputs(IDXGISwapChain* chain, aco::FgInputs& in, aco::FgHdrOverlay& overlay) {
  const auto c = carrier(chain);
  if (!c) return HudPath::none;
  std::lock_guard lock(c->mutex);
  const auto render = render_extent(*c.Get());
  if (!current_fg(*c.Get(), c->generation, c->last_sr.frame) ||
      !aco::fg_color::needs_pq(aco::fg_color::space(chain, kHdr), kHdr) ||
      !reusable_output(chain, *c.Get(), c->output, kHdr, c->logical.Flags) ||
      !shape(c->fg_motion.depth.Get(), DXGI_FORMAT_R32_FLOAT, render.width, render.height) ||
      !shape(c->fg_motion.vectors.Get(), DXGI_FORMAT_R16G16_FLOAT, render.width, render.height))
    return HudPath::none;
  in = {};
  in.frame = c->last_sr.frame;
  in.cam = c->fg_motion.camera;
  in.render_w = render.width;
  in.render_h = render.height;
  in.hudless_scrgb = true;
  in.jitter_x = c->fg_motion.jitter_x;
  in.jitter_y = c->fg_motion.jitter_y;
  in.depth = c->fg_motion.depth.Get();
  in.mv = c->fg_motion.vectors.Get();
  in.hudless = c->fg_world.texture.Get();
  in.depth->AddRef();
  in.mv->AddRef();
  in.hudless->AddRef();
  overlay = {c->generation, &compose_fg, c->fg_chart};
  if (c->fg_hud_path == HudPath::spatial_native) ++c->fg_spatial_sources;
  if (++c->fg_sources == 1)
    ACO_LOG("hdr: first mono FG source, generation %llu world %llu SR %llu; %ux%u scRGB world + %s HUD",
            static_cast<unsigned long long>(c->generation), static_cast<unsigned long long>(c->fg_key.frame),
            static_cast<unsigned long long>(in.frame), c->output.width, c->output.height, hud_name(c->fg_hud_path));
  return c->fg_hud_path;
}

HRESULT prepare_present(IDXGISwapChain* chain, bool full_image) {
  const auto c = carrier(chain);
  if (!c) return S_FALSE;
  std::lock_guard lock(c->mutex);
  c->last_sr = {};
  c->fg_key = {};
  c->fg_hud_path = c->sr_hud_path = HudPath::none;
  c->sr_pending = 0;
  const auto& f = c->frame;
  c->last_receipt = (f.linear_sidecar != 0) | (unsigned(f.grade.target != 0) << 1) |
                    (unsigned(f.grade_copy.target != 0) << 2) | (unsigned(f.hud.target != 0) << 3) |
                    (unsigned(f.final_copy.target != 0) << 4) | (unsigned(f.movie == f.key) << 5);
  if (!c->retired_hdr) {
    const auto& cfg = config();
    const bool startup = c->number <= 120;
    const bool was_retired = c->retired_hdr;
    const auto layout = stereo_display::requested(chain);
    const bool layout_allowed = layout == stereo_display::Layout::mono || (c->wide_probe && layout == stereo_display::Layout::sbs);
    // The desktop route owns DLSS and frame generation itself.
    const bool fg_allowed = c->desktop || !cfg.fg_enabled || (!c->wide_probe && fg_configured());
    if (!full_image || (cfg.sr_enabled && !c->desktop) || !fg_allowed || !c->display.monitor ||
        !layout_allowed ||
        !carrier_window(*c.Get(), c->output, startup) ||
        MonitorFromWindow(c->logical.OutputWindow, MONITOR_DEFAULTTONULL) != c->display.monitor)
      retire_hdr(chain, *c.Get());
    else if (c->number % 60 == 0 && !enable_output(chain, *c.Get()))
      retire_hdr(chain, *c.Get());
    if (c->desktop && c->retired_hdr && !was_retired)
      ACO_LOG("hdr: desktop HDR retired at frame %llu (partial Present, stereo, a window that no longer fills its "
              "monitor, or the output left HDR): SDR from here", static_cast<unsigned long long>(c->number));
    else if (c->desktop)
      plan_desktop(*c.Get());
  }
  if (c->wide_active) {
    if (!full_image || !c->display.monitor) {
      invalidate_wide_pair(*c.Get());
      return DXGI_ERROR_INVALID_CALL;
    }
    const bool ready = prepare_native_wide_present(chain, *c.Get(), true);
    if (!ready) invalidate_wide_pair(*c.Get());
    fresh_frame(*c.Get());
    return ready ? S_OK : DXGI_ERROR_INVALID_CALL;
  }
  auto physical = present_target(chain, *c.Get());
  bool ready = false;
  bool composed_world = false;
  bool evaluated = false, bootstrap_world = false;
  const char* kind = "stock";
  if (c->retired_hdr && physical) {
    c->last_sr.status = "HDR retired";
    ready = prepare_stock_present(chain, *c.Get(), physical.Get());
    if (ready) ++c->stock_frames;
  } else {
    const auto path = frame_path(c->frame, c->display.monitor != nullptr);
    const auto extent = render_extent(*c.Get());
    const bool alias_world = path == FramePath::hdr_world && c->unity_alias_key == f.key &&
                             same_output_buffer(*c.Get(), physical.Get(), c->output, kHdr);
    const bool flat = c->filters.interface_scene(f.key);  // stays at paper white
    const bool world = !c->split_client.load() && path == FramePath::hdr_world && c->hud_srv && !flat &&
                       (alias_world || shape(c->linear.Get(), kHdr, extent.width, extent.height)) &&
                       (mono_carrier(*c.Get()) ? carrier_window(*c.Get(), c->output)
                                               : desktop_window(c->logical.OutputWindow, c->output.width, c->output.height));
    const auto reconstruction = compose_sr(chain, *c.Get(), physical.Get());
    const bool reconstructed = reconstruction != Reconstruction::none;
    evaluated = reconstruction == Reconstruction::sr;
    bootstrap_world = reconstruction == Reconstruction::spatial;
    if (evaluated) c->sr_pending = c->number;
    const bool cached_left = c->native_left && c->native_left_key == f.key;
    if (world && alias_world) c->context->CopyResource(physical.Get(), c->unity_alias_image.texture.Get());
    if (reconstructed || (world && alias_world) ||
        (cached_left ? copy_scrgb(c->immediate.Get(), c->native_left.Get(), physical.Get(), c->display)
                     : compose(*c.Get(), physical.Get(), world))) {
      ready = true;
      composed_world = world || reconstructed;
      if (world) ++c->world_frames;
      else if (!reconstructed) ++c->sdr_frames;
      if (world && alias_world && ++c->unity_alias_frames == 1)
        ACO_LOG("hdr: Unity world alias %ux%u -> %ux%u using the native final-copy UV",
                kUnityPhoneAlias.width, kUnityPhoneAlias.height, c->output.width, c->output.height);
      const auto& present = bootstrap_world ? kBootstrapWorld : evaluated ? kHdrSr :
                            world && alias_world ? kWorldAlias : world ? kWorld :
                            c->frame.movie == c->frame.key ? kMoviePaperWhite : kSdrPaperWhite;
      kind = present.name;
      if (c->previous_path != &present) {
        ACO_LOG("hdr: present %s (frame %llu)", present.description, static_cast<unsigned long long>(c->number));
        c->previous_path = &present;
      }
    } else {
      physical.Reset();
      if (retire_hdr(chain, *c.Get())) {
        physical = driver_buffer(chain);
        ready = prepare_stock_present(chain, *c.Get(), physical.Get());
      }
    }
  }
  const bool movie_probe = c->dump_next == DumpRequest::movie;
  if (ready && c->dump_next != DumpRequest::none && c->dump_next != DumpRequest::stereo_pair &&
      (!movie_probe || c->movie_probe.armed) &&
      dump_image(*c.Get(), c->game.Get(), L"hdr-logical.bin") &&
      dump_image(*c.Get(), physical.Get(), L"hdr-physical.bin")) {
    c->dump_world_inputs = composed_world && c->dump_next == DumpRequest::world_inputs &&
                           dump_image(*c.Get(), c->linear.Get(), L"hdr-exposed.bin") &&
                           dump_image(*c.Get(), c->grade.Get(), L"hdr-grade.bin");
    c->dump_sr_inputs = (evaluated || bootstrap_world) && c->dump_world_inputs &&
                        dump_image(*c.Get(), c->sr_input.texture.Get(), L"hdr-sr-input.bin") &&
                        dump_image(*c.Get(), c->sr_gain.texture.Get(), L"hdr-sr-gain.bin") &&
                        dump_image(*c.Get(), c->sr_output.texture.Get(), L"hdr-sr-output.bin") && dump_sr_overlay(*c.Get());
    c->dump_sr_frame = evaluated ? c->last_sr.frame : 0;
    c->dump_sr_generation = evaluated ? c->generation : 0;
    c->dump_sr_reset = evaluated && c->last_sr.reset;
    c->dump_hud_path = (evaluated || bootstrap_world) ? c->sr_hud_path : HudPath::none;
    c->dump_next = DumpRequest::none;
    c->dump_frame = c->number;
    c->dump_receipt = c->last_receipt;
    c->dump_kind = kind;
    ACO_LOG("hdr: paired dump frame=%llu receipt=%u path=%s world_inputs=%d", static_cast<unsigned long long>(c->dump_frame),
            c->dump_receipt, c->dump_kind, c->dump_world_inputs);
    if (movie_probe) report_movie_probe(*c.Get());
    if (evaluated)
      ACO_LOG("hdr: SR dump frame=%llu generation=%llu render_frame=%llu reset=%d sr_inputs=%d HUD=%s",
              static_cast<unsigned long long>(c->dump_frame), static_cast<unsigned long long>(c->dump_sr_generation),
              static_cast<unsigned long long>(c->dump_sr_frame), c->dump_sr_reset, c->dump_sr_inputs,
              hud_name(c->dump_hud_path));
  }
  c->last_world = ready && composed_world ? f.key : FrameKey{};
  fresh_frame(*c.Get());
  setup_hdr_hud(*c.Get());
  return ready ? S_OK : DXGI_ERROR_INVALID_CALL;
}

void submitted_present(IDXGISwapChain* chain, HRESULT result) {
  const auto c = carrier(chain);
  if (!c || !c->sr_eval) return;
  std::lock_guard lock(c->mutex);
  if (c->sr_pending) {
    if (result == S_OK) ++c->sr_submitted;
    else sr::drop_hdr_history(chain, c->generation);
  }
  c->sr_pending = 0;
}

bool resize(IDXGISwapChain* chain, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags,
            bool from_game, HRESULT& result) {
  const auto c = carrier(chain);
  if (!c) return false;
  std::lock_guard lock(c->mutex);
  auto next = c->logical;
  auto& d = next.BufferDesc;
  if (!width || !height) {
    sr::InternalScope internal;
    RECT client{};
    if (GetClientRect(next.OutputWindow, &client)) {
      if (!width && client.right > client.left) width = UINT(client.right - client.left);
      if (!height && client.bottom > client.top) height = UINT(client.bottom - client.top);
    }
  }
  if (width) d.Width = width;
  if (height) d.Height = height;
  if (format != DXGI_FORMAT_UNKNOWN) d.Format = format;
  if (count) next.BufferCount = count;
  next.Flags = flags;
  const Extent requested{d.Width, d.Height};
  const bool canonical_client = c->sr_layout && !c->desktop && !c->retired_hdr && next.Windowed && d.Format == kSdr &&
                                desktop_window(next.OutputWindow, kWidth, kHeight);
  const auto target = c->sr_target;
  const bool was_split = c->split_client.load();
  unsigned stream_hz = 0;
  const bool stream_ready = c->stream_sr && c->output == target.output && !c->retired_hdr &&
      next.Windowed && d.Format == kSdr && sr_display(*c.Get(), next.OutputWindow, false, &stream_hz) == target;
  const bool signed_echo = stream_ready && !was_split && requested == target.output && from_game &&
      sr::stream_hdr_mode_echo(chain, c->sr_shown.width, c->sr_shown.height, stream_hz);
  const bool stream_split = stream_ready &&
      stream_sr_split(target, requested, was_split, sr::stream_hdr_quality_requested(chain), signed_echo,
                      c->desktop ? c->sr_shown : Extent{});
  const bool startup = c->number <= 120;
  Extent stream{};
  if (next.Windowed && d.Format == kSdr) {
    if (c->stream_mono) stream = quiver_mono(next.OutputWindow, requested, startup);
    else if (c->desktop) stream = desktop_mono(next.OutputWindow, requested, startup);
    else if (c->headless_wide) stream = quiver_eye(next.OutputWindow, requested, startup);
  }
  const auto layout = stream_split ? target
                    : stream.width ? RenderLayout{stream, stream}
                                   : plan_layout(requested, render_extent(*c.Get()), canonical_client && !c->stream_sr);
  d.Width = layout.render.width;
  d.Height = layout.render.height;
  ComPtr<ID3D11Texture2D> game;
  ComPtr<ID3D11ShaderResourceView> srv;
  if (next.BufferCount != 1 || (flags & ~DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH) ||
      !game_image(*c.Get(), d.Width, d.Height, d.Format, game, srv)) {
    result = DXGI_ERROR_INVALID_CALL;
    return true;
  }
  const bool retain = !c->retired_hdr && d.Format == kSdr &&
      (stream_split || ((mono_carrier(*c.Get()) || c->headless_wide) ? stream.width != 0
                                                                     : carrier_window(*c.Get(), layout.output, startup)));
  if (c->desktop && !retain && !c->retired_hdr)
    ACO_LOG("hdr: desktop HDR cannot follow the game's %ux%u buffer (monitor %ux%u, split target %ux%u -> %ux%u); "
            "using SDR: keep the game's resolution at the monitor's in Borderless", requested.width, requested.height,
            desktop_monitor(next.OutputWindow).width, desktop_monitor(next.OutputWindow).height,
            target.render.width, target.render.height, target.output.width, target.output.height);
  const bool stream_wide = c->headless_wide && stream.width;
  const Extent actual = stream_wide ? kNativeSbsOutput : layout.output;
  const DXGI_FORMAT physical_format = retain ? kHdr : d.Format;
  const bool reuse = (layout.split() || stream.width) && reusable_output(chain, *c.Get(), actual, physical_format, flags);
  aco::fg12_drop_proxy(chain);
  result = reuse ? S_OK : orig<Resize>(chain, SwapChain_ResizeBuffers)(
      chain, 2, actual.width, actual.height, physical_format, flags);
  if (FAILED(result)) return true;
  c->logical = next;
  c->output = layout.output;
  c->wide_active = stream_wide && retain;
  c->next_wide_probe = 0;
  invalidate_wide_pair(*c.Get());
  c->native_eye_surfaces = {};
  c->native_backup.Reset();
  c->native_right_graph = {};
  c->unity_alias_image = {};
  c->fg_key = {};
  c->fg_motion = {};
  c->sr_pending = 0;
  c->game = std::move(game);
  c->game_srv = std::move(srv);
  c->filter_linear = {};
  c->linear.Reset();
  c->linear_rtv.Reset();
  c->linear_srv.Reset();
  c->grade.Reset();
  c->grade_srv.Reset();
  ++c->generation;
  fresh_frame(*c.Get());
  if (!retain || !native_physical_output(chain, *c.Get(), actual)) retire_hdr(chain, *c.Get());
  c->split_client.store(layout.split());
  if (stream_split && !was_split && !c->retired_hdr) {
    sr::stream_hdr_mode_committed(chain);
    if (signed_echo)
      ACO_LOG("hdr: accepted the native backbuffer echo for the signed %ux%u Quality mode request",
              target.render.width, target.render.height);
  }
  if (c->sr_eval && !layout.split()) {
    end_hdr_hud(*c.Get());
    c->sr_input = {};
    c->sr_gain = {};
    c->sr_output = {};
    c->filter_code = {};
    c->filter_result = {};
    c->chart_world = {};
    c->native_hud_snapshot.Reset();
    c->native_hud_view.Reset();
  }
  setup_hdr_hud(*c.Get());
  ACO_LOG("hdr: revalidated physical carrier and renewed logical RGBA8 buffer (%ux%u)", d.Width, d.Height);
  if (stream_wide)
    ACO_LOG("hdr: Quiver carrier %ux%u, logical eye %ux%u, epoch=%llu, physical-reuse=%d", actual.width, actual.height,
            d.Width, d.Height, static_cast<unsigned long long>(c->generation), reuse);
  if (mono_carrier(*c.Get()) && stream.width)
    ACO_LOG(c->desktop ? "hdr: desktop resize %ux%u -> %ux%u, epoch=%llu, physical-reuse=%d"
                       : "hdr: mono stream resize %ux%u -> %ux%u, epoch=%llu, physical-reuse=%d", requested.width, requested.height,
            d.Width, d.Height, static_cast<unsigned long long>(c->generation), reuse);
  if (c->sr_layout)
    ACO_LOG("hdr: layout render=%ux%u output=%ux%u generation=%llu physical-reuse=%d", d.Width, d.Height,
            layout.output.width, layout.output.height, static_cast<unsigned long long>(c->generation), reuse);
  return true;
}

void leaving_borderless(IDXGISwapChain* chain) {
  const auto c = carrier(chain);
  if (!c) return;
  std::lock_guard lock(c->mutex);
  retire_hdr(chain, *c.Get());
}

void set_windowed(IDXGISwapChain* chain, BOOL windowed) {
  const auto c = carrier(chain);
  if (!c) return;
  std::lock_guard lock(c->mutex);
  c->logical.Windowed = windowed;
}

std::string status(DumpRequest dump) {
  if (dump != DumpRequest::none && !aco::lab_active()) return "{\"error\":\"HDR readback requires a lab\"}";
  ComPtr<Carrier> c;
  {
    std::lock_guard lock(g_owner_mutex);
    c = g_owner;
  }
  if (!c) return "{\"carrier\":false}";
  std::lock_guard lock(c->mutex);
  if (dump == DumpRequest::stereo_pair && !c->wide_active)
    return "{\"error\":\"native HDR SBS carrier is inactive\"}";
  if (c->wide_active && dump != DumpRequest::none && dump != DumpRequest::stereo_pair)
    return "{\"error\":\"use hdr dump stereo with the native HDR SBS carrier\"}";
  if (dump == DumpRequest::movie && !profile().scene_fit) return "{\"error\":\"movie probe is available only in Unity\"}";
  if (dump != DumpRequest::none) c->dump_next = dump;
  char reply[1024];
  std::snprintf(reply, sizeof(reply),
                "{\"carrier\":true,\"active\":%s,\"real_format\":%d,\"logical_format\":%d,"
                "\"world\":%llu,\"world_alias\":%llu,\"paper_white\":%llu,\"stock\":%llu,\"display_peak\":%.1f,"
                "\"receipt\":%u,\"dump_pending\":%s,\"dump_frame\":%llu,\"dump_receipt\":%u,\"dump_kind\":\"%s\","
                "\"dump_world_inputs\":%s}",
                c->display.monitor ? "true" : "false", c->retired_hdr ? int(c->logical.BufferDesc.Format) : int(kHdr),
                int(c->logical.BufferDesc.Format), static_cast<unsigned long long>(c->world_frames),
                static_cast<unsigned long long>(c->unity_alias_frames),
                static_cast<unsigned long long>(c->sdr_frames), static_cast<unsigned long long>(c->stock_frames),
                c->display.max_nits, c->last_receipt, c->dump_next != DumpRequest::none ? "true" : "false",
                static_cast<unsigned long long>(c->dump_frame), c->dump_receipt, c->dump_kind,
                c->dump_world_inputs ? "true" : "false");
  if (c->desktop) {
    // `[hdr] desktop`: the route, its plan and the composition's nits.
    char desk[400];
    std::snprintf(desk, sizeof(desk),
                  ",\"desktop\":{\"output\":[%u,%u],\"dlss\":%s,\"scale\":%.4f,\"planned\":%s,\"target\":[%u,%u,%u,%u],"
                  "\"shown\":[%u,%u],\"mode\":\"%s\",\"paper_white\":%.0f,\"peak\":%.0f}}",
                  c->output.width, c->output.height, c->desktop_dlss ? "true" : "false", c->desktop_scale,
                  c->desktop_planned ? "true" : "false", c->sr_target.render.width, c->sr_target.render.height,
                  c->sr_target.output.width, c->sr_target.output.height, c->sr_shown.width, c->sr_shown.height,
                  c->retired_hdr ? "sdr" : !c->desktop_dlss ? "native" : !c->desktop_planned ? "waiting"
                  : c->sr_target.split() ? (c->split_client.load() ? "dlss" : "dlss-pending") : "dlaa",
                  c->paper, peak_nits(*c.Get()));
    std::string with(reply);
    with.pop_back();
    with += desk;
    std::snprintf(reply, sizeof(reply), "%s", with.c_str());
  }
  if (c->wide_probe) {
    char wide[400];
    std::snprintf(wide, sizeof(wide),
                  ",\"native_sbs\":{\"active\":%s,\"transport\":\"%s\",\"physical\":[%u,%u],\"eye\":[%u,%u],\"epoch\":%llu,"
                  "\"world_submitted\":%llu,\"movie_submitted\":%llu,\"dump_present\":%llu}}",
                  c->wide_active && c->display.monitor ? "true" : "false", c->headless_wide ? "quiver" : "wayland",
                  c->display.width, c->display.height,
                  c->output.width, c->output.height, static_cast<unsigned long long>(c->generation),
                  static_cast<unsigned long long>(c->wide_world_frames), static_cast<unsigned long long>(c->wide_movie_frames),
                  static_cast<unsigned long long>(c->wide_dump_serial));
    std::string result(reply);
    result.pop_back();
    return result + wide;
  }
  if (!c->sr_layout) return reply;
  const auto render = render_extent(*c.Get());
  char layout[704];
  std::snprintf(layout, sizeof(layout),
                ",\"sr_layout\":{\"render\":[%u,%u],\"output\":[%u,%u],\"generation\":%llu,\"spatial_only\":%s},"
                "\"hdr_sr\":{\"armed\":%s,\"composed\":%llu,\"mirrored\":%llu,\"submitted\":%llu,\"status\":\"%s\","
                "\"hud_path\":\"%s\",\"dump_hud_path\":\"%s\","
                "\"dump_inputs\":%s,\"dump_sr_frame\":%llu,"
                "\"dump_sr_generation\":%llu,\"dump_sr_reset\":%s}}",
                render.width, render.height, c->output.width, c->output.height,
                static_cast<unsigned long long>(c->generation), can_evaluate(*c.Get()) ? "false" : "true",
                c->sr_eval ? "true" : "false",
                static_cast<unsigned long long>(c->sr_frames), static_cast<unsigned long long>(c->sr_mirrored),
                static_cast<unsigned long long>(c->sr_submitted),
                c->last_sr.status, hud_name(c->sr_hud_path), hud_name(c->dump_hud_path),
                c->dump_sr_inputs ? "true" : "false",
                static_cast<unsigned long long>(c->dump_sr_frame), static_cast<unsigned long long>(c->dump_sr_generation),
                c->dump_sr_reset ? "true" : "false");
  std::string result(reply);
  result.pop_back();
  result += layout;
  if (fg_configured()) {
    result.pop_back();
    result += ",\"hdr_fg_bootstrap_worlds\":" + std::to_string(c->bootstrap_worlds) +
              ",\"hdr_fg_sources\":" + std::to_string(c->fg_sources) +
              ",\"hdr_fg_spatial_sources\":" + std::to_string(c->fg_spatial_sources) + "}";
  }
  return result;
}

}  // namespace anvil11::hdr

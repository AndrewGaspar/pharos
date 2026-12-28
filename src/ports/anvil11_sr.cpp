#include "ports/anvil11_sr.h"

#include <d3d10.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <numeric>
#include <vector>

#include "core/d3d11_forward.h"
#include "core/function_key.h"
#include "core/hook.h"
#include "core/hyprland.h"
#include "core/log.h"
#include "core/vtidx.h"
#include "dlss/color_blit.h"
#include "dlss/ngx.h"
#include "dlss/sr_settings.h"
#include "dlss/upscaler.h"
#include "fg/camera.h"
#include "fg/dxvk_interop.h"
#include "fg/fg_d3d12.h"
#include "fsr/fsr.h"
#include "ports/anvil11_config.h"
#include "ports/anvil11_vert_cull.h"
#include "ports/anvil11_coordinates.h"
#include "ports/anvil11_eye_history.h"
#include "ports/anvil11_fg.h"
#include "ports/anvil11_hdr_runtime.h"
#include "ports/anvil11_hdr_fg.h"
#include "ports/anvil11_hdr_hud.h"
#include "ports/anvil11_profile.h"
#include "ports/anvil11_scene_placement.h"
#include "ports/anvil11_stereo.h"
#include "ports/anvil11_stereo_camera.h"
#include "ports/anvil11_stereo_display.h"
#ifdef ANVIL11_STEREO_REPLAY
#include "stereo/record.h"
#endif
#include "ports/anvil11_trace.h"
#include "ports/lumiere_movie_fit.h"

using Microsoft::WRL::ComPtr;
using namespace aco;
using namespace aco::vt;

namespace anvil11::sr {
thread_local bool t_internal = false;

namespace {

// ---- the game's passes, by pixel shader (the port's profile: gaslight_profile.cpp, lumiere_profile.cpp) ----
// DXGI may reuse a released shader's address. The role belongs to the actual D3D11 object.
constexpr GUID kPassRoleTag{0x93ca6cbb, 0x7f49, 0x4e51, {0xaa, 0xb0, 0xba, 0x26, 0xe5, 0xb2, 0xa5, 0x05}};

Role role_of(ID3D11PixelShader* ps) {
  Role role = kNone;
  UINT bytes = sizeof(role);
  if (!ps || FAILED(ps->GetPrivateData(kPassRoleTag, &bytes, &role)) || bytes != sizeof(role) ||
      role <= kNone || role >= kRoles)
    return kNone;
  return role;
}

// ---- the main camera buffer (the profile's CamLayout; Syndicate: b2, 656 bytes = 41 float4 rows,
// docs/GASLIGHT.md, "Camera constants") ----
const CamLayout& L = profile().cam;
const UINT kCamBytes = std::min(L.bytes, kMaxCamBytes);
struct Cam {
  float r[kMaxCamBytes / 16][4];
};

thread_local unsigned t_eye = 0;
std::atomic<bool> g_stereo_active{false};
std::atomic<bool> g_native_fg_stereo{false};
bool eye_sources_active() {
  return g_stereo_active.load(std::memory_order_relaxed) || g_native_fg_stereo.load(std::memory_order_relaxed);
}
unsigned current_eye() { return eye_sources_active() ? t_eye : 0; }

struct EyeInput {
  Cam camera{};
  uint64_t frame = kNoFrame;
  bool ambiguous = false;
  ID3D11CommandList* depth_list = nullptr;  // identity during the submitted simulation frame
  float jitter_x = 0, jitter_y = 0;
};
struct FgHudLayer {
  uint64_t frame = kNoFrame;
  bool valid = false;
  ComPtr<ID3D11Texture2D> layer, composited;
  ComPtr<ID3D11ShaderResourceView> srv;
  ComPtr<ID3D11RenderTargetView> rtv;
  ComPtr<ID3D11PixelShader> shader;
  ComPtr<ID3D11BlendState> blend;
  float blend_factor[4]{};
};
struct EyeScene {
  std::atomic<uint64_t> graded{kNoFrame};
  std::atomic<bool> ui_phase{false};
  uint64_t ui_redirected = kNoFrame;
  uint64_t ui_unjittered = kNoFrame;
  uint64_t presented = kNoFrame;
  uint64_t upscaled = kNoFrame;
  uint64_t output_frame = kNoFrame;
  ComPtr<ID3D11Texture2D> output;
  ComPtr<ID3D11RenderTargetView> output_rtv;
  uint64_t fitted_copy = kNoFrame;
  SceneRect fitted_rect{};
  uint64_t fitted_source_frame = kNoFrame;
  ComPtr<ID3D11Texture2D> fitted_source;
  ComPtr<ID3D11ShaderResourceView> fitted_source_srv;
  bool reset = true;
  ComPtr<ID3D11Texture2D> depth;
  uint64_t depth_frame = kNoFrame;
  ID3D11CommandList* depth_list = nullptr;
  FgHudLayer fg_hud;
};
std::array<EyeInput, 2> g_eye_input;  // g_cam_mu
std::array<EyeScene, 2> g_eye_scene;


std::atomic<bool> g_installed{false};
std::atomic<bool> g_display_configured{false};
std::atomic<UINT> g_selected_adapter_vendor{0};
// The vendor DXGI presents for the same adapter (DXVK presents an NVIDIA GPU as AMD's while NVAPI is
// off, and a game profile can present AMD as NVIDIA: the physical vendor above decides DLSS).
std::atomic<UINT> g_dxgi_vendor{0};
// Before the rendering device is selected: the first D3D11 device's (note_first_device), so the
// render scale at startup already has the right backend's ratio.
std::atomic<UINT> g_first_vendor{0}, g_first_dxgi_vendor{0};
enum class Startup { ordinary, native, presented };
std::atomic<Startup> g_startup{Startup::ordinary};
// The port's hooks into the game's own settings code (profile().game), once their checks passed.
const GameHooks* g_game = nullptr;
ID3D11Device* g_dev = nullptr;
ID3D11DeviceContext* g_imm = nullptr;
std::atomic<uint64_t> g_frame{0};  // Presents so far: the index of the frame being built
// The scene's render size (the main camera's row 32 is 1 / it): the back buffer's render size, or the
// part of it the game draws its scene in (Chain::sw, sh).
std::atomic<UINT> g_rw{0}, g_rh{0};
std::atomic<uint64_t> g_buffer_size{0};  // the game's back buffer, width << 32 | height (game_buffer_size)
std::atomic<UINT> g_dw{0}, g_dh{0};  // the real mode of the last scaled one the game asked for or was asked to switch to (display_size)

bool main_view(const Cam& c) {
  const UINT rw = g_rw.load(std::memory_order_relaxed), rh = g_rh.load(std::memory_order_relaxed);
  if (!rw || !rh) return false;
  const float* pw = c.r[L.proj + 3];
  const float* uv = c.r[L.clip_uv];
  if (pw[0] != 0 || pw[1] != 0 || pw[2] != -1 || pw[3] != 0) return false;  // perspective, w = -z
  // The game computes this row from the render size: at some sizes it is 0.49999997 (2970x835, live r90).
  auto close = [](float v, float want) { return std::fabs(v - want) < 1e-5f; };
  if (!close(uv[0], 0.5f) || !close(uv[1], -0.5f) || !close(uv[2], 0.5f) || !close(uv[3], 0.5f)) return false;
  if (std::fabs(c.r[L.inv_size][0] * float(rw) - 1) > 1e-3f || std::fabs(c.r[L.inv_size][1] * float(rh) - 1) > 1e-3f)
    return false;
  return c.r[L.proj][0] > 0 && c.r[L.proj + 1][1] > 0;
}

// Clip-space translation by (jx, jy) in NDC: P' = J P for the projection and both view-projections,
// (J P)^-1 = P^-1 J^-1 for the inverses (their fourth column).
void apply_jitter(Cam& c, float jx, float jy) {
  stereo_camera::offset_clip(c.r, L, jx, jy);
}

// Vert+ (set_vert_plus; Lumière): a scene narrower than min_aspect keeps min_aspect's horizontal
// field of view. The game's projection keeps its vertical one (Hor+), so the main camera's clip x and
// y are scaled by k = aspect / min_aspect: P' = S P for the projection and both view-projections,
// (S P)^-1 = P^-1 S^-1 for the inverses (their first two columns). 0: off.
// The game's GPU culling has its own frustum planes and occlusion camera (anvil11_vert_cull.h), which
// are widened by the same k as they are uploaded (cull_upload). Vert+ waits until one of the profile's
// culling shaders is created: without the known layout the camera stays native (16:9's vertical view,
// less to the sides), as a wider picture than the culling would lose geometry at its edges.
std::atomic<float> g_vert_min{0};
std::atomic<bool> g_cull_known{false};
// The last main camera Vert+ widened: its frame and its native y scale / x scale. The culling buffers
// are widened only while b2 is (a main camera of another size, which main_view rejects, keeps both
// native), and their aspect is checked against that camera's.
std::atomic<uint64_t> g_vert_frame{~0ull};
std::atomic<float> g_vert_aspect{0};
float vert_zoom() {
  if (!g_cull_known.load(std::memory_order_relaxed)) return 1.0f;
  return stereo_camera::vertical_zoom(g_vert_min.load(std::memory_order_relaxed), g_rw.load(std::memory_order_relaxed),
                                      g_rh.load(std::memory_order_relaxed));
}

float halton(int i, int b) {
  float f = 1, r = 0;
  while (i > 0) {
    f /= float(b);
    r += f * float(i % b);
    i /= b;
  }
  return r;
}
std::atomic<int> g_phases{8};
// The frame's jitter in render pixels: the image moves right by x and down by y.
void jitter_px(uint64_t index, float* x, float* y) {
  int n = std::max(1, g_phases.load(std::memory_order_relaxed));
  int k = int(index % uint64_t(n)) + 1;
  *x = halton(k, 2) - 0.5f;
  *y = halton(k, 3) - 0.5f;
}

std::atomic<bool> g_routing{false};    // the frame goes through Gaslight (a held render size, or SR on)
std::atomic<bool> g_hdr_layout{false};  // this owner's logical buffer is supplied directly by HDR
std::atomic<bool> g_hdr_game_mode{false};  // the active HDR split can request its verified render extent
// The render scale an HDR split asks the game for: the streams' two thirds, or the desktop's
// configured DLSS scale (`[hdr] desktop`). Read by wanted_scale under g_mu, so it is published here.
std::atomic<float> g_hdr_scale{2.0f / 3.0f};
// DLAA on the HDR desktop: NGX evaluates the carrier's native-size scene (no split).
std::atomic<bool> g_hdr_native{false};
// `[hdr] desktop`: the first game swapchain has decided whether HDR owns DLSS. Until then (and the
// first 120 frames) the game starts at its native mode, as the Quiver HDR route does.
std::atomic<bool> g_hdr_desktop_settled{false};
std::atomic<IDXGISwapChain*> g_hdr_stream_quality_owner{nullptr};
std::atomic<bool> g_hdr_feature_failed{false};  // first failed creation on the current HDR owner
std::atomic<bool> g_hdr_mode_failed{false};
hdr::StreamSrRequest g_hdr_mode_request;  // guarded by g_mu
std::atomic<bool> g_hdr_eval{false};
std::atomic<uint64_t> g_hdr_generation{0};
std::atomic<uint64_t> g_hdr_epoch{0};  // Never reused across chain replacement or resize.
std::atomic<bool> g_jitter_on{false};  // SR is on and DLSS can run: main-camera uploads are jittered
std::atomic<bool> g_motion_flags_on{false};
std::atomic<int> g_lag{0};             // deferred lists run this many frames after they are recorded

std::mutex g_cam_mu;
Cam g_cur{};                          // the main camera as the game wrote it (unjittered), immediate context
uint64_t g_cur_frame = ~0ull;
ID3D11Buffer* g_imm_b2 = nullptr;     // the immediate context's camera buffer
bool g_imm_jittered = false;          // its last upload was jittered by us
Cam g_imm_orig{};

// Mapped camera buffers until their Unmap.
struct MapRec {
  ID3D11DeviceContext* ctx;
  ID3D11Resource* r;
  void* p;
  uint64_t hdr_generation;
  UINT bytes;  // kCamBytes, or a culling buffer's size (cull_upload)
};
std::mutex g_map_mu;
std::vector<MapRec> g_maps;
std::atomic<int> g_nmaps{0};
std::unordered_map<ID3D11DeviceContext*, uint64_t> g_ctx_index;  // deferred: jitter index of its last upload
std::unordered_map<ID3D11CommandList*, uint64_t> g_list_index;
std::unordered_map<ID3D11DeviceContext*, ComPtr<ID3D11Texture2D>> g_fg_depth_lists;  // g_map_mu
constexpr GUID kFgDepthTag{0xe1c9370c, 0x1851, 0x4f5a, {0x9e, 0xe0, 0x0b, 0xe5, 0xd0, 0x79, 0xe8, 0xd1}};
constexpr GUID kHdrDepthTag{0x327e2810, 0x44ea, 0x4f99, {0xac, 0x3c, 0x0b, 0x28, 0x17, 0x28, 0x02, 0x43}};
constexpr GUID kHdrDepthSourceTag{0x2ee74782, 0x5b73, 0x458e, {0x85, 0x7b, 0xa4, 0x30, 0x91, 0xb4, 0x84, 0xd2}};
constexpr GUID kHdrCameraTag{0x330d08bf, 0x20c5, 0x4951, {0xad, 0xb2, 0x0b, 0x7b, 0x61, 0xe4, 0xc3, 0xcf}};
struct HdrCamera {
  Cam camera{};
  uint64_t epoch = 0;
  uint64_t upload_frame = kNoFrame;
  float jitter_x = 0, jitter_y = 0;  // render pixels, as submitted; `camera` itself is unjittered
};
struct HdrUpload {
  ComPtr<ID3D11Buffer> buffer;
  HdrCamera camera;
};
struct HdrRecording {
  std::array<HdrUpload, 8> uploads;
  unsigned next_upload = 0;
  ComPtr<ID3D11Texture2D> depth, source;
  HdrCamera bound;
  bool observed_depth = false;
};
std::unordered_map<ID3D11DeviceContext*, HdrRecording> g_hdr_recordings;  // g_map_mu
// Native motion flags are drawn in a deferred list. Record the bindings with the list and
// publish them only after that list executes on the immediate context.
struct MotionInputs {
  ComPtr<ID3D11Texture2D> flags, depth;
};
struct MotionList {
  MotionInputs inputs;
  int next = kMotionBase;
};
std::unordered_map<ID3D11DeviceContext*, MotionList> g_motion_lists;  // g_map_mu
constexpr GUID kMotionFlagsTag{0x267ac7b5, 0x1eab, 0x4319, {0x97, 0x03, 0xc1, 0x01, 0xd7, 0xda, 0xdd, 0x69}};
constexpr GUID kMotionDepthTag{0xcdb3a2c4, 0xfb7e, 0x4a93, {0x93, 0x76, 0x6a, 0xf1, 0x4e, 0xec, 0x7e, 0x33}};

// The linear-depth RT and graded-scene flag are attached to the actual deferred list. Replay
// executes the same list, so each eye earns fresh inputs only after its execution on the GPU.
struct SceneList {
  ComPtr<ID3D11Texture2D> depth;
  bool graded = false, ambiguous_depth = false;
};
std::unordered_map<ID3D11DeviceContext*, SceneList> g_scene_lists;  // g_map_mu
constexpr GUID kStereoDepthTag{0x0db43e11, 0xd528, 0x4d90, {0x85, 0x24, 0xde, 0x3d, 0x96, 0x00, 0xc1, 0xa8}};
constexpr GUID kStereoGradeTag{0xea410ef3, 0x50b4, 0x4c67, {0x8d, 0xc1, 0x9c, 0x91, 0xc3, 0x97, 0x94, 0xb7}};

// Statistics (reported every few hundred frames and by `quiver lab call <instance> sr`).
struct Stats {
  std::atomic<uint64_t> cam_imm{0}, cam_def{0}, jit_imm{0}, jit_def{0}, cam_other{0}, updates{0};
  std::atomic<uint64_t> lists_match{0}, lists_mismatch{0};
  std::atomic<uint64_t> composites{0}, dlss_ok{0}, dlss_fail{0}, spatial{0}, copies{0}, present_blits{0};
  std::atomic<uint64_t> kept{0};  // composites left to the game (its own frame)
  std::atomic<int64_t> gap_us{0};  // the longest time between two Presents since the last stats line
  std::atomic<uint64_t> ui_redirects{0}, ui_unjitter{0};
  std::atomic<int64_t> delta_hist[5]{};  // index - executing frame, -2..2
  // Vert+ on the culling buffers: widened (the main camera's) and left (other cameras').
  std::atomic<uint64_t> cull_planes{0}, cull_planes_other{0}, cull_hzb{0}, cull_hzb_other{0};
} st;
std::atomic<int> g_last_result{0};
std::atomic<int64_t> g_last_eval_us{0};

// ---- the swapchain ----
std::mutex g_mu;  // swapchain and SR resources (render thread, lab thread)

// The render scale (live). The game picks its resolution from the display modes it is shown, so a
// new scale reaches the render size when the game next enumerates the modes and resizes
// (docs/GASLIGHT.md, "Live render scale"). Guarded by g_modes_mu.
std::mutex g_modes_mu;
float g_scale = 1.0f;     // the scale the options ask for
float g_floor = 0;        // the smallest scale the game survives with the current display (below)
UINT scaled_by(UINT v, float s) { return std::max(1u, UINT(std::lround(double(v) * s))); }
float safe_scale(float s, float floor) { return s < 1.0f && s < floor ? std::min(1.0f, floor) : s; }
struct Size;
float cur_scale() {
  std::lock_guard lk(g_modes_mu);
  return safe_scale(g_scale, g_floor);
}
// The smallest render scale (docs/GASLIGHT.md, "Smallest render size"; measured, runs r20-r76).
// On a desktop of a shape the game knows it takes any scaled mode (0.333 runs on 16:9, 16:10, 4:3,
// 5:4, 64:27, 43:18 and 12:5 desktops). On any other shape (2868x1320, a phone's; 5120x1440, 32:9)
// it exits during startup unless the list holds a 4:3, 5:4, 16:9 or 16:10 mode at least 720 lines
// tall: on 2868x1320 0.6 runs (1600x1200 and 1920x1200 shown 720 tall) and 0.598 exits. So on
// such a desktop the scale is raised until its tallest common-aspect mode is shown min_mode_h tall.
bool aspect_near(UINT w, UINT h, double a) { return h && std::fabs(double(w) / double(h) / a - 1.0) < 0.015; }
bool common_aspect(UINT w, UINT h) {
  return aspect_near(w, h, 4.0 / 3) || aspect_near(w, h, 5.0 / 4) || aspect_near(w, h, 16.0 / 9) ||
         aspect_near(w, h, 16.0 / 10);
}
bool known_desktop_aspect(UINT w, UINT h) {
  return common_aspect(w, h) || aspect_near(w, h, 64.0 / 27) || aspect_near(w, h, 43.0 / 18) ||
         aspect_near(w, h, 12.0 / 5);
}
float scale_floor(UINT desk_w, UINT desk_h, const std::vector<std::pair<UINT, UINT>>& modes) {
  const int min_h = config().min_mode_h;
  if (min_h <= 0 || !desk_w || known_desktop_aspect(desk_w, desk_h)) return 0;
  UINT tallest = 0;
  for (auto& [w, h] : modes)
    if (common_aspect(w, h)) tallest = std::max(tallest, h);
  if (tallest <= UINT(min_h)) return 1.0f;
  float s = float(double(min_h) / double(tallest));  // the smallest scale that shows it min_h tall
  while (scaled_by(tallest, s) < UINT(min_h)) s = std::nextafter(s, 2.0f);
  return s;
}
UINT scaled(UINT v) { return scaled_by(v, cur_scale()); }
// Display modes as the game was shown them (scaled) and the real ones, so its choice maps back. One
// generation per scale the game enumerated the modes at, newest last: a shown size is looked up in
// the newest generation first (the list the game has now), then in older ones (a size the game
// kept from before a scale change).
struct Size {
  UINT w = 0, h = 0;
  bool operator==(const Size& o) const { return w == o.w && h == o.h; }
};
// A packed Quiver stream has a dedicated, double-width display.
std::atomic<uint64_t> g_carrier{0};
Size stream_carrier() {
  const uint64_t size = g_carrier.load();
  return {UINT(size >> 32), UINT(size)};
}
bool game_surface(IDXGISwapChain* sc, HWND window) {
  ComPtr<ID3D11Device> device;
  return stereo_display::game_window(window) &&
         SUCCEEDED(sc->GetDevice(IID_PPV_ARGS(&device))) && device.Get() == g_dev;
}
void refresh_carrier(HWND window) {
  if (!aco::display_hint_sbs()) return;
  InternalScope internal;
  MONITORINFO info{sizeof(info)};
  if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY), &info)) return;
  const LONG w = info.rcMonitor.right - info.rcMonitor.left, h = info.rcMonitor.bottom - info.rcMonitor.top;
  if (w < 512 || w > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || (w & 1) || h < 144 ||
      h > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) return;
  g_carrier.store((uint64_t(w) << 32) | UINT(h));
}
bool desktop_transport_available() {
  return stereo_display::native_full_transport_available();
}
bool desktop_transport_requested() { return desktop_transport_available() && stereo_display::desktop_full_requested(); }
// The hypxr Wine-Wayland/DXVK build can present a 2W buffer behind a W-wide client.
Size carrier_for(IDXGISwapChain* chain, HWND window) {
  if (!game_surface(chain, window)) return {};
  if (aco::display_hint_sbs()) {
    refresh_carrier(window);
    return stream_carrier();
  }
  if (!desktop_transport_requested() || !aco::hypr_native_stereo_window(window)) return {};
  InternalScope internal;
  WINDOWINFO wi{sizeof(wi)};
  if (!GetWindowInfo(window, &wi)) return {};
  const LONG w = wi.rcClient.right - wi.rcClient.left, h = wi.rcClient.bottom - wi.rcClient.top;
  if (w < 256 || w > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION / 2 || h < 144 || h > 4320) return {};
  return {UINT(w * 2), UINT(h)};
}
std::atomic<IDXGISwapChain*> g_wide_owner{nullptr};
// A real mode's size at render scale s: the size the game renders at (its client size).
Size client_of(UINT w, UINT h, float s) {
  if (w && stream_carrier() == Size{w, h}) w /= 2;
  if (s >= 1.0f || !w || !h) return {w, h};
  const Size r{scaled_by(w, s), scaled_by(h, s)};
  // Desktop HDR copies between the game's scene targets and the split's buffer, so both need one
  // size. Unity makes the targets at the row it was shown: 1708x1067 for 2560x1600's 1707x1067,
  // and with a pixel between them neither HDR nor DLSS ran and the picture stayed in the middle
  // third (live, r142). A row that differs by rounding only is taken as the render size.
  if (profile().mode_shape && hdr::desktop_requested()) {
    Size row = r;
    profile().mode_shape(r.w, r.h, &row.w, &row.h);
    if (row.h == r.h && std::abs(int(row.w) - int(r.w)) <= 4) return row;
  }
  return r;
}
// A real mode's size at render scale s, as the game is shown it in mode lists and desktop queries
// (profile().mode_shape; otherwise its render size).
Size shown_of(UINT w, UINT h, float s) {
  const Size r = client_of(w, h, s);
  if (!profile().mode_shape || !w || !h) return r;
  Size out = r;
  profile().mode_shape(r.w, r.h, &out.w, &out.h);
  return out;
}
struct ModeGen {
  float scale;
  std::vector<std::pair<Size, Size>> map;  // shown -> real (and the render size -> real when they differ)
};
std::vector<ModeGen> g_gens;
// The mode the game last resized to, as it asked for it and as the swapchain got it. The game keeps
// its mode and asks for it again whenever it re-enters fullscreen (focus regained), whatever the
// list says now (live, r19): that size keeps its real mode, even if the newest list maps it to
// another one.
Size g_game_mode, g_game_real;
Size g_applied_client, g_applied_render;  // g_modes_mu; the HWND client and game buffer extents
float g_logged_scale = 0;  // the configured scale last logged (before_present)
// Live render scale: the window procedure's request (anvil11.cpp) and whether one is outstanding.
LiveRequestFn g_live_request = nullptr;
bool g_live_pending = false;  // g_mu
uint64_t g_live_retry = 0;
// [display] resolution / refresh as last seen, and the real mode they ask for (0: keep the game's).
std::string g_logged_res = "game", g_logged_refresh = "game";
Size g_live_res;              // g_mu
unsigned g_live_refresh = 0;  // g_mu
Size g_hdr_stream_mode;       // g_mu, queued once per owner's native stream extent
bool g_live_hdr_stream = false;  // g_mu
// The desktop at startup and the real modes of the last list the game was shown (begin_modes).
Size g_desk;                                   // g_modes_mu
std::vector<std::pair<UINT, UINT>> g_real_modes;  // g_modes_mu
bool real_of(UINT w, UINT h, UINT* rw, UINT* rh) {
  std::lock_guard lk(g_modes_mu);
  if (g_game_real.w && g_game_mode == Size{w, h}) {
    *rw = g_game_real.w;
    *rh = g_game_real.h;
    return true;
  }
  for (auto g = g_gens.rbegin(); g != g_gens.rend(); ++g)
    for (auto& [shown, real] : g->map)
      if (shown == Size{w, h}) {
        *rw = real.w;
        *rh = real.h;
        return true;
      }
  return false;
}
}  // namespace (reopened below)

bool hdr_mode_sizes(unsigned w, unsigned h, float scale, unsigned* rw, unsigned* rh, unsigned* sw, unsigned* sh) {
  std::lock_guard lk(g_modes_mu);
  const float s = safe_scale(scale, g_floor);
  if (s >= 1.0f || !w || !h) return false;
  const Size client = client_of(w, h, s), shown = shown_of(w, h, s);
  *rw = client.w;
  *rh = client.h;
  *sw = shown.w;
  *sh = shown.h;
  return true;
}

namespace {
struct Chain {
  IDXGISwapChain* sc = nullptr;  // identity only
  UINT dw = 0, dh = 0, rw = 0, rh = 0;
  // The scene (the composite's target, DLSS's input) and DLSS's output. Normally the render size and
  // the display size. A game that draws a narrower frame inside its back buffer (Unity on a display
  // narrower than 16:9: a 16:9 scene placed by its final copy's viewport; profile().scene_fit) has
  // a smaller scene, and the output is that scene scaled as the back buffer is (dw / rw, dh / rh).
  UINT sw = 0, sh = 0, ow = 0, oh = 0;
  DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
  bool virt = false;
  HWND window = nullptr;
  ComPtr<ID3D11Texture2D> virt_tex;
  ComPtr<ID3D11ShaderResourceView> virt_srv;
  // Display-sized, completed eye (the real DXGI buffer on ordinary displays).
  ComPtr<ID3D11Texture2D> real_bb;
  // The DXGI surface. An opt-in native Wayland window may first map at its
  // ordinary width. The game retains its eye texture while the surface grows.
  ComPtr<ID3D11Texture2D> carrier;
  bool desktop_single_pane = false;
  ULONGLONG next_map_check = 0;
  ComPtr<ID3D11RenderTargetView> desktop_carrier_rtv;
  ComPtr<ID3D11ShaderResourceView> desktop_eye_srv;
  ComPtr<ID3D11RenderTargetView> real_rtv;
} C;

struct EyeFeature {
  NVSDK_NGX_Handle* handle = nullptr;
  UINT rw = 0, rh = 0, dw = 0, dh = 0;
  std::string preset;
  bool tried = false, hdr = false;
  EyeHistory<Cam> history;
  // The backend whose evaluation the history belongs to (a switch resets it), and FSR's sizes.
  int history_backend = -1;
  UINT fsr_rw = 0, fsr_rh = 0, fsr_dw = 0, fsr_dh = 0;
};

// ---- SR resources ----
struct FgEyeSnapshot {
  ComPtr<ID3D11Texture2D> motion, depth, hudless;
  ComPtr<ID3D11Texture2D> placed_hudless;
  ComPtr<ID3D11RenderTargetView> placed_hudless_rtv;
  ComPtr<ID3D11ShaderResourceView> raw_hudless_srv;
  ID3D11Resource* raw_hudless_key = nullptr;
  FgCamera camera{};
  UINT width = 0, height = 0;
  float jitter_x = 0, jitter_y = 0;
  uint64_t frame = kNoFrame;
  bool has_hudless = false;
};
struct NativeFgView {
  EyeHistory<Cam> history;
  Cam camera{};
  ComPtr<ID3D11Texture2D> scene;
  uint64_t pending = kNoFrame;
  bool candidate = false;
};

struct Res {
  bool tried = false, ok = false;
  ComPtr<ID3DDeviceContextState> state;
  ComPtr<ID3D11ComputeShader> cs_mv, cs_blit;
  ComPtr<ID3D11VertexShader> vs_full;
  ComPtr<ID3D11PixelShader> ps_blit;
  ComPtr<ID3D11Buffer> cb;
  ComPtr<ID3D11SamplerState> linear;
  ComPtr<ID3D11RasterizerState> rs;
  ComPtr<ID3D11DepthStencilState> dss;
  ComPtr<ID3D11BlendState> blend;
  // Display size.
  UINT ow = 0, oh = 0;
  ComPtr<ID3D11Texture2D> out;
  ComPtr<ID3D11RenderTargetView> out_rtv;
  ComPtr<ID3D11ShaderResourceView> out_srv;
  ComPtr<ID3D11UnorderedAccessView> out_uav;
  // Render size.
  UINT mw = 0, mh = 0;
  ComPtr<ID3D11Texture2D> mv;
  ComPtr<ID3D11UnorderedAccessView> mv_uav;
  ComPtr<ID3D11ShaderResourceView> mv_srv;  // FSR's motion vector input
  ComPtr<ID3D11Texture2D> fg_hudless, fg_depth;
  bool fg_snapshot = false;
  FgCamera fg_camera{};
  uint64_t fg_frame = ~0ull, fg_copy = ~0ull;
  float fg_jx = 0, fg_jy = 0;
  std::array<NativeFgView, 2> fg_native;
  std::array<FgEyeSnapshot, 2> fg_eye;
  MotionInputs motion;
  uint64_t motion_frame = ~0ull;
  ComPtr<ID3D11ShaderResourceView> scene_srv, depth_srv;
  ID3D11Resource* scene_key = nullptr;
  ID3D11Resource* depth_key = nullptr;
  // The UI pass's targets and their display-size twins.
  ComPtr<ID3D11Texture2D> ui_game, ui_twin, ui_depth_game, ui_depth_twin;
  ComPtr<ID3D11ShaderResourceView> ui_twin_srv;
  std::vector<std::pair<ComPtr<ID3D11View>, ComPtr<ID3D11View>>> subs;  // game view -> twin view
  bool ui_depth_refused = false;
  std::array<EyeFeature, 2> features;
  ComPtr<ID3D11Texture2D> hdr_exposure;
  std::vector<NVSDK_NGX_Handle*> retired_features;
  ngx::Params create_p, eval_p;  // reused only during serial execution on the immediate context
  EyeStamp output;
} S;

std::mutex g_depth_mu;
ComPtr<ID3D11Texture2D> g_depth;  // the R32F copy of the device depth (linear-depth pass, RT1)
ComPtr<ID3D11Texture2D> g_fg_depth;  // the copy actually submitted on the immediate context this frame
uint64_t g_fg_depth_frame = ~0ull;  // g_depth_mu
ComPtr<ID3D11Texture2D> g_hdr_depth, g_hdr_depth_source;  // g_depth_mu
HdrCamera g_hdr_camera;             // g_depth_mu
uint64_t g_hdr_depth_frame = kNoFrame;

bool same_hdr_camera(const HdrCamera& a, const HdrCamera& b) {
  return a.epoch && a.epoch == b.epoch && a.jitter_x == b.jitter_x && a.jitter_y == b.jitter_y &&
         !std::memcmp(&a.camera, &b.camera, kCamBytes);
}

void note_hdr_depth(ID3D11Texture2D* texture, ID3D11Texture2D* source, const HdrCamera& camera) {
  std::lock_guard lock(g_depth_mu);
  const auto frame = g_frame.load();
  // Gaslight r130 submits the same exact depth draw twice. They can use different
  // CB objects, but byte-identical cameras and the same source/destination.
  const bool duplicate = g_hdr_depth.Get() == texture && g_hdr_depth_source.Get() == source &&
                         same_hdr_camera(g_hdr_camera, camera);
  const bool usable = texture && source && camera.epoch == g_hdr_epoch.load() &&
                      (g_hdr_depth_frame != frame || duplicate);
  g_hdr_depth_frame = frame;
  g_hdr_depth = usable ? texture : nullptr;
  g_hdr_depth_source = usable ? source : nullptr;
  g_hdr_camera = camera;
}

void note_fg_depth(ID3D11Texture2D* depth) {
  const uint64_t frame = g_frame.load();
  // Two different full-size depth targets in the same frame make the source ambiguous.
  if (g_fg_depth_frame != frame) {
    g_fg_depth_frame = frame;
    g_fg_depth = depth;
  } else if (g_fg_depth.Get() != depth) {
    g_fg_depth.Reset();
  }
}

// F10: flips SR during play; a change of [upscaler] enabled in the ini sets it.
struct Toggle {
  bool value = true, configured = true, down = false, init = false;
  int key = 0;
  void sync() {
    const auto& c = config();
    if (!init || configured != c.sr_enabled) value = c.sr_enabled;
    configured = c.sr_enabled;
    init = true;
    key = function_key(std::string_view(c.toggle_key));
  }
  bool poll() {
    bool pressed = key && (GetAsyncKeyState(key) & 0x8000);
    bool flipped = pressed && !down;
    if (flipped) value = !value;
    down = pressed;
    return flipped;
  }
} g_toggle;

// The immediate context's viewports and scissors as the game set them, and whether the UI target
// is redirected to its twin now.
struct Imm {
  D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
  UINT nvp = 0;
  D3D11_RECT sc[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
  UINT nsc = 0;
  bool redirect = false;
};
std::array<Imm, 2> g_eye_bindings;

Imm& immediate() { return g_eye_bindings[current_eye()]; }

template <typename V>
ComPtr<ID3D11Texture2D> texture(V* view) {
  ComPtr<ID3D11Texture2D> tex;
  if (view) {
    ComPtr<ID3D11Resource> res;
    view->GetResource(&res);
    res.As(&tex);
  }
  return tex;
}

void note_motion_draw(ID3D11DeviceContext* ctx, Role role, UINT count, UINT start) {
  if (!g_motion_flags_on.load(std::memory_order_relaxed) || ctx == g_imm) return;
  std::lock_guard lk(g_map_mu);
  if (role == kMotionBase) g_motion_lists.erase(ctx);
  const auto previous = g_motion_lists.find(ctx);
  if (role != kMotionBase &&
      (previous == g_motion_lists.end() || previous->second.next != role)) {
    g_motion_lists.erase(ctx);
    return;
  }
  MotionInputs inputs;
  if (count == 4 && start == 0) {
    ComPtr<ID3D11RenderTargetView> rtv;
    ctx->OMGetRenderTargets(1, &rtv, nullptr);
    ComPtr<ID3D11ShaderResourceView> depth_srv;
    ctx->PSGetShaderResources(0, 1, &depth_srv);
    inputs.flags = texture(rtv.Get());
    inputs.depth = texture(depth_srv.Get());
  }
  if (inputs.flags && inputs.depth) {
    D3D11_TEXTURE2D_DESC packed{}, depth{};
    inputs.flags->GetDesc(&packed);
    inputs.depth->GetDesc(&depth);
    D3D11_VIEWPORT viewport{};
    UINT viewports = 1;
    ctx->RSGetViewports(&viewports, &viewport);
    constexpr UINT required = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    if (packed.Format != DXGI_FORMAT_R10G10B10A2_UNORM || packed.MipLevels != 1 ||
        packed.ArraySize != 1 || packed.SampleDesc.Count != 1 || (packed.BindFlags & required) != required ||
        depth.Format != DXGI_FORMAT_R32_FLOAT || depth.SampleDesc.Count != 1 || depth.MipLevels != 1 ||
        depth.ArraySize != 1 || packed.Width != depth.Width || packed.Height != depth.Height ||
        viewports != 1 || viewport.TopLeftX != 0 || viewport.TopLeftY != 0 ||
        viewport.Width != float(packed.Width) || viewport.Height != float(packed.Height))
      inputs = {};
  }
  if (!inputs.flags ||
      (previous != g_motion_lists.end() &&
       (previous->second.inputs.flags != inputs.flags || previous->second.inputs.depth != inputs.depth))) {
    g_motion_lists.erase(ctx);
    return;
  }
  g_motion_lists[ctx] = {std::move(inputs), role + 1};
}

// ---- hooked context methods we call ourselves (originals, no recursion) ----
using OMSetRTFn = void(WINAPI*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
using OMSetRTUAVFn = void(WINAPI*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*,
                                   ID3D11DepthStencilView*, UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*);
using SetVPFn = void(WINAPI*)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);
using SetSCFn = void(WINAPI*)(ID3D11DeviceContext*, UINT, const D3D11_RECT*);
using ClearStateFn = void(WINAPI*)(ID3D11DeviceContext*);
using DrawFn = void(WINAPI*)(ID3D11DeviceContext*, UINT, UINT);
using MapFn = HRESULT(WINAPI*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
using UnmapFn = void(WINAPI*)(ID3D11DeviceContext*, ID3D11Resource*, UINT);

void set_rt(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* v, ID3D11DepthStencilView* d) {
  orig<std::remove_pointer_t<OMSetRTFn>>(c, Context_OMSetRenderTargets)(c, n, v, d);
}
void set_vp(ID3D11DeviceContext* c, UINT n, const D3D11_VIEWPORT* v) {
  orig<std::remove_pointer_t<SetVPFn>>(c, Context_RSSetViewports)(c, n, v);
}
void set_sc(ID3D11DeviceContext* c, UINT n, const D3D11_RECT* r) {
  orig<std::remove_pointer_t<SetSCFn>>(c, Context_RSSetScissorRects)(c, n, r);
}
void draw_orig(ID3D11DeviceContext* c, UINT n, UINT s) { orig<std::remove_pointer_t<DrawFn>>(c, Context_Draw)(c, n, s); }

void scaled_viewports(ID3D11DeviceContext* c) {
  D3D11_VIEWPORT v[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
  const float sx = float(C.ow) / float(C.sw), sy = float(C.oh) / float(C.sh);
  for (UINT i = 0; i < immediate().nvp; ++i) {
    v[i] = immediate().vp[i];
    v[i].TopLeftX *= sx;
    v[i].TopLeftY *= sy;
    v[i].Width *= sx;
    v[i].Height *= sy;
  }
  if (immediate().nvp) set_vp(c, immediate().nvp, v);
  D3D11_RECT r[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
  for (UINT i = 0; i < immediate().nsc; ++i) {
    r[i].left = LONG(std::floor(float(immediate().sc[i].left) * sx));
    r[i].top = LONG(std::floor(float(immediate().sc[i].top) * sy));
    r[i].right = LONG(std::ceil(float(immediate().sc[i].right) * sx));
    r[i].bottom = LONG(std::ceil(float(immediate().sc[i].bottom) * sy));
  }
  if (immediate().nsc) set_sc(c, immediate().nsc, r);
}
void game_viewports(ID3D11DeviceContext* c) {
  if (immediate().nvp) set_vp(c, immediate().nvp, immediate().vp);
  if (immediate().nsc) set_sc(c, immediate().nsc, immediate().sc);
}

// ---- shaders ----
constexpr char kMotionCs[] = R"(
Texture2D<float> depth : register(t0);
RWTexture2D<float2> mv : register(u0);
cbuffer C : register(b0) {
  row_major float4x4 cur_to_prev;  // unjittered current clip -> previous clip
  float4 size;                     // render w, h, 1/w, 1/h
  float4 jitter;                   // this frame's jitter in NDC
};
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (id.x >= (uint)size.x || id.y >= (uint)size.y) return;
  float d = depth[id.xy];
  float2 uv = (float2(id.xy) + 0.5) * size.zw;
  float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2) - jitter.xy;
  float4 p = mul(cur_to_prev, float4(ndc, d, 1));
  float2 m = 0;
  if (p.w > 1e-6) {
    float2 pn = p.xy / p.w;
    m = float2(pn.x * 0.5 + 0.5, 0.5 - pn.y * 0.5) - float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
  }
  mv[id.xy] = m;
}
)";

constexpr char kBlitCs[] = R"(
Texture2D<float4> src : register(t0);
SamplerState lin : register(s0);
RWTexture2D<unorm float4> dst : register(u0);
cbuffer C : register(b0) { float4 dsize; uint4 range; };  // range: x0, x1, divider
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  uint x = id.x + range.x;
  if (x >= range.y || id.y >= (uint)dsize.y) return;
  float4 c = src.SampleLevel(lin, (float2(x, id.y) + 0.5) * dsize.zw, 0);
  if (range.z != 0 && x + 2 >= range.y) c = float4(1, 0.75, 0, 1);
  dst[uint2(x, id.y)] = c;
}
)";

ID3DBlob* compile(const char* src, size_t len, const char* entry, const char* target) {
  static pD3DCompile fn = [] {
    HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll");
    return m ? reinterpret_cast<pD3DCompile>(reinterpret_cast<void*>(GetProcAddress(m, "D3DCompile"))) : nullptr;
  }();
  if (!fn) {
    ACO_LOG("sr: d3dcompiler_47.dll not available");
    return nullptr;
  }
  ID3DBlob *code = nullptr, *errors = nullptr;
  HRESULT hr = fn(src, len, entry, nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
  if (errors) {
    ACO_LOG("sr: compile %s: %.*s", entry, int(errors->GetBufferSize()), static_cast<const char*>(errors->GetBufferPointer()));
    errors->Release();
  }
  return SUCCEEDED(hr) ? code : nullptr;
}

bool make_resources() {
  if (S.tried) return S.ok;
  S.tried = true;
  ComPtr<ID3D11Device1> dev1;
  D3D_FEATURE_LEVEL fl = g_dev->GetFeatureLevel();
  if (FAILED(g_dev->QueryInterface(IID_PPV_ARGS(&dev1))) ||
      FAILED(dev1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr, &S.state))) {
    ACO_LOG("sr: no private device context state");
    return false;
  }
  if (ID3DBlob* b = compile(kMotionCs, sizeof(kMotionCs) - 1, "main", "cs_5_0")) {
    g_dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &S.cs_mv);
    b->Release();
  }
  if (ID3DBlob* b = compile(kBlitCs, sizeof(kBlitCs) - 1, "main", "cs_5_0")) {
    g_dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &S.cs_blit);
    b->Release();
  }
  if (ID3DBlob* b = compile(kernels::kColorBlit, sizeof(kernels::kColorBlit) - 1, "vsmain", "vs_5_0")) {
    g_dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &S.vs_full);
    b->Release();
  }
  if (ID3DBlob* b = compile(kernels::kColorBlit, sizeof(kernels::kColorBlit) - 1, "psmain", "ps_5_0")) {
    g_dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &S.ps_blit);
    b->Release();
  }
  D3D11_BUFFER_DESC bd{};
  bd.ByteWidth = 128;
  bd.Usage = D3D11_USAGE_DYNAMIC;
  bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  g_dev->CreateBuffer(&bd, nullptr, &S.cb);
  D3D11_SAMPLER_DESC sd{};
  sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sd.MaxLOD = D3D11_FLOAT32_MAX;
  g_dev->CreateSamplerState(&sd, &S.linear);
  D3D11_RASTERIZER_DESC r{};
  r.FillMode = D3D11_FILL_SOLID;
  r.CullMode = D3D11_CULL_NONE;
  g_dev->CreateRasterizerState(&r, &S.rs);
  D3D11_DEPTH_STENCIL_DESC dsd{};
  g_dev->CreateDepthStencilState(&dsd, &S.dss);
  D3D11_BLEND_DESC b{};
  b.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  g_dev->CreateBlendState(&b, &S.blend);
  S.ok = S.cs_mv && S.cs_blit && S.vs_full && S.ps_blit && S.cb && S.linear && S.rs && S.dss && S.blend;
  ACO_LOG("sr: shaders and states %s", S.ok ? "ready" : "FAILED");
  return S.ok;
}

void reset_temporal() {
  for (auto& feature : S.features) feature.history.reset();
  S.fg_native = {};
  g_jitter_on = false;
}

// Only called with the bootstrap gate held, after all other access to S was excluded by g_mu.
void release_retired_features() {
  for (auto* handle : S.retired_features) ngx::release_feature(handle);
  S.retired_features.clear();
}

void release_features() {
  std::unique_lock ngx_calls(fg12_ngx_bootstrap_gate(), std::try_to_lock);
  for (auto& feature : S.features) {
    if (feature.handle) {
      if (ngx_calls) ngx::release_feature(feature.handle);
      else S.retired_features.push_back(feature.handle);
    }
    feature = {};
  }
  if (ngx_calls) release_retired_features();
  aco::fsr::release();  // FSR's per-eye contexts: their history is stale too
  reset_temporal();
}

void reset_sources() {
  S.output = {};
  S.fg_frame = S.fg_copy = kNoFrame;
  S.fg_depth.Reset();
  S.fg_eye = {};
  {
    std::lock_guard lk(g_cam_mu);
    g_eye_input = {};
    g_cur_frame = kNoFrame;
  }
  std::lock_guard lk(g_depth_mu);
  g_depth.Reset();
  g_fg_depth.Reset();
  g_fg_depth_frame = kNoFrame;
  g_hdr_depth.Reset();
  g_hdr_depth_source.Reset();
  g_hdr_depth_frame = kNoFrame;
  for (auto& eye : g_eye_scene) {
    eye.graded = eye.ui_redirected = eye.ui_unjittered = eye.presented = eye.upscaled = eye.depth_frame = kNoFrame;
    eye.fitted_copy = eye.fitted_source_frame = eye.output_frame = kNoFrame;
    eye.ui_phase = false;
    eye.depth.Reset();
    eye.depth_list = nullptr;
    eye.output_rtv.Reset();
    eye.output.Reset();
    eye.fitted_source_srv.Reset();
    eye.fitted_source.Reset();
    eye.fg_hud = {};
  }
}

void release_sized() {
  S.out.Reset();
  S.out_rtv.Reset();
  S.out_srv.Reset();
  S.out_uav.Reset();
  S.ow = S.oh = 0;
  S.mv.Reset();
  S.mv_uav.Reset();
  S.mv_srv.Reset();
  S.fg_hudless.Reset();
  S.motion = {};
  S.motion_frame = ~0ull;
  S.mw = S.mh = 0;
  S.scene_srv.Reset();
  S.depth_srv.Reset();
  S.scene_key = S.depth_key = nullptr;
  S.ui_game.Reset();
  S.ui_twin.Reset();
  S.ui_twin_srv.Reset();
  S.ui_depth_game.Reset();
  S.ui_depth_twin.Reset();
  S.subs.clear();
  S.ui_depth_refused = false;
  release_features();
  reset_sources();
}

bool ensure_out() {
  if (S.out && S.ow == C.ow && S.oh == C.oh) return true;
  S.fg_hudless.Reset();
  S.fg_frame = ~0ull;
  S.out.Reset();
  S.out_rtv.Reset();
  S.out_srv.Reset();
  S.out_uav.Reset();
  D3D11_TEXTURE2D_DESC d{};
  d.Width = C.ow;
  d.Height = C.oh;
  d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
  d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
  if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &S.out)) ||
      FAILED(g_dev->CreateRenderTargetView(S.out.Get(), nullptr, &S.out_rtv)) ||
      FAILED(g_dev->CreateShaderResourceView(S.out.Get(), nullptr, &S.out_srv)) ||
      FAILED(g_dev->CreateUnorderedAccessView(S.out.Get(), nullptr, &S.out_uav))) {
    ACO_LOG("sr: output %ux%u could not be created", C.ow, C.oh);
    S.out.Reset();
    return false;
  }
  S.ow = C.ow;
  S.oh = C.oh;
  ACO_LOG("sr: output %ux%u", C.ow, C.oh);
  return true;
}

bool ensure_mv() {
  if (S.mv && S.mw == C.sw && S.mh == C.sh) return true;
  S.mv.Reset();
  S.mv_uav.Reset();
  S.mv_srv.Reset();
  D3D11_TEXTURE2D_DESC d{};
  d.Width = C.sw;
  d.Height = C.sh;
  d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
  d.Format = DXGI_FORMAT_R16G16_FLOAT;
  d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
  if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &S.mv)) ||
      FAILED(g_dev->CreateUnorderedAccessView(S.mv.Get(), nullptr, &S.mv_uav)) ||
      FAILED(g_dev->CreateShaderResourceView(S.mv.Get(), nullptr, &S.mv_srv))) {
    S.mv.Reset();
    S.mv_uav.Reset();
    S.mv_srv.Reset();
    return false;
  }
  S.mw = C.sw;
  S.mh = C.sh;
  return true;
}

ID3D11ShaderResourceView* srv_for(ID3D11Texture2D* tex, ID3D11Resource*& key, ComPtr<ID3D11ShaderResourceView>& srv,
                                  DXGI_FORMAT fmt) {
  if (key == tex && srv) return srv.Get();
  srv.Reset();
  key = nullptr;
  D3D11_SHADER_RESOURCE_VIEW_DESC d{};
  d.Format = fmt;
  d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  d.Texture2D.MipLevels = 1;
  if (FAILED(g_dev->CreateShaderResourceView(tex, &d, &srv))) return nullptr;
  key = tex;
  return srv.Get();
}

// Runs fn on the immediate context in Gaslight's own pipeline state; the game's is put back after.
template <class Fn>
bool privately(Fn fn) {
  ComPtr<ID3D11DeviceContext1> c1;
  if (FAILED(g_imm->QueryInterface(IID_PPV_ARGS(&c1)))) return false;
  ComPtr<ID3D10Multithread> mt;
  g_imm->QueryInterface(IID_PPV_ARGS(&mt));
  if (mt) mt->Enter();
  InternalScope internal;
  ComPtr<ID3DDeviceContextState> prior;
  c1->SwapDeviceContextState(S.state.Get(), &prior);
  bool ok = fn(g_imm);
  c1->SwapDeviceContextState(prior.Get(), nullptr);
  if (mt) mt->Leave();
  return ok;
}

// GPU time of Gaslight's work per frame (motion vectors, DLSS, the compare blit): timestamp
// queries, read a few frames later without stalling.
struct GpuTimer {
  ComPtr<ID3D11Query> disjoint, t0, t1;
  bool pending = false;
};
GpuTimer g_timers[4];
unsigned g_timer_next = 0;
std::atomic<int> g_gpu_us{-1};  // a moving average, -1 until measured
void gpu_collect() {
  for (auto& t : g_timers) {
    if (!t.pending) continue;
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
    UINT64 a, b;
    if (g_imm->GetData(t.disjoint.Get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
    if (g_imm->GetData(t.t0.Get(), &a, sizeof(a), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
        g_imm->GetData(t.t1.Get(), &b, sizeof(b), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
      continue;
    t.pending = false;
    if (dj.Disjoint || !dj.Frequency || b < a) continue;
    int us = int(double(b - a) * 1e6 / double(dj.Frequency));
    int prev = g_gpu_us.load();
    g_gpu_us = prev < 0 ? us : (prev * 15 + us) / 16;
  }
}
GpuTimer* gpu_begin(ID3D11DeviceContext* c) {
  gpu_collect();
  GpuTimer& t = g_timers[g_timer_next % 4];
  if (t.pending) return nullptr;
  if (!t.disjoint) {
    D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    D3D11_QUERY_DESC qt{D3D11_QUERY_TIMESTAMP, 0};
    if (FAILED(g_dev->CreateQuery(&qd, &t.disjoint)) || FAILED(g_dev->CreateQuery(&qt, &t.t0)) ||
        FAILED(g_dev->CreateQuery(&qt, &t.t1)))
      return nullptr;
  }
  ++g_timer_next;
  c->Begin(t.disjoint.Get());
  c->End(t.t0.Get());
  return &t;
}
void gpu_end(ID3D11DeviceContext* c, GpuTimer* t) {
  if (!t) return;
  c->End(t->t1.Get());
  c->End(t->disjoint.Get());
  t->pending = true;
}

bool write_cb(ID3D11DeviceContext* c, const void* data, size_t size) {
  D3D11_MAPPED_SUBRESOURCE m{};
  if (FAILED(c->Map(S.cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return false;
  memcpy(m.pData, data, size);
  c->Unmap(S.cb.Get(), 0);
  return true;
}

void blit_cs(ID3D11DeviceContext* c, ID3D11ShaderResourceView* src, UINT x0, UINT x1, bool divider) {
  struct {
    float dsize[4];
    UINT range[4];
  } p = {{float(C.ow), float(C.oh), 1.0f / float(C.ow), 1.0f / float(C.oh)}, {x0, x1, divider ? 1u : 0u, 0}};
  if (!write_cb(c, &p, sizeof(p))) return;
  ID3D11Buffer* cb = S.cb.Get();
  ID3D11SamplerState* s = S.linear.Get();
  ID3D11UnorderedAccessView* u = S.out_uav.Get();
  c->CSSetShader(S.cs_blit.Get(), nullptr, 0);
  c->CSSetConstantBuffers(0, 1, &cb);
  c->CSSetSamplers(0, 1, &s);
  c->CSSetShaderResources(0, 1, &src);
  c->CSSetUnorderedAccessViews(0, 1, &u, nullptr);
  c->Dispatch((x1 - x0 + 7) / 8, (C.oh + 7) / 8, 1);
  ID3D11ShaderResourceView* ns = nullptr;
  ID3D11UnorderedAccessView* nu = nullptr;
  c->CSSetShaderResources(0, 1, &ns);
  c->CSSetUnorderedAccessViews(0, 1, &nu, nullptr);
}

// ---- the flicker probe (lab only: `quiver lab call <instance> sr probe on|off`) ----
// Every Present, the real back buffer is reduced on the GPU to a grid of tile luma means and read
// back a few frames later without stalling. A frame in which several tiles jump away from both the
// frame before and the frame after it (a one-frame spike) is logged as a flicker, with what SR did
// in that frame. It measures the picture the display gets, so vanilla (`enabled=0`) and SR runs
// compare directly.
constexpr char kProbeCs[] = R"(
Texture2D<float4> src : register(t0);
RWStructuredBuffer<float> tiles : register(u0);
cbuffer C : register(b0) { uint4 dims; };  // width, height, tiles across, tiles down
groupshared float acc[64];
[numthreads(8, 8, 1)]
void main(uint3 g : SV_GroupID, uint3 t : SV_GroupThreadID, uint i : SV_GroupIndex) {
  uint x0 = g.x * dims.x / dims.z, x1 = (g.x + 1) * dims.x / dims.z;
  uint y0 = g.y * dims.y / dims.w, y1 = (g.y + 1) * dims.y / dims.w;
  float s = 0;
  for (uint y = y0 + t.y; y < y1; y += 8)
    for (uint x = x0 + t.x; x < x1; x += 8) s += dot(src[uint2(x, y)].rgb, float3(0.2126, 0.7152, 0.0722));
  acc[i] = s;
  GroupMemoryBarrierWithGroupSync();
  for (uint k = 32; k > 0; k >>= 1) {
    if (i < k) acc[i] += acc[i + k];
    GroupMemoryBarrierWithGroupSync();
  }
  if (i == 0) tiles[g.y * dims.z + g.x] = acc[0] / float(max(1u, (x1 - x0) * (y1 - y0)));
}
)";
constexpr UINT kProbeTX = 64, kProbeTY = 36, kProbeTiles = kProbeTX * kProbeTY, kProbeSlots = 8;
// What SR did in a frame (written under g_mu by the composite, the final copy and the Present).
struct FrameNote {
  uint64_t frame = ~0ull;
  uint8_t comps = 0, taken = 0, copies = 0, blits = 0, dlss = 0;
  DWORD comp_tid = 0, copy_tid = 0, present_tid = 0;
  ID3D11Resource* scene = nullptr;
};
FrameNote g_notes[64];
FrameNote& note(uint64_t f) {
  FrameNote& n = g_notes[f % 64];
  if (n.frame != f) n = FrameNote{};
  n.frame = f;
  return n;
}
struct Probe {
  std::atomic<bool> on{false};
  bool tried = false;
  ComPtr<ID3D11ComputeShader> cs;
  ComPtr<ID3D11Texture2D> copy;
  ComPtr<ID3D11ShaderResourceView> srv;
  ComPtr<ID3D11Buffer> tiles;
  ComPtr<ID3D11UnorderedAccessView> uav;
  ComPtr<ID3D11Buffer> staging[kProbeSlots];
  uint64_t slot_frame[kProbeSlots]{};
  bool pending[kProbeSlots]{};
  unsigned next = 0;
  std::vector<float> hist[2];
  uint64_t hist_frame[2]{};
  int nh = 0;
  std::atomic<uint64_t> frames{0}, spikes{0};
  int logged = 0;
} P;

void probe_reset() {
  P.copy.Reset();
  P.srv.Reset();
  for (auto& p : P.pending) p = false;
  P.nh = 0;
}

// The candidate frame hist[1] against hist[0] (before) and cur (after).
void probe_judge(const float* cur, uint64_t frame) {
  if (P.nh == 2 && P.hist_frame[0] + 1 == P.hist_frame[1] && P.hist_frame[1] + 1 == frame) {
    const float *a = P.hist[0].data(), *b = P.hist[1].data();
    int n = 0, worst_i = -1;
    float worst = 0;
    for (UINT i = 0; i < kProbeTiles; ++i) {
      float d1 = std::fabs(b[i] - a[i]), d2 = std::fabs(b[i] - cur[i]), d0 = std::fabs(a[i] - cur[i]);
      float m = std::min(d1, d2);
      if (m > 0.03f && d0 < 0.25f * m) {
        ++n;
        if (m > worst) worst = m, worst_i = int(i);
      }
    }
    if (n >= 2) {
      P.spikes++;
      const FrameNote& fn = g_notes[P.hist_frame[1] % 64];
      const bool known = fn.frame == P.hist_frame[1];
      if (P.logged++ < 200)
        ACO_LOG("probe: frame %llu flickers: %d of %u tiles spike (worst tile %d,%d: %.3f -> %.3f -> %.3f); SR in it: "
                "composites %u (taken %u), copies %u, present blits %u, DLSS %u, scene %p, threads composite %lu "
                "copy %lu present %lu%s",
                (unsigned long long)P.hist_frame[1], n, kProbeTiles, worst_i % int(kProbeTX), worst_i / int(kProbeTX),
                a[worst_i], b[worst_i], cur[worst_i], fn.comps, fn.taken, fn.copies, fn.blits, fn.dlss,
                static_cast<void*>(fn.scene), fn.comp_tid, fn.copy_tid, fn.present_tid, known ? "" : " (no note)");
    }
  }
  if (P.nh == 2) {
    std::swap(P.hist[0], P.hist[1]);
    P.hist_frame[0] = P.hist_frame[1];
    P.nh = 1;
  }
  P.hist[P.nh].assign(cur, cur + kProbeTiles);
  P.hist_frame[P.nh] = frame;
  P.nh++;
}

// At Present (g_mu held): the back buffer as it will be shown.
void probe_frame(uint64_t frame) {
  if (!P.on.load() || !C.real_bb) return;
  if (!P.tried) {
    P.tried = true;
    if (ID3DBlob* b = compile(kProbeCs, sizeof(kProbeCs) - 1, "main", "cs_5_0")) {
      g_dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &P.cs);
      b->Release();
    }
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = kProbeTiles * 4;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = 4;
    g_dev->CreateBuffer(&bd, nullptr, &P.tiles);
    if (P.tiles) g_dev->CreateUnorderedAccessView(P.tiles.Get(), nullptr, &P.uav);
    bd.Usage = D3D11_USAGE_STAGING;
    bd.BindFlags = 0;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    for (auto& s : P.staging) g_dev->CreateBuffer(&bd, nullptr, &s);
    ACO_LOG("probe: %s", P.cs && P.uav && P.staging[kProbeSlots - 1] ? "ready" : "FAILED");
  }
  if (!P.cs || !P.uav || !make_resources()) return;
  D3D11_TEXTURE2D_DESC td;
  C.real_bb->GetDesc(&td);
  if (P.copy) {
    D3D11_TEXTURE2D_DESC pd;
    P.copy->GetDesc(&pd);
    if (pd.Width != td.Width || pd.Height != td.Height || pd.Format != td.Format) probe_reset();
  }
  if (!P.copy) {
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = td.CPUAccessFlags = 0;
    td.Usage = D3D11_USAGE_DEFAULT;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = td.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS ? DXGI_FORMAT_R8G8B8A8_UNORM
                : td.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS ? DXGI_FORMAT_B8G8R8A8_UNORM
                                                              : td.Format;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    if (FAILED(g_dev->CreateTexture2D(&td, nullptr, &P.copy)) ||
        FAILED(g_dev->CreateShaderResourceView(P.copy.Get(), &sd, &P.srv))) {
      P.copy.Reset();
      return;
    }
  }
  privately([&](ID3D11DeviceContext* c) {
    // Read back what is ready, oldest first.
    for (unsigned k = 0; k < kProbeSlots; ++k) {
      unsigned s = (P.next + k) % kProbeSlots;
      if (!P.pending[s]) continue;
      D3D11_MAPPED_SUBRESOURCE m{};
      if (c->Map(P.staging[s].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m) != S_OK) break;
      std::vector<float> v(static_cast<const float*>(m.pData), static_cast<const float*>(m.pData) + kProbeTiles);
      c->Unmap(P.staging[s].Get(), 0);
      P.pending[s] = false;
      P.frames++;
      probe_judge(v.data(), P.slot_frame[s]);
    }
    unsigned s = P.next;
    if (P.pending[s]) return true;  // the GPU is far behind: skip this frame
    c->CopyResource(P.copy.Get(), C.real_bb.Get());
    UINT dims[4] = {td.Width, td.Height, kProbeTX, kProbeTY};
    if (!write_cb(c, dims, sizeof(dims))) return true;
    ID3D11Buffer* cb = S.cb.Get();
    ID3D11ShaderResourceView* srv = P.srv.Get();
    ID3D11UnorderedAccessView* u = P.uav.Get();
    c->CSSetShader(P.cs.Get(), nullptr, 0);
    c->CSSetConstantBuffers(0, 1, &cb);
    c->CSSetShaderResources(0, 1, &srv);
    c->CSSetUnorderedAccessViews(0, 1, &u, nullptr);
    c->Dispatch(kProbeTX, kProbeTY, 1);
    ID3D11ShaderResourceView* ns = nullptr;
    ID3D11UnorderedAccessView* nu = nullptr;
    c->CSSetShaderResources(0, 1, &ns);
    c->CSSetUnorderedAccessViews(0, 1, &nu, nullptr);
    c->CopyResource(P.staging[s].Get(), P.tiles.Get());
    P.pending[s] = true;
    P.slot_frame[s] = frame;
    P.next = (s + 1) % kProbeSlots;
    return true;
  });
}

// ---- matrices (double, row i . column vector) ----
using M4 = double[4][4];
void load(M4 m, const Cam& c, int row) {
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) m[i][j] = c.r[row + i][j];
}
void mul(M4 out, const M4 a, const M4 b) {
  M4 t;
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) {
      double s = 0;
      for (int k = 0; k < 4; ++k) s += a[i][k] * b[k][j];
      t[i][j] = s;
    }
  memcpy(out, t, sizeof(t));
}
bool invert(M4 out, const M4 in) {
  double a[4][8];
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 8; ++j) a[i][j] = j < 4 ? in[i][j] : (j - 4 == i ? 1.0 : 0.0);
  for (int c = 0; c < 4; ++c) {
    int p = c;
    for (int r = c + 1; r < 4; ++r)
      if (std::fabs(a[r][c]) > std::fabs(a[p][c])) p = r;
    if (std::fabs(a[p][c]) < 1e-30) return false;
    if (p != c)
      for (int j = 0; j < 8; ++j) std::swap(a[p][j], a[c][j]);
    double inv = 1.0 / a[c][c];
    for (int j = 0; j < 8; ++j) a[c][j] *= inv;
    for (int r = 0; r < 4; ++r)
      if (r != c) {
        double f = a[r][c];
        for (int j = 0; j < 8; ++j) a[r][j] -= f * a[c][j];
      }
  }
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) out[i][j] = a[i][j + 4];
  return true;
}
// Unjittered current clip -> previous clip: VPrel_prev * T(eye_cur - eye_prev) * VPrel_cur^-1
// (the camera-relative view-projection and the eye; Syndicate: b2 rows 18-21 and 22).
bool cur_to_prev(const Cam& cur, const Cam& prev, float out[16]) {
  M4 vc, vp, ivc, t, m;
  load(vc, cur, L.rel_vp);
  load(vp, prev, L.rel_vp);
  if (!invert(ivc, vc)) return false;
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) t[i][j] = i == j ? 1.0 : 0.0;
  for (int i = 0; i < 3; ++i) t[i][3] = double(cur.r[L.eye][i]) - double(prev.r[L.eye][i]);
  mul(m, vp, t);
  mul(m, m, ivc);
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) out[i * 4 + j] = float(m[i][j]);
  return true;
}

bool fg_camera(const Cam& cur, const Cam& prev, FgCamera& camera) {
  M4 projection, clip_to_view, view, relative, view_to_world;
  load(projection, cur, L.proj);
  load(relative, cur, L.rel_vp);
  if (!invert(clip_to_view, projection)) return false;
  mul(view, clip_to_view, relative);
  if (!invert(view_to_world, view)) return false;
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) {
      const float a = float(clip_to_view[i][j]);
      const float b = prev.r[L.vp + i][j];
      if (!std::isfinite(a) || !std::isfinite(b)) return false;
      camera.clip_to_view[i][j] = a;
      camera.prev_view_proj[i][j] = b;
      if (i < 3) {
        const float v = j == 3 ? cur.r[L.eye][i] : float(view_to_world[i][j]);
        if (!std::isfinite(v)) return false;
        camera.view_to_world[i][j] = v;
      }
    }
  camera.valid = true;
  return true;
}

bool dispatch_camera_motion(ID3D11DeviceContext* c, ID3D11ShaderResourceView* depth, const float (&matrix)[16],
                            float jx, float jy) {
  struct {
    float matrix[16];
    float size[4];
    float jitter[4];
  } constants{};
  memcpy(constants.matrix, matrix, sizeof(matrix));
  constants.size[0] = float(C.sw);
  constants.size[1] = float(C.sh);
  constants.size[2] = 1.0f / float(C.sw);
  constants.size[3] = 1.0f / float(C.sh);
  constants.jitter[0] = 2.0f * jx / float(C.sw);
  constants.jitter[1] = -2.0f * jy / float(C.sh);
  if (!write_cb(c, &constants, sizeof(constants))) return false;
  ID3D11Buffer* cb = S.cb.Get();
  ID3D11UnorderedAccessView* motion = S.mv_uav.Get();
  c->CSSetShader(S.cs_mv.Get(), nullptr, 0);
  c->CSSetConstantBuffers(0, 1, &cb);
  c->CSSetShaderResources(0, 1, &depth);
  c->CSSetUnorderedAccessViews(0, 1, &motion, nullptr);
  c->Dispatch((C.sw + 7) / 8, (C.sh + 7) / 8, 1);
  ID3D11ShaderResourceView* null_srv = nullptr;
  ID3D11UnorderedAccessView* null_uav = nullptr;
  c->CSSetShaderResources(0, 1, &null_srv);
  c->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);
  return true;
}

bool snapshot_eye_texture(ID3D11DeviceContext* c, ComPtr<ID3D11Texture2D>& dst, ID3D11Texture2D* src,
                          UINT bind_flags = 0) {
  D3D11_TEXTURE2D_DESC desc{};
  src->GetDesc(&desc);
  if (dst) {
    D3D11_TEXTURE2D_DESC old{};
    dst->GetDesc(&old);
    if (old.Width != desc.Width || old.Height != desc.Height || old.Format != desc.Format || old.BindFlags != bind_flags)
      dst.Reset();
  }
  if (!dst) {
    desc.BindFlags = bind_flags;
    desc.MiscFlags = desc.CPUAccessFlags = 0;
    desc.Usage = D3D11_USAGE_DEFAULT;
    if (FAILED(g_dev->CreateTexture2D(&desc, nullptr, &dst))) return false;
  }
  c->CopyResource(dst.Get(), src);
  return true;
}

void capture_fg_eye(ID3D11DeviceContext* c, unsigned eye, ID3D11Texture2D* depth, ID3D11Texture2D* scene, const Cam& cur,
                    const Cam& previous, float jx, float jy, uint64_t frame) {
  if (!fg::capture_enabled() || config().compare)
    return;
  // SR has already matched the camera, depth-list identity and graded scene for this eye.
  // S.mv, the game's depth target and S.out can all be overwritten by replay of the other eye.
  FgEyeSnapshot& view = S.fg_eye[eye];
  FgCamera camera{};
  const bool snapshot = config().fg_hudless;
  if (!fg_camera(cur, previous, camera) || !snapshot_eye_texture(c, view.motion, S.mv.Get()) ||
      !snapshot_eye_texture(c, view.depth, depth) ||
      (snapshot && !snapshot_eye_texture(c, view.hudless, scene, D3D11_BIND_SHADER_RESOURCE)))
    return;
  view.camera = camera;
  view.width = C.sw;
  view.height = C.sh;
  view.jitter_x = jx * config().jitter_x;
  view.jitter_y = jy * config().jitter_y;
  view.has_hudless = snapshot;
  view.frame = frame;
}

void capture_fg_inputs(ID3D11DeviceContext* c, ID3D11Texture2D* depth, const Cam& cur, const Cam& previous,
                       float jx, float jy, uint64_t frame) {
  if (eye_sources_active() || !fg::capture_enabled() || config().compare)
    return;
  {
    std::lock_guard lk(g_depth_mu);
    if (g_fg_depth_frame != frame || depth != g_fg_depth.Get()) return;
  }
  FgCamera camera{};
  if (!fg_camera(cur, previous, camera)) return;
  const bool snapshot = config().fg_hudless;
  if (snapshot && !snapshot_eye_texture(c, S.fg_hudless, S.out.Get(), D3D11_BIND_SHADER_RESOURCE)) return;
  S.fg_snapshot = snapshot;
  S.fg_depth = depth;
  S.fg_camera = camera;
  S.fg_jx = jx * config().jitter_x;
  S.fg_jy = jy * config().jitter_y;
  S.fg_frame = frame;
}

bool full_viewport(ID3D11DeviceContext* c, UINT width, UINT height, float tolerance = 0.5f) {
  D3D11_VIEWPORT viewport{};
  UINT count = 0;
  c->RSGetViewports(&count, nullptr);
  if (count != 1) return false;
  c->RSGetViewports(&count, &viewport);
  return count == 1 && same_scene_rect({viewport.TopLeftX, viewport.TopLeftY, viewport.Width, viewport.Height},
                                      {0, 0, float(width), float(height)}, tolerance);
}

void submit_hdr_depth(ID3D11DeviceContext* ctx, ID3D11Texture2D* depth, ID3D11Texture2D* source, ID3D11Buffer* buffer) {
  HdrCamera camera;
  {
    std::lock_guard lock(g_map_mu);
    const auto entry = g_hdr_recordings.find(ctx);
    if (entry != g_hdr_recordings.end() && buffer)
      for (const auto& upload : entry->second.uploads)
        if (upload.buffer.Get() == buffer) camera = upload.camera;
    if (ctx != g_imm) {
      if (entry == g_hdr_recordings.end() && g_hdr_recordings.size() >= 64) return;
      auto& rec = g_hdr_recordings[ctx];
      const bool duplicate = rec.depth.Get() == depth && rec.source.Get() == source && same_hdr_camera(rec.bound, camera);
      const bool usable = depth && source && camera.epoch && (!rec.observed_depth || duplicate);
      rec.depth = usable ? depth : nullptr;
      rec.source = usable ? source : nullptr;
      rec.bound = camera;
      rec.observed_depth = true;
      return;
    }
  }
  if (camera.upload_frame != g_frame.load()) camera = {};
  note_hdr_depth(depth, source, camera);
}

void observe_hdr_depth(ID3D11DeviceContext* ctx, UINT count, UINT start) {
  const auto reject = [=] { submit_hdr_depth(ctx, nullptr, nullptr, nullptr); };
  const auto rw = g_rw.load(), rh = g_rh.load();
  if (count != 6 || start || !full_viewport(ctx, rw, rh)) return reject();
  ComPtr<ID3D11RasterizerState> raster;
  ctx->RSGetState(&raster);
  D3D11_RASTERIZER_DESC scan{};
  if (raster) raster->GetDesc(&scan);
  if (scan.ScissorEnable) {
    UINT n = 0;
    ctx->RSGetScissorRects(&n, nullptr);
    if (n != 1) return reject();
    D3D11_RECT rect{};
    ctx->RSGetScissorRects(&n, &rect);
    if (rect.left > 0 || rect.top > 0 || rect.right < LONG(rw) || rect.bottom < LONG(rh)) return reject();
  }
  ComPtr<ID3D11VertexShader> vertex;
  ctx->VSGetShader(&vertex, nullptr, nullptr);
  if (trace::shader_hash(vertex.Get()) != 0x1a75d1a62893c86eULL) return reject();
  ComPtr<ID3D11DeviceContext1> context;
  ComPtr<ID3D11Buffer> vs, ps;
  if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&context)))) return reject();
  UINT vs_first = 0, ps_first = 0, vs_count = 0, ps_count = 0;
  context->VSGetConstantBuffers1(2, 1, vs.GetAddressOf(), &vs_first, &vs_count);
  context->PSGetConstantBuffers1(2, 1, ps.GetAddressOf(), &ps_first, &ps_count);
  if (!vs || vs != ps || vs_first || ps_first || vs_count < kCamBytes / 16 || ps_count < kCamBytes / 16) return reject();

  ID3D11RenderTargetView* views[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
  const UINT slot = UINT(profile().depth_rt);
  if (slot >= std::size(views)) return reject();
  ctx->OMGetRenderTargets(slot + 1, views, nullptr);
  const auto depth = texture(views[slot]);
  D3D11_RENDER_TARGET_VIEW_DESC view_desc{};
  if (views[slot]) views[slot]->GetDesc(&view_desc);
  for (auto* view : views)
    if (view) view->Release();
  if (!depth) return reject();
  D3D11_TEXTURE2D_DESC desc{};
  depth->GetDesc(&desc);
  const bool whole_view = (view_desc.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D && !view_desc.Texture2D.MipSlice) ||
                          (view_desc.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY &&
                           !view_desc.Texture2DArray.MipSlice && !view_desc.Texture2DArray.FirstArraySlice &&
                           view_desc.Texture2DArray.ArraySize == 1);
  if (desc.Width != rw || desc.Height != rh || desc.Format != DXGI_FORMAT_R32_FLOAT ||
      view_desc.Format != DXGI_FORMAT_R32_FLOAT || !whole_view || desc.SampleDesc.Count != 1 ||
      desc.SampleDesc.Quality || desc.ArraySize != 1 || desc.MipLevels != 1)
    return reject();
  ComPtr<ID3D11ShaderResourceView> input;
  ctx->PSGetShaderResources(0, 1, &input);
  const auto source = texture(input.Get());
  if (!source || source == depth) return reject();
  D3D11_SHADER_RESOURCE_VIEW_DESC read{};
  input->GetDesc(&read);
  source->GetDesc(&desc);
  const bool unity = profile().scene_fit;
  if (read.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || read.Texture2D.MostDetailedMip ||
      read.Format != (unity ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : DXGI_FORMAT_R24_UNORM_X8_TYPELESS) ||
      desc.Format != (unity ? DXGI_FORMAT_R32G8X24_TYPELESS : DXGI_FORMAT_R24G8_TYPELESS) ||
      desc.Width != rw || desc.Height != rh || desc.SampleDesc.Count != 1 || desc.SampleDesc.Quality ||
      desc.ArraySize != 1 || desc.MipLevels != 1)
    return reject();
  submit_hdr_depth(ctx, depth.Get(), source.Get(), vs.Get());
}

void capture_fg_hud(ID3D11DeviceContext* c, ID3D11ShaderResourceView* ui, UINT n, UINT start) {
  if (!config().fg_recompose_hud || !config().fg_hudless || !fg::capture_enabled() || !eye_sources_active() ||
      !ui || n != 6 || start != 0)
    return;
  auto& saved = g_eye_scene[current_eye()].fg_hud;
  const uint64_t frame = g_frame.load();
  if (saved.frame == frame) {
    saved.valid = false;
    return;  // This experiment only handles the one world HUD composite.
  }
  saved.frame = frame;
  saved.valid = false;
  // Both ports use 72080aaf for this composite: average the two RGBA8 UI samples, then
  // premultiplied source-over on the scene. Reject any other view, extent, or blend.
  auto source = texture(ui);
  if (!source) return;
  ComPtr<ID3D11RenderTargetView> target_view;
  c->OMGetRenderTargets(1, &target_view, nullptr);
  auto destination = texture(target_view.Get());
  if (!destination) return;
  D3D11_TEXTURE2D_DESC desc{}, dest{};
  source->GetDesc(&desc);
  destination->GetDesc(&dest);
  D3D11_RENDER_TARGET_VIEW_DESC td{};
  target_view->GetDesc(&td);
  if (desc.Width != dest.Width || desc.Height != dest.Height || dest.SampleDesc.Count != 1 ||
      dest.ArraySize != 1 || dest.MipLevels != 1 || td.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D ||
      td.Texture2D.MipSlice != 0 || td.Format != dest.Format ||
      (dest.Format != DXGI_FORMAT_R8G8B8A8_UNORM && dest.Format != DXGI_FORMAT_B8G8R8A8_UNORM) ||
      desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM || desc.SampleDesc.Count != 2 || desc.ArraySize != 1 ||
      desc.MipLevels != 1 || !full_viewport(c, desc.Width, desc.Height, 0.01f))
    return;
  D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
  ui->GetDesc(&sd);
  if (sd.Format != desc.Format || sd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2DMS) return;
  UINT classes = 0;
  c->PSGetShader(saved.shader.ReleaseAndGetAddressOf(), nullptr, &classes);
  if (!saved.shader || classes || trace::shader_hash(saved.shader.Get()) != 0x72080aafa0b724ffULL) return;
  ComPtr<ID3D11RasterizerState> raster;
  c->RSGetState(&raster);
  if (raster) {
    D3D11_RASTERIZER_DESC rd{};
    raster->GetDesc(&rd);
    if (rd.ScissorEnable) {
      UINT count = 1;
      D3D11_RECT rect{};
      c->RSGetScissorRects(&count, &rect);
      if (count != 1 || rect.left > 0 || rect.top > 0 || rect.right < LONG(desc.Width) ||
          rect.bottom < LONG(desc.Height)) return;
    }
  }
  UINT sample_mask = 0;
  c->OMGetBlendState(saved.blend.ReleaseAndGetAddressOf(), saved.blend_factor, &sample_mask);
  if (!saved.blend || !(sample_mask & 1)) return;
  D3D11_BLEND_DESC blend{};
  saved.blend->GetDesc(&blend);
  const auto& target = blend.RenderTarget[0];
  if (blend.AlphaToCoverageEnable || !target.BlendEnable || target.SrcBlend != D3D11_BLEND_ONE ||
      target.DestBlend != D3D11_BLEND_INV_SRC_ALPHA || target.BlendOp != D3D11_BLEND_OP_ADD ||
      target.RenderTargetWriteMask != D3D11_COLOR_WRITE_ENABLE_ALL)
    return;
  D3D11_TEXTURE2D_DESC old{};
  if (saved.layer) saved.layer->GetDesc(&old);
  if (!saved.layer || old.Width != desc.Width || old.Height != desc.Height || old.SampleDesc.Quality != desc.SampleDesc.Quality) {
    saved.srv.Reset();
    saved.rtv.Reset();
    saved.composited.Reset();
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.MiscFlags = desc.CPUAccessFlags = 0;
    if (FAILED(g_dev->CreateTexture2D(&desc, nullptr, saved.layer.ReleaseAndGetAddressOf()))) return;
  }
  InternalScope internal;
  // Retain both samples. Resolving to RGBA8 here would round the alpha before blending.
  c->CopyResource(saved.layer.Get(), source.Get());
  saved.valid = true;
}

void capture_native_fg(ID3D11DeviceContext* c, ID3D11Texture2D* scene) {
  const bool stereo = native_fg_stereo();
  if (!fg::capture_enabled() || (C.carrier && !C.desktop_single_pane && !stereo) || stereo_active() ||
      fg12_bootstrapping() || config().compare ||
      !C.real_bb || scene == C.real_bb.Get() || !g_game || !g_game->native_aa_off || !g_game->native_aa_off() ||
      C.rw != C.dw || C.rh != C.dh || !full_viewport(c, C.sw, C.sh))
    return;
  D3D11_TEXTURE2D_DESC desc{};
  scene->GetDesc(&desc);
  if (desc.Width != C.sw || desc.Height != C.sh || desc.Format != profile().scene_format ||
      desc.SampleDesc.Count != 1 || desc.MipLevels != 1 || desc.ArraySize != 1)
    return;
  const uint64_t frame = g_frame.load();
  const unsigned eye = current_eye();
  const auto& scene_stamp = g_eye_scene[eye];
  auto& view = S.fg_native[eye];
  if (scene_stamp.graded != frame) return;
  ComPtr<ID3D11Texture2D> depth;
  ID3D11CommandList* depth_list = nullptr;
  {
    std::lock_guard lk(g_depth_mu);
    if (stereo) {
      if (scene_stamp.depth_frame != frame || !scene_stamp.depth) return;
      depth = scene_stamp.depth;
      depth_list = scene_stamp.depth_list;
    } else {
      if (g_fg_depth_frame != frame || !g_fg_depth || g_depth != g_fg_depth) return;
      depth = g_fg_depth;
    }
  }
  Cam current;
  {
    std::lock_guard lk(g_cam_mu);
    if (stereo) {
      const auto& input = g_eye_input[eye];
      if (input.frame != frame || input.ambiguous || input.depth_list != depth_list ||
          input.jitter_x != 0 || input.jitter_y != 0)
        return;
      current = input.camera;
    } else {
      if (g_cur_frame != frame || g_imm_jittered) return;
      current = g_cur;
    }
  }
  if (view.pending == frame) {
    // Multiple qualifying composites give no unique scene to pair with the presented image.
    view.candidate = false;
    view.history.reset();
    if (stereo) S.fg_eye[eye].frame = kNoFrame;
    else S.fg_frame = kNoFrame;
    return;
  }
  view.pending = frame;
  view.camera = current;
  view.scene = scene;
  view.candidate = true;
  const auto& history = view.history;
  if (!history.consecutive(frame)) return;
  const auto& previous = history.previous;
  float distance2 = 0, forward_dot = 0;
  for (unsigned axis = 0; axis < 3; ++axis) {
    const float d = current.r[L.eye][axis] - previous.r[L.eye][axis];
    distance2 += d * d;
    forward_dot += current.r[L.rel_vp + 3][axis] * previous.r[L.rel_vp + 3][axis];
  }
  FgCamera camera{};
  float matrix[16];
  if (!std::isfinite(distance2) || distance2 > 25.0f * 25.0f || !(forward_dot > 0) ||
      !fg_camera(current, previous, camera) || !camera_from(camera, false).ok ||
      !cur_to_prev(current, previous, matrix) || !make_resources() || !ensure_mv())
    return;
  auto* depth_srv = srv_for(depth.Get(), S.depth_key, S.depth_srv, DXGI_FORMAT_R32_FLOAT);
  if (!depth_srv) return;
  const bool snapshot = config().fg_hudless;
  if (!privately([&](ID3D11DeviceContext* immediate) {
        if (!dispatch_camera_motion(immediate, depth_srv, matrix, 0, 0)) return false;
        if (stereo) {
          capture_fg_eye(immediate, eye, depth.Get(), scene, current, previous, 0, 0, frame);
          return true;
        }
        return !snapshot || snapshot_eye_texture(immediate, S.fg_hudless, scene, D3D11_BIND_SHADER_RESOURCE);
      }))
    return;
  if (stereo) return;
  S.fg_snapshot = snapshot;
  S.fg_depth = depth;
  S.fg_camera = camera;
  S.fg_jx = S.fg_jy = 0;
  S.fg_frame = frame;
}

// ---- DLSS: NGX start-up off the critical path ----
// 0.1.0-dev.3 initialised NGX and created the DLSS feature in the first frame DLSS could run, on
// the game's render thread: about 6 s and 1-10 s depending on the driver's caches, during which the
// game presented nothing (measured: the person's log, lab runs r13-r79; docs/GASLIGHT.md, "Start-up
// and flicker"). NGX refuses a deferred context (CreateFeature -> PlatformError, live r80), so the
// feature for the game's device is created on its immediate context, at a Present. What makes that
// slow is the driver building DLSS's GPU code when its caches are cold (live r82: 9.3 s cold, under
// 0.1 s warm), and that is per process and disk, not per device. So a thread of our own warms them
// first: NGX on a private device with a throwaway feature of the same sizes and preset, then NGX on
// the game's device; the game's own feature is then created at the next Present in milliseconds.
constexpr int kNgxUnavailable = 3;
std::atomic<int> g_ngx_state{0};  // 0 not started, 1 initialising, 2 ready, 3 unavailable for this process

int sr_state();
bool sr_route_requested() {
  return !g_hdr_layout.load() && g_toggle.value && g_startup == Startup::ordinary && sr_state() != kNgxUnavailable;
}

UINT vulkan_adapter_vendor(ID3D11Device* device) {
  ComPtr<IDXGIVkInteropDevice> interop;
  if (FAILED(device->QueryInterface(IID_PPV_ARGS(&interop)))) return 0;
  HMODULE module = GetModuleHandleW(L"winevulkan.dll");
  if (!module) module = GetModuleHandleW(L"vulkan-1.dll");
  if (!module) return 0;
  const auto instance_proc =
      reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(module, "vkGetInstanceProcAddr"));
  if (!instance_proc) return 0;
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  VkDevice logical = VK_NULL_HANDLE;
  interop->GetVulkanHandles(&instance, &physical, &logical);
  if (!instance || !physical) return 0;
  const auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
      instance_proc(instance, "vkGetPhysicalDeviceProperties"));
  if (!properties) return 0;
  VkPhysicalDeviceProperties adapter{};
  properties(physical, &adapter);
  return adapter.vendorID;
}

UINT adapter_vendor(ID3D11Device* device) {
  // DXVK can spoof the DXGI vendor for a game's compatibility profile.
  if (const UINT vendor = vulkan_adapter_vendor(device)) return vendor;
  ComPtr<IDXGIDevice> dxgi;
  ComPtr<IDXGIAdapter> adapter;
  DXGI_ADAPTER_DESC desc{};
  if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) && SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
      SUCCEEDED(adapter->GetDesc(&desc)))
    return desc.VendorId;
  return 0;
}
UINT dxgi_vendor(ID3D11Device* device) {
  ComPtr<IDXGIDevice> dxgi;
  ComPtr<IDXGIAdapter> adapter;
  DXGI_ADAPTER_DESC desc{};
  if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) && SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
      SUCCEEDED(adapter->GetDesc(&desc)))
    return desc.VendorId;
  return 0;
}

// ---- the upscaler backend ([upscaler] backend; docs/FSR.md, "Gaslight and Lumiere") ----
// Resolved per call from the live config: switching backends needs no restart. FSR 3.1 runs on any
// vendor through the shared D3D11 FfxInterface backend (src/fsr). Its contexts, like DLSS features,
// are per eye; HDR Super Resolution (evaluate_hdr) stays DLSS-only.
enum class Backend { none, dlss, fsr };
const char* backend_name(Backend b) { return b == Backend::dlss ? "dlss" : b == Backend::fsr ? "fsr" : "none"; }
constexpr UINT kNvidia = 0x10de;
std::atomic<int> g_backend_logged{-1};

Backend pick_backend(const char** why) {
  const std::string& want = config().backend;
  const bool known = g_installed.load();
  const UINT vendor = known ? g_selected_adapter_vendor.load() : g_first_vendor.load();
  const UINT dxgi = known ? g_dxgi_vendor.load() : g_first_dxgi_vendor.load();
  if (want == "fsr") {
    *why = "[upscaler] backend=fsr";
    return Backend::fsr;
  }
  if (want == "dlss") {
    if (vendor && vendor != kNvidia) {
      *why = "DLSS needs an NVIDIA GPU; the game's own rendering";
      return Backend::none;
    }
    *why = "[upscaler] backend=dlss";
    return Backend::dlss;
  }
  // auto: DLSS on an adapter that is NVIDIA's physically and as DXGI presents it (DXVK shows an NVIDIA
  // GPU as AMD's while NVAPI is off, and NGX needs NVAPI), while NGX hasn't failed; FSR otherwise.
  // Until any device is known, DLSS (its ratios at startup).
  if (!vendor) {
    *why = "auto, adapter not known yet";
    return Backend::dlss;
  }
  if (vendor != kNvidia) {
    *why = "auto: not an NVIDIA adapter";
    return Backend::fsr;
  }
  if (dxgi && dxgi != kNvidia) {
    *why = "auto: DXGI presents the NVIDIA adapter as another vendor (NVAPI off)";
    return Backend::fsr;
  }
  if (g_ngx_state.load() == kNgxUnavailable) {
    *why = "auto: NGX unavailable on this NVIDIA adapter";
    return Backend::fsr;
  }
  *why = "auto: NVIDIA adapter";
  return Backend::dlss;
}

Backend backend() {
  const char* why = "";
  const Backend b = pick_backend(&why);
  if (g_installed.load() && g_backend_logged.exchange(int(b)) != int(b))
    ACO_LOG("sr: upscaler backend %s (%s; adapter vendor %04x, DXGI %04x)", backend_name(b), why,
            g_selected_adapter_vendor.load(), g_dxgi_vendor.load());
  return b;
}

}  // namespace (reopened below)
bool upscaler_dlss() {
  const char* why = "";
  return pick_backend(&why) == Backend::dlss;
}
namespace {

// FSR's shaders: the AMD permutations (the Lanczos LUT, the SDK's choice for AMD) when the physical
// or the presented vendor is AMD's.
UINT fsr_vendor() {
  return g_selected_adapter_vendor.load() == 0x1002 || g_dxgi_vendor.load() == 0x1002 ? 0x1002
                                                                                      : g_selected_adapter_vendor.load();
}
int fsr_fp16_mode() {
  const auto& f = config().fsr_fp16;
  return f == "on" ? 1 : f == "off" ? 0 : -1;
}

// The selected backend's state, in g_ngx_state's terms: 0 not started, 1 starting (NGX initialising,
// FSR's shaders compiling), 2 ready, kNgxUnavailable (none, NGX failed, or FSR's shaders failed).
int sr_state(Backend b) {
  if (b == Backend::dlss) return g_ngx_state.load();
  if (b == Backend::none) return kNgxUnavailable;
  // The compile runs once per process, so ready and failed are final.
  static std::atomic<int> settled{0};
  if (const int known = settled.load()) return known;
  if (!g_dev) return 0;
  if (aco::fsr::status() == aco::fsr::Status::off) aco::fsr::start(g_dev, fsr_vendor(), fsr_fp16_mode());
  switch (aco::fsr::status()) {
    case aco::fsr::Status::off: return 0;
    case aco::fsr::Status::compiling: return 1;
    case aco::fsr::Status::ready:
      if (settled.exchange(2) != 2) ACO_LOG("sr: FSR 3.1 ready (shaders compiled, frame %llu)", (unsigned long long)g_frame.load());
      return 2;
    default: break;
  }
  if (settled.exchange(kNgxUnavailable) != kNgxUnavailable)
    ACO_LOG("sr: FSR 3.1's shaders failed to compile: the game's own rendering (see fsr: lines)");
  return kNgxUnavailable;
}
int sr_state() { return sr_state(backend()); }

double ms_since(const LARGE_INTEGER& t0) {
  LARGE_INTEGER t1, f;
  QueryPerformanceCounter(&t1);
  QueryPerformanceFrequency(&f);
  return 1000.0 * double(t1.QuadPart - t0.QuadPart) / double(f.QuadPart);
}

struct FeatureKey {
  UINT rw = 0, rh = 0, dw = 0, dh = 0;
  std::string preset;
  bool hdr = false;
};
// The SR feature's creation parameters (docs/GASLIGHT.md, "DLSS Super Resolution").
int fill_create_params(ngx::Params& p, const FeatureKey& k) {
  p.reset();
  const int flags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_DepthInverted |
                    (k.hdr ? NVSDK_NGX_DLSS_Feature_Flags_IsHDR : 0);
  p.set(NVSDK_NGX_Parameter_Width, k.rw);
  p.set(NVSDK_NGX_Parameter_Height, k.rh);
  p.set(NVSDK_NGX_Parameter_OutWidth, k.dw);
  p.set(NVSDK_NGX_Parameter_OutHeight, k.dh);
  p.set(NVSDK_NGX_Parameter_PerfQualityValue, ngx::perf_quality_for(float(k.rw) / float(k.dw)));
  p.set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, flags);
  p.set(NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, 0);
  ngx::set_sr_preset(p, ngx::preset_value(k.preset == "default" ? std::string() : k.preset));
  return flags;
}

// The sizes the game's feature will have: the swapchain's, once it exists (up to 30 s), else 1080p.
FeatureKey expected_key() {
  for (int i = 0; i < 600; ++i) {
    {
      std::lock_guard lk(g_mu);
      if (C.dw && C.rw) return {C.sw, C.sh, C.ow, C.oh, config().preset, g_hdr_eval.load()};
    }
    Sleep(50);
  }
  return {1920, 1080, 1920, 1080, config().preset};
}

// Preheat on the private immediate context while the game's render thread can keep presenting.
void warm_caches(ID3D11Device* game_dev, hdr::RenderLayout stream_hdr) {
  auto create = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(d3d11_system_module(), "D3D11CreateDevice"));
  ComPtr<IDXGIDevice> dxgi;
  ComPtr<IDXGIAdapter> adapter;
  if (!create || FAILED(game_dev->QueryInterface(IID_PPV_ARGS(&dxgi))) || FAILED(dxgi->GetAdapter(&adapter))) return;
  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> ctx;
  const D3D_FEATURE_LEVEL level = game_dev->GetFeatureLevel();
  if (FAILED(create(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx)))
    return;
  LARGE_INTEGER t0;
  QueryPerformanceCounter(&t0);
  auto p = ngx::warmup_params(dev.Get(), out_dir());
  if (!p) return;
  const double init_ms = ms_since(t0);
  const FeatureKey k = stream_hdr.split()
      ? FeatureKey{stream_hdr.render.width, stream_hdr.render.height, stream_hdr.output.width,
                   stream_hdr.output.height, config().preset, true}
      : expected_key();
  QueryPerformanceCounter(&t0);
  fill_create_params(p, k);
  auto h = ngx::create_feature(ctx.Get(), NVSDK_NGX_Feature_SuperSampling, p);
  ngx::release_feature(h);
  ngx::destroy_params(p);
  ACO_LOG("sr: driver caches warmed on a private device: NGX %.0f ms, DLSS feature %ux%u -> %ux%u %s in %.0f ms (at frame %llu)",
          init_ms, k.rw, k.rh, k.dw, k.dh, h ? "created" : "FAILED", ms_since(t0), (unsigned long long)g_frame.load());
}

void ngx_init_on(ID3D11Device* dev, const char* where) {
  LARGE_INTEGER t0;
  QueryPerformanceCounter(&t0);
  const bool initialized = ngx::init(dev, out_dir());
  const bool ok = initialized && ngx::dlss_available();
  const char* status = "initialization failed for this process";
  if (initialized) status = ok ? "ready, DLSS SR available" : "reported DLSS SR unavailable for this process";
  ACO_LOG("sr: NGX %s (%s, %.0f ms, at frame %llu)", status,
          where, ms_since(t0), (unsigned long long)g_frame.load());
  g_ngx_state = ok ? 2 : kNgxUnavailable;
}

// Starts NGX (once): at device creation while SR is on, else when DLSS is first wanted.
void start_ngx(hdr::RenderLayout stream_hdr = {}) {
  int expected = 0;
  if (!g_ngx_state.compare_exchange_strong(expected, 1)) return;
  if (g_dev->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED) {
    ngx_init_on(g_dev, "single-threaded device: on the game's thread");  // no other thread may use it
    return;
  }
  g_dev->AddRef();  // the thread's, until NGX is up
  std::thread([dev = g_dev, stream_hdr] {
    // Standalone FG may already be starting when the player enables SR.
    // Wait on the worker so real frames can keep passing through both bootstrap paths.
    const std::lock_guard bootstrap(fg12_ngx_bootstrap_gate());
    warm_caches(dev, stream_hdr);
    ngx_init_on(dev, "on a thread of its own");
    dev->Release();
  }).detach();
}
bool ensure_ngx() {
  if (g_ngx_state.load() == 0) start_ngx();
  return g_ngx_state.load() == 2;
}

// The DLSS feature for the current sizes and preset (c: the immediate context, inside privately).
// Created once per sizes and preset; false until NGX is up, or if creation failed.
bool feature_matches(const EyeFeature& feature, const std::string& preset, bool hdr = false) {
  return feature.tried && feature.rw == C.sw && feature.rh == C.sh && feature.dw == C.ow &&
         feature.dh == C.oh && feature.preset == preset && feature.hdr == hdr;
}

bool ensure_feature(ID3D11DeviceContext* c, unsigned eye, bool hdr = false) {
  auto& feature = S.features[eye];
  const auto& preset = config().preset;
  if (feature_matches(feature, preset, hdr)) return feature.handle != nullptr;
  if (!ensure_ngx()) return false;
  if (feature.handle) ngx::release_feature(feature.handle);
  feature.handle = nullptr;
  feature.tried = true;
  feature.rw = C.sw;
  feature.rh = C.sh;
  feature.dw = C.ow;
  feature.dh = C.oh;
  feature.hdr = hdr;
  feature.preset = preset;
  feature.history.reset();
  if (!S.create_p) S.create_p = ngx::alloc_params();
  if (!S.create_p) {
    ACO_LOG("sr: could not allocate DLSS feature parameters for %ux%u -> %ux%u preset=%s (eye %u)",
            C.sw, C.sh, C.ow, C.oh, preset.c_str(), eye);
    if (hdr) g_hdr_feature_failed = true;
    return false;
  }
  const int flags = fill_create_params(S.create_p, {C.sw, C.sh, C.ow, C.oh, preset, hdr});
  LARGE_INTEGER t0;
  QueryPerformanceCounter(&t0);
  auto* handle = ngx::create_feature(c, NVSDK_NGX_Feature_SuperSampling, S.create_p);
  const auto* other = S.features[1 - eye].handle;
  if (handle && handle == other) {
    ACO_LOG("sr: NGX returned the other eye's feature; eye %u keeps spatial scaling", eye);
  } else {
    feature.handle = handle;
  }
  if (hdr && !feature.handle) g_hdr_feature_failed = true;
  ACO_LOG("sr: DLSS feature %ux%u -> %ux%u preset=%s flags=0x%x: %s in %.0f ms (eye %u, frame %llu, thread %lu)", C.sw,
          C.sh, C.ow, C.oh, preset.c_str(), flags, feature.handle ? "created" : "creation failed for this size/preset",
          ms_since(t0), eye,
          (unsigned long long)g_frame.load(), GetCurrentThreadId());
  return feature.handle != nullptr;
}

// Create the features at Present before the next scene needs them. Keep allocations across an
// on/off toggle, but invalidate each eye's history so its first evaluation resets.
void prepare_feature() {
  if (fg12_bootstrapping()) return;
  std::unique_lock ngx_calls(fg12_ngx_bootstrap_gate(), std::try_to_lock);
  if (!ngx_calls) return;
  release_retired_features();
  const bool hdr = g_hdr_eval.load();
  if ((!hdr && (!sr_route_requested() || backend() != Backend::dlss)) || !C.sc || !C.dw || g_ngx_state.load() != 2)
    return;
  const unsigned eyes = !hdr && stereo_active() ? 2 : 1;
  for (unsigned eye = 0; eye < eyes; ++eye) {
    if (feature_matches(S.features[eye], config().preset, hdr)) continue;
    if (!make_resources()) return;
    privately([&](ID3D11DeviceContext* c) { return ensure_feature(c, eye, hdr); });
  }
}

bool evaluate(ID3D11DeviceContext* c, unsigned eye, ID3D11Texture2D* scene, ID3D11Texture2D* depth, float jx, float jy,
              bool reset, uint64_t frame, int64_t* applied_time, ID3D11Texture2D* hdr_output = nullptr) {
  auto& feature = S.features[eye];
  const bool hdr = hdr_output != nullptr;
  // A size/preset transition can recreate the feature here, after the previous camera was inspected.
  reset |= !feature_matches(feature, config().preset, hdr);
  if (!ensure_feature(c, eye, hdr)) return false;
  feature.history.attempted = frame;
  if (!S.eval_p) S.eval_p = ngx::alloc_params();
  if (!S.eval_p) return false;
  auto& p = S.eval_p;
  LARGE_INTEGER now, freq;
  QueryPerformanceCounter(&now);
  QueryPerformanceFrequency(&freq);
  const float dt = !reset && feature.history.evaluation_time ?
      float(1000.0 * double(now.QuadPart - feature.history.evaluation_time) / double(freq.QuadPart)) : 16.7f;
  const auto& cfg = config();
  p.set(NVSDK_NGX_Parameter_Color, static_cast<ID3D11Resource*>(scene));
  p.set(NVSDK_NGX_Parameter_Output, static_cast<ID3D11Resource*>(hdr ? hdr_output : S.out.Get()));
  p.set(NVSDK_NGX_Parameter_Depth, static_cast<ID3D11Resource*>(depth));
  p.set(NVSDK_NGX_Parameter_MotionVectors, static_cast<ID3D11Resource*>(S.mv.Get()));
  p.set(NVSDK_NGX_Parameter_Jitter_Offset_X, jx * cfg.jitter_x);
  p.set(NVSDK_NGX_Parameter_Jitter_Offset_Y, jy * cfg.jitter_y);
  p.set(NVSDK_NGX_Parameter_Sharpness, 0.0f);
  p.set(NVSDK_NGX_Parameter_Reset, reset ? 1 : 0);
  p.set(NVSDK_NGX_Parameter_MV_Scale_X, float(C.sw));
  p.set(NVSDK_NGX_Parameter_MV_Scale_Y, float(C.sh));
  p.set(NVSDK_NGX_Parameter_TransparencyMask, static_cast<ID3D11Resource*>(nullptr));
  p.set(NVSDK_NGX_Parameter_ExposureTexture, static_cast<ID3D11Resource*>(hdr ? S.hdr_exposure.Get() : nullptr));
  p.set(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask, static_cast<ID3D11Resource*>(nullptr));
  p.set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.0f);
  p.set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.0f);
  p.set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, 0u);
  p.set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, 0u);
  p.set(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, 0u);
  p.set(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, 0u);
  p.set(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, 0u);
  p.set(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y, 0u);
  p.set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X, 0u);
  p.set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y, 0u);
  p.set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, C.sw);
  p.set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, C.sh);
  p.set(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, dt);
  NVSDK_NGX_Result r = ngx::evaluate(c, feature.handle, p);
  g_last_result = int(r);
  if (NVSDK_NGX_FAILED(r)) {
    if (st.dlss_fail.fetch_add(1) < 4)
      ACO_LOG("sr: DLSS evaluate failed for this frame (eye %u, frame %llu): %s", eye,
              (unsigned long long)frame, ngx::result_str(r));
    feature.history.evaluated = kNoFrame;
    return false;
  }
  *applied_time = now.QuadPart;
  if (st.dlss_ok.fetch_add(1) == 0)
    ACO_LOG("sr: first DLSS evaluate ok: %ux%u -> %ux%u, jitter (%.3f, %.3f), %d phases", C.sw, C.sh, C.ow, C.oh, jx,
            jy, g_phases.load());
  return true;
}

// FSR 3.1 for one eye, from the inputs DLSS gets: the graded LDR scene at the render size, the R32F
// device depth (reversed Z, the game's finite far plane), our camera motion vectors (UV, previous minus
// current, scaled to render pixels) and the jitter in pixels; output S.out (docs/FSR.md, "Gaslight and
// Lumiere"). c: the immediate context, inside privately.
bool fsr_history_matches(const EyeFeature& f) {
  return f.history_backend == int(Backend::fsr) && f.fsr_rw == C.sw && f.fsr_rh == C.sh && f.fsr_dw == C.ow &&
         f.fsr_dh == C.oh;
}
bool evaluate_fsr(ID3D11DeviceContext* c, unsigned eye, ID3D11ShaderResourceView* scene, ID3D11ShaderResourceView* depth,
                  const Cam& cur, float jx, float jy, bool reset, uint64_t frame, int64_t* applied_time) {
  auto& feature = S.features[eye];
  feature.history.attempted = frame;
  if (!S.mv_srv || !S.out_uav) return false;
  reset |= !fsr_history_matches(feature);
  LARGE_INTEGER now, freq;
  QueryPerformanceCounter(&now);
  QueryPerformanceFrequency(&freq);
  const float dt = !reset && feature.history.evaluation_time ?
      float(1000.0 * double(now.QuadPart - feature.history.evaluation_time) / double(freq.QuadPart)) : 16.7f;
  const auto& cfg = config();
  // Near plane, far plane and vertical field of view from the unjittered projection (as frame
  // generation reads them, fg/camera.cpp); FSR uses them in its disocclusion test.
  FgCamera camera{};
  CamOut cam{};
  if (fg_camera(cur, cur, camera)) cam = camera_from(camera, false);
  aco::fsr::Inputs in;
  in.color = scene;
  in.depth = depth;
  in.mv = S.mv_srv.Get();
  in.output = S.out_uav.Get();
  in.render_w = C.sw;
  in.render_h = C.sh;
  in.out_w = C.ow;
  in.out_h = C.oh;
  in.jitter_x = jx * cfg.jitter_x;
  in.jitter_y = jy * cfg.jitter_y;
  in.mv_scale_x = float(C.sw);
  in.mv_scale_y = float(C.sh);
  in.dt_ms = std::clamp(dt, 1.0f, 100.0f);
  in.reset = reset;
  in.near_z = cam.ok ? cam.near_z : 0.1f;
  in.far_z = cam.ok && cam.far_z < 1e6f ? cam.far_z : 0.0f;
  in.fov_y = cam.ok ? cam.fov : 1.0f;
  in.sharpness = cfg.fsr_sharpness;
  const bool ok = aco::fsr::evaluate(c, int(eye), in);
  if (!ok) {
    if (st.dlss_fail.fetch_add(1) < 4)
      ACO_LOG("sr: FSR evaluate failed for this frame (eye %u, frame %llu)", eye, (unsigned long long)frame);
    feature.history.evaluated = kNoFrame;
    return false;
  }
  st.dlss_ok.fetch_add(1);
  feature.history_backend = int(Backend::fsr);
  feature.fsr_rw = C.sw;
  feature.fsr_rh = C.sh;
  feature.fsr_dw = C.ow;
  feature.fsr_dh = C.oh;
  *applied_time = now.QuadPart;
  static std::atomic<bool> logged{false};
  if (!logged.exchange(true))
    ACO_LOG("sr: first FSR 3.1 evaluate ok: %ux%u -> %ux%u, jitter (%.3f, %.3f), %d phases, near %.3f far %.0f fov "
            "%.1f deg (camera %s), sharpness %.2f", C.sw, C.sh, C.ow, C.oh, jx, jy, g_phases.load(), in.near_z, in.far_z,
            in.fov_y * 57.2958f, cam.ok ? "engine" : "default", in.sharpness);
  return true;
}

// The display-size frame in S.out, from the game's graded scene at the render size: DLSS when it
// can run this frame, else (and left of centre in compare mode) a bilinear scale when `spatial`.
// At the display size (C.virt off), DLSS's output is copied back into the scene, so the game
// composites its UI and copies the frame out as it does without Gaslight. Returns whether DLSS ran.
bool produce(ID3D11Texture2D* scene, bool allow_dlss, bool spatial) {
  ID3D11ShaderResourceView* ssrv = srv_for(scene, S.scene_key, S.scene_srv, profile().scene_format);
  if (!ssrv) return false;
  const uint64_t frame = g_frame.load();
  const bool stereo = stereo_active();
  const unsigned eye = current_eye();
  const auto& view = g_eye_scene[eye];
  const auto& history = S.features[eye].history;
  ComPtr<ID3D11Texture2D> depth;
  ID3D11CommandList* depth_list = nullptr;
  {
    std::lock_guard lk(g_depth_mu);
    if (stereo) {
      if (view.depth_frame == frame) {
        depth = view.depth;
        depth_list = view.depth_list;
      }
    } else {
      depth = g_depth;
    }
  }
  Cam cur{};
  bool cur_ok = false;
  float jx = 0, jy = 0;
  {
    std::lock_guard lk(g_cam_mu);
    if (stereo) {
      const auto& input = g_eye_input[eye];
      cur_ok = input.frame == frame && !input.ambiguous && input.depth_list == depth_list;
      cur = input.camera;
      jx = input.jitter_x;
      jy = input.jitter_y;
    } else {
      cur_ok = g_cur_frame == frame;
      cur = g_cur;
      if (g_jitter_on.load() && config().jitter) jitter_px(frame, &jx, &jy);
    }
  }
  // DLSS waits out frame generation's NGX bootstrap; FSR makes no NGX calls.
  const Backend upscaler = backend();
  bool want = allow_dlss && sr_route_requested() && view.graded == frame && depth && cur_ok &&
              (!stereo || history.attempted != frame) && (upscaler == Backend::fsr || !fg12_bootstrapping());
  std::unique_lock ngx_calls(fg12_ngx_bootstrap_gate(), std::defer_lock);
  if (upscaler == Backend::fsr) want = want && sr_state(upscaler) == 2 && ensure_mv();
  else want = want && ngx_calls.try_lock() && ensure_ngx() && ensure_mv();
  ID3D11ShaderResourceView* dsrv = depth ? srv_for(depth.Get(), S.depth_key, S.depth_srv, DXGI_FORMAT_R32_FLOAT) : nullptr;
  want = want && dsrv;
  bool reset = true;
  float m[16];
  if (want) {
    const auto& feature = S.features[eye];
    reset = !history.consecutive(frame) ||
            (upscaler == Backend::fsr ? !fsr_history_matches(feature)
                                      : !feature_matches(feature, config().preset) ||
                                            (feature.history_backend >= 0 && feature.history_backend != int(Backend::dlss)));
    if (!reset) {
      const float* e = cur.r[L.eye];
      const float* pe = history.previous.r[L.eye];
      const float dx = e[0] - pe[0], dy = e[1] - pe[1], dz = e[2] - pe[2];
      if (dx * dx + dy * dy + dz * dz > 25.0f * 25.0f) reset = true;  // a cut or a teleport
    }
    want = cur_to_prev(cur, reset ? cur : history.previous, m);
  }
  if (!want && !spatial) return false;
  bool done = false;
  int64_t applied_time = 0;
  LARGE_INTEGER t0, t1, f;
  QueryPerformanceCounter(&t0);
  privately([&](ID3D11DeviceContext* c) {
    GpuTimer* timer = want ? gpu_begin(c) : nullptr;
    if (want && dispatch_camera_motion(c, dsrv, m, jx, jy)) {
      done = upscaler == Backend::fsr ? evaluate_fsr(c, eye, ssrv, dsrv, cur, jx, jy, reset, frame, &applied_time)
                                      : evaluate(c, eye, scene, depth.Get(), jx, jy, reset, frame, &applied_time);
      if (done && upscaler == Backend::dlss) S.features[eye].history_backend = int(Backend::dlss);
      if (done && !reset) {
        if (stereo) capture_fg_eye(c, eye, depth.Get(), S.out.Get(), cur, history.previous, jx, jy, frame);
        else capture_fg_inputs(c, depth.Get(), cur, history.previous, jx, jy, frame);
      }
    }
    if (!done && spatial) {
      blit_cs(c, ssrv, 0, C.ow, false);
      st.spatial++;
    } else if (done && config().compare) {
      blit_cs(c, ssrv, 0, C.ow / 2, true);
    }
    if (done && !C.virt) c->CopyResource(scene, S.out.Get());
    gpu_end(c, timer);
    return true;
  });
  QueryPerformanceCounter(&t1);
  QueryPerformanceFrequency(&f);
  g_last_eval_us = int64_t(1e6 * double(t1.QuadPart - t0.QuadPart) / double(f.QuadPart));
  if (done) {
    S.features[eye].history.accept(frame, applied_time, cur);
    g_eye_scene[eye].reset = reset;
    note(frame).dlss++;
  }
  return done;
}

// ---- the UI pass ----
void begin_ui_phase(ID3D11DeviceContext* c) {
  const auto eye = current_eye();
  auto& scene = g_eye_scene[eye];
  if (scene.ui_phase.exchange(true)) return;
  if (stereo_active()) {
#ifdef ANVIL11_STEREO_REPLAY
    if (stereo::unjitter_ui_camera(eye == 1)) {
      scene.ui_unjittered = g_frame.load();
      st.ui_unjitter++;
    }
#endif
    return;
  }
  // The UI is drawn with the scene's camera: it must see the camera unjittered.
  std::lock_guard lk(g_cam_mu);
  if (!g_imm_jittered || !g_imm_b2) return;
  D3D11_MAPPED_SUBRESOURCE m{};
  InternalScope internal;
  if (SUCCEEDED(orig<std::remove_pointer_t<MapFn>>(c, Context_Map)(c, g_imm_b2, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
    memcpy(m.pData, &g_imm_orig, kCamBytes);
    orig<std::remove_pointer_t<UnmapFn>>(c, Context_Unmap)(c, g_imm_b2, 0);
    hdr::hud::buffer_written(g_imm_b2);
    g_imm_jittered = false;
    st.ui_unjitter++;
  }
}

bool redirect_ui() { return C.virt && S.ui_twin; }

void learn_ui(ID3D11Texture2D* ui) {
  S.ui_game = ui;
  S.ui_twin.Reset();
  S.ui_twin_srv.Reset();
  S.ui_depth_game.Reset();
  S.ui_depth_twin.Reset();
  S.subs.clear();
  S.ui_depth_refused = false;
  D3D11_TEXTURE2D_DESC d;
  ui->GetDesc(&d);
  ACO_LOG("sr: UI target %ux%u fmt=%d samples=%u", d.Width, d.Height, d.Format, d.SampleDesc.Count);
  if (!C.virt) return;
  d.Width = C.ow;
  d.Height = C.oh;
  if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &S.ui_twin)) ||
      FAILED(g_dev->CreateShaderResourceView(S.ui_twin.Get(), nullptr, &S.ui_twin_srv))) {
    ACO_LOG("sr: the UI target's display-size twin could not be created");
    S.ui_twin.Reset();
    S.ui_twin_srv.Reset();
  }
}

// The twin of a game view on the UI target or its depth (created on first use).
template <class V>
V* twin(V* game, ID3D11Texture2D* twin_tex) {
  for (auto& [g, t] : S.subs)
    if (g.Get() == game) return static_cast<V*>(t.Get());
  ComPtr<V> made;
  if constexpr (std::is_same_v<V, ID3D11RenderTargetView>) {
    D3D11_RENDER_TARGET_VIEW_DESC d;
    game->GetDesc(&d);
    g_dev->CreateRenderTargetView(twin_tex, &d, &made);
  } else {
    D3D11_DEPTH_STENCIL_VIEW_DESC d;
    game->GetDesc(&d);
    g_dev->CreateDepthStencilView(twin_tex, &d, &made);
  }
  if (!made) return nullptr;
  S.subs.emplace_back(ComPtr<ID3D11View>(game), ComPtr<ID3D11View>(made.Get()));
  return made.Get();
}

ID3D11DepthStencilView* twin_depth(ID3D11DepthStencilView* dsv) {
  auto tex = texture(dsv);
  if (!tex) return nullptr;
  if (tex != S.ui_depth_game) {
    if (S.ui_depth_refused) return nullptr;
    D3D11_TEXTURE2D_DESC d, u;
    tex->GetDesc(&d);
    S.ui_game->GetDesc(&u);
    if (d.Width != u.Width || d.Height != u.Height || d.SampleDesc.Count != u.SampleDesc.Count) {
      ACO_LOG("sr: the UI pass binds a %ux%u x%u depth target, not its own: UI stays at the render size", d.Width,
              d.Height, d.SampleDesc.Count);
      S.ui_depth_refused = true;
      return nullptr;
    }
    d.Width = C.ow;
    d.Height = C.oh;
    S.ui_depth_twin.Reset();
    if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &S.ui_depth_twin))) {
      S.ui_depth_refused = true;
      return nullptr;
    }
    S.ui_depth_game = tex;
    ACO_LOG("sr: UI depth %ux%u fmt=%d: display-size twin", u.Width, u.Height, d.Format);
  }
  return twin(dsv, S.ui_depth_twin.Get());
}

// ---- immediate-context hooks: the UI pass at the display size ----
void WINAPI hk_OMSetRenderTargets(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtvs,
                                  ID3D11DepthStencilView* dsv) {
#ifdef ANVIL11_STEREO_REPLAY
  if (!t_internal && ACO_REC_WANT(c)) aco::rec_om_set_render_targets(n, rtvs, dsv);
#endif
  auto o = orig<std::remove_pointer_t<OMSetRTFn>>(c, Context_OMSetRenderTargets);
  if (t_internal || c != g_imm || !S.ui_game) {
    if (immediate().redirect && c == g_imm && !t_internal) {
      immediate().redirect = false;
      o(c, n, rtvs, dsv);
      game_viewports(c);
      return;
    }
    return o(c, n, rtvs, dsv);
  }
  std::lock_guard lk(g_mu);
  bool ui = n >= 1 && rtvs && rtvs[0] && texture(rtvs[0]) == S.ui_game;
  if (ui && g_jitter_on.load()) begin_ui_phase(c);
  ID3D11RenderTargetView* rt = nullptr;
  ID3D11DepthStencilView* ds = nullptr;
  if (ui && n == 1 && redirect_ui()) {
    rt = twin(rtvs[0], S.ui_twin.Get());
    ds = dsv ? twin_depth(dsv) : nullptr;
    if (!rt || (dsv && !ds)) rt = nullptr;
  }
  if (rt) {
    o(c, 1, &rt, ds);
    if (!immediate().redirect) st.ui_redirects++;
    immediate().redirect = true;
    g_eye_scene[current_eye()].ui_redirected = g_frame.load();
    scaled_viewports(c);
    return;
  }
  o(c, n, rtvs, dsv);
  if (immediate().redirect) {
    immediate().redirect = false;
    game_viewports(c);
  }
}

void WINAPI hk_OMSetRenderTargetsAndUAVs(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtvs,
                                         ID3D11DepthStencilView* dsv, UINT slot, UINT nu,
                                         ID3D11UnorderedAccessView* const* uavs, const UINT* counts) {
#ifdef ANVIL11_STEREO_REPLAY
  if (!t_internal && ACO_REC_WANT(c)) aco::rec_om_set_render_targets_and_uavs(n, rtvs, dsv, slot, nu, uavs, counts);
#endif
  auto o = orig<std::remove_pointer_t<OMSetRTUAVFn>>(c, Context_OMSetRenderTargetsAndUnorderedAccessViews);
  o(c, n, rtvs, dsv, slot, nu, uavs, counts);
  if (!t_internal && c == g_imm && immediate().redirect && n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) {
    immediate().redirect = false;
    game_viewports(c);
  }
}

void WINAPI hk_RSSetViewports(ID3D11DeviceContext* c, UINT n, const D3D11_VIEWPORT* v) {
#ifdef ANVIL11_STEREO_REPLAY
  if (!t_internal && ACO_REC_WANT(c)) aco::rec_rs_set_viewports(n, v);
#endif
  if (t_internal || c != g_imm) return set_vp(c, n, v);
  immediate().nvp = std::min<UINT>(n, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE);
  if (v && immediate().nvp) memcpy(immediate().vp, v, immediate().nvp * sizeof(*v));
  if (immediate().redirect) {
    std::lock_guard lk(g_mu);
    scaled_viewports(c);
    return;
  }
  set_vp(c, n, v);
}

void WINAPI hk_RSSetScissorRects(ID3D11DeviceContext* c, UINT n, const D3D11_RECT* r) {
#ifdef ANVIL11_STEREO_REPLAY
  if (!t_internal && ACO_REC_WANT(c)) aco::rec_rs_set_scissor_rects(n, r);
#endif
  if (t_internal || c != g_imm) return set_sc(c, n, r);
  immediate().nsc = std::min<UINT>(n, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE);
  if (r && immediate().nsc) memcpy(immediate().sc, r, immediate().nsc * sizeof(*r));
  if (immediate().redirect) {
    std::lock_guard lk(g_mu);
    scaled_viewports(c);
    return;
  }
  set_sc(c, n, r);
}

void WINAPI hk_ClearState(ID3D11DeviceContext* c) {
#ifdef ANVIL11_STEREO_REPLAY
  if (!t_internal && ACO_REC_WANT(c)) aco::rec_clear_state();
#endif
  if (!t_internal && c == g_imm) {
    immediate().nvp = immediate().nsc = 0;
    immediate().redirect = false;
  }
  orig<std::remove_pointer_t<ClearStateFn>>(c, Context_ClearState)(c);
}

// ---- the composite and the final copy (immediate context) ----
// ---- lab: texture dumps (`sr dump`) ----
std::atomic<bool> g_dump{false};
void dump_tex(ID3D11DeviceContext* c, ID3D11Texture2D* tex, const wchar_t* name) {
  if (!tex) return;
  D3D11_TEXTURE2D_DESC d;
  tex->GetDesc(&d);
  const bool rgba8 = d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                     d.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
  const bool motion_flags = d.Format == DXGI_FORMAT_R10G10B10A2_UNORM;
  if ((!rgba8 && !motion_flags) || d.SampleDesc.Count != 1) {
    ACO_LOG("sr: dump %ls: %ux%u fmt=%d x%u not dumped", name, d.Width, d.Height, d.Format, d.SampleDesc.Count);
    return;
  }
  D3D11_TEXTURE2D_DESC s = d;
  s.Usage = D3D11_USAGE_STAGING;
  s.BindFlags = 0;
  s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  s.MiscFlags = 0;
  s.MipLevels = 1;
  s.ArraySize = 1;
  ComPtr<ID3D11Texture2D> st;
  if (FAILED(g_dev->CreateTexture2D(&s, nullptr, &st))) return;
  c->CopySubresourceRegion(st.Get(), 0, 0, 0, 0, tex, 0, nullptr);
  D3D11_MAPPED_SUBRESOURCE m{};
  if (FAILED(c->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
  std::wstring path = aco::out_dir() + L"\\sr-" + name + L".ppm";
  if (FILE* f = _wfopen(path.c_str(), L"wb")) {
    fprintf(f, "P6\n%u %u\n255\n", d.Width, d.Height);
    std::vector<unsigned char> row(size_t(d.Width) * 3);
    const bool bgra = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
    for (UINT y = 0; y < d.Height; ++y) {
      auto* p = static_cast<const unsigned char*>(m.pData) + size_t(y) * m.RowPitch;
      for (UINT x = 0; x < d.Width; ++x) {
        if (motion_flags) {
          uint32_t packed;
          memcpy(&packed, p + x * 4, sizeof(packed));
          // Red shows the native B history flag. Green shows the native A history flag.
          row[x * 3] = ((packed >> 20) & 1023u) >= 512 ? 255 : 0;
          row[x * 3 + 1] = (packed >> 30) != 0 ? 255 : 0;
          row[x * 3 + 2] = 0;
        } else {
          row[x * 3] = p[x * 4 + (bgra ? 2 : 0)];
          row[x * 3 + 1] = p[x * 4 + 1];
          row[x * 3 + 2] = p[x * 4 + (bgra ? 0 : 2)];
        }
      }
      fwrite(row.data(), 1, row.size(), f);
    }
    fclose(f);
    ACO_LOG("sr: dump %ls: %ux%u fmt=%d written", name, d.Width, d.Height, d.Format);
  }
  c->Unmap(st.Get(), 0);
}

void dump_motion_flags(ID3D11DeviceContext* c, ID3D11Texture2D* scene, uint64_t frame) {
  if (!g_motion_flags_on.load(std::memory_order_relaxed)) return;
  {
    std::lock_guard lk(g_depth_mu);
    if (S.motion_frame != frame || !S.motion.flags || S.motion.depth != g_depth) {
      ACO_LOG("sr: motion flag dump skipped: no matching native motion list on frame %llu",
              (unsigned long long)frame);
      return;
    }
  }
  D3D11_TEXTURE2D_DESC flags{}, color{};
  S.motion.flags->GetDesc(&flags);
  scene->GetDesc(&color);
  if (flags.Width != color.Width || flags.Height != color.Height) return;
  const auto suffix = L"-f" + std::to_wstring(frame);
  dump_tex(c, scene, (L"motion-scene" + suffix).c_str());
  dump_tex(c, S.motion.flags.Get(), (L"motion-flags" + suffix).c_str());
}

// The scene may be smaller than the back buffer on one axis (profile().scene_fit): Unity on a display
// narrower than 16:9 draws its scene, UI layer and composite at 16:9 (1704x959 in a 1704x1065 back
// buffer at 2560x1600) and places that frame with its final copy's viewport, stretched (Stretching=1)
// or letterboxed (docs/LUMIERE.md, "Displays narrower than 16:9").
bool scene_fits(UINT w, UINT h) {
  return fitted_scene_extent({w, h}, {C.rw, C.rh});
}
bool fitted_scene() { return C.sw != C.rw || C.sh != C.rh; }
void set_scene(UINT w, UINT h) {
  release_sized();
  C.sw = w;
  C.sh = h;
  // DLSS's output is the scene scaled as the back buffer is; the final copy places it as the game
  // places the scene in its back buffer.
  C.ow = std::min(C.dw, std::max(1u, UINT(std::lround(double(w) * C.dw / C.rw))));
  C.oh = std::min(C.dh, std::max(1u, UINT(std::lround(double(h) * C.dh / C.rh))));
  g_rw = w;
  g_rh = h;
  const float ratio = float(C.sw) / float(C.ow);
  g_phases = std::clamp(int(std::ceil(8.0f / (ratio * ratio))), 8, 72);
  static std::atomic<int> logs{0};
  if (logs.fetch_add(1) < 16)
    ACO_LOG("sr: the game draws its scene at %ux%u in its %ux%u back buffer: DLSS %ux%u -> %ux%u, placed by its final copy",
            w, h, C.rw, C.rh, w, h, C.ow, C.oh);
}

// Unity's video draw converts full-resolution Y and half-resolution U/V into a
// single RGB scene target. Shrink the video quad here so the game's subsequent
// composite and subtitles continue to cover the whole scene.
bool draw_movie(ID3D11DeviceContext* c, UINT n, UINT start) {
  // Report a recognized pixel shader with unexpected draw state once for each cause.
  auto skip = [](unsigned reason, const char* detail, auto... args) {
    static std::atomic<unsigned> seen{0};
    if (!(seen.fetch_or(1u << reason, std::memory_order_relaxed) & (1u << reason)))
      ACO_LOG(detail, args...);
    return false;
  };
  ComPtr<ID3D11VertexShader> vs;
  c->VSGetShader(&vs, nullptr, nullptr);
  if (trace::shader_hash(vs.Get()) != profile().movie_vs) return skip(0, "sr: movie fit skipped (vertex shader)");

  std::unique_lock lock(g_mu);
  ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
  ComPtr<ID3D11DepthStencilView> depth;
  c->OMGetRenderTargets(UINT(std::size(targets)), targets, &depth);
  ComPtr<ID3D11RenderTargetView> rtv;
  rtv.Attach(targets[0]);
  bool single_target = rtv && !depth;
  D3D11_RENDER_TARGET_VIEW_DESC view{};
  if (rtv) rtv->GetDesc(&view);
  auto dest = texture(rtv.Get());
  for (UINT i = 1; i < std::size(targets); ++i) {
    if (targets[i]) {
      single_target = false;
      targets[i]->Release();
    }
  }
  const bool whole_view = (view.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D && !view.Texture2D.MipSlice) ||
                          (view.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY &&
                           !view.Texture2DArray.MipSlice && !view.Texture2DArray.FirstArraySlice &&
                           view.Texture2DArray.ArraySize == 1);
  if (!single_target || !dest || !whole_view || view.Format != DXGI_FORMAT_R8G8B8A8_UNORM)
    return skip(1, "sr: movie fit skipped (render-target view)");
  D3D11_TEXTURE2D_DESC target{};
  dest->GetDesc(&target);
  if (!C.sc || target.Format != DXGI_FORMAT_R8G8B8A8_UNORM || target.SampleDesc.Count != 1 ||
      target.ArraySize != 1 || target.MipLevels != 1)
    return skip(2, "sr: movie fit skipped (render-target texture does not match the active frame)");
  const bool frame_size = (target.Width == C.rw && target.Height == C.rh) ||
                          (target.Width == C.dw && target.Height == C.dh);
  UINT movie_width = target.Width, movie_height = target.Height;
  if (!frame_size) {
    // Unity r114 rendered the Bink quad into the engine's 3036x1320
    // mode alias, then copied it across the native 2868x1320 picture.
    // Fit in the real mode's space and map onto that known source grid.
    if (!g_hdr_stream_mode.w)
      return skip(2, "sr: movie fit skipped (render-target texture does not match the active frame)");
    const ComPtr<IDXGISwapChain> owner{C.sc};
    lock.unlock();  // HDR validation takes the carrier lock before SR.
    const auto physical = hdr::stream_game_mode_target(owner.Get());
    lock.lock();
    if (owner.Get() != C.sc || physical != hdr::Extent{C.dw, C.dh} ||
        !real_mode(&movie_width, &movie_height) || physical != hdr::Extent{movie_width, movie_height})
      return skip(2, "sr: movie fit skipped (render-target texture does not match the active frame)");
  }

  D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
  UINT count = UINT(std::size(viewports));
  c->RSGetViewports(&count, viewports);
  const auto native = viewports[0];
  if (!count || count > std::size(viewports) || native.TopLeftX != 0 || native.TopLeftY != 0 ||
      native.Width != target.Width || native.Height != target.Height)
    return skip(3, "sr: movie fit skipped (%u viewport(s), first %.2fx%.2f@%.2f,%.2f in %ux%u)", count,
                native.Width, native.Height, native.TopLeftX, native.TopLeftY, target.Width, target.Height);
  // The verified vertex shader uses viewport 0. Keep other viewports intact, and only assume
  // the default viewport index if no geometry shader can change it.
  if (count > 1) {
    ComPtr<ID3D11GeometryShader> gs;
    c->GSGetShader(&gs, nullptr, nullptr);
    if (gs) return skip(6, "sr: movie fit skipped (geometry shader can select another viewport)");
  }

  ID3D11ShaderResourceView* views[4]{};
  c->PSGetShaderResources(0, UINT(std::size(views)), views);
  D3D11_TEXTURE2D_DESC planes[4]{};
  bool movie_sources = true;
  for (UINT i = 0; i < std::size(views); ++i) {
    ComPtr<ID3D11ShaderResourceView> srv;
    srv.Attach(views[i]);
    if (auto plane = texture(srv.Get())) {
      plane->GetDesc(&planes[i]);
      D3D11_SHADER_RESOURCE_VIEW_DESC plane_view{};
      srv->GetDesc(&plane_view);
      const auto format = i == 3 ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8_UNORM;
      if (plane_view.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || plane_view.Texture2D.MostDetailedMip ||
          plane_view.Format != format || planes[i].SampleDesc.Count != 1 || planes[i].ArraySize != 1)
        movie_sources = false;
    } else {
      movie_sources = false;
    }
  }
  const UINT source_width = planes[0].Width;
  const UINT source_height = planes[0].Height;
  if (!movie_sources || !source_width || !source_height ||
      uint64_t(source_width) * 9 != uint64_t(source_height) * 16 ||
      planes[1].Width * 2 != source_width || planes[2].Width != planes[1].Width ||
      planes[1].Height * 2 != source_height || planes[2].Height != planes[1].Height ||
      planes[3].Width != 4 || planes[3].Height != 4)
    return skip(4, "sr: movie fit skipped (movie planes)");

  const auto fit = fit_movie(movie_width, movie_height, source_width, source_height);
  if (fit.x == 0 && fit.y == 0) return false;
  ComPtr<ID3D11RasterizerState> rasterizer;
  c->RSGetState(&rasterizer);
  D3D11_RASTERIZER_DESC raster{};
  if (rasterizer) rasterizer->GetDesc(&raster);
  ComPtr<ID3D11BlendState> blender;
  c->OMGetBlendState(&blender, nullptr, nullptr);
  D3D11_BLEND_DESC blend{};
  if (blender) blender->GetDesc(&blend);
  if (raster.ScissorEnable || blend.AlphaToCoverageEnable || blend.RenderTarget[0].BlendEnable ||
      (blender && blend.RenderTarget[0].RenderTargetWriteMask != D3D11_COLOR_WRITE_ENABLE_ALL))
    return skip(5, "sr: movie fit skipped (scissor or blend state)");

  InternalScope internal;
  const float black[4] = {0, 0, 0, 1};
  c->ClearRenderTargetView(rtv.Get(), black);
  const float x_scale = float(target.Width) / movie_width;
  const float y_scale = float(target.Height) / movie_height;
  viewports[0] = {fit.x * x_scale, fit.y * y_scale, fit.width * x_scale, fit.height * y_scale,
                  native.MinDepth, native.MaxDepth};
  set_vp(c, count, viewports);
  draw_orig(c, n, start);
  viewports[0] = native;
  set_vp(c, count, viewports);
  static std::atomic<unsigned> logs{0};
  if (logs.fetch_add(1, std::memory_order_relaxed) < 4)
    ACO_LOG("sr: movie %ux%u fit to %.1fx%.1f@%.1f,%.1f in %ux%u (%u viewports)",
            source_width, source_height, fit.width, fit.height, fit.x, fit.y, movie_width, movie_height, count);
  return true;
}

bool draw_to_rect(ID3D11RenderTargetView* target, ID3D11ShaderResourceView* src, SceneRect rect, bool clear,
                  ID3D11BlendState* blend = nullptr, const float* blend_factor = nullptr,
                  ID3D11PixelShader* pixel_shader = nullptr);

bool place_eye_output(EyeScene& eye, ID3D11ShaderResourceView* source, SceneRect rect, bool clear) {
  if (!source || !C.real_bb) return false;
  if (!eye.output_rtv) {
    D3D11_TEXTURE2D_DESC desc{};
    C.real_bb->GetDesc(&desc);
    if (desc.SampleDesc.Count != 1 || desc.MipLevels != 1 || desc.ArraySize != 1 ||
        (desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM && desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM))
      return false;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    desc.MiscFlags = desc.CPUAccessFlags = 0;
    if (FAILED(g_dev->CreateTexture2D(&desc, nullptr, eye.output.ReleaseAndGetAddressOf())) ||
        FAILED(g_dev->CreateRenderTargetView(eye.output.Get(), nullptr, eye.output_rtv.ReleaseAndGetAddressOf())))
      return false;
  }
  return draw_to_rect(eye.output_rtv.Get(), source, rect, clear);
}

void capture_eye_output(ID3D11DeviceContext* c, EyeScene& eye, uint64_t frame) {
  if (!S.out || !S.out_srv || !C.real_bb) return;
  InternalScope internal;
  if (fitted_scene()) {
    // Preserve this eye's unplaced color. The following native copy is the authority for the
    // scene rectangle, including whether the game chooses to stretch or show bars.
    const auto previous_source = eye.fitted_source;
    if (!snapshot_eye_texture(c, eye.fitted_source, S.out.Get(), D3D11_BIND_SHADER_RESOURCE)) return;
    if (previous_source != eye.fitted_source) eye.fitted_source_srv.Reset();
    if (!eye.fitted_source_srv && FAILED(g_dev->CreateShaderResourceView(
        eye.fitted_source.Get(), nullptr, eye.fitted_source_srv.ReleaseAndGetAddressOf())))
      return;
    eye.fitted_source_frame = frame;
    return;
  }
  D3D11_TEXTURE2D_DESC src{}, dst{};
  S.out->GetDesc(&src);
  C.real_bb->GetDesc(&dst);
  if (src.Width != dst.Width || src.Height != dst.Height || src.SampleDesc.Count != 1 || dst.SampleDesc.Count != 1 ||
      dst.MipLevels != 1 || dst.ArraySize != 1 ||
      (dst.Format != DXGI_FORMAT_R8G8B8A8_UNORM && dst.Format != DXGI_FORMAT_B8G8R8A8_UNORM))
    return;
  const bool completed = src.Format == dst.Format ? snapshot_eye_texture(c, eye.output, S.out.Get()) :
      place_eye_output(eye, S.out_srv.Get(), {0, 0, float(dst.Width), float(dst.Height)}, false);
  if (completed) eye.output_frame = frame;
}

bool composite(ID3D11DeviceContext* c, UINT n, UINT start) {
  std::lock_guard lk(g_mu);
  const bool routing = C.virt || sr_route_requested();
  if ((!routing && !fg::capture_enabled()) || !C.dw) return false;
  ComPtr<ID3D11RenderTargetView> rt;
  ComPtr<ID3D11DepthStencilView> ds;
  c->OMGetRenderTargets(1, &rt, &ds);
  ComPtr<ID3D11ShaderResourceView> t0;
  c->PSGetShaderResources(0, 1, &t0);
  auto scene = texture(rt.Get());
  auto ui = texture(t0.Get());
  if (!scene || !ui) return false;
  D3D11_TEXTURE2D_DESC sd;
  scene->GetDesc(&sd);
  if (profile().scene_fit && sd.SampleDesc.Count == 1 && sd.Format == profile().scene_format &&
      !(sd.Width == C.sw && sd.Height == C.sh) && scene_fits(sd.Width, sd.Height))
    set_scene(sd.Width, sd.Height);
  if (!routing) {
    capture_native_fg(c, scene.Get());
    capture_fg_hud(c, t0.Get(), n, start);
    return false;  // native FG observes the game pass; it does not replace any game draw
  }
  if (!make_resources()) return false;
  if (sd.Width != C.sw || sd.Height != C.sh || sd.SampleDesc.Count != 1 || sd.Format != profile().scene_format) {
    static std::atomic<int> once{0};
    if (once.fetch_add(1) < 3)
      ACO_LOG("sr: the composite draws into a %ux%u fmt=%d x%u target, not the %ux%u scene: left alone", sd.Width,
              sd.Height, sd.Format, sd.SampleDesc.Count, C.sw, C.sh);
    return false;
  }
  {
    FrameNote& fn = note(g_frame.load());
    fn.comps++;
    fn.comp_tid = GetCurrentThreadId();
    fn.scene = scene.Get();
  }
  if (ui != S.ui_game) learn_ui(ui.Get());
  if (!ensure_out()) return false;
  const uint64_t frame = g_frame.load();
  auto& eye = g_eye_scene[current_eye()];
  eye.upscaled = kNoFrame;
  if (!srv_for(scene.Get(), S.scene_key, S.scene_srv, profile().scene_format)) {
    // The startup movies composite straight into the real back buffer, which has no shader view
    // (live, r79). Taking that composite lost it (0.1.0-dev.3): it is the game's.
    static std::atomic<int> once{0};
    if (once.fetch_add(1) < 3)
      ACO_LOG("sr: the composite draws into %p (bind 0x%x), which cannot be read%s: left to the game",
              static_cast<void*>(scene.Get()), sd.BindFlags,
              scene.Get() == C.real_bb.Get() ? " (the real back buffer)" : "");
    st.kept++;
    g_eye_scene[current_eye()].ui_phase = false;
    return false;
  }
  const bool dumping = g_dump.exchange(false);
  if (dumping) {
    InternalScope internal;
    dump_tex(c, scene.Get(), L"scene");
    dump_motion_flags(c, scene.Get(), frame);
  }
  if (!C.virt) {
    // At the display size (DLAA) the game composites its UI and copies the frame out itself, as
    // without Gaslight: DLSS's output only replaces the scene first, and a frame DLSS can't run on
    // (the game's anti-aliasing on, the first frames, NGX still starting) is the
    // game's own, pixel for pixel (docs/GASLIGHT.md, "Start-up and flicker").
    if (produce(scene.Get(), true, false)) eye.upscaled = frame;
    else st.kept++;
    capture_fg_hud(c, t0.Get(), n, start);
    if (dumping) {
      InternalScope internal;
      dump_tex(c, scene.Get(), L"out");
    }
    g_eye_scene[current_eye()].ui_phase = false;
    return false;
  }
  st.composites++;
  note(frame).taken++;
  const bool ui_at_display = g_eye_scene[current_eye()].ui_redirected == frame && S.ui_twin_srv;
  if (!ui_at_display) {
    // The UI was drawn at the render size (the first frame after a resize): composite it there and
    // scale the result.
    draw_orig(c, n, start);
    produce(scene.Get(), false, true);
  } else {
    if (produce(scene.Get(), true, true)) eye.upscaled = frame;
    InternalScope internal;
    ID3D11RenderTargetView* o = S.out_rtv.Get();
    set_rt(c, 1, &o, nullptr);
    D3D11_VIEWPORT vp{0, 0, float(C.ow), float(C.oh), 0, 1};
    D3D11_RECT r{0, 0, LONG(C.ow), LONG(C.oh)};
    set_vp(c, 1, &vp);
    set_sc(c, 1, &r);
    ID3D11ShaderResourceView* src = S.ui_twin_srv.Get();
    c->PSSetShaderResources(0, 1, &src);
    capture_fg_hud(c, src, n, start);
    draw_orig(c, n, start);
    ID3D11RenderTargetView* back = rt.Get();
    set_rt(c, 1, &back, ds.Get());
    immediate().redirect = false;
    game_viewports(c);
    ID3D11ShaderResourceView* t0p = t0.Get();
    c->PSSetShaderResources(0, 1, &t0p);
  }
  if (dumping) {
    InternalScope internal;
    dump_tex(c, S.out.Get(), L"out");
  }
  g_eye_scene[current_eye()].ui_phase = false;
  S.output = {frame, current_eye()};
  // Take the exact HUD-composited pixels while this eye still owns the SR output. The virtual
  // game back-buffer copy is still used in mono and as a mirror, but replay can leave its right
  // eye destination black even when both the reconstruction and UI composite succeeded.
  if (stereo_active() && eye.upscaled == frame) capture_eye_output(c, eye, frame);
  return true;
}

bool final_copy(ID3D11DeviceContext* c, UINT n, UINT start) {
  std::lock_guard lk(g_mu);
  const uint64_t frame = g_frame.load();
  const unsigned index = current_eye();
  auto& eye = g_eye_scene[index];
  auto& native_view = S.fg_native[index];
  const bool composited = S.output.matches(frame, index);
  const bool stereo_fit = stereo_active() && fitted_scene();
  const bool native_fit = stereo_fit && !C.virt && eye.upscaled == frame;
  const bool fg_source = !eye_sources_active() && fg::capture_enabled() && S.fg_frame == frame;
  const bool fg_native = !stereo_active() && !C.virt && !sr_route_requested() && fg::capture_enabled() &&
                         native_view.pending == frame && native_view.candidate;
  if (!composited && !native_fit && !fg_native && (C.virt || !fg_source)) return false;
  ComPtr<ID3D11RenderTargetView> rt;
  ComPtr<ID3D11DepthStencilView> ds;
  c->OMGetRenderTargets(1, &rt, &ds);
  auto t = texture(rt.Get());
  ID3D11Texture2D* game_bb = C.virt ? C.virt_tex.Get() : C.real_bb.Get();
  if (!t || t.Get() != game_bb || !C.real_rtv) return false;
  ComPtr<ID3D11ShaderResourceView> t0;
  c->PSGetShaderResources(0, 1, &t0);
  const auto source = (fg_native || fitted_scene()) ? texture(t0.Get()) : ComPtr<ID3D11Texture2D>{};
  if (fg_native && source != native_view.scene) {
    // The real image comes from a different scene than the native FG snapshot.
    // Invalidate both history admission and any candidate built earlier this frame.
    native_view.candidate = false;
    native_view.history.reset();
    if (native_fg_stereo()) S.fg_eye[index].frame = kNoFrame;
    else S.fg_frame = S.fg_copy = kNoFrame;
    return false;
  }
  std::optional<SceneRect> placement;
  if (fitted_scene() && (fg_native || ((stereo_fit || fg_source) && eye.upscaled == frame))) {
    // The final copy must read the scene just reconstructed for this eye. Its native viewport
    // supplies the fitted scene's placement, independently of the SR output texture size.
    auto* observed = fg_native ? native_view.scene.Get() : note(frame).scene;
    if (source && source.Get() == observed) {
      D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
      UINT count = std::size(viewports);
      c->RSGetViewports(&count, viewports);
      if (count == 1) {
        const auto& fitted = viewports[0];
        placement = fitted_scene_rect({C.sw, C.sh}, {C.rw, C.rh}, {C.dw, C.dh},
                                      {fitted.TopLeftX, fitted.TopLeftY, fitted.Width, fitted.Height});
      }
    }
    if (placement) {
      const SceneRect full{0, 0, float(C.dw), float(C.dh)};
      const bool clear = !same_scene_rect(*placement, full, 0.5f);
      if (stereo_fit && C.virt) {
        if (eye.fitted_source_frame != frame || !place_eye_output(eye, eye.fitted_source_srv.Get(), *placement, clear))
          placement.reset();
        else
          eye.output_frame = frame;
      }
      if (placement) {
        eye.fitted_copy = frame;
        eye.fitted_rect = *placement;
      }
    }
  }
  if (fg_native && (fitted_scene() ? eye.fitted_copy == frame : full_viewport(c, C.dw, C.dh)))
    native_view.history.accept(frame, 0, native_view.camera);
  if (fg_source && (!fg_native || native_view.history.evaluated == frame) &&
      (!fitted_scene() || eye.fitted_copy == frame)) {
    S.fg_copy = frame;
    static bool logged_native = false;
    if (fg_native && !logged_native) {
      ACO_LOG("fg: captured native %ux%u motion, depth and color with Super Resolution off", C.dw, C.dh);
      logged_native = true;
    }
  }
  if (!composited) return false;  // observe the native DLAA copy without replacing it
  if (!S.out_srv) return false;
  InternalScope internal;
  ID3D11RenderTargetView* o = C.real_rtv.Get();
  set_rt(c, 1, &o, nullptr);
  D3D11_VIEWPORT vp{0, 0, float(C.dw), float(C.dh), 0, 1};
  D3D11_RECT r{0, 0, LONG(C.dw), LONG(C.dh)};
  if (fitted_scene() && (immediate().nvp || placement)) {
    // A scene smaller than the back buffer: the game's own placement (its viewport in the back
    // buffer), scaled to the display. Stretched, it covers the screen; letterboxed, the bars are
    // cleared black as the game clears its back buffer.
    const float sx = float(C.dw) / float(C.rw), sy = float(C.dh) / float(C.rh);
    if (immediate().nvp) {
      vp = immediate().vp[0];
      vp.TopLeftX *= sx;
      vp.TopLeftY *= sy;
      vp.Width *= sx;
      vp.Height *= sy;
    }
    if (placement) {
      vp.TopLeftX = placement->x;
      vp.TopLeftY = placement->y;
      vp.Width = placement->width;
      vp.Height = placement->height;
    }
    const bool covers = vp.TopLeftX <= 0.5f && vp.TopLeftY <= 0.5f && vp.TopLeftX + vp.Width >= float(C.dw) - 0.5f &&
                        vp.TopLeftY + vp.Height >= float(C.dh) - 0.5f;
    if (!covers) {
      const float black[4] = {0, 0, 0, 1};
      c->ClearRenderTargetView(o, black);
    }
    static std::atomic<int> logs{0};
    if (logs.fetch_add(1) < 4)
      ACO_LOG("sr: the final copy places the %ux%u scene at %.0fx%.0f@%.0f,%.0f in the %ux%u back buffer: %.1fx%.1f@%.1f,%.1f "
              "on the display%s",
              C.sw, C.sh, immediate().vp[0].Width, immediate().vp[0].Height, immediate().vp[0].TopLeftX, immediate().vp[0].TopLeftY, C.rw, C.rh, vp.Width,
              vp.Height, vp.TopLeftX, vp.TopLeftY, covers ? "" : " (bars cleared)");
  }
  set_vp(c, 1, &vp);
  set_sc(c, 1, &r);
  ID3D11ShaderResourceView* src = S.out_srv.Get();
  c->PSSetShaderResources(0, 1, &src);
  // Unity's copy blends premultiplied (ONE, INV_SRC_ALPHA) over the back buffer it cleared; ours
  // holds DLSS's output, whose alpha is not the scene's, over a real back buffer nobody cleared
  // (live, r21-r22: white wherever the HUD was not). It is a copy: drawn unblended
  // (profile().copy_unblended; Gaslight keeps the game's state).
  ComPtr<ID3D11BlendState> blend;
  float factor[4];
  UINT mask = 0;
  if (profile().copy_unblended) c->OMGetBlendState(&blend, factor, &mask);
  bool blended = false;
  if (blend) {
    D3D11_BLEND_DESC bd;
    blend->GetDesc(&bd);
    blended = bd.RenderTarget[0].BlendEnable;
  }
  if (blended) c->OMSetBlendState(nullptr, nullptr, 0xffffffff);
  draw_orig(c, n, start);
  if (blended) c->OMSetBlendState(blend.Get(), factor, mask);
  ID3D11RenderTargetView* back = rt.Get();
  set_rt(c, 1, &back, ds.Get());
  game_viewports(c);
  ID3D11ShaderResourceView* t0p = t0.Get();
  c->PSSetShaderResources(0, 1, &t0p);
  st.copies++;
  g_eye_scene[current_eye()].presented = g_frame.load();
  {
    FrameNote& fn = note(g_frame.load());
    fn.copies++;
    fn.copy_tid = GetCurrentThreadId();
  }
  return true;
}

// Present without our copy (menus, loading, a frame without the composite): the game's frame at the
// render size, scaled into the real back buffer. A frame we composited at the display size but the
// game did not copy out (it composited straight into its back buffer) is presented from S.out, which
// holds its UI; the game's back buffer does not (0.1.0-dev.3 showed it without).
bool draw_to_rect(ID3D11RenderTargetView* target, ID3D11ShaderResourceView* src, SceneRect rect, bool clear,
                  ID3D11BlendState* blend, const float* blend_factor, ID3D11PixelShader* pixel_shader) {
  return privately([&](ID3D11DeviceContext* c) {
    if (clear) {
      const float black[4]{0, 0, 0, 1};
      c->ClearRenderTargetView(target, black);
    }
    ID3D11RenderTargetView* o = target;
    c->OMSetRenderTargets(1, &o, nullptr);
    D3D11_VIEWPORT vp{rect.x, rect.y, rect.width, rect.height, 0, 1};
    c->RSSetViewports(1, &vp);
    c->RSSetState(S.rs.Get());
    c->OMSetBlendState(blend ? blend : S.blend.Get(), blend_factor, 0xffffffff);
    c->OMSetDepthStencilState(S.dss.Get(), 0);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->IASetInputLayout(nullptr);
    c->VSSetShader(S.vs_full.Get(), nullptr, 0);
    c->PSSetShader(pixel_shader ? pixel_shader : S.ps_blit.Get(), nullptr, 0);
    ID3D11SamplerState* l = S.linear.Get();
    c->PSSetShaderResources(0, 1, &src);
    c->PSSetSamplers(0, 1, &l);
    c->Draw(3, 0);
    ID3D11RenderTargetView* none = nullptr;
    c->OMSetRenderTargets(1, &none, nullptr);
    ID3D11ShaderResourceView* ns = nullptr;
    c->PSSetShaderResources(0, 1, &ns);
    return true;
  });
}

bool draw_flat(ID3D11RenderTargetView* target, ID3D11ShaderResourceView* src, UINT width, UINT height) {
  return draw_to_rect(target, src, {0, 0, float(width), float(height)}, false);
}

void present_blit() {
  if (!C.virt || !C.virt_srv || !C.real_rtv || !make_resources()) return;
  const bool composited = S.output.matches(g_frame.load(), current_eye()) && S.out_srv;
  ID3D11ShaderResourceView* src = composited ? S.out_srv.Get() : C.virt_srv.Get();
  if (!draw_flat(C.real_rtv.Get(), src, C.dw, C.dh)) return;
  g_eye_scene[current_eye()].presented = g_frame.load();
  st.present_blits++;
  note(g_frame.load()).blits++;
}

// ---- swapchain helpers ----
using GetBufferFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, REFIID, void**);
using GetDescFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, DXGI_SWAP_CHAIN_DESC*);
using ResizeFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

// The display size is the desired scale when SR is off or unavailable. Keep the active
// backbuffer at its existing extent until the game's normal window-thread mode change.
float wanted_scale() {
  if (g_hdr_layout.load()) return g_hdr_game_mode.load() ? g_hdr_scale.load() : 1.0f;
  if (hdr::desktop_requested() && (!g_hdr_desktop_settled.load() || g_frame.load() < 120)) return 1.0f;
  const Backend upscaler = backend();
  if (!config().sr_enabled || sr_state(upscaler) == kNgxUnavailable) return 1.0f;
  return std::clamp(config().render_scale(upscaler == Backend::fsr), 0.25f, 1.0f);
}

DXGI_FORMAT back_buffer_view_format(DXGI_FORMAT format) {
  if (format == DXGI_FORMAT_R8G8B8A8_TYPELESS) return DXGI_FORMAT_R8G8B8A8_UNORM;
  if (format == DXGI_FORMAT_B8G8R8A8_TYPELESS) return DXGI_FORMAT_B8G8R8A8_UNORM;
  return format;
}

void restore_real_back_buffer(IDXGISwapChain* sc, Chain& chain) {
  chain.real_bb = present_target(sc);
  if (!chain.real_bb) return;
  D3D11_TEXTURE2D_DESC desc{};
  chain.real_bb->GetDesc(&desc);
  D3D11_RENDER_TARGET_VIEW_DESC view{};
  view.Format = back_buffer_view_format(desc.Format);
  view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
  g_dev->CreateRenderTargetView(chain.real_bb.Get(), &view, &chain.real_rtv);
}

struct HdrOwner {
  hdr::RenderLayout layout;
  uint64_t generation = 0;
  ComPtr<ID3D11Texture2D> logical;
  bool owns_layout = false, evaluate = false;
};

// req: the render size the game asked for in ResizeBuffers (0: the display size scaled).
void setup_chain(IDXGISwapChain* sc, const char* why, Size req = {}, Size carrier = {}, const HdrOwner* hdr_owner = nullptr) {
  DXGI_SWAP_CHAIN_DESC d{};
  if (FAILED(reinterpret_cast<GetDescFn>(original(sc, SwapChain_GetDesc))(sc, &d))) return;
  coordinates::set_windowed(d.Windowed);
  C.sc = sc;
  C.window = d.OutputWindow;
  const Size surface{d.BufferDesc.Width, d.BufferDesc.Height};
  C.dw = d.BufferDesc.Width;
  C.dh = d.BufferDesc.Height;
  C.fmt = d.BufferDesc.Format;
  C.virt_tex.Reset();
  C.virt_srv.Reset();
  C.real_bb.Reset();
  C.carrier.Reset();
  C.desktop_carrier_rtv.Reset();
  C.desktop_eye_srv.Reset();
  C.real_rtv.Reset();
  C.virt = false;
  const bool owns_hdr_layout = hdr_owner && hdr_owner->owns_layout;
  g_hdr_layout = owns_hdr_layout;
  if (hdr_owner && hdr_owner->logical) C.real_bb = hdr_owner->logical;
  else C.real_bb = present_target(sc);
  g_wide_owner.store(nullptr);
  const bool desktop = !aco::display_hint_sbs();
  // Full width is a startup option, but stereo mode is live. Give the game a stable private
  // eye from startup even if the actual desktop swapchain starts as a regular flat surface.
  const bool wait = !owns_hdr_layout && desktop && !carrier.w && desktop_transport_available() &&
                    stereo_display::desktop_full_configured() && C.dw >= 256 &&
                    C.dw <= D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION / 2 && C.dh >= 144 && C.dh <= 4320;
  C.desktop_single_pane = false;
  C.next_map_check = 0;
  if (!owns_hdr_layout && C.real_bb && (wait || (carrier.w && carrier == Size{C.dw, C.dh})) &&
      game_surface(sc, d.OutputWindow)) {
    D3D11_TEXTURE2D_DESC td{};
    C.real_bb->GetDesc(&td);
    if (td.Width == C.dw && td.Height == C.dh && td.ArraySize == 1 && td.MipLevels == 1 &&
        td.SampleDesc.Count == 1 && (td.Format == DXGI_FORMAT_R8G8B8A8_UNORM || td.Format == DXGI_FORMAT_B8G8R8A8_UNORM)) {
      if (!wait) td.Width /= 2;
      td.Usage = D3D11_USAGE_DEFAULT;
      td.CPUAccessFlags = td.MiscFlags = 0;
      td.BindFlags |= D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
      ComPtr<ID3D11Texture2D> eye;
      if (SUCCEEDED(g_dev->CreateTexture2D(&td, nullptr, &eye)) &&
          (!desktop || (make_resources() && SUCCEEDED(g_dev->CreateRenderTargetView(C.real_bb.Get(), nullptr, &C.desktop_carrier_rtv)) &&
                        SUCCEEDED(g_dev->CreateShaderResourceView(eye.Get(), nullptr, &C.desktop_eye_srv))))) {
        C.carrier.Swap(C.real_bb);
        C.real_bb = std::move(eye);
        C.dw = td.Width;
        C.desktop_single_pane = wait;
        g_wide_owner.store(sc);
        if (wait) ACO_LOG("stereo: waiting for the native Wayland game window to map, eye %ux%u", C.dw, C.dh);
        else ACO_LOG("stereo: %s carrier %ux%u, each optical view %ux%u", desktop ? "native Wayland" : "Quiver stream",
                     carrier.w, carrier.h, C.dw, C.dh);
      }
    }
  }
  C.rw = req.w ? req.w : scaled(C.dw);
  C.rh = req.h ? req.h : scaled(C.dh);
  if (C.rw >= C.dw && C.rh >= C.dh) {
    C.rw = C.dw;
    C.rh = C.dh;
  }

  if (C.real_bb) {
    D3D11_TEXTURE2D_DESC td;
    C.real_bb->GetDesc(&td);
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    rd.Format = back_buffer_view_format(td.Format);
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    g_dev->CreateRenderTargetView(C.real_bb.Get(), &rd, &C.real_rtv);
    if (!owns_hdr_layout && (C.rw != C.dw || C.rh != C.dh)) {
      td.Width = C.rw;
      td.Height = C.rh;
      td.BindFlags |= D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
      td.MiscFlags = 0;
      td.CPUAccessFlags = 0;
      td.Usage = D3D11_USAGE_DEFAULT;
      D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
      sd.Format = rd.Format;
      sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
      sd.Texture2D.MipLevels = 1;
      if (SUCCEEDED(g_dev->CreateTexture2D(&td, nullptr, &C.virt_tex)) &&
          SUCCEEDED(g_dev->CreateShaderResourceView(C.virt_tex.Get(), &sd, &C.virt_srv)))
        C.virt = true;
    }
  }
  if (owns_hdr_layout) {
    C.rw = hdr_owner->layout.render.width;
    C.rh = hdr_owner->layout.render.height;
    C.dw = hdr_owner->layout.output.width;
    C.dh = hdr_owner->layout.output.height;
  } else if (!C.virt) {
    C.rw = C.dw;
    C.rh = C.dh;
  }
  {
    std::lock_guard ml(g_modes_mu);
    // The verified private Wayland eye stays the HWND's size while the carrier becomes double width.
    g_applied_client = C.desktop_eye_srv ? Size{C.dw, C.dh} : surface;
    g_applied_render = {C.rw, C.rh};
  }
  g_buffer_size = uint64_t(C.rw) << 32 | C.rh;
  C.sw = C.rw;
  C.sh = C.rh;
  C.ow = C.dw;
  C.oh = C.dh;
  g_rw = C.rw;
  g_routing = C.virt || sr_route_requested();
  g_rh = C.rh;
  const float ratio = float(C.rw) / float(C.dw);
  g_phases = std::clamp(int(std::ceil(8.0f / (ratio * ratio))), 8, 72);
  ACO_LOG("sr: swapchain %s: display %ux%u, the game renders at %ux%u%s (%d jitter phases)", why, C.dw, C.dh, C.rw,
          C.rh, C.virt ? " (our back buffer)" : "", g_phases.load());
}

}  // namespace

// ---- public ----

bool installed() { return g_installed.load(); }

bool display_configured() { return g_display_configured.load(); }

bool game_startup_borderless() { return g_game && g_game->startup_borderless && g_game->startup_borderless(); }

UINT selected_adapter_vendor() { return g_selected_adapter_vendor.load(); }

UINT dxgi_adapter_vendor() { return g_dxgi_vendor.load(); }

bool ngx_starting() { return g_ngx_state.load() == 1; }

bool nvapi_adapter() {
  const UINT dxgi = g_dxgi_vendor.load();
  return g_selected_adapter_vendor.load() == kNvidia && (!dxgi || dxgi == kNvidia);
}

void note_first_device(ID3D11Device* dev) {
  if (!dev || g_first_vendor.load()) return;
  g_first_dxgi_vendor = dxgi_vendor(dev);
  g_first_vendor = adapter_vendor(dev);
}

void configure_display() {
  refresh_carrier(nullptr);
  const float scale = wanted_scale();
  if (const GameHooks* gh = profile().game; gh && gh->init()) g_game = gh;
  if (scale < 1.0f && !aco::display_hint_sbs() && g_game && g_game->native_startup && g_game->native_startup()) {
    g_startup = Startup::native;
    ACO_LOG("sr: using native display modes for Unity startup; deferred requested render scale %.3f", scale);
  }
  {
    std::lock_guard lk(g_modes_mu);
    g_scale = g_startup == Startup::ordinary ? scale : 1.0f;
    g_logged_scale = scale;
  }
  g_display_configured.store(true, std::memory_order_release);
}

void install(ID3D11Device* dev) {
  g_dev = dev;
  dev->GetImmediateContext(&g_imm);
  g_imm->Release();  // the device keeps it
  // The recorder routes these shared slots through SR, keeping the original game arguments
  // before redirecting the UI target or changing the viewport.
  hook_vtable(g_imm, Context_OMSetRenderTargets, reinterpret_cast<void*>(hk_OMSetRenderTargets));
  hook_vtable(g_imm, Context_OMSetRenderTargetsAndUnorderedAccessViews,
              reinterpret_cast<void*>(hk_OMSetRenderTargetsAndUAVs));
  hook_vtable(g_imm, Context_RSSetViewports, reinterpret_cast<void*>(hk_RSSetViewports));
  hook_vtable(g_imm, Context_RSSetScissorRects, reinterpret_cast<void*>(hk_RSSetScissorRects));
  hook_vtable(g_imm, Context_ClearState, reinterpret_cast<void*>(hk_ClearState));
  g_toggle.sync();
  const UINT vendor = adapter_vendor(dev);
  g_selected_adapter_vendor.store(vendor);
  g_dxgi_vendor.store(dxgi_vendor(dev));
  if (vendor && vendor != 0x10de) {
    g_ngx_state = kNgxUnavailable;
    ACO_LOG("sr: DLSS unavailable on the selected D3D11 adapter (vendor %04x): NGX is not loaded ([upscaler] "
            "backend=auto|fsr uses FSR 3.1)", vendor);
  }
  g_motion_flags_on = config().dump_motion_flags;
  g_installed = true;
  ACO_LOG("sr: installed (SR %s at startup, render scale %.3f%s; device flags 0x%x)", config().sr_enabled ? "on" : "off",
          cur_scale(), g_game ? ", live render scale through the game's apply path" : ", applies at startup only",
          dev->GetCreationFlags());
  // NGX starts now, on a worker thread, so DLSS is ready when the game first needs it; FSR's shaders
  // compile on a thread of their own (sr_state). Neither starts for a backend that isn't selected.
  const Backend upscaler = backend();
  if (config().sr_enabled && upscaler == Backend::dlss) start_ngx();
  else if (config().sr_enabled && upscaler == Backend::fsr) sr_state(upscaler);
}

void swapchain_created(IDXGISwapChain* sc) {
  if (!g_installed) return;
  // Acquire the HDR carrier's snapshot before entering the SR lock. At Present
  // the carrier may call back into SR, so the reverse lock order cannot be used.
  HdrOwner owner;
  owner.owns_layout = hdr::sr_layout(sc, owner.layout, &owner.generation, owner.logical.GetAddressOf(), &owner.evaluate);
  if (!owner.owns_layout) hdr::logical_buffer(sc, owner.logical.GetAddressOf());
  {
    std::lock_guard lk(g_mu);
    if (sc != C.sc) {
      g_hdr_stream_quality_owner = nullptr;
      g_hdr_feature_failed = false;
      g_hdr_mode_failed = false;
      g_hdr_mode_request = {};
      g_hdr_stream_mode = {};
      if (g_live_hdr_stream) {
        g_live_pending = g_live_hdr_stream = false;
        g_live_res = {};
      }
    }
    const bool was_hdr = g_hdr_eval.exchange(false);
    release_sized();
    if (was_hdr || owner.evaluate) {
      std::lock_guard map_lock(g_map_mu);
      g_hdr_recordings.clear();
    }
    // Called before the game owns any buffers. Combined CreateDeviceAndSwapChain
    // takes this route as well as both factory creation methods.
    DXGI_SWAP_CHAIN_DESC d{};
    Size carrier{};
    if (!owner.owns_layout && SUCCEEDED(reinterpret_cast<GetDescFn>(original(sc, SwapChain_GetDesc))(sc, &d))) {
      carrier = carrier_for(sc, d.OutputWindow);
      if (carrier.w && Size{d.BufferDesc.Width, d.BufferDesc.Height} != carrier) {
        if (present_threaded()) fg12_drop_proxy(sc);
        auto hr = reinterpret_cast<ResizeFn>(original(sc, SwapChain_ResizeBuffers))(sc, 0, carrier.w, carrier.h,
                                                                                   DXGI_FORMAT_UNKNOWN, d.Flags);
        ACO_LOG("stereo: prepare %ux%u stream buffers, hr=0x%08lx", carrier.w, carrier.h, hr);
      }
    }
    setup_chain(sc, "created", {}, carrier, &owner);
    g_hdr_generation.store(owner.generation);
    if (owner.evaluate) g_hdr_epoch.fetch_add(1);
    g_hdr_eval.store(owner.evaluate && g_selected_adapter_vendor.load() == 0x10de);
    g_hdr_native.store(g_hdr_eval.load() && !owner.layout.split());
    g_hdr_desktop_settled.store(true);
    if (owner.evaluate) {
      static std::atomic<bool> logged{false};
      if (!g_hdr_eval.load() && !logged.exchange(true))
        ACO_LOG("hdr: HDR Super Resolution is DLSS-only and this adapter (vendor %04x) is not NVIDIA's: the stream keeps "
                "the game's own path", g_selected_adapter_vendor.load());
      else if (g_hdr_eval.load() && config().backend == "fsr" && !logged.exchange(true))
        ACO_LOG("hdr: HDR Super Resolution is DLSS-only: [upscaler] backend=fsr applies to SDR frames");
    }
  }
  if (g_hdr_eval.load()) start_ngx();
}

bool resize_buffers(IDXGISwapChain* sc, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT flags, HRESULT* hr) {
  if (!g_installed) return false;
  std::lock_guard lk(g_mu);
  if (sc != C.sc) return false;
  // The game can keep a private buffer when its resize fails. Keep its identity, without
  // retaining references to the actual DXGI buffers that must be released before resize.
  const bool had_carrier = bool(C.carrier);
  const bool holding_spatial = C.virt && sr_state() == kNgxUnavailable;
  Chain old;
  if (had_carrier || holding_spatial) {
    old = C;
    old.carrier.Reset();
    old.desktop_carrier_rtv.Reset();
    if (!had_carrier) {
      old.real_bb.Reset();
      old.real_rtv.Reset();
    }
  }
  // Our references to the real buffers go first, or DXGI refuses the resize.
  C.real_rtv.Reset();
  C.real_bb.Reset();
  C.carrier.Reset();
  C.desktop_carrier_rtv.Reset();
  C.desktop_eye_srv.Reset();
  C.virt_srv.Reset();
  C.virt_tex.Reset();
  C.virt = false;
  release_sized();
  if (present_threaded()) fg12_drop_proxy(sc);
  // The game asks for the size of the display mode it picked: a scaled one maps back to the real.
  UINT dw = w, dh = h;
  const bool mapped = w && h && real_of(w, h, &dw, &dh);
  DXGI_SWAP_CHAIN_DESC desc{};
  Size carrier{}, borderless{}, borderless_render{};
  if (SUCCEEDED(reinterpret_cast<GetDescFn>(original(sc, SwapChain_GetDesc))(sc, &desc))) {
    carrier = carrier_for(sc, desc.OutputWindow);
    RECT client{};
    if (!aco::display_hint_sbs() && !carrier.w && desc.Windowed &&
        coordinates::borderless_client(desc.OutputWindow, &client)) {
      const Size physical{UINT(client.right - client.left), UINT(client.bottom - client.top)};
      std::lock_guard ml(g_modes_mu);
      const float s = safe_scale(g_scale, g_floor);
      const Size logical = client_of(physical.w, physical.h, s);
      const auto requested = [=](Size size) { return (!w || w == size.w) && (!h || h == size.h); };
      if (requested(physical) || requested(logical) || requested(shown_of(physical.w, physical.h, s)) ||
          (mapped && Size{dw, dh} == physical)) {
        // A mode may come from Win32 client geometry or the engine's scaled list. In borderless
        // both describe the same window, so its physical size is independent of the render scale.
        borderless = physical;
        borderless_render = logical;
      }
    }
  }
  // A game that asks for the desktop's own size (profile().desktop_mode_scaled) renders at the
  // scaled size of it, behind the same virtual back buffer as a scaled mode.
  Size desk_render{};
  if (!borderless.w && !mapped && w && h && profile().desktop_mode_scaled) {
    std::lock_guard ml(g_modes_mu);
    const float s = safe_scale(g_scale, g_floor);
    if (s < 1.0f && g_desk == Size{w, h}) desk_render = client_of(w, h, s);
  }
  const Size actual = carrier.w ? carrier : borderless.w ? borderless : Size{dw, dh};
  *hr = reinterpret_cast<ResizeFn>(original(sc, SwapChain_ResizeBuffers))(sc, n, actual.w, actual.h, f, flags);
  ACO_LOG("sr: game's ResizeBuffers(%u, %ux%u, fmt %d, flags 0x%x)%s -> 0x%08lx", n, w, h, int(f), flags,
          borderless.w    ? " (borderless: the swapchain keeps the monitor size)"
          : mapped        ? " (a scaled display mode: the swapchain gets the real size)"
          : desk_render.w ? " (the desktop's size: the game renders at the scaled size)"
                          : "",
          *hr);
  if (FAILED(*hr) && old.sc) {
    if (had_carrier) {
      old.carrier = present_target(sc);
      if (old.carrier && old.desktop_eye_srv)
        g_dev->CreateRenderTargetView(old.carrier.Get(), nullptr, &old.desktop_carrier_rtv);
    } else {
      restore_real_back_buffer(sc, old);
    }
    C = std::move(old);
    if (holding_spatial)
      ACO_LOG("sr: kept spatial render extent %ux%u after the failed resize; waiting for the game's next display change",
              C.rw, C.rh);
    return true;
  }
  if (mapped && !borderless.w) ACO_LOG("sr: the swapchain is %ux%u", dw, dh);
  {
    std::lock_guard ml(g_modes_mu);
    if (borderless.w) {
      g_game_mode = g_game_real = {};
      g_dw = borderless.w;
      g_dh = borderless.h;
    } else if (w && h) {
      g_game_mode = {w, h};
      g_game_real = mapped ? Size{dw, dh} : Size{};
      if (mapped) {
        g_dw = dw;
        g_dh = dh;
      }
    }
  }
  // The game sizes its targets from the mode it asked for: that is the render size.
  Size render = desk_render.w ? desk_render : w && h ? Size{mapped ? w : dw, mapped ? h : dh} : Size{};
  if (borderless.w) render = borderless_render;
  if (carrier.w) {
    // A forced-fullscreen resize may report the complete native surface. Only
    // eye-shaped input is suitable for the two game cameras, HUD and cinema.
    std::lock_guard ml(g_modes_mu);
    render = client_of(aco::display_hint_sbs() ? carrier.w : carrier.w / 2, carrier.h, safe_scale(g_scale, g_floor));
  }
  setup_chain(sc, "resized", render, carrier);
  return true;
}

void set_live_request(LiveRequestFn fn) { g_live_request = fn; }

void apply_live_scale(const std::function<void()>& reenumerate) {
  if (!g_installed || !g_game) return;
  float want, old;
  Size real, res;
  unsigned hz;
  bool keep_spatial_geometry, hdr_owner, hdr_stream, hdr_quality_request;
  ComPtr<IDXGISwapChain> hdr_chain;
  {
    std::lock_guard lk(g_mu);
    if (!g_live_pending) return;
    want = wanted_scale();
    real = {C.dw, C.dh};
    res = g_live_res;
    hz = g_live_refresh;
    hdr_owner = g_hdr_layout.load();
    hdr_stream = g_live_hdr_stream;
    if (hdr_stream || (hdr_owner && want < 1.0f)) hdr_chain = C.sc;
    hdr_quality_request = hdr_chain && hdr_chain.Get() == g_hdr_stream_quality_owner.load() &&
                          g_hdr_mode_request.waiting(g_frame.load());
    keep_spatial_geometry = C.virt && sr_state() == kNgxUnavailable;
  }
  if (hdr_stream && hdr::stream_game_mode_target(hdr_chain.Get()) != hdr::Extent{res.w, res.h}) {
    std::lock_guard lk(g_mu);
    if (g_live_hdr_stream && hdr_chain.Get() == C.sc && g_live_res == res) {
      g_live_pending = g_live_hdr_stream = false;
      g_live_res = {};
      g_hdr_stream_mode = {};
    }
    return;
  }
  hdr::RenderLayout stream_target;
  if (hdr_owner && want < 1.0f &&
      !hdr::layout_game_mode_ready(hdr_chain.Get(), &stream_target, hdr_quality_request ? &hz : nullptr)) return;
  {
    std::lock_guard ml(g_modes_mu);
    old = g_scale;
    if (!hdr_owner && g_game_real.w) real = g_game_real;
    if (res.w) {
      // Only a size the output offers (the game would otherwise fall back to its last mode).
      bool listed = false;
      for (auto& [w, h] : g_real_modes) listed |= w == res.w && h == res.h;
      if (listed) {
        real = res;
      } else {
        if (hdr_stream) return;
        ACO_LOG("sr: [display] resolution %ux%u is not one of the output's modes: kept %ux%u", res.w, res.h, real.w,
                real.h);
      }
    }
  }
  if (!real.w || !real.h) return;  // no swapchain yet: the next request
  {
    std::lock_guard ml(g_modes_mu);
    g_scale = want;
  }
  reenumerate();  // the game lists the modes again, now shown at the new scale (and the floor is redone)
  // The size the game is asked for, entered in the newest list so it maps back to the real mode: a
  // game that does not list the modes again (Unity: it takes the desktop's size, told scaled, live
  // r42) asks for exactly this size. Syndicate has just listed them: the same entry.
  UINT sw = real.w, shh = real.h;
  show_mode(&sw, &shh);
  const float s = cur_scale();
  const Size shown{sw, shh};
  if (hdr_quality_request) {
    UINT mapped_w = sw, mapped_h = shh;
    // The render size the game will take (its client size); Unity's reshaped row may be shown.
    const Size client = client_of(real.w, real.h, s);
    if (hdr::Extent{client.w, client.h} != stream_target.render || hdr::Extent{real.w, real.h} != stream_target.output ||
        !real_mode(&mapped_w, &mapped_h) || hdr::Extent{mapped_w, mapped_h} != stream_target.output) {
      {
        std::lock_guard ml(g_modes_mu);
        g_scale = old;
      }
      reenumerate();
      std::lock_guard lk(g_mu);
      if (hdr_chain.Get() == C.sc) {
        g_hdr_mode_failed = true;
        g_hdr_mode_request = {};
        g_live_pending = false;
        ACO_LOG("hdr: mode list did not offer the exact Quality pair (%ux%u for %ux%u); keeping native HDR",
                sw, shh, real.w, real.h);
      }
      return;
    }
  }
  // Ordinary mode switches may change the window before ResizeBuffers. During terminal SR
  // recovery, keep the old spatial mode active while the game consumes the native mode list.
  if (!keep_spatial_geometry) {
    g_dw = real.w;
    g_dh = real.h;
  }
  // The game takes one display change at a time: while one of its own is pending, the next request
  // (30 frames on) tries again.
  {
    std::lock_guard lk(g_mu);
    if (hdr_quality_request && (hdr_chain.Get() != C.sc || !g_hdr_mode_request.waiting(g_frame.load())))
      return;
    if (!g_game->request_mode(shown.w, shown.h, hz)) {
      ACO_LOG("sr: the game is busy with a display change: render scale %.3f asked again shortly", want);
      return;
    }
    if (hdr_quality_request) g_hdr_mode_request.accepted_hz = hz;
    g_live_pending = false;
    g_live_hdr_stream = false;
    g_live_res = {};
    g_live_refresh = 0;
  }
  ACO_LOG("sr: render scale %.3f -> %.3f (%.3f after the floor): the game accepted the request for mode %ux%u (real %ux%u)",
          old, want, s, shown.w, shown.h, real.w, real.h);
}

std::string game_status() { return g_game ? g_game->status() : "null"; }

void set_vert_plus(float min_aspect) {
  if (g_vert_min.exchange(min_aspect) != min_aspect)
    ACO_LOG("sr: Vert+ %s (a scene narrower than %.4f keeps its horizontal field of view%s)",
            min_aspect > 0 ? "on" : "off", min_aspect,
            min_aspect > 0 && !g_cull_known.load() ? "; native camera until the game's culling shaders are seen" : "");
}

void display_size(UINT* w, UINT* h) {
  *w = g_dw.load();
  *h = g_dh.load();
}

bool scaling_modes() { return g_display_configured && cur_scale() < 1.0f; }

bool hdr_startup_mode(UINT desk_w, UINT desk_h, UINT* w, UINT* h) {
  if (!profile().mode_shape || !hdr::desktop_requested() || !config().sr_enabled || !g_display_configured ||
      cur_scale() < 1.0f)
    return false;
  unsigned rw, rh;
  return hdr_mode_sizes(desk_w, desk_h, std::clamp(config().render_scale(false), 0.25f, 1.0f), &rw, &rh, w, h) &&
         (*w != desk_w || *h != desk_h);
}

void enter_mode(UINT shown_w, UINT shown_h, UINT real_w, UINT real_h) {
  std::lock_guard lk(g_modes_mu);
  if (g_gens.empty()) g_gens.push_back({1.0f, {}});
  g_gens.back().map.push_back({{shown_w, shown_h}, {real_w, real_h}});
}
#ifdef ANVIL11_STEREO_REPLAY
bool stereo_native_frame() { return g_installed && !g_routing; }
float stereo_projection_zoom() { return vert_zoom(); }
#endif
void begin_modes(UINT desk_w, UINT desk_h, const std::vector<std::pair<UINT, UINT>>& modes) {
  if (!g_display_configured) return;
  std::lock_guard lk(g_modes_mu);
  // The desktop as first seen: once the game is in fullscreen the output reports its mode instead.
  if (!g_desk.w) g_desk = {desk_w, desk_h};
  g_real_modes = modes;
  const Size desk_eye = client_of(desk_w, desk_h, 1);
  const float floor = scale_floor(desk_eye.w, desk_eye.h, modes);
  if (floor != g_floor && g_scale < 1.0f && g_scale < floor)
    ACO_LOG("sr: render scale %.3f is too small for a %ux%u desktop: the game exits at startup unless a 4:3, 5:4, "
            "16:9 or 16:10 display mode is shown at least %d lines tall; rendering at %.3f instead",
            g_scale, desk_w, desk_h, config().min_mode_h, safe_scale(g_scale, floor));
  g_floor = floor;
}

void show_mode(UINT* w, UINT* h) {
  if (!g_display_configured || !w || !h) return;
  std::lock_guard lk(g_modes_mu);
  const float s = safe_scale(g_scale, g_floor);
  Size real{*w, *h}, shown = shown_of(*w, *h, s), client = client_of(*w, *h, s);
  // SR never scaled the modes and the port reshapes none: inert
  if (s >= 1.0f && g_gens.empty() && shown == real) return;
  if (g_gens.empty() || g_gens.back().scale != s) {
    g_gens.push_back({s, {}});
    if (g_gens.size() > 8) g_gens.erase(g_gens.begin());
    ACO_LOG("sr: display modes shown at render scale %.3f (mode list %zu)", s, g_gens.size());
  }
  auto& map = g_gens.back().map;
  bool known = false, known_client = client == shown;
  for (auto& e : map) {
    // Two real modes shown at one size (a reshaped mode next to one of that shape: 2000x1200 and
    // 1920x1200 both shown 1280x800): the desktop's wins, as the game asks for the desktop's.
    if (e.first == shown && e.second != real && real == g_desk) {
      ACO_LOG("sr: mode list %zu: %ux%u shown as %ux%u, which was %ux%u's", g_gens.size(), real.w, real.h, shown.w,
              shown.h, e.second.w, e.second.h);
      e.second = real;
    }
    known |= e.first == shown;
    known_client |= e.first == client;
  }
  if (!known) {
    map.push_back({shown, real});
    if (map.size() <= 48)
      ACO_LOG("sr: mode list %zu: %ux%u shown as %ux%u%s", g_gens.size(), real.w, real.h, shown.w, shown.h,
              client == shown ? "" : " (a shape the game accepts)");
  }
  // The game renders at its client size, which keeps the mode's own shape: that size maps back too.
  if (!known_client) map.push_back({client, real});
  *w = shown.w;
  *h = shown.h;
}

void shown_size(UINT w, UINT h, UINT* sw, UINT* sh) {
  Size r{w, h};
  if (g_display_configured) {
    std::lock_guard lk(g_modes_mu);
    const float s = safe_scale(g_scale, g_floor);
    if (s < 1.0f || profile().mode_shape || stream_carrier().w) r = shown_of(w, h, s);
  }
  *sw = r.w;
  *sh = r.h;
}

void client_size(UINT w, UINT h, UINT* cw, UINT* ch) {
  Size r{w, h};
  if (g_display_configured) {
    std::lock_guard lk(g_modes_mu);
    // A terminal SR fallback can advertise a native mode before the game accepts or applies it.
    // Keep the current Win32 client in the same coordinate space as GetDesc and GetBuffer.
    if (sr_state() == kNgxUnavailable && g_applied_render.w && r == g_applied_client)
      r = g_applied_render;
    else
      r = client_of(w, h, safe_scale(g_scale, g_floor));
  }
  *cw = r.w;
  *ch = r.h;
}

bool packed_stream_client(UINT w, UINT h) { return w && h && stream_carrier() == Size{w, h}; }

bool present_threaded() {
  static const bool on = [] {
    const bool wanted = ini_read(L"fg", L"present_thread", "0") == "1" && !hdr::configured();
    if (wanted) ACO_LOG("fg: SDR frames go through the present thread ([fg] present_thread=1)");
    return wanted;
  }();
  return on;
}

// What our finished frames are drawn into: the swapchain's buffer, or the present thread's texture.
ComPtr<ID3D11Texture2D> present_target(IDXGISwapChain* sc) {
  ComPtr<ID3D11Texture2D> out;
  if (present_threaded()) out.Attach(fg12_ensure_proxy(sc));
  if (!out) reinterpret_cast<GetBufferFn>(original(sc, SwapChain_GetBuffer))(sc, 0, IID_PPV_ARGS(&out));
  return out;
}

bool real_mode(UINT* w, UINT* h) {
  if (!g_display_configured || !w || !h) return false;
  return real_of(*w, *h, w, h);
}

bool get_buffer(IDXGISwapChain* sc, UINT index, REFIID riid, void** out) {
  if (!g_installed) return false;
  std::lock_guard lk(g_mu);
  if (sc != C.sc || index != 0 || !out) return false;
  auto* buffer = C.virt ? C.virt_tex.Get() : (C.carrier || C.desktop_eye_srv || present_threaded()) ? C.real_bb.Get() : nullptr;
  return buffer && SUCCEEDED(buffer->QueryInterface(riid, out));
}

void adjust_desc(IDXGISwapChain* sc, UINT* w, UINT* h) {
  if (!g_installed) return;
  std::lock_guard lk(g_mu);
  if (sc != C.sc || (!C.virt && !C.carrier && !C.desktop_eye_srv)) return;
  if (w) *w = C.rw;
  if (h) *h = C.rh;
}

EyeScope::EyeScope(unsigned eye) : previous_(t_eye) {
  if (eye < g_eye_scene.size()) t_eye = eye;
}

EyeScope::~EyeScope() { t_eye = previous_; }

bool stereo_active() { return g_stereo_active.load(std::memory_order_acquire); }
bool native_fg_stereo() { return g_native_fg_stereo.load(std::memory_order_acquire); }

bool stereo_ui_phase() { return g_eye_scene[current_eye()].ui_phase.load(); }

void set_stereo_active(bool active) {
  std::lock_guard lk(g_mu);
  if (stereo_active() == active) return;
  reset_temporal();
  reset_sources();
  g_eye_bindings[1] = {};
  {
    std::lock_guard lists(g_map_mu);
    g_scene_lists.clear();
    g_fg_depth_lists.clear();
  }
  fg12_break_history();
  g_stereo_active.store(active, std::memory_order_release);
}

void set_native_fg_stereo(bool active) {
  if (native_fg_stereo() == active) return;
  std::lock_guard lk(g_mu);
  if (native_fg_stereo() == active) return;
  S.fg_native = {};
  reset_sources();
  {
    std::lock_guard lists(g_map_mu);
    g_scene_lists.clear();
    g_fg_depth_lists.clear();
  }
  fg12_break_history();
  g_native_fg_stereo.store(active, std::memory_order_release);
}

bool eye_camera(unsigned eye, void* data, size_t bytes, bool depth_camera, ID3D11CommandList* depth_list) {
  if (!eye_sources_active() || eye != current_eye() || !data || bytes != kCamBytes) return false;
  Cam camera{};
  memcpy(&camera, data, kCamBytes);
  if (!main_view(camera)) return false;
  for (int row = L.rel_vp; row < L.rel_vp + 4; ++row)
    for (const float value : camera.r[row])
      if (!std::isfinite(value)) return false;
  for (unsigned i = 0; i < 3; ++i)
    if (!std::isfinite(camera.r[L.eye][i])) return false;
  const uint64_t frame = g_frame.load();
  float jx = 0, jy = 0;
  const bool jitter = stereo_active() && g_jitter_on.load() && !fg12_bootstrapping();
  if (jitter) jitter_px(frame, &jx, &jy);
  if (depth_camera) {
    std::lock_guard lk(g_cam_mu);
    auto& input = g_eye_input[eye];
    if (input.frame == frame && input.depth_list == depth_list) {
      input.ambiguous |= std::memcmp(input.camera.r[L.rel_vp], camera.r[L.rel_vp], sizeof(float) * 16) ||
                         std::memcmp(input.camera.r[L.eye], camera.r[L.eye], sizeof(float) * 3);
    } else {
      input = {camera, frame, false, depth_list, jx, jy};
    }
  }
  if (jitter) {
    apply_jitter(camera, 2.0f * jx / float(g_rw.load()), -2.0f * jy / float(g_rh.load()));
    memcpy(data, &camera, kCamBytes);
  }
  return true;
}

void reset_stereo_history() {
  std::lock_guard lk(g_mu);
  if (stereo_active()) reset_temporal();
}

std::string stereo_receipt_json() {
  std::lock_guard lock(g_mu);
  std::lock_guard cameras(g_cam_mu);
  std::lock_guard depths(g_depth_mu);
  const uint64_t frame = g_frame.load();
  std::string json = "{\"frame\":" + std::to_string(frame) + ",\"eyes\":[";
  for (unsigned i = 0; i < g_eye_scene.size(); ++i) {
    const auto& scene = g_eye_scene[i];
    const auto& input = g_eye_input[i];
    const bool camera = input.frame == frame && !input.ambiguous;
    const bool depth = scene.depth_frame == frame && scene.depth;
    const auto b = [](bool value) { return value ? "true" : "false"; };
    if (i) json += ',';
    json += std::string("{\"camera\":") + b(camera) + ",\"depth\":" + b(depth) +
            ",\"camera_source\":\"" + (camera ? (input.depth_list ? "deferred" : "immediate") : "none") + '"' +
            ",\"same_list\":" + b(camera && depth && input.depth_list == scene.depth_list) +
            ",\"graded\":" + b(scene.graded == frame) + ",\"feature\":" + b(S.features[i].handle != nullptr) +
            ",\"ui_unjittered\":" + b(scene.ui_unjittered == frame) +
            ",\"evaluated\":" + b(scene.upscaled == frame) + ",\"private_output\":" + b(scene.output_frame == frame) +
            ",\"reset\":" + b(scene.reset) +
            ",\"jitter\":[" + std::to_string(input.jitter_x) + "," + std::to_string(input.jitter_y) + "]";
    if (scene.fitted_copy == frame) {
      const auto& rect = scene.fitted_rect;
      json += ",\"fitted_rect\":[" + std::to_string(rect.x) + "," + std::to_string(rect.y) + "," +
              std::to_string(rect.width) + "," + std::to_string(rect.height) + "]";
    }
    json += '}';
  }
  return json + "]}";
}

bool full_stream_target(IDXGISwapChain* sc, ID3D11Texture2D** eye) {
  if (eye) *eye = nullptr;
  if (!sc || sc != g_wide_owner.load()) return false;
  std::lock_guard lock(g_mu);
  if (!C.carrier || sc != C.sc) return false;
  if (eye) C.real_bb.CopyTo(eye);
  return true;
}

bool full_stream_visible(IDXGISwapChain* sc) {
  std::lock_guard lock(g_mu);
  InternalScope internal;
  WINDOWINFO info{sizeof(info)};
  return C.sc == sc && C.carrier && !C.desktop_single_pane &&
         (!C.desktop_eye_srv || aco::hypr_display_stereo() == 1) && GetWindowInfo(C.window, &info) &&
         info.rcClient.right - info.rcClient.left == LONG(C.desktop_eye_srv ? C.dw : C.dw * 2) &&
         info.rcClient.bottom - info.rcClient.top == LONG(C.dh);
}

// The game's private eye remains valid while only the compositor's buffer is resized.
static bool bind_desktop_carrier(IDXGISwapChain* sc) {
  ComPtr<ID3D11Texture2D> carrier = present_target(sc);
  if (!carrier) return false;
  D3D11_TEXTURE2D_DESC desc{};
  carrier->GetDesc(&desc);
  if (desc.Height != C.dh || desc.Format != C.fmt || desc.SampleDesc.Count != 1 ||
      desc.MipLevels != 1 || desc.ArraySize != 1 || (desc.Width != C.dw && desc.Width != 2 * C.dw))
    return false;
  const bool single = desc.Width == C.dw;
  if (!single && FAILED(g_dev->CreateRenderTargetView(carrier.Get(), nullptr, &C.desktop_carrier_rtv)))
    return false;
  C.carrier = std::move(carrier);
  C.desktop_single_pane = single;
  return true;
}

static void resize_desktop_carrier(IDXGISwapChain* sc, Size size) {
  DXGI_SWAP_CHAIN_DESC before{};
  const auto describe = reinterpret_cast<GetDescFn>(original(sc, SwapChain_GetDesc));
  if (FAILED(describe(sc, &before))) return;
  const bool was_single = C.desktop_single_pane;
  const auto resize = reinterpret_cast<ResizeFn>(original(sc, SwapChain_ResizeBuffers));
  C.desktop_carrier_rtv.Reset();
  C.carrier.Reset();
  if (present_threaded()) fg12_drop_proxy(sc);
  const HRESULT hr = resize(sc, 0, size.w, size.h, DXGI_FORMAT_UNKNOWN, before.Flags);
  if (!bind_desktop_carrier(sc) && SUCCEEDED(hr)) {
    if (present_threaded()) fg12_drop_proxy(sc);
    resize(sc, 0, before.BufferDesc.Width, before.BufferDesc.Height, DXGI_FORMAT_UNKNOWN, before.Flags);
    if (!bind_desktop_carrier(sc)) return;
  }
  if (C.desktop_single_pane == was_single) return;
  S.fg_native = {};
  S.fg_frame = S.fg_copy = kNoFrame;
  fg::resize();
  fg12_break_history();
  if (C.desktop_single_pane)
    ACO_LOG("stereo: restored native Wayland single-pane carrier %ux%u", C.dw, C.dh);
  else
    ACO_LOG("stereo: mapped native Wayland carrier %ux%u, each optical view %ux%u", 2 * C.dw, C.dh, C.dw, C.dh);
}

// Films, menus and loading screens are one composed game image. A Quiver stream remains
// double width for the session. A flat desktop can return to its normal single-pane swapchain.
bool stream_mono_frame(IDXGISwapChain* sc, bool resize_carrier) {
  if (!sc || sc != g_wide_owner.load()) return false;
  std::lock_guard lock(g_mu);
  if (!C.real_bb || C.sc != sc) return false;
  if (C.desktop_eye_srv) {
    if (!C.carrier && !bind_desktop_carrier(sc)) return false;
    const bool requested = desktop_transport_requested();
    const ULONGLONG now = GetTickCount64();
    if (resize_carrier && now >= C.next_map_check) {
      Size next{};
      if (C.desktop_single_pane && requested && aco::hypr_display_stereo() == 1) {
        const Size candidate = carrier_for(sc, C.window);
        if (candidate == Size{2 * C.dw, C.dh}) next = candidate;
      } else if (!C.desktop_single_pane && !requested) {
        next = {C.dw, C.dh};
      }
      if (next.w) {
        C.next_map_check = now + 1000;
        resize_desktop_carrier(sc, next);
      }
    }
    if (!C.carrier) return false;
    if (C.desktop_single_pane) {
      InternalScope internal;
      g_imm->CopySubresourceRegion(C.carrier.Get(), 0, 0, 0, 0, C.real_bb.Get(), 0, nullptr);
      return true;
    }
    // The untagged wider surface is scaled to one pane while gameplay is temporarily flat.
    if (C.desktop_carrier_rtv) draw_flat(C.desktop_carrier_rtv.Get(), C.desktop_eye_srv.Get(), 2 * C.dw, C.dh);
    return false;
  }
  if (!C.carrier) return false;
  InternalScope internal;
  g_imm->CopySubresourceRegion(C.carrier.Get(), 0, 0, 0, 0, C.real_bb.Get(), 0, nullptr);
  g_imm->CopySubresourceRegion(C.carrier.Get(), 0, C.dw, 0, 0, C.real_bb.Get(), 0, nullptr);
  stereo_display::mirrored_stream(sc, C.real_bb.Get(), C.carrier.Get());
  return false;
}

bool finish_eye(IDXGISwapChain* sc, ID3D11Texture2D** output) {
  if (!g_installed || !stereo_active() || !output) return false;
  std::lock_guard lk(g_mu);
  if (sc != C.sc) return false;
  const auto& eye = g_eye_scene[current_eye()];
  const auto frame = g_frame.load();
  if (eye.upscaled != frame || (fitted_scene() && eye.fitted_copy != frame)) return false;
  if (!C.virt) {
    if (!C.real_bb) return false;
    C.real_bb.CopyTo(output);  // the game writes to the physical buffer at the native size
  } else {
    if (eye.output_frame != frame || !eye.output) return false;
    eye.output.CopyTo(output);
  }
  return true;
}

bool stereo_frame_placement_matches() {
  std::lock_guard lk(g_mu);
  const uint64_t frame = g_frame.load();
  const auto& left = g_eye_scene[0];
  const auto& right = g_eye_scene[1];
  if (left.upscaled != frame || right.upscaled != frame) return false;
  if (!fitted_scene()) return true;
  return left.fitted_copy == frame && right.fitted_copy == frame &&
         same_scene_rect(left.fitted_rect, right.fitted_rect, 0.01f);
}

bool stereo_extent(IDXGISwapChain* sc, StereoExtent* size) {
  std::lock_guard lk(g_mu);
  if (sc != C.sc || !size || !sr_route_requested() || !C.real_bb || config().compare ||
      sr_state() != 2 || !C.sw || !C.sh)
    return false;
  if (fitted_scene() && (!profile().scene_fit || !scene_fits(C.sw, C.sh) || !C.ow || !C.oh || C.ow > C.dw || C.oh > C.dh))
    return false;
  if (!fitted_scene() && (C.ow != C.dw || C.oh != C.dh)) return false;
  *size = {C.sw, C.sh, C.dw, C.dh, vert_zoom()};
  return true;
}

void note_successful_present() {
  auto expected = Startup::native;
  g_startup.compare_exchange_strong(expected, Startup::presented);
}

void suspend_hdr_evaluation(IDXGISwapChain* chain, uint64_t generation) {
  if (!g_hdr_eval.load()) return;
  std::lock_guard lock(g_mu);
  if (chain == C.sc && generation == g_hdr_generation.load()) g_hdr_eval = false;
}

bool stream_hdr_backend_ready(bool split) {
  return selected_adapter_vendor() == 0x10de && g_ngx_state.load() == 2 &&
         !g_hdr_feature_failed.load() && !g_hdr_mode_failed.load() &&
         (split || (g_game && g_game->native_aa_off && g_game->native_aa_off()));
}

bool stream_hdr_mode_pending(IDXGISwapChain* chain) {
  std::lock_guard lock(g_mu);
  return chain == C.sc && g_hdr_mode_request.waiting(g_frame.load());
}

bool stream_hdr_mode_echo(IDXGISwapChain* chain, unsigned w, unsigned h, unsigned hz) {
  {
    std::lock_guard lock(g_mu);
    if (chain != C.sc || !g_hdr_mode_request.accepts_echo(g_frame.load(), hz)) return false;
  }
  return g_game && g_game->hdr_game_mode_matches && g_game->hdr_game_mode_matches(w, h, hz);
}

void stream_hdr_mode_committed(IDXGISwapChain* chain) {
  std::lock_guard lock(g_mu);
  if (chain == C.sc) g_hdr_mode_request = {};
}

bool stream_hdr_quality_requested(IDXGISwapChain* chain) {
  const auto owner = g_hdr_stream_quality_owner.load();
  return owner && (!chain || owner == chain);
}

void hdr_hud_composited(ID3D11Texture2D* ui) {
  std::lock_guard lock(g_mu);
  if (!g_hdr_eval.load() || C.virt || !ui) return;
  if (ui != S.ui_game.Get()) learn_ui(ui);  // no twin: HDR scales or mirrors the HUD itself
  g_eye_scene[0].ui_phase = false;
}

void drop_hdr_history(IDXGISwapChain* chain, uint64_t generation) {
  if (!g_hdr_eval.load()) return;
  std::lock_guard lock(g_mu);
  if (chain == C.sc && generation == g_hdr_generation.load()) S.features[0].history.reset();
}

bool evaluate_hdr(IDXGISwapChain* chain, uint64_t generation, hdr::RenderLayout layout, ID3D11Texture2D* scene,
                  ID3D11Texture2D* output, HdrEvaluation& receipt, hdr::FgMotion* fg) {
  receipt = {};
  if (fg) fg->frame = 0;
  if (!g_hdr_eval.load() || !chain || !scene || !output || scene == output) return false;
  std::lock_guard lock(g_mu);
  if (!g_hdr_eval.load() || chain != C.sc || generation != g_hdr_generation.load() ||
      !(layout.split() || (g_hdr_native.load() && layout.render == layout.output)) ||
      hdr::Extent{C.sw, C.sh} != layout.render || hdr::Extent{C.ow, C.oh} != layout.output ||
      !g_game || !g_game->native_aa_off || !g_game->native_aa_off())
    return false;

  const auto valid_input = [](ID3D11Texture2D* texture, UINT w, UINT h, UINT flags) {
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    ComPtr<ID3D11Device> device;
    texture->GetDevice(&device);
    return device.Get() == g_dev && desc.Width == w && desc.Height == h &&
           desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT && desc.ArraySize == 1 && desc.MipLevels == 1 &&
           desc.SampleDesc.Count == 1 && !desc.SampleDesc.Quality && (desc.BindFlags & flags) == flags;
  };
  if (!valid_input(scene, C.sw, C.sh, D3D11_BIND_SHADER_RESOURCE) ||
      !valid_input(output, C.ow, C.oh, D3D11_BIND_UNORDERED_ACCESS)) {
    receipt.status = "FP16 resources rejected";
    return false;
  }

  const auto frame = g_frame.load();
  receipt.frame = frame;
  ComPtr<ID3D11Texture2D> depth;
  HdrCamera input;
  {
    std::lock_guard depth_lock(g_depth_mu);
    if (g_hdr_depth_frame != frame || g_hdr_camera.epoch != g_hdr_epoch.load() || !g_hdr_depth) {
      receipt.status = "missing current depth and camera";
      return false;
    }
    depth = g_hdr_depth;
    input = g_hdr_camera;
  }
  auto& feature = S.features[0];
  if (feature.history.attempted == frame) {
    receipt.status = "already attempted";
    return false;
  }
  if (g_ngx_state.load() != 2) {
    receipt.status = g_ngx_state.load() == kNgxUnavailable ? "NGX unavailable" : "NGX starting";
    return false;
  }
  std::unique_lock ngx_calls(fg12_ngx_bootstrap_gate(), std::try_to_lock);
  if (!ngx_calls || !make_resources() || !ensure_mv()) {
    receipt.status = "motion or backend unavailable";
    return false;
  }
  const auto depth_texture = srv_for(depth.Get(), S.depth_key, S.depth_srv, DXGI_FORMAT_R32_FLOAT);
  if (!depth_texture) {
    receipt.status = "depth view unavailable";
    return false;
  }
  if (!S.hdr_exposure) {
    constexpr float one = 1.0f;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R32_FLOAT;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA init{&one, sizeof(one), 0};
    if (FAILED(g_dev->CreateTexture2D(&desc, &init, &S.hdr_exposure))) {
      receipt.status = "unit exposure allocation failed";
      return false;
    }
  }

  auto& history = feature.history;
  bool reset = !feature_matches(feature, config().preset, true) || !history.consecutive(frame);
  if (!reset) {
    const auto* now = input.camera.r[L.eye];
    const auto* before = history.previous.r[L.eye];
    const float x = now[0] - before[0], y = now[1] - before[1], z = now[2] - before[2];
    reset = !(x * x + y * y + z * z <= 25.0f * 25.0f);
  }
  float projection[16]{};
  if (!cur_to_prev(input.camera, reset ? input.camera : history.previous, projection) ||
      !std::all_of(std::begin(projection), std::end(projection), [](float value) { return std::isfinite(value); })) {
    receipt.status = "camera motion rejected";
    return false;
  }
  int64_t applied = 0;
  receipt.reset = reset;
  receipt.jitter_x = input.jitter_x;
  receipt.jitter_y = input.jitter_y;
  const bool success = privately([&](ID3D11DeviceContext* ctx) {
    return dispatch_camera_motion(ctx, depth_texture, projection, input.jitter_x, input.jitter_y) &&
           evaluate(ctx, 0, scene, depth.Get(), input.jitter_x, input.jitter_y, reset, frame, &applied, output);
  });
  if (success) {
    InternalScope internal;
    if (fg && !reset && fg_camera(input.camera, history.previous, fg->camera) &&
        camera_from(fg->camera, false).ok &&
        snapshot_eye_texture(g_imm, fg->depth, depth.Get()) &&
        snapshot_eye_texture(g_imm, fg->vectors, S.mv.Get())) {
      fg->frame = frame;
      fg->jitter_x = input.jitter_x * config().jitter_x;
      fg->jitter_y = input.jitter_y * config().jitter_y;
    }
    history.accept(frame, applied, input.camera);
  }
  receipt.status = success ? "evaluated" : "motion dispatch or NGX evaluate failed";
  return success;
}

void before_present(IDXGISwapChain* sc, bool image_ready, bool wants_stereo) {
  if (!g_installed) return;
  const uint64_t frame = g_frame.load();
  // A small logical backbuffer alone does not change the engine's scene targets.
  // After startup, use the window-thread Settings::Apply path to make the game
  // adopt the same size even when the layout probe intentionally keeps NGX off.
  if (g_hdr_layout.load()) {
    std::lock_guard lock(g_mu);
    if (sc == C.sc && g_hdr_mode_request.expired(frame)) {
      g_hdr_mode_request = {};
      g_hdr_mode_failed = true;
      ACO_LOG("hdr: Quality settings request timed out waiting for the game buffer; returning to native HDR");
    }
  }
  hdr::RenderLayout stream_target;
  float hdr_scale = g_hdr_scale.load();
  const bool hdr_game_mode =
      frame >= 120 && g_hdr_layout.load() && hdr::layout_game_mode_ready(sc, &stream_target, nullptr, &hdr_scale);
  const bool warmup_stream_sr = stream_target.split();
  g_hdr_scale.store(hdr_scale);
  g_hdr_game_mode.store(hdr_game_mode);
  // DLAA on the HDR desktop: no mode change, NGX evaluates the native scene once the carrier is
  // ready (NGX started, the game's antialiasing off).
  const bool hdr_desktop = hdr::desktop_requested();
  uint64_t native_generation = 0;
  if (hdr_desktop && g_hdr_layout.load() && !g_hdr_eval.load() && frame >= 120 && frame % 30 == 0 &&
      hdr::native_evaluation(sc, &native_generation)) {
    bool armed = false;
    UINT native_w = 0, native_h = 0;
    {
      std::lock_guard lock(g_mu);
      if (sc == C.sc && native_generation == g_hdr_generation.load() && !g_hdr_eval.load() &&
          hdr::Extent{C.sw, C.sh} == hdr::Extent{C.ow, C.oh}) {
        {
          std::lock_guard map_lock(g_map_mu);
          g_hdr_recordings.clear();
        }
        g_hdr_epoch.fetch_add(1);
        g_hdr_native = true;
        g_hdr_eval = true;
        armed = true;
        native_w = C.ow;
        native_h = C.oh;
      }
    }
    if (armed) {
      ACO_LOG("hdr: DLAA armed at %ux%u: NGX evaluates the native HDR scene", native_w, native_h);
      start_ngx();
    }
  }
  const bool hdr_desktop_dlss = hdr_desktop && hdr::desktop_dlss(sc);
  g_hdr_stream_quality_owner = hdr_game_mode && warmup_stream_sr ? sc : nullptr;
  if (warmup_stream_sr && selected_adapter_vendor() == 0x10de &&
      !(g_dev->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED)) start_ngx(stream_target);
  const auto stream_mode = frame >= 120 && frame % 30 == 0 ? hdr::stream_game_mode_target(sc) : hdr::Extent{};
  {
    // The longest time between two Presents, for the stats line (NGX used to stall a frame for 15 s).
    static LARGE_INTEGER last{};
    LARGE_INTEGER now, f;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&f);
    if (last.QuadPart) {
      int64_t us = int64_t(1e6 * double(now.QuadPart - last.QuadPart) / double(f.QuadPart));
      int64_t prev = st.gap_us.load();
      while (us > prev && !st.gap_us.compare_exchange_weak(prev, us)) {
      }
    }
    last = now;
  }
  {
    std::lock_guard lk(g_mu);
    if (!image_ready && sc == C.sc && C.virt && g_eye_scene[current_eye()].presented != frame) present_blit();
    note(frame).present_tid = GetCurrentThreadId();
    if (sc == C.sc) {
      prepare_feature();
      probe_frame(frame);
    }
  }
  for (auto& eye : g_eye_scene) eye.ui_phase = false;
  bool flipped = false;
  {
    std::lock_guard lk(g_mu);
    const bool was_enabled = g_toggle.value;
    g_toggle.sync();
    flipped = g_toggle.poll();
    if (was_enabled != g_toggle.value) reset_temporal();
    // A new render scale: with the port's game hooks the game is asked to switch modes on its window
    // thread (apply_live_scale); without them it takes effect at the next start (docs/GASLIGHT.md,
    // "Live render scale").
    const float want = wanted_scale();
    const bool unavailable = sr_state() == kNgxUnavailable;
    if (g_startup == Startup::presented && frame >= 120) {
      g_logged_scale = 1.0f;
      g_startup = Startup::ordinary;
    }
    // Allow the game's startup mode to settle before requesting a terminal fallback resize.
    if (g_startup == Startup::ordinary && want != g_logged_scale && (!unavailable || frame >= 120)) {
      g_logged_scale = want;
      if (g_game && g_live_request) {
        if (g_live_hdr_stream) g_live_res = {};
        g_live_hdr_stream = false;
        g_live_pending = true;
        if (hdr_game_mode) {
          if (warmup_stream_sr && !g_hdr_eval.load()) g_hdr_mode_request.begin(frame);
          const auto target = warmup_stream_sr ? stream_target : hdr::kCanonicalSrLayout;
          ACO_LOG("hdr: requesting %ux%u game mode for %ux%u output through the native settings path",
                  target.render.width, target.render.height, target.output.width, target.output.height);
        } else if (warmup_stream_sr && (g_hdr_feature_failed.load() || g_hdr_mode_failed.load()))
          ACO_LOG("hdr: requesting the native game mode after stream SR became unavailable");
        else if (unavailable) ACO_LOG("sr: requesting native render scale after the upscaler became unavailable");
        else ACO_LOG("sr: render scale %.3f in the config: asking the game to switch modes (now %.3f)", want, cur_scale());
      } else if (unavailable) {
        ACO_LOG("sr: keeping spatial scaling because the game's live mode change is unavailable");
      } else {
        ACO_LOG("sr: render scale %.3f in the config: it takes effect at the next start (now %.3f)", want, cur_scale());
      }
    }
    // [display] resolution / refresh: a real mode, switched to the same way (once the game has picked
    // its own at startup). HDR on a desktop follows the monitor's mode instead.
    if (hdr_desktop && g_hdr_layout.load() && g_startup == Startup::ordinary && frame >= 120 &&
        (config().resolution != g_logged_res || config().refresh != g_logged_refresh)) {
      g_logged_res = config().resolution;
      g_logged_refresh = config().refresh;
      if (g_logged_res != "game" || g_logged_refresh != "game")
        ACO_LOG("sr: [display] resolution=%s refresh=%s ignored: HDR output keeps the monitor's mode",
                g_logged_res.c_str(), g_logged_refresh.c_str());
    }
    if (g_game && g_live_request && g_startup == Startup::ordinary && frame >= 120 &&
        (config().resolution != g_logged_res || config().refresh != g_logged_refresh)) {
      g_logged_res = config().resolution;
      g_logged_refresh = config().refresh;
      Size want_res{};
      unsigned want_hz = 0;
      const std::string& r = g_logged_res;
      if (r == "desktop") {
        std::lock_guard ml(g_modes_mu);
        want_res = g_desk;
      } else if (r != "game" && !r.empty()) {
        unsigned w = 0, h = 0;
        if (sscanf(r.c_str(), "%ux%u", &w, &h) == 2) want_res = {w, h};
      }
      if (g_logged_refresh == "max") want_hz = 100000;
      else if (g_logged_refresh != "game") want_hz = unsigned(atoi(g_logged_refresh.c_str()));
      if (want_res.w || want_hz) {
        g_live_res = want_res;
        g_live_refresh = want_hz;
        g_live_pending = true;
        g_live_hdr_stream = false;
        ACO_LOG("sr: [display] resolution=%s refresh=%s: asking the game for %ux%u (0: its own) at %s", r.c_str(),
                g_logged_refresh.c_str(), want_res.w, want_res.h, g_logged_refresh.c_str());
      }
    }
    const Size native_stream{stream_mode.width, stream_mode.height};
    if (g_game && g_live_request && sc == C.sc && !g_live_pending &&
        native_stream.w && native_stream != g_hdr_stream_mode) {
      g_hdr_stream_mode = g_live_res = native_stream;
      g_live_refresh = 0;
      g_live_pending = g_live_hdr_stream = true;
      ACO_LOG("hdr: requesting Unity native %ux%u scene mode through the game's settings path",
              native_stream.w, native_stream.h);
    }
    // A game that settles on another mode than the HDR split asked for leaves a scene that doesn't
    // match the split's buffer: neither DLSS nor the HDR scene runs. In Unity that happened because
    // the size wasn't in the mode list it read at startup (live, r130), which add_mode() in
    // anvil11.cpp now prevents (r134). This is the safety net: ask again, a few times.
    if (hdr_desktop_dlss && hdr_game_mode && sc == C.sc && g_game && g_game->mode_lost && g_live_request &&
        !g_live_pending && frame % 30 == 0) {
      static unsigned lost = 0, asked = 0;
      UINT w = C.dw, h = C.dh;
      shown_size(w, h, &w, &h);
      if (!g_game->mode_lost(w, h)) {
        lost = asked = 0;
      } else if (++lost >= 2 && asked < 5) {
        lost = 0;
        ++asked;
        g_live_res = {};
        g_live_refresh = 0;
        g_live_hdr_stream = false;
        g_live_pending = true;
        ACO_LOG("hdr: the game left the %ux%u mode the HDR split needs: asking for it again (%u of 5)", w, h, asked);
      }
    }
    if (g_live_pending && frame >= g_live_retry) {
      g_live_retry = frame + 30;
      g_live_request();
    }
    g_routing = C.virt || sr_route_requested();
    g_motion_flags_on = config().dump_motion_flags;
    S.motion = {};
    S.motion_frame = ~0ull;
    // Jitter only while DLSS runs: the first DLSS frames after a switch, a resize or a menu are
    // unjittered, and a frame that falls back to the spatial scale stops it within a few frames.
    const bool ready = stereo_active() ?
        g_eye_scene[0].upscaled == frame && g_eye_scene[1].upscaled == frame :
        S.features[0].history.recent(frame);
    // HDR evaluates DLSS from the composed frame (evaluate_hdr), with the same jitter.
    const bool hdr_jitter = g_hdr_eval.load() && !stereo_active();
    g_jitter_on = (sr_route_requested() || hdr_jitter) && config().jitter && ready && !fg12_bootstrapping();
    for (auto& eye : g_eye_scene) eye.ui_phase = false;
  }
  if (flipped)
    ACO_LOG("sr: %s toggled the upscaler (%s) %s", config().toggle_key.c_str(), backend_name(backend()),
            g_toggle.value ? "on" : "off");
  if (g_game) {
    // HDR on a desktop runs DLSS (or DLAA) on the game's unantialiased scene, as SDR DLSS does.
    const bool disable_native_aa = config().game_aa_off &&
        ((!g_hdr_layout.load() && (wants_stereo || sr_route_requested() || fg::capture_enabled())) || hdr_desktop_dlss);
    g_game->present(frame, disable_native_aa);
  }
  // Deferred lists: learn how many frames after their recording they run (docs/GASLIGHT.md).
  if (frame % 120 == 119) {
    int64_t h[5];
    for (int i = 0; i < 5; ++i) h[i] = st.delta_hist[i].exchange(0);
    int64_t total = h[0] + h[1] + h[2] + h[3] + h[4];
    int best = 2;
    for (int i = 0; i < 5; ++i)
      if (h[i] > h[best]) best = i;
    if (total > 0 && best != 2 && h[best] * 2 > total) {
      int lag = std::clamp(g_lag.load() - (best - 2), 0, 3);
      ACO_LOG("sr: deferred camera uploads were %+d frames off in %lld of %lld lists: recording lag %d -> %d", best - 2,
              (long long)h[best], (long long)total, g_lag.load(), lag);
      g_lag = lag;
    }
  }
  if (frame % 600 == 599) {
    ACO_LOG("sr: frames %llu: backend %s, GPU %.3f ms (motion + upscale, render %ux%u -> %ux%u); "
            "composites %llu (left to the game %llu), upscaled ok %llu fail %llu, spatial %llu, copies %llu, "
            "present blits %llu, UI redirects %llu, unjitter %llu; camera uploads imm %llu (jittered %llu) deferred %llu "
            "(%llu), other %llu; lists on frame %llu, off %llu; lag %d; last %lld us; longest frame %.1f ms",
            (unsigned long long)(frame + 1), backend_name(backend()), g_gpu_us.load() / 1000.0, C.sw, C.sh, C.ow, C.oh,
            (unsigned long long)st.composites.load(),
            (unsigned long long)st.kept.load(),
            (unsigned long long)st.dlss_ok.load(), (unsigned long long)st.dlss_fail.load(),
            (unsigned long long)st.spatial.load(), (unsigned long long)st.copies.load(),
            (unsigned long long)st.present_blits.load(), (unsigned long long)st.ui_redirects.load(),
            (unsigned long long)st.ui_unjitter.load(), (unsigned long long)st.cam_imm.load(),
            (unsigned long long)st.jit_imm.load(), (unsigned long long)st.cam_def.load(),
            (unsigned long long)st.jit_def.load(), (unsigned long long)st.cam_other.load(),
            (unsigned long long)st.lists_match.load(), (unsigned long long)st.lists_mismatch.load(), g_lag.load(),
            (long long)g_last_eval_us.load(), double(st.gap_us.exchange(0)) / 1000.0);
    if (const float zoom = vert_zoom(); zoom != 1.0f)
      ACO_LOG("sr: Vert+ k %.4f: culling frustums widened %llu (other cameras %llu), occlusion cameras widened %llu "
              "(other cameras %llu)",
              zoom, (unsigned long long)st.cull_planes.load(), (unsigned long long)st.cull_planes_other.load(),
              (unsigned long long)st.cull_hzb.load(), (unsigned long long)st.cull_hzb_other.load());
  }
  g_frame.fetch_add(1);
}

bool prepare_fg_scene(unsigned index, uint64_t frame, FgInputs& in) {
  if (!C.real_bb) return false;
  D3D11_TEXTURE2D_DESC output{};
  C.real_bb->GetDesc(&output);
  if (output.Width != C.dw || output.Height != C.dh ||
      (output.Format != DXGI_FORMAT_R8G8B8A8_UNORM && output.Format != DXGI_FORMAT_B8G8R8A8_UNORM))
    return false;
  SceneRect viewport{0, 0, float(C.dw), float(C.dh)};
  FgSceneRegion region{0, 0, C.dw, C.dh};
  if (fitted_scene()) {
    const auto& scene = g_eye_scene[index];
    if (scene.fitted_copy != frame) return false;
    viewport = scene.fitted_rect;
    const auto fitted = raster_scene_region(viewport.x, viewport.y, viewport.width, viewport.height, C.dw, C.dh);
    if (!fitted) return false;
    in.scene_region = region = *fitted;
  }
  if (!in.hudless) return true;

  D3D11_TEXTURE2D_DESC source{};
  in.hudless->GetDesc(&source);
  const SceneRect local{viewport.x - float(region.x), viewport.y - float(region.y), viewport.width, viewport.height};
  if (source.Width == region.width && source.Height == region.height && source.Format == output.Format &&
      same_scene_rect(local, {0, 0, float(source.Width), float(source.Height)}, 0.01f))
    return true;

  auto& view = S.fg_eye[index];
  D3D11_TEXTURE2D_DESC current{};
  if (view.placed_hudless) view.placed_hudless->GetDesc(&current);
  if (current.Width != region.width || current.Height != region.height || current.Format != output.Format ||
      !view.placed_hudless_rtv) {
    D3D11_TEXTURE2D_DESC placed{};
    placed.Width = region.width;
    placed.Height = region.height;
    placed.MipLevels = placed.ArraySize = placed.SampleDesc.Count = 1;
    placed.Format = output.Format;
    placed.Usage = D3D11_USAGE_DEFAULT;
    placed.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(g_dev->CreateTexture2D(&placed, nullptr, view.placed_hudless.ReleaseAndGetAddressOf())) ||
        FAILED(g_dev->CreateRenderTargetView(view.placed_hudless.Get(), nullptr,
                                            view.placed_hudless_rtv.ReleaseAndGetAddressOf())))
      return false;
  }
  auto* src = srv_for(in.hudless, view.raw_hudless_key, view.raw_hudless_srv, source.Format);
  // Typed views preserve logical RGBA when the eye stores its channels in BGRA order.
  if (!src || !draw_to_rect(view.placed_hudless_rtv.Get(), src, local, false)) return false;
  in.hudless = view.placed_hudless.Get();
  return true;
}

bool fg_inputs(IDXGISwapChain* sc, FgInputs* out) {
  std::lock_guard lk(g_mu);
  const uint64_t frame = g_frame.load() - 1;  // before_present just advanced the frame
  // The mirrored transport has two copies of the real frame and no independent eye inputs.
  if (eye_sources_active() || (C.carrier && !C.desktop_single_pane) || sc != C.sc || frame == kNoFrame ||
      S.fg_frame != frame || S.fg_copy != frame || !S.mv || !S.fg_depth)
    return false;
  FgInputs input{};
  input.mv = S.mv.Get();
  input.depth = S.fg_depth.Get();
  input.hudless = S.fg_snapshot ? S.fg_hudless.Get() : nullptr;
  input.render_w = C.sw;
  input.render_h = C.sh;
  input.jitter_x = S.fg_jx;
  input.jitter_y = S.fg_jy;
  input.frame = frame;
  input.cam = S.fg_camera;
  if (!prepare_fg_scene(0, frame, input)) return false;
  input.mv->AddRef();
  input.depth->AddRef();
  if (input.hudless) input.hudless->AddRef();
  *out = input;
  return true;
}

bool fg_stereo_inputs(IDXGISwapChain* sc, FgInputs (&out)[2]) {
  std::lock_guard lk(g_mu);
  const uint64_t frame = g_frame.load() - 1;
  if (!eye_sources_active() || sc != C.sc || frame == kNoFrame || S.fg_eye[0].frame != frame ||
      S.fg_eye[1].frame != frame)
    return false;
  if (native_fg_stereo() && (S.fg_native[0].history.evaluated != frame || S.fg_native[1].history.evaluated != frame))
    return false;
  FgInputs pair[2]{};
  for (unsigned eye = 0; eye < 2; ++eye) {
    const FgEyeSnapshot& view = S.fg_eye[eye];
    auto& in = pair[eye];
    in.mv = view.motion.Get();
    in.depth = view.depth.Get();
    in.hudless = view.has_hudless ? view.hudless.Get() : nullptr;
    in.render_w = view.width;
    in.render_h = view.height;
    in.jitter_x = view.jitter_x;
    in.jitter_y = view.jitter_y;
    in.frame = frame;
    in.cam = view.camera;
    if (!prepare_fg_scene(eye, frame, in)) return false;
  }
  if (pair[0].scene_region != pair[1].scene_region) return false;
  for (unsigned eye = 0; eye < 2; ++eye) {
    const auto& in = pair[eye];
    in.mv->AddRef();
    in.depth->AddRef();
    if (in.hudless) in.hudless->AddRef();
    out[eye] = in;
  }
  static bool logged_native_pair = false;
  if (native_fg_stereo() && !logged_native_pair) {
    ACO_LOG("fg: captured native %ux%u motion, depth and color in both eyes with Super Resolution off",
            out[0].render_w, out[0].render_h);
    logged_native_pair = true;
  }
  return true;
}

bool fg_stereo_overlays(IDXGISwapChain* sc, uint64_t frame, const FgSceneRegion& region,
                        ID3D11Texture2D** left, ID3D11Texture2D** right) {
  std::lock_guard lk(g_mu);
  if (sc != C.sc || !S.ok) return false;
  const auto active = region.resolved(C.dw, C.dh);
  if (!active.fits(C.dw, C.dh)) return false;
  const SceneRect placement{float(active.x), float(active.y), float(active.width), float(active.height)};
  for (const auto& scene : g_eye_scene) {
    const auto& hud = scene.fg_hud;
    if (hud.frame != frame || !hud.valid || !hud.layer) return false;
    if (region != FgSceneRegion{} &&
        (scene.fitted_copy != frame || !same_scene_rect(scene.fitted_rect, placement, 0.01f)))
      return false;
    D3D11_TEXTURE2D_DESC desc{};
    hud.layer->GetDesc(&desc);
    if (desc.Width != active.width || desc.Height != active.height) return false;
  }
  const auto& l = g_eye_scene[0].fg_hud.layer;
  const auto& r = g_eye_scene[1].fg_hud.layer;
  if (l == r) return false;
  l.CopyTo(left);
  r.CopyTo(right);
  return true;
}

bool draw_fg_stereo_overlay(unsigned eye, ID3D11Texture2D* generated, ID3D11Texture2D* overlay,
                            ID3D11Texture2D** composite) {
  std::lock_guard lk(g_mu);
  if (eye >= g_eye_scene.size() || !generated || !overlay) return false;
  auto& saved = g_eye_scene[eye].fg_hud;
  if (!saved.valid || saved.layer.Get() != overlay || !saved.blend || !saved.shader) return false;
  D3D11_TEXTURE2D_DESC from{}, ui{};
  generated->GetDesc(&from);
  overlay->GetDesc(&ui);
  if (ui.Width != from.Width || ui.Height != from.Height || ui.Format != DXGI_FORMAT_R8G8B8A8_UNORM ||
      ui.SampleDesc.Count != 2 || from.SampleDesc.Count != 1 || from.ArraySize != 1 || from.MipLevels != 1 ||
      (from.Format != DXGI_FORMAT_R8G8B8A8_UNORM && from.Format != DXGI_FORMAT_B8G8R8A8_UNORM))
    return false;
  if (!saved.srv && FAILED(g_dev->CreateShaderResourceView(overlay, nullptr, saved.srv.ReleaseAndGetAddressOf())))
    return false;
  D3D11_TEXTURE2D_DESC old{};
  if (saved.composited) saved.composited->GetDesc(&old);
  if (!saved.composited || !saved.rtv || old.Width != from.Width || old.Height != from.Height || old.Format != from.Format) {
    from.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    from.Usage = D3D11_USAGE_DEFAULT;
    from.MiscFlags = from.CPUAccessFlags = 0;
    saved.rtv.Reset();
    if (FAILED(g_dev->CreateTexture2D(&from, nullptr, saved.composited.ReleaseAndGetAddressOf())) ||
        FAILED(g_dev->CreateRenderTargetView(saved.composited.Get(), nullptr, saved.rtv.ReleaseAndGetAddressOf())))
      return false;
  }
  InternalScope internal;
  g_imm->CopyResource(saved.composited.Get(), generated);
  if (!draw_to_rect(saved.rtv.Get(), saved.srv.Get(), {0, 0, float(from.Width), float(from.Height)}, false,
                    saved.blend.Get(), saved.blend_factor, saved.shader.Get()))
    return false;
  *composite = saved.composited.Get();
  (*composite)->AddRef();
  return true;
}

void pixel_shader_created(ID3D11PixelShader* ps, uint64_t hash) {
  const Profile& prof = profile();
  for (size_t i = 0; i < prof.npasses; ++i) {
    const PassHash& rh = prof.passes[i];
    if (rh.hash != hash) continue;
    if (role_of(ps) != rh.role && SUCCEEDED(ps->SetPrivateData(kPassRoleTag, sizeof(rh.role), &rh.role)))
      ACO_LOG("sr: pixel shader %016llx (%s) created", (unsigned long long)hash, rh.name);
    return;
  }
}

// Lab A/B (`quiver lab call <instance> sr cull fix|off|none`): 0 widens the culling buffers with the
// camera, 1 leaves them native (the bug Vert+ had before), 2 turns the main camera's frustum and
// occlusion culling off (a reference with nothing culled on the GPU). Outside the lab: 0.
std::atomic<int> g_cull_mode{0};

// A culling buffer's size while Vert+ widens the camera (anvil11_vert_cull.h).
bool cull_bytes(UINT bytes) {
  return (bytes == vert_cull::kFrustumBytes || bytes == vert_cull::kHzbBytes) && profile().cull_shaders &&
         g_cull_mode.load(std::memory_order_relaxed) != 1 && vert_zoom() != 1.0f;
}

void after_map(ID3D11DeviceContext* ctx, ID3D11Resource* r, D3D11_MAP type, const D3D11_MAPPED_SUBRESOURCE* m) {
  if (!g_installed || t_internal || !m || !m->pData) return;
  if (!g_hdr_eval.load() && !g_routing.load(std::memory_order_relaxed) && !fg::capture_enabled() &&
      g_vert_min.load(std::memory_order_relaxed) <= 0)
    return;
  if (type != D3D11_MAP_WRITE_DISCARD && type != D3D11_MAP_WRITE) {
    if (type != D3D11_MAP_READ) invalidate_hdr_camera(ctx, r);
    return;
  }
  D3D11_RESOURCE_DIMENSION dim;
  r->GetType(&dim);
  if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) return;
  D3D11_BUFFER_DESC d;
  static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
  if ((d.ByteWidth != kCamBytes && !cull_bytes(d.ByteWidth)) || !(d.BindFlags & D3D11_BIND_CONSTANT_BUFFER)) return;
  std::lock_guard lk(g_map_mu);
  g_maps.push_back({ctx, r, m->pData, g_hdr_eval.load() ? g_hdr_epoch.load() : 0, d.ByteWidth});
  g_nmaps.fetch_add(1);
}

void compute_shader_created(uint64_t hash) {
  const Profile& prof = profile();
  for (size_t i = 0; i < prof.ncull_shaders; ++i)
    if (prof.cull_shaders[i] == hash) {
      if (!g_cull_known.exchange(true))
        ACO_LOG("sr: culling shader %016llx created: Vert+ widens the game's frustum planes and occlusion camera "
                "with its camera", (unsigned long long)hash);
      return;
    }
}

namespace {
// Vert+ on the game's culling buffers (anvil11_vert_cull.h): the main camera's frustum planes and
// occlusion camera get the zoom b2 gets; other cameras' are left alone. True when data changed.
bool cull_upload(void* data, UINT bytes) {
  const float zoom = vert_zoom();
  const uint64_t widened = g_vert_frame.load(std::memory_order_relaxed), frame = g_frame.load(std::memory_order_relaxed);
  if (zoom == 1.0f || widened == ~0ull || frame > widened + 2) return false;
  const double aspect = g_vert_aspect.load(std::memory_order_relaxed);
  if (bytes == vert_cull::kFrustumBytes) {
    vert_cull::Frustum f;
    memcpy(&f, data, sizeof f);
    if (vert_cull::widen_frustum(f, aspect, zoom) != vert_cull::Result::widened) {
      st.cull_planes_other++;
      return false;
    }
    if (g_cull_mode.load(std::memory_order_relaxed) == 2) {
      f.count = 0;
      f.flags &= ~vert_cull::kFlagOcclusion;
    }
    memcpy(data, &f, sizeof f);
    st.cull_planes++;
    return true;
  }
  if (bytes == vert_cull::kHzbBytes) {
    vert_cull::Hzb v;
    memcpy(&v, data, sizeof v);
    if (vert_cull::widen_hzb(v, aspect, zoom) != vert_cull::Result::widened) {
      st.cull_hzb_other++;
      return false;
    }
    memcpy(data, &v, sizeof v);
    st.cull_hzb++;
    return true;
  }
  return false;
}

// A positive zoom certifies an unjittered main camera for the stereo recorder. A list
// produced while mono SR was applying jitter can finish just as stereo is armed.
float camera_upload(ID3D11DeviceContext* ctx, ID3D11Resource* r, void* data, uint64_t hdr_generation) {
  Cam c{};
  memcpy(&c, data, kCamBytes);
  const bool imm = ctx == g_imm;
  const float zoom = vert_zoom();
  // HDR SR records the camera its depth was drawn with: the main camera after Vert+ (below), so
  // DLSS's motion matches a widened scene (Lumière on a display narrower than 16:9).
  float jx = 0, jy = 0;
  const auto record_hdr = [&](const Cam& camera, bool main) {
    if (!hdr_generation || hdr_generation != g_hdr_epoch.load() || !g_hdr_eval.load()) return;
    std::lock_guard lock(g_map_mu);
    auto entry = g_hdr_recordings.find(ctx);
    if (entry == g_hdr_recordings.end() && g_hdr_recordings.size() >= 64) return;
    auto& recording = g_hdr_recordings[ctx];
    auto upload = std::find_if(recording.uploads.begin(), recording.uploads.end(),
                               [=](const auto& entry) { return entry.buffer.Get() == r; });
    if (upload == recording.uploads.end())
      upload = recording.uploads.begin() + recording.next_upload++ % recording.uploads.size();
    upload->buffer = static_cast<ID3D11Buffer*>(r);
    const auto* inv_size = camera.r[L.inv_size];
    const bool valid = main && std::isfinite(inv_size[0]) && std::isfinite(inv_size[1]);
    upload->camera = {camera, valid ? hdr_generation : 0, g_frame.load(), jx, jy};
  };
  if (!main_view(c) || (zoom != 1.0f && stereo_camera::flat_hud_camera(c.r, kCamBytes))) {
    record_hdr(c, false);
    st.cam_other++;
    if (imm) {
      std::lock_guard lk(g_cam_mu);
      if (r == g_imm_b2) g_imm_jittered = false;
    }
    return 0.0f;
  }
  (imm ? st.cam_imm : st.cam_def)++;
  const uint64_t frame = g_frame.load();
  const bool jitter = !stereo_active() && g_jitter_on.load() && !fg12_bootstrapping() &&
                      !(imm && g_eye_scene[0].ui_phase.load());
  // Vert+ first: the camera DLSS and the UI pass see is the widened one (set_vert_plus).
  if (zoom != 1.0f) {
    g_vert_aspect.store(c.r[L.proj + 1][1] / c.r[L.proj][0], std::memory_order_relaxed);
    g_vert_frame.store(frame, std::memory_order_relaxed);
    stereo_camera::scale_clip(c.r, L, zoom);
  }
  const uint64_t index = imm ? frame : frame + uint64_t(g_lag.load());
  if (jitter) jitter_px(index, &jx, &jy);
  record_hdr(c, true);
  if (imm) {
    std::lock_guard lk(g_cam_mu);
    g_cur = c;
    g_cur_frame = frame;
    g_imm_b2 = static_cast<ID3D11Buffer*>(r);
    g_imm_orig = c;
    g_imm_jittered = jitter;
  }
  if (!jitter) {
    if (zoom != 1.0f) memcpy(data, &c, kCamBytes);
    return zoom;
  }
  apply_jitter(c, 2.0f * jx / float(g_rw.load()), -2.0f * jy / float(g_rh.load()));
  memcpy(data, &c, kCamBytes);
  if (imm) {
    st.jit_imm++;
  } else {
    st.jit_def++;
    std::lock_guard lk(g_map_mu);
    g_ctx_index[ctx] = index;
  }
  return 0.0f;
}
}  // namespace

float before_unmap(ID3D11DeviceContext* ctx, ID3D11Resource* r) {
  if (!g_installed || t_internal || g_nmaps.load(std::memory_order_relaxed) == 0) return 0.0f;
  void* p = nullptr;
  uint64_t hdr_generation = 0;
  UINT bytes = 0;
  {
    std::lock_guard lk(g_map_mu);
    for (size_t i = 0; i < g_maps.size(); ++i)
      if (g_maps[i].ctx == ctx && g_maps[i].r == r) {
        p = g_maps[i].p;
        hdr_generation = g_maps[i].hdr_generation;
        bytes = g_maps[i].bytes;
        g_maps[i] = g_maps.back();
        g_maps.pop_back();
        g_nmaps.fetch_sub(1);
        break;
      }
  }
  if (!p) return 0.0f;
  if (bytes != kCamBytes) {
    cull_upload(p, bytes);
    return 0.0f;
  }
  return camera_upload(ctx, r, p, hdr_generation);
}

void invalidate_hdr_camera(ID3D11DeviceContext* ctx, ID3D11Resource* destination) {
  if (!g_hdr_eval.load() || !destination || t_internal) return;
  std::lock_guard lock(g_map_mu);
  auto recording = g_hdr_recordings.find(ctx);
  if (recording != g_hdr_recordings.end())
    for (auto& upload : recording->second.uploads)
      if (upload.buffer.Get() == destination) upload = {};
}

bool observing_hdr_camera() { return g_hdr_eval.load(); }

const void* filter_update(ID3D11DeviceContext* ctx, ID3D11Resource* r, const D3D11_BOX* box, const void* data,
                          void* scratch, size_t scratch_size, float& zoom) {
  if (!g_installed || t_internal || !data || scratch_size < kCamBytes) return data;
  if (box) {
    invalidate_hdr_camera(ctx, r);
    return data;
  }
  D3D11_RESOURCE_DIMENSION dim;
  r->GetType(&dim);
  if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) return data;
  D3D11_BUFFER_DESC d;
  static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
  if (!(d.BindFlags & D3D11_BIND_CONSTANT_BUFFER)) return data;
  if (d.ByteWidth != kCamBytes) {
    if (!cull_bytes(d.ByteWidth) || d.ByteWidth > scratch_size) return data;
    memcpy(scratch, data, d.ByteWidth);
    return cull_upload(scratch, d.ByteWidth) ? scratch : data;
  }
  st.updates++;
  memcpy(scratch, data, kCamBytes);
  zoom = camera_upload(ctx, r, scratch, g_hdr_eval.load() ? g_hdr_epoch.load() : 0);
  return scratch;
}

bool game_buffer_size(unsigned* width, unsigned* height) {
  const uint64_t size = g_buffer_size.load();
  if (!size || g_hdr_layout.load()) return false;
  *width = unsigned(size >> 32);
  *height = unsigned(size);
  return true;
}

// Unity's last pass (composite or copy) into the middle third of the game's back buffer: the whole
// buffer for this draw, or the 16:9 rectangle in it for a video of another shape. HDR has its own
// (anvil11_hdr_runtime.cpp, correct_unity_final_copy), which runs first. Returns the game's viewport.
std::optional<D3D11_VIEWPORT> widen_third(ID3D11DeviceContext* c) {
  D3D11_VIEWPORT game{};
  UINT count = 0;
  c->RSGetViewports(&count, nullptr);
  if (count != 1) return {};
  c->RSGetViewports(&count, &game);
  ComPtr<ID3D11RenderTargetView> rt;
  c->OMGetRenderTargets(1, &rt, nullptr);
  const auto target = texture(rt.Get());
  std::lock_guard lk(g_mu);
  if (!target || (target.Get() != C.virt_tex.Get() && target.Get() != C.real_bb.Get())) return {};
  D3D11_TEXTURE2D_DESC desc{};
  target->GetDesc(&desc);
  if (!centred_third({game.TopLeftX, game.TopLeftY, game.Width, game.Height}, {desc.Width, desc.Height})) return {};
  D3D11_VIEWPORT whole{0, 0, float(desc.Width), float(desc.Height), game.MinDepth, game.MaxDepth};
  ComPtr<ID3D11ShaderResourceView> input;
  c->PSGetShaderResources(0, 1, &input);
  if (const auto source = texture(input.Get())) {
    D3D11_TEXTURE2D_DESC src{};
    source->GetDesc(&src);
    // Only a 1920x1080 video in a buffer of another shape needs bars; the scene has the buffer's shape.
    if (src.Width == 1920 && src.Height == 1080 && !aspect_near(desc.Width, desc.Height, 16.0 / 9)) {
      const auto fit = fit_movie(desc.Width, desc.Height, src.Width, src.Height);
      whole.TopLeftX = fit.x;
      whole.TopLeftY = fit.y;
      whole.Width = fit.width;
      whole.Height = fit.height;
    }
  }
  set_vp(c, 1, &whole);
  static std::atomic<int> logs{0};
  if (logs.fetch_add(1) < 2)
    ACO_LOG("sr: Unity's last pass drew into the middle third of its %ux%u back buffer: %.0fx%.0f@%.0f,%.0f instead",
            desc.Width, desc.Height, whole.Width, whole.Height, whole.TopLeftX, whole.TopLeftY);
  return game;
}

bool draw(ID3D11DeviceContext* ctx, UINT n, UINT start) {
  const bool native_replay = native_fg_stereo() && t_eye == 1 && aco::g_rec_replaying;
  if (!g_installed || (t_internal && !native_replay)) return false;
  const bool routing = g_routing.load(std::memory_order_relaxed);
  const bool observe_hdr = g_hdr_eval.load();
  const bool observe_fg = !g_hdr_layout.load() && fg::capture_enabled() && !fg12_bootstrapping();
  const bool movie_quad = !native_replay && profile().movie_vs && ctx == g_imm && n == 4 && !start;
  const bool last_pass = !native_replay && profile().scene_fit && ctx == g_imm && n <= 6 && !start &&
                         !g_hdr_layout.load();
  if (!routing && !observe_fg && !movie_quad && !observe_hdr && !last_pass) return false;
  ID3D11PixelShader* ps = nullptr;
  ctx->PSGetShader(&ps, nullptr, nullptr);
  Role role = role_of(ps);
  if (ps) ps->Release();
  if (role == kLinearDepth && observe_hdr) {
    observe_hdr_depth(ctx, n, start);
    return false;
  }
  if (role == kMovie) return movie_quad && draw_movie(ctx, n, start);
  if (last_pass && (role == kComposite || role == kCopy)) {
    if (const auto game = widen_third(ctx)) {
      const bool ours = routing || observe_fg;
      if (!ours || !(role == kComposite ? composite(ctx, n, start) : final_copy(ctx, n, start)))
        draw_orig(ctx, n, start);
      set_vp(ctx, 1, &*game);
      return true;
    }
  }
  if (!routing && !observe_fg) return false;
  switch (role) {
    case kLinearDepth: {
      ID3D11RenderTargetView* rts[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
      const int slot = std::clamp(profile().depth_rt, 0, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT - 1);
      ctx->OMGetRenderTargets(UINT(slot + 1), rts, nullptr);
      ComPtr<ID3D11Texture2D> t = texture(rts[slot]);
      for (auto* v : rts)
        if (v) v->Release();
      if (t) {
        D3D11_TEXTURE2D_DESC d;
        t->GetDesc(&d);
        if (d.Format == DXGI_FORMAT_R32_FLOAT && d.Width == g_rw.load() && d.Height == g_rh.load()) {
          if (eye_sources_active()) {
            if (d.SampleDesc.Count != 1) return false;
#ifdef ANVIL11_STEREO_REPLAY
            const bool qualified_camera = n == 6 && start == 0 && stereo::observe_depth_camera(ctx);
            if (!qualified_camera && ctx == g_imm) {
              std::lock_guard lk(g_cam_mu);
              g_eye_input[current_eye()] = {};
            }
#endif
            if (ctx == g_imm) {
              std::lock_guard lk(g_depth_mu);
              auto& eye = g_eye_scene[current_eye()];
              eye.depth = t;
              eye.depth_frame = g_frame.load();
              eye.depth_list = nullptr;
            } else {
              std::lock_guard lk(g_map_mu);
              auto& list = g_scene_lists[ctx];
              list.ambiguous_depth |= list.depth && list.depth != t;
              list.depth = t;
            }
          } else {
            const bool capture = fg::capture_enabled() && d.SampleDesc.Count == 1;
            if (capture && ctx != g_imm) {
              std::lock_guard lk(g_map_mu);
              g_fg_depth_lists[ctx] = t;
            }
            std::lock_guard lk(g_depth_mu);
            if (capture && ctx == g_imm) note_fg_depth(t.Get());
            if (g_depth != t) {
              g_depth = t;
              ACO_LOG("sr: depth copy %ux%u R32F (linear-depth pass, RT%d)", d.Width, d.Height, slot);
            }
          }
        }
      }
      return false;
    }
    case kTonemap:
    case kGrade:
      if (ctx == g_imm) {
        g_eye_scene[current_eye()].graded = g_frame.load();
      } else if (eye_sources_active()) {
        std::lock_guard lk(g_map_mu);
        g_scene_lists[ctx].graded = true;
      }
      return false;
    case kMotionBase:
    case kMotionFlagZ:
    case kMotionFlagW:
      note_motion_draw(ctx, role, n, start);
      return false;
    case kComposite:
      return ctx == g_imm && composite(ctx, n, start);
    case kCopy:
      return ctx == g_imm && final_copy(ctx, n, start);
    default:
      return false;
  }
}

ID3D11RenderTargetView* clear_rtv(ID3D11DeviceContext* ctx, ID3D11RenderTargetView* v) {
  if (!g_installed || t_internal || ctx != g_imm || !v || !S.ui_game) return v;
  std::lock_guard lk(g_mu);
  if (texture(v) != S.ui_game) return v;
  if (g_jitter_on.load()) begin_ui_phase(ctx);
  if (!redirect_ui()) return v;
  ID3D11RenderTargetView* t = twin(v, S.ui_twin.Get());
  return t ? t : v;
}

ID3D11DepthStencilView* clear_dsv(ID3D11DeviceContext* ctx, ID3D11DepthStencilView* v) {
  if (!g_installed || t_internal || ctx != g_imm || !v || !S.ui_game || !redirect_ui()) return v;
  std::lock_guard lk(g_mu);
  auto tex = texture(v);
  if (!tex || (tex != S.ui_depth_game && S.ui_depth_game)) return v;
  if (!S.ui_depth_game) {
    // Cleared before the UI pass binds it: only a target shaped like the UI's is taken.
    D3D11_TEXTURE2D_DESC d, u;
    tex->GetDesc(&d);
    S.ui_game->GetDesc(&u);
    if (d.Width != u.Width || d.Height != u.Height || d.SampleDesc.Count != u.SampleDesc.Count) return v;
  }
  ID3D11DepthStencilView* t = twin_depth(v);
  return t ? t : v;
}

void finished_list(ID3D11DeviceContext* ctx, ID3D11CommandList* cl) {
  if (!g_installed) return;
  std::lock_guard lk(g_map_mu);
  if (auto hdr = g_hdr_recordings.find(ctx); hdr != g_hdr_recordings.end()) {
    const auto& recording = hdr->second;
    if (cl && recording.observed_depth &&
        SUCCEEDED(cl->SetPrivateData(kHdrCameraTag, sizeof(recording.bound), &recording.bound))) {
      cl->SetPrivateDataInterface(kHdrDepthTag, recording.depth.Get());
      cl->SetPrivateDataInterface(kHdrDepthSourceTag, recording.source.Get());
    }
    g_hdr_recordings.erase(hdr);
  }
  auto depth = g_fg_depth_lists.find(ctx);
  if (depth != g_fg_depth_lists.end()) {
    if (cl && !eye_sources_active() && fg::capture_enabled()) cl->SetPrivateDataInterface(kFgDepthTag, depth->second.Get());
    g_fg_depth_lists.erase(depth);
  }
  if (auto scene = g_scene_lists.find(ctx); scene != g_scene_lists.end()) {
    if (cl && eye_sources_active()) {
      if (scene->second.depth && !scene->second.ambiguous_depth)
        cl->SetPrivateDataInterface(kStereoDepthTag, scene->second.depth.Get());
      if (scene->second.graded) {
        const UINT present = 1;
        cl->SetPrivateData(kStereoGradeTag, sizeof(present), &present);
      }
    }
    g_scene_lists.erase(scene);
  }
  auto motion = g_motion_lists.find(ctx);
  if (motion != g_motion_lists.end()) {
    if (cl && g_motion_flags_on.load(std::memory_order_relaxed) && motion->second.next == kMotionFlagW + 1 &&
        SUCCEEDED(cl->SetPrivateDataInterface(kMotionFlagsTag, motion->second.inputs.flags.Get())) &&
        FAILED(cl->SetPrivateDataInterface(kMotionDepthTag, motion->second.inputs.depth.Get())))
      cl->SetPrivateDataInterface(kMotionFlagsTag, nullptr);
    g_motion_lists.erase(motion);
  }
  if (!cl) return;
  auto it = g_ctx_index.find(ctx);
  if (it == g_ctx_index.end()) return;
  g_list_index[cl] = it->second;
  g_ctx_index.erase(it);
}

void executed_list(ID3D11DeviceContext* ctx, ID3D11CommandList* cl) {
  const bool native_replay = native_fg_stereo() && t_eye == 1 && aco::g_rec_replaying;
  if ((t_internal && !native_replay) || ctx != g_imm || !cl) return;
  if (g_hdr_eval.load()) {
    HdrCamera camera;
    UINT bytes = sizeof(camera);
    if (SUCCEEDED(cl->GetPrivateData(kHdrCameraTag, &bytes, &camera)) && bytes == sizeof(camera)) {
      ComPtr<IUnknown> output_resource, depth_resource;
      ComPtr<ID3D11Texture2D> depth, source;
      bytes = sizeof(IUnknown*);
      if (SUCCEEDED(cl->GetPrivateData(kHdrDepthTag, &bytes, output_resource.GetAddressOf())) && output_resource)
        output_resource.As(&depth);
      bytes = sizeof(IUnknown*);
      if (SUCCEEDED(cl->GetPrivateData(kHdrDepthSourceTag, &bytes, depth_resource.GetAddressOf())) && depth_resource)
        depth_resource.As(&source);
      note_hdr_depth(depth.Get(), source.Get(), camera);
    }
  }
  if (eye_sources_active()) {
    auto& eye = g_eye_scene[current_eye()];
    const uint64_t frame = g_frame.load();
    UINT graded = 0, bytes = sizeof(graded);
    if (SUCCEEDED(cl->GetPrivateData(kStereoGradeTag, &bytes, &graded)) && bytes == sizeof(graded) && graded)
      eye.graded = frame;
    ComPtr<IUnknown> source;
    bytes = sizeof(IUnknown*);
    if (SUCCEEDED(cl->GetPrivateData(kStereoDepthTag, &bytes, source.GetAddressOf())) && source) {
      ComPtr<ID3D11Texture2D> depth;
      if (SUCCEEDED(source.As(&depth))) {
        D3D11_TEXTURE2D_DESC desc{};
        depth->GetDesc(&desc);
        if (desc.Width == g_rw && desc.Height == g_rh && desc.Format == DXGI_FORMAT_R32_FLOAT &&
            desc.SampleDesc.Count == 1) {
          std::lock_guard lk(g_depth_mu);
          eye.depth = depth;
          eye.depth_frame = frame;
          eye.depth_list = cl;
        }
      }
    }
    return;
  }
  if (fg::capture_enabled()) {
    ComPtr<IUnknown> bound;
    UINT size = sizeof(IUnknown*);
    ComPtr<ID3D11Texture2D> depth;
    if (SUCCEEDED(cl->GetPrivateData(kFgDepthTag, &size, bound.GetAddressOf())) && bound && SUCCEEDED(bound.As(&depth))) {
      std::lock_guard lk(g_depth_mu);
      note_fg_depth(depth.Get());
    }
  }
  if (!g_motion_flags_on.load(std::memory_order_relaxed)) return;
  ComPtr<IUnknown> flags, depth;
  UINT size = sizeof(IUnknown*);
  if (FAILED(cl->GetPrivateData(kMotionFlagsTag, &size, flags.GetAddressOf())) || !flags) return;
  size = sizeof(IUnknown*);
  if (FAILED(cl->GetPrivateData(kMotionDepthTag, &size, depth.GetAddressOf())) || !depth) return;
  MotionInputs inputs;
  if (FAILED(flags.As(&inputs.flags)) || FAILED(depth.As(&inputs.depth))) return;
  std::lock_guard lk(g_mu);
  const uint64_t frame = g_frame.load();
  // Multiple complete lists before this frame's composite make the source ambiguous.
  S.motion = S.motion_frame == frame ? MotionInputs{} : std::move(inputs);
  S.motion_frame = frame;
}

void executing_list(ID3D11DeviceContext* ctx, ID3D11CommandList* cl) {
  if (!g_installed || ctx != g_imm) return;
  uint64_t index;
  {
    std::lock_guard lk(g_map_mu);
    auto it = g_list_index.find(cl);
    if (it == g_list_index.end()) return;
    index = it->second;
    g_list_index.erase(it);
  }
  int64_t delta = int64_t(index) - int64_t(g_frame.load());
  (delta == 0 ? st.lists_match : st.lists_mismatch)++;
  st.delta_hist[std::clamp<int64_t>(delta, -2, 2) + 2]++;
}

std::string dump() {
  g_dump = true;
  return "\"armed\"";
}

bool main_camera_pose(float eye[3], float forward[3], uint64_t* frame) {
  std::lock_guard lk(g_cam_mu);
  if (g_cur_frame == kNoFrame || g_cur_frame == 0) return false;
  for (int i = 0; i < 3; ++i) {
    eye[i] = g_cur.r[0][i];
    forward[i] = g_cur.r[1][i];  // row 1: the view direction (row 8, world -> view z, is its opposite)
  }
  *frame = g_cur_frame;
  return true;
}

std::string cull(const std::string& arg) {
  static const char* const kModes[] = {"fix", "off", "none"};
  for (int i = 0; i < 3; ++i)
    if (arg == kModes[i] && g_cull_mode.exchange(i) != i) ACO_LOG("sr: lab: Vert+ culling %s", kModes[i]);
  char buf[200];
  snprintf(buf, sizeof buf, "{\"cull\":\"%s\",\"zoom\":%.5f,\"planes\":[%llu,%llu],\"hzb\":[%llu,%llu]}",
           kModes[g_cull_mode.load()], vert_zoom(), (unsigned long long)st.cull_planes.load(),
           (unsigned long long)st.cull_planes_other.load(), (unsigned long long)st.cull_hzb.load(),
           (unsigned long long)st.cull_hzb_other.load());
  return buf;
}

std::string probe(const std::string& arg) {
  if (arg == "on" || arg == "off") {
    P.on = arg == "on";
    ACO_LOG("probe: %s", arg.c_str());
  }
  char buf[160];
  snprintf(buf, sizeof(buf), "{\"probe\":%s,\"frames\":%llu,\"flicker_frames\":%llu}", P.on.load() ? "true" : "false",
           (unsigned long long)P.frames.load(), (unsigned long long)P.spikes.load());
  return buf;
}

std::string status_json() {
  bool depth;
  {
    std::lock_guard lk(g_depth_mu);
    depth = g_depth != nullptr;
  }
  float scale, floor;
  Size game_mode;
  size_t lists;
  {
    std::lock_guard ml(g_modes_mu);
    scale = g_scale;
    floor = g_floor;
    game_mode = g_game_mode;
    lists = g_gens.size();
  }
  std::lock_guard lk(g_mu);
  char buf[2000];
  float jx = 0, jy = 0;
  jitter_px(g_frame.load(), &jx, &jy);
  snprintf(buf, sizeof(buf),
           "{\"on\":%s,\"display\":[%u,%u],\"render\":[%u,%u],\"virtual\":%s,\"frame\":%llu,\"ngx\":%s,"
           "\"feature\":%s,\"last_result\":\"%s\",\"jitter_on\":%s,\"phases\":%d,\"jitter\":[%.4f,%.4f],\"lag\":%d,"
           "\"depth\":%s,\"ui_learned\":%s,\"ui_twin\":%s,\"composites\":%llu,\"dlss_ok\":%llu,\"dlss_fail\":%llu,"
           "\"spatial\":%llu,\"copies\":%llu,\"present_blits\":%llu,\"ui_redirects\":%llu,\"ui_unjitter\":%llu,"
           "\"cam_imm\":%llu,\"cam_def\":%llu,\"jit_imm\":%llu,\"jit_def\":%llu,\"cam_other\":%llu,\"updates\":%llu,"
           "\"lists_match\":%llu,\"lists_off\":%llu,\"last_us\":%lld,\"gpu_us\":%d,\"scale\":%.4f,"
           "\"scale_floor\":%.4f,\"game_mode\":[%u,%u],\"mode_lists\":%zu,\"kept\":%llu,\"ngx_state\":%d,"
           "\"scene\":[%u,%u],\"output\":[%u,%u],\"stereo_sr\":%s,\"eye_features\":[%s,%s],"
           "\"eye_eval_frames\":[%lld,%lld],\"backend\":\"%s\",\"backend_state\":%d,\"vendor\":\"%04x\","
           "\"dxgi_vendor\":\"%04x\"}",
           sr_route_requested() ? "true" : "false", C.dw, C.dh, C.rw, C.rh, C.virt ? "true" : "false",
           (unsigned long long)g_frame.load(), g_ngx_state.load() == 2 ? "true" : "false", S.features[0].handle ? "true" : "false",
           ngx::result_str(NVSDK_NGX_Result(g_last_result.load())), g_jitter_on.load() ? "true" : "false",
           g_phases.load(), jx, jy, g_lag.load(), depth ? "true" : "false", S.ui_game ? "true" : "false",
           S.ui_twin ? "true" : "false", (unsigned long long)st.composites.load(), (unsigned long long)st.dlss_ok.load(),
           (unsigned long long)st.dlss_fail.load(), (unsigned long long)st.spatial.load(),
           (unsigned long long)st.copies.load(), (unsigned long long)st.present_blits.load(),
           (unsigned long long)st.ui_redirects.load(), (unsigned long long)st.ui_unjitter.load(),
           (unsigned long long)st.cam_imm.load(), (unsigned long long)st.cam_def.load(),
           (unsigned long long)st.jit_imm.load(), (unsigned long long)st.jit_def.load(),
           (unsigned long long)st.cam_other.load(), (unsigned long long)st.updates.load(),
           (unsigned long long)st.lists_match.load(), (unsigned long long)st.lists_mismatch.load(),
           (long long)g_last_eval_us.load(), g_gpu_us.load(), scale, floor, game_mode.w, game_mode.h, lists,
           (unsigned long long)st.kept.load(), g_ngx_state.load(), C.sw, C.sh, C.ow, C.oh,
           stereo_active() ? "true" : "false", S.features[0].handle ? "true" : "false",
           S.features[1].handle ? "true" : "false",
           static_cast<long long>(S.features[0].history.evaluated == kNoFrame ? -1 : int64_t(S.features[0].history.evaluated)),
           static_cast<long long>(S.features[1].history.evaluated == kNoFrame ? -1 : int64_t(S.features[1].history.evaluated)),
           backend_name(backend()), sr_state(), g_selected_adapter_vendor.load(), g_dxgi_vendor.load());
  std::string out = buf;
  char vert[256];
  snprintf(vert, sizeof vert,
           ",\"vert\":{\"min_aspect\":%.4f,\"cull_known\":%s,\"zoom\":%.5f,\"planes\":[%llu,%llu],\"hzb\":[%llu,%llu]}}",
           g_vert_min.load(), g_cull_known.load() ? "true" : "false", vert_zoom(),
           (unsigned long long)st.cull_planes.load(), (unsigned long long)st.cull_planes_other.load(),
           (unsigned long long)st.cull_hzb.load(), (unsigned long long)st.cull_hzb_other.load());
  out.pop_back();
  return out + vert;
}

}  // namespace anvil11::sr

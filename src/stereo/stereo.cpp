#include "stereo/stereo.h"
#include "rig/capture.h"

#include <windows.h>
#include <d3d10.h>
#include <d3d11_1.h>
#include <dxgi.h>

#include <atomic>
#include <cstring>
#include <string>

#include "core/config.h"
#include "core/ctxgate.h"
#include "core/d3d11_title.h"
#include "core/hyprland.h"
#include "core/quiver.h"
#include "core/quiver_mod.h"
#include "fg/fg_d3d12.h"
#include "core/last_step.h"
#include "core/log.h"
#include "dlss/kernels.h"
#include "dlss/upscaler.h"
#include "trace/bloom_probe.h"
#include "stereo/camera.h"
#include "stereo/cursor.h"
#include "stereo/eye_width.h"
#include "stereo/markers.h"
#include "trace/ui_dump.h"
#include "stereo/marker_history.h"
#include "stereo/record.h"
#include "stereo/show_gate.h"
#include "stereo/temporal.h"

namespace aco {

namespace {

// Composition: side by side (each eye squeezed to half width), one eye, or |L - R| amplified.
// u1 collects difference statistics (sum of |L-R| over RGB in 1/255 units, pixels that differ,
// largest difference) when stats != 0.
const char kComposeHlsl[] = R"(
cbuffer P : register(b0) { uint W; uint H; uint Mode; uint Stats; float Gain; uint Swap; uint2 pad; }
Texture2D<float4> L : register(t0);
Texture2D<float4> R : register(t1);
RWTexture2D<float4> O : register(u0);
RWByteAddressBuffer S : register(u1);

[numthreads(8, 8, 1)]
void main(uint2 id : SV_DispatchThreadID)
{
    if (id.x >= W || id.y >= H) return;
    float4 l = L.Load(int3(id, 0)), r = R.Load(int3(id, 0));
    if (Stats != 0) {
        uint3 d = (uint3)round(abs(l.rgb - r.rgb) * 255.0);
        uint s = d.x + d.y + d.z;
        if (s != 0) {
            S.InterlockedAdd(0, s);
            S.InterlockedAdd(4, 1);
            S.InterlockedMax(8, max(d.x, max(d.y, d.z)));
        }
    }
    float4 c;
    if (Mode == 0) {
        uint half_w = W / 2;
        bool right = id.x >= half_w;
        uint x = (right ? id.x - half_w : id.x) * 2;
        bool use_r = right != (Swap != 0);
        float4 a = use_r ? R.Load(int3(x, id.y, 0)) : L.Load(int3(x, id.y, 0));
        float4 b = use_r ? R.Load(int3(min(x + 1, W - 1), id.y, 0)) : L.Load(int3(min(x + 1, W - 1), id.y, 0));
        c = (a + b) * 0.5;
    } else if (Mode == 1) {
        c = l;
    } else if (Mode == 2) {
        c = r;
    } else {
        c = float4(saturate(abs(l.rgb - r.rgb) * Gain), 1.0);
    }
    O[id] = c;
}
)";

struct ComposeParams {
  UINT w, h, mode, stats;
  float gain;
  UINT swap;
  UINT pad[2];
};

template <typename T>
void release(T*& p) {
  if (p) p->Release();
  p = nullptr;
}

struct State {
  ID3D11Device* dev = nullptr;
  ID3D11Device1* dev1 = nullptr;
  ID3D11DeviceContext* imm = nullptr;
  ID3D11DeviceContext1* imm1 = nullptr;
  ID3DDeviceContextState* own_state = nullptr;
  ID3D11ComputeShader* compose = nullptr;
  ID3D11Buffer* cb = nullptr;
  bool failed = false;

  // Per back-buffer size.
  UINT w = 0, h = 0;
  DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
  ID3D11Texture2D* eye[2] = {};
  ID3D11ShaderResourceView* eye_srv[2] = {};
  ID3D11UnorderedAccessView* eye_uav[2] = {};  // cursor drawing
  ID3D11Texture2D* out = nullptr;
  ID3D11UnorderedAccessView* out_uav = nullptr;

  // Difference statistics: a UAV buffer and a staging ring, read a few frames later.
  ID3D11Buffer* stats = nullptr;
  ID3D11UnorderedAccessView* stats_uav = nullptr;
  ID3D11Buffer* stats_read[4] = {};
  uint64_t stats_frame[4] = {};
  int stats_slot = 0;

  // Full side by side (output = sbs): the swapchain is twice the game's width; the game draws one
  // eye into `proxy` (what GetBuffer returns), and each eye is copied 1:1 into its half.
  IDXGISwapChain* wide_sc = nullptr;
  UINT game_w = 0, game_h = 0;
  ID3D11Texture2D* proxy = nullptr;
  std::string tag;  // Hyprland window tag applied
  PFN_GetBuffer real_get_buffer = nullptr;

  // Frame Generation of the frame being presented (Origins; stereo_present_fg).
  FgPair fg;
  const FgNote* fg_status = nullptr;  // told to Quiver

  // Half side by side: whether the window can show it (stereo/show_gate.h).
  ShowGate gate;
  double looked_at = 0;
  UINT shown_w = 0, shown_h = 0;
  Shown looked_for;              // what the fault was found for
  const Flat* fault = nullptr;
  std::string show_status;       // told to Quiver
  FlatNotice notice;
  bool told_layout = false;
  bool shown_3d = false;  // in this session
  bool told_size = false;

  bool active = false;
  unsigned hold_frames = 0;  // remaining presents for which the last stereo pair is fresh
  uint64_t frames = 0, replays = 0;
  unsigned held = 0, mono = 0;
  size_t cmds_sum = 0, bytes_sum = 0;
  double replay_ms = 0;
  const char* last_bad = nullptr;
} S;

// DXVK's SwapDeviceContextState doesn't take the context's multithread lock (other methods do), and
// Frame Generation's present thread copies on this context: held from one swap to the swap back. A
// no-op until that thread is used.
struct ContextLock {
  ID3D10Multithread* mt = nullptr;
  ContextLock() {
    if (FAILED(S.imm->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(&mt)))) mt = nullptr;
    if (mt) mt->Enter();
    ++g_ctx_gate_exempt;  // holds the lock: must not wait at the present gate
  }
  ~ContextLock() {
    --g_ctx_gate_exempt;
    if (mt) mt->Leave(), mt->Release();
  }
  ContextLock(const ContextLock&) = delete;
  ContextLock& operator=(const ContextLock&) = delete;
};

std::atomic<int> g_eye{0};
std::atomic<EyeSize> g_eye_size{EyeSize::window};
// Set when stereo_on_present returns: the right eye's pass must upscale to the size the left eye's did.
struct EyeSizeOnReturn {
  EyeSize size;
  ~EyeSizeOnReturn() {
    if (g_eye_size.exchange(size) != size)
      ACO_LOG("stereo: each eye's scene is drawn for %s", size == EyeSize::half    ? "half the window's width and height"
                                                          : size == EyeSize::width ? "half the window's width"
                                                                                   : "the whole window");
  }
};
// [stereo] eye_size for a pair packed into the window. `auto` is what the display shows of it: half the width.
EyeSize packed_eye_size(const std::string& wanted) {
  if constexpr (title::origins) {
    if (wanted == "half") return EyeSize::half;
    if ((wanted == "width" || wanted == "auto") && eye_width_ready()) return EyeSize::width;
  }
  return EyeSize::window;
}
std::atomic<StereoOverlayFn> g_overlays[4] = {};  // drawn in registration order

// The mod's own UI over each finished eye image, before they are composed.
void draw_overlay() {
  if (!S.eye[0] || !S.eye[1]) return;
  for (const auto& slot : g_overlays)
    if (const StereoOverlayFn fn = slot.load())
      for (int i = 0; i < 2; ++i) fn(S.dev, S.imm, S.eye[i], i);
}

bool ensure_device_objects() {
  if (S.compose) return true;
  if (S.failed) return false;
  markers_init(S.dev);
  ui_dump_init(S.dev);
  S.compose = kernels::compile(S.dev, kComposeHlsl, sizeof(kComposeHlsl) - 1, "aco_stereo_compose.hlsl");
  D3D11_BUFFER_DESC bd{};
  bd.ByteWidth = sizeof(ComposeParams);
  bd.Usage = D3D11_USAGE_DYNAMIC;
  bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  S.dev->CreateBuffer(&bd, nullptr, &S.cb);
  D3D11_BUFFER_DESC sd{};
  sd.ByteWidth = 16;
  sd.Usage = D3D11_USAGE_DEFAULT;
  sd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
  sd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
  S.dev->CreateBuffer(&sd, nullptr, &S.stats);
  if (S.stats) {
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format = DXGI_FORMAT_R32_TYPELESS;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = 4;
    ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    S.dev->CreateUnorderedAccessView(S.stats, &ud, &S.stats_uav);
  }
  D3D11_BUFFER_DESC rd{};
  rd.ByteWidth = 16;
  rd.Usage = D3D11_USAGE_STAGING;
  rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  for (auto& b : S.stats_read) S.dev->CreateBuffer(&rd, nullptr, &b);
  if (!S.compose || !S.cb || !S.stats_uav || !S.own_state) {
    ACO_LOG("stereo: device objects failed (compose=%p cb=%p stats=%p state=%p); stereo off",
            static_cast<void*>(S.compose), static_cast<void*>(S.cb), static_cast<void*>(S.stats_uav),
            static_cast<void*>(S.own_state));
    S.failed = true;
    return false;
  }
  return true;
}

bool ensure_targets(ID3D11Texture2D* bb) {
  D3D11_TEXTURE2D_DESC d;
  bb->GetDesc(&d);
  if (d.Width == S.w && d.Height == S.h && d.Format == S.fmt) return S.out;  // what failed once fails again
  S.hold_frames = 0;
  for (int i = 0; i < 2; ++i) {
    release(S.eye_uav[i]);
    release(S.eye_srv[i]);
    release(S.eye[i]);
  }
  release(S.out_uav);
  release(S.out);
  S.w = d.Width;
  S.h = d.Height;
  S.fmt = d.Format;
  D3D11_TEXTURE2D_DESC t{};
  t.Width = d.Width;
  t.Height = d.Height;
  t.MipLevels = 1;
  t.ArraySize = 1;
  t.Format = d.Format;
  t.SampleDesc = {1, 0};
  t.Usage = D3D11_USAGE_DEFAULT;
  // Render target too: the mod's touch cards are drawn into each eye (stereo_set_overlay).
  t.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET;
  for (int i = 0; i < 2; ++i) {
    if (FAILED(S.dev->CreateTexture2D(&t, nullptr, &S.eye[i]))) return false;
    if (FAILED(S.dev->CreateShaderResourceView(S.eye[i], nullptr, &S.eye_srv[i]))) return false;
    S.dev->CreateUnorderedAccessView(S.eye[i], nullptr, &S.eye_uav[i]);  // cursor only; may stay null
  }
  t.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
  if (FAILED(S.dev->CreateTexture2D(&t, nullptr, &S.out)) ||
      FAILED(S.dev->CreateUnorderedAccessView(S.out, nullptr, &S.out_uav))) {
    ACO_LOG("stereo: no UAV for back-buffer format %d", d.Format);
    release(S.out);
    return false;
  }
  ACO_LOG("stereo: eye textures %ux%u fmt %d", d.Width, d.Height, d.Format);
  return true;
}

void read_stats() {
  for (int i = 0; i < 4; ++i) {
    if (!S.stats_frame[i] || S.frames < S.stats_frame[i] + 3) continue;
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(S.imm->Map(S.stats_read[i], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) {
      const UINT* v = static_cast<const UINT*>(m.pData);
      double px = double(S.w) * S.h;
      ACO_LOG("stereo: L/R difference (frame %llu): mean %.4f/255 per channel, %.3f%% of pixels differ, max %u/255",
              (unsigned long long)S.stats_frame[i], v[0] / (px * 3.0), 100.0 * v[1] / px, v[2]);
      S.imm->Unmap(S.stats_read[i], 0);
      S.stats_frame[i] = 0;
    }
  }
}

void compose(ID3D11Texture2D* bb, bool stats) {
  const Config& cfg = config();
  ComposeParams p{};
  p.w = S.w;
  p.h = S.h;
  p.mode = cfg.stereo_show == "left" ? 1 : cfg.stereo_show == "right" ? 2 : cfg.stereo_show == "diff" ? 3 : 0;
  p.stats = stats ? 1 : 0;
  p.gain = cfg.stereo_diff_gain;
  p.swap = cfg.stereo_swap ? 1 : 0;

  ContextLock lock;
  ID3DDeviceContextState* prev = nullptr;
  S.imm1->SwapDeviceContextState(S.own_state, &prev);
  D3D11_MAPPED_SUBRESOURCE m{};
  if (SUCCEEDED(S.imm->Map(S.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
    memcpy(m.pData, &p, sizeof(p));
    S.imm->Unmap(S.cb, 0);
  }
  if (stats) {
    const UINT zero[4] = {};
    S.imm->ClearUnorderedAccessViewUint(S.stats_uav, zero);
  }
  S.imm->CSSetShader(S.compose, nullptr, 0);
  S.imm->CSSetConstantBuffers(0, 1, &S.cb);
  S.imm->CSSetShaderResources(0, 2, S.eye_srv);
  ID3D11UnorderedAccessView* uavs[2] = {S.out_uav, S.stats_uav};
  S.imm->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
  S.imm->Dispatch((S.w + 7) / 8, (S.h + 7) / 8, 1);
  ID3D11UnorderedAccessView* no_uav[2] = {};
  ID3D11ShaderResourceView* no_srv[2] = {};
  S.imm->CSSetUnorderedAccessViews(0, 2, no_uav, nullptr);
  S.imm->CSSetShaderResources(0, 2, no_srv);
  S.imm->CopyResource(bb, S.out);
  if (stats) {
    S.imm->CopyResource(S.stats_read[S.stats_slot], S.stats);
    S.stats_frame[S.stats_slot] = S.frames;
    S.stats_slot = (S.stats_slot + 1) % 4;
  }
  S.imm1->SwapDeviceContextState(prev, nullptr);
  if (prev) prev->Release();
}

double now_ms() {
  LARGE_INTEGER c, f;
  QueryPerformanceCounter(&c);
  QueryPerformanceFrequency(&f);
  return 1000.0 * double(c.QuadPart) / double(f.QuadPart);
}

}  // namespace

void stereo_init(ID3D11Device* dev, ID3D11DeviceContext* imm) {
  if (S.dev == dev) return;
  release(S.own_state);
  release(S.dev1);
  release(S.imm1);
  S.dev = dev;
  S.imm = imm;
  dev->QueryInterface(__uuidof(ID3D11Device1), reinterpret_cast<void**>(&S.dev1));
  imm->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&S.imm1));
  D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel();
  if (S.dev1)
    S.dev1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr, &S.own_state);
  rec_install(imm);
  cam_init(dev, imm);
  tmp_init(dev, imm);
}

void stereo_set_overlay(StereoOverlayFn fn) {
  for (auto& slot : g_overlays) {
    StereoOverlayFn none = nullptr;
    if (slot.load() == fn || slot.compare_exchange_strong(none, fn)) return;
  }
}
bool stereo_active() { return S.active; }
EyeSize stereo_eye_size() { return g_eye_size.load(std::memory_order_relaxed); }
bool stereo_wide(IDXGISwapChain* sc) { return sc && sc == S.wide_sc; }
int stereo_eye() { return g_eye.load(std::memory_order_relaxed); }

// ---- swapchain layout --------------------------------------------------------------------------

UINT stereo_swapchain_scale(HWND hwnd) {
  const Config& cfg = config();
  if (cfg.stereo_mode == "off") return 1;
  // mode=auto: decide now (before Frame Generation sets up its back buffer at the first GetBuffer)
  // whether this session may show stereo.
  if (cfg.stereo_mode == "auto") {
    int ds = auto_stereo_now(hwnd);
    ACO_LOG("stereo: mode=auto, display at swapchain creation: %s%s", ds == 1 ? "stereo" : ds == 0 ? "mono" : "unknown",
            display_hint_sbs() ? " (hint QUIVER_DISPLAY_STEREO=sbs)" : launch_display().auto_stereo() >= 0 ? " (Quiver's word)" : "");
    if (ds != 1) return 1;
    config_block_fg();
  }
  // On the desktop auto = hsbs under DXVK: a 2x swapchain needs Wine to allow a Vulkan swapchain
  // larger than the window AND the D3D layer to create it at the buffer size; DXVK follows the
  // surface's currentExtent (the window) and would scale the 2x buffer down to the window (a
  // filtered half side by side). In a side-by-side stream (Quiver's display hint) the window is the
  // display's full width, so auto = sbs is 1:1 there. See docs/STEREO.md.
  return stereo_output_full(cfg.stereo_output) ? 2 : 1;
}

void stereo_swapchain_created(IDXGISwapChain* sc, UINT game_w, UINT game_h) {
  release(S.proxy);
  S.wide_sc = sc;
  S.game_w = game_w;
  S.game_h = game_h;
  ACO_LOG("stereo: full side-by-side swapchain %ux%u (game sees %ux%u)", game_w * 2, game_h, game_w, game_h);
}

void stereo_swapchain_resized(IDXGISwapChain* sc, UINT game_w, UINT game_h) {
  if (sc != S.wide_sc) return;
  release(S.proxy);
  S.game_w = game_w;
  S.game_h = game_h;
  ACO_LOG("stereo: swapchain resized, game sees %ux%u", game_w, game_h);
}

void stereo_adjust_desc(IDXGISwapChain* sc, UINT* width) {
  if (sc == S.wide_sc && width && *width) *width /= 2;
}

bool stereo_get_buffer(IDXGISwapChain* sc, UINT index, REFIID riid, void** out, PFN_GetBuffer real) {
  if (sc != S.wide_sc || index != 0) return false;
  if (!S.proxy) {
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(real(sc, 0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb)))) return false;
    D3D11_TEXTURE2D_DESC d;
    bb->GetDesc(&d);
    ID3D11Device* dev = nullptr;
    bb->GetDevice(&dev);
    bb->Release();
    d.Width = S.game_w ? S.game_w : d.Width / 2;
    d.Height = S.game_h ? S.game_h : d.Height;
    d.BindFlags |= D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    d.MiscFlags = 0;
    d.CPUAccessFlags = 0;
    d.Usage = D3D11_USAGE_DEFAULT;
    HRESULT hr = dev ? dev->CreateTexture2D(&d, nullptr, &S.proxy) : E_FAIL;
    if (dev) dev->Release();
    ACO_LOG("stereo: game back buffer %ux%u fmt %d: 0x%08lx", d.Width, d.Height, d.Format, hr);
    if (FAILED(hr)) return false;
  }
  return SUCCEEDED(S.proxy->QueryInterface(riid, out));
}

namespace {

// What the options page shows for "3D on this display".
void show_status(const std::string& shown) {
  if (S.show_status == shown) return;
  S.show_status = shown;
  ACO_LOG("stereo: 3D on this display: %s", shown.c_str());
  quiver_readout(quiver_sdk(), "stereo.shown", shown.c_str());
}

constexpr Flat kBroken{"the pictures for two eyes couldn't be made", "failed", "The pictures for two eyes couldn't be made."};
constexpr Flat kRestart{"3D starts the next time the game does", "restart", "3D starts the next time the game does."};
constexpr Flat kStarting{"starting", "not-ready"};
constexpr Flat kOff{"3D is off", "off"};

// Everything the first pair needs, made while the game's flat picture is still shown: the kernels alone can take a
// second, and a window that is already tagged would show the flat picture split for that long.
bool prepared(IDXGISwapChain* sc) {
  ID3D11Texture2D* bb = nullptr;
  if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb)))) return false;
  const bool ok = ensure_device_objects() && ensure_targets(bb);
  bb->Release();
  return ok;
}

// Whether this frame may be shown as a half side-by-side pair. `whole`: it can be drawn for both eyes.
bool show_pair(IDXGISwapChain* sc, bool whole) {
  const double now = now_ms() / 1000;
  const Shown at = shown_display();
  // At once when the compositor has said something new: its first answer mustn't start 3D before it's compared.
  if (!S.looked_at || now - S.looked_at > .25 || !at.same_place(S.looked_for)) {
    S.looked_at = now;
    S.looked_for = at;
    DXGI_SWAP_CHAIN_DESC d{};
    if (SUCCEEDED(sc->GetDesc(&d))) {
      S.shown_w = d.BufferDesc.Width;
      S.shown_h = d.BufferDesc.Height;
      S.fault = window_fault(d.OutputWindow, S.shown_w, S.shown_h, at);
      const LaunchDisplay& told = launch_display();
      const bool other = told.width && (told.width != int(S.shown_w) || told.height != int(S.shown_h));
      if (other && !S.told_size)
        ACO_LOG("stereo: the game draws %ux%u, on a display of %dx%d by Quiver's word; the pair has the game's size", S.shown_w, S.shown_h, told.width, told.height);
      S.told_size = other;
    }
  }
  const Flat* fault = S.fault;
  if (whole && !fault && !S.gate.tagged() && S.gate.wants_frames() && !prepared(sc)) fault = &kBroken;
  const bool pair = S.gate.step(at, fault, whole, now) == ShowGate::State::pair;
  char text[256];
  int n = pair ? snprintf(text, sizeof text, "on, %ux%u for each eye", S.shown_w / 2, S.shown_h)
               : snprintf(text, sizeof text, "flat: %s", S.gate.why()->why);
  // Half the window's width is all an eye gets, so a small game size costs twice.
  if (pair && (at.width > int(S.shown_w) + 2 || at.height > int(S.shown_h) + 2))
    n += snprintf(text + n, sizeof text - n, "; %dx%d if the game is set to %dx%d", at.width / 2, at.height, at.width, at.height);
  // Asked for half the width, and the game's code isn't what the patches expect.
  if constexpr (title::origins)
    if (const std::string& eye = config().stereo_eye_size; pair && (eye == "width" || eye == "auto") && !eye_width_ready())
      snprintf(text + n, sizeof text - n, "; drawn at the whole width, since half needs version 1.62 of the game");
  show_status(text);
  return pair;
}

// Quiver's HUD/Sight: the packing of what is presented; `flat`: why it's the game's own picture (null = nobody asked
// for 3D). With [stereo] mode=off from the start and no 3D launch Pharos says nothing (Quiver's own sight.stereo
// setting applies).
void tell_layout(const char* layout, const Flat* flat = nullptr) {
  if (config().stereo_mode == "off") {
    if (!S.told_layout && launch_display().layout != LaunchDisplay::Layout::hsbs) return;
    flat = &kOff;
  }
  S.told_layout = true;
  const bool packed = strcmp(layout, "mono");
  S.shown_3d |= packed;
  flat = S.notice.step(packed ? nullptr : flat, S.shown_3d || launch_display().for_3d(), now_ms() / 1000);
  quiver_stereo_layout(layout, flat ? flat->code : nullptr, flat ? flat->text : nullptr);
}

void set_tag(const char* tag) {
  if (S.tag == tag) return;
  S.tag = tag;
  hypr_set_window_tag(tag);
}

// output = sbs: each eye into its half of the real back buffer (or the game's image into both).
void compose_wide(IDXGISwapChain* sc, ID3D11Texture2D* left, ID3D11Texture2D* right) {
  // With Frame Generation the present thread alone writes the swapchain's own back buffer.
  ID3D11Texture2D* bb = fg12_proxy_texture(sc);
  if (!bb && FAILED(S.real_get_buffer(sc, 0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb)))) return;
  D3D11_BOX box{0, 0, 0, S.game_w, S.game_h, 1};
  S.imm->CopySubresourceRegion(bb, 0, 0, 0, 0, left, 0, &box);
  S.imm->CopySubresourceRegion(bb, 0, S.game_w, 0, 0, right, 0, &box);
  bb->Release();
}

// The line Quiver shows for the options page's "Frame Generation in 3D".
void fg_status(const FgNote& note) {
  if (S.fg_status == &note) return;
  S.fg_status = &note;
  ACO_LOG("stereo: Frame Generation in 3D: %s", note.log);
  quiver_readout(quiver_sdk(), "fg.stereo", note.shown);
}

// Whether this frame's pairs may be generated, before anything is composed. On a 2x-wide swapchain the
// pairs go through Frame Generation's own back buffer only while they may be: it costs nothing when off.
void update_fg(IDXGISwapChain* sc, bool wide, bool stereo) {
  static constexpr FgNote on = "on", mono = "3D is off";
  static constexpr FgNote head{"off: turn Window view off", "off: it doesn't run in 3D with the head-tracked window"};
  static constexpr FgNote openxr{"off: set Viewer to something other than OpenXR", "off: it doesn't run in 3D with OpenXR"};
  static constexpr FgNote view{"off: set Eyes shown to Both eyes", "off: an eye or difference view is shown"};
  static constexpr FgNote restart{"off: restart the game to turn it on", "off: it starts the next time the game does"};
  static constexpr FgNote buffer = "off: its back buffer couldn't be created";
  S.fg = {};
  S.fg.wide = wide;
  if (!wide && !stereo) {
    if (S.fg_status) fg_status(mono);
    return;
  }
  const Config& cfg = config();
  const FgNote* why = fg12_pairs_blocked(sc);
  if (!why && cfg.head.viewer == "openxr") why = &openxr;
  if (!why && cfg.head.mode != "off") why = &head;
  if (!why && (cfg.stereo_show != "sbs" || rig::armed())) why = &view;
  if (!why && !wide && !fg12_proxy_on(sc)) why = &restart;  // fg.mode was off at start
  S.fg.wanted = !why;
  if (wide && S.fg.wanted) {
    if (ID3D11Texture2D* target = fg12_ensure_proxy(sc)) target->Release();
    else S.fg.wanted = false, why = &buffer;
  } else if (wide && fg12_proxy_on(sc)) {
    fg12_drop_proxy(sc);
    fg12_break_history();
  }
  fg_status(!stereo ? mono : why ? *why : on);
}

}  // namespace

bool stereo_present_fg(IDXGISwapChain* sc, UINT sync, UINT flags, HRESULT(STDMETHODCALLTYPE* real)(IDXGISwapChain*, UINT, UINT),
                       HRESULT* hr) {
  if (!title::origins || !fg12_proxy_on(sc)) return false;
  FgPair& pair = S.fg;
  if (pair.wanted && pair.color[0])
    pair.matched = pair.eyes == 2 ? upscaler_fg_stereo_inputs(pair.eye) : upscaler_fg_inputs(&pair.eye[0]);
  for (unsigned e = 0; e < pair.eyes; ++e)  // the camera isn't there yet on the first frames
    if (config().fg_camera == "engine" && !pair.eye[e].cam.valid) pair.matched = false;
  const bool done = fg_present_pair(sc, sync, flags, real, hr, pair);
  for (FgInputs& in : pair.eye) {
    release(in.mv);
    release(in.depth);
    release(in.hudless);
  }
  pair = {};
  return done;
}

void stereo_on_present(IDXGISwapChain* sc, PFN_GetBuffer real_get_buffer) {
  const Config& cfg = config();
  rig::poll();
  S.real_get_buffer = real_get_buffer;
  const bool follow = title::origins && cfg.display_move_to_shown && cfg.head.viewer != "openxr" && sc != S.wide_sc;
  if (cfg.stereo_mode != "off" || follow) hypr_start();
  if (DXGI_SWAP_CHAIN_DESC d{}; follow && SUCCEEDED(sc->GetDesc(&d))) move_to_shown(d.OutputWindow, d.BufferDesc.Width, d.BufferDesc.Height, now_ms() / 1000);
  bool display_stereo = auto_stereo() == 1;
  bool stereo_display = cfg.stereo_mode == "sbs" || (cfg.stereo_mode == "auto" && display_stereo);
  bool wide = sc == S.wide_sc;
  const bool proxy = fg12_proxy_on(sc);
  bool want = ((rig::armed() && (!proxy || wide)) || stereo_display) && S.dev && S.imm1 && !S.failed &&
              (title::origins || !proxy);
  RecFrame* f = rec_stop(rig::armed() ? 250 : title::origins ? 4 : 0);
  // Until the window can show a pair, the game's own picture stays as it is. Its frames are still looked at, for
  // when 3D can start.
  bool waiting = false;
  const Flat* flat = nullptr;
  if (want && !wide && !rig::armed()) {
    const char* bad = nullptr;
    want = show_pair(sc, rec_frame_ok(f, &bad));
    waiting = !want && S.gate.wants_frames();
    flat = S.gate.why();
  } else if (!want) {
    S.gate.reset();
    if (stereo_display) flat = S.failed ? &kBroken : !title::origins && proxy ? &kRestart : &kStarting;
    if (flat && flat->text) show_status(std::string("flat: ") + flat->why);
    else if (cfg.stereo_mode == "auto" && !wide && auto_stereo() == 0)
      show_status(launch_display().auto_stereo() == 0 ? "flat: Stereo 3D is Auto, and Quiver started the game in 2D"
                                                      : "flat: Stereo 3D is Auto, and this isn't a side-by-side display");
    else if (!S.show_status.empty()) show_status("off");
  }
  if constexpr (title::origins) update_fg(sc, wide, want);
  // Only while the pair is shown. Not for a 2x-wide swapchain (each eye is shown whole) or a headset, nor during a rig capture.
  const bool packed = want && stereo_display && !wide && cfg.head.viewer != "openxr" && !rig::armed();
  const EyeSizeOnReturn eye_size{packed ? packed_eye_size(cfg.stereo_eye_size) : EyeSize::window};
  TemporalPresentScope compositor;
  cam_on_present(want || waiting);
  if (!want) {
    if (rig::armed()) rig::abort_capture("D3D11 replay backend unavailable");
    marker_history_reset();
    markers_reset_aim_depth();
    cursor_set_active(false);
    tmp_frame_end(false, nullptr, 0);
    rec_free(f);
    if (S.active) ACO_LOG("stereo: off");
    S.active = false;
    S.hold_frames = 0;
    if (wide && S.proxy) {  // 2D: the same image in both halves
      compose_wide(sc, S.proxy, S.proxy);
      S.fg.eyes = 1;
      S.fg.color[0] = S.proxy;
    }
    set_tag(wide ? "stereo-sbs" : S.gate.tagged() ? "stereo-hsbs" : "");
    if (wide) tell_layout("sbs");
    else tell_layout("mono", flat);
    if (waiting) rec_start();
    return;
  }
  if (!S.active)
    ACO_LOG("stereo: on (separation %.1f mm, convergence %.2f m, output %s)", cfg.stereo_separation,
            cfg.stereo_convergence, wide ? "sbs" : "hsbs");
  S.active = true;
  set_tag(wide ? "stereo-sbs" : "stereo-hsbs");
  if (stereo_display) tell_layout(wide ? "sbs" : "hsbs");
  ++S.frames;
  read_stats();

  const char* why = nullptr;
  ID3D11Texture2D* bb = nullptr;  // the image the game drew
  bool got = false;
  if (wide) {
    if (S.proxy) {
      bb = S.proxy;
      bb->AddRef();
      got = true;
    }
  } else {
    got = SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb)));
  }
  bool ready = got && ensure_device_objects() && ensure_targets(bb);
  bool replayable = rec_frame_ok(f, &why) && ready;
  if (rig::armed()) {
    bool saved = false;
    rig::capture(
        S.imm,
        [&] {
          if (!saved) {
            S.imm->CopyResource(S.eye[0], bb);
            tmp_rig_history(S.imm, true);
            saved = true;
          } else
            tmp_rig_history(S.imm, false);
          g_eye.store(1, std::memory_order_relaxed);
          rec_replay(f, S.imm);
          g_eye.store(0, std::memory_order_relaxed);
        },
        replayable ? nullptr : (why ? why : "stereo resources unavailable"), rec_frame_serial(f));
    if (saved) {
      tmp_rig_history(S.imm, false);
      S.imm->CopyResource(bb, S.eye[0]);
    }
    if (!stereo_display) {
      if (wide && bb) compose_wide(sc, bb, bb);
      tmp_frame_end(true, bb, rec_frame_size(f));
      if (bb) bb->Release();
      rec_free(f);
      rec_start();
      return;
    }
  }
  if (replayable) {
    S.hold_frames = 3;
    cursor_set_active(cfg.stereo_cursor == "depth" && S.eye_uav[0] && S.eye_uav[1] && cursor_ready(S.dev));
    double t0 = now_ms();
    last_step(Step::eyes_begin, uint32_t(rec_frame_size(f)), S.imm);
    S.imm->CopyResource(S.eye[0], bb);
    const bool right_reference = cam_right_aim();
    markers_save_aim_depth(S.imm, 0);
    if (!right_reference) {
      ContextLock lock;
      marker_history_filter(S.imm1, S.own_state);
    }
    if (S.fg.wanted) upscaler_fg_keep_left();
    cursor_save_left(S.imm);
    tmp_before_right(S.imm);
    last_step(Step::left_kept, 0, S.imm);
    double t_copy = now_ms();
    g_eye.store(1, std::memory_order_relaxed);
    unsigned skip = 0;
    const std::string& k = cfg.stereo_skip;
    if (k.find("draw") != std::string::npos) skip |= 1u << unsigned(RecKind::Draw);
    if (k.find("dispatch") != std::string::npos) skip |= 1u << unsigned(RecKind::Dispatch);
    if (k.find("copy") != std::string::npos) skip |= 1u << unsigned(RecKind::Copy);
    if (k.find("clear") != std::string::npos) skip |= 1u << unsigned(RecKind::Clear);
    if (k.find("upload") != std::string::npos) skip |= 1u << unsigned(RecKind::Upload);
    if (k.find("execute") != std::string::npos) skip |= 1u << unsigned(RecKind::Execute);
    rec_replay(f, S.imm, skip);
    g_eye.store(0, std::memory_order_relaxed);
    last_step(Step::right_kept, 0, S.imm);
    S.imm->CopyResource(S.eye[1], bb);
    markers_save_aim_depth(S.imm, 1);
    if (right_reference) {
      ContextLock lock;
      marker_history_filter(S.imm1, S.own_state);
    }
    last_step(Step::per_eye_copies, 0, S.imm);
    tmp_after_right(S.imm);
    marker_history_publish(S.imm);
    last_step(Step::cursor, 0, S.imm);
    if (cfg.stereo_cursor == "depth") {
      cursor_begin_frame(S.imm, sc, S.w, S.h);
      if (cursor_visible()) {
        ContextLock lock;
        ID3DDeviceContextState* prev = nullptr;
        S.imm1->SwapDeviceContextState(S.own_state, &prev);
        cursor_draw(S.dev, S.imm, S.eye_uav, S.w, S.h);
        S.imm1->SwapDeviceContextState(prev, nullptr);
        if (prev) prev->Release();
      }
    }
    draw_overlay();
    double t_replay = now_ms();
    last_step(Step::compose, wide, S.imm);
    if (wide) {
      bool sw = cfg.stereo_swap;
      compose_wide(sc, S.eye[sw ? 1 : 0], S.eye[sw ? 0 : 1]);
    } else {
      compose(bb, S.frames % 30 == 0);
    }
    last_step(Step::eyes_done, 0, S.imm);
    S.fg.color[0] = S.eye[0];
    S.fg.color[1] = S.eye[1];
    S.fg.swap = cfg.stereo_swap;
    S.replay_ms += now_ms() - t0;
    if (S.frames <= 3 || S.frames % 300 == 0)
      ACO_LOG("stereo: frame %llu: copy %.2f ms, replay %.2f ms, compose %.2f ms (%zu calls)", (unsigned long long)S.frames,
              t_copy - t0, t_replay - t_copy, now_ms() - t_replay, rec_frame_size(f));
    ++S.replays;
    S.cmds_sum += rec_frame_size(f);
    S.bytes_sum += rec_frame_bytes(f);
  } else {
    marker_history_reset();
    markers_reset_aim_depth();
    cursor_set_active(false);
    if (why && why != S.last_bad) {
      ACO_LOG("stereo: frame not replayed: %s", why);
      S.last_bad = why;
    }
    // Streaming can leave a Map open at Present. Keep a short coherent pair through
    // that gap. Longer interruptions get live mono in both halves.
    if (ready) {
      if (S.hold_frames) {
        --S.hold_frames;
        ++S.held;
      } else {
        ++S.mono;
        S.imm->CopyResource(S.eye[0], bb);
        S.imm->CopyResource(S.eye[1], bb);
        draw_overlay();
      }
      if (wide) compose_wide(sc, S.eye[cfg.stereo_swap], S.eye[!cfg.stereo_swap]);
      else compose(bb, false);
    } else if (wide && S.proxy) compose_wide(sc, S.proxy, S.proxy);
  }
  const uint64_t frame = upscaler_frame();
  if (ready && bloom_probe_wants(frame)) {
    ContextLock lock;
    ID3DDeviceContextState* prev = nullptr;
    S.imm1->SwapDeviceContextState(S.own_state, &prev);
    bloom_probe_sample(S.dev, S.imm, frame, kBloomFinishedEyes, S.eye_srv[0], S.eye_srv[1]);
    S.imm1->SwapDeviceContextState(prev, nullptr);
    if (prev) prev->Release();
  }
  tmp_frame_end(true, bb, rec_frame_size(f));
  if (bb) bb->Release();
  if (S.frames <= 3 || S.frames % 300 == 0) rec_log_uploads(f);
  rec_free(f);
  if (S.frames % 300 == 0) {
    const double replays = S.replays ? double(S.replays) : 1.0;
    ACO_LOG("stereo: %llu/300 frames replayed (%u held pairs, %u mono), %.0f calls and %.2f MB uploads per frame, replay %.2f ms CPU",
            (unsigned long long)S.replays, S.held, S.mono, double(S.cmds_sum) / replays, double(S.bytes_sum) / replays / 1048576.0,
            S.replay_ms / replays);
    if (const RecOpenMaps o = rec_take_open_maps(); o.detached || o.waited || o.failed || o.unrecorded)
      ACO_LOG("stereo: maps open at Present: %u kept apart, %u waited for (%.2f ms avg, %.2f max), %u still open; "
              "%u maps by other threads during a replay",
              o.detached, o.waited, o.waited ? o.wait_ms / o.waited : 0.0, o.wait_max, o.failed, o.unrecorded);
    S.held = S.mono = 0;
    S.replays = 0;
    S.cmds_sum = S.bytes_sum = 0;
    S.replay_ms = 0;
  }
  rec_start();
}

}  // namespace aco

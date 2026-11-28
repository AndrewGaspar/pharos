#include "world/dialog_pan.h"

#include <windows.h>
#include <d3d11_1.h>
#include <d3dcommon.h>
#include <dxgi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include "core/cbshadow.h"
#include "core/ctxgate.h"
#include "core/config.h"
#include "core/display.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/quiver.h"
#include "core/vswap.h"
#include "dlss/kernels.h"
#include "dlss/upscaler.h"
#include "stereo/stereo.h"
#include "world/dialogue.h"
#include "world/menus.h"

namespace aco {
namespace {

// Hysteresis on the context: `dialog` must hold kIn to start, and anything else kOut to end.
// Once started, `menu` and `confirm` keep it: the pause menu over a conversation, and a station's
// title banner, which reads as `menu` for seconds during narration (docs/PORTS.md, r25).
constexpr ULONGLONG kIn = 150, kOut = 800;
// The slice moves by itself only at a camera cut (at once, on the cut's own frame) and when the
// speaker changes within a shot (eased over kEase with a smoothstep, and only if the new subject is
// more than kMoveMin from the framing). dev.21 also followed the depth-of-field estimate whenever it
// disagreed for 0.6 s, snapped a few frames after each cut (when the estimate came back from the
// GPU), and took a fast camera move for a cut; the person saw those as unexplained camera jerks.
// A manual pan holds where the finger left it until such a move, at least kHoldAfterTouch after
// the last touch.
constexpr double kHoldAfterTouch = 2.0;
constexpr double kEase = 0.45;            // s, a speaker change's move
constexpr float kMoveMin = 0.5f;          // shift units (a quarter of the window's width)
// A speaker change counts only kSettle away from a cut on either side (lines and cuts often come
// together: the cut frames the new speaker), and is looked at kSettle after it happens.
constexpr double kSettle = 0.5;
constexpr double kSpringTau = 0.09;       // s, back inside the shot after a drag past its edge
constexpr double kGestureTimeout = 0.25;  // s without a Value ends a gesture (as the map's)
// While the slice is shown for a cinematic, the top band of the game's UI layer (kUiTopBand of its
// height) also moves down by the phone's top safe inset (status bar, camera cutout) plus
// kTitleMarginPt, so a station's title at the top centre clears the Dynamic Island. The rest of the
// layer stays where the game put it: what it anchors lower (subtitles, prompts) isn't pushed toward
// the home indicator. The band's last rows (the inset's height above kUiTopBand) are dropped.
constexpr float kTitleMarginPt = 6.0f;
constexpr float kUiTopBand = 0.25f;

double now_s() {
  LARGE_INTEGER c, f;
  QueryPerformanceCounter(&c);
  QueryPerformanceFrequency(&f);
  return double(c.QuadPart) / double(f.QuadPart);
}

bool has_word(const std::string& list, const char* word) {
  size_t n = strlen(word);
  for (size_t i = 0; i <= list.size();) {
    size_t e = list.find(',', i);
    if (e == std::string::npos) e = list.size();
    if (e - i == n && list.compare(i, n, word) == 0) return true;
    i = e + 1;
  }
  return false;
}

// The shift k is in units of the crop's half width (2 = one window width): positive moves the
// shot right under the window, so the window looks further left. |k| <= kmax = 16:9 width /
// window width at the same height - 1.
std::mutex g_mu;
struct State {
  bool on = false;     // the pan wants the virtual 16:9 frame
  int force = -1;      // lab: pan on|off|auto
  UINT W = 0, H = 0;   // the window (real swapchain)
  UINT vw = 0, vh = 0; // the virtual 16:9 frame requested
  float kmax = 0, k = 0, target = 0;
  const char* target_why = "centre";
  // Drag (the phone's dlg.pan stream).
  bool down = false;
  float x0 = 0, k0 = 0, raw = 0;
  double last_touch = -1e9, last_value = 0;
  bool spring = false;
  bool manual = false;  // the person's pan holds
  uint64_t gestures = 0, values = 0, timeouts = 0;
  // Camera cuts (the upscaler's camera of this frame).
  float cam_pos[3]{}, cam_fwd[3]{};
  float cam_step = 0, cam_turn = 0;  // last frame's move (m) and turn (rad)
  bool have_cam = false;
  uint64_t cuts = 0, cut_frame = 0, frame = 0;
  bool fresh_shot = true;  // frame the shot at once (the pan just started, or the virtual frame came up)
  // Speaker changes (the subtitle line's speaker).
  std::string speaker;
  uint64_t speaker_frame = 0, speakers = 0, ask_frame = 0;
  double speaker_t = 0, cut_t = 0;
  bool want_subject = false;  // an estimate wanted after a speaker change
  // A move by itself: from -> to over [t0, t0 + kEase] (smoothstep).
  bool moving = false;
  float mv_from = 0, mv_to = 0;
  double mv_t0 = 0;
  uint64_t moves = 0, snaps = 0;
  float k_ui = 0;  // the shift the UI of the frame being presented was moved for
  bool snapped = false;  // this frame: a new shot, cut at its own shift
  double t = 0;
  float frame_frac = 1;  // the window's share of the phone's video width
  float top_frac = 0;    // the phone's top safe inset plus kTitleMarginPt, a fraction of the window's height
  bool menu_cards = false;  // the slice is up for Aegis's own menu screens, not a cinematic
  float crop_x = 0;      // last blit's crop (virtual pixels)
} S;

std::atomic<bool> g_active{false};
// The UI layer's shift for the next frame (virtual pixels: the slice's centre minus the frame's),
// latched at Present with the shift the slice will be cut at, so the two match.
std::atomic<float> g_ui_shift{0};
std::atomic<UINT> g_ui_vw{0};
std::atomic<float> g_ui_dy{0};  // the top band's move down, a fraction of the layer's height
std::atomic<uint64_t> g_ui_moves{0};
struct UiCopy {
  ID3D11Texture2D* tex = nullptr;
  ID3D11ShaderResourceView* srv = nullptr;
  ID3D11RenderTargetView* rtv = nullptr;
  D3D11_TEXTURE2D_DESC desc{};
  DXGI_FORMAT view = DXGI_FORMAT_UNKNOWN;
};
std::mutex g_ui_mu;
UiCopy g_ui;
constexpr UINT kUiSlot = 85;  // UICompositingParameters_texture0 (shaders.tsv, PS/ui-composite)

// Depth of field: DOFCommon (PS b6, 112 bytes; reflection: blurDir0-2, precomputedParameters,
// cursorPosition, autoFocusParams, offset, lowResSizeInv), the latest seen at a DOF draw.
constexpr UINT kDofSlot = 6, kDofBytes = 112;
std::mutex g_dof_mu;
float g_dof[kDofBytes / 4] = {};
uint64_t g_dof_n = 0;
std::atomic<bool> g_dof_watch{false};

// ---- the shot's subject: the in-focus part of the 16:9 frame ----------------------------------
// Odyssey's cinematics focus the depth of field on the subject (the speaker, or the one choosing).
// DOFCommon's precomputedParameters (x, y) map a view depth z to the circle of confusion as x / z + y
// (zero at z = -x / y; live: 2.1-2.4 m in close shots of a conversation, 10 m in a wide two-shot).
// Every few frames a compute pass counts the frame's pixels near that depth per column (64 bins,
// every 4th pixel, rows 8-72% of the height), from the depth DLSS gets; the counts come back a few
// frames later, and the window-wide crop that holds the most of them frames the subject.
constexpr int kBins = 64, kRing = 3;
constexpr char kFinder[] = R"(
Texture2D<float> depth : register(t0);
RWBuffer<uint> bins : register(u0);
cbuffer C : register(b0) { float4 r2; float4 r3; float4 p; };  // ClipXYZToViewPos rows 2, 3; w h focus tolerance
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
  uint2 px = id.xy * 4;
  if (px.x >= (uint)p.x || px.y >= (uint)p.y) return;
  float v = (px.y + 0.5) / p.y;
  if (v < 0.08 || v > 0.72) return;
  float d = depth.Load(int3(px, 0));
  if (!(d > 0)) return;
  float4 c = float4((px.x + 0.5) / p.x * 2 - 1, 1 - v * 2, d, 1);
  float z = abs(dot(r2, c) / dot(r3, c));
  if (abs(z - p.z) < p.w) InterlockedAdd(bins[min(63u, px.x * 64 / (uint)p.x)], 1);
}
)";
struct Finder {
  bool tried = false, ok = false;
  ID3D11Device* dev = nullptr;
  ID3DDeviceContextState* state = nullptr;
  ID3D11ComputeShader* cs = nullptr;
  ID3D11Buffer* cb = nullptr;
  ID3D11Buffer* bins = nullptr;
  ID3D11UnorderedAccessView* uav = nullptr;
  ID3D11Buffer* staging[kRing] = {};
  uint64_t issued[kRing] = {};  // frame the slot was filled at (0 = empty)
  int next = 0;
  uint64_t dof_seen = 0, dof_frame = 0;
  float focus = 0;
  // Latest estimate.
  bool valid = false;
  float k = 0;            // the shift that frames it
  uint64_t at_frame = 0;  // frame its pass ran at
  uint32_t hits = 0, total = 0;
  uint64_t passes = 0;
} F;

bool make_finder(ID3D11Device* dev) {
  if (F.tried) return F.ok && F.dev == dev;
  F.tried = true;
  F.dev = dev;
  ID3D11Device1* dev1 = nullptr;
  if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device1), reinterpret_cast<void**>(&dev1)))) return false;
  D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel();
  HRESULT hr = dev1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr, &F.state);
  dev1->Release();
  if (FAILED(hr)) return false;
  if (ID3DBlob* b = kernels::compile_code(kFinder, sizeof(kFinder) - 1, "aegis_dialog_subject.hlsl", "cs_5_0")) {
    dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &F.cs);
    b->Release();
  }
  D3D11_BUFFER_DESC bd{};
  bd.ByteWidth = 48;
  bd.Usage = D3D11_USAGE_DYNAMIC;
  bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  dev->CreateBuffer(&bd, nullptr, &F.cb);
  bd = {};
  bd.ByteWidth = kBins * 4;
  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
  if (SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &F.bins))) {
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format = DXGI_FORMAT_R32_UINT;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = kBins;
    dev->CreateUnorderedAccessView(F.bins, &ud, &F.uav);
  }
  bd.Usage = D3D11_USAGE_STAGING;
  bd.BindFlags = 0;
  bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  bool st = true;
  for (auto*& b : F.staging) st = st && SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &b));
  F.ok = F.cs && F.cb && F.uav && st;
  ACO_LOG("dialog pan: subject finder %s", F.ok ? "ready" : "failed (the shot's centre is framed)");
  return F.ok;
}

// The DOF focus distance, if a DOF draw ran in the last few frames.
bool dof_focus(float* focus) {
  std::lock_guard lk(g_dof_mu);
  if (g_dof_n != F.dof_seen) F.dof_seen = g_dof_n, F.dof_frame = S.frame;
  if (S.frame - F.dof_frame > 6 || !(std::fabs(g_dof[13]) > 1e-6f)) return false;
  const float z = -g_dof[12] / g_dof[13];
  if (!(z > 0.2f && z < 200.0f)) return false;
  *focus = z;
  return true;
}

// The window-wide crop with the most in-focus samples (ties: the one nearest the current framing).
void take_counts(const uint32_t* h, uint64_t at) {
  uint32_t total = 0;
  for (int i = 0; i < kBins; ++i) total += h[i];
  const float wb = float(kBins) / (S.kmax + 1.0f);
  const int n = std::max(1, int(std::lround(wb)));
  float best = -1, best_c = kBins * 0.5f;
  const float cur_c = kBins * 0.5f - S.k * wb * 0.5f;
  for (int x0 = 0; x0 + n <= kBins; ++x0) {
    float sum = 0;
    for (int j = x0; j < x0 + n; ++j) sum += float(h[j]);
    const float c = x0 + n * 0.5f;
    sum -= 0.02f * float(total) * std::fabs(c - cur_c) / kBins;  // a slight pull to stay put
    if (sum > best) best = sum, best_c = c;
  }
  F.total = total;
  F.hits = uint32_t(std::max(0.0f, best));
  F.at_frame = at;
  // At least ~1% of the sampled pixels in focus; otherwise there's no subject to frame.
  F.valid = total > 600;
  F.k = std::max(-S.kmax, std::min(S.kmax, (kBins * 0.5f - best_c) * 2.0f / wb));
}

// Reads back passes that finished (wait: blocks until slot `only` is done).
void read_passes(ID3D11DeviceContext* imm, int only = -1) {
  for (int i = 0; i < kRing; ++i) {
    if (!F.issued[i] || (only >= 0 && i != only)) continue;
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(imm->Map(F.staging[i], 0, D3D11_MAP_READ, only >= 0 ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) continue;
    uint32_t h[kBins];
    memcpy(h, m.pData, sizeof(h));
    imm->Unmap(F.staging[i], 0);
    const uint64_t at = F.issued[i];
    F.issued[i] = 0;
    if (at >= F.at_frame) take_counts(h, at);
  }
}

// Issues a pass over this frame's depth; the slot it went to, or -1 (no depth of field this frame,
// no depth, or no free slot).
int issue_pass(ID3D11DeviceContext* imm) {
  ID3D11Texture2D* depth = nullptr;
  uint32_t rw = 0, rh = 0;
  FgCamera c;
  uint64_t age = 0;
  float focus = 0;
  if (!dof_focus(&focus)) return -1;
  if (!upscaler_pick_source(&depth, &rw, &rh, &c, &age)) return -1;
  ID3D11Device* dev = nullptr;
  depth->GetDevice(&dev);
  int slot = -1;
  for (int i = 0; i < kRing; ++i)
    if (!F.issued[(F.next + i) % kRing]) {
      slot = (F.next + i) % kRing;
      break;
    }
  int issued = -1;
  ID3D11ShaderResourceView* srv = nullptr;
  D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
  sd.Format = DXGI_FORMAT_R32_FLOAT;
  sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  sd.Texture2D.MipLevels = 1;
  if (dev && slot >= 0 && c.valid && age == 0 && make_finder(dev) && SUCCEEDED(dev->CreateShaderResourceView(depth, &sd, &srv))) {
    ID3D11DeviceContext1* imm1 = nullptr;
    if (SUCCEEDED(imm->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&imm1)))) {
      ID3D10Multithread* mt = nullptr;
      if (FAILED(imm->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(&mt)))) mt = nullptr;
      if (mt) mt->Enter();
      ++g_ctx_gate_exempt;
      ID3DDeviceContextState* prev = nullptr;
      imm1->SwapDeviceContextState(F.state, &prev);
      D3D11_MAPPED_SUBRESOURCE m{};
      if (SUCCEEDED(imm->Map(F.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        float cbv[12];
        for (int j = 0; j < 4; ++j) cbv[j] = c.clip_to_view[2][j], cbv[4 + j] = c.clip_to_view[3][j];
        cbv[8] = float(rw);
        cbv[9] = float(rh);
        cbv[10] = focus;
        cbv[11] = std::max(0.15f, 0.12f * focus);
        memcpy(m.pData, cbv, sizeof(cbv));
        imm->Unmap(F.cb, 0);
        const UINT zero[4] = {};
        imm->ClearUnorderedAccessViewUint(F.uav, zero);
        imm->CSSetShader(F.cs, nullptr, 0);
        imm->CSSetConstantBuffers(0, 1, &F.cb);
        imm->CSSetShaderResources(0, 1, &srv);
        imm->CSSetUnorderedAccessViews(0, 1, &F.uav, nullptr);
        imm->Dispatch((rw / 4 + 7) / 8, (rh / 4 + 7) / 8, 1);
        ID3D11UnorderedAccessView* nu = nullptr;
        ID3D11ShaderResourceView* ns = nullptr;
        imm->CSSetUnorderedAccessViews(0, 1, &nu, nullptr);
        imm->CSSetShaderResources(0, 1, &ns);
        imm->CopyResource(F.staging[slot], F.bins);
        F.issued[slot] = S.frame;
        F.next = (slot + 1) % kRing;
        F.focus = focus;
        ++F.passes;
        issued = slot;
      }
      imm1->SwapDeviceContextState(prev, nullptr);
      if (prev) prev->Release();
      --g_ctx_gate_exempt;
      if (mt) mt->Leave(), mt->Release();
      imm1->Release();
    }
  }
  if (srv) srv->Release();
  if (dev) dev->Release();
  depth->Release();
  return issued;
}

// This frame's subject, now: a pass over this frame's depth, read back at once (a wait for the
// GPU to finish the frame; only at cuts). False: no depth of field (frame the centre).
bool subject_now(ID3D11DeviceContext* imm, float* k) {
  const int slot = issue_pass(imm);
  if (slot < 0) return false;
  read_passes(imm, slot);
  if (F.at_frame != S.frame || !F.valid) return false;
  *k = F.k;
  return true;
}

float rubber(float raw, float lim) {
  if (lim <= 0) return 0;
  const float c = 0.55f * 2 * lim;
  auto band = [&](float x) { return c * x / (c + x); };
  if (raw > lim) return lim + band(raw - lim) * 0.25f;
  if (raw < -lim) return -lim - band(-lim - raw) * 0.25f;
  return raw;
}

void update_frame_frac() {
  TouchView v;
  S.frame_frac = 1;
  S.top_frac = 0;
  if (!quiver_touch_view(&v) || v.orientation.empty() || !(v.video[2] > 0) || !(v.video[3] > 0) || !S.H) return;
  const float va = v.video[2] / v.video[3], fa = float(S.W) / float(S.H);
  if (fa < va) S.frame_frac = fa / va;  // the frame is fitted by height and centred
  // The safe area's top edge in the frame (as world/dialogue.cpp maps it): points -> video -> frame.
  const float fh = fa >= va ? va / fa : 1.0f, fy = (1 - fh) * 0.5f;
  if (v.safe[2] > 0 && v.safe[3] > 0) {
    const float y0 = ((v.safe[1] - v.video[1]) / v.video[3] - fy) / fh;
    if (y0 > 0) S.top_frac = std::min(0.15f, y0 + kTitleMarginPt / (v.video[3] * fh));
  }
}

// Phone: dlg.pan, a gesture stream (TOUCH-SDK §5): Press at the centroid, Values (x, y), Release.
bool on_action(const char* id, int phase, float, float x, float) {
  if (strcmp(id, "dlg.pan") != 0) return false;
  std::lock_guard lk(g_mu);
  const double t = now_s();
  if (!S.on || x < 0) {
    S.down = false;
    return true;
  }
  if (phase == 1) {
    S.down = true;
    S.spring = false;
    S.x0 = x;
    S.k0 = S.raw = S.k;
    S.manual = true;
    S.last_value = S.last_touch = t;
    ++S.gestures;
  } else if (S.down && (phase == 3 || phase == 2)) {
    // 1:1 with the finger: the shot moves as far across the window as the finger does.
    S.raw = S.k0 + 2.0f * (x - S.x0) / std::max(0.05f, S.frame_frac);
    S.k = rubber(S.raw, S.kmax);
    S.last_value = S.last_touch = t;
    ++S.values;
    if (phase == 2) {
      S.down = false;
      S.spring = std::fabs(S.k) > S.kmax;
    }
  }
  return true;
}

ID3D11DeviceContext* immediate_of(IDXGISwapChain* sc) {
  ID3D11Device* dev = nullptr;
  if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev)))) return nullptr;
  ID3D11DeviceContext* imm = nullptr;
  dev->GetImmediateContext(&imm);
  dev->Release();
  return imm;
}

// A camera cut, seen on this frame's camera: a jump of more than 0.75 m or a turn of more than 8
// degrees in one frame, and at least 4 times the last frame's move or turn (so a fast camera move
// within a shot isn't one).
bool detect_cut() {
  ID3D11Texture2D* depth = nullptr;
  uint32_t rw = 0, rh = 0;
  FgCamera c;
  uint64_t age = 0;
  if (!upscaler_pick_source(&depth, &rw, &rh, &c, &age)) return false;
  depth->Release();
  if (!c.valid || age != 0) return false;
  float pos[3], fwd[3];
  for (int i = 0; i < 3; ++i) {
    pos[i] = c.view_to_world[i][3];
    fwd[i] = -c.view_to_world[i][2];
  }
  float d2 = 0, dot = 0;
  for (int i = 0; i < 3; ++i) {
    d2 += (pos[i] - S.cam_pos[i]) * (pos[i] - S.cam_pos[i]);
    dot += fwd[i] * S.cam_fwd[i];
  }
  const float step = std::sqrt(d2), turn = std::acos(std::max(-1.0f, std::min(1.0f, dot)));
  bool cut = false;
  if (S.have_cam && ((step > 0.75f && step > 4 * S.cam_step) || (turn > 0.14f && turn > 4 * S.cam_turn))) {
    cut = true;
    ++S.cuts;
    S.cut_frame = S.frame;
    ACO_LOG("dialog pan: cut %llu at frame %llu (moved %.2f m, turned %.1f deg; the frame before %.2f m, %.1f deg)",
            (unsigned long long)S.cuts, (unsigned long long)S.frame, step, turn * 57.2958f, S.cam_step,
            S.cam_turn * 57.2958f);
  }
  // A cut's own jump isn't the camera's motion.
  if (!cut && S.have_cam) S.cam_step = step, S.cam_turn = turn;
  memcpy(S.cam_pos, pos, sizeof(pos));
  memcpy(S.cam_fwd, fwd, sizeof(fwd));
  S.have_cam = true;
  return cut;
}

// The virtual frame: 16:9 at a fraction of the window's height ([touch] dialog_pan_scale; 0 = auto:
// twice the window's pixel count: 0.72 of the height at 19.5:9. The crop is then scaled up 1.39x;
// measured at 1320x2868 on an RTX 5090, uncapped, FG off: 5.06 ms a frame in portrait explore,
// 6.1 ms in the pan at 0.72, 5.35 at 0.51 (the window's pixel count), 8.2 at 1.0).
void virtual_size(UINT W, UINT H, UINT* vw, UINT* vh) {
  float s = config().touch_dialog_pan_scale;
  if (!(s > 0)) s = std::sqrt(2.0f * float(W) * float(H) * 9.0f / 16.0f) / float(H);  // twice the window's pixels
  s = std::max(0.25f, std::min(1.0f, s));
  UINT h = std::max<UINT>(180, UINT(std::lround(float(H) * s / 2)) * 2);
  *vh = std::min(h, H);
  *vw = UINT(std::lround(float(*vh) * 16.0f / 9.0f / 2)) * 2;
}

std::string info_locked() {
  UINT vw = 0, vh = 0;
  float cw = 0;
  const bool active = vswap_size(&vw, &vh, &cw);
  char b[1024];
  snprintf(b, sizeof(b),
           "{\"on\":%s,\"force\":%d,\"window\":[%u,%u],\"virtual\":[%u,%u],\"active\":%s,\"in_use\":[%u,%u],"
           "\"crop\":[%.1f,%.1f],\"frame_frac\":%.4f,\"kmax\":%.4f,\"k\":%.4f,\"target\":%.4f,\"target_why\":\"%s\","
           "\"subject\":{\"valid\":%s,\"k\":%.3f,\"hits\":%u,\"total\":%u,\"focus\":%.2f,\"passes\":%llu},"
           "\"ui_dy\":%.4f,\"ui_moves\":%llu,\"cuts_framed\":%llu,\"speaker_moves\":%llu,\"speakers\":%llu,\"speaker\":%s,\"down\":%s,\"gestures\":%llu,\"values\":%llu,\"timeouts\":%llu,\"cuts\":%llu,\"option\":\"%s\",\"scale\":%.3f,"
           "\"stereo\":%s}",
           S.on ? "true" : "false", S.force, S.W, S.H, S.vw, S.vh, active ? "true" : "false", vw, vh, S.crop_x, cw,
           S.frame_frac, S.kmax, S.k, S.target, S.target_why, F.valid ? "true" : "false", F.k, F.hits, F.total, F.focus,
           (unsigned long long)F.passes, g_ui_dy.load(), (unsigned long long)g_ui_moves.load(), (unsigned long long)S.snaps, (unsigned long long)S.moves,
           (unsigned long long)S.speakers, json_str(S.speaker).c_str(), S.down ? "true" : "false", (unsigned long long)S.gestures,
           (unsigned long long)S.values, (unsigned long long)S.timeouts, (unsigned long long)S.cuts,
           config().display_dialog.c_str(), config().touch_dialog_pan_scale, stereo_active() ? "true" : "false");
  return b;
}

}  // namespace

bool dialog_pan_active() { return g_active.load(std::memory_order_relaxed); }

void dialog_pan_note_dof(ID3D11DeviceContext* ctx) {
  if (!g_active.load(std::memory_order_relaxed)) return;
  ID3D11DeviceContext1* c1 = nullptr;
  if (FAILED(ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&c1)))) return;
  ID3D11Buffer* cb = nullptr;
  UINT first = 0, num = 0;
  c1->PSGetConstantBuffers1(kDofSlot, 1, &cb, &first, &num);
  c1->Release();
  if (!cb) return;
  D3D11_BUFFER_DESC bd{};
  cb->GetDesc(&bd);
  if (!g_dof_watch.exchange(true)) cbshadow_watch_size(bd.ByteWidth);
  float v[kDofBytes / 4];
  if (bd.ByteWidth >= first * 16 + kDofBytes && cbshadow_read(ctx, cb, first * 16, kDofBytes, v)) {
    std::lock_guard lk(g_dof_mu);
    memcpy(g_dof, v, sizeof(v));
    ++g_dof_n;
  }
  cb->Release();
}

void dialog_pan_init() {
  quiver_touch_on_action(on_action);
  if (!lab_active()) return;
  lab_verb("pan", [](const std::vector<std::string>& a, bool& ok) -> std::string {
    // pan [on|off|auto] | pan k <shift> | pan drag <press|value|release> <x>
    {
      std::lock_guard lk(g_mu);
      if (a.size() >= 1 && (a[0] == "on" || a[0] == "off" || a[0] == "auto")) {
        S.force = a[0] == "on" ? 1 : a[0] == "off" ? 0 : -1;
      } else if (a.size() >= 2 && a[0] == "k") {
        S.k = S.raw = float(atof(a[1].c_str()));
        S.manual = true;
        S.last_touch = now_s();
      } else if (!a.empty() && a[0] != "drag") {
        return lab_error(ok, "pan [on|off|auto] | pan k <shift> | pan drag <press|value|release> <x>");
      }
    }
    if (a.size() >= 3 && a[0] == "drag") {
      const int ph = a[1] == "press" ? 1 : a[1] == "release" ? 2 : 3;
      on_action("dlg.pan", ph, 0, float(atof(a[2].c_str())), 0.5f);
    }
    if (!a.empty()) wait_presents(a[0] == "on" || a[0] == "off" ? 20 : 3, 5000);
    std::lock_guard lk(g_mu);
    std::string s = info_locked();
    std::lock_guard lk2(g_dof_mu);
    std::string d = ",\"dof\":{\"n\":" + std::to_string(g_dof_n) + ",\"v\":[";
    for (size_t i = 0; i < std::size(g_dof); ++i) {
      char b[32];
      snprintf(b, sizeof(b), "%s%.6g", i ? "," : "", g_dof[i]);
      d += b;
    }
    s.insert(s.size() - 1, d + "]}");
    return s;
  });
}

void dialog_pan_on_present(IDXGISwapChain* sc) {
  UINT W = 0, H = 0;
  if (!vswap_real_size(sc, &W, &H) || !W || !H) return;
  std::lock_guard lk(g_mu);
  const double t = now_s();
  const double dt = std::min(0.1, std::max(0.0, t - S.t));
  S.t = t;
  ++S.frame;
  S.W = W;
  S.H = H;
  // Portrait is the window's shape, not the swapchain's: while the game is shown the 16:9 window its
  // ResizeBuffers don't reach the swapchain, so a window that turned landscape (the phone rotated,
  // or left) must end the pan by itself.
  int cw_ = 0, ch_ = 0;
  const float aspect = display_real_client(&cw_, &ch_) ? float(cw_) / float(ch_) : float(W) / float(H);
  S.kmax = std::max(0.0f, (16.0f / 9.0f) / (float(W) / float(H)) - 1.0f);
  const Config& cfg = config();
  bool want = false;
  std::string ctx;
  const bool said = quiver_touch_context_said(&ctx);
  S.menu_cards = said && has_word(ctx, "menu_cards");
  if (cfg.display_dialog == "pan" && aspect < 0.95f && !stereo_active()) {
    if (said)
      // Aegis's own menu screens (world/menus.h) also take the 16:9 frame in a portrait window: the
      // game's page behind them is its landscape picture, not a portrait crop or band. Not Travel's
      // Yes/No over Aegis's portrait map: the map behind it stays as it was (docs/MENUS.md, "The map
      // in portrait").
      want = has_word(ctx, "dialog") || (has_word(ctx, "menu_cards") && !(menus_portrait_map_confirm() && !S.on)) ||
             (S.on && (has_word(ctx, "menu") || has_word(ctx, "confirm")));
  }
  if (S.force >= 0) want = S.force == 1 && aspect < 0.95f && !stereo_active();
  static bool last = false;
  static ULONGLONG since = 0;
  const ULONGLONG ms = GetTickCount64();
  if (want != last) last = want, since = ms;
  if (want != S.on && ms - since >= (want ? kIn : kOut)) {
    S.on = want;
    S.k = S.raw = S.target = 0;
    S.down = S.spring = S.manual = false;
    S.have_cam = false;
    S.cam_step = S.cam_turn = 0;
    S.fresh_shot = true;
    S.moving = S.want_subject = false;
    S.speaker.clear();
    S.cut_frame = S.frame;
    S.last_touch = -1e9;
    ACO_LOG("dialog pan: %s (window %ux%u)", want ? "on" : "off", W, H);
  }
  if (S.on) {
    virtual_size(W, H, &S.vw, &S.vh);
    vswap_request(S.vw, S.vh);
    update_frame_frac();
    const bool cut = detect_cut();
    if (S.down && t - S.last_value > kGestureTimeout) {
      S.down = false;
      S.spring = std::fabs(S.k) > S.kmax;
      ++S.timeouts;
    }
    ID3D11DeviceContext* imm = immediate_of(sc);
    // A new shot (a cut, or the 16:9 frame just came up) is framed on its own first frame.
    if (vswap_active() && (cut || S.fresh_shot) && imm) {
      S.fresh_shot = false;
      S.cut_t = t;
      float k = 0;
      const bool found = subject_now(imm, &k);
      S.target = found ? k : 0.0f;
      S.target_why = found ? "subject" : "centre";
      S.want_subject = S.moving = false;
      if (S.manual && t - S.last_touch > kHoldAfterTouch) S.manual = false;
      if (!S.down && !S.manual) {
        S.k = S.target;
        S.snapped = true;
        ++S.snaps;
      }
      ACO_LOG("dialog pan: shot at frame %llu framed on the %s: shift %.3f%s (focus %.2f m)", (unsigned long long)S.frame,
              S.target_why, S.target, S.down || S.manual ? ", held by the person's pan" : "", F.focus);
    }
    // The speaker changing within a shot: an estimate after the change, then a smooth move to it.
    std::string who;
    if (dialogue_speaker(&who) && !who.empty() && who != S.speaker) {
      if (!S.speaker.empty() && t - S.cut_t > kSettle) {
        S.want_subject = true;
        S.speaker_frame = S.frame;
        S.speaker_t = t;
        S.ask_frame = 0;
        ++S.speakers;
      }
      S.speaker = who;
    }
    if (S.want_subject && S.cut_t > S.speaker_t) S.want_subject = false;  // a cut came after it: framed there
    if (imm) {
      read_passes(imm);
      if (S.want_subject && !S.ask_frame && t - S.speaker_t >= kSettle && issue_pass(imm) >= 0) S.ask_frame = S.frame;
      imm->Release();
    }
    if (S.want_subject && S.ask_frame && F.at_frame >= S.ask_frame) {
      S.want_subject = false;
      if (F.valid && std::fabs(F.k - S.k) > kMoveMin) {
        S.target = F.k;
        S.target_why = "subject";
        if (S.manual && t - S.last_touch > kHoldAfterTouch) S.manual = false;
        if (!S.down && !S.manual) {
          S.moving = true;
          S.mv_from = S.k;
          S.mv_to = S.target;
          S.mv_t0 = t;
          ++S.moves;
        }
        ACO_LOG("dialog pan: speaker %s: %s to shift %.3f from %.3f (focus %.2f m)", S.speaker.c_str(),
                S.moving ? "easing" : "held by the person's pan, not moving", S.target, S.k, F.focus);
      }
    } else if (S.want_subject && t - S.speaker_t > kSettle + 1.0) {
      S.want_subject = false;  // no depth of field: stay
    }
    const bool held = S.down || S.manual;
    if (held) S.moving = false;
    if (!S.down && S.spring) {
      const float lim = std::max(-S.kmax, std::min(S.kmax, S.k));
      S.k += (lim - S.k) * float(1 - std::exp(-dt / kSpringTau));
      if (std::fabs(lim - S.k) < 1e-4f) S.k = lim, S.spring = false;
    } else if (S.moving) {
      const float u = float(std::min(1.0, (t - S.mv_t0) / kEase));
      S.k = S.mv_from + (S.mv_to - S.mv_from) * u * u * (3 - 2 * u);
      if (u >= 1) S.moving = false;
    }
    if (!S.down && !S.spring) S.k = std::max(-S.kmax, std::min(S.kmax, S.k));
  } else {
    S.vw = S.vh = 0;
    vswap_request(0, 0);
  }
  g_active.store(S.on, std::memory_order_relaxed);
  // The crop: also while the game is still at the virtual size after the pan ended.
  UINT vw, vh;
  float cw;
  if (vswap_size(&vw, &vh, &cw)) {
    const float k = S.on ? std::max(-S.kmax, std::min(S.kmax, S.k)) : 0.0f;
    // The frame being presented had its UI moved for k_ui (latched a Present ago); cut it there too,
    // so the UI sits centred, except on a new shot's first frame, which is cut at its own framing.
    const float kc = S.snapped ? k : S.k_ui;
    S.crop_x = (float(vw) - cw) * 0.5f - kc * cw * 0.5f;
    vswap_present(sc, S.crop_x);
    S.k_ui = k;
    g_ui_shift.store(-k * cw * 0.5f, std::memory_order_relaxed);
    g_ui_dy.store(S.on && !S.menu_cards ? S.top_frac : 0.0f, std::memory_order_relaxed);
    g_ui_vw.store(vw, std::memory_order_relaxed);
  } else {
    S.k_ui = 0;
    g_ui_shift.store(0, std::memory_order_relaxed);
    g_ui_dy.store(0, std::memory_order_relaxed);
    g_ui_vw.store(0, std::memory_order_relaxed);
  }
  S.snapped = false;
}

bool dialog_pan_ui_begin(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView** saved) {
  const UINT vw = g_ui_vw.load(std::memory_order_relaxed);
  const float shift = g_ui_shift.load(std::memory_order_relaxed);
  const float dyf = g_ui_dy.load(std::memory_order_relaxed);
  if (!vw || (std::fabs(shift) < 0.5f && !(dyf > 0)) || !vswap_active()) return false;
  ID3D11ShaderResourceView* ui = nullptr;
  ctx->PSGetShaderResources(kUiSlot, 1, &ui);
  if (!ui) return false;
  ID3D11Resource* res = nullptr;
  ui->GetResource(&res);
  ID3D11Texture2D* src = nullptr;
  if (!res || FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&src)))) {
    if (res) res->Release();
    ui->Release();
    return false;
  }
  res->Release();
  D3D11_TEXTURE2D_DESC d;
  src->GetDesc(&d);
  D3D11_SHADER_RESOURCE_VIEW_DESC sv;
  ui->GetDesc(&sv);
  bool ok = false;
  {
    std::lock_guard lk(g_ui_mu);
    if (!g_ui.tex || g_ui.desc.Width != d.Width || g_ui.desc.Height != d.Height || g_ui.desc.Format != d.Format ||
        g_ui.view != sv.Format) {
      if (g_ui.srv) g_ui.srv->Release();
      if (g_ui.rtv) g_ui.rtv->Release();
      if (g_ui.tex) g_ui.tex->Release();
      g_ui = {};
      ID3D11Device* dev = nullptr;
      ctx->GetDevice(&dev);
      D3D11_TEXTURE2D_DESC td = d;
      td.MipLevels = 1;
      td.ArraySize = 1;
      td.Usage = D3D11_USAGE_DEFAULT;
      td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
      td.CPUAccessFlags = 0;
      td.MiscFlags = 0;
      if (dev && d.MipLevels == 1 && d.ArraySize == 1 && sv.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D &&
          SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &g_ui.tex))) {
        D3D11_SHADER_RESOURCE_VIEW_DESC s2{};
        s2.Format = sv.Format;
        s2.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        s2.Texture2D.MipLevels = 1;
        D3D11_RENDER_TARGET_VIEW_DESC r2{};
        r2.Format = sv.Format;
        r2.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(dev->CreateShaderResourceView(g_ui.tex, &s2, &g_ui.srv)) ||
            FAILED(dev->CreateRenderTargetView(g_ui.tex, &r2, &g_ui.rtv))) {
          if (g_ui.srv) g_ui.srv->Release();
          if (g_ui.rtv) g_ui.rtv->Release();
          g_ui.tex->Release();
          g_ui = {};
        } else {
          g_ui.desc = d;
          g_ui.view = sv.Format;
          ACO_LOG("dialog pan: UI layer copy %ux%u format %d (view %d)", d.Width, d.Height, d.Format, sv.Format);
        }
      }
      if (dev) dev->Release();
    }
    if (g_ui.tex) {
      // The UI layer may be smaller than the frame: the shift in its own pixels.
      const int dx = int(std::lround(shift * float(d.Width) / float(vw)));
      const UINT n = UINT(std::min<int>(int(d.Width), std::abs(dx)));
      // The top band moves down by dy as well (kUiTopBand); the slice is the frame's full height.
      const UINT band = UINT(std::lround(kUiTopBand * float(d.Height)));
      const UINT dy = std::min(band, UINT(std::lround(std::max(0.0f, dyf) * float(d.Height))));
      const UINT top = dy ? band : 0;  // rows [0, top) are the moved band
      const float clear[4] = {0, 0, 0, 0};
      ctx->ClearRenderTargetView(g_ui.rtv, clear);
      if (n < d.Width) {
        const UINT x0 = dx > 0 ? 0 : n, x1 = dx > 0 ? d.Width - n : d.Width, to_x = dx > 0 ? n : 0;
        if (top < d.Height) {
          D3D11_BOX box{x0, top, 0, x1, d.Height, 1};
          ctx->CopySubresourceRegion(g_ui.tex, 0, to_x, top, 0, src, 0, &box);
        }
        if (dy < top) {
          D3D11_BOX box{x0, 0, 0, x1, top - dy, 1};
          ctx->CopySubresourceRegion(g_ui.tex, 0, to_x, dy, 0, src, 0, &box);
        }
      }
      ctx->PSSetShaderResources(kUiSlot, 1, &g_ui.srv);
      g_ui_moves.fetch_add(1, std::memory_order_relaxed);
      ok = true;
    }
  }
  src->Release();
  if (!ok) {
    ui->Release();
    return false;
  }
  *saved = ui;  // our reference, given back at end
  return true;
}

void dialog_pan_ui_end(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* saved) {
  ctx->PSSetShaderResources(kUiSlot, 1, &saved);
  saved->Release();
}

}  // namespace aco

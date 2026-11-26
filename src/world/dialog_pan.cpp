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
#include "core/lab.h"
#include "core/log.h"
#include "core/quiver.h"
#include "core/vswap.h"
#include "dlss/kernels.h"
#include "dlss/upscaler.h"
#include "stereo/stereo.h"

namespace aco {
namespace {

// Hysteresis on the context: `dialog` must hold kIn to start, and anything else kOut to end.
// Once started, `menu` and `confirm` keep it: the pause menu over a conversation, and a station's
// title banner, which reads as `menu` for seconds during narration (docs/PORTS.md, r25).
constexpr ULONGLONG kIn = 150, kOut = 800;
// A manual pan holds where the finger left it until the framing would move by itself (a camera
// cut, a new subject) at least this long after the last touch.
constexpr double kHoldAfterTouch = 2.0;
constexpr double kEaseTau = 0.35;         // s, easing to a new target
constexpr double kSpringTau = 0.09;       // s, back inside the shot after a drag past its edge
constexpr double kGestureTimeout = 0.25;  // s without a Value ends a gesture (as the map's)
constexpr double kRetarget = 0.6;         // s an estimate must disagree before the framing follows it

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
  // Camera cuts (the upscaler's camera, a frame late).
  float cam_pos[3]{}, cam_fwd[3]{};
  bool have_cam = false;
  uint64_t cuts = 0, cut_frame = 0, frame = 0;
  bool await_cut = true;  // frame the next subject estimate at once (a new shot)
  double t = 0;
  float frame_frac = 1;  // the window's share of the phone's video width
  float crop_x = 0;      // last blit's crop (virtual pixels)
} S;

std::atomic<bool> g_active{false};

// Depth of field: DOFCommon (PS b6, 112 bytes; reflection: blurDir0-2, precomputedParameters,
// cursorPosition, autoFocusParams, offset, lowResSizeInv), the latest seen at a DOF draw.
constexpr UINT kDofSlot = 6, kDofBytes = 112;
std::mutex g_dof_mu;
float g_dof[kDofBytes / 4] = {};
uint64_t g_dof_n = 0, g_dof_frame = 0;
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
  double differ_since = 0;  // the estimate has differed from the target since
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

// Reads back finished passes (2+ frames old) and issues a new one every 3 frames.
void find_subject(ID3D11DeviceContext* imm) {
  const uint64_t f = S.frame;
  for (int i = 0; i < kRing; ++i) {
    if (!F.issued[i] || f - F.issued[i] < 2) continue;
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(imm->Map(F.staging[i], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) continue;
    uint32_t h[kBins];
    memcpy(h, m.pData, sizeof(h));
    imm->Unmap(F.staging[i], 0);
    const uint64_t at = F.issued[i];
    F.issued[i] = 0;
    if (at < F.at_frame) continue;
    uint32_t total = 0;
    for (uint32_t v : h) total += v;
    // The crop's width in bins; the window holding the most in-focus pixels (ties: the one
    // nearest the current framing).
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
  ID3D11Texture2D* depth = nullptr;
  uint32_t rw = 0, rh = 0;
  FgCamera c;
  uint64_t age = 0;
  float focus = 0;
  if (f % 3 || !dof_focus(&focus)) return;
  if (!upscaler_pick_source(&depth, &rw, &rh, &c, &age)) return;
  ID3D11Device* dev = nullptr;
  depth->GetDevice(&dev);
  int slot = -1;
  for (int i = 0; i < kRing; ++i)
    if (!F.issued[(F.next + i) % kRing]) {
      slot = (F.next + i) % kRing;
      break;
    }
  ID3D11ShaderResourceView* srv = nullptr;
  D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
  sd.Format = DXGI_FORMAT_R32_FLOAT;
  sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  sd.Texture2D.MipLevels = 1;
  if (dev && slot >= 0 && c.valid && age <= 1 && make_finder(dev) && SUCCEEDED(dev->CreateShaderResourceView(depth, &sd, &srv))) {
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
        F.issued[slot] = f;
        F.next = (slot + 1) % kRing;
        F.focus = focus;
        ++F.passes;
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
  if (!quiver_touch_view(&v) || v.orientation.empty() || !(v.video[2] > 0) || !(v.video[3] > 0) || !S.H) return;
  const float va = v.video[2] / v.video[3], fa = float(S.W) / float(S.H);
  if (fa < va) S.frame_frac = fa / va;  // the frame is fitted by height and centred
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

// A camera cut: the camera jumped more than 0.75 m or turned more than ~8 degrees in one frame.
void detect_cut() {
  ID3D11Texture2D* depth = nullptr;
  uint32_t rw = 0, rh = 0;
  FgCamera c;
  uint64_t age = 0;
  if (!upscaler_pick_source(&depth, &rw, &rh, &c, &age)) return;
  depth->Release();
  if (!c.valid || age > 1) return;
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
  if (S.have_cam && (d2 > 0.75f * 0.75f || dot < 0.99f)) {
    ++S.cuts;
    S.cut_frame = S.frame;
  }
  memcpy(S.cam_pos, pos, sizeof(pos));
  memcpy(S.cam_fwd, fwd, sizeof(fwd));
  S.have_cam = true;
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
           "\"down\":%s,\"gestures\":%llu,\"values\":%llu,\"timeouts\":%llu,\"cuts\":%llu,\"option\":\"%s\",\"scale\":%.3f,"
           "\"stereo\":%s}",
           S.on ? "true" : "false", S.force, S.W, S.H, S.vw, S.vh, active ? "true" : "false", vw, vh, S.crop_x, cw,
           S.frame_frac, S.kmax, S.k, S.target, S.target_why, F.valid ? "true" : "false", F.k, F.hits, F.total, F.focus,
           (unsigned long long)F.passes, S.down ? "true" : "false", (unsigned long long)S.gestures,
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
  const float aspect = float(W) / float(H);
  S.kmax = std::max(0.0f, (16.0f / 9.0f) / aspect - 1.0f);
  const Config& cfg = config();
  bool want = false;
  if (cfg.display_dialog == "pan" && aspect < 0.95f && !stereo_active()) {
    std::string ctx;
    if (quiver_touch_context_said(&ctx))
      want = has_word(ctx, "dialog") || (S.on && (has_word(ctx, "menu") || has_word(ctx, "confirm")));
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
    S.await_cut = true;
    S.cut_frame = S.frame;
    S.last_touch = -1e9;
    ACO_LOG("dialog pan: %s (window %ux%u)", want ? "on" : "off", W, H);
  }
  if (S.on) {
    virtual_size(W, H, &S.vw, &S.vh);
    vswap_request(S.vw, S.vh);
    update_frame_frac();
    detect_cut();
    if (S.down && t - S.last_value > kGestureTimeout) {
      S.down = false;
      S.spring = std::fabs(S.k) > S.kmax;
      ++S.timeouts;
    }
    // The target: the subject from the first estimate of a new shot (a cut snaps to it), then a
    // new subject once the estimate has disagreed with the target for kRetarget (the speaker
    // changing within a shot, a rack focus). No subject (no depth of field, a flyover): the centre.
    if (ID3D11DeviceContext* imm = immediate_of(sc)) {
      find_subject(imm);
      imm->Release();
    }
    const bool fresh = F.at_frame > S.cut_frame && F.at_frame + 12 >= S.frame;
    const float est = fresh && F.valid ? F.k : 0.0f;
    bool snap = false, event = false;  // event: the framing would move by itself
    if (S.await_cut && fresh) {
      event = true;
      S.target = est;
      S.target_why = F.valid ? "subject" : "centre";
      S.await_cut = false;
      snap = S.frame - S.cut_frame < 15;  // within ~0.5 s of the cut: still the shot's start
      F.differ_since = 0;
    } else if (S.await_cut && S.frame - S.cut_frame > 15) {
      S.target = 0;  // no estimate for the new shot (no depth of field): its centre
      S.target_why = "centre";
      S.await_cut = false;
      snap = event = true;
    } else if (fresh && std::fabs(est - S.target) > 0.35f) {
      if (!F.differ_since) F.differ_since = t;
      if (t - F.differ_since > kRetarget) {
        event = true;
        S.target = est;
        S.target_why = F.valid ? "subject" : "centre";
        F.differ_since = 0;
      }
    } else {
      F.differ_since = 0;
    }
    if (S.cut_frame == S.frame) S.await_cut = true;
    if (event && S.manual && t - S.last_touch > kHoldAfterTouch) S.manual = false;
    const bool held = S.down || S.manual;
    if (!S.down && S.spring) {
      const float lim = std::max(-S.kmax, std::min(S.kmax, S.k));
      S.k += (lim - S.k) * float(1 - std::exp(-dt / kSpringTau));
      if (std::fabs(lim - S.k) < 1e-4f) S.k = lim, S.spring = false;
    } else if (!held && snap) {
      S.k = S.target;  // the new shot starts framed
    } else if (!held) {
      S.k += (S.target - S.k) * float(1 - std::exp(-dt / kEaseTau));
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
    S.crop_x = (float(vw) - cw) * 0.5f - k * cw * 0.5f;
    vswap_present(sc, S.crop_x);
  }
}

}  // namespace aco

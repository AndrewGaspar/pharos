#include "world/walk_to.h"

#include <windows.h>
#include <d3d11_1.h>
#include <d3dcommon.h>
#include <dxgi.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/config.h"
#include "core/ctxgate.h"
#include "core/d3d11_title.h"
#include "core/iat.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/memtool.h"
#include "core/quiver.h"
#include "core/screen.h"
#include "dlss/kernels.h"
#include "dlss/upscaler.h"
#include "stereo/stereo.h"
#include "world/cinefill.h"
#include "world/climb.h"
#include "world/marker_targets.h"
#include "world/odyssey_key_queue.h"
#include "world/odyssey_navigation.h"
#include "world/station.h"

namespace aco {
namespace {

constexpr float kDeg = 57.29578f;

// Tuning (metres, seconds, degrees).
constexpr float kMaxPick = 150.0f;      // farther taps are refused (the pick is too coarse)
constexpr float kMaxSlope = 45.0f;      // steeper ground under the tap: not walkable
constexpr float kInteractReach = 12.0f; // a steep hit (NPC, wall, object) this close: walk and interact
constexpr float kWall = 70.0f;          // farther, steeper than this is refused (a wall); less is walked (stairs)
constexpr float kArrive = 1.0f;         // arrival radius on the ground plane
constexpr float kArriveInteract = 1.6f; // for an interaction (the target is a body or a wall)
constexpr float kSlowDown = 4.0f;       // walk instead of jog inside this distance
constexpr double kStuckWindow = 1.5;    // progress checked this often
constexpr float kStuckProgress = 0.3f;  // less progress than this in a window counts as stuck
constexpr double kTimeout = 180.0;
constexpr float kMapCamera = 12.0f;     // camera farther from the player: the map, a station or a cinematic
// [touch] walk_parkour (experimental, docs/PORTS.md "Parkour for tap to walk"): the walk holds
// Odyssey's climb key and may change levels, within these limits.
constexpr float kClimbInto = 1.0f;      // a tapped wall's target: this far beyond the face, at the hit's height
constexpr float kFallGuard = 4.0f;      // below both the start and the target by more: stop (a fall, water)
constexpr float kRiseGuard = 6.0f;      // above both by more (40 m for a tapped wall): stop
constexpr float kRiseGuardWall = 40.0f;
constexpr double kReplan = 3.0;         // on the keys, ask for a route again this often once on the target's level
constexpr int kMaxReplans = 4;

double now_s() {
  LARGE_INTEGER c, f;
  QueryPerformanceCounter(&c);
  QueryPerformanceFrequency(&f);
  return double(c.QuadPart) / double(f.QuadPart);
}

// ---- camera -------------------------------------------------------------------------------------
// FgCamera: viewToWorld rows (column-vector, translation in column 3), ClipXYZToViewPos (view space
// looks down -z, reversed-Z device depth). World is Z-up.
struct View {
  bool ok = false;
  float pos[3], fwd[3];
  float yaw = 0, pitch = 0;  // degrees; yaw 0 = +X, 90 = +Y
};

View view_of(const FgCamera& c) {
  View v;
  if (!c.valid) return v;
  for (int i = 0; i < 3; ++i) {
    v.pos[i] = c.view_to_world[i][3];
    v.fwd[i] = -c.view_to_world[i][2];
  }
  v.yaw = std::atan2(v.fwd[1], v.fwd[0]) * kDeg;
  v.pitch = std::atan2(v.fwd[2], std::hypot(v.fwd[0], v.fwd[1])) * kDeg;
  v.ok = std::isfinite(v.yaw) && std::isfinite(v.pitch) && std::isfinite(v.pos[0]);
  return v;
}

// World position of device depth d at NDC (x, y); false for the sky (d == 0) or a bad matrix.
bool unproject(const FgCamera& c, float nx, float ny, float d, float out[3], float* dist) {
  if (!(d > 0.0f) || d > 1.0f) return false;
  const float clip[4] = {nx, ny, d, 1.0f};
  float v[4] = {};
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) v[i] += c.clip_to_view[i][j] * clip[j];
  if (!(std::fabs(v[3]) > 1e-12f)) return false;
  for (int i = 0; i < 3; ++i) v[i] /= v[3];
  for (int i = 0; i < 3; ++i)
    out[i] = c.view_to_world[i][0] * v[0] + c.view_to_world[i][1] * v[1] + c.view_to_world[i][2] * v[2] +
             c.view_to_world[i][3];
  *dist = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
  return std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]) && *dist > 0.05f;
}

bool inverse4(const double a[4][4], double out[4][4]) {
  double t[4][8];
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 8; ++j) t[i][j] = j < 4 ? a[i][j] : (j - 4 == i ? 1 : 0);
  for (int c = 0; c < 4; ++c) {
    int p = c;
    for (int r = c + 1; r < 4; ++r)
      if (std::fabs(t[r][c]) > std::fabs(t[p][c])) p = r;
    if (std::fabs(t[p][c]) < 1e-30) return false;
    if (p != c)
      for (int j = 0; j < 8; ++j) std::swap(t[p][j], t[c][j]);
    double d = t[c][c];
    for (int j = 0; j < 8; ++j) t[c][j] /= d;
    for (int r = 0; r < 4; ++r)
      if (r != c) {
        double f = t[r][c];
        for (int j = 0; j < 8; ++j) t[r][j] -= f * t[c][j];
      }
  }
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) out[i][j] = t[i][j + 4];
  return true;
}

// World -> clip (row-major, column vectors) without the TAA jitter; m00 is the projection's x scale.
bool view_proj(const FgCamera& c, float out[16], float* m00) {
  double c2v[4][4], proj[4][4], v2w[4][4] = {}, w2v[4][4];
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) c2v[i][j] = c.clip_to_view[i][j];
  if (!inverse4(c2v, proj)) return false;
  proj[0][2] = proj[1][2] = 0;
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 4; ++j) v2w[i][j] = c.view_to_world[i][j];
  v2w[3][3] = 1;
  if (!inverse4(v2w, w2v)) return false;
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) {
      double s = 0;
      for (int k = 0; k < 4; ++k) s += proj[i][k] * w2v[k][j];
      out[i * 4 + j] = float(s);
    }
  *m00 = float(proj[0][0]);
  return true;
}

// ---- player -------------------------------------------------------------------------------------
// Odyssey v1.5.6 (static, from a lab memory search, run r11: the world-matrix copies that follow
// the player, the one inside an Entity, then a two-level reverse pointer scan). AnvilNext Entity:
// vtable at +0, world matrix rows at +0x20 (right), +0x30 (forward), +0x40 (up), +0x50 (position).
constexpr uintptr_t kEntityVtRva = 0x417ab98;
constexpr uintptr_t kForward = 0x30, kUp = 0x40, kPos = 0x50;
struct Chain {
  uintptr_t rva, off;
};
constexpr Chain kChains[] = {{0x59ea880, 0x8}, {0x570c8e0, 0x348}, {0x59ebee0, 0x308}, {0x5b027a0, 0x268},
                             {0x5b03a48, 0x68}};

uintptr_t image_base() { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }

bool readable(uintptr_t p, size_t n) {
  MEMORY_BASIC_INFORMATION mbi{};
  if (!p || !VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi))) return false;
  if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
  return p + n <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
}
uintptr_t read_ptr(uintptr_t p) { return readable(p, 8) ? *reinterpret_cast<uintptr_t*>(p) : 0; }

bool valid_entity(uintptr_t e) {
  if (!readable(e, kPos + 16) || read_ptr(e) != image_base() + kEntityVtRva) return false;
  const float* up = reinterpret_cast<const float*>(e + kUp);
  const float* pos = reinterpret_cast<const float*>(e + kPos);
  for (int i = 0; i < 3; ++i)
    if (!std::isfinite(pos[i]) || std::fabs(pos[i]) > 1e5f) return false;
  return std::fabs(up[2] - 1.0f) < 0.1f && pos[3] == 1.0f;
}

// The player entity, or 0. Chains are tried in order; the result is logged when it changes.
uintptr_t find_player() {
  static uintptr_t last = 1;
  static int last_chain = -1;
  uintptr_t found = 0;
  int chain = -1;
  for (int i = 0; i < int(std::size(kChains)) && !found; ++i) {
    uintptr_t root = read_ptr(image_base() + kChains[i].rva);
    uintptr_t e = root ? read_ptr(root + kChains[i].off) : 0;
    if (valid_entity(e)) found = e, chain = i;
  }
  if (found != last || chain != last_chain)
    ACO_LOG("walk: player entity %p (chain %d)", reinterpret_cast<void*>(found), chain);
  last = found;
  last_chain = chain;
  return found;
}

bool player_pos(float out[3], float* yaw = nullptr) {
  uintptr_t e = find_player();
  if (!e) return false;
  memcpy(out, reinterpret_cast<const float*>(e + kPos), 12);
  if (yaw) {
    const float* f = reinterpret_cast<const float*>(e + kForward);
    *yaw = std::atan2(f[1], f[0]) * kDeg;
  }
  return true;
}

// The third-person camera stays a few metres from the player; the map's is kilometres above it.
bool camera_near(const View& cam, const float pl[3]) {
  const float d[3] = {cam.pos[0] - pl[0], cam.pos[1] - pl[1], cam.pos[2] - pl[2]};
  return d[0] * d[0] + d[1] * d[1] + d[2] * d[2] < kMapCamera * kMapCamera;
}

// ---- ground pick --------------------------------------------------------------------------------
// An 11x11 patch of engine depth around the tap is copied to a staging texture and read back a
// frame or two later (no stall); the centre gives the point, a cross around it the slope.
constexpr int kPatch = 11;

struct Pick {
  float x = 0, y = 0;  // fractions of the frame
  unsigned seq = 0;
  bool walk = false;   // walk there (else only report: the lab's `pick`)
};

struct PickResult {
  bool ok = false;
  std::string why;  // rejection reason
  float p[3] = {};  // the surface under the tap
  float dist = 0;   // from the camera, m
  float slope = -1; // degrees from horizontal (-1 = unknown: the patch spans a depth edge)
};

std::mutex g_mu;
Pick g_request;              // latest tap (g_mu)
unsigned g_request_seq = 0;  // g_mu
PickResult g_last_pick;      // g_mu
unsigned g_last_pick_seq = 0;
std::atomic<bool> g_cancel_request{false};
std::atomic<bool> g_walk_at{false};  // lab: walk to g_walk_at_p (present thread takes it)
float g_walk_at_p[3];

struct Readback {
  ID3D11Texture2D* stage = nullptr;
  DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
  bool pending = false;
  Pick req;
  unsigned frames = 0;
  int x0 = 0, y0 = 0, cx = 0, cy = 0;  // patch origin, tap pixel
  uint32_t rw = 0, rh = 0;
  FgCamera cam;
} R;

unsigned g_done_seq = 0;  // last request taken (present thread)

void release(ID3D11Texture2D*& t) {
  if (t) t->Release();
  t = nullptr;
}

bool issue_pick(ID3D11Device* dev, ID3D11DeviceContext* imm, const Pick& req) {
  ID3D11Texture2D* depth = nullptr;
  uint32_t rw = 0, rh = 0;
  FgCamera cam;
  uint64_t age = 0;
  if (!upscaler_pick_source(&depth, &rw, &rh, &cam, &age)) return false;
  D3D11_TEXTURE2D_DESC d;
  depth->GetDesc(&d);
  if (!R.stage || R.fmt != d.Format) {
    release(R.stage);
    D3D11_TEXTURE2D_DESC sd{};
    sd.Width = sd.Height = kPatch;
    sd.MipLevels = sd.ArraySize = 1;
    sd.Format = d.Format;
    sd.SampleDesc = {1, 0};
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, &R.stage))) R.stage = nullptr;
    R.fmt = d.Format;
  }
  if (!R.stage || rw < kPatch || rh < kPatch || d.Width < rw || d.Height < rh) {
    depth->Release();
    return false;
  }
  int cx = int(req.x * float(rw)), cy = int(req.y * float(rh));
  cx = cx < 0 ? 0 : cx >= int(rw) ? int(rw) - 1 : cx;
  cy = cy < 0 ? 0 : cy >= int(rh) ? int(rh) - 1 : cy;
  int x0 = cx - kPatch / 2, y0 = cy - kPatch / 2;
  x0 = x0 < 0 ? 0 : x0 + kPatch > int(rw) ? int(rw) - kPatch : x0;
  y0 = y0 < 0 ? 0 : y0 + kPatch > int(rh) ? int(rh) - kPatch : y0;
  D3D11_BOX box{UINT(x0), UINT(y0), 0, UINT(x0 + kPatch), UINT(y0 + kPatch), 1};
  imm->CopySubresourceRegion(R.stage, 0, 0, 0, 0, depth, 0, &box);
  depth->Release();
  R.pending = true;
  R.req = req;
  R.frames = 0;
  R.x0 = x0, R.y0 = y0, R.cx = cx, R.cy = cy;
  R.rw = rw, R.rh = rh;
  R.cam = cam;
  return true;
}

PickResult evaluate_pick(const float* depth, int pitch_floats) {
  PickResult r;
  // Each sample is the farthest surface of its 3x3 pixels: Odyssey dithers geometry near the
  // camera out (a tree or a pole between the camera and the player, the tour's guide column), and
  // that pattern is in the depth buffer.
  auto at = [&](int px, int py, float out[3], float* dist) {
    float d = 0;
    int bx = 0, by = 0;
    for (int oy = -1; oy <= 1; ++oy)
      for (int ox = -1; ox <= 1; ++ox) {
        int lx = px + ox - R.x0, ly = py + oy - R.y0;
        lx = lx < 0 ? 0 : lx >= kPatch ? kPatch - 1 : lx;
        ly = ly < 0 ? 0 : ly >= kPatch ? kPatch - 1 : ly;
        float s = depth[ly * pitch_floats + lx];  // reversed Z: smaller is farther, 0 the sky
        if (s > 0 && (d == 0 || s < d)) d = s, bx = R.x0 + lx, by = R.y0 + ly;
      }
    float nx = 2.0f * (float(bx) + 0.5f) / float(R.rw) - 1.0f;
    float ny = 1.0f - 2.0f * (float(by) + 0.5f) / float(R.rh);
    return unproject(R.cam, nx, ny, d, out, dist);
  };
  float c[3], dist;
  if (!at(R.cx, R.cy, c, &dist)) {
    r.why = "sky";
    return r;
  }
  r.dist = dist;
  memcpy(r.p, c, sizeof(c));
  // Slope: the plane through four points around the tap (4 pixels out, else 2 when the wider
  // cross spans a depth edge: two objects make a meaningless plane).
  for (int h : {4, 2}) {
    float a[3], b[3], e[3], f[3], da, db, de, df;
    if (!at(R.cx - h, R.cy, a, &da) || !at(R.cx + h, R.cy, b, &db) || !at(R.cx, R.cy - h, e, &de) ||
        !at(R.cx, R.cy + h, f, &df))
      continue;
    float u[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
    float v[3] = {f[0] - e[0], f[1] - e[1], f[2] - e[2]};
    float n[3] = {u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
    float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    // Each side of the cross must step about as far as the other (no edge between them).
    float ax = std::fabs(da - dist), bx = std::fabs(db - dist), ey = std::fabs(de - dist), fy = std::fabs(df - dist);
    bool edge = std::fabs(ax - bx) > 0.1f * dist + 0.3f || std::fabs(ey - fy) > 0.1f * dist + 0.3f;
    if (len > 1e-9f && !edge) {
      r.slope = std::acos(std::fabs(n[2]) / len) * kDeg;
      break;
    }
  }
  r.ok = true;
  return r;
}

bool read_pick(ID3D11DeviceContext* imm, PickResult* out) {
  if (!R.pending) return false;
  D3D11_MAPPED_SUBRESOURCE m{};
  if (FAILED(imm->Map(R.stage, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) {
    if (++R.frames > 30) {
      R.pending = false;
      out->ok = false;
      out->why = "depth readback timed out";
      return true;
    }
    return false;
  }
  if (R.fmt == DXGI_FORMAT_R32_FLOAT || R.fmt == DXGI_FORMAT_R32_TYPELESS || R.fmt == DXGI_FORMAT_D32_FLOAT) {
    *out = evaluate_pick(static_cast<const float*>(m.pData), int(m.RowPitch / 4));
  } else {
    out->ok = false;
    out->why = "depth format " + std::to_string(int(R.fmt));
  }
  imm->Unmap(R.stage, 0);
  R.pending = false;
  return true;
}

// ---- left stick (XInput) -------------------------------------------------------------------------
// Odyssey loads xinput1_4 and xinput9_1_0 and polls once per frame (lab r11). Their entries are
// patched with a jump to ours; the pad's real state comes from xinput1_3, a separate module over
// the same devices. While walking, slot 0 reports the steering stick (a neutral pad if none is
// plugged in; once reported, the pad stays "connected" so the game never sees it disappear).
struct PadState {
  DWORD packet;
  WORD buttons;
  BYTE lt, rt;
  SHORT lx, ly, rx, ry;
};
using GetStateFn = DWORD(WINAPI*)(DWORD, PadState*);
GetStateFn g_real_state = nullptr, g_real_state_ex = nullptr;
std::atomic<bool> g_inject{false}, g_synthetic{false};
std::atomic<int> g_stick{0};            // (x << 16) | (y & 0xffff)
std::atomic<int> g_rstick{0};           // right stick, the same packing (0: the real one)
std::atomic<WORD> g_buttons{0};         // injected buttons
std::atomic<bool> g_user_stick{false};  // the real left stick left its dead zone
std::atomic<bool> g_stick_held{false};
std::atomic<unsigned> g_polls{0};
std::mutex g_pad_mu;
PadState g_last_out{};
DWORD g_packet = 1;

DWORD filter_state(DWORD user, PadState* s, GetStateFn real) {
  DWORD r = real ? real(user, s) : ERROR_DEVICE_NOT_CONNECTED;
  if (user != 0 || !s) return r;
  g_polls.fetch_add(1, std::memory_order_relaxed);
  const bool held = r == ERROR_SUCCESS && (std::abs(int(s->lx)) > 12000 || std::abs(int(s->ly)) > 12000);
  g_stick_held.store(held, std::memory_order_relaxed);
  if (held) g_user_stick.store(true, std::memory_order_relaxed);
  const bool inject = g_inject.load(std::memory_order_relaxed);
  if (!inject && !(r != ERROR_SUCCESS && g_synthetic.load(std::memory_order_relaxed))) return r;
  if (r != ERROR_SUCCESS) {
    memset(s, 0, sizeof(*s));
    r = ERROR_SUCCESS;
    g_synthetic.store(true, std::memory_order_relaxed);
  }
  if (inject) {
    int v = g_stick.load(std::memory_order_relaxed);
    s->lx = SHORT(v >> 16);
    s->ly = SHORT(v & 0xffff);
    const int rv = g_rstick.load(std::memory_order_relaxed);
    if (rv && std::abs(int(s->rx)) < 8000 && std::abs(int(s->ry)) < 8000) {
      s->rx = SHORT(rv >> 16);
      s->ry = SHORT(rv & 0xffff);
    }
    s->buttons |= g_buttons.load(std::memory_order_relaxed);
  }
  std::lock_guard lk(g_pad_mu);
  if (memcmp(&s->buttons, &g_last_out.buttons, sizeof(PadState) - sizeof(DWORD))) ++g_packet;
  g_last_out = *s;
  s->packet = g_packet;
  g_last_out.packet = g_packet;
  return r;
}
DWORD WINAPI hk_state(DWORD user, PadState* s) { return filter_state(user, s, g_real_state); }
DWORD WINAPI hk_state_ex(DWORD user, PadState* s) { return filter_state(user, s, g_real_state_ex); }

// A 5-byte jump at `target` to a stub near it (within 2 GB) that jumps to `fn`.
bool patch_entry(void* target, void* fn) {
  auto t = reinterpret_cast<uintptr_t>(target);
  uint8_t* stub = nullptr;
  for (uintptr_t a = (t & ~uintptr_t(0xffff)) - 0x10000; a > t - 0x70000000 && !stub; a -= 0x10000)
    stub = static_cast<uint8_t*>(
        VirtualAlloc(reinterpret_cast<void*>(a), 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
  if (!stub) return false;
  stub[0] = 0x48, stub[1] = 0xb8;  // mov rax, fn
  memcpy(stub + 2, &fn, 8);
  stub[10] = 0xff, stub[11] = 0xe0;  // jmp rax
  int64_t rel = int64_t(reinterpret_cast<uintptr_t>(stub)) - int64_t(t + 5);
  if (rel < INT32_MIN || rel > INT32_MAX) return false;
  uint8_t jmp[5] = {0xe9};
  int32_t r32 = int32_t(rel);
  memcpy(jmp + 1, &r32, 4);
  DWORD old;
  if (!VirtualProtect(target, 5, PAGE_EXECUTE_READWRITE, &old)) return false;
  memcpy(target, jmp, 5);
  VirtualProtect(target, 5, old, &old);
  FlushInstructionCache(GetCurrentProcess(), target, 5);
  return true;
}

bool in_module(void* p, HMODULE m) {
  MEMORY_BASIC_INFORMATION mbi{};
  return m && VirtualQuery(p, &mbi, sizeof(mbi)) && mbi.AllocationBase == m;
}

bool g_pad_hooked = false;
void install_pad_hook() {
  static bool tried = false;
  static unsigned frames = 0;
  if (tried || ++frames % 60) return;
  HMODULE game14 = GetModuleHandleW(L"xinput1_4.dll"), game910 = GetModuleHandleW(L"xinput9_1_0.dll");
  if (!game14 && !game910) return;
  tried = true;
  HMODULE real = LoadLibraryW(L"xinput1_3.dll");
  if (!real) {
    ACO_LOG("walk: xinput1_3 unavailable; no steering");
    return;
  }
  g_real_state = reinterpret_cast<GetStateFn>(GetProcAddress(real, "XInputGetState"));
  g_real_state_ex = reinterpret_cast<GetStateFn>(GetProcAddress(real, MAKEINTRESOURCEA(100)));
  if (!g_real_state) return;
  if (!g_real_state_ex) g_real_state_ex = g_real_state;
  int patched = 0;
  for (HMODULE m : {game14, game910}) {
    if (!m || m == real) continue;
    void* f = reinterpret_cast<void*>(GetProcAddress(m, "XInputGetState"));
    if (f && !in_module(f, real) && patch_entry(f, reinterpret_cast<void*>(hk_state))) ++patched;
    void* fx = reinterpret_cast<void*>(GetProcAddress(m, MAKEINTRESOURCEA(100)));
    if (fx && fx != f && !in_module(fx, real) && patch_entry(fx, reinterpret_cast<void*>(hk_state_ex))) ++patched;
  }
  g_pad_hooked = patched > 0;
  ACO_LOG("walk: left stick %s (%d XInput entries patched)", g_pad_hooked ? "ready" : "unavailable", patched);
}

// The game polls XInput (slot 0) now: a poll in the last second. Odyssey polls once a frame in the
// lab (r11). On the person's phone (2026-11-26) the stick walked four times, then from Perikles's
// Residence on moved nothing, and a smoke test without a pad saw the same; so the stick is used
// only while polls are seen.
std::atomic<double> g_poll_seen_at{-1e9};
void note_polls() {
  static unsigned last = 0;
  const unsigned n = g_polls.load(std::memory_order_relaxed);
  if (n != last) last = n, g_poll_seen_at.store(now_s());
}
bool xinput_polled() { return g_pad_hooked && now_s() - g_poll_seen_at.load() < 1.0; }

int pack_stick(float x, float y) {  // -1..1, y up / forward
  auto q = [](float v) { return int(std::lround((v < -1 ? -1 : v > 1 ? 1 : v) * 32767.0f)); };
  return int((unsigned(q(x)) << 16) | (unsigned(q(y)) & 0xffff));
}
void set_stick(float x, float y) { g_stick.store(pack_stick(x, y), std::memory_order_relaxed); }

// Keyboard: the game takes DirectInput keyboard state, which SendInput reaches under Wine (an E
// sent this way opened a tour guide's dialogue in the lab, run r11).
void send_key(WORD vk, bool down) {
  INPUT in{};
  in.type = INPUT_KEYBOARD;
  in.ki.wVk = vk;
  in.ki.wScan = WORD(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
  in.ki.dwFlags = KEYEVENTF_SCANCODE | (down ? 0 : KEYEVENTF_KEYUP);
  SendInput(1, &in, sizeof(INPUT));
}

// ---- mouse (raw input) ---------------------------------------------------------------------------
// Odyssey reads mouse motion from WM_INPUT with GetRawInputData on its window thread (ENGINE_NOTES,
// Threads and input; Origins). The game calls user32 through privately resolved imports, but
// user32 calls win32u through its own import table, so that entry sees every call. Relative mouse
// motion is summed here for the walk.
using RawDataFn = UINT(WINAPI*)(HRAWINPUT, UINT, void*, UINT*, UINT);
RawDataFn g_raw_data = nullptr;
std::atomic<long> g_mouse_dx{0}, g_mouse_dy{0};
std::atomic<unsigned> g_mouse_events{0};
UINT WINAPI hk_raw_data(HRAWINPUT h, UINT cmd, void* data, UINT* size, UINT hdr) {
  const UINT r = g_raw_data(h, cmd, data, size, hdr);
  if (cmd == RID_INPUT && data && r != UINT(-1) && r >= sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE)) {
    const auto* ri = static_cast<const RAWINPUT*>(data);
    if (ri->header.dwType == RIM_TYPEMOUSE && !(ri->data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
      g_mouse_dx.fetch_add(ri->data.mouse.lLastX, std::memory_order_relaxed);
      g_mouse_dy.fetch_add(ri->data.mouse.lLastY, std::memory_order_relaxed);
      g_mouse_events.fetch_add(1, std::memory_order_relaxed);
    }
  }
  return r;
}
void install_mouse_hook() {
  static bool done = false;
  if (done) return;
  done = true;
  if (!iat_hook(GetModuleHandleW(L"user32.dll"), "win32u.dll", "NtUserGetRawInputData",
                reinterpret_cast<void*>(hk_raw_data), reinterpret_cast<void**>(&g_raw_data)) || !g_raw_data)
    ACO_LOG("walk: no raw-input hook (user32 does not import win32u!NtUserGetRawInputData)");
  else
    ACO_LOG("walk: raw-input mouse hooked");
}

// Movement keys held by the person (the phone's move stick sends WASD).
bool movement_keys() {
  const int keys[] = {'W', 'A', 'S', 'D', VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT};
  for (int k : keys)
    if (GetAsyncKeyState(k) & 0x8000) return true;
  return false;
}

// ---- cinematic bars -----------------------------------------------------------------------------
// Conversations and station narration are framed 16:9: in a window narrower than 16:9 (portrait)
// the game draws its cinematic band across the middle with black above and below (the person's
// phone, 2026-11-25; docs/PORTS.md, Dialogue in portrait), and in a wider one (a phone in
// landscape) it pillarboxes them (PORTS.md, the UI at 19.5:9). The world itself fills the frame at
// any shape. The cinematic camera stays near the player, so camera_near() doesn't see these
// scenes, and a context misread as `explore` lets a tap through; so two rows (3% from the top and
// the bottom), two columns (3% from the sides) and the middle row of the finished frame are read
// back each frame, a few frames late: black on two opposite sides over a picture is a cinematic.
// A 16:9 window has no bars, so this guard sees nothing there.
struct Bars {
  static constexpr int kRing = 3;
  ID3D11Texture2D* rows[kRing] = {};  // W x 3: top, middle, bottom
  ID3D11Texture2D* cols[kRing] = {};  // 2 x H: left, right
  bool filled[kRing] = {};
  UINT w = 0, h = 0;
  DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
  unsigned next = 0;
  int streak = 0;  // consecutive readings that disagree with `on`
  bool on = false;
} L;

UINT pixel_bytes(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM:
      return 4;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT:
      return 8;
    default:
      return 0;
  }
}

bool black_pixel(const uint8_t* p, DXGI_FORMAT f) {
  auto half = [](uint16_t hv) {  // magnitude only
    const int e = (hv >> 10) & 31;
    return e == 0 ? 0.0f : std::ldexp(float((hv & 1023) | 1024), e - 25);
  };
  switch (f) {
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: {
      uint32_t v;
      memcpy(&v, p, 4);
      return (v & 1023) <= 16 && ((v >> 10) & 1023) <= 16 && ((v >> 20) & 1023) <= 16;
    }
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: {
      uint16_t v[3];
      memcpy(v, p, 6);
      return half(v[0]) < 0.002f && half(v[1]) < 0.002f && half(v[2]) < 0.002f;
    }
    default:
      return p[0] <= 4 && p[1] <= 4 && p[2] <= 4;
  }
}

// Fraction of black pixels among n, `stride` bytes apart.
float black_fraction(const uint8_t* p, UINT n, size_t stride, DXGI_FORMAT f) {
  UINT black = 0;
  for (UINT i = 0; i < n; ++i) black += black_pixel(p + i * stride, f);
  return n ? float(black) / float(n) : 0;
}

// Called each present before anything of ours is drawn on the frame.
void bars_update(IDXGISwapChain* sc, ID3D11Device* dev, ID3D11DeviceContext* imm) {
  ID3D11Texture2D* bb = nullptr;
  if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb))) || !bb) return;
  D3D11_TEXTURE2D_DESC d;
  bb->GetDesc(&d);
  const UINT bpp = pixel_bytes(d.Format);
  if (d.SampleDesc.Count != 1 || d.Width < 64 || d.Height < 64 || !bpp) {
    bb->Release();
    return;
  }
  if (d.Width != L.w || d.Height != L.h || d.Format != L.fmt) {
    for (int i = 0; i < Bars::kRing; ++i) release(L.rows[i]), release(L.cols[i]), L.filled[i] = false;
    L.w = d.Width, L.h = d.Height, L.fmt = d.Format;
    L.on = false, L.streak = 0;
    D3D11_TEXTURE2D_DESC sd{};
    sd.MipLevels = sd.ArraySize = 1;
    sd.Format = d.Format;
    sd.SampleDesc = {1, 0};
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    for (int i = 0; i < Bars::kRing; ++i) {
      sd.Width = d.Width, sd.Height = 3;
      if (FAILED(dev->CreateTexture2D(&sd, nullptr, &L.rows[i]))) L.rows[i] = nullptr;
      sd.Width = 2, sd.Height = d.Height;
      if (FAILED(dev->CreateTexture2D(&sd, nullptr, &L.cols[i]))) L.cols[i] = nullptr;
    }
  }
  // Read the oldest copy (three frames back), then reuse its slot for this frame.
  const unsigned slot = L.next++ % Bars::kRing;
  ID3D11Texture2D *rows = L.rows[slot], *cols = L.cols[slot];
  if (!rows || !cols) {
    bb->Release();
    return;
  }
  if (L.filled[slot]) {
    D3D11_MAPPED_SUBRESOURCE r{}, c{};
    if (SUCCEEDED(imm->Map(rows, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &r))) {
      if (SUCCEEDED(imm->Map(cols, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &c))) {
        const auto* rp = static_cast<const uint8_t*>(r.pData);
        const auto* cp = static_cast<const uint8_t*>(c.pData);
        const UINT nw = L.w / 4, nh = L.h / 4;  // every 4th pixel
        const float top = black_fraction(rp, nw, 4 * bpp, L.fmt);
        const float mid = black_fraction(rp + r.RowPitch, nw, 4 * bpp, L.fmt);
        const float bot = black_fraction(rp + 2 * r.RowPitch, nw, 4 * bpp, L.fmt);
        const float left = black_fraction(cp, nh, 4 * size_t(c.RowPitch), L.fmt);
        const float right = black_fraction(cp + bpp, nh, 4 * size_t(c.RowPitch), L.fmt);
        imm->Unmap(cols, 0);
        const bool bars = mid < 0.5f && ((top > 0.97f && bot > 0.97f) || (left > 0.97f && right > 0.97f));
        L.streak = bars == L.on ? 0 : L.streak + 1;
        if (L.streak >= 3) {
          L.on = bars, L.streak = 0;
          ACO_LOG("walk: cinematic bars %s (black: top %.2f bottom %.2f left %.2f right %.2f middle %.2f)",
                  bars ? "up" : "gone", top, bot, left, right, mid);
        }
      }
      imm->Unmap(rows, 0);
    }
  }
  const UINT ys[3] = {d.Height * 3 / 100, d.Height / 2, d.Height - 1 - d.Height * 3 / 100};
  for (UINT i = 0; i < 3; ++i) {
    D3D11_BOX box{0, ys[i], 0, d.Width, ys[i] + 1, 1};
    imm->CopySubresourceRegion(rows, 0, 0, i, 0, bb, 0, &box);
  }
  const UINT xs[2] = {d.Width * 3 / 100, d.Width - 1 - d.Width * 3 / 100};
  for (UINT i = 0; i < 2; ++i) {
    D3D11_BOX box{xs[i], 0, 0, xs[i] + 1, d.Height, 1};
    imm->CopySubresourceRegion(cols, 0, i, 0, 0, bb, 0, &box);
  }
  L.filled[slot] = true;
  bb->Release();
}

// A cinematic: the bars' black edges, or (with [display] cinematic_bars=fill, where the bars are
// gone) the bars Aegis removed in the last few frames (world/cinefill.h).
bool cinematic() { return L.on || cinefill_bars_recent(); }

// ---- the walk -----------------------------------------------------------------------------------
// engine: the game's navmesh route, steered with the keyboard queue (odyssey_navigation).
// keys: straight at the target through the same keyboard queue (no route: off the navmesh, or a
// spot the solver refuses). stick: straight at the target with the XInput stick, only while the
// game polls XInput (at Perikles's Residence on the person's phone, 2026-11-26, it moved nothing).
enum class Driver { choose, engine, keys, stick };
const char* driver_name(Driver d) {
  return d == Driver::engine ? "engine" : d == Driver::keys ? "keys" : d == Driver::stick ? "stick" : "none";
}
// Lab: force a backend (walk_driver auto|keys|stick) to test the fallbacks anywhere.
std::atomic<int> g_force_driver{0};  // 0 auto, else int(Driver)
struct Walk {
  bool active = false;
  Driver driver = Driver::choose;
  float target[3] = {};
  bool interact = false;
  bool icon = false;  // the target is a tracked icon's place (reached like the ground)
  bool parkour = false;  // [touch] walk_parkour when the walk began
  bool climb = false;    // the target is a tapped wall: reached on top of it
  float start_z = 0;
  float level_z = 0;     // height 0.5 s ago (is she climbing or falling?)
  double level_at = 0;
  bool level = false;    // her height held within 0.15 m over the last 0.5 s (when the mode is unread)
  bool descending = false;  // Climb down (C) held: on a wall above a lower target
  int replans = 0;
  double replan_at = 0;
  unsigned seq = 0;
  double start = 0, window = 0;
  float window_best = 0, best = 0;
  int stuck = 0;
  float last_pos[3] = {};
  int frozen = 0;  // frames with a bit-identical player position
  double moved_at = 0;
  double jump_until = 0;
  double key_down_at = 0;  // interaction key press (after arrival; a new tap drops it)
  double key_up_at = 0;    // interaction key release
  long mouse_x = 0, mouse_y = 0;  // raw-input mouse motion taken so far (g_mouse_dx/dy)
  bool look = false;              // steering the camera to look_yaw/pitch (after a drag)
  float look_yaw = 0, look_pitch = 0;
} W;
std::atomic<bool> g_active{false};
std::string g_status = "idle";  // g_mu
float g_status_dist = 0;        // g_mu
float g_status_target[3]{};     // g_mu
Driver g_status_driver = Driver::choose;  // g_mu

void set_status(const std::string& s, float dist = 0) {
  std::lock_guard lk(g_mu);
  g_status = s;
  g_status_dist = dist;
  g_status_driver = W.driver;
  memcpy(g_status_target, W.target, sizeof(W.target));
}

void release_driver() {
  if (W.driver == Driver::engine) odyssey_navigation::cancel(W.seq);
  if (W.driver == Driver::keys) odyssey_key_queue::stop();
  g_inject.store(false);
  g_buttons.store(0);
  g_rstick.store(0);
}

void stop(const char* why, float dist) {
  if (!W.active) return;
  release_driver();
  W.active = false;
  g_active.store(false);
  ACO_LOG("walk: #%u %s (%.2f m from the target after %.1f s)", W.seq, why, dist, now_s() - W.start);
  set_status(why, dist);
}

// A world station's view (world/station.h) just ended here: where the player stood when it began,
// and when it ended. For kStationQuiet after that, a tap doesn't snap to an icon within
// kStationRadius of that spot, and a walk that ends there doesn't press E: the player still stands
// in the station's ring, so E would open its view again (the person's log, 2026-11-26 22:10:36: a
// tap on the statue 3.4 m away walked "then interact" and the station reopened).
constexpr double kStationQuiet = 60.0;
constexpr float kStationRadius = 4.0f;
float g_station_spot[3] = {};
bool g_station_spot_set = false;
double g_station_closed_at = -1e9;
bool near_closed_station(const float p[3]) {
  return g_station_spot_set && now_s() - g_station_closed_at < kStationQuiet &&
         std::hypot(p[0] - g_station_spot[0], p[1] - g_station_spot[1]) < kStationRadius;
}

// A tap on a tracked icon (a tour station, the tour's next waypoint, the horse): walk to the
// thing and interact. The controllers report the place on the ground (a tour station's at its
// ring); the game draws the icon about 2.5 m above it (the next-station diamond in lab r17). A tap
// within 5% of the frame's height of the screen segment from the place to 3 m above it matches.
bool icon_hit(const Pick& req, const float pl[3], float out[3]) {
  static MarkerTarget t[kMaxMarkerSamples];  // all of them: read() keeps no order
  const size_t n = marker_targets_read(t, kMaxMarkerSamples);
  float vp[16], m00;
  if (!n || !view_proj(R.cam, vp, &m00)) return false;
  const float aspect = float(R.rw) / float(R.rh);
  auto screen = [&](float x, float y, float z, float s[2]) {
    const float p[4] = {x, y, z, 1};
    float c[4] = {};
    for (int r = 0; r < 4; ++r)
      for (int k = 0; k < 4; ++k) c[r] += vp[r * 4 + k] * p[k];
    if (c[3] < 1.0f) return false;
    s[0] = (0.5f + 0.5f * c[0] / c[3]) * aspect, s[1] = 0.5f - 0.5f * c[1] / c[3];
    return true;
  };
  const float tap[2] = {req.x * aspect, req.y};
  float best = 0.05f;
  int found = -1;
  for (size_t i = 0; i < n; ++i) {
    const float flat = std::hypot(t[i].x - pl[0], t[i].y - pl[1]);
    float a[2], b[2];
    const float ip[3] = {t[i].x, t[i].y, t[i].z};
    if (flat < 1.5f || flat > 80.0f || near_closed_station(ip) || !screen(t[i].x, t[i].y, t[i].z, a) ||
        !screen(t[i].x, t[i].y, t[i].z + 3.0f, b))
      continue;
    const float ab[2] = {b[0] - a[0], b[1] - a[1]}, at[2] = {tap[0] - a[0], tap[1] - a[1]};
    const float len2 = ab[0] * ab[0] + ab[1] * ab[1];
    float u = len2 > 0 ? (at[0] * ab[0] + at[1] * ab[1]) / len2 : 0;
    u = u < 0 ? 0 : u > 1 ? 1 : u;
    const float d = std::hypot(at[0] - u * ab[0], at[1] - u * ab[1]);
    if (d < best) best = d, found = int(i);
  }
  if (found < 0) return false;
  out[0] = t[found].x, out[1] = t[found].y, out[2] = t[found].z;
  return true;
}

void start(const float p[3], bool interact, float flat, float slope, const Pick& req, const char* what) {
  if (W.active) {
    ACO_LOG("walk: #%u retargeted by #%u", W.seq, req.seq);
    release_driver();
  }
  const double key_up_at = W.key_up_at;
  W = {};
  W.key_up_at = key_up_at;
  W.active = true;
  memcpy(W.target, p, sizeof(W.target));
  W.interact = interact;
  W.seq = req.seq;
  W.start = W.window = W.moved_at = now_s();
  W.best = W.window_best = flat;
  W.parkour = config().touch_walk_parkour;
  float here[3];
  W.start_z = W.level_z = player_pos(here) ? here[2] : p[2];
  W.level_at = W.start;
  W.replan_at = W.start + kReplan;
  W.mouse_x = g_mouse_dx.load();
  W.mouse_y = g_mouse_dy.load();
  g_user_stick.store(false);
  g_active.store(true);
  ACO_LOG("walk: #%u to %s (%.2f, %.2f, %.2f), %.1f m away, slope %.0f%s%s", req.seq, what, p[0], p[1], p[2], flat,
          slope, interact ? ", then interact" : "", W.parkour ? " (parkour)" : "");
  set_status(interact ? "walking (interact)" : "walking", flat);
}

// Accept or refuse a pick; on accept, start walking.
void begin(const PickResult& r, const Pick& req) {
  float pl[3];
  if (!player_pos(pl)) {
    set_status("refused: no player");
    return;
  }
  // A world station's view holds the player until its Close (Q) and ignores the walk's keys: the
  // tap closes the view instead, with the game's own Q. The point was seen through the station's
  // camera, so nothing walks; the next tap does.
  if (station_view()) {
    const bool closing = station_close("a tap");
    ACO_LOG("walk: tap #%u %s", req.seq,
            closing ? "closes the station view (Q) instead of walking" : "dropped: the station view is closing");
    set_status("refused: station view (closing it)");
    return;
  }
  float icon[3];
  if (icon_hit(req, pl, icon)) {
    start(icon, true, std::hypot(icon[0] - pl[0], icon[1] - pl[1]), 0, req, "an icon");
    W.icon = true;
    return;
  }
  if (!r.ok) {
    ACO_LOG("walk: tap #%u refused: %s", req.seq, r.why.c_str());
    set_status("refused: " + r.why);
    return;
  }
  const float dx = r.p[0] - pl[0], dy = r.p[1] - pl[1];
  const float flat = std::hypot(dx, dy);
  const char* refuse = nullptr;
  bool interact = false;
  if (r.dist > kMaxPick) refuse = "too far";
  else if (r.dist < 2.0f) refuse = "too close to the camera";
  else if (flat < 0.8f && std::fabs(r.p[2] - pl[2]) < 2.2f) refuse = "the player";
  else if (r.slope > kMaxSlope) {
    // (Within reach already: the player's own body, the eagle on the arm, the horse.)
    if (flat < kArriveInteract + 0.5f) refuse = "the player";
    // A steep surface: a person, an object, a wall. Close enough, walk up and interact. (An
    // unknown slope, at a depth edge, is walked to without interacting.)
    else if (flat < kInteractReach) interact = true;
    // Farther, the 2-4 pixel cross is coarse: stairs measured 48° at 29 m (lab r19). With parkour
    // a wall (or an upper level's face seen from below) is climbed: the target moves kClimbInto
    // beyond the face, at the hit's height, and is reached on top.
    else if (r.slope > kWall && !config().touch_walk_parkour) refuse = "steep";
  }
  if (refuse) {
    ACO_LOG("walk: tap #%u refused: %s (%.1f m, slope %.0f)", req.seq, refuse, r.dist, r.slope);
    set_status(std::string("refused: ") + refuse);
    return;
  }
  if (interact && near_closed_station(r.p)) {
    interact = false;
    ACO_LOG("walk: tap #%u: no interaction, a station's view ended %.0f s ago %.1f m from there", req.seq,
            now_s() - g_station_closed_at, std::hypot(r.p[0] - g_station_spot[0], r.p[1] - g_station_spot[1]));
  }
  if (config().touch_walk_parkour && !interact && r.slope > kWall && flat > 0.1f) {
    const float into[3] = {r.p[0] + kClimbInto * dx / flat, r.p[1] + kClimbInto * dy / flat, r.p[2]};
    start(into, false, flat + kClimbInto, r.slope, req, "the top of a wall");
    W.climb = true;
    return;
  }
  start(r.p, interact, flat, r.slope, req, "the ground");
}

// The camera during a walk. While the left stick is injected, Odyssey is in gamepad mode and
// ignores mouse look: in the lab (r43) a 280-count drag mid-walk turned the camera 0° (32° when
// standing), and the camera swung behind the walking character instead. So the walk turns the
// phone's drag into the right stick: each frame's mouse motion moves a look target by the game's
// own mouse-look gain (0.115°/count yaw, 0.076°/count pitch, live r43; positive x turns right,
// positive y looks down), and the right stick drives the camera to it, so the camera ends where
// the same drag would put it standing still and stays there for the rest of the walk (the game's
// swing behind the character is held off). Without a drag the right stick is left alone.
// Right stick to turn rate (live, r43, 1 s pushes, yaw and pitch alike): nothing up to 0.3 of
// deflection, then about 120°/s per unit above 0.315 up to 0.8 (59°/s), and 145°/s at full
// (it accelerates). Positive x turns right, positive y looks up.
float stick_for_rate(float rate) {  // deg/s, >= 0
  if (rate < 0.5f) return 0;
  if (rate <= 59.0f) return 0.315f + rate / 120.0f;
  return std::fmin(1.0f, 0.8f + (rate - 59.0f) * (0.2f / 86.0f));
}
int camera_look(const View& cam) {
  const long mx = g_mouse_dx.load(std::memory_order_relaxed), my = g_mouse_dy.load(std::memory_order_relaxed);
  const long dx = mx - W.mouse_x, dy = my - W.mouse_y;
  W.mouse_x = mx, W.mouse_y = my;
  if (!cam.ok) return 0;
  if ((dx || dy) && !W.look) {
    W.look = true;
    W.look_yaw = cam.yaw, W.look_pitch = cam.pitch;
    ACO_LOG("walk: #%u camera follows the drag (right stick)", W.seq);
  }
  if (!W.look) return 0;
  W.look_yaw -= 0.115f * float(dx);
  W.look_yaw -= 360.0f * std::floor((W.look_yaw + 180.0f) / 360.0f);
  W.look_pitch = std::fmax(-60.0f, std::fmin(60.0f, W.look_pitch - 0.076f * float(dy)));
  float ey = W.look_yaw - cam.yaw;
  ey -= 360.0f * std::floor((ey + 180.0f) / 360.0f);
  const float ep = W.look_pitch - cam.pitch;
  // Close the gap at 6 per second (the camera answers about 3 frames late), up to full rate.
  const float sx = std::fabs(ey) < 1.0f ? 0 : stick_for_rate(std::fmin(145.0f, 6.0f * std::fabs(ey)));
  const float sy = std::fabs(ep) < 1.5f ? 0 : stick_for_rate(std::fmin(145.0f, 6.0f * std::fabs(ep)));
  // A target the camera can't reach (pitch at its limit) is taken back to where the camera is.
  if (std::fabs(ep) > 20.0f) W.look_pitch = cam.pitch + (ep > 0 ? 20.0f : -20.0f);
  if (!sx && !sy) return 0;
  return pack_stick(ey > 0 ? -sx : sx, ep > 0 ? sy : -sy);
}

// No engine route: steer straight at the target with the game's keyboard queue (what the engine
// route steers with), else with the XInput stick while the game polls it. False: neither.
bool start_fallback(double t, float dist, const char* engine) {
  const int forced = g_force_driver.load();
  Driver d = Driver::choose;
  if (forced != int(Driver::stick)) {
    odyssey_key_queue::begin();
    if (odyssey_key_queue::set(0, 0)) d = Driver::keys;
    else odyssey_key_queue::stop();
  }
  if (d == Driver::choose && forced != int(Driver::keys) && (xinput_polled() || forced == int(Driver::stick)) && g_pad_hooked)
    d = Driver::stick;
  ACO_LOG("walk: #%u engine %s at %.2f m; %s", W.seq, engine, dist,
          d == Driver::keys    ? "steering with the keyboard queue"
          : d == Driver::stick ? "steering with the stick (the game polls XInput)"
                               : (g_pad_hooked ? "no keyboard queue, and the game isn't polling XInput"
                                               : "no keyboard queue and no stick"));
  if (d == Driver::choose) return false;
  W.driver = d;
  W.best = W.window_best = W.parkour ? INFINITY : dist;
  W.window = W.moved_at = t;
  W.frozen = 0;
  W.stuck = 0;
  return true;
}

void step(const View& cam, bool world, bool cancel) {
  const double t = now_s();
  float pl[3];
  const bool have = player_pos(pl);
  // The interaction waits 0.6 s after arrival: a tour station starts by itself when the player
  // steps into its ring, and E during its narration opens Learn More (lab r18).
  if (W.key_down_at) {
    bool retarget;
    {
      std::lock_guard lk(g_mu);
      retarget = g_request.walk && g_request.seq != W.seq;
    }
    if (cancel || retarget || g_user_stick.load() || movement_keys() || cinematic() || !world ||
        !have || !cam.ok || !camera_near(cam, pl)) {
      W.key_down_at = 0;
      ACO_LOG("walk: #%u interaction cancelled", W.seq);
    } else if (t >= W.key_down_at) {
      W.key_down_at = 0;
      send_key('E', true);
      W.key_up_at = t + 0.15;
      ACO_LOG("walk: #%u interact", W.seq);
    }
  }
  if (W.key_up_at && t >= W.key_up_at) {
    send_key('E', false);
    W.key_up_at = 0;
  }
  if (!W.active) return;
  const float dist = have ? std::hypot(W.target[0] - pl[0], W.target[1] - pl[1]) : std::isfinite(W.best) ? W.best : 0;
  if (cancel) return stop("cancelled", dist);
  if (!config().touch_walk_to) return stop("cancelled: off", dist);
  if (g_user_stick.exchange(false)) return stop("cancelled: stick", dist);
  if (movement_keys()) return stop("cancelled: keys", dist);
  if (have && cam.ok && !camera_near(cam, pl)) return stop("cancelled: camera away (map, station, cinematic)", dist);
  if (cinematic()) return stop("cancelled: cinematic (a conversation or cutscene)", dist);
  if (!have || !world) return stop("cancelled: not in the world", dist);
  if (t - W.start > kTimeout) return stop("timed out", dist);
  if (W.parkour) {
    // Off a route (the keys or the stick steer straight), never chase a fall: below both ends of
    // the walk is a drop, a cliff or water. Above both by far, she is climbing something other
    // than the target. (A navmesh route may dip into a valley; it is left to its corners.)
    const float low = std::fmin(W.start_z, W.target[2]), high = std::fmax(W.start_z, W.target[2]);
    if (W.driver != Driver::engine && pl[2] < low - kFallGuard)
      return stop("stopped: fell below the start and the target", dist);
    if (W.driver != Driver::engine && pl[2] > high + (W.climb ? kRiseGuardWall : kRiseGuard))
      return stop("stopped: climbed past the target", dist);
    if (t - W.level_at >= 0.5) {
      W.level = std::fabs(pl[2] - W.level_z) < 0.15f;
      W.level_z = pl[2];
      W.level_at = t;
    }
  }
  // The player's locomotion mode (world/climb.h, Human +0x2b8): 1 on the ground, 2 on a wall, 0 in
  // between (a leap, a perch, a mantle, a fall). `climbing()` holds from 2 through 0 until 1.
  // Unread (-1: the checks failed), her height holding still for 0.5 s stands in for the ground.
  const int mode = W.parkour ? climb_mode() : -1;
  const bool grounded = mode >= 0 ? mode == 1 : W.level;
  const bool climbing_now = mode >= 0 ? climbing() : !W.level;
  using odyssey_navigation::State;
  const int forced = g_force_driver.load();
  if (W.driver == Driver::choose) {
    // A tapped wall goes straight at the face on the keys: its target (1 m beyond the face, at the
    // hit's height) is inside the building, and the navmesh routed there through the door and up
    // the workshop's scaffolding instead of up the wall (live r60, Phidias's workshop).
    const bool wall = W.climb && !W.replans;
    const bool engine = !forced && !wall && odyssey_navigation::start(W.seq, W.target, find_player(), W.parkour);
    if (engine) {
      W.driver = Driver::engine;
      ACO_LOG("walk: #%u requested engine navigation", W.seq);
    } else if (!start_fallback(t, dist, forced ? "skipped (lab)" : wall ? "skipped (a wall: straight at it)" : "not started")) {
      return stop("refused: no way to steer", dist);
    }
  }
  const State native = W.driver == Driver::engine ? odyssey_navigation::state(W.seq) : State::unavailable;
  if (native == State::cancelled) return stop("cancelled: engine", dist);
  // A tapped wall's target is kClimbInto beyond the face: on top, within that much more counts.
  const float arrive = W.climb ? kArrive + kClimbInto : W.interact && !W.icon ? kArriveInteract : kArrive;
  const bool final_leg = native == State::unavailable || native == State::approaching || native == State::finished;
  // A tapped wall is reached on top of it (on the ground there), at any height above the hit.
  // (And above where the walk began, so the wall's foot never counts.) Perched on the wall's top
  // (mode 0 with her height steady for 0.5 s) counts too: on a terrace's balustrade she stayed in
  // mode 0 for 5 s at the top and the walk ended as stuck (live r64).
  const bool on_top = grounded || (mode == 0 && W.level && pl[2] > W.target[2] + 0.5f);
  const bool level_ok = W.climb ? pl[2] > W.target[2] - 1.0f && pl[2] > W.start_z + 0.5f && on_top
                                : std::fabs(W.target[2] - pl[2]) < 2.2f;
  if (final_leg && dist < arrive && level_ok) {
    if (W.interact) W.key_down_at = t + 0.6;
    return stop(W.interact ? "arrived, interacting" : "arrived", dist);
  }
  if (W.driver == Driver::engine && (native == State::unavailable || native == State::finished)) {
    release_driver();
    if (!start_fallback(t, dist, native == State::unavailable ? "unavailable" : "finished"))
      return stop("refused: no way to steer", dist);
  }
  if (W.driver != Driver::engine && dist < kArrive) {
    // Parkour: under the target she keeps pushing (she climbs the face); above an ordinary
    // target, she stops. A tapped wall's top is reached by the arrival test above once she
    // stands still on it.
    if (!W.parkour || (!W.climb && pl[2] > W.target[2])) return stop("stuck: target on another level", dist);
  }
  // Parkour on the keys: once on the target's level and steady, ask the navmesh again (a roof's
  // own mesh, the street beyond a wall), at most kMaxReplans times.
  if (W.parkour && W.driver != Driver::engine && !forced && t >= W.replan_at && W.replans < kMaxReplans &&
      dist > 3.0f && grounded && std::fabs(pl[2] - W.target[2]) < 1.5f) {
    ++W.replans;
    W.replan_at = t + kReplan;
    ACO_LOG("walk: #%u on the target's level at %.2f m: planning again (%d)", W.seq, dist, W.replans);
    release_driver();
    W.driver = Driver::choose;
    set_status(W.interact ? "walking (interact)" : "walking", dist);
    return;
  }
  // Progress: a window without kStuckProgress of it is stuck. First jump (a low wall, a step),
  // then give up.
  // With parkour, height still to gain counts too, so a climb up a face is progress.
  const float remaining = W.parkour ? std::hypot(dist, std::fmax(0.0f, W.target[2] - 1.0f - pl[2])) : dist;
  if (remaining < W.best) W.best = remaining;
  // The paused game. Its pause menu reads as `menu` to the screen detector, which ends the walk
  // through `world` above, so a position that doesn't change is no evidence of a pause while the
  // context is known: the walk is blocked (dev.28 took 0.5 s of it for a pause, and every tap at
  // Perikles's Residence on the person's phone stopped that way when the stick moved nothing).
  // Without a known context, 10 frames and 0.5 s of a bit-identical position under a pushed stick
  // is still taken for a pause (a menu over the world, which the stick and A would navigate).
  std::string ctx;
  const bool ctx_known = quiver_touch_context_said(&ctx) && !ctx.empty();
  if (native == State::pending) {
    W.frozen = 0;
    W.moved_at = t;
  } else if (!memcmp(pl, W.last_pos, sizeof(pl))) {
    ++W.frozen;
    if (W.driver != Driver::engine && !ctx_known && W.frozen >= 10 && t - W.moved_at > 0.5)
      return stop("cancelled: the game is paused", dist);
    if (W.driver != Driver::engine && t - W.moved_at > 3.0)
      return stop(W.driver == Driver::keys ? "cancelled: no movement from the keys" : "cancelled: no movement from the stick",
                  dist);
    if (W.driver == Driver::engine && t - W.moved_at > 5.0)
      return stop("cancelled: no movement from engine", dist);
  } else {
    W.frozen = 0;
    W.moved_at = t;
    memcpy(W.last_pos, pl, sizeof(pl));
  }
  if (W.driver == Driver::engine) {
    set_status(W.interact ? "walking (interact)" : "walking", dist);
    return;
  }
  if (t - W.window > kStuckWindow) {
    if (W.window_best - W.best < kStuckProgress) {
      if (++W.stuck >= (W.parkour ? 4 : 3)) return stop(W.parkour && climbing_now ? "stuck while climbing" : "stuck", dist);
      // While she moves (against a wall), or frozen while the detector says the world: a frozen
      // picture with no context may be a screen the detector missed, where A or Space would press
      // something. Odyssey stops her dead against a waist-high wall (a planter: no slide, the
      // position bit-identical; touch-dt r57), so moving alone never jumped there.
      // With parkour on the keys Shift is held already (Shift+W climbs), and on the keyboard Space
      // is Dodge (Options > Controls, live aegis-touch2 r53), which rolls her away from the wall.
      const bool world = ctx_known && ctx.compare(0, 7, "explore") == 0;
      if (W.parkour && W.driver == Driver::keys) {
        ACO_LOG("walk: #%u no progress at %.2f m (%s, mode %d)", W.seq, dist, climbing_now ? "climbing" : "on foot", mode);
      } else if (t - W.moved_at < 0.3 || world) {
        W.jump_until = t + 0.4;
        ACO_LOG("walk: #%u no progress at %.2f m: jumping", W.seq, dist);
      }
    } else {
      W.stuck = 0;
    }
    W.window = t;
    W.window_best = W.best;
  }
  // The direction to the target in the camera's frame (the game moves relative to it).
  float fx = std::cos(cam.yaw / kDeg), fy = std::sin(cam.yaw / kDeg);
  float dx = (W.target[0] - pl[0]) / dist, dy = (W.target[1] - pl[1]) / dist;
  float forward = dx * fx + dy * fy, right = dx * fy - dy * fx;
  if (W.driver == Driver::keys) {
    // As the engine route: the keyboard's nearest octant, recomputed every frame, so a drag turns
    // the camera as normal mouse look. Focus loss cancels, as for the engine route.
    if (odyssey_key_queue::interrupted()) return stop("cancelled: the game lost focus", dist);
    // Parkour: the climb key is held (Odyssey free-runs and climbs what she runs into), except
    // for the last few metres on the target's own level. Not for a tapped wall: there W alone
    // walks into the face and stops (live r63, as r55).
    const bool close_in = !W.climb && dist < kSlowDown && std::fabs(W.target[2] - pl[2]) < 1.5f;
    unsigned modifiers = W.parkour && !close_in ? odyssey_key_queue::kParkourUp : 0;
    // On a wall above a target lower than where the walk began (the street from a roof: she hangs
    // from its edge), Climb down (C) held with no direction takes her down the face (C held 2-2.5 s
    // reached the ground from a wall, live r55). A target on the start's level beyond a wall is
    // reached over it, so C isn't used there.
    const bool descend = W.parkour && !W.climb && mode == 2 && W.target[2] < W.start_z - 1.5f &&
                         pl[2] > W.target[2] + 1.5f;
    if (descend != W.descending) {
      W.descending = descend;
      ACO_LOG("walk: #%u %s, %.2f m above the target", W.seq,
              descend ? "on a wall above a lower target: climbing down (C)" : "climbing down ended", pl[2] - W.target[2]);
    }
    if (descend) right = forward = 0, modifiers = odyssey_key_queue::kParkourDown;
    // On a wall, unless the target is well below her (and on a tapped wall until she stands on top),
    // W climbs and mantles over a ledge (live r55); the target's ground direction shimmied her along
    // the face (live r59) or left her hanging on the parapet (r62).
    else if (W.parkour && mode == 2 && (W.climb || W.target[2] > pl[2] - 1.0f))
      right = 0, forward = 1, modifiers = odyssey_key_queue::kParkourUp;
    if (!odyssey_key_queue::set(right, forward, !W.parkour && t < W.jump_until, modifiers)) {
      odyssey_key_queue::stop();
      if (!xinput_polled() || g_force_driver.load() == int(Driver::keys)) return stop("refused: keyboard queue lost", dist);
      W.driver = Driver::stick;
      ACO_LOG("walk: #%u keyboard queue lost; using the stick", W.seq);
    } else {
      set_status(W.interact ? "walking (interact)" : "walking", dist);
      return;
    }
  }
  float mag = dist > kSlowDown ? 1.0f : 0.45f + 0.55f * (dist - kArrive) / (kSlowDown - kArrive);
  set_stick(right * mag, forward * mag);
  g_rstick.store(camera_look(cam));
  g_buttons.store(t < W.jump_until ? 0x1000 : 0);  // A: jump / climb
  g_inject.store(true);
  set_status(W.interact ? "walking (interact)" : "walking", dist);
}

// ---- marker -------------------------------------------------------------------------------------
// A gold beam with a pulsing ring on the ground at the target, like the tour's station beams, drawn
// over the finished frame (after the HUD) at Present.
constexpr char kMarkerVs[] = R"(
cbuffer C : register(b0) {
  row_major float4x4 vp;
  float4 target;  // xyz, w = time (s)
  float4 params;  // x = m00, y = pixel width in NDC, z = colour scale, w = unused
};
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; nointerpolation uint kind : KIND; };
V main(uint id : SV_VertexID) {
  const float2 corners[6] = {float2(0,0), float2(1,0), float2(0,1), float2(0,1), float2(1,0), float2(1,1)};
  float2 c = corners[id % 6];
  V o;
  o.uv = c;
  o.kind = id / 6;
  if (o.kind == 0) {  // ground ring, 0.8 m radius
    float3 p = target.xyz + float3((c.x * 2 - 1) * 0.8, (c.y * 2 - 1) * 0.8, 0.08);
    o.pos = mul(vp, float4(p, 1));
  } else {            // beam, 3.5 m tall, 0.3 m wide (at least 4 pixels)
    float4 b = mul(vp, float4(target.xyz, 1));
    float4 t = mul(vp, float4(target.xyz + float3(0, 0, 3.5), 1));
    float4 q = lerp(b, t, c.y);
    float half_w = max(params.x * 0.15, params.y * 2.0 * q.w);
    q.x += (c.x * 2 - 1) * half_w;
    o.pos = q;
  }
  if (o.pos.w < 0.2) o.pos = float4(0, 0, -1, 1);  // behind the camera
  return o;
}
)";
constexpr char kMarkerPs[] = R"(
cbuffer C : register(b0) {
  row_major float4x4 vp;
  float4 target;
  float4 params;
};
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; nointerpolation uint kind : KIND; };
float4 main(V i) : SV_Target {
  const float3 gold = float3(1.0, 0.72, 0.25);
  float pulse = 0.5 + 0.5 * sin(target.w * 4.0);
  float a;
  if (i.kind == 0) {
    float r = length(i.uv * 2 - 1);
    float ring = smoothstep(0.55 + 0.2 * pulse, 0.65 + 0.2 * pulse, r) * (1 - smoothstep(0.78 + 0.2 * pulse, 0.88 + 0.2 * pulse, r));
    float centre = 1 - smoothstep(0.1, 0.16, r);
    a = max(ring * (1 - 0.6 * pulse), centre) * 0.9;
  } else {
    float x = abs(i.uv.x * 2 - 1);
    float core = pow(saturate(1 - x), 3) + 0.6 * (1 - smoothstep(0.0, 0.2, x));
    a = saturate(core) * (1 - i.uv.y) * (0.55 + 0.25 * pulse);
  }
  return float4(gold * params.z * a, a);
}
)";

struct Gfx {
  bool failed = false;
  ID3D11VertexShader* vs = nullptr;
  ID3D11PixelShader* ps = nullptr;
  ID3D11Buffer* cb = nullptr;
  ID3D11BlendState* blend = nullptr;
  ID3D11RasterizerState* rs = nullptr;
  ID3DDeviceContextState* state = nullptr;
  ID3D11Texture2D* rtv_tex = nullptr;  // identity of the cached view
  ID3D11RenderTargetView* rtv = nullptr;
} G;

struct MarkerCb {
  float vp[16];
  float target[4];
  float params[4];
};

bool marker_objects(ID3D11Device* dev) {
  if (G.failed) return false;
  if (G.state) return true;
  G.failed = true;
  ID3D11Device1* dev1 = nullptr;
  if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device1), reinterpret_cast<void**>(&dev1)))) return false;
  D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel();
  HRESULT hr = dev1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr, &G.state);
  dev1->Release();
  if (FAILED(hr)) return false;
  ID3DBlob* vs = kernels::compile_code(kMarkerVs, sizeof(kMarkerVs) - 1, "aegis_walk_vs.hlsl", "vs_5_0");
  ID3DBlob* ps = kernels::compile_code(kMarkerPs, sizeof(kMarkerPs) - 1, "aegis_walk_ps.hlsl", "ps_5_0");
  if (vs) dev->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &G.vs);
  if (ps) dev->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &G.ps);
  if (vs) vs->Release();
  if (ps) ps->Release();
  D3D11_BUFFER_DESC bd{};
  bd.ByteWidth = sizeof(MarkerCb);
  bd.Usage = D3D11_USAGE_DYNAMIC;
  bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  dev->CreateBuffer(&bd, nullptr, &G.cb);
  D3D11_BLEND_DESC b{};
  b.RenderTarget[0].BlendEnable = TRUE;
  b.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;  // premultiplied
  b.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
  b.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
  b.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
  b.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
  b.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
  b.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  dev->CreateBlendState(&b, &G.blend);
  D3D11_RASTERIZER_DESC r{};
  r.FillMode = D3D11_FILL_SOLID;
  r.CullMode = D3D11_CULL_NONE;
  r.DepthClipEnable = FALSE;
  dev->CreateRasterizerState(&r, &G.rs);
  if (!G.vs || !G.ps || !G.cb || !G.blend || !G.rs) {
    ACO_LOG("walk: marker objects failed; no marker");
    return false;
  }
  G.failed = false;
  return true;
}

DXGI_FORMAT typed(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return f;
  }
}

void draw_marker(IDXGISwapChain* sc, ID3D11Device* dev, ID3D11DeviceContext* imm, const FgCamera& cam) {
  if (!marker_objects(dev)) return;
  MarkerCb cb{};
  float m00 = 1;
  if (!view_proj(cam, cb.vp, &m00)) return;
  // What the game renders into (with Frame Generation, the proxy back buffer it presents from).
  ID3D11Texture2D* bb = nullptr;
  if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb))) || !bb) return;
  D3D11_TEXTURE2D_DESC d;
  bb->GetDesc(&d);
  if (bb != G.rtv_tex || !G.rtv) {
    if (G.rtv) G.rtv->Release();
    G.rtv = nullptr;
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    rd.Format = typed(d.Format);
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    if (FAILED(dev->CreateRenderTargetView(bb, &rd, &G.rtv))) G.rtv = nullptr;
    G.rtv_tex = bb;  // identity only
  }
  if (!G.rtv) {
    bb->Release();
    return;
  }
  memcpy(cb.target, W.target, 12);
  cb.target[3] = float(std::fmod(now_s(), 1000.0));
  cb.params[0] = m00;
  cb.params[1] = 2.0f / float(d.Width);
  cb.params[2] = d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || d.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS ? 2.5f : 1.0f;
  ID3D11DeviceContext1* imm1 = nullptr;
  if (FAILED(imm->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&imm1)))) {
    bb->Release();
    return;
  }
  ID3D10Multithread* mt = nullptr;
  if (FAILED(imm->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(&mt)))) mt = nullptr;
  if (mt) mt->Enter();
  ++g_ctx_gate_exempt;
  ID3DDeviceContextState* prev = nullptr;
  imm1->SwapDeviceContextState(G.state, &prev);
  D3D11_MAPPED_SUBRESOURCE m{};
  if (SUCCEEDED(imm->Map(G.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
    memcpy(m.pData, &cb, sizeof(cb));
    imm->Unmap(G.cb, 0);
    D3D11_VIEWPORT vp{0, 0, float(d.Width), float(d.Height), 0, 1};
    imm->RSSetViewports(1, &vp);
    imm->RSSetState(G.rs);
    imm->OMSetRenderTargets(1, &G.rtv, nullptr);
    imm->OMSetBlendState(G.blend, nullptr, 0xffffffff);
    imm->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    imm->VSSetShader(G.vs, nullptr, 0);
    imm->VSSetConstantBuffers(0, 1, &G.cb);
    imm->PSSetShader(G.ps, nullptr, 0);
    imm->PSSetConstantBuffers(0, 1, &G.cb);
    imm->Draw(12, 0);
    ID3D11RenderTargetView* none = nullptr;
    imm->OMSetRenderTargets(1, &none, nullptr);
  }
  imm1->SwapDeviceContextState(prev, nullptr);
  if (prev) prev->Release();
  --g_ctx_gate_exempt;
  if (mt) {
    mt->Leave();
    mt->Release();
  }
  imm1->Release();
  bb->Release();
}

// ---- touch --------------------------------------------------------------------------------------
// The world is in view: the player entity resolves and the camera is near it. When the touch
// layout's contexts are said (by Aegis), they must include "explore".
bool in_explore(const View& cam) {
  std::string ctx;
  if (quiver_touch_context_said(&ctx) && !ctx.empty() && ctx.find("explore") == std::string::npos) return false;
  float pl[3];
  return cam.ok && player_pos(pl) && camera_near(cam, pl);
}

unsigned request(float x, float y, bool walk) {
  // Side by side: a tap on either half is a point of that eye's (nearly identical) image.
  if (stereo_active()) x = x < 0.5f ? 2 * x : 2 * x - 1;
  std::lock_guard lk(g_mu);
  g_request = {x, y, ++g_request_seq, walk};
  return g_request.seq;
}

// An already submitted GPU readback may complete after menu entry, manual input
// or a new tap. Invalidate the walk without disturbing diagnostic depth picks.
void check_pending_walk(bool world, bool cancel) {
  std::lock_guard lk(g_mu);
  if (!g_request.walk || (g_request.seq == g_done_seq && !(R.pending && R.req.seq == g_request.seq))) return;
  const char* why = nullptr;
  if (cancel) why = "cancelled";
  else if (cinematic()) why = "refused: cinematic";
  else if (!world) why = "refused: not in the world";
  else if (g_stick_held.load() || movement_keys()) why = "cancelled: manual input";
  if (!why) return;
  g_request.walk = false;
  g_last_pick = {};
  g_last_pick.why = why;
  g_done_seq = g_last_pick_seq = g_request.seq;
  g_status = why;
  g_status_dist = 0;
  g_status_driver = Driver::choose;
  ACO_LOG("walk: tap #%u %s", g_request.seq, why);
}

// Held keys for the explore layer's buttons. A phone button's press lasts as long as the finger,
// so actions that Odyssey 1.5.6 takes only on a held key get a fixed hold here, through the same
// SendInput path as the walk's keys. One hold at a time: presses during a hold are dropped.
//  - The torch (`dt.torch`, Torch): toggled by a held T (Customize Controls > Torch); a tap of T is
//    Switch Melee. In the lab's Discovery Tour (touch-dt r25, 30 fps) holds of 300 and 500 ms did
//    nothing and 800 ms toggled it, so T is held for 1 s.
//  - Meditation (`dt.meditate`, Meditate): a held M (Customize Controls > Meditate); a tap of M is
//    the map. In the lab's Discovery Tour (touch-dt r30, 30 fps) a 500 ms hold opened the map and
//    holds of 650 ms to 6 s meditated, so M is held for 1 s. Only from explore, since M opens or
//    closes the map elsewhere. The screen detector is told, so the sky shot reads `meditate`.
std::atomic<bool> g_hold_busy{false};
bool hold_key(WORD vk, DWORD ms, const char* what) {
  if (g_hold_busy.exchange(true)) return false;
  ACO_LOG("walk: %s (%c held %lu ms)", what, char(vk), (unsigned long)ms);
  std::thread([vk, ms] {
    send_key(vk, true);
    Sleep(ms);
    send_key(vk, false);
    g_hold_busy = false;
  }).detach();
  return true;
}

bool on_touch(const char* id, int phase, float, float x, float y) {
  if (!strcmp(id, "dt.torch")) {
    if (phase == 1) hold_key('T', 1000, "torch");
    return true;
  }
  if (!strcmp(id, "dt.meditate")) {
    if (phase != 1) return true;
    std::string ctx;
    if (quiver_touch_context_said(&ctx) && !ctx.empty() && ctx.find("explore") == std::string::npos)
      ACO_LOG("walk: meditate refused: not in the world (%s)", ctx.c_str());
    else if (hold_key('M', 1000, "meditate"))
      screen_expect_meditation();
    return true;
  }
  if (strcmp(id, "dt.walk_to") && strcmp(id, "dt.walk_here")) return false;
  if (!config().touch_walk_to) return false;
  if (phase == 1 && x >= 0 && y >= 0 && x <= 1 && y <= 1) {
    ACO_LOG("walk: touch %s at (%.3f, %.3f)", id, x, y);
    request(x, y, true);
  }
  return true;
}

}  // namespace

void walk_tool(const char* action) { on_touch(action, 1, 0, -1, -1); }

namespace {
// ---- lab helpers ---------------------------------------------------------------------------------
std::string num(float v) {
  char b[32];
  snprintf(b, sizeof(b), "%.3f", v);
  return b;
}
std::string vec(const float* v) { return "[" + num(v[0]) + "," + num(v[1]) + "," + num(v[2]) + "]"; }

View current_view(uint64_t* age_out = nullptr) {
  ID3D11Texture2D* depth = nullptr;
  uint32_t w, h;
  FgCamera cam;
  uint64_t age;
  if (!upscaler_pick_source(&depth, &w, &h, &cam, &age)) return {};
  depth->Release();
  if (age_out) *age_out = age;
  return view_of(cam);
}

std::string pick_json(const PickResult& r) {
  if (!r.ok) return "{\"ok\":false,\"why\":" + json_str(r.why) + "}";
  return "{\"ok\":true,\"point\":" + vec(r.p) + ",\"dist\":" + num(r.dist) + ",\"slope\":" + num(r.slope) + "}";
}

std::string status_json() {
  std::lock_guard lk(g_mu);
  std::string s = "{\"status\":" + json_str(g_status) + ",\"dist\":" + num(g_status_dist);
  if (g_status.rfind("walking", 0) == 0) s += ",\"target\":" + vec(g_status_target);
  if (g_status_driver != Driver::choose)
    s += std::string(",\"backend\":\"") + driver_name(g_status_driver) + "\"";
  return s + "}";
}

unsigned g_world_frames = 0;  // consecutive frames in the world (present thread)

}  // namespace

bool walk_active() { return g_active.load(); }

bool walk_input_interrupts_navigation() {
  return g_user_stick.load() || g_stick_held.load() || g_cancel_request.load() || movement_keys();
}

void walk_init() {
  if (title::origins) return;
  quiver_touch_on_action(on_touch);
  if (!lab_active()) return;
  odyssey_navigation::register_lab();
  lab_verb("where", [](const std::vector<std::string>&, bool& ok) -> std::string {
    uint64_t age = 0;
    View v = current_view(&age);
    if (!v.ok) return lab_error(ok, "no camera yet");
    std::string s = "{";
    float pl[3], yaw;
    if (player_pos(pl, &yaw)) s += "\"player\":" + vec(pl) + ",\"yaw\":" + num(yaw) + ",";
    return s + "\"camera\":{\"pos\":" + vec(v.pos) + ",\"yaw\":" + num(v.yaw) + ",\"pitch\":" + num(v.pitch) +
           ",\"age\":" + std::to_string(age) + "}}";
  });
  // pick <x> <y>: the ground under a point of the frame, without walking.
  // walk_to <x> <y>: as a phone's tap (fractions of the presented frame). walk: the status.
  for (const char* verb : {"pick", "walk_to"}) {
    const bool walk = verb[0] == 'w';
    lab_verb(verb, [walk](const std::vector<std::string>& a, bool& ok) -> std::string {
      if (a.size() < 2) return lab_error(ok, "<x> <y> (fractions of the frame)");
      const unsigned seq = request(float(atof(a[0].c_str())), float(atof(a[1].c_str())), walk);
      for (int i = 0; i < 100; ++i) {
        wait_presents(1, 2000);
        std::lock_guard lk(g_mu);
        if (g_request.seq != seq) return lab_error(ok, "superseded by a newer request");
        if (g_last_pick_seq == seq) {
          std::string s = pick_json(g_last_pick);
          if (walk) s = "{\"pick\":" + s + ",\"walk\":" + json_str(g_status) + "}";
          return s;
        }
      }
      return lab_error(ok, "no pick result");
    });
  }
  lab_verb("walk", [](const std::vector<std::string>&, bool&) { return status_json(); });
  // walk_driver [auto|keys|stick]: skip the engine route and use a fallback (the next walk on),
  // and report whether the game is polling XInput.
  lab_verb("walk_driver", [](const std::vector<std::string>& a, bool& ok) -> std::string {
    if (!a.empty()) {
      if (a[0] == "auto") g_force_driver.store(0);
      else if (a[0] == "keys") g_force_driver.store(int(Driver::keys));
      else if (a[0] == "stick") g_force_driver.store(int(Driver::stick));
      else return lab_error(ok, "walk_driver [auto|keys|stick]");
    }
    const int f = g_force_driver.load();
    return std::string("{\"forced\":\"") + (f ? driver_name(Driver(f)) : "auto") + "\",\"xinput_polled\":" +
           (xinput_polled() ? "true" : "false") + ",\"polls\":" + std::to_string(g_polls.load()) + "}";
  });
  // walk_at <x> <y> <z>: walk to a world point (no pick), as a tap on the ground there.
  lab_verb("walk_at", [](const std::vector<std::string>& a, bool& ok) -> std::string {
    if (a.size() < 3) return lab_error(ok, "walk_at <x> <y> <z>");
    for (int i = 0; i < 3; ++i) g_walk_at_p[i] = float(atof(a[i].c_str()));
    g_walk_at.store(true);
    wait_presents(2, 2000);
    return status_json();
  });
  // mouse: raw-input mouse motion seen so far (events, summed x and y).
  lab_verb("mouse", [](const std::vector<std::string>&, bool&) -> std::string {
    return "{\"events\":" + std::to_string(g_mouse_events.load()) + ",\"dx\":" + std::to_string(g_mouse_dx.load()) +
           ",\"dy\":" + std::to_string(g_mouse_dy.load()) + "}";
  });
  // icons: tracked icon positions and where they are on screen (fractions of the frame).
  lab_verb("icons", [](const std::vector<std::string>&, bool& ok) -> std::string {
    ID3D11Texture2D* depth = nullptr;
    uint32_t w, h;
    FgCamera cam;
    uint64_t age;
    if (!upscaler_pick_source(&depth, &w, &h, &cam, &age)) return lab_error(ok, "no camera");
    depth->Release();
    static MarkerTarget t[kMaxMarkerSamples];  // all of them: read() keeps no order
    const size_t n = marker_targets_read(t, kMaxMarkerSamples);
    float vp[16], m00;
    if (!view_proj(cam, vp, &m00)) return lab_error(ok, "no matrix");
    std::string s = "[";
    for (size_t i = 0; i < n; ++i) {
      const float p[4] = {t[i].x, t[i].y, t[i].z, 1};
      float c[4] = {};
      for (int r = 0; r < 4; ++r)
        for (int k = 0; k < 4; ++k) c[r] += vp[r * 4 + k] * p[k];
      const float sc[3] = {0.5f + 0.5f * c[0] / c[3], 0.5f - 0.5f * c[1] / c[3], c[3]};
      s += std::string(i ? "," : "") + "{\"pos\":" + vec(p) + ",\"screen\":" + vec(sc) + "}";
    }
    return s + "]";
  });
  lab_verb("walk_cancel", [](const std::vector<std::string>&, bool&) {
    g_cancel_request.store(true);
    wait_presents(2, 2000);
    return status_json();
  });
  // stick <x> <y> <ms> [buttons hex] [rx ry]: injects the left stick (and pad buttons, and the
  // right stick) for a while.
  lab_verb("stick", [](const std::vector<std::string>& a, bool& ok) -> std::string {
    if (a.size() < 3) return lab_error(ok, "stick <x> <y> <ms> [buttons] [rx ry]");
    if (!g_pad_hooked) return lab_error(ok, "stick not hooked");
    if (g_active.load()) return lab_error(ok, "walking");
    unsigned before = g_polls.load();
    set_stick(float(atof(a[0].c_str())), float(atof(a[1].c_str())));
    g_buttons.store(a.size() > 3 ? WORD(strtoul(a[3].c_str(), nullptr, 16)) : 0);
    if (a.size() > 5) g_rstick.store(pack_stick(float(atof(a[4].c_str())), float(atof(a[5].c_str()))));
    g_inject.store(true);
    Sleep(DWORD(atoi(a[2].c_str())));
    g_inject.store(false);
    g_buttons.store(0);
    g_rstick.store(0);
    return "{\"polls\":" + std::to_string(g_polls.load() - before) + "}";
  });
  // mem <memtool command>: core/memtool.h, answered with the log lines it wrote.
  lab_verb("mem", [](const std::vector<std::string>& a, bool&) -> std::string {
    std::string line;
    for (auto& s : a) line += (line.empty() ? "" : " ") + s;
    std::wstring path = out_dir() + L"\\" + title::log;
    FILE* f = _wfopen(path.c_str(), L"rb");
    long before = 0;
    if (f) {
      fseek(f, 0, SEEK_END);
      before = ftell(f);
      fclose(f);
    }
    memtool_run(line.c_str());
    std::string out;
    f = _wfopen(path.c_str(), L"rb");
    if (f) {
      fseek(f, before, SEEK_SET);
      char buf[4096];
      size_t n;
      while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && out.size() < 60000) out.append(buf, n);
      fclose(f);
    }
    return json_str(out);
  });
}

void walk_on_present(IDXGISwapChain* sc) {
  if (title::origins) return;
  marker_targets_also(config().touch_walk_to);
  if (!config().touch_walk_to) {
    odyssey_navigation::camera(0, false);
    g_cancel_request.store(false);
    check_pending_walk(false, true);
    if (W.active) stop("cancelled: off", W.best);
    W.key_down_at = 0;
    if (W.key_up_at) {
      send_key('E', false);
      W.key_up_at = 0;
    }
    return;
  }
  install_pad_hook();
  install_mouse_hook();
  note_polls();
  ID3D11Device* dev = nullptr;
  if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) || !dev) {
    odyssey_navigation::camera(0, false);
    if (W.active) stop("cancelled: no render device", W.best);
    return;
  }
  ID3D11DeviceContext* imm = nullptr;
  dev->GetImmediateContext(&imm);

  uint64_t age = 99;
  FgCamera cam;
  {
    ID3D11Texture2D* depth = nullptr;
    uint32_t w, h;
    if (upscaler_pick_source(&depth, &w, &h, &cam, &age)) depth->Release();
    else cam.valid = false;
  }
  const View view = view_of(cam);
  // The world is being rendered (the upscaler's job is this frame's or the last) and in view.
  const bool world = age <= 2 && in_explore(view);
  g_world_frames = world ? g_world_frames + 1 : 0;
  static bool reported = false;
  if (lab_active() && reported != (g_world_frames > 30)) {
    reported = g_world_frames > 30;
    lab_state(reported ? "in-world" : "menu");
  }

  bars_update(sc, dev, imm);
  const bool cancel = g_cancel_request.exchange(false);
  check_pending_walk(world, cancel);
  Pick req;
  {
    std::lock_guard lk(g_mu);
    req = g_request;
  }
  PickResult res;
  if (read_pick(imm, &res)) {
    ACO_LOG("walk: pick #%u at (%d,%d) of %ux%u: %s", R.req.seq, R.cx, R.cy, R.rw, R.rh, pick_json(res).c_str());
    if (R.req.seq == req.seq && (!R.req.walk || req.walk)) {
      if (R.req.walk) begin(res, R.req);
      std::lock_guard lk(g_mu);
      g_last_pick = res;
      g_last_pick_seq = R.req.seq;
    }
  }
  if (req.seq != g_done_seq && !R.pending && issue_pick(dev, imm, req)) g_done_seq = req.seq;

  if (g_walk_at.exchange(false)) {
    float pl[3];
    if (world && player_pos(pl)) {
      Pick req;
      {
        std::lock_guard lk(g_mu);
        req.seq = ++g_request_seq;
        g_request = req;  // taken: no pick for it
      }
      g_done_seq = req.seq;
      start(g_walk_at_p, false, std::hypot(g_walk_at_p[0] - pl[0], g_walk_at_p[1] - pl[1]), 0, req, "a lab point");
    } else {
      set_status("refused: not in the world");
    }
  }
  {
    static bool was = false;
    const bool in_view = station_view();
    float pl[3];
    if (in_view && !was && player_pos(pl)) memcpy(g_station_spot, pl, sizeof(pl)), g_station_spot_set = true;
    if (!in_view && was) g_station_closed_at = now_s();
    was = in_view;
  }
  odyssey_navigation::camera(view.yaw, world && !cinematic() && !cancel);
  step(view, world, cancel);
  if (W.active && cam.valid && !stereo_active() && !cinematic()) draw_marker(sc, dev, imm, cam);
  imm->Release();
  dev->Release();
}

}  // namespace aco

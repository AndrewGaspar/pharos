#include "world/map_touch.h"

#include <windows.h>
#include <d3d11.h>

#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/config.h"
#include "core/d3d11_title.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/quiver.h"
#include "dlss/upscaler.h"
#include "fg/camera.h"
#include "world/fov_touch.h"
#include "world/menus_ext.h"

namespace aco {
namespace {

// ---- Odyssey 1.5.6 (RVAs; docs/TOUCH.md, "The map", has how each was found) ---------------------
// WorldMapManager (TypeInfo "WorldMapManager", size 0x230, vtable 0x44534a0). The static pointer
// at 0x5b06428 is its one instance. +0x38 is a handle whose first qword is the map camera's
// target, an Entity: the camera sits straight above its position (+0x50), looking down. +0x88 and
// +0x8c are the camera's lowest and highest height (1100 and 9200, set by the constructor). The
// wheel picks one of 11 steps t = 0, 0.1 .. 1 and the camera height is
// lerp(min + 76.745, max + 1, t), so with min == max the height follows them at once.
constexpr uintptr_t kMgrPtrRva = 0x5b06428, kMgrVtRva = 0x44534a0;
constexpr uintptr_t kMgrTarget = 0x38, kMgrMinH = 0x88, kMgrMaxH = 0x8c;
constexpr uintptr_t kMgrCtorSigRva = 0x2f4edf0;  // mov dword [rcx+0x88], 1100.0; mov dword [rcx+0x8c], 9200.0
constexpr uint8_t kMgrCtorSig[] = {0xc7, 0x81, 0x88, 0, 0, 0, 0x00, 0x80, 0x89, 0x44,
                                   0xc7, 0x81, 0x8c, 0, 0, 0, 0x00, 0xc0, 0x0f, 0x46};
constexpr float kLowAdd = 76.745f, kHighAdd = 1.0f;  // the lerp's offsets (live, see above)
constexpr uintptr_t kEntityVtRva = 0x417ab98, kEntityPos = 0x50;
// CustomMarkerModule (TypeInfo size 0x120, vtables 0x44312c8 / +0x80 0x4431280 / +0x98 0x44312b0):
// the player's map marker at +0x100 (float4), 1e10 when there is none.
constexpr uintptr_t kMarkerVtRva = 0x44312c8, kMarkerVt2Rva = 0x4431280, kMarkerVt3Rva = 0x44312b0;
constexpr uintptr_t kMarkerPos = 0x100;
constexpr uintptr_t kMarkerCtorSigRva = 0x2e73120;  // its constructor's vtable store
constexpr uint8_t kMarkerCtorSig[] = {0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9};
constexpr float kNoMarker = 1e9f;

// ---- feel ----------------------------------------------------------------------------------------
constexpr double kGestureTimeout = 0.25;  // no Value for this long ends a gesture (a lost Release)
constexpr float kCoastTau = 0.45f;        // fling deceleration time constant, s (UIScrollView-like)
constexpr float kSpringTau = 0.09f;       // rubber band return, s
constexpr float kRubberZoom = 0.3f;       // exponent past the zoom limits
constexpr float kMapHalf = 8192.0f;       // the map's square, world units (centre limits)
constexpr float kFovFallback = 0.4363323f;  // half of 50 degrees, Odyssey's map camera (live)

uintptr_t base() { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }

bool readable(uintptr_t p, size_t n) {
  MEMORY_BASIC_INFORMATION mbi{};
  if (!p || !VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi))) return false;
  if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
  return p + n <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
}
bool writable(uintptr_t p, size_t n) {
  MEMORY_BASIC_INFORMATION mbi{};
  if (!p || !VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi))) return false;
  if (mbi.State != MEM_COMMIT || !(mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE))) return false;
  return p + n <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
}
uintptr_t qword(uintptr_t p) { return readable(p, 8) ? *reinterpret_cast<uintptr_t*>(p) : 0; }
float* fptr(uintptr_t p) { return reinterpret_cast<float*>(p); }
bool sane(float v, float lim) { return std::isfinite(v) && std::fabs(v) < lim; }

double now_s() {
  LARGE_INTEGER c, f;
  QueryPerformanceCounter(&c);
  QueryPerformanceFrequency(&f);
  return double(c.QuadPart) / double(f.QuadPart);
}

bool g_sig_ok = false;  // the constructors' bytes matched at init

// The manager and the camera target, checked on every use.
struct Engine {
  uintptr_t mgr = 0, ent = 0;
};
bool engine(Engine* e) {
  if (!g_sig_ok) return false;
  const uintptr_t m = qword(base() + kMgrPtrRva);
  if (!readable(m, 0x230) || qword(m) != base() + kMgrVtRva) return false;
  const float lo = *fptr(m + kMgrMinH), hi = *fptr(m + kMgrMaxH);
  if (!sane(lo, 1e6f) || !sane(hi, 1e6f) || lo < 10 || hi < lo) return false;
  const uintptr_t h = qword(m + kMgrTarget);
  const uintptr_t ent = qword(h);
  if (!readable(ent, kEntityPos + 16) || qword(ent) != base() + kEntityVtRva) return false;
  const float* p = fptr(ent + kEntityPos);
  if (!sane(p[0], 1e5f) || !sane(p[1], 1e5f) || !sane(p[2], 1e5f) || p[3] != 1.0f) return false;
  if (!writable(m + kMgrMinH, 8) || !writable(ent + kEntityPos, 8)) return false;
  e->mgr = m;
  e->ent = ent;
  return true;
}

// ---- camera (present thread fills it; SDK thread reads it) --------------------------------------
struct Cam {
  bool ok = false;     // the map camera: straight down, above the target
  float x = 0, y = 0, h = 0;
  float tanv = std::tan(kFovFallback), aspect = 16.0f / 9.0f;
  uint64_t frame = 0;
};

std::mutex g_mu;  // everything below
Cam g_cam;
bool g_map = false;        // the map's screen is up (context `map`)
unsigned g_not_map = 0;    // presents since it was
uint64_t g_presents = 0;

// Taken over: min == max == hw, the camera's height is hw + off.
struct Hold {
  bool on = false;
  float orig_min = 1100, orig_max = 9200;
  float hw = 0, off = 8;
  uint64_t hw_at = 0;  // present when hw last changed
} H;

struct Sample {
  double t;
  float x, y;
};
struct Gesture {
  bool down = false;
  bool resumable = false;   // ended by the timeout: a late Value carries on from the same anchor
  double last = 0;          // last event
  float ax = 0, ay = 0;     // anchor: the map point under the fingers at Press
  float d0 = 0, d_raw = 0;  // camera distance above the map plane at Press, and wanted now
  float px = 0.5f, py = 0.5f;  // last centroid
  Sample s[24];
  unsigned n = 0;
} G;

// Animation after the fingers lift.
struct Motion {
  bool coast = false, spring = false;
  float vx = 0, vy = 0;   // world units / s
  float d = 0;            // camera distance now (after the rubber band)
  float cx = 0, cy = 0;   // centre now (after the rubber band)
  float raw_cx = 0, raw_cy = 0;
  float zoom_to = 0;      // a double tap's distance (0: none)
  unsigned pin = 0;       // presents left to rewrite the centre (the game re-clamps it on a height change)
  double t = 0;
} M;

// Latency: an event -> the first Present whose camera shows the centre written for it.
struct Lat {
  struct W {
    double t;
    float x, y;
  } w[32];
  unsigned head = 0, tail = 0;  // pending writes [tail, head)
  unsigned n = 0;
  double sum = 0, max = 0;
} L;

struct Stats {
  unsigned presses = 0, values = 0, releases = 0, timeouts = 0, flings = 0, holds = 0, clears = 0;
  std::string last;
} S;

// Portrait: Aegis's bottom sheet for a tour's card (world/menus.cpp) covers the lower half of the
// map. When a sheet comes up for an icon under it, the map moves the icon up above the sheet and the
// pointer goes with it (the game keeps the card while the pointer rests on the icon), as a phone's
// maps app brings a selected pin into view.
std::atomic<float> g_sheet_top{0};      // the sheet's top (fraction of the frame), 0 none
std::atomic<uint32_t> g_sheet_card{0};  // which card it shows (a hash of its title)
struct Reveal {
  bool on = false;
  uint32_t card = 0;      // the card last seen (a reveal starts when it changes to a new one)
  float wx = 0, wy = 0;   // the icon's map point
  float c0x = 0, c0y = 0, c1x = 0, c1y = 0;  // the centre at the start and the end
  double t0 = 0;
  unsigned n = 0;         // reveals started (lab)
} R;
constexpr double kRevealTime = 0.35;  // s, a smoothstep

// The view kept while a Yes/No is over the map (map_touch_on_present).
struct Keep {
  bool have = false, confirm = false;
  float x = 0, y = 0;
} K;

float plane_z(const Engine& e) { return fptr(e.ent + kEntityPos)[2]; }
float dmin(const Engine& e) { return H.orig_min + kLowAdd - plane_z(e); }
float dmax(const Engine& e) {
  return std::max(config().touch_map_zoom_out, H.orig_max) + kHighAdd - plane_z(e);
}

// Past a limit the zoom gives way less and less (log-space).
float rubber_d(const Engine& e, float d) {
  const float lo = dmin(e), hi = dmax(e);
  if (d < lo) return lo * std::pow(d / lo, kRubberZoom);
  if (d > hi) return hi * std::pow(d / hi, kRubberZoom);
  return d;
}
// UIScrollView's rubber band for one axis: excess x past the edge, view extent l.
float band(float x, float l) { return l * (1.0f - 1.0f / (x * 0.55f / l + 1.0f)); }
// The centre's range on an axis so that the map's edges stay at the edges of the part of the
// screen the map shows in (below the tab bar); with the whole map in view, the middle of it.
// The view reaches `up` above the centre and `down` below it (world units).
constexpr float kTopBar = 0.1f;  // the tab bar: the top 72 of 720 rows
void range(bool y, float d, float* lo, float* hi) {
  const float k = 2.0f * g_cam.tanv * d;
  const float up = y ? (0.5f - kTopBar) * k : 0.5f * k * g_cam.aspect;
  const float down = y ? 0.5f * k : up;
  *lo = -kMapHalf + down;
  *hi = kMapHalf - up;
  if (*lo > *hi) *lo = *hi = 0.5f * (*lo + *hi);
}
float rubber_c(float c, bool y, float d) {
  float lo, hi;
  range(y, d, &lo, &hi);
  const float l = g_cam.tanv * d;
  if (c > hi) return hi + band(c - hi, l);
  if (c < lo) return lo - band(lo - c, l);
  return c;
}
float clamp_c(float c, bool y, float d) {
  float lo, hi;
  range(y, d, &lo, &hi);
  return std::min(hi, std::max(lo, c));
}

// Fraction of the frame -> offset from the centre on the map plane, at camera distance d.
void offset(float fx, float fy, float d, float* ox, float* oy) {
  const float k = 2.0f * g_cam.tanv * d;
  *ox = (fx - 0.5f) * k * g_cam.aspect;
  *oy = (0.5f - fy) * k;
}

void write_height(const Engine& e, float d) {
  const float hw = d + plane_z(e) - H.off;
  if (hw != H.hw) H.hw_at = g_presents, M.pin = 8;
  H.hw = hw;
  *fptr(e.mgr + kMgrMinH) = hw;
  *fptr(e.mgr + kMgrMaxH) = hw;
}
void write_centre(const Engine& e, float x, float y) {
  fptr(e.ent + kEntityPos)[0] = x;
  fptr(e.ent + kEntityPos)[1] = y;
}

// The camera's height now: the frame's camera, else the hold, else the game's own lerp unknown.
float cam_height(const Engine& e) {
  if (g_cam.ok) return g_cam.h;
  if (H.on) return H.hw + H.off;
  return 0.5f * (*fptr(e.mgr + kMgrMinH) + *fptr(e.mgr + kMgrMaxH));
}

void take_over(const Engine& e) {
  if (H.on) return;
  float lo = *fptr(e.mgr + kMgrMinH), hi = *fptr(e.mgr + kMgrMaxH);
  if (hi - lo < 1.0f) lo = 1100, hi = 9200;  // left equal by something else: the game's defaults
  H.orig_min = lo;
  H.orig_max = hi;
  const float hc = cam_height(e);
  // Where the wheel left the game: t from the camera height, then the lerp's offset at t.
  const float a = lo + kLowAdd, b = hi + kHighAdd;
  const float t = std::min(1.0f, std::max(0.0f, (hc - a) / (b - a)));
  H.off = kLowAdd + (kHighAdd - kLowAdd) * t;
  H.on = true;
  M.d = hc - plane_z(e);
  write_height(e, M.d);
  ACO_LOG("map: taken over (camera %.1f, min %.0f max %.0f, t %.2f, offset %.2f)", hc, lo, hi, t, H.off);
}

void restore(const char* why) {
  Engine e;
  if (H.on && engine(&e)) {
    *fptr(e.mgr + kMgrMinH) = H.orig_min;
    *fptr(e.mgr + kMgrMaxH) = H.orig_max;
  }
  if (H.on) ACO_LOG("map: handed back (%s; min %.0f max %.0f)", why, H.orig_min, H.orig_max);
  H.on = false;
  G.down = false;
  M.coast = M.spring = false;
}

void note_latency(float x, float y) {
  if (L.head - L.tail == 32) ++L.tail;
  L.w[L.head++ % 32] = {now_s(), x, y};
}

// Fingers moved: the anchor goes under the centroid at the wanted distance.
void drive(const Engine& e, float fx, float fy, float scale) {
  G.px = fx;
  G.py = fy;
  G.d_raw = G.d0 / scale;
  M.d = rubber_d(e, G.d_raw);
  float ox, oy;
  offset(fx, fy, M.d, &ox, &oy);
  M.raw_cx = G.ax - ox;
  M.raw_cy = G.ay - oy;
  M.cx = rubber_c(M.raw_cx, false, M.d);
  M.cy = rubber_c(M.raw_cy, true, M.d);
  write_height(e, M.d);
  write_centre(e, M.cx, M.cy);
  note_latency(M.cx, M.cy);
  const double t = now_s();
  G.s[G.n % 24] = {t, M.raw_cx, M.raw_cy};
  ++G.n;
}

void release(const Engine& e, double t) {
  G.down = false;
  M.t = t;
  M.coast = false;
  M.vx = M.vy = 0;
  // Fling: the centre's velocity over the last 100 ms, if the fingers were still moving.
  if (G.n >= 2 && t - G.last < 0.06) {
    const Sample& last = G.s[(G.n - 1) % 24];
    const Sample* first = &last;
    for (unsigned i = 1; i < std::min(G.n, 24u); ++i) {
      const Sample& s = G.s[(G.n - 1 - i) % 24];
      if (last.t - s.t > 0.1) break;
      first = &s;
    }
    const double dt = last.t - first->t;
    if (dt > 0.016) {
      M.vx = float((last.x - first->x) / dt);
      M.vy = float((last.y - first->y) / dt);
      const float view = 2.0f * g_cam.tanv * M.d;  // the view's height on the map
      if (std::hypot(M.vx, M.vy) > 0.15f * view) {  // over 15% of the screen per second
        M.coast = true;
        ++S.flings;
      }
    }
  }
  M.spring = true;  // returns whatever is past a limit; ends at once if nothing is
  (void)e;
}

void on_gesture(int phase, float value, float x, float y) {
  Engine e;
  if (!g_map || !engine(&e)) return;
  const double t = now_s();
  if (phase != 1 && !G.down && G.resumable) {  // the stream stalled past the timeout: carry on
    G.down = true;
    M.coast = M.spring = false;
  }
  if (phase == 1 || !G.down) {  // a Press, or a Value with no Press (treated as one)
    if (G.down) release(e, t);
    take_over(e);
    M.coast = M.spring = false;
    M.zoom_to = 0;
    // Start from what is on screen now (the game may have moved the centre itself).
    const float* p = fptr(e.ent + kEntityPos);
    M.cx = M.raw_cx = p[0];
    M.cy = M.raw_cy = p[1];
    G.d0 = M.d;
    if (x < 0 || y < 0) x = G.px, y = G.py;
    float ox, oy;
    offset(x, y, M.d, &ox, &oy);
    G.ax = M.cx + ox;
    G.ay = M.cy + oy;
    G.px = x;
    G.py = y;
    G.down = true;
    G.resumable = false;
    G.n = 0;
    G.last = t;
    if (phase == 1) {
      ++S.presses;
      return;
    }
  }
  if (x < 0 || y < 0) return;
  G.last = t;
  const float scale = std::exp2(8.0f * std::max(-1.0f, std::min(1.0f, value)));
  drive(e, x, y, scale);
  if (phase == 2) {
    ++S.releases;
    release(e, t);
    G.resumable = false;
  } else {
    ++S.values;
  }
}

// ---- pointer injection (long press, clear marker) -----------------------------------------------
HWND g_hwnd = nullptr;
BOOL CALLBACK find_window(HWND w, LPARAM) {
  DWORD pid = 0;
  GetWindowThreadProcessId(w, &pid);
  if (pid != GetCurrentProcessId() || !IsWindowVisible(w)) return TRUE;
  RECT r;
  GetClientRect(w, &r);
  if (r.right > 200 && r.bottom > 100) {
    g_hwnd = w;
    return FALSE;
  }
  return TRUE;
}
HWND game_window() {
  if (!g_hwnd || !IsWindow(g_hwnd)) {
    g_hwnd = nullptr;
    EnumWindows(find_window, 0);
  }
  return g_hwnd;
}

// Moves the pointer to a fraction of the window and rests there (Odyssey takes a click only after
// the pointer has rested a frame, docs/TOUCH.md, "Pointer input").
bool point_at(float fx, float fy) {
  HWND w = game_window();
  if (!w) return false;
  RECT r;
  GetClientRect(w, &r);
  POINT p{LONG(fx * r.right), LONG(fy * r.bottom)};
  ClientToScreen(w, &p);
  const int sw = GetSystemMetrics(SM_CXVIRTUALSCREEN), sh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
  const int sx = GetSystemMetrics(SM_XVIRTUALSCREEN), sy = GetSystemMetrics(SM_YVIRTUALSCREEN);
  INPUT in{};
  in.type = INPUT_MOUSE;
  in.mi.dx = LONG((p.x - sx) * 65535.0 / std::max(1, sw - 1));
  in.mi.dy = LONG((p.y - sy) * 65535.0 / std::max(1, sh - 1));
  in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
  SendInput(1, &in, sizeof(in));
  return true;
}
void button(bool right, bool down) {
  INPUT in{};
  in.type = INPUT_MOUSE;
  in.mi.dwFlags = right ? (down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP)
                        : (down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP);
  SendInput(1, &in, sizeof(in));
}
// A spot beside (fx, fy), off an icon there, and away from the window's edges (at an edge the map
// scrolls itself: aegis-touch2 r13, the top edge panned it).
void point_aside(float fx, float fy) {
  point_at(fx + (fx < 0.5f ? 0.05f : -0.05f), std::min(0.85f, std::max(0.15f, fy)));
}
void click(float fx, float fy, bool right) {
  if (!point_at(fx, fy)) return;
  Sleep(60);
  button(right, true);
  Sleep(70);
  button(right, false);
}
bool context_has(const char* name) {
  std::string c;
  if (!quiver_touch_context_said(&c)) return false;
  size_t i = 0;
  while (i <= c.size()) {
    size_t j = c.find(',', i);
    if (j == std::string::npos) j = c.size();
    if (c.compare(i, j - i, name) == 0) return true;
    i = j + 1;
  }
  return false;
}

// Long press: on a tour icon its card comes up under the resting pointer -> Go to Tour (right
// click); elsewhere a left click sets a marker (or removes the one there).
void hold(float fx, float fy) {
  std::thread([fx, fy] {
    // On Aegis's map tab the context is map_cards, without map_card (world/menus.cpp): a card the
    // game brings up after the pointer moved (its view model, world/menus_map.cpp) says it instead.
    const bool own = context_has("map_cards");
    if (own) point_aside(fx, fy), Sleep(80);  // off the icon it was on, so its card comes up again
    const double t0 = menus_ext::map_now();
    if (!point_at(fx, fy)) return;
    auto card_up = [own, t0] { return own ? menus_ext::map_card_since(t0) : context_has("map_card"); };
    for (int i = 0; i < 12 && !card_up(); ++i) Sleep(25);  // the card needs ~4 frames
    const bool card = card_up();
    ACO_LOG("map: long press at (%.3f, %.3f): %s", fx, fy, card ? "Go to Tour" : "marker");
    Sleep(30);
    button(card, true);
    Sleep(70);
    button(card, false);
  }).detach();
}

// ---- the custom marker ---------------------------------------------------------------------------
std::vector<uintptr_t> scan_markers() {
  std::vector<uintptr_t> out;
  const uintptr_t vt = base() + kMarkerVtRva, vt2 = base() + kMarkerVt2Rva, vt3 = base() + kMarkerVt3Rva;
  std::vector<uint64_t> buf(1 << 17);
  uintptr_t a = 0x10000;
  MEMORY_BASIC_INFORMATION mbi;
  while (a < 0x7fffffff0000ull && VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi))) {
    const uintptr_t rb = reinterpret_cast<uintptr_t>(mbi.BaseAddress), re = rb + mbi.RegionSize;
    if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && mbi.Protect == PAGE_READWRITE) {
      for (uintptr_t p = rb; p < re && out.size() < 16; p += buf.size() * 8) {
        const size_t n = std::min<uintptr_t>(buf.size() * 8, re - p);
        SIZE_T got = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(p), buf.data(), n, &got)) continue;
        for (size_t i = 0; i + 1 < got / 8; i += 2) {  // 16-byte aligned objects
          if (buf[i] != vt) continue;
          const uintptr_t o = p + i * 8;
          if (qword(o + 0x80) == vt2 && qword(o + 0x98) == vt3 && readable(o + kMarkerPos, 16)) out.push_back(o);
        }
      }
    }
    a = re;
  }
  return out;
}
std::mutex g_marker_mu;
std::vector<uintptr_t> g_markers;  // CustomMarkerModule instances found by the last scan
bool marker_ok(uintptr_t o) {
  return readable(o + kMarkerPos, 16) && qword(o) == base() + kMarkerVtRva && qword(o + 0x80) == base() + kMarkerVt2Rva;
}
// The marker's world position; false if there is none. Rescans when a cached module went away.
bool marker(float out[3], bool rescan) {
  std::lock_guard lk(g_marker_mu);
  bool stale = g_markers.empty();
  for (uintptr_t o : g_markers) stale |= !marker_ok(o);
  if ((stale || rescan) && g_sig_ok) {
    const double t = now_s();
    g_markers = scan_markers();
    ACO_LOG("map: %zu marker module(s) found in %.0f ms", g_markers.size(), (now_s() - t) * 1000);
  }
  for (uintptr_t o : g_markers) {
    if (!marker_ok(o)) continue;
    const float* p = fptr(o + kMarkerPos);
    if (sane(p[0], 1e5f) && sane(p[1], 1e5f) && std::fabs(p[0]) < kNoMarker) {
      memcpy(out, p, 12);
      return true;
    }
  }
  return false;
}

// Where a world point is on the frame (fractions), from the centre and distance now.
bool on_frame(const Engine& e, const float w[2], float* fx, float* fy) {
  const float* c = fptr(e.ent + kEntityPos);
  const float d = cam_height(e) - plane_z(e);
  const float k = 2.0f * g_cam.tanv * d;
  if (!(k > 0)) return false;
  *fx = 0.5f + (w[0] - c[0]) / (k * g_cam.aspect);
  *fy = 0.5f - (w[1] - c[1]) / k;
  return true;
}

std::atomic<bool> g_clearing{false};
std::string clear_marker() {
  if (g_clearing.exchange(true)) return "busy";
  std::string why;
  float m[3];
  if (!marker(m, false) && !marker(m, true)) {
    why = "no marker";
  } else {
    float fx = -1, fy = -1;
    {
      std::lock_guard lk(g_mu);
      Engine e;
      if (!g_map || !engine(&e)) {
        why = "map not up";
      } else if (on_frame(e, m, &fx, &fy) && (fx < 0.08f || fx > 0.92f || fy < 0.15f || fy > 0.88f)) {
        // Off screen or under the tab bar or legends: bring it to the middle first.
        M.coast = M.spring = false;
        write_centre(e, m[0], m[1]);
        fx = fy = -1;
      }
    }
    if (why.empty()) {
      if (fx < 0) {
        wait_presents(3, 1000);
        std::lock_guard lk(g_mu);
        Engine e;
        if (engine(&e)) on_frame(e, m, &fx, &fy);
      }
      click(fx, fy, false);
      float after[3];
      for (int i = 0; i < 10; ++i) {
        wait_presents(1, 500);
        if (!marker(after, false)) break;
      }
      why = marker(after, false) ? "still there" : "cleared";
      ACO_LOG("map: clear marker at (%.0f, %.0f), clicked (%.3f, %.3f): %s", m[0], m[1], fx, fy, why.c_str());
    }
  }
  g_clearing.store(false);
  return why;
}

// [touch] map=off, or Odyssey isn't 1.5.6: the gesture stream drives the game's own pointer as
// layout revision 10 did (one finger: a left drag; a pinch: the wheel, 360 per doubling).
struct Fallback {
  bool pending = false, dragging = false;
  float value = 0, wheel_left = 0;
  float x = 0, y = 0;  // the pointer (fractions of the window)
  double t = 0;        // the Press
} F;
void wheel(int delta) {
  INPUT in{};
  in.type = INPUT_MOUSE;
  in.mi.dwFlags = MOUSEEVENTF_WHEEL;
  in.mi.mouseData = DWORD(delta);
  SendInput(1, &in, sizeof(in));
}
// Relative pointer motion by whole pixels of the window (a drag: Odyssey pans by raw deltas).
void nudge(float fx, float fy) {
  HWND w = game_window();
  if (!w) return;
  RECT r;
  GetClientRect(w, &r);
  const LONG px = LONG(fx * r.right), py = LONG(fy * r.bottom);
  INPUT in{};
  in.type = INPUT_MOUSE;
  in.mi.dx = px - LONG(F.x * r.right);
  in.mi.dy = py - LONG(F.y * r.bottom);
  in.mi.dwFlags = MOUSEEVENTF_MOVE;
  if (in.mi.dx || in.mi.dy) SendInput(1, &in, sizeof(in));
  F.x = float(px) / std::max(1L, r.right);
  F.y = float(py) / std::max(1L, r.bottom);
}
void fallback_gesture(int phase, float value, float x, float y) {
  const bool point = x >= 0 && y >= 0;
  if (phase == 1) {
    if (F.dragging) button(false, false);
    F = {};
    F.pending = true;  // a drag or a pinch: the first Value tells
    if (point) point_at(x, y), F.x = x, F.y = y;
    F.t = now_s();
    return;
  }
  if (F.pending && phase == 3) {
    F.pending = false;
    if (value == 0) {
      F.dragging = true;
      const double rest = 0.05 - (now_s() - F.t);  // the pointer rests a frame before the press
      if (rest > 0) Sleep(DWORD(rest * 1000));
      button(false, true);
    }
  }
  if (F.dragging) {
    if (point) nudge(x, y);
  } else {
    F.wheel_left += (value - F.value) * 8.0f * 360.0f;  // spread = wheel up = zoom in
    F.value = value;
    while (std::fabs(F.wheel_left) >= 120) {
      const int d = F.wheel_left > 0 ? 120 : -120;
      wheel(d);
      F.wheel_left -= float(d);
    }
  }
  if (phase == 2) {
    if (F.dragging) button(false, false);
    F = {};
  }
}

void clear_marker_async() {
  if (!g_sig_ok) return;
  {
    std::lock_guard lk(g_mu);
    ++S.clears;
  }
  std::thread([] {
    const std::string r = clear_marker();
    std::lock_guard lk(g_mu);
    S.last = r;
  }).detach();
}

bool on_action(const char* id, int phase, float value, float x, float y) {
  if (strncmp(id, "map.", 4) != 0) return false;
  const bool direct = config().touch_map && g_sig_ok;
  if (!strcmp(id, "map.gesture")) {
    if (!direct) {
      fallback_gesture(phase, value, x, y);
      return true;
    }
    std::lock_guard lk(g_mu);
    on_gesture(phase, value, x, y);
    return true;
  }
  if (!direct && !strcmp(id, "map.zoom_in")) {
    if (phase == 1 && x >= 0 && y >= 0 && point_at(x, y)) wheel(360);
    return true;
  }
  if (!strcmp(id, "map.zoom_in")) {  // double tap: twice as close, about the point
    std::lock_guard lk(g_mu);
    Engine e;
    if (phase == 1 && x >= 0 && y >= 0 && g_map && engine(&e)) {
      take_over(e);
      const float* p = fptr(e.ent + kEntityPos);
      M.cx = M.raw_cx = p[0];
      M.cy = M.raw_cy = p[1];
      G.px = x;
      G.py = y;
      G.down = false;
      M.coast = false;
      M.zoom_to = std::max(dmin(e), 0.5f * M.d);
      M.spring = true;
      M.t = now_s();
    }
    return true;
  }
  if (!strcmp(id, "map.hold")) {
    if (phase == 1 && x >= 0 && y >= 0) {
      ++S.holds;
      hold(x, y);
    }
    return true;
  }
  if (!strcmp(id, "map.clear_marker")) {
    if (phase == 1) clear_marker_async();
    return true;
  }
  return false;
}

// ---- the layout for the phone that is streaming -------------------------------------------------
// touch.json's map layer binds drag and pinch to the map.gesture stream (layout revision N). A
// phone app from before gesture streams sends only Press and Release for an action on a drag and
// nothing for a pinch, so it gets the same layout with revision 10's map bindings instead (a left
// drag and the wheel) as revision N + 1000: a variant needs its own revision, since the host drops
// actions from any revision but the current one. A viewport with "streams": true selects revision
// N. The dialog layer's drag (dlg.pan, portrait dialogue's pan) is unbound in N + 1000, and the
// explore move stick becomes four buttons. Long press, double tap and Clear marker stay actions in
// both (discrete gestures send Press and Release on every phone app).
constexpr const char* kStreamDrag = R"("drag": {"action": "map.gesture", "at": "point"})";
constexpr const char* kStreamPinch = R"("pinch": {"action": "map.gesture", "at": "point"})";
constexpr const char* kOldDrag = R"("drag": {"mouse_drag": "left"})";
constexpr const char* kOldPinch = R"("pinch": {"wheel": {"per_doubling": 360}})";
// The dialog layer's drag pans portrait dialogue (world/dialog_pan.h): a stream, so nothing there
// for older phones (its Press and Release alone would do nothing useful).
constexpr const char* kStreamDialogDrag = R"("drag": {"action": "dlg.pan", "at": "point"})";
constexpr const char* kOldDialogDrag = R"("drag": null)";
// The explore layers' move stick (revision 19) has a zone only on a phone with gesture streams
// (quiver-mobile: an overlay stick floats only in its own rect). An older app would float it over
// the whole overlay and take the camera's drag, so N + 1000 has four held W/A/S/D buttons there.
constexpr const char* kStreamMoveStick = R"({"id": "move", "kind": "stick")";
constexpr const char* kOldMoveButtons =
    R"({"id": "move_fwd", "kind": "button", "region": "overlay", "anchor": "bottom_leading", "offset": [60, -120], "size": [52, 52], "label": {"glyph": "up"}, "binding": {"key": "KEY_W"}, "avoid": "none"},
        {"id": "move_left", "kind": "button", "region": "overlay", "anchor": "bottom_leading", "offset": [0, -60], "size": [52, 52], "label": {"glyph": "left"}, "binding": {"key": "KEY_A"}, "avoid": "none"},
        {"id": "move_right", "kind": "button", "region": "overlay", "anchor": "bottom_leading", "offset": [120, -60], "size": [52, 52], "label": {"glyph": "right"}, "binding": {"key": "KEY_D"}, "avoid": "none"},
        {"id": "move_back", "kind": "button", "region": "overlay", "anchor": "bottom_leading", "offset": [60, 0], "size": [52, 52], "label": {"glyph": "down"}, "binding": {"key": "KEY_S"}, "avoid": "none"})";
constexpr const char* kHudToolsWhen = R"("when": {"context": ["hud_game"]})";
constexpr const char* kOldToolsWhen = R"("when": {"context": ["explore"]})";
constexpr unsigned kOldRevisionAdd = 1000;
std::string g_layout_new, g_layout_old;  // empty: no variants (touch.json missing or changed shape)
std::mutex g_layout_mu;
int g_layout_sent = -1;      // 1 the stream variant, 0 the old one, -1 none yet
int g_layout_want = 0;
std::atomic<bool> g_layout_dirty{false};

bool replace_once(std::string& s, const std::string& a, const std::string& b) {
  const size_t i = s.find(a);
  if (i == std::string::npos || s.find(a, i + 1) != std::string::npos) return false;
  s.replace(i, a.size(), b);
  return true;
}
// Every widget object starting with `head` (to its matching brace) becomes `with`; the count.
int replace_widgets(std::string& s, const std::string& head, const std::string& with) {
  int n = 0;
  for (size_t i = s.find(head); i != std::string::npos; i = s.find(head, i + with.size())) {
    int depth = 0;
    size_t j = i;
    for (; j < s.size(); ++j) {
      if (s[j] == '{') ++depth;
      else if (s[j] == '}' && --depth == 0) break;
    }
    if (j >= s.size()) return -1;
    s.replace(i, j + 1 - i, with);
    ++n;
  }
  return n;
}
// Every occurrence (the map layer and the map-cards layer bind the same stream); false if none.
bool replace_all(std::string& s, const std::string& a, const std::string& b) {
  size_t n = 0;
  for (size_t i = s.find(a); i != std::string::npos; i = s.find(a, i + b.size())) s.replace(i, a.size(), b), ++n;
  return n > 0;
}
void load_layouts() {
  std::ifstream f(std::filesystem::path(module_dir() + L"\\touch.json"), std::ios::binary);
  if (!f) return;
  std::stringstream ss;
  ss << f.rdbuf();
  std::string a = ss.str(), b = a;
  const size_t r = a.find("\"revision\":");
  unsigned rev = 0;
  if (r != std::string::npos) rev = unsigned(strtoul(a.c_str() + r + 11, nullptr, 10));
  const size_t rend = r == std::string::npos ? r : a.find_first_of(",}", r);
  if (!rev || rend == std::string::npos || !replace_all(b, kStreamDrag, kOldDrag) || !replace_all(b, kStreamPinch, kOldPinch) ||
      !replace_once(b, kStreamDialogDrag, kOldDialogDrag) || replace_widgets(b, kStreamMoveStick, kOldMoveButtons) < 0) {
    ACO_LOG("map: touch.json has no map.gesture layer to vary; it goes to every phone as it is");
    return;
  }
  fov_touch_old_layout(b);  // the explore layer's pinch (dt.fov) is a stream too
  // The phone's own tool buttons (Map, Tours, Ikaros, Photo mode, Torch, Meditate) show only while
  // Aegis's HUD isn't drawn (context hud_game, world/hud.h). An older phone app never gets the HUD, so
  // in N + 1000 they are part of every explore context, whatever the context says.
  if (!replace_once(b, kHudToolsWhen, kOldToolsWhen))
    ACO_LOG("map: touch.json has no explore-tools layer: older phones get the layout's own");
  b.replace(r, rend - r, "\"revision\": " + std::to_string(rev + kOldRevisionAdd));
  g_layout_new = a;
  g_layout_old = b;
  ACO_LOG("map: touch layout revision %u for phones with gesture streams, %u for older ones", rev, rev + kOldRevisionAdd);
}
// Sends the wanted variant, unless the fingers are on the map (that gesture's actions would be
// dropped as stale): then at a later Present.
void send_layout(bool fingers_down) {
  std::lock_guard lk(g_layout_mu);
  if (g_layout_new.empty() || g_layout_want == g_layout_sent || fingers_down) return;
  quiver_touch_layout((g_layout_want ? g_layout_new : g_layout_old).c_str());
  g_layout_sent = g_layout_want;
  g_layout_dirty.store(false);
  ACO_LOG("map: touch layout for a phone %s gesture streams sent", g_layout_want ? "with" : "without");
}
bool says_streams(const std::string& json) {
  size_t i = json.find("\"streams\"");
  if (i == std::string::npos) return false;
  i = json.find(':', i);
  if (i == std::string::npos) return false;
  i = json.find_first_not_of(" \t\r\n", i + 1);
  return i != std::string::npos && json.compare(i, 4, "true") == 0;
}
void on_viewport(const TouchView& v) {
  if (v.orientation.empty()) return;  // the phone left: keep what it had
  const int want = says_streams(v.json) ? 1 : 0;
  {
    std::lock_guard lk(g_layout_mu);
    if (want == g_layout_want && g_layout_sent >= 0) return;
    g_layout_want = want;
  }
  g_layout_dirty.store(true);
  bool down;
  {
    std::lock_guard lk(g_mu);
    down = G.down;
  }
  send_layout(down);
}

// ---- per frame -----------------------------------------------------------------------------------
void read_camera() {
  ID3D11Texture2D* depth = nullptr;
  uint32_t w, h;
  FgCamera fc;
  uint64_t age = 0;
  g_cam.ok = false;
  if (!upscaler_pick_source(&depth, &w, &h, &fc, &age)) return;
  depth->Release();
  const CamOut c = camera_from(fc, true);
  if (!c.ok || age > 1 || !(c.fwd[2] < -0.98f) || !(c.fov > 0.1f && c.fov < 2.5f) || !(c.aspect > 0.2f)) return;
  g_cam.ok = true;
  g_cam.x = c.pos[0];
  g_cam.y = c.pos[1];
  g_cam.h = c.pos[2];
  g_cam.tanv = std::tan(0.5f * c.fov);
  g_cam.aspect = c.aspect;
  g_cam.frame = g_presents;
}

void animate(const Engine& e, double t) {
  const float dt = float(std::min(0.1, t - M.t));
  M.t = t;
  if (!(dt > 0)) return;
  bool moved = false;
  const float lv = g_cam.tanv * M.d;
  if (M.coast) {
    M.raw_cx += M.vx * dt;
    M.raw_cy += M.vy * dt;
    // Past the map's edge the band brakes it hard.
    const bool out = clamp_c(M.raw_cx, false, M.d) != M.raw_cx || clamp_c(M.raw_cy, true, M.d) != M.raw_cy;
    const float decay = std::exp(-dt / (out ? 0.06f : kCoastTau));
    M.vx *= decay;
    M.vy *= decay;
    if (std::hypot(M.vx, M.vy) < 0.02f * 2.0f * lv) M.coast = false;  // under 2% of the view per second
    moved = true;
  }
  if (M.spring && !M.coast) {
    const float a = 1.0f - std::exp(-dt / (M.zoom_to > 0 ? 0.08f : kSpringTau));
    const float lo = dmin(e), hi = dmax(e);
    const float want_d = std::min(hi, std::max(lo, M.zoom_to > 0 ? M.zoom_to : M.d));
    float settle = 0;
    if (std::fabs(want_d - M.d) > 0.01f) {
      // Zoom back about the last centroid.
      float ox, oy;
      offset(G.px, G.py, M.d, &ox, &oy);
      const float ax = M.raw_cx + ox, ay = M.raw_cy + oy;
      M.d += (want_d - M.d) * a;
      if (std::fabs(want_d - M.d) < 0.5f) M.d = want_d;
      offset(G.px, G.py, M.d, &ox, &oy);
      M.raw_cx = ax - ox;
      M.raw_cy = ay - oy;
      settle += 1;
    }
    for (float* c : {&M.raw_cx, &M.raw_cy}) {
      const float want = clamp_c(*c, c == &M.raw_cy, M.d);
      if (std::fabs(want - *c) > 0.01f) {
        *c += (want - *c) * a;
        if (std::fabs(want - *c) < 0.5f) *c = want;
        settle += 1;
      }
    }
    if (settle == 0) M.spring = false, M.zoom_to = 0;
    moved = true;
  }
  if (!moved) return;
  M.cx = rubber_c(M.raw_cx, false, M.d);
  M.cy = rubber_c(M.raw_cy, true, M.d);
  write_height(e, M.d);
  write_centre(e, M.cx, M.cy);
}

// The pointer, as a fraction of the game window's client area (pointer_raw: also outside it).
bool pointer_raw(float* fx, float* fy) {
  HWND w = game_window();
  POINT p;
  RECT r;
  if (!w || !GetCursorPos(&p) || !ScreenToClient(w, &p) || !GetClientRect(w, &r) || r.right <= 0 || r.bottom <= 0)
    return false;
  *fx = float(p.x) / float(r.right);
  *fy = float(p.y) / float(r.bottom);
  return true;
}
bool pointer_frac(float* fx, float* fy) {
  return pointer_raw(fx, fy) && *fx >= 0 && *fx < 1 && *fy >= 0 && *fy < 1;
}

// The game's window is portrait (taller than wide).
bool tall_window() {
  HWND w = game_window();
  RECT r;
  return w && GetClientRect(w, &r) && r.bottom > r.right;
}

// Portrait's bottom sheet (Reveal, above): start when a new card's sheet covers the pointer, then
// move the centre along a smoothstep and the pointer with the icon.
void reveal(double t) {
  const float top = g_sheet_top.load();
  const uint32_t card = top > 0 ? g_sheet_card.load() : 0;
  Engine e;
  if (G.down || !g_map || !g_cam.ok || !engine(&e)) {
    R.on = false;
    R.card = card;
    return;
  }
  if (card != R.card) {
    R.card = card;
    float fx, fy;
    if (card && !R.on && pointer_frac(&fx, &fy) && fy > top - 0.04f) {
      take_over(e);
      const float* p = fptr(e.ent + kEntityPos);
      const float d = cam_height(e) - plane_z(e);
      float ox, oy;
      offset(fx, fy, d, &ox, &oy);
      R.wx = p[0] + ox, R.wy = p[1] + oy;
      // The icon to the middle of the map left above the sheet (below the safe area's top).
      const float to = std::max(0.2f, 0.55f * top);
      offset(fx, to, d, &ox, &oy);
      R.c0x = R.c1x = p[0];
      R.c0y = p[1];
      R.c1y = clamp_c(R.wy - oy, true, d);
      if (std::fabs(R.c1y - R.c0y) > 1) {
        M.coast = M.spring = false;
        M.d = d;
        R.on = true;
        R.t0 = t;
        ++R.n;
        ACO_LOG("map: the sheet covers the card's icon at (%.3f, %.3f): moving it up to %.3f", fx, fy, to);
      }
    }
  }
  if (!R.on) return;
  const float u = float(std::min(1.0, (t - R.t0) / kRevealTime)), s = u * u * (3 - 2 * u);
  M.cx = M.raw_cx = R.c0x + (R.c1x - R.c0x) * s;
  M.cy = M.raw_cy = R.c0y + (R.c1y - R.c0y) * s;
  write_centre(e, M.cx, M.cy);
  // The pointer follows the icon to where the centre written now puts it.
  const float d = cam_height(e) - plane_z(e), k = 2.0f * g_cam.tanv * d;
  if (k > 0) point_at(0.5f + (R.wx - M.cx) / (k * g_cam.aspect), 0.5f - (R.wy - M.cy) / k);
  if (u >= 1) R.on = false;
}

}  // namespace

void map_touch_sheet(float top, unsigned card) {
  g_sheet_top.store(top);
  g_sheet_card.store(card);
}

void map_touch_on_present() {
  if (title::origins) return;
  if (g_layout_dirty.load(std::memory_order_relaxed)) send_layout(G.down);
  std::lock_guard lk(g_mu);
  ++g_presents;
  // map_cards: the tour menu's Map tab while Aegis draws its bar and card (world/menus_map.cpp).
  const bool map = context_has("map") || context_has("map_cards");
  if (map) {
    g_not_map = 0;
  } else if (++g_not_map > 2) {
    // A dialog over the map (Travel's Yes/No) keeps the hold; anything else hands it back.
    if (H.on && !context_has("confirm") && !context_has("confirm_cards")) restore("map closed");
    G.down = false;
  }
  g_map = map;
  if (!config().touch_map) {
    if (H.on) restore("off");
    return;
  }
  if (map)
    read_camera();
  else
    g_cam.ok = false;
  reveal(now_s());
  // A portrait window that the pointer is outside of (the phone turned upright with the map open:
  // the pointer stays where the landscape window had it): the game scrolls the map toward it until
  // the map's edge (aegis-touch2 r41). The pointer goes back to the middle, as the game puts it
  // when the map opens.
  if (map && !G.down && g_presents % 15 == 0) {
    float fx = 0.5f, fy = 0.5f;
    // Outside, or held on the edge's last pixels (the game keeps the pointer in its window).
    const bool edge = pointer_raw(&fx, &fy) && (fx < 0.005f || fx > 0.995f || fy < 0.003f || fy > 0.997f);
    if (edge && tall_window()) {
      point_at(0.5f, 0.5f);
      ACO_LOG("map: the pointer was at (%.3f, %.3f), outside or on the edge of the portrait window: back to its middle",
              fx, fy);
    }
  }
  Engine e;
  if (!H.on || !engine(&e)) return;
  const double t = now_s();
  // Travel's Yes/No over the map: when it closes (NO), the game puts the map back where it opened
  // (on the player; aegis-touch2 r41, in portrait and in landscape). In a portrait window Aegis puts
  // back the view the person left (landscape keeps the game's way for now).
  {
    const float* c = fptr(e.ent + kEntityPos);
    if (map) {
      if (K.confirm && K.have && tall_window()) {
        M.cx = M.raw_cx = K.x;
        M.cy = M.raw_cy = K.y;
        M.coast = M.spring = false;
        M.pin = 20;
        ACO_LOG("map: back from a Yes/No: the view kept at (%.0f, %.0f)", K.x, K.y);
      } else if (!M.coast && !M.spring && !G.down && !R.on) {
        K.x = c[0], K.y = c[1], K.have = true;
      }
      K.confirm = false;
    } else if (context_has("confirm") || context_has("confirm_cards")) {
      K.confirm = true;
    } else {
      K.have = K.confirm = false;
    }
  }
  if (G.down && t - G.last > kGestureTimeout) {
    ++S.timeouts;
    release(e, t);
    G.resumable = true;
  }
  // On a change of height the game clamps the centre to its own limits (for a while after one,
  // the centre is written every frame); otherwise a move of its own (a mouse drag, its edge
  // scroll) stops ours.
  const float* p = fptr(e.ent + kEntityPos);
  if (M.pin == 0 && !G.down && (M.coast || M.spring) && (std::fabs(p[0] - M.cx) > 1 || std::fabs(p[1] - M.cy) > 1))
    M.coast = M.spring = false;
  if (!G.down && (M.coast || M.spring)) animate(e, t);
  if (M.pin > 0) {
    --M.pin;
    write_centre(e, M.cx, M.cy);
  }
  // Hold the height every frame (the wheel only picks a step between min and max).
  *fptr(e.mgr + kMgrMinH) = H.hw;
  *fptr(e.mgr + kMgrMaxH) = H.hw;
  if (g_cam.ok) {
    // Measure the lerp's offset once the height has held for a few frames.
    if (g_presents - H.hw_at > 3) {
      const float off = g_cam.h - H.hw;
      if (std::fabs(off - H.off) > 0.05f && std::fabs(off) < 200) H.off = off;
    }
    // The newest pending write the camera shows: its event's latency; older ones are superseded.
    for (unsigned i = L.head; i != L.tail; --i) {
      const Lat::W& w = L.w[(i - 1) % 32];
      if (std::fabs(g_cam.x - w.x) < 0.05f && std::fabs(g_cam.y - w.y) < 0.05f) {
        const double ms = (t - w.t) * 1000;
        ++L.n;
        L.sum += ms;
        L.max = std::max(L.max, ms);
        L.tail = i;
        break;
      }
    }
  }
}

void map_touch_clear_marker() {
  if (title::origins) return;
  clear_marker_async();
}

void map_touch_init() {
  if (title::origins) return;
  const uint8_t* a = reinterpret_cast<const uint8_t*>(base() + kMgrCtorSigRva);
  const uint8_t* b = reinterpret_cast<const uint8_t*>(base() + kMarkerCtorSigRva);
  g_sig_ok = readable(base() + kMgrCtorSigRva, sizeof(kMgrCtorSig)) && !memcmp(a, kMgrCtorSig, sizeof(kMgrCtorSig)) &&
             readable(base() + kMarkerCtorSigRva, sizeof(kMarkerCtorSig)) &&
             !memcmp(b, kMarkerCtorSig, sizeof(kMarkerCtorSig));
  ACO_LOG("map: %s", g_sig_ok ? "WorldMapManager and CustomMarkerModule match 1.5.6: direct map ready"
                               : "signatures differ from Odyssey 1.5.6: the map stays the game's");
  quiver_touch_on_action(on_action);
  // Until a phone says it streams gestures, the layout for older phone apps (screen_init sent
  // touch.json as it is).
  load_layouts();
  send_layout(false);
  quiver_touch_on_viewport(on_viewport);
  if (!lab_active()) return;
  lab_verb("map", [](const std::vector<std::string>&, bool&) -> std::string {
    std::lock_guard lk(g_mu);
    Engine e;
    char buf[1024];
    const bool ok = engine(&e);
    const float* p = ok ? fptr(e.ent + kEntityPos) : nullptr;
    snprintf(buf, sizeof(buf),
             "{\"sig\":%d,\"engine\":%d,\"map\":%d,\"held\":%d,\"centre\":[%.2f,%.2f,%.2f],\"min\":%.2f,\"max\":%.2f,"
             "\"hw\":%.2f,\"off\":%.3f,\"cam\":{\"ok\":%d,\"x\":%.2f,\"y\":%.2f,\"h\":%.2f,\"fov\":%.3f,\"aspect\":%.4f},"
             "\"down\":%d,\"coast\":%d,\"spring\":%d,\"v\":[%.1f,%.1f],\"d\":%.2f,"
             "\"events\":{\"press\":%u,\"value\":%u,\"release\":%u,\"timeout\":%u,\"fling\":%u,\"hold\":%u,\"clear\":%u},"
             "\"latency_ms\":{\"n\":%u,\"avg\":%.1f,\"max\":%.1f},\"last\":%s,\"sheet\":%.3f,\"reveals\":%u}",
             g_sig_ok, ok, g_map, H.on, p ? p[0] : 0, p ? p[1] : 0, p ? p[2] : 0, ok ? *fptr(e.mgr + kMgrMinH) : 0,
             ok ? *fptr(e.mgr + kMgrMaxH) : 0, H.hw, H.off, g_cam.ok, g_cam.x, g_cam.y, g_cam.h,
             2 * std::atan(g_cam.tanv) * 57.29578f, g_cam.aspect, G.down, M.coast, M.spring, M.vx, M.vy, M.d,
             S.presses, S.values, S.releases, S.timeouts, S.flings, S.holds, S.clears, L.n, L.n ? L.sum / L.n : 0.0,
             L.max, json_str(S.last).c_str(), g_sheet_top.load(), R.n);
    std::string out = buf;
    float px = -1, py = -1;
    if (pointer_raw(&px, &py)) {
      char b[64];
      snprintf(b, sizeof(b), ",\"pointer\":[%.3f,%.3f]", px, py);
      out.insert(out.size() - 1, b);
    }
    return out;
  });
  // map_gesture <press|value|release> <value> <x> <y>: one event, as the phone's action.
  lab_verb("map_gesture", [](const std::vector<std::string>& a, bool& ok) -> std::string {
    if (a.size() < 4) return lab_error(ok, "map_gesture <press|value|release> <value> <x> <y>");
    const int ph = a[0] == "press" ? 1 : a[0] == "release" ? 2 : 3;
    on_action("map.gesture", ph, float(atof(a[1].c_str())), float(atof(a[2].c_str())), float(atof(a[3].c_str())));
    return "";
  });
  // map_stream <x0> <y0> <x1> <y1> <scale> <ms> [release_pause_ms]: a whole gesture at 120 Hz,
  // the centroid moving linearly and the span's ratio reaching <scale>.
  lab_verb("map_stream", [](const std::vector<std::string>& a, bool& ok) -> std::string {
    if (a.size() < 6) return lab_error(ok, "map_stream <x0> <y0> <x1> <y1> <scale> <ms> [pause_ms]");
    const float x0 = float(atof(a[0].c_str())), y0 = float(atof(a[1].c_str()));
    const float x1 = float(atof(a[2].c_str())), y1 = float(atof(a[3].c_str()));
    const float v1 = std::log2(float(atof(a[4].c_str()))) / 8.0f;
    const int ms = atoi(a[5].c_str()), pause = a.size() > 6 ? atoi(a[6].c_str()) : 0;
    on_action("map.gesture", 1, 0, x0, y0);
    const double t0 = now_s();
    for (;;) {
      Sleep(8);
      const float f = std::min(1.0f, float((now_s() - t0) * 1000 / std::max(1, ms)));
      on_action("map.gesture", 3, v1 * f, x0 + (x1 - x0) * f, y0 + (y1 - y0) * f);
      if (f >= 1) break;
    }
    if (pause) Sleep(pause);
    on_action("map.gesture", 2, v1, x1, y1);
    return "";
  });
  lab_verb("map_click", [](const std::vector<std::string>& a, bool& ok) -> std::string {
    if (a.size() < 2) return lab_error(ok, "map_click <x> <y> [left|right|move]");
    const std::string b = a.size() > 2 ? a[2] : "left";
    if (b == "move")
      point_at(float(atof(a[0].c_str())), float(atof(a[1].c_str())));
    else
      click(float(atof(a[0].c_str())), float(atof(a[1].c_str())), b == "right");
    return "";
  });
  lab_verb("map_hold", [](const std::vector<std::string>& a, bool& ok) -> std::string {
    if (a.size() < 2) return lab_error(ok, "map_hold <x> <y>");
    on_action("map.hold", 1, 0, float(atof(a[0].c_str())), float(atof(a[1].c_str())));
    on_action("map.hold", 2, 0, float(atof(a[0].c_str())), float(atof(a[1].c_str())));
    return "";
  });
  lab_verb("map_wheel", [](const std::vector<std::string>& a, bool& ok) -> std::string {
    if (a.size() < 3) return lab_error(ok, "map_wheel <x> <y> <delta>");
    point_at(float(atof(a[0].c_str())), float(atof(a[1].c_str())));
    Sleep(60);
    wheel(atoi(a[2].c_str()));
    return "";
  });
  lab_verb("map_clear", [](const std::vector<std::string>&, bool&) { return json_str(clear_marker()); });
  lab_verb("map_marker", [](const std::vector<std::string>& a, bool&) -> std::string {
    float m[3];
    if (!marker(m, !a.empty())) return "null";
    char b[96];
    snprintf(b, sizeof(b), "[%.2f,%.2f,%.2f]", m[0], m[1], m[2]);
    return b;
  });
}

}  // namespace aco

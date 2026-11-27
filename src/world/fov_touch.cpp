#include "world/fov_touch.h"

#include <windows.h>
#include <d3d11.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "core/config.h"
#include "core/display.h"
#include "core/d3d11_title.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/quiver.h"
#include "dlss/upscaler.h"
#include "fg/camera.h"

namespace aco {
namespace {

// ---- Odyssey 1.5.6 (RVAs; docs/TOUCH.md, "Field of view", has how each was found) ---------------
// GameSetting (TypeInfo "GameSetting", size 0x3b0, vtable 0x4168228): one instance, returned by
// 0x18e1950 (mov rax, [rip -> 0x59f0ec0]; ret). Its reflected float FOVMultiplier (+0x344) is the
// live FOV scale: the ini loader (0x36f396b) reads [Options] FOVScale into it (cvtsd2ss; movss
// [rbx+0x344] at 0x36f4671), the Options page's Reset puts 1.0 there (0x2f1bfc6), photo mode copies
// it at entry (PhotoModeManager +0x288, 0x2c3afcb), and the frame's camera data takes it each frame
// beside the camera's own angle (0x1a1815b).
constexpr uintptr_t kGsGetterRva = 0x18e1950, kGsPtrRva = 0x59f0ec0, kGsVtRva = 0x4168228;
constexpr uintptr_t kGsFov = 0x344;
constexpr uint8_t kGetterSig[] = {0x48, 0x8b, 0x05, 0x69, 0xf5, 0x10, 0x04, 0xc3};
constexpr uintptr_t kIniLoadSigRva = 0x36f4671;  // xorps xmm1,xmm1; cvtsd2ss xmm1,xmm0; movss [rbx+0x344],xmm1
constexpr uint8_t kIniLoadSig[] = {0x0f, 0x57, 0xc9, 0xf2, 0x0f, 0x5a, 0xc8, 0xf3, 0x0f, 0x11, 0x8b, 0x44, 0x03, 0x00, 0x00};

// The Options page's Field of View range (FieldOfViewOptionViewModel, vtable 0x443a7a0: value, min,
// max and step at +0x298..+0x2a4 from the page's data, not in the code). Read live with
// `menu options`: 0.85..1.15, step 0.01. The saved value always lies inside the range used
// (lo/hi widen to it).
constexpr float kFovMin = 0.85f, kFovMax = 1.15f;

// The wide end follows the window's shape (docs/TOUCH.md, "Field of view", "Portrait"). Odyssey
// keeps the vertical angle whatever the aspect (Hor+, live): the frame's vertical FOV is the
// camera's own angle x the scale, so a portrait phone (9:19.5) saw 24-28 degrees across at
// 1.0-1.15. A window narrower than 16:9 may widen until its horizontal angle is the one a 16:9
// window gets at the option's maximum (about 89 degrees), up to kFovCap. Landscape at 16:9 or
// wider keeps the option's own range.
constexpr double kBaseVfovDeg = 50.3;  // live: the camera's vertical angle at scale 1 (45.0 in some states)
constexpr double kWideAspect = 16.0 / 9.0;
// The widest scale in any shape. Live in portrait (331x720): 2.0 is 90-100.6 degrees tall and
// 49-58 across, with nothing missing at the edges; 2.4 (108-121 tall) visibly stretches the
// picture's top and bottom. The game takes any scale (2.9 gave 130.5 degrees), so this is taste.
constexpr float kFovCap = 2.0f;

constexpr double kGestureTimeout = 0.25;  // no Value for this long ends a gesture (a lost Release)

const char kStreamPinch[] = R"("pinch": {"action": "dt.fov", "at": "point"})";
const char kOldPinch[] = R"("pinch": null)";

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
double now_s() {
  LARGE_INTEGER c, f;
  QueryPerformanceCounter(&c);
  QueryPerformanceFrequency(&f);
  return double(c.QuadPart) / double(f.QuadPart);
}

bool g_sig_ok = false;
std::mutex g_mu;

// The session's view. `saved` is the person's own value (what the ini and the Options page hold);
// `session` the pinched one (0 = none). While Aegis's value is in the game (`written`), `wrote` is
// exactly what it put there, so a different value means the game wrote one itself.
struct State {
  float saved = 0;
  float session = 0;
  bool written = false;
  float wrote = 0;
  bool allowed = false;  // the screen keeps the session's view (the world)
  // the gesture
  bool down = false;
  float anchor = 1;  // the scale at Press
  double last = 0;
  // diagnostics
  unsigned presses = 0, values = 0, releases = 0, timeouts = 0, adopted = 0, restores = 0;
  float frame_fov = 0;     // the frame camera's vertical field of view, degrees
  float frame_aspect = 0;  // and its aspect (width / height)
  float aspect = 0;        // the game window's client aspect (0 = not known)
  bool probe = false;      // lab: `fov probe` writes a scale outside the range
} S;

float* fov_ptr() {
  if (!g_sig_ok) return nullptr;
  const uintptr_t pp = base() + kGsPtrRva;
  if (!readable(pp, 8)) return nullptr;
  const uintptr_t gs = *reinterpret_cast<uintptr_t*>(pp);
  if (!readable(gs, 8) || *reinterpret_cast<uintptr_t*>(gs) != base() + kGsVtRva || !writable(gs + kGsFov, 4))
    return nullptr;
  float* f = reinterpret_cast<float*>(gs + kGsFov);
  return std::isfinite(*f) && *f > 0.3f && *f < 3.0f ? f : nullptr;
}

constexpr double kPi = 3.14159265358979;
double rad(double deg) { return deg * kPi / 180.0; }

// The widest scale for a window of this aspect (width / height).
float wide_end(float aspect) {
  if (!(aspect > 0.05f) || aspect >= kWideAspect) return kFovMax;
  const double t = std::tan(rad(kBaseVfovDeg * kFovMax) / 2) * kWideAspect;  // 16:9's widest: tan(h / 2)
  const double v = 2 * std::atan(t / aspect) * 180.0 / kPi;                   // the vertical angle giving it
  return std::clamp(float(v / kBaseVfovDeg), kFovMax, kFovCap);
}

float lo() { return std::min(kFovMin, S.saved > 0 ? S.saved : kFovMin); }
float hi() { return std::max(wide_end(S.aspect), S.saved); }

// Screens where the pinched view stays: the world, Ikaros, meditation and photo mode (which copies
// the scale as it opens). Everything else gets the saved value: menus (the Options page among
// them), the map, dialogue and cinematics, Learn More, loading.
bool world_context(const std::string& ctx) {
  const std::string first = ctx.substr(0, ctx.find(','));
  return first == "explore" || first == "ikaros" || first == "meditate" || first == "photo";
}

// Puts the right value in the game (g_mu held).
void sync(float* f) {
  if (!f) return;
  if (S.written && *f != S.wrote) {
    // The game wrote its own (the Options page, the ini): that is the person's value now.
    ACO_LOG("fov: the game set %.3f (Aegis had %.3f): the new saved value, the pinch dropped", *f, S.wrote);
    S.saved = *f;
    S.session = 0;
    S.written = false;
    ++S.adopted;
    return;
  }
  if (!S.written) S.saved = *f;
  const bool want = S.allowed && S.session > 0 && config().touch_fov;
  if (want && !S.probe && S.session > hi()) {
    // The window turned wider (portrait to landscape): the session's view into the new range.
    ACO_LOG("fov: the window is %.3f wide: the session's %.3f clamped to %.3f", S.aspect, S.session, hi());
    S.session = hi();
  }
  if (want) {
    if (!S.written || S.wrote != S.session) {
      *f = S.session;
      S.wrote = S.session;
      S.written = true;
    }
  } else if (S.written) {
    *f = S.saved;
    S.written = false;
    ++S.restores;
    ACO_LOG("fov: the saved %.3f back (%s)", S.saved, S.session > 0 ? "left the world" : "no pinch");
  }
}

void set_session(float v) {
  S.probe = false;
  S.session = std::clamp(v, lo(), hi());
  sync(fov_ptr());
}

bool on_action(const char* id, int phase, float value, float, float) {
  if (strcmp(id, "dt.fov") != 0) return false;
  std::lock_guard lk(g_mu);
  float* f = fov_ptr();
  if (!f || !config().touch_fov) return true;
  sync(f);
  const double t = now_s();
  if (phase == 1) {
    ++S.presses;
    S.down = true;
    S.anchor = S.session > 0 ? S.session : S.saved;
  } else if (phase == 3) {
    ++S.values;
    S.down = true;  // a Value after the timeout carries on from the same anchor
  } else if (phase == 2) {
    ++S.releases;
    S.down = false;
  }
  S.last = t;
  if (phase != 1 && S.allowed) {
    // Spread (value > 0) = closer = a narrower view: the scale follows the fingers' span.
    set_session(S.anchor * std::exp2(-8.0f * std::clamp(value, -1.0f, 1.0f)));
  }
  return true;
}

void on_viewport(const TouchView& v) {
  if (!v.orientation.empty()) return;
  std::lock_guard lk(g_mu);
  if (S.session > 0) ACO_LOG("fov: the phone left: the saved view back");
  S.session = 0;
  S.down = false;
  S.probe = false;
  sync(fov_ptr());
}

void read_frame_fov() {
  ID3D11Texture2D* depth = nullptr;
  uint32_t w, h;
  FgCamera fc;
  uint64_t age = 0;
  if (!upscaler_pick_source(&depth, &w, &h, &fc, &age)) return;
  depth->Release();
  const CamOut c = camera_from(fc, true);
  if (c.ok && age <= 1 && c.fov > 0.05f && c.fov < 3.0f) {
    S.frame_fov = c.fov * 57.29578f;
    S.frame_aspect = c.aspect;
  }
}

std::string status_json() {
  float* f = fov_ptr();
  std::string ctx;
  quiver_touch_context_said(&ctx);
  const double hfov = S.frame_fov > 0 && S.frame_aspect > 0
                          ? 2 * std::atan(std::tan(rad(S.frame_fov) / 2) * S.frame_aspect) * 180.0 / kPi
                          : 0;
  char b[1024];
  snprintf(b, sizeof(b),
           "{\"sig\":%d,\"on\":%d,\"game\":%.4f,\"saved\":%.4f,\"session\":%.4f,\"written\":%d,\"allowed\":%d,"
           "\"context\":%s,\"range\":[%.3f,%.3f],\"window_aspect\":%.4f,\"probe\":%d,\"frame_fov_deg\":%.3f,"
           "\"frame_aspect\":%.4f,\"frame_hfov_deg\":%.3f,\"down\":%d,"
           "\"events\":{\"press\":%u,\"value\":%u,\"release\":%u,\"timeout\":%u,\"adopted\":%u,\"restores\":%u}}",
           g_sig_ok, config().touch_fov, f ? *f : 0.0f, S.saved, S.session, S.written, S.allowed,
           json_str(ctx).c_str(), lo(), hi(), S.aspect, S.probe, S.frame_fov, S.frame_aspect, hfov, S.down, S.presses, S.values, S.releases, S.timeouts,
           S.adopted, S.restores);
  return b;
}

}  // namespace

bool fov_touch_old_layout(std::string& layout) {
  bool any = false;
  for (size_t i = layout.find(kStreamPinch); i != std::string::npos; i = layout.find(kStreamPinch, i)) {
    layout.replace(i, sizeof(kStreamPinch) - 1, kOldPinch);
    any = true;
  }
  return any;
}

void fov_touch_on_present() {
  if (!g_sig_ok) return;
  std::string ctx;
  const bool said = quiver_touch_context_said(&ctx);
  int cw = 0, ch = 0;
  const float aspect = display_real_client(&cw, &ch) ? float(cw) / float(ch) : 0.0f;
  std::lock_guard lk(g_mu);
  S.allowed = said && world_context(ctx);
  S.aspect = aspect;
  if (S.down && now_s() - S.last > kGestureTimeout) {
    S.down = false;
    ++S.timeouts;
  }
  sync(fov_ptr());
  if (lab_active()) read_frame_fov();
}

void fov_touch_shutdown() {
  if (!g_sig_ok) return;
  // At exit the other threads are gone: one may have died holding the lock.
  std::unique_lock lk(g_mu, std::try_to_lock);
  S.session = 0;
  S.allowed = false;
  sync(fov_ptr());
}

void fov_touch_init() {
  if (title::origins) return;
  const uintptr_t b = base();
  g_sig_ok = readable(b + kGsGetterRva, sizeof(kGetterSig)) &&
             !memcmp(reinterpret_cast<const void*>(b + kGsGetterRva), kGetterSig, sizeof(kGetterSig)) &&
             readable(b + kIniLoadSigRva, sizeof(kIniLoadSig)) &&
             !memcmp(reinterpret_cast<const void*>(b + kIniLoadSigRva), kIniLoadSig, sizeof(kIniLoadSig));
  ACO_LOG("fov: %s", g_sig_ok ? "GameSetting's FOV scale matches 1.5.6: pinch to zoom ready"
                               : "signatures differ from Odyssey 1.5.6: no pinch to zoom");
  if (!g_sig_ok) return;
  quiver_touch_on_action(on_action);
  quiver_touch_on_viewport(on_viewport);
  if (!lab_active()) return;
  // fov | fov set <scale> | fov probe <scale> | fov clear | fov gesture <press|value|release> <v>
  lab_verb("fov", [](const std::vector<std::string>& a, bool& ok) -> std::string {
    if (!a.empty() && a[0] == "set" && a.size() > 1) {
      std::lock_guard lk(g_mu);
      if (!fov_ptr()) return lab_error(ok, "no GameSetting");
      sync(fov_ptr());
      set_session(float(atof(a[1].c_str())));
    } else if (!a.empty() && a[0] == "probe" && a.size() > 1) {
      // A scale outside the range (still inside fov_ptr's sanity range), to see how the game
      // takes it; the next set, clear or gesture ends it.
      std::lock_guard lk(g_mu);
      if (!fov_ptr()) return lab_error(ok, "no GameSetting");
      sync(fov_ptr());
      S.session = std::clamp(float(atof(a[1].c_str())), 0.31f, 2.99f);
      S.probe = true;
      sync(fov_ptr());
    } else if (!a.empty() && a[0] == "clear") {
      std::lock_guard lk(g_mu);
      S.session = 0;
      S.probe = false;
      sync(fov_ptr());
    } else if (!a.empty() && a[0] == "gesture" && a.size() > 1) {
      const int ph = a[1] == "press" ? 1 : a[1] == "release" ? 2 : 3;
      on_action("dt.fov", ph, a.size() > 2 ? float(atof(a[2].c_str())) : 0.0f, 0.5f, 0.5f);
    } else if (!a.empty()) {
      return lab_error(ok, "fov [set <scale> | probe <scale> | clear | gesture <press|value|release> <v>]");
    }
    std::lock_guard lk(g_mu);
    return status_json();
  });
}

}  // namespace aco

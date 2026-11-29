#include "world/hud.h"

#include <windows.h>
#include <d3d11_1.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/config.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/quiver.h"
#include "core/screen.h"
#include "core/vswap.h"
#include "stereo/stereo.h"
#include "ui/hud.h"
#include "world/loc.h"
#include "world/walk_to.h"

namespace aco {
namespace {

// ---- ACOdyssey.exe 1.5.6 (static, docs/TOUCH.md "The HUD"; type and property names from the engine's
// TypeInfo and reflection tables, property names by CRC32 where they were found) ----
constexpr unsigned kUpdateSlot = 36;            // a HUD module's per-frame update (vtable +0x120)
constexpr uintptr_t kCompassVt = 0x4417f20;     // HUDCompassModule
constexpr uintptr_t kCompassUpdate = 0x2e54cd0;
constexpr uintptr_t kTrackerVt = 0x4423d58;     // HUDDiscoveryModeTourTrackerModule
constexpr uintptr_t kTrackerUpdate = 0x2e55170;
// The compass's entries: HUDCompassIconData (an icon) and HUDCompassCardinalPointIconData (N, E, S,
// W). Their slot 14 updates one entry (its view model's Distance, Angle, Height); the compass module's
// update calls it for every entry it shows (0x2e59cc0, through vtable +0x70).
constexpr unsigned kEntrySlot = 14;
constexpr uintptr_t kIconVt = 0x44221b0, kIconUpdate = 0x2e54ba0;
constexpr uintptr_t kPointVt = 0x4422258, kPointUpdate = 0x2e54b00;
constexpr uintptr_t kIconVmVt = 0x4422040;     // HUDCompassIconViewModel
constexpr uintptr_t kTrackerVmVt = 0x4423f08;  // HUDDiscoveryModeTourTrackerViewModel
// Entry: +0x08 the module, +0x18 its view model (a handle), +0x21 out of range, +0x28 the icon's
// controller (a handle; UIIconsController, +0x48 its icon type), +0x2c (a cardinal point) its direction.
// View model: +0x20 Texture, +0x30 Distance, +0x34 Range, +0x38 Angle, +0x3c Height, +0x40 shown,
// +0x43 IsMarked, +0x46 the one nearest the centre (the game shows its distance), +0x47 hidden.
// Module: +0x1f0 the camera's position, +0x23c the view direction (x, y, normalised), +0x260 the
// compass's half width (the Angle units).
// Tour tracker module: +0x1f8 its view model (a handle): +0x20 TourIcon, +0x28 TourTitle (a string
// id), +0x2c StationCount (the tour's stations), +0x30 the stations done (counted up to the first not
// done: 0x2e5d08c), +0x34 all done, +0x35 IsTourActive, +0x36 (set as the panel hides).
const uint8_t kCompassSig[16] = {0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9, 0xe8, 0x12, 0xbe, 0x0d, 0x00, 0x80, 0xbb};
const uint8_t kTrackerSig[16] = {0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9, 0xe8, 0x72, 0xb9, 0x0d, 0x00, 0x80, 0xbb};
const uint8_t kIconSig[16] = {0x48, 0x89, 0x5c, 0x24, 0x20, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xec, 0x60, 0x48, 0x8b};
const uint8_t kPointSig[16] = {0x40, 0x53, 0x48, 0x83, 0xec, 0x40, 0x48, 0x8b, 0x05, 0xb3, 0x60, 0x83, 0x02, 0x48, 0x33, 0xc4};

uintptr_t base() { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }
bool readable(uintptr_t p, size_t n) {
  if (p < 0x10000) return false;
  MEMORY_BASIC_INFORMATION mbi{};
  if (!VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
  if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
  return p + n <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
}
template <typename T>
T rd(uintptr_t p) {
  T v{};
  if (readable(p, sizeof(T))) memcpy(&v, reinterpret_cast<void*>(p), sizeof(T));
  return v;
}
// The engine's handles: {object, meta}; the object is valid while bit 31 of meta is set.
uintptr_t deref(uintptr_t handle) {
  if (!readable(handle, 16)) return 0;
  return (rd<uint64_t>(handle + 8) & 0x80000000ull) ? rd<uintptr_t>(handle) : 0;
}
uintptr_t vt_rva(uintptr_t obj) {
  const uintptr_t v = rd<uintptr_t>(obj);
  return v > base() ? v - base() : 0;
}
double now_s() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
bool has_word(const std::string& list, const char* word) {
  const size_t n = strlen(word);
  for (size_t i = 0; i <= list.size();) {
    size_t e = list.find(',', i);
    if (e == std::string::npos) e = list.size();
    if (e - i == n && list.compare(i, n, word) == 0) return true;
    i = e + 1;
  }
  return false;
}
std::string hex(uintptr_t v) {
  char b[24];
  snprintf(b, sizeof(b), "\"%llx\"", static_cast<unsigned long long>(v));
  return b;
}

// ---- what the game's HUD holds, copied on its UI thread ----
struct Icon {
  uintptr_t entry = 0, vm = 0, ctrl_vt = 0;
  int type = -1;  // the controller's icon type
  float dist = 0, range = 0, angle = 0, height = 0;
  uint8_t flags[9] = {};  // view model +0x40..+0x48
  bool out = false;       // the entry is out of range (+0x21)
  bool point = false;     // a cardinal point
  float dir[2] = {};      // a cardinal point's direction
  uint64_t texture = 0;
};
struct Compass {
  uintptr_t module = 0;
  float fwd[2] = {};
  float half = 0;  // the compass's half width, in Angle units
  std::vector<Icon> icons;
  uint64_t updates = 0;
  ULONGLONG at = 0;  // GetTickCount64 of the last update
};
struct Tour {
  uintptr_t module = 0, vm = 0;
  uint32_t title = 0;
  int a = 0, b = 0;  // +0x2c, +0x30
  uint8_t flags[3] = {};
  uint64_t icon = 0;
  uint64_t updates = 0;
  ULONGLONG at = 0;
};
std::mutex g_mu;
Compass g_compass;
Tour g_tour;
// Entries seen during the compass update now running (UI thread only).
std::vector<Icon> g_collect;
bool g_collecting = false;

using UpdateFn = void(__fastcall*)(uintptr_t);
using EntryFn = void(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
UpdateFn g_compass_update = nullptr, g_tracker_update = nullptr;
EntryFn g_icon_update = nullptr, g_point_update = nullptr;
std::atomic<int> g_hooked{0};  // 0 not tried, 1 in, -1 mismatch

// Each object is checked readable once, then read directly (this runs for every entry, every frame).
template <typename T>
T at(uintptr_t p) {
  T v;
  memcpy(&v, reinterpret_cast<const void*>(p), sizeof(T));
  return v;
}
Icon read_entry(uintptr_t e, bool point) {
  Icon ic;
  ic.entry = e;
  ic.point = point;
  if (!readable(e, 0x38)) return ic;
  ic.out = at<uint8_t>(e + 0x21) != 0;
  const uintptr_t vm = deref(at<uintptr_t>(e + 0x18));
  if (vm && readable(vm, 0x50) && at<uintptr_t>(vm) == base() + kIconVmVt) {
    ic.vm = vm;
    ic.texture = at<uint64_t>(vm + 0x20);
    ic.dist = at<float>(vm + 0x30), ic.range = at<float>(vm + 0x34);
    ic.angle = at<float>(vm + 0x38), ic.height = at<float>(vm + 0x3c);
    memcpy(ic.flags, reinterpret_cast<const void*>(vm + 0x40), sizeof(ic.flags));
  }
  if (point) {
    ic.dir[0] = at<float>(e + 0x2c), ic.dir[1] = at<float>(e + 0x30);
  } else if (const uintptr_t c = deref(at<uintptr_t>(e + 0x28)); c && readable(c, 0x50)) {
    ic.ctrl_vt = vt_rva(c);
    ic.type = at<int>(c + 0x48);
  }
  return ic;
}

void __fastcall icon_hook(uintptr_t e, uintptr_t a, uintptr_t b, uintptr_t c) {
  g_icon_update(e, a, b, c);
  if (g_collecting && g_collect.size() < 128) g_collect.push_back(read_entry(e, false));
}
void __fastcall point_hook(uintptr_t e, uintptr_t a, uintptr_t b, uintptr_t c) {
  g_point_update(e, a, b, c);
  if (g_collecting && g_collect.size() < 128) g_collect.push_back(read_entry(e, true));
}
void __fastcall compass_hook(uintptr_t m) {
  g_collect.clear();
  g_collecting = rd<uintptr_t>(m) == base() + kCompassVt;
  g_compass_update(m);
  g_collecting = false;
  if (rd<uintptr_t>(m) != base() + kCompassVt) return;
  std::lock_guard lk(g_mu);
  g_compass.module = m;
  g_compass.fwd[0] = rd<float>(m + 0x23c), g_compass.fwd[1] = rd<float>(m + 0x240);
  g_compass.half = rd<float>(m + 0x260);
  // An update that touched no entry (the compass hidden) keeps the last ones.
  if (!g_collect.empty()) g_compass.icons.swap(g_collect);
  ++g_compass.updates;
  g_compass.at = GetTickCount64();
}
void __fastcall tracker_hook(uintptr_t m) {
  g_tracker_update(m);
  if (rd<uintptr_t>(m) != base() + kTrackerVt) return;
  Tour t;
  t.module = m;
  const uintptr_t vm = deref(rd<uintptr_t>(m + 0x1f8));
  if (vm && vt_rva(vm) == kTrackerVmVt) {
    t.vm = vm;
    t.icon = rd<uint64_t>(vm + 0x20);
    t.title = rd<uint32_t>(vm + 0x28);
    t.a = rd<int>(vm + 0x2c), t.b = rd<int>(vm + 0x30);
    for (int i = 0; i < 3; ++i) t.flags[i] = rd<uint8_t>(vm + 0x34 + i);
  }
  std::lock_guard lk(g_mu);
  t.updates = g_tour.updates + 1;
  t.at = GetTickCount64();
  g_tour = t;
}

bool swap_slot(uintptr_t vt, unsigned slot, uintptr_t expect, const uint8_t* sig, void* fn, void** original) {
  auto* p = reinterpret_cast<uintptr_t*>(base() + vt + slot * 8);
  if (!readable(base() + expect, 16) || memcmp(reinterpret_cast<void*>(base() + expect), sig, 16) ||
      !readable(reinterpret_cast<uintptr_t>(p), 8) || *p != base() + expect)
    return false;
  DWORD old;
  if (!VirtualProtect(p, 8, PAGE_READWRITE, &old)) return false;
  *original = reinterpret_cast<void*>(*p);
  *p = reinterpret_cast<uintptr_t>(fn);
  VirtualProtect(p, 8, old, &old);
  return true;
}
bool install_hooks() {
  if (g_hooked.load()) return g_hooked.load() > 0;
  // All four match before any goes in.
  const struct {
    uintptr_t vt;
    unsigned slot;
    uintptr_t fn;
    const uint8_t* sig;
  } want[] = {{kCompassVt, kUpdateSlot, kCompassUpdate, kCompassSig},
              {kTrackerVt, kUpdateSlot, kTrackerUpdate, kTrackerSig},
              {kIconVt, kEntrySlot, kIconUpdate, kIconSig},
              {kPointVt, kEntrySlot, kPointUpdate, kPointSig}};
  for (const auto& w : want) {
    const uintptr_t slot = base() + w.vt + w.slot * 8;
    if (!readable(base() + w.fn, 16) || memcmp(reinterpret_cast<void*>(base() + w.fn), w.sig, 16) ||
        !readable(slot, 8) || *reinterpret_cast<uintptr_t*>(slot) != base() + w.fn) {
      g_hooked.store(-1);
      ACO_LOG("hud: vtable +%llx slot %u does not match ACOdyssey.exe 1.5.6: the game's HUD stays",
              static_cast<unsigned long long>(w.vt), w.slot);
      return false;
    }
  }
  bool ok = swap_slot(kIconVt, kEntrySlot, kIconUpdate, kIconSig, reinterpret_cast<void*>(&icon_hook),
                      reinterpret_cast<void**>(&g_icon_update));
  ok = ok && swap_slot(kPointVt, kEntrySlot, kPointUpdate, kPointSig, reinterpret_cast<void*>(&point_hook),
                       reinterpret_cast<void**>(&g_point_update));
  ok = ok && swap_slot(kTrackerVt, kUpdateSlot, kTrackerUpdate, kTrackerSig, reinterpret_cast<void*>(&tracker_hook),
                       reinterpret_cast<void**>(&g_tracker_update));
  ok = ok && swap_slot(kCompassVt, kUpdateSlot, kCompassUpdate, kCompassSig, reinterpret_cast<void*>(&compass_hook),
                       reinterpret_cast<void**>(&g_compass_update));
  g_hooked.store(ok ? 1 : -1);
  ACO_LOG("hud: compass and tour tracker hooks %s", ok ? "in" : "failed");
  return ok;
}

// ---- the tour's title, resolved off the render thread ----
std::mutex g_title_mu;
uint32_t g_title_id = 0;
std::u32string g_title;
bool g_title_busy = false;
std::u32string title_for(uint32_t id) {
  std::lock_guard lk(g_title_mu);
  if (id == g_title_id) return g_title;
  if (!g_title_busy && id) {
    g_title_busy = true;
    std::thread([id] {
      const std::u32string t = ui::decode_ui_text(loc_text_utf8(id));
      std::lock_guard lk(g_title_mu);
      g_title_id = id, g_title = t, g_title_busy = false;
    }).detach();
  }
  return {};
}

// ---- the game's HUD left out: rectangles cleared from its UI layer at the composite ----
// A rectangle in units of the UI layer's short side / 1080 (landscape: its height, portrait: its
// width), from the top and from the left edge or the centre.
struct Hole {
  bool centre = false;
  float x = 0, y = 0, w = 0, h = 0;
};
constexpr int kHoles = 4;
struct Holes {
  int n = 0;
  Hole h[kHoles];
};
// Measured live (docs/TOUCH.md, "The HUD"): the tour panel at the top left, the compass at the top centre.
Holes g_holes_land{2, {{false, 0, 30, 430, 120}, {true, -380, 10, 760, 110}}};
Holes g_holes_port{2, {{false, 0, 120, 900, 180}, {false, 0, 50, 1080, 190}}};
std::mutex g_holes_mu;
std::atomic<bool> g_cut{false};  // the HUD is drawn: cut the game's out
std::atomic<unsigned> g_hole_mask{~0u};  // which holes apply now (hole 0, the tour panel, not over the guide's card)
std::atomic<unsigned> g_cuts{0};
constexpr UINT kUiSlot = 85;  // UICompositingParameters_texture0 (PS ui-composite)
struct Layer {
  ID3D11Texture2D* tex = nullptr;
  ID3D11ShaderResourceView* srv = nullptr;
  ID3D11RenderTargetView* rtv = nullptr;
  D3D11_TEXTURE2D_DESC desc{};
  DXGI_FORMAT view = DXGI_FORMAT_UNKNOWN;
} g_layer;
std::mutex g_layer_mu;

// ---- the HUD's state (Present and the phone's taps) ----
std::mutex g_st_mu;
struct State {
  double card_until = 0;   // the card shows until then
  bool card_auto = false;  // opened by the game (a tour start, a station done), not a tap
  bool card_pending = false;  // an event to show once the HUD is up
  double pending_at = 0;
  bool tray = false;
  double tray_until = 0;
  unsigned serial = 1;
  float card_fade = 0;
  double last = 0;
  double shown_since = 0;  // the HUD with its chip has been drawn since
} g_st;
constexpr double kAutoCard = 4.0, kTapCard = 6.0, kTrayIdle = 8.0;

// The tour's events, from the tracker's view model.
struct Seen {
  bool known = false, active = false;
  uint32_t title = 0;
  int done = 0;
  double since = 0;  // the tracker came back (a load): its first readings are no events
} g_seen;
constexpr double kLoadGrace = 10.0, kPendingFor = 60.0, kSettle = 0.8;

std::atomic<int> g_force{-1};  // lab: 1 drawn without a phone, 0 never, -1 the option and the phone
std::atomic<bool> g_wanted{false};   // the HUD replaces the game's on this phone (the context filter)
std::atomic<bool> g_drawn{false};
std::atomic<unsigned> g_taps{0}, g_dropped{0};

// Keys for the tools, pressed for long enough to be sampled (the game reads keys once a frame).
void press_key(WORD vk) {
  std::thread([vk] {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = WORD(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    in.ki.dwFlags = KEYEVENTF_SCANCODE;
    SendInput(1, &in, sizeof(INPUT));
    Sleep(90);
    in.ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP;
    SendInput(1, &in, sizeof(INPUT));
  }).detach();
}
bool in_world(std::string* ctx) {
  return !quiver_touch_context_said(ctx) || ctx->empty() || ctx->rfind("explore", 0) == 0;
}

// hud.<serial>.<key> (and .r for the right eye in stereo): acted on at the Release, as the other cards.
bool on_action(const char* id, int phase, float, float, float) {
  if (strncmp(id, "hud.", 4) != 0) return false;
  if (phase != 2) return true;
  char* e = nullptr;
  const unsigned long serial = strtoul(id + 4, &e, 10);
  if (!e || *e != '.') return true;
  std::string key(e + 1);
  if (key.size() > 2 && key.compare(key.size() - 2, 2, ".r") == 0) key.resize(key.size() - 2);
  const double t = now_s();
  std::string ctx;
  const bool world = in_world(&ctx);
  std::lock_guard lk(g_st_mu);
  // The card's and the tray's cells are only what they were when the phone had them.
  const bool stale = serial != g_st.serial;
  if (stale && (key.rfind("card", 0) == 0 || key.rfind("t.", 0) == 0)) {
    g_dropped.fetch_add(1);
    ACO_LOG("hud: tap %s dropped (the phone has set %u)", id, g_st.serial);
    return true;
  }
  g_taps.fetch_add(1);
  g_st.last = t;
  auto bump = [] { ++g_st.serial; };
  auto close_card = [&] {
    if (g_st.card_until > t) g_st.card_until = 0, bump();
  };
  auto close_tray = [&] {
    if (g_st.tray) g_st.tray = false, bump();
  };
  ACO_LOG("hud: %s", key.c_str());
  if (key == "compass" || key == "card.map") {
    close_card(), close_tray();
    if (!world) ACO_LOG("hud: map refused: not in the world (%s)", ctx.c_str());
    else press_key('M');
  } else if (key == "tour" && world) {
    if (g_st.card_until > t) {
      close_card();
    } else {
      close_tray();
      g_st.card_until = t + kTapCard, g_st.card_auto = false, g_st.card_pending = false;
      bump();
    }
  } else if (key == "card") {
    if (g_st.card_until > t) g_st.card_until = t + kTapCard, g_st.card_auto = false;
  } else if (key == "card.tours" || key == "t.tours") {
    close_card(), close_tray();
    if (world) press_key(VK_TAB);
  } else if (key == "tools" && world) {
    if (g_st.tray) {
      close_tray();
    } else {
      close_card();
      g_st.tray = true, g_st.tray_until = t + kTrayIdle;
      bump();
    }
  } else if (key == "t.ikaros" || key == "t.photo") {
    close_tray();
    if (world) press_key(key == "t.ikaros" ? 'V' : VK_F3);
  } else if (key == "t.torch" || key == "t.meditate") {
    close_tray();
    walk_tool(key == "t.torch" ? "dt.torch" : "dt.meditate");
  }
  return true;
}

// The context word for the phone's layout: `hud_game` in the world while Aegis's HUD isn't drawn, so
// the phone shows its own buttons for the tools (dist/touch/5059/discovery-tour.json, explore-tools).
std::string context_filter(const std::string& d) {
  if (d.rfind("explore", 0) != 0 || g_wanted.load()) return d;
  return d + ",hud_game";
}

// ---- where the frame sits in the phone's video (as the dialogue cards) ----
struct Mapping {
  float fx = 0, fy = 0, fw = 1, fh = 1;
};
ui::Metrics metrics_for(const TouchView* v, float W, float H, bool stereo, bool wide, Mapping* map) {
  if (!v || v->orientation.empty() || !(v->video[2] > 0) || !(v->video[3] > 0)) {
    *map = {};
    return ui::default_metrics(W, H, H > W);
  }
  const float va = v->video[2] / v->video[3], fa = (wide ? 2 * W : W) / H;
  Mapping mp;
  if (fa >= va) mp.fw = 1, mp.fh = va / fa, mp.fy = (1 - mp.fh) * 0.5f;
  else mp.fh = 1, mp.fw = fa / va, mp.fx = (1 - mp.fw) * 0.5f;
  *map = mp;
  ui::Metrics m;
  m.frame_w = W, m.frame_h = H;
  m.px_per_pt = H / (v->video[3] * mp.fh);
  m.portrait = v->orientation == "portrait";
  m.left_hand = v->hand == "left";
  auto fx = [&](float pt) { return ((pt - v->video[0]) / v->video[2] - mp.fx) / mp.fw; };
  auto fy = [&](float pt) { return ((pt - v->video[1]) / v->video[3] - mp.fy) / mp.fh; };
  float x0 = std::clamp(fx(v->safe[0]), 0.0f, 1.0f), x1 = std::clamp(fx(v->safe[0] + v->safe[2]), 0.0f, 1.0f);
  float y0 = std::clamp(fy(v->safe[1]), 0.0f, 1.0f), y1 = std::clamp(fy(v->safe[1] + v->safe[3]), 0.0f, 1.0f);
  if (!(v->safe[2] > 0) || x1 <= x0 || y1 <= y0) x0 = y0 = 0, x1 = y1 = 1;
  if (stereo) x0 = 0, x1 = 1;
  m.safe = {x0 * W, y0 * H, (x1 - x0) * W, (y1 - y0) * H};
  return m;
}
void fmt_item(std::string& out, const ui::Rect& r, float W, float H, const Mapping& mp, bool stereo, int eye,
              const std::string& id, float radius) {
  float x = r.x / W, w = r.w / W;
  if (stereo) x = (eye + x) * 0.5f, w *= 0.5f;
  x = std::clamp(mp.fx + x * mp.fw, 0.0f, 1.0f);
  const float y = std::clamp(mp.fy + r.y / H * mp.fh, 0.0f, 1.0f);
  w = std::clamp(w * mp.fw, 0.0f, 1.0f - x);
  const float h = std::clamp(r.h / H * mp.fh, 0.0f, 1.0f - y);
  char b[256];
  snprintf(b, sizeof(b), "%s{\"kind\":\"item\",\"x\":%.5f,\"y\":%.5f,\"w\":%.5f,\"h\":%.5f,\"id\":\"%s%s\",\"radius\":%.4f}",
           out.empty() ? "" : ",", x, y, w, h, id.c_str(), eye ? ".r" : "", radius);
  out += b;
}

// ---- Present ----
struct Status {
  std::string why = "off", ctx, regions;
  bool active = false, drawn = false, world = false, portrait = false;
  float heading = 0, px_per_pt = 0, frame[2] = {};
  int markers = 0, tracked_type = -1;
  float tracked_m = -1;
  std::string title;
  int done = 0, total = 0;
  bool tour = false, card = false, tray = false;
} g_status;
std::mutex g_status_mu;
ui::DrawList g_list;
uint64_t g_present_n = 0, g_list_frame = 0;

bool wanted(const TouchView* v, std::string* why) {
  const int f = g_force.load();
  if (f == 0) return *why = "forced off", false;
  if (g_hooked.load() < 0) return *why = "no match", false;
  if (!ui::fonts_ready()) return *why = "no fonts", false;
  if (f == 1) return *why = "forced on", true;
  if (!config().touch_hud) return *why = "[touch] hud=game", false;
  if (!v || v->orientation.empty()) return *why = "no phone", false;
  if (!v->items) return *why = "the phone does not press items", false;
  return *why = "on", true;
}

// North is the world's +Y (east +X): degrees clockwise from north. Checked live against the game's
// own cardinal points (docs/TOUCH.md, "The HUD").
float bearing_of(float x, float y) {
  float b = std::atan2(x, y) * 57.2957795f;
  return b < 0 ? b + 360 : b;
}

void overlay(ID3D11Device* dev, ID3D11DeviceContext* imm, ID3D11Texture2D* eye_image, int) {
  if (g_list_frame == g_present_n && !g_list.empty()) ui::render(dev, imm, eye_image, g_list);
}

void update(IDXGISwapChain* sc) {
  ++g_present_n;
  const double t = now_s();
  TouchView view;
  const bool have_view = quiver_touch_view(&view);
  std::string why;
  const bool active = wanted(have_view ? &view : nullptr, &why);
  g_wanted.store(active);
  std::string ctx;
  const bool said = quiver_touch_context_said(&ctx);
  const bool explore = said ? ctx.rfind("explore", 0) == 0 : g_force.load() == 1;
  // The game's tour card or a station's info card is up: their buttons (Start tour, Learn more at the
  // bottom centre, Close and Hide 56 pt down at the top leading corner) sit where the tray would, and in
  // portrait where the chip's row is. A station's view (Close above Learn more): the strip alone.
  const bool portrait = have_view && view.orientation == "portrait";
  const bool game_card = has_word(ctx, "tour_card") || has_word(ctx, "info_card");
  const bool plain = explore && !game_card && !has_word(ctx, "station");
  // The guide's tour card fills the top left, where the game's tour panel is: the panel's cut stays
  // off and the chip with it (live, touch-dt r72: the card's photo was cut).
  const bool guide = has_word(ctx, "tour_card");
  g_hole_mask.store(guide ? ~1u : ~0u);
  const bool chip_ok = plain || (explore && game_card && !guide && !portrait && !has_word(ctx, "station"));
  // Climbing (world/climb.h): the climb layer's buttons take the column above Interact in portrait,
  // where the tray's button is, so the tray stays shut and its button out until she is down.
  const bool tray_ok = plain && !has_word(ctx, "climb");
  Compass c;
  Tour tr;
  {
    std::lock_guard lk(g_mu);
    c = g_compass;
    tr = g_tour;
  }
  const ULONGLONG tick = GetTickCount64();
  const bool fresh = c.updates && tick - c.at < 500;
  // Portrait beside a guide: the game's tour card may reach into the compass's band (not checked live), so the
  // game's HUD stays for that moment.
  const bool draw = active && explore && fresh && !(portrait && guide);

  // The tour: its stations (+0x2c) and those done (+0x30), active from +0x35.
  const bool tour_on = tr.vm && tr.flags[1] && tick - tr.at < 2000;
  const int done = tr.b, total = tr.a;
  {
    std::lock_guard lk(g_st_mu);
    if (tr.vm && tick - tr.at < 2000) {
      if (!g_seen.known) g_seen.since = t;
      const bool started = !g_seen.active || g_seen.title != tr.title;
      if (g_seen.known && tour_on && (started || done > g_seen.done)) {
        if (t - g_seen.since < kLoadGrace) {
          ACO_LOG("hud: the tour read %s after a load (%d/%d): no card", started ? "active" : "on", done, total);
        } else {
          g_st.card_pending = true, g_st.pending_at = t;
          ACO_LOG("hud: %s (%d/%d): the card opens", started ? "a tour started" : "a station is done", done, total);
        }
      }
      const double since = g_seen.known ? g_seen.since : t;
      g_seen = {true, tour_on, tr.title, done, since};
    } else if (tr.updates && tick - tr.at >= 2000) {
      g_seen.known = false;  // the tracker stopped (a loading screen): the next readings start afresh
    }
    // The card opens by itself once the HUD has shown for a moment (a tour starts at the guide's tour
    // card, just before the guide's conversation), and waits again if the HUD goes before it closes.
    if (!(draw && chip_ok)) g_st.shown_since = 0;
    else if (!g_st.shown_since) g_st.shown_since = t;
    const bool settled = g_st.shown_since && t - g_st.shown_since > kSettle;
    if (g_st.card_auto && g_st.card_until > t && !(draw && chip_ok)) {
      g_st.card_until = 0, g_st.card_auto = false, ++g_st.serial;
      g_st.card_pending = true, g_st.pending_at = t;
    }
    if (g_st.card_pending && settled) {
      g_st.card_pending = false;
      if (t - g_st.pending_at < kPendingFor && g_st.card_until < t + kAutoCard) {
        if (g_st.tray) g_st.tray = false;
        g_st.card_until = t + kAutoCard, g_st.card_auto = true;
        ++g_st.serial;
      }
    }
    if (!draw || !plain) {
      if (g_st.tray) g_st.tray = false, ++g_st.serial;
    }
    if (g_st.tray && t > g_st.tray_until && t - g_st.last > kTrayIdle) g_st.tray = false, ++g_st.serial;
    const bool open = g_st.card_until > t && tour_on && chip_ok;
    if (!open && g_st.card_until > 0 && g_st.card_until <= t) g_st.card_until = 0, ++g_st.serial;
    const float target = open ? 1.0f : 0.0f;
    g_st.card_fade += std::clamp(target - g_st.card_fade, -0.25f, 0.25f);
  }

  DXGI_SWAP_CHAIN_DESC d{};
  sc->GetDesc(&d);
  UINT rw = d.BufferDesc.Width, rh = d.BufferDesc.Height;
  if (vswap_active()) vswap_real_size(sc, &rw, &rh);
  const float W = float(rw), H = float(rh);
  const bool stereo = stereo_active();
  Mapping mp;
  const ui::Metrics m = metrics_for(have_view ? &view : nullptr, W, H, stereo, stereo && stereo_wide(sc), &mp);

  // The compass: the heading from the module's view direction, each icon at the heading plus its
  // Angle (in the compass's own units: half = its half width in degrees, read live).
  ui::HudCompass hc;
  hc.heading = bearing_of(c.fwd[0], c.fwd[1]);
  const float unit = c.half > 0 && c.half < 4 ? 57.2957795f : 1.0f;  // radians or degrees
  const ui::HudMarker* tracked = nullptr;
  int tracked_type = -1;
  for (const Icon& ic : c.icons) {
    if (ic.point || !ic.vm || ic.out || ic.flags[7]) continue;
    ui::HudMarker mk;
    mk.bearing = hc.heading + ic.angle * unit;
    mk.dist_m = ic.dist;
    mk.kind = ic.ctrl_vt == 0x444f118 ? ui::HudMarker::Kind::Custom : ui::HudMarker::Kind::Station;
    mk.tracked = ic.flags[6] != 0;  // the one the game shows the distance of
    hc.markers.push_back(mk);
  }
  for (auto& mk : hc.markers)
    if (mk.tracked) tracked = &mk;
  if (tracked) {
    for (const Icon& ic : c.icons)
      if (!ic.point && ic.flags[6]) tracked_type = ic.type;
  }
  ui::HudTour ht;
  ht.active = tour_on;
  ht.done = done, ht.total = total;
  ht.title = tr.title ? title_for(tr.title) : std::u32string();
  ht.objective = U"Tour Stations";
  ht.next_m = tracked ? tracked->dist_m : -1;

  ui::HudState hs;
  {
    std::lock_guard lk(g_st_mu);
    hs.card = chip_ok ? g_st.card_fade : 0;
    hs.tray_open = g_st.tray && tray_ok;
    hs.serial = std::to_string(g_st.serial);
  }
  hs.chip = chip_ok;
  hs.tools = tray_ok;
  g_list.clear();
  ui::HudPlaced placed;
  if (draw && W > 0 && H > 0) {
    if (!ui::fonts_cover(ht.title)) ht.title.clear();  // a script the fonts lack: the chip without its title
    placed = ui::draw_hud(g_list, m, hc, ht, hs);
  }
  g_list_frame = g_present_n;
  g_drawn.store(!g_list.empty());
  g_cut.store(!g_list.empty());
  std::string regions;
  const float radius = std::clamp(placed.radius_px / H * mp.fh, 0.0f, 0.5f);
  for (int eye = 0; eye < (stereo ? 2 : 1); ++eye)
    for (const auto& it : placed.items) fmt_item(regions, it.r, W, H, mp, stereo, eye, it.id, radius);
  quiver_touch_ui_set("hud", regions);
  if (!stereo && !g_list.empty()) {
    if (ID3D11Texture2D* bb = vswap_frame(sc)) {
      ID3D11Device* dev = nullptr;
      bb->GetDevice(&dev);
      ID3D11DeviceContext* imm = nullptr;
      if (dev) dev->GetImmediateContext(&imm);
      if (imm) ui::render(dev, imm, bb, g_list);
      if (imm) imm->Release();
      if (dev) dev->Release();
      bb->Release();
    }
  }
  std::lock_guard lk(g_status_mu);
  const bool changed = g_status.drawn != !g_list.empty() || g_status.why != why;
  g_status.why = why, g_status.ctx = ctx, g_status.regions = regions;
  g_status.active = active, g_status.drawn = !g_list.empty(), g_status.world = explore, g_status.portrait = m.portrait;
  g_status.heading = hc.heading, g_status.px_per_pt = m.px_per_pt;
  g_status.frame[0] = W, g_status.frame[1] = H;
  g_status.markers = int(hc.markers.size());
  g_status.tracked_m = tracked ? tracked->dist_m : -1, g_status.tracked_type = tracked_type;
  std::string t8;
  for (char32_t ch : ht.title) t8 += ch < 0x80 ? char(ch) : '?';
  g_status.title = t8, g_status.done = done, g_status.total = total, g_status.tour = tour_on;
  g_status.card = placed.card.w > 0, g_status.tray = hs.tray_open;
  if (changed)
    ACO_LOG("hud: %s (%s, %s%s)", g_status.drawn ? "drawn" : "not drawn", why.c_str(), ctx.c_str(),
            fresh ? "" : ", no compass update");
}

// ---- the lab verb ----
std::string icon_json(const Icon& ic) {
  char b[400];
  snprintf(b, sizeof(b),
           "{\"entry\":%s,\"vm\":%s,\"point\":%s,\"type\":%d,\"ctrl\":%s,\"dist\":%.2f,\"range\":%.2f,\"angle\":%.4f,"
           "\"height\":%.2f,\"flags\":[%u,%u,%u,%u,%u,%u,%u,%u,%u],\"out\":%s,\"dir\":[%.3f,%.3f],\"tex\":%s}",
           hex(ic.entry).c_str(), hex(ic.vm).c_str(), ic.point ? "true" : "false", ic.type, hex(ic.ctrl_vt).c_str(),
           ic.dist, ic.range, ic.angle, ic.height, ic.flags[0], ic.flags[1], ic.flags[2], ic.flags[3], ic.flags[4],
           ic.flags[5], ic.flags[6], ic.flags[7], ic.flags[8], ic.out ? "true" : "false", ic.dir[0], ic.dir[1],
           hex(ic.texture).c_str());
  return b;
}
std::string holes_json(const Holes& hs) {
  std::string s = "[";
  for (int i = 0; i < hs.n; ++i) {
    char b[160];
    snprintf(b, sizeof(b), "%s{\"from\":\"%s\",\"x\":%.0f,\"y\":%.0f,\"w\":%.0f,\"h\":%.0f}", i ? "," : "",
             hs.h[i].centre ? "centre" : "left", hs.h[i].x, hs.h[i].y, hs.h[i].w, hs.h[i].h);
    s += b;
  }
  return s + "]";
}
std::string status_json() {
  Compass c;
  Tour tr;
  {
    std::lock_guard lk(g_mu);
    c = g_compass;
    tr = g_tour;
  }
  std::string icons = "[";
  for (const Icon& ic : c.icons) icons += (icons.size() > 1 ? "," : "") + icon_json(ic);
  icons += "]";
  Holes hl, hp;
  {
    std::lock_guard lk(g_holes_mu);
    hl = g_holes_land, hp = g_holes_port;
  }
  D3D11_TEXTURE2D_DESC ld{};
  {
    std::lock_guard lk(g_layer_mu);
    ld = g_layer.desc;
  }
  unsigned serial;
  {
    std::lock_guard lk(g_st_mu);
    serial = g_st.serial;
  }
  const ULONGLONG tick = GetTickCount64();
  std::lock_guard lk(g_status_mu);
  char b[1400];
  snprintf(b, sizeof(b),
           "{\"option\":\"%s\",\"hooks\":%d,\"active\":%s,\"why\":%s,\"context\":%s,\"drawn\":%s,\"world\":%s,"
           "\"portrait\":%s,\"frame\":[%.0f,%.0f],\"px_per_pt\":%.3f,\"force\":%d,\"serial\":%u,\"taps\":%u,"
           "\"dropped\":%u,"
           "\"compass\":{\"module\":%s,\"updates\":%llu,\"since_ms\":%llu,\"fwd\":[%.4f,%.4f],\"half\":%.4f,"
           "\"heading\":%.1f,\"markers\":%d,\"tracked_m\":%.1f,\"tracked_type\":%d},"
           "\"tour\":{\"module\":%s,\"vm\":%s,\"updates\":%llu,\"since_ms\":%llu,\"title_id\":%u,\"title\":%s,"
           "\"a\":%d,\"b\":%d,\"flags\":[%u,%u,%u],\"icon\":%s,\"active\":%s,\"done\":%d,\"total\":%d},"
           "\"card\":%s,\"tray\":%s,"
           "\"hidden\":{\"cutting\":%s,\"cuts\":%u,\"layer\":[%u,%u,%d],\"landscape\":%s,\"portrait\":%s},",
           config().touch_hud ? "aegis" : "game", g_hooked.load(), g_status.active ? "true" : "false",
           json_str(g_status.why).c_str(), json_str(g_status.ctx).c_str(), g_status.drawn ? "true" : "false",
           g_status.world ? "true" : "false", g_status.portrait ? "true" : "false", g_status.frame[0],
           g_status.frame[1], g_status.px_per_pt, g_force.load(), serial, g_taps.load(), g_dropped.load(),
           hex(c.module).c_str(), static_cast<unsigned long long>(c.updates),
           static_cast<unsigned long long>(c.updates ? tick - c.at : 0), c.fwd[0], c.fwd[1], c.half,
           g_status.heading, g_status.markers, g_status.tracked_m, g_status.tracked_type, hex(tr.module).c_str(),
           hex(tr.vm).c_str(), static_cast<unsigned long long>(tr.updates),
           static_cast<unsigned long long>(tr.updates ? tick - tr.at : 0), tr.title, json_str(g_status.title).c_str(),
           tr.a, tr.b, tr.flags[0], tr.flags[1], tr.flags[2], hex(tr.icon).c_str(), g_status.tour ? "true" : "false",
           g_status.done, g_status.total, g_status.card ? "true" : "false", g_status.tray ? "true" : "false",
           g_cut.load() ? "true" : "false", g_cuts.load(), ld.Width, ld.Height, int(ld.Format),
           holes_json(hl).c_str(), holes_json(hp).c_str());
  return std::string(b) + "\"icons\":" + icons + ",\"regions\":[" + g_status.regions + "]}";
}

std::string verb(const std::vector<std::string>& a, bool& ok) {
  // hud [on|off|auto | tap <key> | hole landscape|portrait <i> left|centre x y w h | holes landscape|portrait <n>]
  if (a.empty()) return status_json();
  if (a[0] == "on" || a[0] == "off" || a[0] == "auto") {
    g_force.store(a[0] == "on" ? 1 : a[0] == "off" ? 0 : -1);
  } else if (a[0] == "tap" && a.size() >= 2) {
    unsigned serial;
    {
      std::lock_guard lk(g_st_mu);
      serial = g_st.serial;
    }
    const std::string id = "hud." + std::to_string(serial) + "." + a[1];
    on_action(id.c_str(), 1, 0, -1, -1);
    on_action(id.c_str(), 2, 0, -1, -1);
  } else if (a[0] == "hole" && a.size() >= 9) {
    std::lock_guard lk(g_holes_mu);
    Holes& hs = a[1] == "portrait" ? g_holes_port : g_holes_land;
    const int i = std::clamp(std::stoi(a[2]), 0, kHoles - 1);
    hs.h[i] = {a[3] == "centre", std::stof(a[4]), std::stof(a[5]), std::stof(a[6]), std::stof(a[7])};
    hs.n = std::max(hs.n, i + 1);
  } else if (a[0] == "holes" && a.size() >= 3) {
    std::lock_guard lk(g_holes_mu);
    (a[1] == "portrait" ? g_holes_port : g_holes_land).n = std::clamp(std::stoi(a[2]), 0, kHoles);
  } else {
    return lab_error(ok, "hud [on|off|auto | tap <key> | hole landscape|portrait <i> left|centre x y w h | holes landscape|portrait <n>]");
  }
  wait_presents(3, 3000);
  return status_json();
}

}  // namespace

bool hud_ui_begin(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView** saved) {
  if (!g_cut.load(std::memory_order_relaxed)) return false;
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
  ID3D11DeviceContext1* c1 = nullptr;
  ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&c1));
  D3D11_TEXTURE2D_DESC d;
  src->GetDesc(&d);
  D3D11_SHADER_RESOURCE_VIEW_DESC sv;
  ui->GetDesc(&sv);
  bool ok = false;
  {
    std::lock_guard lk(g_layer_mu);
    if (!g_layer.tex || g_layer.desc.Width != d.Width || g_layer.desc.Height != d.Height ||
        g_layer.desc.Format != d.Format || g_layer.view != sv.Format) {
      if (g_layer.srv) g_layer.srv->Release();
      if (g_layer.rtv) g_layer.rtv->Release();
      if (g_layer.tex) g_layer.tex->Release();
      g_layer = {};
      ID3D11Device* dev = nullptr;
      ctx->GetDevice(&dev);
      D3D11_TEXTURE2D_DESC td = d;
      td.Usage = D3D11_USAGE_DEFAULT;
      td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
      td.CPUAccessFlags = 0;
      td.MiscFlags = 0;
      if (dev && d.MipLevels == 1 && d.ArraySize == 1 && d.SampleDesc.Count == 1 &&
          sv.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D && SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &g_layer.tex))) {
        D3D11_SHADER_RESOURCE_VIEW_DESC s2{};
        s2.Format = sv.Format;
        s2.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        s2.Texture2D.MipLevels = 1;
        D3D11_RENDER_TARGET_VIEW_DESC r2{};
        r2.Format = sv.Format;
        r2.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(dev->CreateShaderResourceView(g_layer.tex, &s2, &g_layer.srv)) ||
            FAILED(dev->CreateRenderTargetView(g_layer.tex, &r2, &g_layer.rtv))) {
          if (g_layer.srv) g_layer.srv->Release();
          if (g_layer.rtv) g_layer.rtv->Release();
          g_layer.tex->Release();
          g_layer = {};
        } else {
          g_layer.desc = d;
          g_layer.view = sv.Format;
          ACO_LOG("hud: UI layer copy %ux%u format %d (view %d)", d.Width, d.Height, d.Format, sv.Format);
        }
      }
      if (dev) dev->Release();
    }
    if (g_layer.tex && c1) {
      Holes hs;
      {
        std::lock_guard hk(g_holes_mu);
        hs = d.Height > d.Width ? g_holes_port : g_holes_land;
      }
      const float W = float(d.Width), H = float(d.Height), u = std::min(W, H) / 1080.0f;
      D3D11_RECT rects[kHoles];
      UINT n = 0;
      const unsigned mask = g_hole_mask.load(std::memory_order_relaxed);
      for (int i = 0; i < hs.n; ++i) {
        if (!(mask >> i & 1)) continue;
        const Hole& h = hs.h[i];
        const float x0 = (h.centre ? W / 2 : 0) + h.x * u, y0 = h.y * u;
        const LONG l = LONG(std::clamp(x0, 0.0f, W)), t = LONG(std::clamp(y0, 0.0f, H));
        const LONG r = LONG(std::clamp(x0 + h.w * u, 0.0f, W)), b = LONG(std::clamp(y0 + h.h * u, 0.0f, H));
        if (r > l && b > t) rects[n++] = {l, t, r, b};
      }
      ctx->CopyResource(g_layer.tex, src);
      const float clear[4] = {0, 0, 0, 0};
      if (n) c1->ClearView(g_layer.rtv, clear, rects, n);
      ctx->PSSetShaderResources(kUiSlot, 1, &g_layer.srv);
      g_cuts.fetch_add(1, std::memory_order_relaxed);
      ok = true;
    }
  }
  if (c1) c1->Release();
  src->Release();
  if (!ok) {
    ui->Release();
    return false;
  }
  *saved = ui;
  return true;
}

void hud_ui_end(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* saved) {
  ctx->PSSetShaderResources(kUiSlot, 1, &saved);
  saved->Release();
}

void hud_init() {
  quiver_touch_on_action(on_action);
  screen_set_context_filter(context_filter);
  stereo_set_overlay(overlay);
  if (lab_active()) lab_verb("hud", verb);
}

void hud_on_present(IDXGISwapChain* sc) {
  // The hooks go in once the option is on (or in the lab); they only copy.
  if (!lab_active() && !config().touch_hud && !g_drawn.load()) {
    g_wanted.store(false);
    g_cut.store(false);
    return;
  }
  static unsigned tries = 0;
  if (!g_hooked.load() && ++tries % 60) return;  // until the engine's HUD exists
  if (!install_hooks()) {
    g_wanted.store(false);
    return;
  }
  update(sc);
}

}  // namespace aco

#include "world/loading_hint.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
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
#include "core/vswap.h"
#include "stereo/stereo.h"
#include "ui/hint.h"
#include "world/loc.h"

namespace aco {
namespace {

// ---- ACOdyssey.exe 1.5.6. Type and property names from the engine's TypeInfo and reflection tables. ----
constexpr uintptr_t kModuleVt = 0x4425620;  // HUDHintsModule
constexpr unsigned kUpdateSlot = 36;        // HUD module per-frame update (vtable +0x120)
constexpr uintptr_t kUpdate = 0x2e557f0;    // notifies Title and Description on a language change, then the HUD module's
// push rdi; sub rsp,0x20; cmp byte [rip+0x2b96ddc],0; mov rdi,rcx
const uint8_t kUpdateSig[16] = {0x40, 0x57, 0x48, 0x83, 0xec, 0x20, 0x80, 0x3d,
                                0xdc, 0x6d, 0xb9, 0x02, 0x00, 0x48, 0x8b, 0xf9};
constexpr size_t kModEntity = 0x1f0;  // Entity (the widget)
constexpr size_t kModVm = 0x210;      // HintViewModel (a handle)
constexpr uintptr_t kVmVt = 0x4425428;  // HUDHintViewModel
constexpr size_t kVmTitle = 0x20, kVmDesc = 0x58;  // Title, Description (UIStringEx, 0x38 bytes)
constexpr uintptr_t kSetVisible = 0x18fd580;       // UI entity visibility (entity, visible, immediate)
const uint8_t kSetVisibleSig[16] = {0x48, 0x89, 0x6c, 0x24, 0x10, 0x48, 0x89, 0x74,
                                    0x24, 0x18, 0x57, 0x48, 0x83, 0xec, 0x20, 0x41};

using UpdateFn = void(__fastcall*)(uintptr_t module);
using SetVisibleFn = uintptr_t(__fastcall*)(uintptr_t entity, bool visible, bool immediate);
// The hidden flag the game sets on a page's root entity when it closes it (world/menus.cpp):
// entity +0x164 bit 6. On this widget it crashed the game (touch-dt r60: an access violation at
// +0x18a04b0 on the UI thread a moment after the first hide); SetVisible didn't crash in r57 but
// left the game's hint on screen. The widget at +0x1f0 is likely not the entity these take, so
// [touch] loading_hint_cards is off by default; lab `hint method flag` keeps the flag reachable.
constexpr uintptr_t kSetHidden = 0x18f7c20;
const uint8_t kSetHiddenSig[16] = {0x40, 0x53, 0x57, 0x41, 0x57, 0x48, 0x83, 0xec,
                                   0x20, 0x45, 0x0f, 0xb6, 0xf8, 0x0f, 0xb6, 0xfa};
using SetHiddenFn = void(__fastcall*)(uintptr_t entity, bool hidden, bool immediate);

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
std::u16string utf16_at(uintptr_t p, size_t max_chars = 8192) {
  std::u16string s;
  for (size_t i = 0; p && i < max_chars && readable(p + i * 2, 2); ++i) {
    const char16_t c = *reinterpret_cast<const char16_t*>(p + i * 2);
    if (!c) break;
    s.push_back(c);
  }
  return s;
}
// A UIStringEx (0x38 bytes): text when bit 0 of +8 is set (a wchar_t* at +0), else a string id at +0xc.
void bindable_text(uintptr_t s, std::u16string* text, uint32_t* id) {
  text->clear();
  *id = 0;
  if (!readable(s, 0x10)) return;
  if (rd<uint8_t>(s + 8) & 1) *text = utf16_at(rd<uintptr_t>(s));
  else *id = rd<uint32_t>(s + 0xc);
}
std::string utf8(const std::u16string& w) {
  std::string o;
  for (size_t i = 0; i < w.size(); ++i) {
    char32_t c = w[i];
    if (c >= 0xd800 && c < 0xdc00 && i + 1 < w.size() && w[i + 1] >= 0xdc00 && w[i + 1] < 0xe000)
      c = 0x10000 + ((c - 0xd800) << 10) + (w[++i] - 0xdc00);
    if (c < 0x80) o.push_back(char(c));
    else if (c < 0x800) o += {char(0xc0 | (c >> 6)), char(0x80 | (c & 0x3f))};
    else if (c < 0x10000) o += {char(0xe0 | (c >> 12)), char(0x80 | ((c >> 6) & 0x3f)), char(0x80 | (c & 0x3f))};
    else o += {char(0xf0 | (c >> 18)), char(0x80 | ((c >> 12) & 0x3f)), char(0x80 | ((c >> 6) & 0x3f)), char(0x80 | (c & 0x3f))};
  }
  return o;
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
double now_s() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ---- the module's update (the game's UI thread): the hint, copied out, and the widget hidden ----
struct Snap {
  uintptr_t module = 0, vm = 0, entity = 0;
  std::u16string title, desc;
  uint32_t title_id = 0, desc_id = 0;
  uint64_t change = 0;  // bumped whenever the hint differs
};
std::mutex g_snap_mu;
Snap g_snap;
UpdateFn g_update = nullptr;
std::atomic<int> g_hook_state{0};  // 0 not tried, 1 hooked, -1 mismatch
std::atomic<unsigned> g_updates{0};
std::atomic<ULONGLONG> g_last_update{0};
std::atomic<bool> g_want_hidden{false};  // our card is drawn: keep the game's widget hidden
std::atomic<bool> g_restore{false};      // a loading screen without our card: show the widget again
std::atomic<int> g_lab_hide{-1};         // lab: 1 hide, 0 show, -1 as the card says
std::atomic<int> g_entity_mode{1};       // how +0x1f0 holds the widget: 1 a handle, 0 the object
std::atomic<int> g_hide_method{1};       // 1 SetVisible (the branch's own; no crash seen), 0 the hidden flag (lab: crashed)
void hide_widget(uintptr_t entity, bool hide) {
  if (g_hide_method.load(std::memory_order_relaxed) == 1)
    reinterpret_cast<SetVisibleFn>(base() + kSetVisible)(entity, !hide, true);
  else
    reinterpret_cast<SetHiddenFn>(base() + kSetHidden)(entity, hide, true);
}
uintptr_t g_hidden = 0;                  // the widget we hid (UI thread)
std::atomic<unsigned> g_hides{0}, g_shows{0};

uintptr_t entity_of(uintptr_t module) {
  const uintptr_t p = rd<uintptr_t>(module + kModEntity);
  return g_entity_mode.load(std::memory_order_relaxed) ? deref(p) : p;
}

void __fastcall update_hook(uintptr_t module) {
  g_update(module);
  g_updates.fetch_add(1, std::memory_order_relaxed);
  if (rd<uintptr_t>(module) != base() + kModuleVt) return;
  Snap s;
  s.module = module;
  const uintptr_t vm = deref(rd<uintptr_t>(module + kModVm));
  if (vm && rd<uintptr_t>(vm) == base() + kVmVt) {
    s.vm = vm;
    bindable_text(vm + kVmTitle, &s.title, &s.title_id);
    bindable_text(vm + kVmDesc, &s.desc, &s.desc_id);
  }
  if (!s.title.empty() || !s.desc.empty() || s.title_id || s.desc_id) {
    g_last_update.store(GetTickCount64(), std::memory_order_relaxed);
    s.entity = entity_of(module);
    std::lock_guard lk(g_snap_mu);
    s.change = g_snap.change;
    if (s.title != g_snap.title || s.desc != g_snap.desc || s.title_id != g_snap.title_id || s.desc_id != g_snap.desc_id) {
      ++s.change;
      ACO_LOG("hint: [ui thread] hint %llu (ids %u %u, %zu+%zu chars)", static_cast<unsigned long long>(s.change),
              s.title_id, s.desc_id, s.title.size(), s.desc.size());
    }
    g_snap = std::move(s);
  }
  const uintptr_t entity = entity_of(module);
  if (!entity) return;
  const int lab = g_lab_hide.load(std::memory_order_relaxed);
  const bool hide = lab >= 0 ? lab == 1 : g_want_hidden.load(std::memory_order_relaxed);
  if (hide && vm) {
    hide_widget(entity, true);
    if (g_hidden != entity) g_hides.fetch_add(1, std::memory_order_relaxed);
    g_hidden = entity;
  } else if (!hide && g_hidden == entity && (lab == 0 || g_restore.load(std::memory_order_relaxed))) {
    // Our card went away (the phone left, turned, or the option went off) on a loading screen:
    // the game's hint shows again.
    hide_widget(entity, false);
    g_hidden = 0;
    g_shows.fetch_add(1, std::memory_order_relaxed);
    ACO_LOG("hint: the game's hint shown again");
  }
}

bool install_hook() {
  if (g_hook_state.load()) return g_hook_state.load() > 0;
  const uintptr_t b = base();
  auto* slot = reinterpret_cast<uintptr_t*>(b + kModuleVt + kUpdateSlot * 8);
  const bool ok = readable(b + kUpdate, 16) && !memcmp(reinterpret_cast<void*>(b + kUpdate), kUpdateSig, 16) &&
                  readable(b + kSetVisible, 16) && !memcmp(reinterpret_cast<void*>(b + kSetVisible), kSetVisibleSig, 16) &&
                  readable(b + kSetHidden, 16) && !memcmp(reinterpret_cast<void*>(b + kSetHidden), kSetHiddenSig, 16) &&
                  readable(reinterpret_cast<uintptr_t>(slot), 8) && *slot == b + kUpdate;
  DWORD old;
  if (!ok || !VirtualProtect(slot, 8, PAGE_READWRITE, &old)) {
    g_hook_state.store(-1);
    ACO_LOG("hint: HUDHintsModule does not match ACOdyssey.exe 1.5.6: the game's hint stays");
    return false;
  }
  g_update = reinterpret_cast<UpdateFn>(*slot);
  *slot = reinterpret_cast<uintptr_t>(&update_hook);
  VirtualProtect(slot, 8, old, &old);
  g_hook_state.store(1);
  ACO_LOG("hint: HUDHintsModule update hook in");
  return true;
}

// ---- the texts: ids resolved off the render thread, once per hint ----
struct Texts {
  uint64_t change = 0;
  bool done = false;
  std::u32string title, body;
};
std::mutex g_texts_mu;
Texts g_texts;
void resolve(const Snap& s) {
  {
    std::lock_guard lk(g_texts_mu);
    g_texts = Texts{};
    g_texts.change = s.change;
  }
  std::thread([s] {
    Texts t;
    t.change = s.change;
    t.title = ui::decode_ui_text(utf8(s.title_id ? loc_text(s.title_id) : s.title));
    t.body = ui::decode_ui_text(utf8(s.desc_id ? loc_text(s.desc_id) : s.desc));
    t.done = true;
    std::lock_guard lk(g_texts_mu);
    if (g_texts.change == t.change) g_texts = std::move(t);
  }).detach();
}

// ---- the phone's taps ----
std::atomic<uint64_t> g_seq{0};        // bumped for every loading screen the card shows on
std::atomic<uint64_t> g_items_seq{0};  // the one whose items the phone has
std::atomic<unsigned> g_taps{0};

// A game key, pressed for long enough to be sampled (the game reads keys once a frame).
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

// lh.<seq>.prev|next: acted on at the Release, as the dialogue cards.
bool on_action(const char* id, int phase, float, float, float) {
  if (strncmp(id, "lh.", 3) != 0) return false;
  if (phase != 2) return true;
  char* e = nullptr;
  const unsigned long long seq = strtoull(id + 3, &e, 10);
  if (!e || *e != '.') return true;
  if (seq != g_items_seq.load()) {
    ACO_LOG("hint: tap %s dropped (the phone has loading screen %llu)", id, static_cast<unsigned long long>(g_items_seq.load()));
    return true;
  }
  const std::string name(e + 1);
  if (name == "prev" || name == "next") {
    g_taps.fetch_add(1);
    ACO_LOG("hint: %s (%c)", name.c_str(), name == "prev" ? 'Q' : 'E');
    press_key(name == "prev" ? 'Q' : 'E');
  }
  return true;
}

// ---- where the frame sits in the phone's video (as the dialogue cards do) ----
struct Mapping {
  float fx = 0, fy = 0, fw = 1, fh = 1;
};
ui::Metrics metrics_for(const TouchView* v, float W, float H, Mapping* map) {
  if (!v || v->orientation.empty() || !(v->video[2] > 0) || !(v->video[3] > 0)) {
    *map = {};
    return ui::default_metrics(W, H, H > W);
  }
  const float va = v->video[2] / v->video[3], fa = W / H;
  Mapping mp;
  if (fa >= va) mp.fw = 1, mp.fh = va / fa, mp.fy = (1 - mp.fh) * 0.5f;
  else mp.fh = 1, mp.fw = fa / va, mp.fx = (1 - mp.fw) * 0.5f;
  *map = mp;
  ui::Metrics m;
  m.frame_w = W, m.frame_h = H;
  m.px_per_pt = H / (v->video[3] * mp.fh);
  m.portrait = H > W;
  m.left_hand = v->hand == "left";
  auto fx = [&](float pt) { return ((pt - v->video[0]) / v->video[2] - mp.fx) / mp.fw; };
  auto fy = [&](float pt) { return ((pt - v->video[1]) / v->video[3] - mp.fy) / mp.fh; };
  float x0 = std::clamp(fx(v->safe[0]), 0.0f, 1.0f), x1 = std::clamp(fx(v->safe[0] + v->safe[2]), 0.0f, 1.0f);
  float y0 = std::clamp(fy(v->safe[1]), 0.0f, 1.0f), y1 = std::clamp(fy(v->safe[1] + v->safe[3]), 0.0f, 1.0f);
  if (!(v->safe[2] > 0) || x1 <= x0 || y1 <= y0) x0 = y0 = 0, x1 = y1 = 1;
  m.safe = {x0 * W, y0 * H, (x1 - x0) * W, (y1 - y0) * H};
  return m;
}
void fmt_item(std::string& out, const ui::Rect& r, float W, float H, const Mapping& mp, const char* id, float radius) {
  const float x = std::clamp(mp.fx + r.x / W * mp.fw, 0.0f, 1.0f), y = std::clamp(mp.fy + r.y / H * mp.fh, 0.0f, 1.0f);
  const float w = std::clamp(r.w / W * mp.fw, 0.0f, 1.0f - x), h = std::clamp(r.h / H * mp.fh, 0.0f, 1.0f - y);
  char b[256];
  snprintf(b, sizeof(b), "%s{\"kind\":\"item\",\"x\":%.5f,\"y\":%.5f,\"w\":%.5f,\"h\":%.5f,\"id\":\"%s\",\"radius\":%.4f}",
           out.empty() ? "" : ",", x, y, w, h, id, radius);
  out += b;
}

// ---- Present ----
struct Status {
  bool active = false, drawn = false, loading = false;
  std::string why = "off";
  uint64_t seq = 0, change = 0;
  std::string regions;
  float px_per_pt = 0;
  float frame[2] = {};
} g_status;
std::mutex g_status_mu;
std::atomic<int> g_force{-1};  // lab: 1 without a phone, 0 never, -1 the option and the phone
ui::DrawList g_list;

bool wanted(const TouchView* v, std::string* why) {
  const int f = g_force.load();
  if (f == 0) return *why = "forced off", false;
  if (g_hook_state.load() < 0) return *why = "no match", false;
  if (!ui::fonts_ready()) return *why = "no fonts", false;
  if (f == 1) return *why = "forced on", true;
  if (!config().touch_loading_hint_cards) return *why = "[touch] loading_hint_cards=off", false;
  if (!v || v->orientation.empty()) return *why = "no phone", false;
  if (!v->items) return *why = "the phone does not press items", false;
  return *why = "on", true;
}

struct Card {
  bool on = false;
  uint64_t seq = 0, change = 0;
  double t_on = 0, last_loading = -1e9;
} g_c;

void update(IDXGISwapChain* sc) {
  const double t = now_s();
  TouchView view;
  const bool have_view = quiver_touch_view(&view);
  std::string why;
  const bool active = wanted(have_view ? &view : nullptr, &why);
  // A loading screen: the detector's `loading` (it reads `dialog` for a poll or two on either side),
  // and the hint module still updating with a hint.
  std::string ctx;
  const bool loading = quiver_touch_context_said(&ctx) && has_word(ctx, "loading");
  if (loading) g_c.last_loading = t;
  const bool in_loading = loading || (g_c.on && t - g_c.last_loading < 0.6);
  const bool fresh = GetTickCount64() - g_last_update.load() < 500;
  DXGI_SWAP_CHAIN_DESC d{};
  sc->GetDesc(&d);
  UINT rw = d.BufferDesc.Width, rh = d.BufferDesc.Height;
  if (vswap_active()) vswap_real_size(sc, &rw, &rh);
  const float W = float(rw), H = float(rh);
  const bool portrait = H > W * 1.05f;
  const bool stereo = stereo_active();
  Snap s;
  {
    std::lock_guard lk(g_snap_mu);
    s = g_snap;
  }
  if (s.change != g_c.change) {
    g_c.change = s.change;
    resolve(s);
  }
  Texts tx;
  {
    std::lock_guard lk(g_texts_mu);
    tx = g_texts;
  }
  const bool ready = tx.done && tx.change == s.change && (!tx.title.empty() || !tx.body.empty()) &&
                     ui::fonts_cover(tx.title) && ui::fonts_cover(tx.body);
  // Once on, a hint being resolved keeps the card (with the last texts) rather than flash the game's.
  static Texts shown;
  if (ready) shown = tx;
  const bool draw = active && in_loading && fresh && portrait && !stereo && (ready || (g_c.on && !shown.body.empty()));
  if (draw && !g_c.on) {
    g_c.on = true;
    g_c.seq = g_seq.fetch_add(1) + 1;
    g_c.t_on = t;
    ACO_LOG("hint: card %llu on (%.0fx%.0f)", static_cast<unsigned long long>(g_c.seq), W, H);
  } else if (!draw && g_c.on) {
    g_c.on = false;
    ACO_LOG("hint: card %llu off (%s%s%s%s)", static_cast<unsigned long long>(g_c.seq), active ? "" : why.c_str(),
            in_loading ? "" : " not loading", fresh ? "" : " no hint update", portrait ? "" : " not portrait");
  }
  g_want_hidden.store(draw);
  g_restore.store(!draw && loading);
  Mapping mp;
  const ui::Metrics m = metrics_for(have_view ? &view : nullptr, W, H, &mp);
  g_list.clear();
  ui::HintPlaced placed;
  if (draw && W > 0 && H > 0) {
    const float alpha = float(std::clamp((t - g_c.t_on) / 0.2, 0.0, 1.0));
    placed = ui::draw_loading_hint(g_list, m, shown.title, shown.body, alpha);
  }
  std::string regions;
  if (placed.card.w > 0) {
    const float radius = std::clamp(placed.radius_px / H * mp.fh, 0.0f, 0.5f);
    const std::string p = "lh." + std::to_string(g_c.seq) + ".";
    fmt_item(regions, placed.prev, W, H, mp, (p + "prev").c_str(), radius);
    fmt_item(regions, placed.next, W, H, mp, (p + "next").c_str(), radius);
  }
  g_items_seq.store(placed.card.w > 0 ? g_c.seq : 0);
  quiver_touch_ui_set("loading_hint", regions);
  if (!g_list.empty()) {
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
  g_status.active = active, g_status.drawn = placed.card.w > 0, g_status.loading = loading, g_status.why = why;
  g_status.seq = g_c.seq, g_status.change = s.change, g_status.regions = regions, g_status.px_per_pt = m.px_per_pt;
  g_status.frame[0] = W, g_status.frame[1] = H;
}

// ---- the lab verb ----
std::string status_json() {
  Snap s;
  {
    std::lock_guard lk(g_snap_mu);
    s = g_snap;
  }
  Texts tx;
  {
    std::lock_guard lk(g_texts_mu);
    tx = g_texts;
  }
  std::lock_guard lk(g_status_mu);
  const uintptr_t raw = s.module ? rd<uintptr_t>(s.module + kModEntity) : 0;
  char b[1024];
  snprintf(b, sizeof(b),
           "{\"hook\":%d,\"updates\":%u,\"since_update_ms\":%llu,\"module\":\"%llx\",\"vm\":\"%llx\",\"entity\":\"%llx\","
           "\"entity_raw\":\"%llx\",\"entity_raw_vt\":\"%llx\",\"entity_mode\":%d,\"hides\":%u,\"shows\":%u,\"ids\":[%u,%u],"
           "\"change\":%llu,\"active\":%s,\"why\":%s,\"loading\":%s,\"drawn\":%s,\"card\":%llu,\"taps\":%u,"
           "\"px_per_pt\":%.3f,\"frame\":[%.0f,%.0f],\"force\":%d,\"lab_hide\":%d,\"method\":%d,",
           g_hook_state.load(), g_updates.load(), static_cast<unsigned long long>(GetTickCount64() - g_last_update.load()),
           static_cast<unsigned long long>(s.module), static_cast<unsigned long long>(s.vm),
           static_cast<unsigned long long>(s.entity), static_cast<unsigned long long>(raw),
           static_cast<unsigned long long>(raw && rd<uintptr_t>(raw) ? rd<uintptr_t>(raw) - base() : 0), g_entity_mode.load(),
           g_hides.load(), g_shows.load(), s.title_id, s.desc_id, static_cast<unsigned long long>(s.change),
           g_status.active ? "true" : "false", json_str(g_status.why).c_str(), g_status.loading ? "true" : "false",
           g_status.drawn ? "true" : "false", static_cast<unsigned long long>(g_status.seq), g_taps.load(),
           g_status.px_per_pt, g_status.frame[0], g_status.frame[1], g_force.load(), g_lab_hide.load(), g_hide_method.load());
  std::u32string tt = tx.title, tb = tx.body;
  std::string t8, b8;
  for (char32_t c : tt) t8 += c < 0x80 ? char(c) : '?';
  for (char32_t c : tb) b8 += c < 0x80 ? char(c) : '?';
  return std::string(b) + "\"title\":" + json_str(t8) + ",\"body\":" + json_str(b8) + ",\"raw_title\":" +
         json_str(utf8(s.title)) + ",\"regions\":[" + g_status.regions + "]}";
}

std::string verb(const std::vector<std::string>& a, bool& ok) {
  // hint [on|off|auto | hide on|off|auto | method flag|setvisible | entity handle|object | tap prev|next]
  if (a.empty()) return status_json();
  if (a[0] == "on" || a[0] == "off" || a[0] == "auto") {
    g_force.store(a[0] == "on" ? 1 : a[0] == "off" ? 0 : -1);
  } else if (a[0] == "hide" && a.size() >= 2) {
    g_lab_hide.store(a[1] == "on" ? 1 : a[1] == "off" ? 0 : -1);
  } else if (a[0] == "method" && a.size() >= 2) {
    g_hide_method.store(a[1] == "setvisible" ? 1 : 0);
  } else if (a[0] == "entity" && a.size() >= 2) {
    g_entity_mode.store(a[1] == "handle" ? 1 : 0);
  } else if (a[0] == "tap" && a.size() >= 2) {
    const std::string id = "lh." + std::to_string(g_items_seq.load()) + "." + a[1];
    on_action(id.c_str(), 1, 0, -1, -1);
    on_action(id.c_str(), 2, 0, -1, -1);
  } else {
    return lab_error(ok, "hint [on|off|auto | hide on|off|auto | method flag|setvisible | entity handle|object | tap prev|next]");
  }
  wait_presents(3, 3000);
  return status_json();
}

}  // namespace

void loading_hint_init() {
  quiver_touch_on_action(on_action);
  if (lab_active()) lab_verb("hint", verb);
}

void loading_hint_on_present(IDXGISwapChain* sc) {
  if (!lab_active() && !config().touch_loading_hint_cards && !g_want_hidden.load()) return;
  if (!install_hook()) return;
  update(sc);
}

}  // namespace aco

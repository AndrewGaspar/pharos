// The tour menu's Map tab (WorldMapPage) for the phone, and what the Map and Timeline screens share:
// docs/MENUS.md, "Map and Timeline".
//
// Static (reflection tables, ACOdyssey.exe 1.5.6), checked live (aegis-touch2 r11–r13): WorldMapPage
// (vtable 0x4453618, 0x9f0 bytes) is the tour menu's Map tab, over the same WorldMapManager map that
// world/map_touch.cpp drives. It holds its WorldMapPageViewModel (vtable 0x4454ec8) at +0x5d0, a
// handle pointer. The view model's +0xf0 is the card the map shows for the icon under the pointer (a
// handle): for a tour a DiscoveryTourWorldMapCardViewModel (vtable 0x4441a68), with
// DiscoveryTourCardViewModel's layout (world/menus_timeline.cpp) and the same Go to Tour,
// 0x2ef6d60(card), bound by its setup (slot 27, 0x2eda630). Stations, places and world stations have
// their own cards (no Go to Tour).
//
// The game's card couldn't be hidden in the engine: its widgets are plain entity groups, which the
// pages' hidden flag doesn't take (r11: the flag on one crashed the game), and emptying +0xf0 through
// its setter left the widget up (r13). Its draws are dropped instead (core/screen.h,
// screen_skip_run; touch-dt r65), and Aegis draws a tour's card at the side away from the thumb
// (M-C1; in portrait a bottom sheet above the bar, docs/MENUS.md "The map in portrait"), with the
// bar and Go to Tour under the thumb.

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#include "core/lab.h"
#include "core/log.h"
#include "core/screen.h"
#include "world/loc.h"
#include "world/menus_ext.h"

namespace aco::menus_ext {

void card_entry(uintptr_t card, Entry* e);  // world/menus_timeline.cpp
bool card_travel(uintptr_t card, uintptr_t vt);

namespace {

constexpr size_t kMapPageVm = 0x5d0, kMapVmCard = 0xf0;
constexpr uintptr_t kMapVmVt = 0x4454ec8;
constexpr uintptr_t kTourMapCardVt = 0x4441a68;
const uintptr_t kOtherMapCardVts[] = {0x44417d0, 0x44418b0, 0x4441990};  // station, place, world station
constexpr uintptr_t kSetHidden = 0x18f7c20;  // (entity, hidden, immediate): the game's own, as world/menus.cpp

struct Sig {
  uintptr_t rva;
  uint8_t bytes[16];
};
const Sig kSigs[] = {
    // 0x2ef6d60 (card): builds {card, 0x2ef6e30} and asks DiscoveryModeManager's Travel Yes/No.
    {0x2ef6d60, {0x48, 0x83, 0xec, 0x68, 0x48, 0x8b, 0x05, 0x55, 0x3e, 0x79, 0x02, 0x48, 0x33, 0xc4, 0x48, 0x89}},
    // 0x2ef6e30 (card, answer): unless No, fast-travels to card +0x280's tour (0x2f06250).
    {0x2ef6e30, {0x48, 0x83, 0xec, 0x28, 0x83, 0xfa, 0x02, 0x74, 0x32, 0x48, 0x8b, 0x81, 0x80, 0x02, 0x00, 0x00}},
    // The cards' setups that bind it: the timeline's and the map's.
    {0x2eda1c0, {0x48, 0x89, 0x5c, 0x24, 0x18, 0x57, 0x48, 0x81, 0xec, 0x90, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x05}},
    {0x2eda630, {0x48, 0x89, 0x5c, 0x24, 0x18, 0x57, 0x48, 0x81, 0xec, 0x90, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x05}},
    {kSetHidden, {0x40, 0x53, 0x57, 0x41, 0x57, 0x48, 0x83, 0xec, 0x20, 0x45, 0x0f, 0xb6, 0xf8, 0x0f, 0xb6, 0xfa}},
};

std::atomic<bool> g_card_up{false};
std::atomic<double> g_new_at{0};  // when the game last brought up a card
uintptr_t g_last_handle = 0;      // UI thread

double now_s() {
  LARGE_INTEGER c, f;
  QueryPerformanceCounter(&c);
  QueryPerformanceFrequency(&f);
  return double(c.QuadPart) / double(f.QuadPart);
}

uintptr_t map_vm(uintptr_t page) {
  if (!page || vt_rva(page) != kWorldMapPageVt) return 0;
  return obj_at(page + kMapPageVm, kMapVmVt);
}
bool known_card(uintptr_t vt) {
  bool known = vt == kTourMapCardVt;
  for (const uintptr_t o : kOtherMapCardVts) known = known || vt == o;
  return known;
}
// The game's card (+0xf0), if it is one Aegis knows.
uintptr_t game_card(uintptr_t page, uintptr_t* vt, uintptr_t* handle = nullptr) {
  const uintptr_t vm = map_vm(page);
  const uintptr_t h = vm ? rd<uintptr_t>(vm + kMapVmCard) : 0;
  const uintptr_t c = h ? deref(h) : 0;
  if (!c || !known_card(vt_rva(c))) return 0;
  if (vt) *vt = vt_rva(c);
  if (handle) *handle = h;
  return c;
}

// Lab: entity flags queued for the UI thread.
std::mutex g_q_mu;
std::vector<std::pair<uintptr_t, bool>> g_q;
void set_hidden(uintptr_t entity, bool hide) {
  reinterpret_cast<void(__fastcall*)(uintptr_t, bool, bool)>(base() + kSetHidden)(entity, hide, true);
}

}  // namespace

bool sigs_ok() {
  static int state = 0;  // 0 unchecked, 1 ok, -1 mismatch
  if (state) return state > 0;
  for (const Sig& s : kSigs) {
    if (!readable(base() + s.rva, 16) || memcmp(reinterpret_cast<void*>(base() + s.rva), s.bytes, 16)) {
      ACO_LOG("menus: map/timeline signature mismatch at +%llx: those tabs stay the game's",
              static_cast<unsigned long long>(s.rva));
      state = -1;
      return false;
    }
  }
  state = 1;
  return true;
}

bool map_card(uintptr_t page, Entry* out) {
  uintptr_t vt = 0, h = 0;
  const uintptr_t c = game_card(page, &vt, &h);
  g_card_up.store(c != 0);
  if (h != g_last_handle) {
    g_last_handle = h;
    if (c) g_new_at.store(now_s());
  }
  if (!c) return false;
  *out = {};
  card_entry(c, out);
  out->travel = vt == kTourMapCardVt;
  return !out->title.empty();
}

bool map_travel(uintptr_t page) {
  uintptr_t vt = 0;
  const uintptr_t c = game_card(page, &vt);
  return c && vt == kTourMapCardVt && card_travel(c, kTourMapCardVt);
}

bool map_card_up() { return g_card_up.load(); }

void skip_game_card(bool on) {
  // The draw every card on the map opens with: a UI sprite (VS 76b57ce1598793e5, PS 97091288f72ad57c)
  // over two 64x64 BC7 textures, the same for tours and sites, and drawn nowhere else on the map
  // (touch-dt r65, `screen order`). The run ends at the UI composite.
  static const ScreenDrawSig kOpens{0x76b57ce1598793e5ULL, 0x97091288f72ad57cULL, 64, 64, DXGI_FORMAT_BC7_UNORM,
                                    64, 64, DXGI_FORMAT_BC7_UNORM};
  screen_skip_run("map-card", on ? &kOpens : nullptr);
}
bool map_card_since(double t) { return g_new_at.load() >= t; }
double map_now() { return now_s(); }

void on_ui_thread() {
  std::vector<std::pair<uintptr_t, bool>> q;
  {
    std::lock_guard lk(g_q_mu);
    q.swap(g_q);
  }
  for (const auto& [e, hide] : q)
    if (sigs_ok() && readable(e, 0x170)) {
      set_hidden(e, hide);
      ACO_LOG("menus: [lab] entity %llx %s", static_cast<unsigned long long>(e), hide ? "hidden" : "shown");
    }
}

std::string map_json(uintptr_t page) {
  if (!page || vt_rva(page) != kWorldMapPageVt) return "null";
  const uintptr_t vm = map_vm(page);
  uintptr_t vt = 0;
  const uintptr_t c = game_card(page, &vt);
  char b[700];
  snprintf(b, sizeof(b),
           "{\"page\":\"%llx\",\"entity\":\"%llx\",\"vm\":\"%llx\",\"vm_card\":\"%llx\",\"card\":\"%llx\","
           "\"card_vt\":\"%llx\",\"card_ids\":[%u,%u,%u],\"stations\":%d,\"minutes\":%d,\"img\":\"%llx\",\"icon\":\"%llx\"",
           (unsigned long long)page, (unsigned long long)rd<uintptr_t>(page + 0xc0), (unsigned long long)vm,
           (unsigned long long)rd<uintptr_t>(vm + kMapVmCard), (unsigned long long)c, (unsigned long long)vt,
           rd<uint32_t>(c + 0x270), rd<uint32_t>(c + 0x274), rd<uint32_t>(c + 0x278), rd<int32_t>(c + 0x288),
           rd<int32_t>(c + 0x28c), (unsigned long long)hptr(c + 0x260), (unsigned long long)hptr(c + 0x268));
  std::string out = b;
  if (c) {
    Entry e;
    card_entry(c, &e);
    out += ",\"title\":" + json_str(utf8(e.title)) + ",\"sub\":" + json_str(utf8(e.sub)) + ",\"desc\":" +
           json_str(utf8(e.body)) + ",\"category\":" + json_str(utf8(e.category));
  }
  return out + "}";
}

std::string verb(const std::vector<std::string>& a, uintptr_t child, uintptr_t top, bool& ok) {
  const std::string sub = a.empty() ? "" : a[0];
  auto page_of = [&](uintptr_t vt) { return child && vt_rva(child) == vt ? child : top && vt_rva(top) == vt ? top : 0; };
  if (sub == "timeline") return timeline_json(page_of(kTimelinePageVt));
  if (sub == "map") return map_json(page_of(kWorldMapPageVt));
  if (sub == "entity" && a.size() >= 3) {
    const uintptr_t e = strtoull(a[1].c_str(), nullptr, 16);
    if (!readable(e, 0x170)) return lab_error(ok, "not readable");
    // Only UI entities (the top page's root entity's type): the flag on another entity crashed (r11).
    const uintptr_t root = top ? rd<uintptr_t>(top + 0xc0) : 0;
    if (!root || vt_rva(e) != vt_rva(root)) return lab_error(ok, "not a UI entity (not the page root's type)");
    {
      std::lock_guard lk(g_q_mu);
      g_q.push_back({e, a[2] != "show"});
    }
    wait_presents(3, 3000);
    return "{\"entity\":\"" + a[1] + "\",\"hidden\":" + (a[2] != "show" ? "true" : "false") + "}";
  }
  return lab_error(ok, "menu timeline | map | entity <hex> hide|show");
}

// ---- drawing ----
ui::MenuScreen map_screen(const Entry* card, const ui::MenuPic& photo, const ui::MenuPic& emblem,
                          const std::string& pre, std::vector<Key>* keys) {
  ui::MenuScreen s;
  s.lead = ui::MenuScreen::Lead::Close, s.lead_id = pre + "b";
  // The map layer's Clear marker, away from the thumb (world/map_touch.cpp: it clicks the marker).
  s.ghost = U"Clear marker", s.ghost_id = pre + "g", s.ghost_close = true;
  keys->push_back({"g", Do::ClearMarker, 0});
  if (card && card->travel) {
    // M-C1: the tour's card at the side away from the thumb (the game's is dropped at the draw), Go
    // to Tour under the thumb. The card is an item without an action, so a tap on it doesn't move
    // the pointer off the tour's icon (which would close the card).
    auto u = [](const std::u16string& w) { return ui::decode_ui_text(utf8(w)); };
    ui::MenuScreen::SideCard& c = s.card;
    c.on = true, c.id = pre + "c";
    c.kicker = u(card->category.empty() ? card->sub : card->category);
    c.title = u(card->title);
    char b[64] = "";
    if (card->stations > 0 && card->stations < 1000) {
      snprintf(b, sizeof(b), "%d station%s", card->stations, card->stations == 1 ? "" : "s");
      if (card->minutes > 0 && card->minutes < 10000) snprintf(b + strlen(b), sizeof(b) - strlen(b), " \xc2\xb7 %d min", card->minutes);
    }
    c.meta = ui::utf32(b);
    c.done = card->done;
    c.body = u(card->body);
    c.photo = photo, c.emblem = emblem;
    s.primary = U"Go to tour", s.primary_id = pre + "p";
    keys->push_back({"p", Do::Travel, 0});
  }
  return s;
}

}  // namespace aco::menus_ext

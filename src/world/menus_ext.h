#pragma once
// The tour menu's Map and Timeline tabs for the phone (docs/MENUS.md, "Map and Timeline"), kept out
// of world/menus.cpp, which calls into them. Internal to Aegis's menus.
//
// - Timeline (world/menus_timeline.cpp): DiscoveryTimelinePage's entries, each a tour with the card
//   the game builds for it (title, date line, text, picture), drawn as a list grouped by era, and
//   Travel through the card's own Go to Tour (the game's Travel Yes/No, which Aegis then draws).
// - Map (world/menus_map.cpp): the tour menu's Map tab is WorldMapPage over the same WorldMapManager
//   map that world/map_touch.cpp drives. Aegis keeps the map and its icons, and draws its tab bar,
//   Close, Clear marker, a tour's card at the side away from the thumb (the game's own card is
//   dropped at the draw: skip_game_card) and the card's Go to Tour under the thumb.
//
// Every read checks vtables; every call checks the function's first bytes once (sigs_ok).

#include <windows.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "ui/menus.h"

namespace aco::menus_ext {

// ---- the engine's memory, read safely (as world/menus.cpp) ----
inline uintptr_t base() { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }
inline bool readable(uintptr_t p, size_t n) {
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
// Engine handles {object, meta}: valid while bit 31 of meta is set. Most fields hold a pointer to one.
inline uintptr_t deref(uintptr_t h) {
  if (!readable(h, 16)) return 0;
  return (rd<uint64_t>(h + 8) & 0x80000000ull) ? rd<uintptr_t>(h) : 0;
}
inline uintptr_t hptr(uintptr_t field) { return deref(rd<uintptr_t>(field)); }
inline uintptr_t vt_rva(uintptr_t obj) {
  const uintptr_t v = rd<uintptr_t>(obj);
  return v > base() ? v - base() : 0;
}
// An object behind a field that is either a handle pointer or a plain pointer, if its vtable is `vt`.
inline uintptr_t obj_at(uintptr_t field, uintptr_t vt) {
  const uintptr_t h = hptr(field);
  if (h && vt_rva(h) == vt) return h;
  const uintptr_t p = rd<uintptr_t>(field);
  return p && vt_rva(p) == vt ? p : 0;
}

inline std::string utf8(const std::u16string& w) {
  if (w.empty()) return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, reinterpret_cast<const wchar_t*>(w.data()), int(w.size()), nullptr, 0,
                                    nullptr, nullptr);
  std::string s(size_t(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, reinterpret_cast<const wchar_t*>(w.data()), int(w.size()), s.data(), n, nullptr,
                      nullptr);
  return s;
}

// The map tab's band that keeps the game's UI (fractions of the frame's height): above it the game's
// tab bar and header, below it its key hints (touch-dt r62, 1280x720: the bar's underline is row 72,
// the hints' words start at row 689).
constexpr float kMapChromeTop = 0.106f, kMapChromeBottom = 0.95f;
// The same for the game's map page in a portrait frame (aegis-touch2 r40, 332x720: the tabs' underline
// at 10 %, the right column's Tours Only hint from 89.6 %, the bottom row of hints at 96 %; Aegis's bar
// covers 88.5-95 %). docs/MENUS.md, "The map in portrait".
constexpr float kMapChromeTopPortrait = 0.106f, kMapChromeBottomPortrait = 0.885f;

// The page types (vtables, ACOdyssey.exe 1.5.6).
constexpr uintptr_t kTimelinePageVt = 0x44423e0;  // DiscoveryTimelinePage
constexpr uintptr_t kWorldMapPageVt = 0x4453618;  // WorldMapPage

// A tour as one of these screens shows it: the card the game made for it, read on the UI thread.
// Map: title, sub and body are the card's Title, SubTitle (the category) and Description.
// Timeline: title and sub are the timeline's label and date for the tour ("Herodotos", "484-425 BCE"),
// `tour` the tour's own title.
struct Entry {
  std::u16string title, sub, body, category, tour;
  bool done = false;
  int stations = 0, minutes = 0;  // the card's TotalStations and EstimatedTime
  int era = -1;                   // Timeline: the era it is in (index into the era names), -1 none
  int raw = -1;                   // Timeline: its index in the page's entries
  uintptr_t image = 0, icon = 0;  // the card's Image and Icon handle fields (world/menus.cpp's pic_ref)
  bool travel = false;            // has the card's Go to Tour
  bool operator==(const Entry& o) const {
    return title == o.title && sub == o.sub && body == o.body && category == o.category && tour == o.tour &&
           done == o.done && stations == o.stations && minutes == o.minutes && era == o.era && raw == o.raw &&
           travel == o.travel;
  }
};

bool sigs_ok();  // the functions called below match 1.5.6 (checked once)

// ---- Timeline ----
// The entries in the timeline's order (oldest first), and the eras' names by Entry::era.
std::vector<Entry> timeline_read(uintptr_t page, std::vector<std::u16string>* eras);
bool timeline_travel(uintptr_t page, int raw);  // UI thread: page entry `raw`'s Go to Tour (Entry::raw)
std::string timeline_json(uintptr_t page);        // lab: the page's entries, raw

// ---- Map ----
bool map_card(uintptr_t page, Entry* out);  // the card the game shows (the icon under the pointer)
bool map_travel(uintptr_t page);            // UI thread: that card's Go to Tour
std::string map_json(uintptr_t page);       // lab: the page's view model, card and entities, raw
bool map_card_up();  // a card is up on the map
// Drop the game's card from the frame (render thread, while Aegis draws its own: M-C1): every card on
// the map is one run of UI draws before the UI composite, opened by the same sprite (touch-dt r65), so
// it is a run in core/screen.h's skip sets (screen_skip_run, owner "map-card").
void skip_game_card(bool on);
// The game brought up a card at or after map_now() time t (world/map_touch.cpp's long press: the
// context doesn't say map_card on Aegis's map tab).
bool map_card_since(double t);
double map_now();

// ---- drawing (render thread) ----
// What a tap on a key of these screens does; world/menus.cpp turns them into its actions and adds
// the bar's Close (Esc) and the tabs, as for its other tour menu screens.
enum class Do : uint8_t { Select, Travel, ClearMarker };
struct Key {
  std::string key;
  Do what;
  int index;
};
// The Timeline: rows by era (Section headers), the selected entry on the far side, Go to Tour.
// pics[i]: entry i's picture (its photo or emblem), if the game has drawn it. *selected_top: the
// selected row's top in the list (points), to scroll a new list to it.
ui::MenuScreen timeline_screen(const std::vector<Entry>& rows, const std::vector<std::u16string>& eras, int selected,
                               const std::vector<ui::MenuPic>& pics, const std::string& pre, bool portrait,
                               std::vector<Key>* keys, float* selected_top);
// The Map: the bar and Clear marker and, with a tour's card up, Aegis's card at the side away from
// the thumb (M-C1; in portrait a bottom sheet above the bar; its photo and emblem, if the game has
// drawn them) and Go to Tour above the bar.
ui::MenuScreen map_screen(const Entry* card, const ui::MenuPic& photo, const ui::MenuPic& emblem,
                          const std::string& pre, std::vector<Key>* keys);

// Lab: `menu timeline`, `menu map`, `menu entity <hex> hide|show` (the hidden flag, on the UI thread).
// `child`: the tour menu's current tab page (0 if none); `top`: the page on top of the stack.
std::string verb(const std::vector<std::string>& a, uintptr_t child, uintptr_t top, bool& ok);
void on_ui_thread();  // world/menus.cpp's menu update: runs the lab's queued entity flags

}  // namespace aco::menus_ext

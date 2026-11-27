// The tour menu's Timeline tab (DiscoveryTimelinePage) for the phone: docs/MENUS.md, "The Timeline".
//
// Static (the page's reflection table and its open function 0x2f03070, ACOdyssey.exe 1.5.6): the page
// holds its entries at +0x138 (count +0x140 >> 17), 0x18 bytes each (DiscoveryTimeLineEntry):
//   +0x00 the Entity on the timeline picture the entry is bound to (handle pointer)
//   +0x08 the DiscoveryTour (handle pointer)
//   +0x10 its view model, DiscoveryModeTimelineEntryViewModel (a handle; vtable 0x4441d08), made when
//         the page opens: its +0x20 is the tour's DiscoveryTourTimelineCardViewModel (vtable 0x4441dd0).
// The card has DiscoveryTourCardViewModel's layout: Image +0x260, Icon +0x268, Title +0x270, SubTitle
// +0x274, Description +0x278 (string ids), Tour +0x280, TotalStations +0x288, EstimatedTime +0x28c.
// Its setup (vtable slot 27, 0x2eda1c0) binds Go to Tour to 0x2ef6d60(card), which asks the Travel
// Yes/No through DiscoveryModeManager; Yes (0x2ef6e30) fast-travels to the tour's entry.

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "core/lab.h"
#include "core/log.h"
#include "world/loc.h"
#include "world/menus_ext.h"

namespace aco::menus_ext {
namespace {

constexpr size_t kTlEntries = 0x138, kTlEntriesCount = 0x140, kTlStride = 0x18;
constexpr size_t kTlEntity = 0x00, kTlTour = 0x08, kTlVm = 0x10, kTlVmCard = 0x20;
constexpr uintptr_t kTlEntryVmVt = 0x4441d08, kTlCardVt = 0x4441dd0;
constexpr size_t kCardImage = 0x260, kCardIcon = 0x268, kCardTitle = 0x270, kCardSub = 0x274, kCardDesc = 0x278,
                 kCardTour = 0x280, kCardStations = 0x288, kCardMinutes = 0x28c;
constexpr uintptr_t kCardGoToTour = 0x2ef6d60;  // (card): the Travel Yes/No for the card's tour
constexpr uintptr_t kTourVt = 0x4329250;        // DiscoveryTour
constexpr size_t kTourEntry = 0x18, kTourDone = 0x5c, kEntryTitle = 0x20, kEntryCategory = 0x18, kCategoryTitle = 0x50;

uintptr_t entry_at(uintptr_t page, uint32_t i) { return rd<uintptr_t>(page + kTlEntries) + size_t(i) * kTlStride; }
uint32_t entry_count(uintptr_t page) { return std::min<uint32_t>(rd<uint32_t>(page + kTlEntriesCount) >> 17, 64); }
uintptr_t entry_card(uintptr_t e) {
  const uintptr_t vm = obj_at(e + kTlVm, kTlEntryVmVt);
  return vm ? obj_at(vm + kTlVmCard, kTlCardVt) : 0;
}

}  // namespace

// The tour's own text and state behind a card (also the map's card, world/menus_map.cpp).
void card_entry(uintptr_t card, Entry* e);
void card_entry(uintptr_t card, Entry* e) {
  const uint32_t t = rd<uint32_t>(card + kCardTitle), s = rd<uint32_t>(card + kCardSub), d = rd<uint32_t>(card + kCardDesc);
  e->title = loc_text(t), e->sub = loc_text(s), e->body = loc_text(d);
  e->stations = rd<int32_t>(card + kCardStations);
  e->minutes = rd<int32_t>(card + kCardMinutes);
  e->image = card + kCardImage, e->icon = card + kCardIcon;
  const uintptr_t tour = obj_at(card + kCardTour, kTourVt);
  if (tour) {
    e->done = rd<uint8_t>(tour + kTourDone) != 0;
    const uintptr_t entry = hptr(tour + kTourEntry);
    if (entry) {
      if (e->title.empty()) e->title = loc_text(rd<uint32_t>(entry + kEntryTitle));
      if (const uintptr_t cat = hptr(entry + kEntryCategory)) e->category = loc_text(rd<uint32_t>(cat + kCategoryTitle));
    }
  }
}
bool card_travel(uintptr_t card, uintptr_t vt);
bool card_travel(uintptr_t card, uintptr_t vt) {
  if (!card || vt_rva(card) != vt || !obj_at(card + kCardTour, kTourVt) || !sigs_ok()) return false;
  reinterpret_cast<void(__fastcall*)(uintptr_t)>(base() + kCardGoToTour)(card);
  return true;
}

// What the game's timeline picture says about each tour (live, aegis-touch2 r12): its label and date
// on the picture, and the era it sits in. The picture's texts are its layout's, with string ids
// (`menu texts`); which tour each label belongs to was read from the card the game shows when the
// pointer rests on its figure. Keyed by the card's Title id (the same in every language).
struct Placed {
  uint32_t tour_title, label, date;
  int era;   // index into kEras
  int year;  // the start, for the order (BCE as negative)
};
const Placed kPlaced[] = {
    {100014452, 100016947, 100016946, 0, -2700},  // Knossos: Minoan Civilization, 2700-1350 BCE
    {100011296, 100016949, 100016948, 0, -1700},  // Mycenae: Mycenaean Civilization, 1700-1200 BCE
    {100006214, 100016951, 100016950, 2, -776},   // The Olympic Games: First Olympic Games, 776 BCE
    {100011590, 100016955, 100016954, 3, -490},   // Battle of Marathon: Greco-Persian Wars, c. 490-479 BCE
    {100000458, 100016818, 100016819, 3, -484},   // The Oracle of Delphi: Herodotos, 484-425 BCE
    {100014718, 100016820, 100016821, 3, -480},   // Thermopylai: Battle of Thermopylai, 480 BCE
    {100006838, 100016957, 100016956, 3, -443},   // Democracy in Athens: Perikles' Democratic Reforms, 443-429 BCE
    {100014186, 100016959, 100016958, 3, -431},   // Battle of Amphipolis: Peloponnesian War, 431-404 BCE
};
// The eras along the picture's line: name and span ids.
const uint32_t kEras[][2] = {
    {100016938, 100016939},  // Bronze Age, 3000-1100 BCE
    {100016940, 100016941},  // Geometric Period, 1100-800 BCE
    {100016942, 100016943},  // Archaic Period, 800-490 BCE
    {100016944, 100016945},  // Classical Greece, 490-323 BCE
};

std::vector<Entry> timeline_read(uintptr_t page, std::vector<std::u16string>* eras) {
  std::vector<Entry> out;
  if (eras) eras->clear();
  if (!page || vt_rva(page) != kTimelinePageVt) return out;
  if (eras)
    for (const auto& e : kEras) {
      std::u16string name = loc_text(e[0]);
      const std::u16string span = loc_text(e[1]);
      if (!span.empty()) name += u" \u00b7 " + span;
      eras->push_back(name);
    }
  std::vector<std::pair<int, Entry>> placed;  // (year, entry); entries the table doesn't know go last
  const uint32_t n = entry_count(page);
  for (uint32_t i = 0; i < n; ++i) {
    const uintptr_t card = entry_card(entry_at(page, i));
    if (!card) continue;  // made when the page opens: without one there is nothing to show or travel to
    Entry e;
    card_entry(card, &e);
    e.travel = true;
    e.raw = int(i);
    e.tour = e.title;
    int year = 1 << 20;
    const uint32_t tid = rd<uint32_t>(card + kCardTitle);
    for (const auto& p : kPlaced)
      if (p.tour_title == tid) {
        const std::u16string label = loc_text(p.label), date = loc_text(p.date);
        if (!label.empty()) e.title = label;
        e.sub = date;
        e.era = p.era;
        year = p.year;
      }
    if (e.era < 0) e.sub = e.category;
    if (!e.title.empty()) placed.push_back({year, e});
  }
  std::stable_sort(placed.begin(), placed.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  for (auto& [y, e] : placed) out.push_back(std::move(e));
  return out;
}

bool timeline_travel(uintptr_t page, int raw) {
  if (!page || vt_rva(page) != kTimelinePageVt || raw < 0 || uint32_t(raw) >= entry_count(page)) return false;
  return card_travel(entry_card(entry_at(page, uint32_t(raw))), kTlCardVt);
}

ui::MenuScreen timeline_screen(const std::vector<Entry>& rows, const std::vector<std::u16string>& eras, int selected,
                               const std::vector<ui::MenuPic>& pics, const std::string& pre, bool portrait,
                               std::vector<Key>* keys, float* selected_top) {
  auto u = [](const std::u16string& w) { return ui::decode_ui_text(utf8(w)); };
  ui::MenuScreen s;
  s.kicker = U"Discovery Tour";
  s.title = U"Timeline";
  int done = 0, era = -2;
  float y = 0;
  *selected_top = 0;
  for (size_t i = 0; i < rows.size(); ++i) {
    const Entry& e = rows[i];
    if (e.era != era && e.era >= 0 && size_t(e.era) < eras.size()) {
      ui::MenuRow h;
      h.kind = ui::MenuRow::Kind::Section;
      h.title = u(eras[size_t(e.era)]);
      s.rows.push_back(h);
      y += 24 + 8;
    }
    era = e.era;
    ui::MenuRow r;
    // The picture's label and date, and the tour it leads to.
    r.title = u(e.title);
    r.sub = u(e.sub);
    if (!e.tour.empty() && e.tour != e.title) r.sub += (r.sub.empty() ? U"" : U" · ") + u(e.tour);
    r.check = e.done;
    r.icon = e.done ? ui::MenuRow::Icon::EmblemDone : ui::MenuRow::Icon::Emblem;
    if (i < pics.size() && pics[i].ok()) r.picture = pics[i], r.icon = ui::MenuRow::Icon::Picture;
    r.selected = int(i) == selected;
    r.id = pre + "r" + std::to_string(i);
    keys->push_back({"r" + std::to_string(i), Do::Select, int(i)});
    if (int(i) == selected) *selected_top = y;
    y += 56 + 8;
    s.rows.push_back(r);
    done += e.done ? 1 : 0;
  }
  char b[32];
  snprintf(b, sizeof(b), "%d/%zu", done, rows.size());
  s.right = ui::utf32(b);
  if (selected >= 0 && size_t(selected) < rows.size()) {
    const Entry& e = rows[size_t(selected)];
    // The far side is the tour the entry travels to: its category, title and text.
    s.detail_kicker = u(e.category.empty() ? e.sub : e.category);
    s.detail_title = u(e.tour.empty() ? e.title : e.tour);
    std::u32string body = u(e.body);
    if (e.stations > 0) {
      snprintf(b, sizeof(b), "%d stations", e.stations);
      body += (body.empty() ? U"" : U"\n\n") + ui::utf32(b);
      if (e.minutes > 0) snprintf(b, sizeof(b), " \xc2\xb7 %d min", e.minutes), body += ui::utf32(b);
    }
    s.detail_body = body;
    if (!portrait && size_t(selected) < pics.size()) s.detail_pic = pics[size_t(selected)];
    if (e.travel) {
      s.primary = U"Go to tour", s.primary_id = pre + "p";
      keys->push_back({"p", Do::Travel, selected});
    }
  }
  s.list_id = pre + "l";
  s.lead = ui::MenuScreen::Lead::Close, s.lead_id = pre + "b";
  return s;
}

std::string timeline_json(uintptr_t page) {
  if (!page || vt_rva(page) != kTimelinePageVt) return "null";
  const uint32_t n = entry_count(page);
  char b[512];
  snprintf(b, sizeof(b), "{\"page\":\"%llx\",\"entity\":\"%llx\",\"vm100\":\"%llx\",\"n\":%u,\"entries\":[",
           (unsigned long long)page, (unsigned long long)rd<uintptr_t>(page + 0xc0),
           (unsigned long long)hptr(page + 0x100), n);
  std::string out = b;
  for (uint32_t i = 0; i < n; ++i) {
    const uintptr_t e = entry_at(page, i);
    const uintptr_t ent = hptr(e + kTlEntity), tour = hptr(e + kTlTour), vm = hptr(e + kTlVm);
    const uintptr_t card = entry_card(e);
    snprintf(b, sizeof(b),
             "%s{\"at\":\"%llx\",\"entity\":\"%llx\",\"entity_vt\":\"%llx\",\"tour\":\"%llx\",\"tour_vt\":\"%llx\","
             "\"vm\":\"%llx\",\"vm_vt\":\"%llx\",\"vm20\":\"%llx\",\"card\":\"%llx\",\"ids\":[%u,%u,%u],"
             "\"stations\":%d,\"minutes\":%d,\"img\":\"%llx\",\"icon\":\"%llx\",",
             i ? "," : "", (unsigned long long)e, (unsigned long long)ent, (unsigned long long)vt_rva(ent),
             (unsigned long long)tour, (unsigned long long)vt_rva(tour), (unsigned long long)vm,
             (unsigned long long)vt_rva(vm), (unsigned long long)rd<uintptr_t>(vm + kTlVmCard), (unsigned long long)card,
             rd<uint32_t>(card + kCardTitle), rd<uint32_t>(card + kCardSub), rd<uint32_t>(card + kCardDesc),
             rd<int32_t>(card + kCardStations), rd<int32_t>(card + kCardMinutes), (unsigned long long)hptr(card + kCardImage),
             (unsigned long long)hptr(card + kCardIcon));
    out += b;
    Entry x;
    if (card) card_entry(card, &x);
    out += "\"title\":" + json_str(utf8(x.title)) + ",\"sub\":" + json_str(utf8(x.sub)) +
           ",\"desc\":" + json_str(utf8(x.body)) + ",\"category\":" + json_str(utf8(x.category)) +
           ",\"done\":" + std::string(x.done ? "true" : "false") + "}";
  }
  return out + "]}";
}

}  // namespace aco::menus_ext

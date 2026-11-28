// CPU preview of Aegis's menus (src/ui/menus), for working on their look without the game:
// draws a sample screen over a raw RGBA image as the GPU path would. tools/ui-preview/menus builds
// this with the host compiler (-DUI_HOST) and converts PNGs.
//
//   menus <in.rgba> <out.rgba> <w> <h> <scene> <right|left|both> [scroll_pt]
//
// Scenes: pause, tours, list, options, confirm, title, map (in portrait the card is a bottom sheet),
// mapempty. The frame is the phone's screen (portrait when h > w), 393 points on its short side,
// with an iPhone 15 Pro's safe area.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "ui/menus.h"

using namespace aco::ui;

int main(int argc, char** argv) {
  if (argc < 7) {
    fprintf(stderr, "usage: menus in.rgba out.rgba w h scene right|left|both [scroll_pt]\n");
    return 2;
  }
  const int W = atoi(argv[3]), H = atoi(argv[4]);
  const std::string scene = argv[5], hand = argv[6];
  const float scroll = argc > 7 ? float(atof(argv[7])) : 0;
  std::ifstream in(argv[1], std::ios::binary);
  std::vector<uint8_t> img(std::istreambuf_iterator<char>(in), {});
  if (img.size() != size_t(W) * size_t(H) * 4) {
    fprintf(stderr, "image size %zu != %dx%dx4\n", img.size(), W, H);
    return 1;
  }
  const bool portrait = H > W;
  Metrics m = default_metrics(float(W), float(H), portrait, hand == "left");
  const float k = m.px_per_pt;
  m.safe = portrait ? Rect{0, 59 * k, float(W), float(H) - (59 + 34) * k}
                    : Rect{59 * k, 0, float(W) - 118 * k, float(H) - 21 * k};
  DrawList dl;
  // The game's frame behind a mod-drawn menu is dimmed a little, as the game's own pages are (not the
  // map, which stays the game's).
  if (scene != "map" && scene != "mapempty")
    dl.panel({0, 0, float(W), float(H)}, 0, rgba(4, 5, 7, 0.45f), rgba(4, 5, 7, 0.55f));
  MenuPlaced placed;
  const std::vector<std::u32string> tour_tabs = {U"Map", U"Tours", U"Characters", U"Timeline", U"Help"};
  if (scene == "map" || scene == "mapempty") {
    // The Map tab (world/menus_map.cpp): the bar, Clear marker and, with a tour's card up, Aegis's card
    // at the far side and Go to Tour.
    MenuScreen s;
    s.lead = MenuScreen::Lead::Close, s.lead_id = "mnu.c6.b";
    s.tabs = tour_tabs, s.tab = 0, s.tab_prefix = "mnu.c6.t";
    s.ghost = U"Clear marker", s.ghost_id = "mnu.c6.g", s.ghost_close = true;
    if (scene == "map") {
      s.primary = U"Go to tour", s.primary_id = "mnu.c6.p";
      // The tour's card at the far side (M-C1); no picture here, so its place shows.
      s.card.on = true, s.card.id = "mnu.c6.c";
      s.card.kicker = U"Daily Life", s.card.title = U"The Urban Household";
      s.card.meta = U"8 stations \u00b7 16 min", s.card.done = true;
      s.card.body = U"Explore a typical Athenian home.";
    }
    placed = draw_menu(dl, m, s, 0);
  } else if (scene == "confirm") {
    ConfirmScreen c;
    c.title = U"Travel";
    c.body = U"Your character will be moved to this location.";
    c.yes_id = "mnu.c1.yes", c.no_id = "mnu.c1.no";
    placed = draw_confirm(dl, m, c, hand == "both");
  } else {
    MenuScreen s;
    if (scene == "pause") {
      s.kicker = U"Paused", s.title = U"Discovery Tour";
      s.bottom_up = true;
      const char32_t* rows[] = {U"Options", U"Credits", U"Quit to Title Screen"};
      for (int i = 0; i < 3; ++i) {
        MenuRow r;
        r.title = rows[i], r.chevron = i < 2, r.id = "mnu.c1." + std::to_string(i + 1);
        if (i == 0) r.icon = MenuRow::Icon::Gear;
        s.rows.push_back(r);
      }
      s.list_id = "mnu.l1";
      s.primary = U"Resume", s.primary_id = "mnu.c1.0";
      s.ghost = U"Quit to Desktop", s.ghost_id = "mnu.c1.4";
    } else if (scene == "tours") {
      s.kicker = U"Discovery Tour", s.title = U"Tours", s.right = U"1/30 done";
      MenuRow sug;
      sug.kicker = U"Suggested", sug.title = U"The Urban Household", sug.sub = U"Daily Life", sug.gold = true;
      sug.chevron = true, sug.icon = MenuRow::Icon::Emblem, sug.id = "mnu.c2.0";
      s.rows.push_back(sug);
      const char32_t* cats[] = {U"Daily Life", U"Politics and Philosophy", U"Art, Religion, and Myths",
                                U"Battles and Wars", U"Famous Cities"};
      const char32_t* prog[] = {U"0/9", U"0/4", U"0/5", U"0/5", U"1/7"};
      const float frac[] = {0, 0, 0, 0, 1 / 7.0f};
      for (int i = 0; i < 5; ++i) {
        MenuRow r;
        r.title = cats[i], r.sub = prog[i], r.progress = frac[i], r.chevron = true, r.icon = MenuRow::Icon::Emblem;
        r.id = "mnu.c2." + std::to_string(i + 1);
        s.rows.push_back(r);
      }
      MenuRow o;
      o.title = U"Tour options", o.icon = MenuRow::Icon::Gear, o.chevron = true, o.id = "mnu.c2.6";
      s.rows.push_back(o);
      s.list_id = "mnu.l2";
      s.lead = MenuScreen::Lead::Close, s.lead_id = "mnu.close";
      s.tabs = tour_tabs, s.tab = 1, s.tab_prefix = "mnu.tab";
      s.detail_kicker = U"0 of 9 tours", s.detail_title = U"Daily Life";
      s.detail_body = U"Explore the everyday activities of the ancient Greeks.";
    } else if (scene == "list") {
      s.kicker = U"Tours", s.title = U"Famous Cities", s.right = U"1/7 done";
      if (portrait) s.subtitle = U"Witness some of ancient Greece's most magnificent buildings and structures.";
      const char32_t* names[] = {U"The Akropolis of Athens", U"Mycenae", U"Gods of Olympia", U"The Agora of Athens",
                                 U"The Oracle of Delphi", U"Piraeus", U"Sanctuary of Asklepios at Epidauros"};
      for (int i = 0; i < 7; ++i) {
        MenuRow r;
        r.title = names[i], r.icon = i == 0 ? MenuRow::Icon::EmblemDone : MenuRow::Icon::Emblem, r.check = i == 0;
        r.selected = i == 3, r.id = "mnu.c3." + std::to_string(i);
        s.rows.push_back(r);
      }
      s.list_id = "mnu.l3";
      s.primary = U"Go to tour", s.primary_id = "mnu.c3.go";
      s.lead = MenuScreen::Lead::Back, s.lead_id = "mnu.back";
      s.tabs = tour_tabs, s.tab = 1, s.tab_prefix = "mnu.tab";
      s.detail_kicker = U"Famous Cities", s.detail_title = U"The Agora of Athens";
      s.detail_body = U"The tour's description, from the game.";
    } else if (scene == "chars") {
      // Character Selection: the current one (gold, "Current", just applied), a highlighted one,
      // locked ones dimmed with a lock; the primary is Select for the highlighted row.
      s.kicker = U"Characters", s.title = U"Character Selection", s.right = U"8/35 Unlocked";
      const char32_t* names[] = {U"Kassandra", U"Alexios", U"Young Boy", U"Young Girl", U"Athenian Soldier",
                                 U"Spartan Soldier", U"Hippokrates", U"Herodotos", U"Sokrates", U"Perikles"};
      for (int i = 0; i < 10; ++i) {
        MenuRow r;
        r.title = names[i], r.id = "mnu.c6.r" + std::to_string(i);
        r.chosen = i == 2, r.selected = i == 4, r.locked = i >= 6, r.enabled = !r.locked;
        if (r.chosen) r.tag = U"Current", r.flash = 0.6f;
        s.rows.push_back(r);
      }
      s.list_id = "mnu.l6";
      s.primary = U"Select", s.primary_id = "mnu.c6.p", s.primary_icon = MenuScreen::PrimaryIcon::Check;
      s.lead = MenuScreen::Lead::Back, s.lead_id = "mnu.back";
      s.tabs = tour_tabs, s.tab = 2, s.tab_prefix = "mnu.tab";
      s.detail_kicker = U"Character Selection", s.detail_title = U"Athenian Soldier";
    } else if (scene == "chars-locked") {
      s.kicker = U"Characters", s.title = U"Character Selection", s.right = U"8/35 Unlocked";
      const char32_t* names[] = {U"Kassandra", U"Alexios", U"Young Boy", U"Hippokrates", U"Herodotos"};
      for (int i = 0; i < 5; ++i) {
        MenuRow r;
        r.title = names[i], r.id = "mnu.c7.r" + std::to_string(i);
        r.chosen = i == 0, r.selected = i == 3, r.locked = i >= 3, r.enabled = !r.locked;
        if (r.chosen) r.tag = U"Current";
        s.rows.push_back(r);
      }
      s.list_id = "mnu.l7";
      s.primary = U"Locked", s.primary_id = "mnu.c7.p", s.primary_icon = MenuScreen::PrimaryIcon::Lock;
      s.primary_enabled = false;
      s.lead = MenuScreen::Lead::Back, s.lead_id = "mnu.back";
      s.tabs = tour_tabs, s.tab = 2, s.tab_prefix = "mnu.tab";
    } else if (scene == "options") {
      s.kicker = U"Settings", s.title = U"Quick settings";
      MenuRow b;
      b.kind = MenuRow::Kind::Slider, b.title = U"Brightness", b.value = U"50 %", b.fraction = 0.5f, b.id = "mnu.c4.0";
      s.rows.push_back(b);
      MenuRow t;
      t.kind = MenuRow::Kind::Toggle, t.title = U"Subtitles", t.on = true, t.id = "mnu.c4.1";
      s.rows.push_back(t);
      t.title = U"Speaker name", t.id = "mnu.c4.2";
      s.rows.push_back(t);
      MenuRow st;
      st.kind = MenuRow::Kind::Stepper, st.title = U"Text size", st.value = U"Smaller", st.index = 0, st.count = 3;
      st.id = "mnu.c4.3";
      s.rows.push_back(st);
      MenuRow v = b;
      v.title = U"Master volume", v.value = U"80", v.fraction = 0.8f, v.count = 11, v.id = "mnu.c4.4";
      s.rows.push_back(v);
      s.list_id = "mnu.l4";
      s.lead = MenuScreen::Lead::Back, s.lead_id = "mnu.back";
      s.detail_kicker = U"Brightness";
      s.detail_body = U"The game's own description of the focused setting.";
    } else if (scene == "title") {
      s.kicker = U"Assassin's Creed", s.title = U"ODYSSEY";
      s.title_pt = portrait ? 40 : 36, s.title_track = 0.16f;
      s.bottom_up = portrait;
      // The game's entries in its order, all equal rows, none put above the others.
      std::vector<const char32_t*> rows = {U"Continue", U"New Game", U"Load Game", U"The Fate of Atlantis",
                                           U"Discovery Tour", U"My Stories", U"Options"};
      for (size_t i = 0; i < rows.size(); ++i) {
        MenuRow r;
        const std::u32string t = rows[i];
        r.title = t, r.chevron = t != U"Continue" && t != U"New Game" && t != U"Discovery Tour";
        r.id = "mnu.c5." + std::to_string(i);
        s.rows.push_back(r);
      }
      s.list_id = "mnu.l5";
      s.ghost = U"Quit to Desktop", s.ghost_id = "mnu.c5.g";
    } else {
      fprintf(stderr, "unknown scene %s\n", scene.c_str());
      return 2;
    }
    Scroller sc;
    placed = draw_menu(dl, m, s, scroll);
  }
  host_render(dl, img.data(), W, H);
  std::ofstream(argv[2], std::ios::binary).write(reinterpret_cast<const char*>(img.data()), std::streamsize(img.size()));
  int small = 0;
  for (const auto& it : placed.items)
    if (it.r.w < 44 * k - 0.5f || it.r.h < 44 * k - 0.5f) ++small;
  printf("%s: %zu items (%d under 44 pt), %zu groups, list %.0f of %.0f pt\n", scene.c_str(), placed.items.size(), small,
         placed.groups.size(), placed.view_pt, placed.content_pt);
  for (const auto& it : placed.items)
    printf("  %s%s%s [%.0f,%.0f %.0fx%.0f]\n", it.id.c_str(), it.group.empty() ? "" : (" in " + it.group).c_str(),
           it.stream ? " stream" : "", it.r.x / k, it.r.y / k, it.r.w / k, it.r.h / k);
  return 0;
}

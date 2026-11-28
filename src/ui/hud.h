#pragma once
// Odyssey's in-world HUD drawn by Aegis for a phone (direction C, docs/TOUCH.md "The HUD"): a
// heading strip for the compass, the tour as a chip that opens into a card, and a tray for the
// explore tools, game-styled and touch-sized, laid out around the phone's own controls: Pause (top
// leading), its menu button (top trailing), Interact (bottom trailing) and the move stick's zone
// (bottom leading). Host-buildable: tools/ui-preview/hud draws it over a screenshot.
//
// Everything is in the frame's pixels; Metrics (ui/cards.h) converts the phone's points.

#include <string>
#include <vector>

#include "ui/canvas.h"
#include "ui/cards.h"
#include "ui/menus.h"

namespace aco::ui {

// One thing the compass shows. bearing: degrees clockwise from north; dist_m < 0: no distance.
struct HudMarker {
  enum class Kind : uint8_t { Station, Guide, Custom, Other };
  Kind kind = Kind::Other;
  float bearing = 0;
  float dist_m = -1;
  bool tracked = false;  // the one the tour leads to: drawn largest, clamped at the strip's end, its distance shown
};

struct HudCompass {
  float heading = 0;  // the view's yaw, degrees clockwise from north
  std::vector<HudMarker> markers;
};

struct HudTour {
  bool active = false;
  std::u32string title;      // "The Urban Household"
  std::u32string kicker;     // the category ("Daily Life"), may be empty
  std::u32string objective;  // "Tour Stations"
  int done = 0, total = 0;   // stations
  float next_m = -1;         // the tracked station's distance (< 0: unknown)
  MenuPic emblem;            // the game's emblem (else a drawn one)
};

struct HudState {
  float card = 0;          // the tour card: 0 closed .. 1 open (its fade)
  bool tray_open = false;  // the tools tray
  bool chip = true;        // the chip and card may show (not over a game card that has its own buttons there)
  bool tools = true;       // the tray's button may show (likewise)
  std::string serial = "1";  // item ids: hud.<serial>.<key>
};

struct HudPlaced {
  // compass (opens the map), tour (toggles the card), card.map, card.tours, card (the card's body:
  // a tap there keeps it open), tools (the tray's button), t.tours, t.ikaros, t.photo, t.torch,
  // t.meditate (the tray's cells)
  std::vector<MenuItem> items;
  Rect compass, chip, card, tray;  // frame pixels; w = 0 when not drawn
  float radius_px = 0;             // the cards' corner radius
};

// Where the phone puts its own controls (points), so the HUD keeps clear of them.
struct HudPhone {
  Rect pause, more, interact;  // top leading, top trailing (its menu), bottom trailing
  Rect stick;                  // the move stick's zone: 300 x 200 (landscape) or 280 x 200 (portrait), bottom leading
  Rect overlay;                // the phone's overlay area (the safe area, inset)
};
HudPhone hud_phone(const Metrics& m);

HudPlaced draw_hud(DrawList& dl, const Metrics& m, const HudCompass& c, const HudTour& t, const HudState& s);

}  // namespace aco::ui

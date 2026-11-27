#pragma once
// Odyssey's startup screen ("Checking for additional content...") laid out for a portrait phone
// (world/loadscreen.h; docs/TOUCH.md, "The startup screen"): the game's emblem and logo, taken from
// its own sprite draws, scaled to the phone's width and stacked, and the status line centred near
// the bottom in the cards' type. The game's background stays (a crop of its own render).

#include <string>

#include "ui/cards.h"

namespace aco::ui {

struct StartupPlaced {
  Rect emblem, logo, status;  // w = 0: not placed
};

// Where the emblem (aspect w/h, 0 = none) and the logo go, and the status line (drawn into dl,
// faded by alpha). Portrait: the emblem at about 56% of the safe width over the logo at the safe
// width less 20 pt gutters, the pair centred a little above the middle; the status line one or two
// lines high, 44 pt above the safe area's bottom. The caller draws the two pictures into the rects.
StartupPlaced draw_startup(DrawList& dl, const Metrics& m, float emblem_aspect, float logo_aspect,
                           const std::u32string& status, float alpha);

}  // namespace aco::ui

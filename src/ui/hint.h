#pragma once
// A loading screen's hint as a phone card (world/loading_hint.h; docs/TOUCH.md, "Loading hints"):
// the game's gold title and its text, wrapped to the phone's safe width, on the cards' dark glass,
// in the lower third, with two buttons for the previous and next hint (the game's Q and E).

#include <string>

#include "ui/cards.h"

namespace aco::ui {

struct HintPlaced {
  Rect card, prev, next;  // w = 0: not drawn
  float radius_px = 0;    // the buttons' corner radius
};

// alpha fades the whole card (0..1). Portrait: the safe width less 16 pt gutters, its bottom 28 pt
// above the safe area's; landscape: a column on the thumb side (right, or left for the left hand).
HintPlaced draw_loading_hint(DrawList& dl, const Metrics& m, const std::u32string& title, const std::u32string& body,
                             float alpha);

}  // namespace aco::ui

#include "ui/loadscreen.h"

#include <algorithm>
#include <cmath>

namespace aco::ui {
namespace {
Rect snap(Rect r) {
  const float x0 = std::round(r.x), y0 = std::round(r.y);
  return {x0, y0, std::round(r.right()) - x0, std::round(r.bottom()) - y0};
}
}  // namespace

StartupPlaced draw_startup(DrawList& dl, const Metrics& m, float emblem_aspect, float logo_aspect,
                           const std::u32string& status, float alpha) {
  StartupPlaced out;
  const float k = m.px_per_pt;
  const Rect S = m.safe;
  // The pictures: as wide as the phone allows, the emblem narrower, as on the game's own screen
  // (the game draws the emblem's picture at about 0.47 of the logo picture's width; a little more here).
  const float gutter = 20 * k;
  float lw = S.w - 2 * gutter, lh = logo_aspect > 0 ? lw / logo_aspect : 0;
  float ew = emblem_aspect > 0 ? 0.56f * S.w : 0, eh = emblem_aspect > 0 ? ew / emblem_aspect : 0;
  // Keep the pair within the upper 70% of the safe height (a short phone, or a tall emblem).
  const float gap = (eh > 0 && lh > 0) ? 0.035f * S.h : 0;
  const float room = 0.70f * S.h;
  if (eh + gap + lh > room && eh + lh > 0) {
    const float f = (room - gap) / (eh + lh);
    ew *= f, eh *= f, lw *= f, lh *= f;
  }
  // Centred a little above the middle, so the status line has the bottom to itself.
  const float top = S.y + 0.44f * S.h - 0.5f * (eh + gap + lh);
  if (eh > 0) out.emblem = snap({S.x + 0.5f * (S.w - ew), top, ew, eh});
  if (lh > 0) out.logo = snap({S.x + 0.5f * (S.w - lw), top + eh + gap, lw, lh});
  // The status line: the game's light grey over its dark art, with a soft shadow, as its own line.
  if (!status.empty() && alpha > 0.01f) {
    const TextStyle ts{Face::Bold, 18 * k, 0.06f * 18 * k, 1.25f};
    const float w = S.w - 2 * 24 * k;
    const TextLayout tl = layout_text(status, ts, w, 2);
    const float y = S.bottom() - 44 * k - tl.height;
    // A faint band behind it, so the line reads over a bright part of the art.
    dl.band({S.x, y - 18 * k, S.w, tl.height + 36 * k}, rgba(0, 0, 0, 0.28f * alpha), 0.25f * S.w, 0.25f * S.w,
            14 * k);
    dl.text_shadowed(tl, ts, S.x + 24 * k, std::round(y), w, Align::Center, rgba(226, 222, 214, alpha),
                     rgba(0, 0, 0, 0.6f * alpha), 0, 1.5f * k);
    out.status = snap({S.x + 24 * k, y, w, tl.height});
  }
  return out;
}

}  // namespace aco::ui

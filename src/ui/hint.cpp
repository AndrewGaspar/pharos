#include "ui/hint.h"

#include <algorithm>
#include <cmath>

namespace aco::ui {
namespace {

float snap(float v) { return std::round(v); }
Rect snap(Rect r) {
  const float x0 = std::round(r.x), y0 = std::round(r.y);
  return {x0, y0, std::round(r.right()) - x0, std::round(r.bottom()) - y0};
}

// A chevron pointing left (dir -1) or right (dir 1), centred at (cx, cy), `s` pixels tall.
void chevron(DrawList& dl, float cx, float cy, float s, int dir, float half_w, Color c) {
  const float dx = 0.28f * s * float(dir), dy = 0.5f * s;
  dl.segment(cx - dx, cy - dy, cx + dx, cy, half_w, c);
  dl.segment(cx + dx, cy, cx - dx, cy + dy, half_w, c);
}

}  // namespace

HintPlaced draw_loading_hint(DrawList& dl, const Metrics& m, const std::u32string& title, const std::u32string& body,
                             float alpha) {
  HintPlaced out;
  if ((title.empty() && body.empty()) || !(alpha > 0.01f)) return out;
  const Style& s = style();
  const float k = m.px_per_pt;
  const Rect S = m.safe;
  auto A = [&](Color c) { return with_alpha(c, c.a * alpha); };
  // Width and the column's x.
  float w, x;
  if (m.portrait) {
    w = S.w - 2 * 16 * k;
    x = S.x + 16 * k;
  } else {
    w = std::clamp(0.42f * S.w, 300 * k, 480 * k);
    x = m.left_hand ? S.x + 16 * k : S.right() - 16 * k - w;
  }
  w = snap(std::max(120 * k, w));
  const float pad = 18 * k;
  const float inner = w - 2 * pad;
  // The game's hint: a gold title over light grey text (DIN-like, as Barlow here).
  const TextStyle ts_title{Face::Bold, 21 * k, 0.005f * 21 * k, 1.12f};
  const TextStyle ts_body{Face::Body, 16.5f * k, 0, 1.3f};
  const TextLayout tl_title = layout_text(title, ts_title, inner, 2);
  // The body takes what the lower part of the screen holds: at most about half the safe height.
  const float btn_h = 48 * k, gap_title = 8 * k, gap_row = 14 * k;
  const float max_h = (m.portrait ? 0.56f : 0.66f) * S.h;
  const float fixed = 2 * pad + tl_title.height + (title.empty() ? 0 : gap_title) + gap_row + btn_h;
  const int max_lines = std::max(2, int((max_h - fixed) / (ts_body.px * ts_body.line_height)));
  const TextLayout tl_body = layout_text(body, ts_body, inner, max_lines);
  const float h = snap(fixed + tl_body.height);
  const float bottom = S.bottom() - (m.portrait ? 28 : 16) * k;
  const Rect card = snap(Rect{x, bottom - h, w, h});
  const float rad = s.radius * k;
  dl.shadow({card.x - 1 * k, card.y + 2 * k, card.w + 2 * k, card.h + 2 * k}, rad + 2 * k, 16 * k, A(s.shadow));
  dl.panel(card, rad, A(s.glass_top), A(s.glass_bottom), std::max(1.0f, 1.0f * k), A(s.edge));
  dl.panel({card.x, card.y, card.w, card.h * 0.35f}, rad, A(rgba(255, 255, 255, 0.06f)), A(rgba(255, 255, 255, 0.0f)), 0, {});
  float y = card.y + pad;
  if (!title.empty()) {
    dl.text(tl_title, ts_title, card.x + pad, snap(y), inner, Align::Left, A(s.gold_text));
    y += tl_title.height + gap_title;
  }
  dl.text(tl_body, ts_body, card.x + pad, snap(y), inner, Align::Left, A(rgba(226, 222, 214, 1.0f)));
  // Previous and next under the text: one at each end of the row, each a third of it wide.
  const float bw = snap(std::min(inner * 0.5f - 6 * k, std::max(64 * k, inner / 3)));
  const float by = card.bottom() - pad - btn_h;
  out.prev = snap(Rect{card.x + pad, by, bw, btn_h});
  out.next = snap(Rect{card.right() - pad - bw, by, bw, btn_h});
  const float brad = 8 * k;
  for (int i = 0; i < 2; ++i) {
    const Rect& r = i ? out.next : out.prev;
    dl.panel(r, brad, A(rgba(255, 255, 255, 0.09f)), A(rgba(255, 255, 255, 0.04f)), std::max(1.0f, 1.0f * k),
             A(with_alpha(s.gold, 0.45f)));
    chevron(dl, r.x + r.w * 0.5f, r.y + r.h * 0.5f, 16 * k, i ? 1 : -1, std::max(1.0f, 1.3f * k), A(s.gold));
  }
  // A divider between the text and the buttons.
  dl.band({card.x + pad, by - gap_row * 0.5f - 0.5f * k, inner, std::max(1.0f, 1.0f * k)}, A(with_alpha(s.gold, 0.22f)),
          inner * 0.2f, inner * 0.2f);
  out.card = card;
  out.radius_px = brad;
  return out;
}

}  // namespace aco::ui

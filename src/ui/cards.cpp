#include "ui/cards.h"

#include <algorithm>
#include <cmath>

namespace aco::ui {

const Style& style() {
  static const Style s;
  return s;
}

Metrics default_metrics(float frame_w, float frame_h, bool portrait, bool left_hand) {
  Metrics m;
  m.frame_w = frame_w;
  m.frame_h = frame_h;
  m.portrait = portrait;
  m.left_hand = left_hand;
  // An iPhone-sized phone: 393 points across its short side.
  m.px_per_pt = (portrait ? frame_w : frame_h) / 393.0f;
  m.safe = {0, 0, frame_w, frame_h};
  return m;
}

namespace {
constexpr float kTopReserve = 64;  // pt: the phone's menu button and the Skip / Close widgets
constexpr float kEdge = 12;        // pt between the thumb-side column and the safe edge
constexpr float kBottom = 12;      // pt below the lowest card
constexpr float kGutter = 16;      // pt: portrait side gutters

float snap(float v) { return std::round(v); }
Rect snap(Rect r) {
  const float x0 = std::round(r.x), y0 = std::round(r.y);
  return {x0, y0, std::round(r.right()) - x0, std::round(r.bottom()) - y0};
}
}  // namespace

float measure_card(const Metrics& m, float w, const Card& c, bool many, TextStyle* ts, TextLayout* tl) {
  const Style& s = style();
  return measure_card(m, w, c, many ? s.text_pt_many : s.text_pt, many ? s.row_min_many : s.row_min,
                      many ? 2 : s.max_lines, ts, tl);
}

float measure_card(const Metrics& m, float w, const Card& c, float text_pt, float row_min, int max_lines,
                   TextStyle* ts, TextLayout* tl) {
  const Style& s = style();
  const float k = m.px_per_pt;
  ts->face = Face::Body;
  ts->px = text_pt * k;
  ts->line_height = s.line;
  ts->tracking = 0;
  const float icon = c.important ? 16 * k : 0;
  const float inner = std::max(10.0f, w - 2 * s.pad_x * k - icon);
  *tl = layout_text(c.text, *ts, inner, max_lines);
  return std::max(row_min * k, snap(tl->height + 2 * s.pad_y * k));
}

void draw_card(DrawList& dl, const Metrics& m, Rect r, const Card& c, const TextStyle& ts, const TextLayout& tl) {
  const Style& s = style();
  const float k = m.px_per_pt;
  const float rad = s.radius * k;
  const float fade = c.enabled ? 1.0f : 0.45f;
  auto A = [&](Color col, float mul = 1) { return with_alpha(col, col.a * mul * fade); };
  // A soft shadow under the glass keeps the card legible over bright sky and marble.
  dl.shadow({r.x - 1 * k, r.y + 2 * k, r.w + 2 * k, r.h + 2 * k}, rad + 2 * k, 14 * k, A(s.shadow, c.seen ? 0.7f : 1));
  Color edge = s.edge;
  float edge_w = std::max(1.0f, 1.0f * k);
  if (c.important) edge = with_alpha(s.gold, c.seen ? 0.45f : 0.8f), edge_w = std::max(1.0f, 1.25f * k);
  if (c.highlighted) edge = with_alpha(rgba(255, 244, 220), c.important ? 0.85f : 0.55f);
  dl.panel(r, rad, A(s.glass_top, c.seen ? 0.85f : 1), A(s.glass_bottom, c.seen ? 0.85f : 1), edge_w, A(edge));
  // A faint sheen on the upper half, as on Odyssey's own panels.
  dl.panel({r.x, r.y, r.w, r.h * 0.55f}, rad, A(rgba(255, 255, 255, 0.07f)), A(rgba(255, 255, 255, 0.0f)), 0, {});
  float tx = r.x + s.pad_x * k;
  const float ty = snap(r.y + (r.h - tl.height) * 0.5f);
  if (c.important) {
    const float cy = ty + tl.pitch * 0.5f;
    dl.diamond(tx + 5 * k, cy, 5.5f * k, A(s.gold, c.seen ? 0.55f : 1));
    tx += 16 * k;
  }
  if (c.highlighted) {
    // The game's own highlight: a short gold bar inside the leading edge.
    dl.panel({r.x + 4 * k, r.y + r.h * 0.25f, 2.5f * k, r.h * 0.5f}, 1.25f * k, A(s.gold), A(s.gold), 0, {});
  }
  const Color tc = c.seen ? s.text_seen : c.important ? s.gold_text : s.text;
  dl.text_shadowed(tl, ts, snap(tx), ty, r.right() - s.pad_x * k - tx, Align::Left, A(tc), A(rgba(0, 0, 0, 0.55f)), 0,
                   std::max(1.0f, std::round(1 * k)));
}

namespace {
// The subtitle block: the speaker in gold small caps above the line, centred in `area` (x, w),
// its bottom at `bottom`. Returns where it went.
Rect draw_subtitle(DrawList& dl, const Metrics& m, const Subtitle& sub, float x, float w, float bottom,
                   float text_pt = 17, int max_lines = 4) {
  const Style& s = style();
  const float k = m.px_per_pt;
  TextStyle body{Face::Body, text_pt * k, 0, 1.24f};
  const float who_pt = text_pt * 0.74f;
  TextStyle who{Face::Bold, who_pt * k, 0.12f * who_pt * k, 1.3f};
  const float inner = std::max(20.0f, w - 24 * k);
  TextLayout tl = layout_text(sub.text, body, inner, max_lines);
  TextLayout sl = layout_text(sub.speaker, who, inner, 1);
  const float gap = sl.lines.empty() ? 0 : 2 * k;
  const float h = sl.height + gap + tl.height;
  const float top = snap(bottom - h);
  const float bw = std::max(tl.width, sl.width);
  // A soft dark band behind the words, wider than them, fading out at its ends.
  const float pad_x = 36 * k, pad_y = 10 * k;
  Rect band{x + (w - bw) * 0.5f - pad_x, top - pad_y, bw + 2 * pad_x, h + 2 * pad_y};
  dl.band(band, rgba(6, 7, 9, 0.58f), pad_x * 1.2f, pad_x * 1.2f, pad_y * 1.2f);
  const float sh = std::max(1.0f, std::round(1 * k));
  if (!sl.lines.empty())
    dl.text_shadowed(sl, who, x, top, w, Align::Center, s.gold, rgba(0, 0, 0, 0.6f), 0, sh);
  dl.text_shadowed(tl, body, x, top + sl.height + gap, w, Align::Center, s.text, rgba(0, 0, 0, 0.7f), 0, sh);
  return snap(band);
}
}  // namespace

Rect draw_title(DrawList& dl, const Metrics& m, const std::u32string& text, float alpha) {
  if (text.empty() || !(alpha > 0.01f)) return {};
  const float k = m.px_per_pt;
  const Rect S = m.safe;
  // Portrait: below the Close / Skip row (overlay offset 56 pt, 48 pt tall) and the phone's menu
  // button; landscape: below the menu button only.
  const float top = S.y + (m.portrait ? 116 : 64) * k;
  const float margin = 20 * k;
  const float w = std::max(40.0f, S.w - 2 * margin);
  const float pt = m.portrait ? 30 : 34;
  TextStyle ts{Face::Bold, pt * k, 0.01f * pt * k, 1.1f};
  const TextLayout tl = layout_text(text, ts, w, 3);
  if (tl.lines.empty()) return {};
  const float x = S.x + margin;
  // A soft dark haze behind the words (the game's title has a blurred shadow), then the text with
  // a soft offset shadow.
  const float pad_x = 28 * k, pad_y = 12 * k;
  Rect band{x + (w - tl.width) * 0.5f - pad_x, top - pad_y, tl.width + 2 * pad_x, tl.height + 2 * pad_y};
  dl.band(band, rgba(0, 0, 0, 0.30f * alpha), pad_x, pad_x, pad_y);
  const float sh = std::max(1.0f, std::round(2 * k));
  dl.text_shadowed(tl, ts, x, snap(top), w, Align::Center, rgba(248, 246, 240, alpha), rgba(0, 0, 0, 0.55f * alpha), 0, sh);
  return snap(band);
}

Placed draw_dialogue(DrawList& dl, const Metrics& m, const std::vector<Card>& cards, const Subtitle* sub) {
  const Style& s = style();
  const float k = m.px_per_pt;
  const Rect S = m.safe;
  Placed out;
  out.radius_px = s.radius * k;
  const size_t n = cards.size();
  std::vector<TextStyle> ts(n);
  std::vector<TextLayout> tl(n);
  std::vector<float> h(n);
  float col_w, total = 0;
  bool many = n > 4;
  const float top_limit = S.y + kTopReserve * k;
  auto measure = [&](float w) {
    total = 0;
    for (size_t i = 0; i < n; ++i) {
      h[i] = measure_card(m, w, cards[i], many, &ts[i], &tl[i]);
      total += h[i] + (i ? s.gap * k : 0);
    }
  };
  if (!m.portrait) {
    col_w = snap(std::clamp(0.40f * S.w, 240 * k, 460 * k));
    col_w = std::min(col_w, S.w - 2 * kEdge * k);
    const float col_x = m.left_hand ? S.x + kEdge * k : S.right() - kEdge * k - col_w;
    const float bottom = S.bottom() - kBottom * k;
    measure(col_w);
    if (!many && total > bottom - top_limit) {
      many = true;
      measure(col_w);
    }
    // The column sits at the bottom (the thumb), first choice on top; if it is taller than the
    // room below the phone's top widgets, it starts higher rather than shrinking past 48 pt.
    float y = std::max(S.y + 8 * k, bottom - total);
    out.cards.resize(n);
    for (size_t i = 0; i < n; ++i) {
      out.cards[i] = snap(Rect{col_x, y, col_w, h[i]});
      y += h[i] + s.gap * k;
    }
    for (size_t i = 0; i < n; ++i) draw_card(dl, m, out.cards[i], cards[i], ts[i], tl[i]);
    if (sub && !sub->text.empty()) {
      // Beside the column's band (reserved even without choices, so lines don't jump), on the
      // side away from the thumb.
      const float band_w = snap(std::clamp(0.40f * S.w, 240 * k, 460 * k)) + kEdge * k + 20 * k;
      float x0 = S.x + 16 * k, x1 = S.right() - 16 * k;
      if (m.left_hand) x0 = S.x + band_w;
      else x1 = S.right() - band_w;
      const float w = std::min(x1 - x0, 600 * k);
      out.subtitle = draw_subtitle(dl, m, *sub, x0 + (x1 - x0 - w) * 0.5f, w, S.bottom() - 16 * k);
    }
  } else if (m.frame_w > m.frame_h) {
    // A portrait phone showing a landscape frame: the phone letterboxes it ("rotation": "fit"),
    // or the frame is the 16:9 dialogue box ([touch] dialog_portrait). The frame is a band about
    // 220 pt tall, so the cards go two to a row along its bottom (first choice bottom left) with
    // the subtitle above them, smaller.
    const float gap = 6 * k, x0 = S.x + 8 * k, w_all = S.w - 16 * k;
    const size_t cols = n > 1 ? 2 : 1;
    const float cw = snap((w_all - gap * float(cols - 1)) / float(cols));
    const size_t rows = (n + cols - 1) / cols;
    std::vector<float> row_h(rows, 0);
    // A choice alone in its row (an odd count) takes the whole width.
    auto width_of = [&](size_t i) { return (cols > 1 && i == n - 1 && n % cols) ? w_all : cw; };
    for (size_t i = 0; i < n; ++i) {
      h[i] = measure_card(m, width_of(i), cards[i], s.text_pt_many, s.row_min_many, 3, &ts[i], &tl[i]);
      row_h[i / cols] = std::max(row_h[i / cols], h[i]);
    }
    float y = S.bottom() - 8 * k;
    out.cards.resize(n);
    for (size_t r = 0; r < rows; ++r) {
      y -= row_h[r];
      for (size_t c = 0; c < cols && r * cols + c < n; ++c) {
        const size_t i = r * cols + c;
        out.cards[i] = snap(Rect{x0 + float(c) * (cw + gap), y, width_of(i), row_h[r]});
      }
      y -= gap;
    }
    for (size_t i = 0; i < n; ++i) draw_card(dl, m, out.cards[i], cards[i], ts[i], tl[i]);
    if (sub && !sub->text.empty()) {
      const float sub_bottom = n ? y - 4 * k : S.bottom() - 10 * k;
      out.subtitle = draw_subtitle(dl, m, *sub, x0, w_all, sub_bottom, 15, n ? 2 : 3);
    }
  } else {
    col_w = snap(S.w - 2 * kGutter * k);
    const float col_x = S.x + kGutter * k;
    const float bottom = S.bottom() - 16 * k;
    measure(col_w);
    if (!many && total > (bottom - top_limit) * 0.75f) {
      many = true;
      measure(col_w);
    }
    // Bottom-up: the first choice nearest the thumb.
    float y = bottom;
    out.cards.resize(n);
    for (size_t i = 0; i < n; ++i) {
      y -= h[i];
      out.cards[i] = snap(Rect{col_x, y, col_w, h[i]});
      y -= s.gap * k;
    }
    for (size_t i = 0; i < n; ++i) draw_card(dl, m, out.cards[i], cards[i], ts[i], tl[i]);
    if (sub && !sub->text.empty()) {
      const float sub_bottom = n ? out.cards[n - 1].y - 14 * k : bottom;
      out.subtitle = draw_subtitle(dl, m, *sub, col_x, col_w, sub_bottom);
    }
  }
  return out;
}

}  // namespace aco::ui

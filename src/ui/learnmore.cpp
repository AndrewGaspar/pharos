#include "ui/learnmore.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace aco::ui {
namespace {

// The page's palette, on top of the cards' (ui/cards.h): an opaque dark page, warm text, gold.
constexpr Color kPageTop = rgba(17, 18, 21), kPageBottom = rgba(9, 10, 12);
constexpr Color kKicker = rgba(201, 165, 92, 0.95f);
constexpr Color kTitle = rgba(226, 200, 150);
constexpr Color kBody = rgba(236, 232, 224);
constexpr Color kMuted = rgba(158, 153, 144);
constexpr Color kGold = rgba(214, 178, 104);

// Sizes, points.
constexpr float kBodyPt = 17, kBodyLine = 1.45f, kParaGap = 0.72f;  // gap in body sizes
constexpr float kBarH = 62, kRailW = 72, kCellH = 60;

float snap(float v) { return std::round(v); }
Rect snap(Rect r) {
  const float x0 = std::round(r.x), y0 = std::round(r.y);
  return {x0, y0, std::round(r.right()) - x0, std::round(r.bottom()) - y0};
}

// ---- the text column: kicker, title, rule, paragraphs, the photo's credit ----
struct Column {
  TextStyle kicker, title, body, credit_head, credit;
  TextLayout kl, tl, chl, cl;
  std::vector<TextLayout> paras;
  float para_gap = 0;
  float h = 0;  // the column's height, pixels
  // Offsets from the column's top, pixels.
  float y_title = 0, y_rule = 0, y_body = 0, y_credit = 0;
};

std::vector<std::u32string> paragraphs(const std::u32string& body) {
  std::vector<std::u32string> out;
  std::u32string cur;
  for (char32_t c : body) {
    if (c == '\n') {
      if (!cur.empty()) out.push_back(cur), cur.clear();
    } else {
      cur.push_back(c);
    }
  }
  if (!cur.empty()) out.push_back(cur);
  return out;
}

// Laying out a long text every frame is the reader's main cost: keep the last column per width.
struct ColumnCache {
  std::u32string kicker, title, body, credit;
  float w = -1, k = 0, title_pt = 0;
  bool credit_at_end = false;
  Column col;
} g_cache[2];  // portrait, landscape

const Column& column(const LearnMorePage& p, float w, float k, float title_pt, bool credit_at_end, int slot) {
  ColumnCache& c = g_cache[slot];
  if (c.w == w && c.k == k && c.title_pt == title_pt && c.credit_at_end == credit_at_end && c.kicker == p.kicker &&
      c.title == p.title && c.body == p.body && c.credit == p.credit)
    return c.col;
  Column col;
  col.kicker = {Face::Bold, 12.5f * k, 0.16f * 12.5f * k, 1.2f};
  col.title = {Face::Bold, title_pt * k, 0, 1.12f};
  col.body = {Face::Body, kBodyPt * k, 0, kBodyLine};
  col.credit_head = col.kicker;
  col.credit = {Face::Body, 13.5f * k, 0, 1.38f};
  col.kl = layout_text(p.kicker, col.kicker, w, 1);
  col.tl = layout_text(p.title, col.title, w, 3);
  col.para_gap = snap(kParaGap * kBodyPt * k);
  float y = col.kl.lines.empty() ? 0 : col.kl.height + 6 * k;
  col.y_title = y;
  y += col.tl.height + 10 * k;
  col.y_rule = y;  // the gold rule, or the transcript's tag: 22 pt
  y += 22 * k + 14 * k;
  col.y_body = y;
  for (const auto& para : paragraphs(p.body)) {
    col.paras.push_back(layout_text(para, col.body, w));
    y += col.paras.back().height + col.para_gap;
  }
  if (!col.paras.empty()) y -= col.para_gap;
  col.y_credit = y;
  if (credit_at_end && !p.credit.empty()) {
    y += 30 * k;
    col.chl = layout_text(p.l_photo_head, col.credit_head, w, 1);
    col.cl = layout_text(p.credit, col.credit, w);
    col.y_credit = y;
    y += col.chl.height + 6 * k + col.cl.height;
  }
  col.h = y;
  c.kicker = p.kicker, c.title = p.title, c.body = p.body, c.credit = p.credit;
  c.w = w, c.k = k, c.title_pt = title_pt, c.credit_at_end = credit_at_end;
  c.col = std::move(col);
  return c.col;
}

void draw_column(DrawList& dl, const Column& c, float x, float y, float w, float k, const LearnMorePage& p) {
  const float sh = std::max(1.0f, std::round(k * 0.75f));
  dl.text(c.kl, c.kicker, x, y, w, Align::Left, kKicker);
  dl.text_shadowed(c.tl, c.title, x, y + c.y_title, w, Align::Left, kTitle, rgba(0, 0, 0, 0.5f), 0, sh);
  if (p.transcript) {
    // The transcript's tag where the rule is: what is being read.
    TextStyle ts{Face::Bold, 11 * k, 0.12f * 11 * k, 1.2f};
    const TextLayout tl = layout_text(p.l_transcript_tag, ts, w, 1);
    const Rect tag{x, y + c.y_rule, tl.width + 18 * k, 22 * k};
    dl.panel(tag, 11 * k, with_alpha(kGold, 0.18f), with_alpha(kGold, 0.12f), std::max(1.0f, 1 * k),
             with_alpha(kGold, 0.6f));
    dl.text(tl, ts, tag.x, tag.y + (tag.h - tl.height) / 2, tag.w, Align::Center, kGold);
  } else {
    dl.panel({x, y + c.y_rule + 10 * k, 36 * k, 2 * k}, 1 * k, with_alpha(kGold, 0.9f), with_alpha(kGold, 0.9f));
  }
  float py = y + c.y_body;
  for (const auto& para : c.paras) {
    dl.text(para, c.body, x, py, w, Align::Left, kBody);
    py += para.height + c.para_gap;
  }
  if (!c.cl.lines.empty()) {
    dl.panel({x, y + c.y_credit - 14 * k, w, std::max(1.0f, 1 * k)}, 0, rgba(255, 255, 255, 0.08f),
             rgba(255, 255, 255, 0.08f));
    dl.text(c.chl, c.credit_head, x, y + c.y_credit, w, Align::Left, with_alpha(kMuted, 0.9f));
    dl.text(c.cl, c.credit, x, y + c.y_credit + c.chl.height + 6 * k, w, Align::Left, kMuted);
  }
}

// ---- icons, centred at (cx, cy), about `s` pixels across ----
void icon_transcript(DrawList& dl, float cx, float cy, float s, Color c) {
  const float t = s * 0.07f, x0 = cx - s * 0.42f;
  const float ws[4] = {0.84f, 0.84f, 0.84f, 0.5f};
  for (int i = 0; i < 4; ++i) {
    const float y = cy - s * 0.33f + i * s * 0.22f;
    dl.segment(x0, y, x0 + ws[i] * s, y, t, c);
  }
}
void icon_play(DrawList& dl, float cx, float cy, float s, Color c) {
  dl.triangle(cx - s * 0.28f, cy - s * 0.38f, cx - s * 0.28f, cy + s * 0.38f, cx + s * 0.4f, cy, c);
}
void icon_stop(DrawList& dl, float cx, float cy, float s, Color c) {
  dl.panel({cx - s * 0.3f, cy - s * 0.3f, s * 0.6f, s * 0.6f}, s * 0.08f, c, c);
}
void icon_photo(DrawList& dl, float cx, float cy, float s, Color c) {
  const float w = s * 0.92f, h = s * 0.72f;
  const Rect r{cx - w / 2, cy - h / 2, w, h};
  dl.panel(r, s * 0.12f, {}, {}, std::max(1.5f, s * 0.075f), c);
  dl.triangle(r.x + w * 0.14f, r.bottom() - h * 0.2f, r.x + w * 0.42f, r.y + h * 0.38f, r.x + w * 0.66f,
              r.bottom() - h * 0.2f, c);
  dl.triangle(r.x + w * 0.5f, r.bottom() - h * 0.2f, r.x + w * 0.68f, r.y + h * 0.52f, r.x + w * 0.86f,
              r.bottom() - h * 0.2f, c);
  dl.panel({r.x + w * 0.66f, r.y + h * 0.2f, s * 0.15f, s * 0.15f}, s * 0.075f, c, c);
}
void icon_close(DrawList& dl, float cx, float cy, float s, Color c) {
  const float d = s * 0.3f, t = s * 0.075f;
  dl.segment(cx - d, cy - d, cx + d, cy + d, t, c);
  dl.segment(cx - d, cy + d, cx + d, cy - d, t, c);
}
void icon_expand(DrawList& dl, float cx, float cy, float s, Color c) {
  const float d = s * 0.32f, a = s * 0.2f, t = s * 0.07f;
  dl.segment(cx - d, cy + d, cx + d, cy - d, t, c);
  dl.segment(cx + d, cy - d, cx + d - a, cy - d, t, c);
  dl.segment(cx + d, cy - d, cx + d, cy - d + a, t, c);
  dl.segment(cx - d, cy + d, cx - d + a, cy + d, t, c);
  dl.segment(cx - d, cy + d, cx - d, cy + d - a, t, c);
}

struct Control {
  LmItem what;
  const std::u32string* label;
  bool active;
};

// One control: icon over a small capital label, gold while its state is on.
void draw_control(DrawList& dl, const Metrics& m, Rect cell, const Control& c, const LearnMorePage& p, bool pressed) {
  const float k = m.px_per_pt;
  if (c.active)
    dl.panel({cell.x + 4 * k, cell.y + 4 * k, cell.w - 8 * k, cell.h - 8 * k}, 12 * k, with_alpha(kGold, 0.16f),
             with_alpha(kGold, 0.10f), std::max(1.0f, 1 * k), with_alpha(kGold, 0.35f));
  if (pressed)
    dl.panel({cell.x + 4 * k, cell.y + 4 * k, cell.w - 8 * k, cell.h - 8 * k}, 12 * k, rgba(255, 255, 255, 0.14f),
             rgba(255, 255, 255, 0.10f));
  const Color col = c.active ? kGold : rgba(240, 236, 228);
  const float s = 22 * k, cx = cell.x + cell.w / 2, cy = cell.y + cell.h * 0.38f;
  switch (c.what) {
    case LmItem::Transcript: icon_transcript(dl, cx, cy, s, col); break;
    case LmItem::Audio: (p.audio ? icon_stop : icon_play)(dl, cx, cy, s, col); break;
    case LmItem::Photo: icon_photo(dl, cx, cy, s, col); break;
    case LmItem::Close: icon_close(dl, cx, cy, s * 1.05f, col); break;
    default: break;
  }
  std::u32string up;
  for (char32_t ch : *c.label) up.push_back(ch >= 'a' && ch <= 'z' ? ch - 32 : ch);
  // The label shrinks to fit its cell (down to 9 pt) before it would be cut.
  float pt = 11.5f;
  TextStyle ls{Face::Bold, pt * k, 0.06f * pt * k, 1.1f};
  while (pt > 9 && text_width(up, 0, up.size(), ls) > cell.w - 8 * k) {
    pt -= 0.5f;
    ls = {Face::Bold, pt * k, 0.04f * pt * k, 1.1f};
  }
  const TextLayout tl = layout_text(up, ls, cell.w - 4 * k, 1);
  dl.text(tl, ls, cell.x + 2 * k, cell.y + cell.h * 0.68f - tl.pitch * 0.5f, cell.w - 4 * k, Align::Center,
          with_alpha(col, c.active ? 1.0f : 0.82f));
}

std::vector<Control> controls(const LearnMorePage& p) {
  return {{LmItem::Transcript, &p.l_transcript, p.transcript},
          {LmItem::Audio, p.audio ? &p.l_stop : &p.l_listen, p.audio},
          {LmItem::Photo, &p.l_photo, false},
          {LmItem::Close, &p.l_close, false}};
}

void glass(DrawList& dl, float k, Rect r, float radius) {
  const Style& s = style();
  dl.shadow({r.x, r.y + 3 * k, r.w, r.h}, radius + 2 * k, 18 * k, rgba(0, 0, 0, 0.55f));
  dl.panel(r, radius, rgba(30, 32, 37, 0.94f), rgba(18, 19, 23, 0.96f), std::max(1.0f, 1 * k), s.edge);
  dl.panel({r.x, r.y, r.w, r.h * 0.5f}, radius, rgba(255, 255, 255, 0.06f), rgba(255, 255, 255, 0.0f));
}

void scrollbar(DrawList& dl, float k, float x, float top, float bottom, float scroll_pt, float max_pt, float view_pt,
               float alpha) {
  if (max_pt <= 0 || alpha <= 0.01f) return;
  const float track = bottom - top;
  const float len = std::max(36 * k, track * view_pt / (view_pt + max_pt));
  const float t = std::clamp(scroll_pt / max_pt, 0.0f, 1.0f);
  dl.panel({x - 1.5f * k, top + (track - len) * t, 3 * k, len}, 1.5f * k, rgba(255, 255, 255, 0.45f * alpha),
           rgba(255, 255, 255, 0.45f * alpha));
}

// The photo's texture coordinates to fill `r` (cropped, centred on pan across its width).
void cover_uv(float aspect, Rect r, float pan, float* u) {
  const float ra = r.w / std::max(r.h, 1.0f);
  u[1] = 0, u[3] = 1, u[0] = 0, u[2] = 1;
  if (ra < aspect) {
    const float cw = ra / aspect;
    const float c = std::clamp(pan, cw / 2, 1 - cw / 2);
    u[0] = c - cw / 2, u[2] = c + cw / 2;
  } else {
    const float ch = aspect / ra;
    u[1] = 0.5f - ch / 2, u[3] = 0.5f + ch / 2;
  }
}

// The photo's part u0 v0 u1 v1 (the picture's own coordinates, upright) into r, sampled as stored.
void photo_image(DrawList& dl, const LearnMorePage& p, Rect r, float u0, float v0, float u1, float v1,
                 float fade_l = 0, float fade_r = 0, float fade_t = 0, float fade_b = 0) {
  if (p.photo_flip_u) u0 = 1 - u0, u1 = 1 - u1;
  if (p.photo_flip_v) v0 = 1 - v0, v1 = 1 - v1;
  dl.image(r, u0, v0, u1, v1, 0, rgba(255, 255, 255), fade_l, fade_r, fade_t, fade_b);
}

LearnMorePlaced draw_viewer(DrawList& dl, const Metrics& m, const LearnMorePage& p, const LearnMoreView& v) {
  const float k = m.px_per_pt, W = m.frame_w, H = m.frame_h;
  const Rect S = m.safe;
  LearnMorePlaced out;
  out.landscape = !m.portrait;
  out.radius_px = 28 * k;
  // Pulled down at its fit, the photo follows the finger and the black thins (a pull far enough closes).
  const float pull = v.pull * k;
  dl.panel({0, 0, W, H}, 0, rgba(0, 0, 0, 1 - std::clamp(std::fabs(pull) / H * 1.6f, 0.0f, 0.6f)),
           rgba(0, 0, 0, 1 - std::clamp(std::fabs(pull) / H * 1.6f, 0.0f, 0.6f)));
  float cx = v.cx, cy = v.cy;
  Rect r = learn_more_viewer_rect(m, p.photo_aspect, v.zoom, &cx, &cy);
  r.y += pull;
  out.photo = r;
  if (p.photo) photo_image(dl, p, r, 0, 0, 1, 1);
  const float a = std::clamp(v.chrome, 0.0f, 1.0f) * (1 - std::clamp(std::fabs(pull) / (120 * k), 0.0f, 1.0f));
  if (a > 0.01f) {
    // The caption on a dark gradient at the bottom, beside Close at the thumb.
    const float btn = 56 * k, edge = 16 * k;
    const bool left = m.left_hand;
    const Rect close{left ? S.x + edge : S.right() - edge - btn, S.bottom() - edge - btn, btn, btn};
    TextStyle cs{Face::Body, 13.5f * k, 0, 1.36f};
    const float tx = left ? close.right() + 14 * k : S.x + 20 * k;
    const float tw = (left ? S.right() - 20 * k : close.x - 14 * k) - tx;
    const TextLayout tl = layout_text(p.credit, cs, tw, 6);
    const float ty = snap(close.bottom() - std::max(tl.height, btn) + std::max(0.0f, btn - tl.height) * 0.5f);
    const float band_top = std::min(ty, close.y) - 36 * k;
    dl.panel({0, band_top, W, H - band_top}, 0, rgba(0, 0, 0, 0), rgba(0, 0, 0, 0.78f * a));
    dl.text(tl, cs, tx, ty, tw, Align::Left, with_alpha(kBody, 0.92f * a));
    dl.shadow({close.x, close.y + 2 * k, close.w, close.h}, btn / 2, 14 * k, rgba(0, 0, 0, 0.5f * a));
    dl.panel(close, btn / 2, rgba(38, 40, 46, 0.92f * a), rgba(24, 25, 29, 0.94f * a), std::max(1.0f, 1 * k),
             with_alpha(style().edge, style().edge.a * a));
    if (v.pressed == int(LmItem::ViewerClose))
      dl.panel(close, btn / 2, rgba(255, 255, 255, 0.15f * a), rgba(255, 255, 255, 0.1f * a));
    icon_close(dl, close.x + btn / 2, close.y + btn / 2, 24 * k, rgba(244, 240, 232, a));
    out.items.push_back({close, LmItem::ViewerClose});
    // The zoom, while zoomed in.
    if (v.zoom > 1.05f) {
      char b[16];
      snprintf(b, sizeof(b), "%.1f×", v.zoom);
      TextStyle zs{Face::Bold, 12.5f * k, 0, 1.2f};
      const TextLayout zl = layout_text(utf32(b), zs, 100 * k, 1);
      const Rect pill{W / 2 - zl.width / 2 - 10 * k, S.y + 10 * k, zl.width + 20 * k, 26 * k};
      dl.panel(pill, 13 * k, rgba(20, 21, 24, 0.8f * a), rgba(20, 21, 24, 0.8f * a));
      dl.text(zl, zs, pill.x, pill.y + (pill.h - zl.height) / 2, pill.w, Align::Center, with_alpha(kBody, a));
    }
  }
  return out;
}

}  // namespace

Rect learn_more_viewer_rect(const Metrics& m, float aspect, float zoom, float* cx, float* cy) {
  const float W = m.frame_w, H = m.frame_h;
  float fw = W, fh = W / aspect;
  if (fh > H) fh = H, fw = H * aspect;
  const float w = fw * zoom, h = fh * zoom;
  // The point (cx, cy) of the photo at the screen's centre; held so the photo covers the screen
  // along an axis where it is larger, and centred along one where it is smaller.
  float x = W / 2 - *cx * w, y = H / 2 - *cy * h;
  if (w <= W) x = (W - w) / 2;
  else x = std::clamp(x, W - w, 0.0f);
  if (h <= H) y = (H - h) / 2;
  else y = std::clamp(y, H - h, 0.0f);
  *cx = (W / 2 - x) / w, *cy = (H / 2 - y) / h;
  return {x, y, w, h};
}

LearnMorePlaced draw_learn_more(DrawList& dl, const Metrics& m, const LearnMorePage& p, const LearnMoreView& v) {
  if (v.viewer) return draw_viewer(dl, m, p, v);
  const float k = m.px_per_pt, W = m.frame_w, H = m.frame_h;
  const Rect S = m.safe;
  LearnMorePlaced out;
  out.radius_px = 12 * k;
  // The page is opaque: the game's Learn More stays behind it, unseen.
  dl.panel({0, 0, W, H}, 0, kPageTop, kPageBottom);
  const std::vector<Control> ctl = controls(p);
  if (m.portrait) {
    const float gutter = 20 * k;
    const float cw = snap(S.w - 2 * gutter);
    const float ph = snap(W / p.photo_aspect);
    const float s = v.scroll * k;
    // The bar at the bottom, above the home indicator.
    const Rect bar = snap(Rect{S.x + 10 * k, S.bottom() - kBarH * k - 4 * k, S.w - 20 * k, kBarH * k});
    // The photo: half speed as the page scrolls up, stretched when it is pulled down.
    Rect photo{0, -s * 0.5f, W, ph};
    if (s < 0) photo = {s * p.photo_aspect * 0.5f, 0, W - s * p.photo_aspect, ph - s};
    cover_uv(p.photo_aspect, photo, 0.5f, out.photo_uv);
    out.photo = photo;
    if (p.photo) {
      const float* u = out.photo_uv;
      photo_image(dl, p, photo, u[0], u[1], u[2], u[3], 0, 0, 0, 28 * k);
    }
    // Keeps the phone's status bar and menu button readable over a bright photo.
    dl.panel({0, 0, W, S.y + 36 * k}, 0, rgba(0, 0, 0, 0.5f), rgba(0, 0, 0, 0));
    // The caption below the photo, then the column. Both scroll at full speed, over the photo.
    const float top = ph - s;
    dl.panel({0, top, W, H - top}, 0, kPageTop, kPageBottom);
    TextStyle cs{Face::Body, 12.5f * k, 0, 1.3f};
    const TextLayout cap = layout_text(p.credit, cs, cw, 2);
    const float cap_y = top + 10 * k;
    dl.text(cap, cs, S.x + gutter, cap_y, cw, Align::Left, kMuted);
    // The expand hint on the photo's corner (the whole photo is the item).
    if (p.photo && photo.bottom() > S.y + 40 * k) {
      const float d = 34 * k;
      const Rect hint{W - 12 * k - d, top - 12 * k - d, d, d};
      dl.panel(hint, d / 2, rgba(16, 17, 20, 0.62f), rgba(16, 17, 20, 0.62f), std::max(1.0f, 1 * k),
               rgba(255, 255, 255, 0.18f));
      icon_expand(dl, hint.x + d / 2, hint.y + d / 2, 18 * k, rgba(244, 240, 232));
    }
    // The whole credit again at the end, when the caption had to be cut.
    const Column& col = column(p, cw, k, 30, cap.truncated, 0);
    const float col_y = cap_y + (cap.lines.empty() ? 0 : cap.height) + 18 * k;
    draw_column(dl, col, S.x + gutter, col_y, cw, k, p);
    // How far it scrolls: the column's end clears the bar by 28 pt.
    const float content_end = col_y + s + col.h + 28 * k;  // at scroll 0
    out.scroll_max = std::max(0.0f, (content_end - bar.y) / k);
    out.text_view = {0, S.y, W, bar.y - S.y};
    // Under the bar: the page fades out, then is opaque to the bottom.
    dl.panel({0, bar.y - 44 * k, W, 44 * k + 8 * k}, 0, with_alpha(kPageBottom, 0), kPageBottom);
    dl.panel({0, bar.y + 8 * k, W, H - bar.y}, 0, kPageBottom, kPageBottom);
    // The sticky title bar, once the photo has scrolled away.
    const float bar_h = S.y + 44 * k;
    const float t = std::clamp((s - (ph - bar_h)) / (24 * k), 0.0f, 1.0f);
    if (t > 0.01f) {
      dl.panel({0, 0, W, bar_h}, 0, rgba(17, 18, 21, t), rgba(15, 16, 19, t));
      dl.panel({0, bar_h - std::max(1.0f, 1 * k), W, std::max(1.0f, 1 * k)}, 0, with_alpha(kGold, 0.3f * t),
               with_alpha(kGold, 0.3f * t));
      TextStyle ts{Face::Bold, 17 * k, 0, 1.2f};
      const float tw = W - 2 * 64 * k;
      const TextLayout tl = layout_text(p.title, ts, tw, 1);
      dl.text(tl, ts, (W - tw) / 2, S.y + (44 * k - tl.height) / 2, tw, Align::Center, with_alpha(kTitle, t));
    } else {
      out.items.push_back({snap(Rect{0, std::max(photo.y, S.y), W, std::max(0.0f, top - std::max(photo.y, S.y))}),
                           LmItem::PhotoTap});
      if (out.items.back().r.h < 44 * k) out.items.pop_back();
    }
    scrollbar(dl, k, W - 4 * k, S.y + (t > 0 ? 44 * k : 0) + 6 * k, bar.y - 6 * k, v.scroll, out.scroll_max,
              (bar.y - S.y) / k, v.scrollbar);
    // The controls, Close nearest the thumb.
    glass(dl, k, bar, 18 * k);
    const float cell_w = bar.w / 4;
    for (size_t i = 0; i < ctl.size(); ++i) {
      const size_t slot = m.left_hand ? ctl.size() - 1 - i : i;
      const Rect cell = snap(Rect{bar.x + cell_w * float(slot), bar.y, cell_w, bar.h});
      draw_control(dl, m, cell, ctl[i], p, v.pressed == int(ctl[i].what));
      out.items.push_back({cell, ctl[i].what});
    }
    return out;
  }
  // Landscape: the photo pane on the side away from the thumb, the text, the rail at the thumb.
  out.landscape = true;
  const bool left = m.left_hand;
  const float pw = snap(W * 0.42f);
  const Rect pane = left ? Rect{W - pw, 0, pw, H} : Rect{0, 0, pw, H};
  const Rect rail = snap(Rect{left ? S.x + 10 * k : S.right() - 10 * k - kRailW * k, 0, kRailW * k, kCellH * 4 * k});
  const Rect rail_at{rail.x, S.bottom() - 8 * k - rail.h, rail.w, rail.h};
  out.photo = pane;
  cover_uv(p.photo_aspect, pane, v.photo_pan, out.photo_uv);
  if (p.photo) {
    const float* u = out.photo_uv;
    photo_image(dl, p, pane, u[0], u[1], u[2], u[3], left ? 36 * k : 0, left ? 0 : 36 * k);
  }
  // The caption over the photo's foot, and the expand hint at its top.
  TextStyle cs{Face::Body, 12 * k, 0, 1.3f};
  const float in = 16 * k;
  const float px0 = left ? pane.x + 36 * k : std::max(pane.x, S.x) + in;
  const float pcw = (left ? std::min(pane.right(), S.right()) - in : pane.right() - 36 * k) - px0;
  const TextLayout cap = layout_text(p.credit, cs, pcw, 2);
  const float cap_y = S.bottom() - 12 * k - cap.height;
  dl.panel({pane.x, cap_y - 40 * k, pane.w, H - cap_y + 40 * k}, 0, rgba(0, 0, 0, 0), rgba(0, 0, 0, 0.72f));
  dl.text(cap, cs, px0, cap_y, pcw, Align::Left, rgba(214, 209, 200));
  if (p.photo) {
    const float d = 34 * k;
    const Rect hint{left ? std::min(pane.right(), S.right()) - in - d : std::max(pane.x, S.x) + in, S.y + 12 * k, d, d};
    dl.panel(hint, d / 2, rgba(16, 17, 20, 0.62f), rgba(16, 17, 20, 0.62f), std::max(1.0f, 1 * k),
             rgba(255, 255, 255, 0.18f));
    icon_expand(dl, hint.x + d / 2, hint.y + d / 2, 18 * k, rgba(244, 240, 232));
    out.items.push_back({snap(Rect{pane.x, S.y, pane.w, cap_y - 40 * k - S.y}), LmItem::PhotoTap});
  }
  // The text between the pane and the rail.
  const float tx0 = left ? rail.right() + 22 * k : pane.right() + 6 * k;
  const float tx1 = left ? pane.x - 6 * k : rail.x - 22 * k;
  const float cw = snap(std::min(tx1 - tx0, 520 * k));
  const float tx = snap(tx0 + (tx1 - tx0 - cw) / 2);
  const float view_top = S.y + 6 * k, view_bottom = H;
  const Column& col = column(p, cw, k, 26, cap.truncated, 1);
  const float s = v.scroll * k;
  const float col_y = S.y + 22 * k - s;
  dl.set_clip({tx0 - 8 * k, view_top, tx1 - tx0 + 16 * k, view_bottom - view_top});
  draw_column(dl, col, tx, col_y, cw, k, p);
  dl.clear_clip();
  out.text_view = {tx0, view_top, tx1 - tx0, view_bottom - view_top};
  const float end = S.y + 22 * k + col.h + 24 * k;  // at scroll 0
  out.scroll_max = std::max(0.0f, (end - (S.bottom() - 8 * k)) / k);
  // Soft edges where the text scrolls under the top and bottom.
  dl.panel({tx0 - 8 * k, 0, tx1 - tx0 + 16 * k, view_top + 18 * k}, 0, kPageTop, with_alpha(kPageTop, 0));
  dl.panel({tx0 - 8 * k, H - 30 * k, tx1 - tx0 + 16 * k, 30 * k}, 0, with_alpha(kPageBottom, 0), kPageBottom);
  scrollbar(dl, k, left ? tx1 + 6 * k : tx1 + 10 * k, view_top + 10 * k, S.bottom() - 10 * k, v.scroll,
            out.scroll_max, (S.bottom() - view_top) / k, v.scrollbar);
  // The rail: Close at the bottom, nearest the thumb.
  glass(dl, k, rail_at, 18 * k);
  for (size_t i = 0; i < ctl.size(); ++i) {
    const size_t from_bottom = ctl.size() - 1 - i;  // Transcript on top ... Close at the bottom
    const Rect cell = snap(Rect{rail_at.x, rail_at.y + kCellH * k * float(ctl.size() - 1 - from_bottom), rail_at.w,
                                kCellH * k});
    draw_control(dl, m, cell, ctl[i], p, v.pressed == int(ctl[i].what));
    out.items.push_back({cell, ctl[i].what});
  }
  return out;
}

}  // namespace aco::ui

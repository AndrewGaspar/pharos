#include "ui/menus.h"

#include <algorithm>
#include <cmath>

namespace aco::ui {
namespace {

// The palette: ui/cards.h's Style, and the Learn More reader's text colours.
constexpr Color kGold = rgba(214, 178, 104), kGoldText = rgba(240, 216, 160), kText = rgba(244, 240, 232),
                kMuted = rgba(158, 153, 144), kEdge = rgba(201, 165, 92, 0.34f);

constexpr float kRow = 56;      // pt: a row, a button, the bar
constexpr float kGap = 8;       // pt between rows
constexpr float kEdgeGap = 12;  // pt between the column and the safe edge
constexpr float kGutter = 16;   // pt: portrait side gutters
constexpr float kRadius = 10;   // pt: a row's corners
constexpr float kPrimaryRadius = 12;

// Drawing in points: everything below converts at the last moment.
struct Pen {
  DrawList& dl;
  float k;
  Rect P(Rect r) const { return {r.x * k, r.y * k, r.w * k, r.h * k}; }
  TextStyle ts(Face f, float pt, float track_em = 0, float lh = 1.2f) const { return {f, pt * k, track_em * pt * k, lh}; }
  TextLayout lay(const std::u32string& s, const TextStyle& st, float w_pt, int lines = 0) const {
    return layout_text(s, st, std::max(1.0f, w_pt * k), lines);
  }
  float h(const TextLayout& t) const { return t.height / k; }
  float w(const std::u32string& s, const TextStyle& st) const { return text_width(s, 0, s.size(), st) / k; }
  // Text at (x, y) points, width w; returns its height in points.
  float text(const std::u32string& s, const TextStyle& st, float x, float y, float w_pt, Align a, Color c,
             int lines = 0) const {
    if (s.empty()) return 0;
    const TextLayout t = lay(s, st, w_pt, lines);
    dl.text_shadowed(t, st, std::round(x * k), std::round(y * k), w_pt * k, a, c, rgba(0, 0, 0, 0.55f), 0,
                     std::max(1.0f, std::round(k)));
    return t.height / k;
  }
  void seg(float x0, float y0, float x1, float y1, float t, Color c) const {
    dl.segment(x0 * k, y0 * k, x1 * k, y1 * k, t * k / 2, c);
  }
};

std::u32string upper(std::u32string s) {
  for (auto& c : s)
    if (c >= U'a' && c <= U'z') c -= 32;
  return s;
}

enum class Glass { Normal, Selected, Gold, Ghost, Primary };

void glass(const Pen& p, Rect r, float rad, Glass g, float alpha = 1) {
  const float k = p.k;
  auto A = [&](Color c) { return with_alpha(c, c.a * alpha); };
  if (g != Glass::Ghost)
    p.dl.shadow(p.P({r.x - 1, r.y + 2, r.w + 2, r.h + 2}), (rad + 2) * k, 14 * k, A(rgba(0, 0, 0, 0.45f)));
  Color top = rgba(22, 24, 28, 0.84f), bot = rgba(10, 11, 14, 0.90f), edge = kEdge;
  float ew = 1;
  // The highlight: lighter, warm glass and a bright edge, so a tap always shows.
  if (g == Glass::Selected)
    top = rgba(78, 74, 66, 0.9f), bot = rgba(48, 45, 40, 0.92f), edge = rgba(255, 248, 232, 0.95f), ew = 1.75f;
  if (g == Glass::Gold) edge = with_alpha(kGold, 0.85f), ew = 1.25f;
  if (g == Glass::Ghost) top = rgba(12, 13, 16, 0.5f), bot = rgba(12, 13, 16, 0.6f), edge = rgba(255, 255, 255, 0.16f);
  if (g == Glass::Primary) {
    // The game's highlighted button: a gold frame, warm glass and a faint gold glow.
    p.dl.shadow(p.P({r.x - 3, r.y - 3, r.w + 6, r.h + 6}), (rad + 3) * k, 10 * k, A(with_alpha(kGold, 0.22f)));
    top = rgba(74, 60, 34, 0.92f), bot = rgba(40, 32, 18, 0.95f), edge = kGold, ew = 1.5f;
  }
  p.dl.panel(p.P(r), rad * k, A(top), A(bot), std::max(1.0f, ew * k), A(edge));
  p.dl.panel(p.P({r.x, r.y, r.w, r.h * 0.55f}), rad * k,
             A(rgba(255, 255, 255, g == Glass::Primary ? 0.10f : g == Glass::Selected ? 0.12f : 0.06f)),
             A(rgba(255, 255, 255, 0)));
  if (g == Glass::Selected)  // the highlight mark: a bar inside the leading edge
    p.dl.panel(p.P({r.x + 4, r.y + r.h * 0.2f, 3.5f, r.h * 0.6f}), 1.75f * k, A(rgba(255, 248, 232)), A(rgba(236, 226, 206)));
}

// ---- icons, centred at (cx, cy) points, about s points across ----
void icon_close(const Pen& p, float cx, float cy, float s, Color c) {
  const float d = s * 0.3f;
  p.seg(cx - d, cy - d, cx + d, cy + d, s * 0.11f, c);
  p.seg(cx - d, cy + d, cx + d, cy - d, s * 0.11f, c);
}
void icon_back(const Pen& p, float cx, float cy, float s, Color c, float t = 0.11f) {
  const float d = s * 0.32f;
  p.seg(cx + d * 0.4f, cy - d, cx - d * 0.6f, cy, s * t, c);
  p.seg(cx - d * 0.6f, cy, cx + d * 0.4f, cy + d, s * t, c);
}
void icon_chevron(const Pen& p, float cx, float cy, float s, Color c, float t = 0.09f) {
  const float d = s * 0.28f;
  p.seg(cx - d * 0.4f, cy - d, cx + d * 0.6f, cy, s * t, c);
  p.seg(cx + d * 0.6f, cy, cx - d * 0.4f, cy + d, s * t, c);
}
void icon_check(const Pen& p, float cx, float cy, float s, Color c) {
  p.seg(cx - s * 0.32f, cy + s * 0.02f, cx - s * 0.08f, cy + s * 0.26f, s * 0.12f, c);
  p.seg(cx - s * 0.08f, cy + s * 0.26f, cx + s * 0.34f, cy - s * 0.24f, s * 0.12f, c);
}
void icon_play(const Pen& p, float cx, float cy, float s, Color c) {
  const float k = p.k;
  p.dl.triangle((cx - s * 0.26f) * k, (cy - s * 0.34f) * k, (cx - s * 0.26f) * k, (cy + s * 0.34f) * k,
                (cx + s * 0.36f) * k, cy * k, c);
}
void icon_gear(const Pen& p, float cx, float cy, float s, Color c, Color hole) {
  for (int i = 0; i < 4; ++i) {
    const float a = float(i) * 3.14159265f / 4;
    p.seg(cx - std::cos(a) * s * 0.42f, cy - std::sin(a) * s * 0.42f, cx + std::cos(a) * s * 0.42f,
          cy + std::sin(a) * s * 0.42f, s * 0.16f, c);
  }
  p.dl.panel(p.P({cx - s * 0.3f, cy - s * 0.3f, s * 0.6f, s * 0.6f}), s * 0.3f * p.k, c, c);
  p.dl.panel(p.P({cx - s * 0.13f, cy - s * 0.13f, s * 0.26f, s * 0.26f}), s * 0.13f * p.k, hole, hole);
}
void icon_power(const Pen& p, float cx, float cy, float s, Color c, Color under) {
  p.dl.panel(p.P({cx - s * 0.36f, cy - s * 0.32f, s * 0.72f, s * 0.72f}), s * 0.36f * p.k, {}, {},
             std::max(1.0f, s * 0.1f * p.k), c);
  p.dl.panel(p.P({cx - s * 0.12f, cy - s * 0.5f, s * 0.24f, s * 0.36f}), 0, under, under);
  p.seg(cx, cy - s * 0.46f, cx, cy - s * 0.06f, s * 0.1f, c);
}
void icon_lock(const Pen& p, float cx, float cy, float s, Color c) {
  p.dl.panel(p.P({cx - s * 0.3f, cy - s * 0.04f, s * 0.6f, s * 0.44f}), s * 0.06f * p.k, c, c);
  p.dl.panel(p.P({cx - s * 0.2f, cy - s * 0.4f, s * 0.4f, s * 0.6f}), s * 0.2f * p.k, {}, {},
             std::max(1.0f, s * 0.08f * p.k), c);
}
// The tour emblem, drawn (the game's shield is a texture): a framed tile with a diamond.
void icon_emblem(const Pen& p, float cx, float cy, float s, bool done) {
  const Color edge = done ? kGold : rgba(214, 220, 228, 0.9f);
  const Rect r{cx - s / 2, cy - s / 2, s, s};
  p.dl.panel(p.P(r), s * 0.16f * p.k, rgba(18, 26, 34, 0.95f), rgba(10, 14, 20, 0.95f), std::max(1.0f, 1.5f * p.k),
             edge);
  p.dl.diamond(cx * p.k, cy * p.k, s * 0.24f * p.k, done ? kGold : rgba(214, 220, 228, 0.85f));
}

// The part of a picture that covers a w x h box: a centred crop (vertically about focus_y).
void cover_uv(const MenuPic& pic, float w, float h, float* uv) {
  for (int i = 0; i < 4; ++i) uv[i] = pic.uv[i];
  const float box = w / std::max(h, 1e-3f), a = std::max(pic.aspect, 1e-3f);
  if (a > box) {
    const float cut = (uv[2] - uv[0]) * (1 - box / a);
    uv[0] += cut * pic.focus_x, uv[2] -= cut * (1 - pic.focus_x);
  } else if (a < box) {
    const float cut = (uv[3] - uv[1]) * (1 - a / box);
    uv[1] += cut * pic.focus_y, uv[3] -= cut * (1 - pic.focus_y);
  }
}
// A picture filling r (points), cropped to it, with rounded corners and optional fades (points).
void picture(const Pen& p, Rect r, const MenuPic& pic, float radius, float alpha = 1, float fade_r = 0,
             float fade_b = 0) {
  float uv[4];
  cover_uv(pic, r.w, r.h, uv);
  p.dl.image(p.P(r), uv[0], uv[1], uv[2], uv[3], radius * p.k, rgba(255, 255, 255, alpha), 0, fade_r * p.k, 0,
             fade_b * p.k);
}

void round_button(const Pen& p, Rect r, MenuScreen::Lead kind) {
  const float k = p.k;
  p.dl.shadow(p.P({r.x, r.y + 2, r.w, r.h}), (r.h / 2 + 2) * k, 14 * k, rgba(0, 0, 0, 0.5f));
  p.dl.panel(p.P(r), r.h / 2 * k, rgba(38, 40, 46, 0.92f), rgba(24, 25, 29, 0.94f), std::max(1.0f, k), kEdge);
  const float cx = r.x + r.w / 2, cy = r.y + r.h / 2;
  if (kind == MenuScreen::Lead::Close) icon_close(p, cx, cy, 24, kText);
  else icon_back(p, cx, cy, 24, kText);
}

void tab_strip(const Pen& p, Rect r, const MenuScreen& s, std::vector<MenuItem>& items) {
  const float k = p.k;
  glass(p, r, r.h / 2, Glass::Normal);
  const float pad = 4, w = (r.w - 2 * pad) / float(s.tabs.size());
  for (size_t i = 0; i < s.tabs.size(); ++i) {
    const Rect c{r.x + pad + float(i) * w, r.y + pad, w, r.h - 2 * pad};
    const bool on = int(i) == s.tab;
    if (on)
      p.dl.panel(p.P(c), c.h / 2 * k, rgba(74, 60, 34, 0.75f), rgba(46, 37, 21, 0.8f), std::max(1.0f, k),
                 with_alpha(kGold, 0.7f));
    // The label shrinks to fit its segment (down to 10 pt) before it would be cut.
    float pt = 13.5f;
    TextStyle st = p.ts(Face::Bold, pt, 0.02f);
    while (pt > 10 && p.w(s.tabs[i], st) > c.w - 14) pt -= 0.5f, st = p.ts(Face::Bold, pt, 0.02f);
    const float th = p.h(p.lay(s.tabs[i], st, c.w, 1));
    p.text(s.tabs[i], st, c.x, c.y + (c.h - th) / 2 - (on ? 1 : 0), c.w, Align::Center, on ? kGoldText : kMuted, 1);
    if (on) p.dl.panel(p.P({c.x + c.w * 0.3f, c.bottom() - 9, c.w * 0.4f, 2}), k, kGold, kGold);
    items.push_back({p.P(c), s.tab_prefix + "." + std::to_string(i), "", false, 0, true});
  }
}

void primary_button(const Pen& p, Rect r, const MenuScreen& s) {
  // Disabled (the highlighted character is locked, or already the current one): plain glass, muted.
  const bool on = s.primary_enabled;
  glass(p, r, kPrimaryRadius, on ? Glass::Primary : Glass::Normal);
  const Color c = on ? kGoldText : kMuted;
  const TextStyle st = p.ts(Face::Bold, 16, 0.1f);
  const std::u32string L = upper(s.primary);
  const float tw = p.w(L, st) + 2;
  const float iw = s.primary_icon == MenuScreen::PrimaryIcon::None ? 0 : 26;
  const float x = r.x + (r.w - tw - iw) / 2;
  if (s.primary_icon == MenuScreen::PrimaryIcon::Play) icon_play(p, x + 9, r.y + r.h / 2, 18, c);
  if (s.primary_icon == MenuScreen::PrimaryIcon::Check) icon_check(p, x + 9, r.y + r.h / 2, 16, c);
  if (s.primary_icon == MenuScreen::PrimaryIcon::Lock) icon_lock(p, x + 9, r.y + r.h / 2, 16, c);
  p.text(L, st, x + iw, r.y + (r.h - p.h(p.lay(L, st, tw + 4, 1))) / 2, tw + 4, Align::Left, c, 1);
}

void ghost_button(const Pen& p, Rect r, const std::u32string& label, bool cross = false) {
  glass(p, r, r.h / 2, Glass::Ghost);
  if (cross) icon_close(p, r.x + 24, r.y + r.h / 2, 20, kMuted);
  else icon_power(p, r.x + 24, r.y + r.h / 2, 18, kMuted, rgba(14, 15, 18));
  const TextStyle st = p.ts(Face::Body, 15);
  p.text(label, st, r.x + 42, r.y + (r.h - p.h(p.lay(label, st, r.w - 50, 1))) / 2, r.w - 50, Align::Left, kMuted, 1);
}

float ghost_width(const Pen& p, const std::u32string& label) {
  return std::min(240.0f, p.w(label, p.ts(Face::Body, 15)) + 42 + 20);
}

// ---- a row ----
float row_height(const MenuRow& w) {
  if (w.kind == MenuRow::Kind::Section) return 24;
  if (w.kind == MenuRow::Kind::Slider) return 72;
  if (w.thumb.ok()) return 76;
  if (w.id.empty() && !w.sub.empty()) return 80;  // a text row (help): its line wraps
  if (!w.kicker.empty() || (!w.sub.empty() && w.progress >= 0)) return 64;
  return kRow;
}

void draw_row(const Pen& p, Rect r, const MenuRow& w, const std::string& group, std::vector<MenuItem>& items) {
  const float k = p.k;
  const float a = w.enabled ? 1 : w.locked ? 0.42f : 0.5f;
  if (w.kind == MenuRow::Kind::Section) {
    // A gold spaced-capitals header at the bottom of its band, nothing to press.
    p.text(upper(w.title), p.ts(Face::Bold, 11.5f, 0.14f), r.x + 4, r.bottom() - 17, r.w - 8, Align::Left, kGold, 1);
    return;
  }
  const Color hole = rgba(18, 19, 23);
  if (w.flash > 0)  // a choice just applied: a gold glow around the row, fading
    p.dl.shadow(p.P({r.x - 4, r.y - 4, r.w + 8, r.h + 8}), (kRadius + 4) * k, 16 * k, with_alpha(kGold, 0.55f * w.flash));
  glass(p, r, kRadius, w.selected ? Glass::Selected : (w.gold || w.chosen) ? Glass::Gold : Glass::Normal,
        w.enabled ? 1 : w.locked ? 0.7f : 0.8f);
  if (w.flash > 0)
    p.dl.panel(p.P(r), kRadius * k, with_alpha(kGold, 0.32f * w.flash), with_alpha(kGold, 0.16f * w.flash));
  const TextStyle tst = p.ts(Face::Body, 17, 0, 1.15f), sst = p.ts(Face::Body, 13.5f), kst = p.ts(Face::Bold, 10.5f, 0.14f),
                  vst = p.ts(Face::Body, 15);
  // The row's frame: the highlight's bright edge, the current choice's gold one (gold wins: a
  // highlighted current row keeps the light fill and the gold edge).
  const Color edge = w.chosen || w.gold ? with_alpha(kGold, w.chosen ? 1.0f : 0.85f)
                     : w.selected      ? rgba(255, 248, 232, 0.95f)
                                       : kEdge;
  const float edge_w = w.chosen ? 2.0f : w.selected ? 1.75f : w.gold ? 1.25f : 1.0f;
  float x = r.x + 16;
  if (w.thumb.ok()) {
    // The game's photo at the leading edge, fading into the glass; the frame drawn again over it.
    const float tw = std::min(r.h * 1.45f, r.w * 0.36f);
    picture(p, {r.x, r.y, tw, r.h}, w.thumb, kRadius, a, tw * 0.28f);
    p.dl.panel(p.P(r), kRadius * k, {}, {}, std::max(1.0f, edge_w * k), edge);
    x = r.x + tw + 6;
  } else if (w.chosen) {
    p.dl.panel(p.P(r), kRadius * k, {}, {}, std::max(1.0f, edge_w * k), edge);
  }
  switch (w.icon) {
    case MenuRow::Icon::Gear: icon_gear(p, r.x + 26, r.y + r.h / 2, 22, with_alpha(kMuted, a), hole), x = r.x + 50; break;
    case MenuRow::Icon::Emblem:
    case MenuRow::Icon::EmblemDone:
      icon_emblem(p, r.x + 30, r.y + r.h / 2, 36, w.icon == MenuRow::Icon::EmblemDone), x = r.x + 60;
      break;
    case MenuRow::Icon::Picture:
      if (w.picture.ok() && w.thumb.ok()) {
        // Over the photo's corner, as the game's tiles carry their category's emblem.
        picture(p, {r.x + 7, r.bottom() - 7 - 26, 26, 26}, w.picture, 4, a);
      } else if (w.picture.ok()) {
        const float s = std::min(44.0f, r.h - 12);
        picture(p, {r.x + 8, r.y + (r.h - s) / 2, s, s}, w.picture, 6, a);
        x = r.x + 8 + s + 12;
      } else if (!w.thumb.ok()) {
        icon_emblem(p, r.x + 30, r.y + r.h / 2, 36, false), x = r.x + 60;
      }
      break;
    default: break;
  }
  if (w.kind == MenuRow::Kind::Slider) {
    p.text(w.title, tst, r.x + 16, r.y + 10, r.w - 112, Align::Left, with_alpha(kText, a), 1);
    p.text(w.value, vst, r.right() - 96, r.y + 11, 80, Align::Right, with_alpha(kGoldText, a), 1);
    const Rect t{r.x + 18, r.bottom() - 22, r.w - 36, 4};
    const float v = std::clamp(w.fraction, 0.0f, 1.0f);
    p.dl.panel(p.P(t), 2 * k, rgba(255, 255, 255, 0.16f), rgba(255, 255, 255, 0.16f));
    p.dl.panel(p.P({t.x, t.y, t.w * v, t.h}), 2 * k, with_alpha(kGold, a), with_alpha(rgba(180, 146, 80), a));
    const float cx = t.x + t.w * v, cy = t.y + 2;
    p.dl.shadow(p.P({cx - 13, cy - 12, 26, 26}), 13 * k, 5 * k, rgba(0, 0, 0, 0.5f));
    p.dl.panel(p.P({cx - 13, cy - 13, 26, 26}), 13 * k, rgba(250, 246, 238), rgba(222, 216, 204),
               std::max(1.0f, 1.5f * k), kGold);
    if (!w.id.empty())
      items.push_back({p.P(r), w.id, group, true, w.count > 1 ? std::clamp(w.count, 2, 101) : 0, w.enabled});
    return;
  }
  float right = r.right() - 14;
  if (w.kind == MenuRow::Kind::Toggle) {
    // A 51 x 31 switch in the game's colours.
    const Rect t{right - 51, r.y + (r.h - 31) / 2, 51, 31};
    if (w.on)
      p.dl.panel(p.P(t), 15.5f * k, rgba(196, 160, 90), rgba(150, 118, 60), std::max(1.0f, k), kGold);
    else
      p.dl.panel(p.P(t), 15.5f * k, rgba(40, 42, 48, 0.95f), rgba(28, 29, 33, 0.95f), std::max(1.0f, k),
                 rgba(255, 255, 255, 0.22f));
    const float cx = w.on ? t.right() - 15.5f : t.x + 15.5f;
    p.dl.shadow(p.P({cx - 13.5f, t.y + 3, 27, 27}), 13.5f * k, 4 * k, rgba(0, 0, 0, 0.4f));
    p.dl.panel(p.P({cx - 13.5f, t.y + 2, 27, 27}), 13.5f * k, rgba(250, 246, 238), rgba(222, 216, 204));
    right = t.x - 10;
  } else if (w.kind == MenuRow::Kind::Stepper) {
    // ‹ value › with the choice's position as dots; each arrow is its own 44 pt target.
    const float cw = 150;
    const Rect c{r.right() - 8 - cw, r.y + 6, cw, r.h - 12};
    p.dl.panel(p.P(c), 9 * k, rgba(0, 0, 0, 0.25f), rgba(0, 0, 0, 0.25f), std::max(1.0f, k), rgba(255, 255, 255, 0.1f));
    const bool can_dec = w.index > 0, can_inc = w.index < w.count - 1;
    icon_back(p, c.x + 20, c.y + c.h / 2 - 3, 20, can_dec ? kGold : with_alpha(kMuted, 0.4f), 0.09f);
    icon_chevron(p, c.right() - 20, c.y + c.h / 2 - 3, 26, can_inc ? kGold : with_alpha(kMuted, 0.4f));
    p.text(w.value, vst, c.x + 34, c.y + (c.h - p.h(p.lay(w.value, vst, cw - 68, 1))) / 2 - 4, cw - 68, Align::Center,
           kText, 1);
    const int n = std::clamp(w.count, 0, 12);
    const float dw = 6, gap = 4, tot = float(n) * dw + float(std::max(0, n - 1)) * gap;
    for (int i = 0; i < n; ++i) {
      const Color dc = i == w.index ? kGold : rgba(255, 255, 255, 0.25f);
      p.dl.panel(p.P({c.x + (c.w - tot) / 2 + float(i) * (dw + gap), c.bottom() - 9, dw, 2.5f}), k, dc, dc);
    }
    if (!w.id.empty()) {
      items.push_back({p.P({c.x, r.y, 44, r.h}), w.id + ".dec", group, false, 0, w.enabled && can_dec});
      items.push_back({p.P({c.right() - 44, r.y, 44, r.h}), w.id + ".inc", group, false, 0, w.enabled && can_inc});
    }
    right = c.x - 10;
  }
  if (w.chevron) icon_chevron(p, right - 6, r.y + r.h / 2, 22, kMuted), right -= 22;
  if (w.check) {
    p.dl.panel(p.P({right - 22, r.y + r.h / 2 - 11, 22, 22}), 11 * k, with_alpha(kGold, 0.2f), with_alpha(kGold, 0.2f),
               std::max(1.0f, k), kGold);
    icon_check(p, right - 11, r.y + r.h / 2, 13, kGoldText);
    right -= 30;
  }
  if (w.icon == MenuRow::Icon::Lock || w.locked) icon_lock(p, right - 9, r.y + r.h / 2 + 1, 18, kMuted), right -= 28;
  if (!w.tag.empty()) {
    // A gold pill: "CURRENT".
    const TextStyle gs = p.ts(Face::Bold, 10.5f, 0.14f);
    const std::u32string T = upper(w.tag);
    const float gw = p.w(T, gs) + 16, gh = 20;
    const Rect g{right - gw, r.y + (r.h - gh) / 2, gw, gh};
    p.dl.panel(p.P(g), gh / 2 * k, with_alpha(kGold, 0.24f), with_alpha(kGold, 0.16f), std::max(1.0f, k), kGold);
    p.text(T, gs, g.x, g.y + (gh - p.h(p.lay(T, gs, gw, 1))) / 2, gw, Align::Center, kGoldText, 1);
    right -= gw + 10;
  }
  if (w.chosen)  // the current choice's mark: a gold bar inside the leading edge
    p.dl.panel(p.P({r.x + 4, r.y + r.h * 0.2f, 3.5f, r.h * 0.6f}), 1.75f * k, kGold, rgba(180, 146, 80));
  if (w.kind == MenuRow::Kind::Plain && !w.value.empty()) {
    const float vw = p.w(w.value, vst) + 2;
    p.text(w.value, vst, right - vw, r.y + (r.h - p.h(p.lay(w.value, vst, vw, 1))) / 2, vw, Align::Right,
           with_alpha(kMuted, a), 1);
    right -= vw + 10;
  }
  const float tw = std::max(20.0f, right - x);
  const TextLayout tl = p.lay(w.title, tst, tw, 2);
  float hh = p.h(tl);
  const int sub_lines = w.id.empty() ? 3 : 1;
  if (!w.sub.empty()) hh += 2 + p.h(p.lay(w.sub, sst, tw, sub_lines));
  if (!w.kicker.empty()) hh += 3 + p.h(p.lay(w.kicker, kst, tw, 1));
  if (w.progress >= 0) hh += 7;
  float y = r.y + (r.h - hh) / 2;
  if (!w.kicker.empty()) y += 3 + p.text(upper(w.kicker), kst, x, y, tw, Align::Left, with_alpha(kGold, a), 1);
  y += 2 + p.text(w.title, tst, x, y, tw, Align::Left, with_alpha(w.gold ? kGoldText : kText, a), 2);
  if (!w.sub.empty()) y += p.text(w.sub, sst, x, y, tw, Align::Left, with_alpha(kMuted, a), sub_lines);
  if (w.progress >= 0) {
    const float bw = std::min(120.0f, tw);
    p.dl.panel(p.P({x, y + 4, bw, 3}), 1.5f * k, rgba(255, 255, 255, 0.14f), rgba(255, 255, 255, 0.14f));
    if (w.progress > 0)
      p.dl.panel(p.P({x, y + 4, std::max(3.0f, bw * std::min(1.0f, w.progress)), 3}), 1.5f * k, kGold, kGold);
  }
  // A toggle's whole row is its target; a stepper's are its arrows.
  if (!w.id.empty() && w.kind != MenuRow::Kind::Stepper) items.push_back({p.P(r), w.id, group, false, 0, w.enabled});
}

// A header: a gold kicker over the title, an optional line; returns its height.
float header(const Pen& p, float x, float y, float w, const MenuScreen& s, float title_pt, bool draw) {
  if (s.title_pt > 0) title_pt = s.title_pt;
  const TextStyle ks = p.ts(Face::Bold, 11.5f, 0.16f), ts = p.ts(Face::Bold, title_pt, s.title_track, 1.1f),
                  ss = p.ts(Face::Body, 14, 0, 1.3f), rs = p.ts(Face::Body, 14);
  float h = 0;
  if (!s.kicker.empty()) h += p.h(p.lay(upper(s.kicker), ks, w, 1)) + 2;
  const float title_y = h;
  const float rw = s.right.empty() ? 0 : p.w(s.right, rs) + 8;
  h += p.h(p.lay(s.title, ts, w - rw, 2));
  if (!s.subtitle.empty()) h += 6 + p.h(p.lay(s.subtitle, ss, w, 3));
  if (!draw) return h;
  float yy = y;
  if (!s.kicker.empty()) yy += p.text(upper(s.kicker), ks, x, yy, w, Align::Left, kGold, 1) + 2;
  yy += p.text(s.title, ts, x, yy, w - rw, Align::Left, kText, 2);
  if (!s.right.empty())
    p.text(s.right, rs, x, y + title_y + (title_pt * 1.1f - 14 * 1.2f) * 0.6f, w, Align::Right, kMuted, 1);
  if (!s.subtitle.empty()) p.text(s.subtitle, ss, x, yy + 6, w, Align::Left, kMuted, 3);
  return h;
}

void scrollbar(const Pen& p, float x, float top, float bottom, float view, float content, float offset) {
  if (content <= view + 0.5f) return;
  const float track = bottom - top;
  const float len = std::max(36.0f, track * view / content);
  const float t = std::clamp(offset / (content - view), 0.0f, 1.0f);
  p.dl.panel(p.P({x, top + (track - len) * t, 3, len}), 1.5f * p.k, rgba(255, 255, 255, 0.45f), rgba(255, 255, 255, 0.45f));
}

// The card at the side away from the thumb (MenuScreen::SideCard), between the safe area's top and
// max_bottom, beside the column (cx, cw). Returns where it went (points; w = 0 when it doesn't fit).
Rect side_card(const Pen& p, Rect S, float cx, float cw, float max_bottom, bool left, const MenuScreen::SideCard& c) {
  constexpr float kPad = 14, kCardRadius = 12;
  const float k = p.k;
  // The far side: from the safe edge to the column, a gap from each.
  const float room = left ? S.right() - kEdgeGap - (cx + cw + 24) : cx - 24 - (S.x + kEdgeGap);
  const float w = std::min(320.0f, room);
  const float x = left ? S.right() - kEdgeGap - w : S.x + kEdgeGap, top = S.y + kEdgeGap;
  const float max_h = max_bottom - top;
  if (w < 200 || max_h < 120) return {};
  const float tw = w - 2 * kPad;
  const TextStyle ks = p.ts(Face::Bold, 11.5f, 0.16f), ts = p.ts(Face::Bold, 22, 0, 1.1f), ms = p.ts(Face::Body, 14),
                  bs = p.ts(Face::Body, 15, 0, 1.35f);
  const std::u32string K = upper(c.kicker);
  const float kh = K.empty() ? 0 : p.h(p.lay(K, ks, tw, 1)) + 4;
  const float th = c.title.empty() ? 0 : p.h(p.lay(c.title, ts, tw, 2));
  const float mh = c.meta.empty() && !c.done ? 0 : 6 + p.h(p.lay(U"0", ms, tw, 1));
  // The photo as wide as the card at 2.1:1, shrinking to 2.8:1, then gone; the text keeps 1 to 4 lines.
  float ph = w / 2.1f;
  int lines = 4;
  auto body_h = [&](int n) { return c.body.empty() || n <= 0 ? 0.0f : 8 + p.h(p.lay(c.body, bs, tw, n)); };
  auto total = [&](float photo, int n) { return photo + kPad + kh + th + mh + body_h(n) + kPad; };
  while (lines > 1 && total(ph, lines) > max_h) --lines;
  while (ph > w / 2.8f && total(ph, lines) > max_h) ph = std::max(w / 2.8f, ph - 4);
  if (total(ph, lines) > max_h) ph = 0;
  if (total(ph, lines) > max_h) lines = 0;
  const float h = std::min(max_h, total(ph, lines));
  const Rect r{x, top, w, h};
  glass(p, r, kCardRadius, Glass::Normal);
  if (ph > 0) {
    // The game's photo across the top, fading into the glass; a dark place for it until it's in.
    const Rect pr{x, top, w, ph};
    if (c.photo.ok()) picture(p, pr, c.photo, kCardRadius, 1, 0, ph * 0.22f);
    else p.dl.panel(p.P(pr), kCardRadius * k, rgba(40, 42, 48, 0.6f), rgba(22, 24, 28, 0.2f));
    p.dl.panel(p.P(r), kCardRadius * k, {}, {}, std::max(1.0f, k), kEdge);  // the frame again, over the photo
    if (c.emblem.ok()) {
      // The category's emblem over the photo's corner, as the game's tiles carry it.
      const float e = 38;
      picture(p, {x + 10, top + ph - 10 - e, e, e}, c.emblem, 6);
    }
  }
  float y = top + ph + kPad;
  if (!K.empty()) y += p.text(K, ks, x + kPad, y, tw, Align::Left, kGold, 1) + 4;
  if (!c.title.empty()) y += p.text(c.title, ts, x + kPad, y, tw, Align::Left, kText, 2);
  if (mh > 0) {
    y += 6;
    float mx = x + kPad;
    if (c.done) icon_check(p, mx + 7, y + 9, 14, kGold), mx += 20;
    p.text(c.meta, ms, mx, y, tw - (mx - x - kPad), Align::Left, kMuted, 1);
    y += mh - 6;
  }
  if (lines > 0 && !c.body.empty())
    p.text(c.body, bs, x + kPad, y + 8, tw, Align::Left, rgba(226, 222, 214), lines);
  return r;
}

// Portrait's equivalent of the side card: a bottom sheet across the column, its content above the
// primary action (drawn over the sheet's foot by the caller, so the first thing nearest the thumb is
// Go to Tour), at most max_h tall above it. The photo is wider than the side card's (2.6:1, shrinking
// to 3.4:1, then gone) so more of the map stays in view; the text keeps 1 to 3 lines. Returns the
// sheet's rect (its glass reaches under the primary), empty when there is no room.
Rect bottom_sheet(const Pen& p, float cx, float cw, float y_primary, bool has_primary, float max_h,
                  const MenuScreen::SideCard& c) {
  constexpr float kPad = 14, kCardRadius = 14;
  const float k = p.k;
  const float x = cx - 8, w = cw + 16, tw = w - 2 * kPad;
  // The sheet's foot: under the primary (with the sheet's padding round it), else its own bottom.
  const float foot = has_primary ? y_primary + kRow + 8 : y_primary;
  const float content_bottom = has_primary ? y_primary - 10 : y_primary;
  if (max_h < 100 || w < 200) return {};
  const TextStyle ks = p.ts(Face::Bold, 11.5f, 0.16f), ts = p.ts(Face::Bold, 22, 0, 1.1f), ms = p.ts(Face::Body, 14),
                  bs = p.ts(Face::Body, 15, 0, 1.35f);
  const std::u32string K = upper(c.kicker);
  const float kh = K.empty() ? 0 : p.h(p.lay(K, ks, tw, 1)) + 4;
  const float th = c.title.empty() ? 0 : p.h(p.lay(c.title, ts, tw, 2));
  const float mh = c.meta.empty() && !c.done ? 0 : 6 + p.h(p.lay(U"0", ms, tw, 1));
  float ph = w / 2.6f;
  int lines = 3;
  auto body_h = [&](int n) { return c.body.empty() || n <= 0 ? 0.0f : 8 + p.h(p.lay(c.body, bs, tw, n)); };
  auto total = [&](float photo, int n) { return photo + kPad + kh + th + mh + body_h(n) + 4; };
  while (lines > 1 && total(ph, lines) > max_h) --lines;
  while (ph > w / 3.4f && total(ph, lines) > max_h) ph = std::max(w / 3.4f, ph - 4);
  if (total(ph, lines) > max_h) ph = 0;
  if (total(ph, lines) > max_h) lines = 0;
  const float h = std::min(max_h, total(ph, lines));
  const float top = content_bottom - h;
  const Rect r{x, top, w, foot - top};
  glass(p, r, kCardRadius, Glass::Normal);
  if (ph > 0) {
    const Rect pr{x, top, w, ph};
    if (c.photo.ok()) picture(p, pr, c.photo, kCardRadius, 1, 0, ph * 0.22f);
    else p.dl.panel(p.P(pr), kCardRadius * k, rgba(40, 42, 48, 0.6f), rgba(22, 24, 28, 0.2f));
    p.dl.panel(p.P(r), kCardRadius * k, {}, {}, std::max(1.0f, k), kEdge);  // the frame again, over the photo
    if (c.emblem.ok()) {
      const float e = 38;
      picture(p, {x + 10, top + ph - 10 - e, e, e}, c.emblem, 6);
    }
  }
  float y = top + ph + kPad;
  if (!K.empty()) y += p.text(K, ks, x + kPad, y, tw, Align::Left, kGold, 1) + 4;
  if (!c.title.empty()) y += p.text(c.title, ts, x + kPad, y, tw, Align::Left, kText, 2);
  if (mh > 0) {
    y += 6;
    float mx = x + kPad;
    if (c.done) icon_check(p, mx + 7, y + 9, 14, kGold), mx += 20;
    p.text(c.meta, ms, mx, y, tw - (mx - x - kPad), Align::Left, kMuted, 1);
    y += mh - 6;
  }
  if (lines > 0 && !c.body.empty())
    p.text(c.body, bs, x + kPad, y + 8, tw, Align::Left, rgba(226, 222, 214), lines);
  return r;
}

}  // namespace

void draw_picture(DrawList& dl, Rect r, const MenuPic& pic, float radius_px, float alpha) {
  if (!pic.ok()) return;
  float uv[4];
  cover_uv(pic, r.w, r.h, uv);
  dl.image(r, uv[0], uv[1], uv[2], uv[3], radius_px, rgba(255, 255, 255, alpha));
}

// ---- Scroller ----
void Scroller::set_range(float max_pt) { max_ = std::max(0.0f, max_pt); }

float Scroller::banded(float raw) const {
  // UIScrollView's rubber band: (1 - 1 / (x c / d + 1)) d, c = 0.55, d = 300 pt.
  auto band = [](float x) { return (1.0f - 1.0f / (x * 0.55f / 300.0f + 1.0f)) * 300.0f; };
  if (raw < 0) return -band(-raw);
  if (raw > max_) return max_ + band(raw - max_);
  return raw;
}

void Scroller::press(float y, double t) {
  drag_ = true;
  vel_ = 0;
  anchor_y_ = y;
  // Pressing on a banded list continues from where it shows: the band's input for its offset.
  auto unband = [](float b) { return b * 300.0f / ((300.0f - std::min(b, 299.0f)) * 0.55f); };
  anchor_off_ = offset_ < 0 ? -unband(-offset_) : offset_ > max_ ? max_ + unband(offset_ - max_) : offset_;
  nhist_ = 0;
  last_t_ = t;
  hist_[nhist_++] = {t, y};
}

void Scroller::move(float y, double t) {
  if (!drag_) press(y, t);
  offset_ = banded(anchor_off_ + (anchor_y_ - y));
  if (nhist_ == 8) {
    for (int i = 1; i < 8; ++i) hist_[i - 1] = hist_[i];
    nhist_ = 7;
  }
  hist_[nhist_++] = {t, y};
  last_t_ = t;
}

void Scroller::release(double t) {
  if (!drag_) return;
  drag_ = false;
  vel_ = 0;
  // The fling's speed over the last 100 ms, if the finger was still moving at the lift. A lift
  // past an end only springs back.
  if (offset_ >= 0 && offset_ <= max_ && nhist_ >= 2 && t - hist_[nhist_ - 1].t < 0.06) {
    int i = nhist_ - 1;
    while (i > 0 && hist_[nhist_ - 1].t - hist_[i - 1].t <= 0.1) --i;
    const double dt = hist_[nhist_ - 1].t - hist_[i].t;
    if (dt > 0.008) {
      const float v = -float((hist_[nhist_ - 1].y - hist_[i].y) / dt);  // pt/s of offset
      if (std::fabs(v) > 60) vel_ = std::clamp(v, -6000.0f, 6000.0f);
    }
  }
  last_t_ = t;
}

void Scroller::catch_() {
  vel_ = 0;
}

void Scroller::tick(double t) {
  const float dt = float(std::clamp(t - last_t_, 0.0, 0.1));
  last_t_ = t;
  if (drag_ || dt <= 0) return;
  const float target = std::clamp(offset_, 0.0f, max_);
  if (offset_ == target) {
    offset_ += vel_ * dt;
    vel_ *= std::exp(-dt / 0.45f);
    if (std::fabs(vel_) < 8) vel_ = 0;
  } else {
    // Past an end: brake hard while still moving outward, then spring back.
    const bool outward = (offset_ > max_ && vel_ > 0) || (offset_ < 0 && vel_ < 0);
    if (outward) {
      offset_ += vel_ * dt;
      vel_ *= std::exp(-dt / 0.06f);
      if (std::fabs(vel_) < 30) vel_ = 0;
    } else {
      vel_ = 0;
      offset_ = target + (offset_ - target) * std::exp(-dt / 0.09f);
      if (std::fabs(offset_ - target) < 0.25f) offset_ = target;
    }
  }
}

bool Scroller::moving() const { return !drag_ && (vel_ != 0 || offset_ < 0 || offset_ > max_); }

void Scroller::reveal(float top, float bottom, float view) {
  if (top < offset_) offset_ = top;
  else if (bottom > offset_ + view) offset_ = bottom - view;
  offset_ = std::clamp(offset_, 0.0f, max_);
  vel_ = 0;
}

// ---- screens ----
MenuPlaced draw_menu(DrawList& dl, const Metrics& m, const MenuScreen& s, float scroll, bool moving) {
  const Pen p{dl, m.px_per_pt};
  const float k = m.px_per_pt;
  const Rect S{m.safe.x / k, m.safe.y / k, m.safe.w / k, m.safe.h / k};
  const bool L = !m.portrait, left = m.left_hand;
  MenuPlaced out;
  out.radius_px = kRadius * k;
  const bool has_bar = !s.tabs.empty() || s.lead != MenuScreen::Lead::None;
  const bool has_primary = !s.primary.empty();
  // The column: landscape on the thumb side; portrait the whole width between gutters.
  float cx, cw;
  if (L) {
    cw = std::clamp(0.47f * S.w, 300.0f, 380.0f);
    cw = std::min(cw, S.w - 2 * kEdgeGap);
    cx = left ? S.x + kEdgeGap : S.right() - kEdgeGap - cw;
  } else {
    cx = S.x + kGutter;
    cw = S.w - 2 * kGutter;
  }
  const float bottom = S.bottom() - 8;
  float y_bar = bottom - kRow, y_primary = 0, list_bottom;
  if (has_bar) {
    y_primary = y_bar - kGap - kRow;
    if (!L && s.card.on) y_primary -= 10;  // the bottom sheet's foot fits under the primary, clear of the bar
    list_bottom = (has_primary ? y_primary : y_bar) - 10;
  } else {
    y_primary = y_bar;
    list_bottom = (has_primary ? y_primary : bottom) - (L ? 16 : 16);
  }
  // The list's content.
  std::vector<float> hs;
  float content = 0;
  for (const auto& r : s.rows) {
    hs.push_back(row_height(r));
    content += hs.back() + kGap;
  }
  if (!hs.empty()) content -= kGap;
  // The header: at the top, or (bottom-up, when the list fits) just above the rows.
  const float title_pt = L ? 22 : 28;
  const float head_h = header(p, cx + 4, 0, cw - 8, s, title_pt, false);
  float head_y = S.y + (L ? 14 : 6);
  float list_top = head_y + head_h + (s.title.empty() && s.kicker.empty() ? 0 : 12);
  if (s.bottom_up && list_bottom - content >= list_top) {
    list_top = list_bottom - content;
    head_y = list_top - 14 - head_h;
  }
  const float view = std::max(0.0f, list_bottom - list_top);
  if (!L && s.detail_pic.ok() && s.detail_pic_w <= 0 && !s.bottom_up) {
    // Portrait: the photo behind the header, from the top of the screen, dimmed and fading out.
    const float bh = list_top - 4;
    picture(p, {0, 0, m.frame_w / k, bh}, s.detail_pic, 0, 0.6f, 0, bh * 0.55f);
  }
  header(p, cx + 4, head_y, cw - 8, s, title_pt, true);
  // The focused item, on the far side (landscape).
  if (L && (!s.detail_title.empty() || !s.detail_body.empty() || s.detail_pic.ok())) {
    const float dx = left ? cx + cw + 24 : S.x + 16, dw = S.w - cw - kEdgeGap - 16 - 24;
    float y = S.y + 70;
    if (s.detail_pic.ok()) {
      // The photo at the top, as wide as the side (or detail_pic_w), at most half its height; the text below.
      const float pw = s.detail_pic_w > 0 ? std::min(s.detail_pic_w, dw) : dw;
      const float ph = std::min(pw / std::max(s.detail_pic.aspect, 0.5f), S.h * 0.5f);
      p.dl.shadow(p.P({dx, S.y + 14 + 3, pw, ph}), 14 * k, 16 * k, rgba(0, 0, 0, 0.5f));
      picture(p, {dx, S.y + 14, pw, ph}, s.detail_pic, 12, 1, 0, s.detail_pic_w > 0 ? 0 : ph * 0.18f);
      y = S.y + 14 + ph + 18;
    }
    if (!s.detail_kicker.empty())
      y += p.text(upper(s.detail_kicker), p.ts(Face::Bold, 11.5f, 0.16f), dx, y, dw, Align::Left, kGold, 1) + 6;
    if (!s.detail_title.empty()) y += p.text(s.detail_title, p.ts(Face::Bold, 24, 0, 1.1f), dx, y, dw, Align::Left, kText, 2) + 8;
    p.text(s.detail_body, p.ts(Face::Body, 16, 0, 1.35f), dx, y, dw * 0.92f, Align::Left, rgba(226, 222, 214), 8);
  }
  if (L && s.card.on) {
    const Rect r = side_card(p, S, cx, cw, bottom - (s.ghost.empty() ? 0 : 44 + 12), left, s.card);
    if (!s.card.id.empty() && r.w > 0) out.items.push_back({p.P(r), s.card.id, "", false, 0, true});
  } else if (s.card.on) {
    // Portrait: a bottom sheet above the bar, the primary at its foot; at most 40 % of the safe
    // height above the primary, so the upper half of the map stays in view.
    const float above = has_primary ? y_primary - 10 : (has_bar ? y_bar - kGap : bottom);
    const float ghost_bottom = s.ghost.empty() ? S.y : S.y + 8 + 44 + 12;
    const float max_h = std::min(0.4f * S.h, above - ghost_bottom);
    const Rect r = bottom_sheet(p, cx, cw, has_primary ? y_primary : above, has_primary, max_h, s.card);
    if (!s.card.id.empty() && r.w > 0) out.items.push_back({p.P(r), s.card.id, "", false, 0, true});
  }
  // The list, clipped to its viewport and offset by the scroll.
  if (!s.rows.empty() && view > 0) {
    const Rect v{cx, list_top, cw, view};
    out.list = p.P(v);
    out.content_pt = content;
    out.view_pt = view;
    if (!s.list_id.empty()) out.groups.push_back({p.P(v), s.list_id, moving});
    dl.set_clip(p.P({v.x - 8, v.y, v.w + 16, v.h}));
    float y = v.y - scroll;
    for (size_t i = 0; i < s.rows.size(); ++i) {
      const Rect r{cx, y, cw, hs[i]};
      if (r.bottom() > v.y && r.y < v.bottom()) draw_row(p, r, s.rows[i], s.list_id, out.items);
      y += hs[i] + kGap;
    }
    dl.clear_clip();
    scrollbar(p, left ? cx - 7 : cx + cw + 4, v.y + 2, v.bottom() - 2, view, content, scroll);
  }
  if (has_primary) {
    const Rect r{cx, y_primary, cw, kRow};
    primary_button(p, r, s);
    out.items.push_back({p.P(r), s.primary_id, "", false, 0, s.primary_enabled});
  }
  if (has_bar) {
    float tx = cx, tw = cw;
    if (s.lead != MenuScreen::Lead::None) {
      // The round button at the bar's outer end, under the thumb's reach.
      const Rect b{left ? cx + cw - kRow : cx, y_bar, kRow, kRow};
      round_button(p, b, s.lead);
      out.items.push_back({p.P(b), s.lead_id, "", false, 0, true});
      tw = cw - kRow - kGap;
      tx = left ? cx : cx + kRow + kGap;
    }
    if (!s.tabs.empty()) tab_strip(p, {tx, y_bar, tw, kRow}, s, out.items);
  }
  if (!s.ghost.empty()) {
    const float gw = ghost_width(p, s.ghost);
    Rect g;
    if (L) g = {left ? S.right() - 12 - gw : S.x + 12, bottom - 44, gw, 44};
    else g = {left ? S.right() - kGutter - gw : S.x + kGutter, S.y + 8, gw, 44};
    ghost_button(p, g, s.ghost, s.ghost_close);
    out.items.push_back({p.P(g), s.ghost_id, "", false, 0, true});
  }
  return out;
}

MenuPlaced draw_confirm(DrawList& dl, const Metrics& m, const ConfirmScreen& c, bool both_hands) {
  const Pen p{dl, m.px_per_pt};
  const float k = m.px_per_pt;
  const Rect S{m.safe.x / k, m.safe.y / k, m.safe.w / k, m.safe.h / k};
  const bool L = !m.portrait, left = m.left_hand;
  MenuPlaced out;
  out.radius_px = kPrimaryRadius * k;
  // A veil over the game's frame, darker where the text sits.
  dl.panel({0, 0, m.frame_w, m.frame_h}, 0, rgba(4, 5, 7, 0.55f), rgba(4, 5, 7, 0.7f));
  const float tw = std::min(S.w - 48, 560.0f), tx = S.x + (S.w - tw) / 2;
  const TextStyle ts = p.ts(Face::Bold, L ? 26 : 28, 0, 1.1f), bs = p.ts(Face::Body, 17, 0, 1.35f);
  const float th = p.h(p.lay(c.title, ts, tw, 2)), bh = p.h(p.lay(c.body, bs, tw, 8));
  const float bottom = S.bottom() - 8;
  const float room_top = S.y + 24, room_bottom = bottom - kRow - 24;
  const float y = room_top + std::max(0.0f, (room_bottom - room_top - th - 12 - bh) * (L ? 0.45f : 0.6f));
  p.text(c.title, ts, tx, y, tw, Align::Center, kText, 2);
  p.text(c.body, bs, tx, y + th + 12, tw, Align::Center, rgba(214, 210, 202), 8);
  auto plain = [&](Rect r, const std::u32string& label) {
    glass(p, r, kPrimaryRadius, Glass::Normal);
    const TextStyle st = p.ts(Face::Bold, 16, 0.1f);
    p.text(upper(label), st, r.x, r.y + (r.h - p.h(p.lay(label, st, r.w, 1))) / 2, r.w, Align::Center, kText, 1);
  };
  auto yes = [&](Rect r) {
    MenuScreen s;
    s.primary = c.yes;
    s.primary_icon = MenuScreen::PrimaryIcon::Check;
    primary_button(p, r, s);
  };
  Rect ry, rn;
  if (L) {
    const float yw = 180, nw = 140;
    ry = {left ? S.x + 12 : S.right() - 12 - yw, bottom - kRow, yw, kRow};
    if (both_hands) rn = {left ? S.right() - 12 - nw : S.x + 12, bottom - kRow, nw, kRow};
    else rn = {left ? ry.right() + 12 : ry.x - 12 - nw, bottom - kRow, nw, kRow};
  } else {
    const float w2 = (S.w - 2 * kGutter - 12) / 2;
    const float x0 = S.x + kGutter;
    ry = {left ? x0 : x0 + w2 + 12, bottom - kRow, w2, kRow};
    rn = {left ? x0 + w2 + 12 : x0, bottom - kRow, w2, kRow};
  }
  if (!c.has_no) ry = L ? ry : Rect{S.x + kGutter, bottom - kRow, S.w - 2 * kGutter, kRow};
  yes(ry);
  out.items.push_back({p.P(ry), c.yes_id, "", false, 0, true});
  if (c.has_no) {
    plain(rn, c.no);
    out.items.push_back({p.P(rn), c.no_id, "", false, 0, true});
  }
  return out;
}

}  // namespace aco::ui

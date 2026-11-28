#include "ui/hud.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace aco::ui {
namespace {

// The palette of ui/menus.cpp (the game's glass and gold).
constexpr Color kGold = rgba(214, 178, 104), kGoldText = rgba(240, 216, 160), kText = rgba(244, 240, 232),
                kMuted = rgba(158, 153, 144), kEdge = rgba(201, 165, 92, 0.34f), kInk = rgba(10, 11, 14, 0.9f);
constexpr float kPi = 3.14159265f;

// Phone overlay insets from the safe area (points): where its quiet buttons sit.
constexpr float kInsetX = 12, kInsetTop = 6, kInsetBottom = 8;
constexpr float kBtn = 48;  // the phone's quiet buttons
constexpr float kGap = 8;

struct Pen {
  DrawList& dl;
  float k;
  Rect P(Rect r) const { return {r.x * k, r.y * k, r.w * k, r.h * k}; }
  TextStyle ts(Face f, float pt, float track_em = 0, float lh = 1.2f) const { return {f, pt * k, track_em * pt * k, lh}; }
  TextLayout lay(const std::u32string& s, const TextStyle& st, float w_pt, int lines = 0) const {
    return layout_text(s, st, std::max(1.0f, w_pt * k), lines);
  }
  float w(const std::u32string& s, const TextStyle& st) const { return text_width(s, 0, s.size(), st) / k; }
  float text(const std::u32string& s, const TextStyle& st, float x, float y, float w_pt, Align a, Color c,
             int lines = 0, float shadow = 0.55f) const {
    if (s.empty()) return 0;
    const TextLayout t = lay(s, st, w_pt, lines);
    dl.text_shadowed(t, st, std::round(x * k), std::round(y * k), w_pt * k, a, c, rgba(0, 0, 0, shadow), 0,
                     std::max(1.0f, std::round(k)));
    return t.height / k;
  }
  void seg(float x0, float y0, float x1, float y1, float t, Color c) const {
    dl.segment(x0 * k, y0 * k, x1 * k, y1 * k, t * k / 2, c);
  }
  void dia(float cx, float cy, float r, Color c) const { dl.diamond(cx * k, cy * k, r * k, c); }
  void circle(float cx, float cy, float r, Color fill, float border = 0, Color edge = {}) const {
    dl.panel(P({cx - r, cy - r, 2 * r, 2 * r}), r * k, fill, fill, border > 0 ? std::max(1.0f, border * k) : 0, edge);
  }
};

Color fade(Color c, float a) { return with_alpha(c, c.a * a); }

void glass(const Pen& p, Rect r, float rad, bool gold = false, float alpha = 1) {
  const float k = p.k;
  p.dl.shadow(p.P({r.x - 1, r.y + 2, r.w + 2, r.h + 2}), (rad + 2) * k, 12 * k, fade(rgba(0, 0, 0, 0.4f), alpha));
  p.dl.panel(p.P(r), rad * k, fade(rgba(22, 24, 28, 0.80f), alpha), fade(rgba(10, 11, 14, 0.86f), alpha),
             std::max(1.0f, (gold ? 1.25f : 1.0f) * k), fade(gold ? with_alpha(kGold, 0.85f) : kEdge, alpha));
  p.dl.panel(p.P({r.x, r.y, r.w, r.h * 0.55f}), rad * k, fade(rgba(255, 255, 255, 0.06f), alpha),
             rgba(255, 255, 255, 0));
}

// The game's station marker: a gold-framed diamond with a light core.
void station(const Pen& p, float cx, float cy, float r, float a = 1, bool done = false) {
  p.dia(cx, cy + 0.6f, r + 1.2f, fade(rgba(0, 0, 0, 0.45f), a));
  p.dia(cx, cy, r, fade(kGold, a));
  p.dia(cx, cy, r * 0.74f, fade(rgba(24, 34, 44, 0.95f), a));
  p.dia(cx, cy, r * 0.42f, fade(done ? kGold : rgba(236, 226, 200, 1), a));
}
void marker_icon(const Pen& p, const HudMarker& mk, float cx, float cy, float r, float a) {
  switch (mk.kind) {
    case HudMarker::Kind::Station: station(p, cx, cy, r, a); break;
    case HudMarker::Kind::Custom:  // the player's own marker: a white pin
      p.circle(cx, cy - r * 0.35f, r * 0.55f, fade(kText, a));
      p.dl.triangle((cx - r * 0.45f) * p.k, (cy - r * 0.1f) * p.k, (cx + r * 0.45f) * p.k, (cy - r * 0.1f) * p.k,
                    cx * p.k, (cy + r * 0.8f) * p.k, fade(kText, a));
      p.circle(cx, cy - r * 0.35f, r * 0.22f, fade(kInk, a));
      break;
    case HudMarker::Kind::Guide:  // the tour guide: a gold ring with a dot
      p.circle(cx, cy, r * 0.7f, fade(rgba(24, 34, 44, 0.9f), a), 1.4f, fade(kGold, a));
      p.circle(cx, cy, r * 0.25f, fade(kGold, a));
      break;
    default:
      p.circle(cx, cy, r * 0.45f, fade(kMuted, a));
      break;
  }
}

std::u32string meters(float m) {
  char b[24];
  if (m >= 1000) snprintf(b, sizeof(b), "%.1f km", m / 1000);
  else snprintf(b, sizeof(b), "%d m", int(std::lround(m)));
  std::u32string s;
  for (const char* c = b; *c; ++c) s += char32_t(*c);
  return s;
}
std::u32string num(int n) {
  std::u32string s;
  for (char c : std::to_string(n)) s += char32_t(c);
  return s;
}
// Degrees from the heading to a bearing, -180..180 (positive: to the right).
float rel(float bearing, float heading) {
  float d = std::fmod(bearing - heading + 540.0f, 360.0f) - 180.0f;
  return d;
}

// ---- tray icons, centred at (cx, cy), about s points across ----
void icon_tours(const Pen& p, float cx, float cy, float s, Color c) {  // a signpost
  p.seg(cx, cy - s * 0.42f, cx, cy + s * 0.44f, s * 0.09f, c);
  p.dl.panel(p.P({cx - s * 0.36f, cy - s * 0.36f, s * 0.62f, s * 0.2f}), 1.5f * p.k, c, c);
  p.dl.panel(p.P({cx - s * 0.26f, cy - s * 0.06f, s * 0.6f, s * 0.2f}), 1.5f * p.k, c, c);
}
void icon_ikaros(const Pen& p, float cx, float cy, float s, Color c) {  // an eagle's wings
  const float t = s * 0.085f;
  p.seg(cx - s * 0.46f, cy - s * 0.12f, cx - s * 0.2f, cy + s * 0.06f, t, c);
  p.seg(cx - s * 0.2f, cy + s * 0.06f, cx, cy - s * 0.04f, t, c);
  p.seg(cx, cy - s * 0.04f, cx + s * 0.2f, cy + s * 0.06f, t, c);
  p.seg(cx + s * 0.2f, cy + s * 0.06f, cx + s * 0.46f, cy - s * 0.12f, t, c);
  p.dia(cx, cy + s * 0.14f, s * 0.1f, c);
}
void icon_photo(const Pen& p, float cx, float cy, float s, Color c, Color under) {  // a camera
  p.dl.panel(p.P({cx - s * 0.42f, cy - s * 0.26f, s * 0.84f, s * 0.58f}), s * 0.1f * p.k, c, c);
  p.dl.panel(p.P({cx - s * 0.16f, cy - s * 0.38f, s * 0.32f, s * 0.16f}), s * 0.05f * p.k, c, c);
  p.circle(cx, cy + s * 0.03f, s * 0.18f, under);
  p.circle(cx, cy + s * 0.03f, s * 0.09f, c);
}
void icon_torch(const Pen& p, float cx, float cy, float s, Color c) {  // a flame on a handle
  p.seg(cx, cy + s * 0.1f, cx, cy + s * 0.46f, s * 0.1f, c);
  p.circle(cx, cy - s * 0.04f, s * 0.17f, c);
  p.dl.triangle((cx - s * 0.17f) * p.k, (cy - s * 0.06f) * p.k, (cx + s * 0.17f) * p.k, (cy - s * 0.06f) * p.k,
                (cx + s * 0.02f) * p.k, (cy - s * 0.46f) * p.k, c);
}
void icon_meditate(const Pen& p, float cx, float cy, float s, Color c) {  // the sun over the horizon
  p.dl.set_clip(p.P({cx - s, cy - s, 2 * s, s * 1.08f}));
  p.circle(cx, cy + s * 0.08f, s * 0.24f, c);
  p.dl.clear_clip();
  p.seg(cx - s * 0.44f, cy + s * 0.16f, cx + s * 0.44f, cy + s * 0.16f, s * 0.08f, c);
  for (int i = 0; i < 5; ++i) {
    const float a = kPi * (0.1f + 0.2f * float(i));
    p.seg(cx - std::cos(a) * s * 0.34f, cy + s * 0.08f - std::sin(a) * s * 0.34f, cx - std::cos(a) * s * 0.44f,
          cy + s * 0.08f - std::sin(a) * s * 0.44f, s * 0.07f, c);
  }
}
void icon_tools(const Pen& p, float cx, float cy, float s, Color c) {  // four diamonds
  const float d = s * 0.2f;
  p.dia(cx, cy - d, s * 0.13f, c), p.dia(cx, cy + d, s * 0.13f, c);
  p.dia(cx - d, cy, s * 0.13f, c), p.dia(cx + d, cy, s * 0.13f, c);
}
void icon_map(const Pen& p, float cx, float cy, float s, Color c) {  // a folded map
  const float t = s * 0.08f, h = s * 0.36f, w = s * 0.42f;
  p.seg(cx - w, cy - h + s * 0.08f, cx - w / 3, cy - h, t, c);
  p.seg(cx - w / 3, cy - h, cx + w / 3, cy - h + s * 0.08f, t, c);
  p.seg(cx + w / 3, cy - h + s * 0.08f, cx + w, cy - h, t, c);
  p.seg(cx - w, cy + h, cx - w / 3, cy + h - s * 0.08f, t, c);
  p.seg(cx - w / 3, cy + h - s * 0.08f, cx + w / 3, cy + h, t, c);
  p.seg(cx + w / 3, cy + h, cx + w, cy + h - s * 0.08f, t, c);
  for (float x : {-w, -w / 3, w / 3, w}) {
    const bool up = x == -w / 3 || x == w;
    p.seg(cx + x, cy - h + (up ? 0 : s * 0.08f), cx + x, cy + h - (up ? s * 0.08f : 0), t, c);
  }
}
void icon_close(const Pen& p, float cx, float cy, float s, Color c) {
  const float d = s * 0.28f;
  p.seg(cx - d, cy - d, cx + d, cy + d, s * 0.1f, c);
  p.seg(cx - d, cy + d, cx + d, cy - d, s * 0.1f, c);
}
void emblem(const Pen& p, float cx, float cy, float s, const MenuPic& pic) {
  if (pic.ok()) {
    p.dl.image(p.P({cx - s / 2, cy - s / 2, s, s}), pic.uv[0], pic.uv[1], pic.uv[2], pic.uv[3], s * 0.12f * p.k,
               rgba(255, 255, 255, 1));
    return;
  }
  // The game's shield: a dark tile in a pale frame, with a gold vase-like mark.
  const Rect r{cx - s / 2, cy - s / 2, s, s * 1.06f};
  p.dl.panel(p.P(r), s * 0.08f * p.k, rgba(26, 38, 50, 0.96f), rgba(12, 18, 26, 0.96f), std::max(1.0f, 1.4f * p.k),
             rgba(214, 220, 228, 0.9f));
  p.dl.panel(p.P({cx - s * 0.2f, cy - s * 0.22f, s * 0.4f, s * 0.1f}), s * 0.03f * p.k, kGold, kGold);
  p.dl.panel(p.P({cx - s * 0.15f, cy - s * 0.1f, s * 0.3f, s * 0.34f}), s * 0.14f * p.k, kGold, kGold);
}
// Station pips: done ones filled gold, the rest outlined. Returns the width used.
float pips(const Pen& p, float x, float cy, int done, int total, float r, float step) {
  total = std::min(total, 16);
  for (int i = 0; i < total; ++i) {
    const float cx = x + r + float(i) * step;
    p.dia(cx, cy, r, i < done ? kGold : with_alpha(kGold, 0.85f));
    if (i >= done) p.dia(cx, cy, r * 0.6f, rgba(20, 22, 26, 0.95f));
  }
  return total > 0 ? 2 * r + float(total - 1) * step : 0;
}

void add_item(HudPlaced& out, const Pen& p, Rect r_pt, const HudState& s, const char* key) {
  MenuItem it;
  it.r = p.P(r_pt);
  it.id = "hud." + s.serial + "." + key;
  out.items.push_back(it);
}

// Rectangles overlap (points), with a margin.
bool hits(const Rect& a, const Rect& b, float gap = 0) {
  return a.w > 0 && b.w > 0 && a.x < b.right() + gap && b.x < a.right() + gap && a.y < b.bottom() + gap &&
         b.y < a.bottom() + gap;
}

// ---- the compass: a heading strip ----
void draw_strip(const Pen& p, Rect r, const HudCompass& c, float span) {
  const float cx = r.x + r.w / 2, half = r.w / 2 - 14;
  const float k = p.k;
  p.dl.band(p.P({r.x, r.y + 3, r.w, r.h - 6}), rgba(8, 9, 12, 0.5f), 46 * k, 46 * k, 4 * k);
  p.dl.band(p.P({r.x + 10, r.y + r.h - 4, r.w - 20, 1}), with_alpha(kGold, 0.55f), 60 * k, 60 * k);
  const float mid = r.y + r.h / 2 - 1;
  auto x_of = [&](float d) { return cx + d / (span / 2) * half; };
  auto alpha_of = [&](float d) {
    const float t = std::min(1.0f, std::fabs(d) / (span / 2));
    return 1 - t * t * t * t;
  };
  const char32_t* names[] = {U"N", U"NE", U"E", U"SE", U"S", U"SW", U"W", U"NW"};
  for (int deg = 0; deg < 360; deg += 15) {
    const float d = rel(float(deg), c.heading);
    if (std::fabs(d) > span / 2) continue;
    const float x = x_of(d), a = alpha_of(d);
    if (deg % 45 == 0) {
      const bool card = deg % 90 == 0;
      const TextStyle st = p.ts(Face::Bold, card ? 13.5f : 10.5f, 0.04f);
      const std::u32string n = names[deg / 45];
      p.text(n, st, x - 20, mid - (card ? 9.5f : 7.5f), 40, Align::Center,
             fade(deg == 0 ? kGoldText : (card ? kText : kMuted), a), 1, 0.6f * a);
    } else {
      p.seg(x, mid - 3, x, mid + 3, 1.2f, fade(rgba(230, 224, 210, 0.6f), a));
    }
  }
  // The heading: a gold notch at the top edge.
  p.dl.triangle((cx - 5) * k, (r.y + 1) * k, (cx + 5) * k, (r.y + 1) * k, cx * k, (r.y + 7) * k, kGold);
  // Markers, the tracked one last (on top) and with its distance.
  std::vector<const HudMarker*> order;
  for (const auto& mk : c.markers) order.push_back(&mk);
  std::stable_sort(order.begin(), order.end(), [](auto* a, auto* b) { return !a->tracked && b->tracked; });
  for (const HudMarker* mk : order) {
    float d = rel(mk->bearing, c.heading);
    const bool out = std::fabs(d) > span / 2 - 4;
    if (out && !mk->tracked) continue;
    d = std::clamp(d, -(span / 2 - 4), span / 2 - 4);
    const float x = x_of(d), rad = mk->tracked ? 8.5f : 6.5f;
    marker_icon(p, *mk, x, mid, rad, mk->tracked ? 1.0f : 0.9f * alpha_of(d));
    if (out) {  // clamped at the end: a chevron pointing on
      const float s = d > 0 ? 1.0f : -1.0f;
      p.seg(x + s * 12, mid - 4, x + s * 16, mid, 1.6f, kGold);
      p.seg(x + s * 16, mid, x + s * 12, mid + 4, 1.6f, kGold);
    }
    if (mk->tracked && mk->dist_m >= 0) {
      const std::u32string t = meters(mk->dist_m);
      const TextStyle st = p.ts(Face::Bold, 11.5f, 0.02f);
      const float w = p.w(t, st) + 12;
      const float px = std::clamp(x - w / 2, r.x, r.right() - w);
      const Rect pill{px, r.bottom() + 1, w, 16};
      p.dl.panel(p.P(pill), 8 * k, rgba(10, 11, 14, 0.62f), rgba(10, 11, 14, 0.62f));
      p.text(t, st, pill.x, pill.y + 1.5f, pill.w, Align::Center, kText, 1);
    }
  }
}

// ---- the tour chip: the emblem, the title, the stations as pips and done/total ----
void draw_chip(const Pen& p, Rect chip, const HudTour& t, bool lit) {
  const TextStyle tst = p.ts(Face::Bold, 15.5f), sst = p.ts(Face::Body, 12.5f, 0.02f);
  const std::u32string count = num(t.done) + U"/" + num(t.total);
  glass(p, chip, 12, lit);
  emblem(p, chip.x + 6 + 15, chip.y + chip.h / 2, 28, t.emblem);
  const float tx = chip.x + 12 + 30 + 8;
  const bool titled = !t.title.empty() && chip.w >= 150;
  if (titled) {
    p.text(t.title, tst, tx, chip.y + 5, chip.right() - tx - 10, Align::Left, kGoldText, 1);
    const int shown = std::max(0, std::min(t.total, int((chip.right() - tx - 52) / 9)));
    const float pw = pips(p, tx + 1, chip.y + 35, std::min(t.done, shown), shown, 3.6f, 9);
    p.text(count, sst, tx + pw + 8, chip.y + 27, 60, Align::Left, kMuted, 1);
  } else {
    p.text(count, tst, tx, chip.y + 6, chip.right() - tx - 6, Align::Left, kGoldText, 1);
    const int shown = std::min(t.total, std::max(0, int((chip.right() - tx - 8) / 8)));
    pips(p, tx + 1, chip.y + 35, std::min(t.done, shown), shown, 3.2f, 8);
  }
}
float chip_width(const Pen& p, const HudTour& t, float avail) {
  const TextStyle tst = p.ts(Face::Bold, 15.5f);
  const float lead = 12 + 30 + 8;
  const float compact =
      lead + std::max(p.w(num(t.done) + U"/" + num(t.total), tst), 8 * float(std::min(t.total, 10))) + 12;
  if (t.title.empty() || avail < 150) return std::min(avail, std::max(compact, 96.0f));
  const float title = lead + p.w(t.title, tst) + 14;
  const float row = lead + 9 * float(t.total) + 52;
  return std::clamp(std::max(title, row), 150.0f, avail);
}

// ---- the tour card ----
float card_height(const Pen& p, const HudTour& t, float w) {
  const float pad = 16, iw = w - 2 * pad;
  const TextLayout tl = p.lay(t.title, p.ts(Face::Bold, 21, 0, 1.12f), iw, 2);
  return pad + (t.kicker.empty() ? 0 : 18) + tl.height / p.k + 10 + 18 + 12 + 1 + 12 + 22 + 14 + 44 + pad;
}
void draw_card(const Pen& p, HudPlaced& out, Rect card, const HudTour& t, const HudState& s, float a) {
  const float pad = 16, iw = card.w - 2 * pad;
  const TextStyle kst = p.ts(Face::Bold, 11, 0.14f), hst = p.ts(Face::Bold, 21, 0, 1.12f),
                  bst = p.ts(Face::Body, 14.5f), lst = p.ts(Face::Bold, 14.5f);
  const TextLayout tl = p.lay(t.title, hst, iw, 2);
  glass(p, card, 12, false, a);
  float y = card.y + pad;
  if (!t.kicker.empty()) {
    std::u32string kk = t.kicker;
    for (auto& ch : kk)
      if (ch >= U'a' && ch <= U'z') ch -= 32;
    p.text(kk, kst, card.x + pad, y, iw, Align::Left, fade(kGold, a), 1);
    y += 18;
  }
  p.dl.text_shadowed(tl, hst, std::round((card.x + pad) * p.k), std::round(y * p.k), iw * p.k, Align::Left,
                     fade(kText, a), rgba(0, 0, 0, 0.5f * a), 0, std::max(1.0f, std::round(p.k)));
  y += tl.height / p.k + 10;
  const int shown = std::max(0, std::min(t.total, int((iw * 0.55f) / 14)));
  const float pw = pips(p, card.x + pad + 1, y + 8, std::min(t.done, shown), shown, 5, 14);
  const std::u32string count = num(t.done) + U"/" + num(t.total);
  p.text((t.objective.empty() ? std::u32string(U"Tour Stations") : t.objective) + U"  " + count, bst,
         card.x + pad + pw + 12, y, iw - pw - 12, Align::Left, fade(kMuted, a), 1);
  y += 18 + 12;
  p.dl.band(p.P({card.x + pad, y, iw, 1}), fade(rgba(201, 165, 92, 0.4f), a), 0, 40 * p.k);
  y += 1 + 12;
  // The next step.
  const bool all = t.total > 0 && t.done >= t.total;
  station(p, card.x + pad + 8, y + 10, 7, a, all);
  p.text(all ? std::u32string(U"All stations visited") : std::u32string(U"Next station"), lst, card.x + pad + 24,
         y + 1, iw - 100, Align::Left, fade(kText, a), 1);
  if (t.next_m >= 0 && !all)
    p.text(meters(t.next_m), lst, card.right() - pad - 90, y + 1, 90, Align::Right, fade(kGoldText, a), 1);
  y += 22 + 14;
  // Two actions: the map and the tour menu.
  const float bw = (iw - kGap) / 2;
  const Rect b1{card.x + pad, y, bw, 44}, b2{card.x + pad + bw + kGap, y, bw, 44};
  for (int i = 0; i < 2; ++i) {
    const Rect b = i ? b2 : b1;
    p.dl.panel(p.P(b), 10 * p.k, fade(rgba(255, 255, 255, 0.07f), a), fade(rgba(255, 255, 255, 0.03f), a),
               std::max(1.0f, p.k), fade(rgba(255, 255, 255, 0.18f), a));
    const std::u32string lab = i ? U"Tour menu" : U"Map";
    const float lw = p.w(lab, lst) + 26;
    const float lx = b.x + (b.w - lw) / 2;
    if (i) icon_tours(p, lx + 9, b.y + 22, 18, fade(kText, a));
    else icon_map(p, lx + 9, b.y + 22, 18, fade(kText, a));
    p.text(lab, lst, lx + 26, b.y + 12, lw, Align::Left, fade(kText, a), 1);
  }
  if (a > 0.5f) {  // a fading card takes no taps
    // The body first: the phone stacks items in their order, the last on top, so the buttons win.
    add_item(out, p, card, s, "card");
    add_item(out, p, b1, s, "card.map");
    add_item(out, p, b2, s, "card.tours");
  }
  out.card = p.P(card);
}

// ---- the tools tray ----
constexpr int kTools = 5;
const char* const kToolKeys[kTools] = {"t.tours", "t.ikaros", "t.photo", "t.torch", "t.meditate"};
const char32_t* const kToolLabels[kTools] = {U"Tours", U"Ikaros", U"Photo", U"Torch", U"Meditate"};
void tool_cell(const Pen& p, int i, Rect cell) {
  const float cx = cell.x + cell.w / 2, cy = cell.y + cell.h / 2 - 9;
  switch (i) {
    case 0: icon_tours(p, cx, cy, 24, kText); break;
    case 1: icon_ikaros(p, cx, cy, 28, kText); break;
    case 2: icon_photo(p, cx, cy, 24, kText, rgba(16, 18, 22, 1)); break;
    case 3: icon_torch(p, cx, cy, 24, kText); break;
    case 4: icon_meditate(p, cx, cy, 26, kText); break;
  }
  p.text(kToolLabels[i], p.ts(Face::Body, 11.5f, 0.02f), cell.x, cy + 18, cell.w, Align::Center, kMuted, 1);
}

}  // namespace

HudPhone hud_phone(const Metrics& m) {
  const float k = m.px_per_pt;
  HudPhone ph;
  const Rect s{m.safe.x / k, m.safe.y / k, m.safe.w / k, m.safe.h / k};
  ph.overlay = {s.x + kInsetX, s.y + kInsetTop, s.w - 2 * kInsetX, s.h - kInsetTop - kInsetBottom};
  const Rect& o = ph.overlay;
  ph.pause = {o.x, o.y, kBtn, kBtn};
  ph.more = {o.right() - kBtn, o.y, kBtn, kBtn};
  ph.interact = {o.right() - 56, o.bottom() - 56, 56, 56};
  // dist/touch/5059/discovery-tour.json, explore-move-landscape / explore-move-portrait.
  const float sw = m.portrait ? 280 : 300, sh = 200;
  ph.stick = {o.x, o.bottom() - sh, std::min(sw, o.w), sh};
  return ph;
}

HudPlaced draw_hud(DrawList& dl, const Metrics& m, const HudCompass& c, const HudTour& t, const HudState& s) {
  HudPlaced out;
  const Pen p{dl, m.px_per_pt};
  const HudPhone ph = hud_phone(m);
  const Rect& o = ph.overlay;
  const float W = m.frame_w / p.k;
  out.radius_px = 12 * p.k;

  // ---- the compass: tapping it opens the map ----
  Rect comp{};
  if (m.portrait) {
    comp = {ph.pause.right() + kGap, o.y + 6, ph.more.x - kGap - ph.pause.right() - kGap, 34};
  } else {
    const float w = std::clamp(o.w * 0.32f, 200.0f, 280.0f);
    comp = {W / 2 - w / 2, o.y + 6, w, 34};
  }
  // About half a degree a point: a wider field than the screen's, as the game's own compass.
  const float span = std::clamp(comp.w * 0.5f, 90.0f, 150.0f);
  draw_strip(p, comp, c, span);
  add_item(out, p, {comp.x, o.y, comp.w, 48}, s, "compass");
  out.compass = p.P(comp);

  // ---- the tools tray: its button above Interact ----
  const Rect tools{ph.interact.x + 4, ph.interact.y - kGap - kBtn, kBtn, kBtn};
  // Landscape: the cells in a row to the button's left, raised above the stick's zone if they would
  // reach it. Portrait (no room beside the zone): a column above the button.
  Rect bar{};
  const float cw = 62, ch = 64;
  if (s.tray_open && s.tools) {
    if (!m.portrait) {
      bar = {tools.x - kGap - kTools * cw - 8, tools.y + kBtn / 2 - (ch + 8) / 2, kTools * cw + 8, ch + 8};
      if (hits(bar, ph.stick, kGap)) bar.y = std::min(bar.y, ph.stick.y - kGap - bar.h);
      bar.x = std::max(bar.x, o.x);
    } else {
      bar = {o.right() - (cw + 8), tools.y - kGap - (kTools * ch + 8), cw + 8, kTools * ch + 8};
      bar.y = std::max(bar.y, o.y);
    }
  }

  // ---- the tour: a chip (tap: the card) ----
  if (t.active && s.chip) {
    Rect chip{ph.pause.right() + kGap, o.y, 0, kBtn};
    float avail = comp.x - kGap - chip.x;
    if (m.portrait) chip = {o.x, ph.pause.bottom() + kGap, 0, kBtn}, avail = o.w;
    chip.w = chip_width(p, t, avail);
    draw_chip(p, chip, t, s.card > 0.5f);
    add_item(out, p, chip, s, "tour");
    out.chip = p.P(chip);

    // ---- the card: under the chip, clear of the stick's zone and the tray ----
    if (s.card > 0.01f) {
      Rect card{o.x, chip.bottom() + kGap, m.portrait ? o.w : std::min(344.0f, o.w), 0};
      card.h = card_height(p, t, card.w);
      if (hits(card, ph.stick, kGap)) {  // landscape: beside the zone, short of the tray's button
        card.x = ph.stick.right() + kGap;
        card.w = std::max(280.0f, std::min(card.w, tools.x - kGap - card.x));
        card.h = card_height(p, t, card.w);
      }
      card.x = std::min(card.x, o.right() - card.w);
      const bool fits = !hits(card, ph.stick, kGap) && !hits(card, bar, kGap) && !hits(card, tools, kGap) &&
                        card.bottom() <= o.bottom();
      if (fits) draw_card(p, out, card, t, s, std::min(1.0f, s.card));
    }
  }

  // ---- the tray ----
  if (!s.tools) return out;
  p.dl.shadow(p.P({tools.x, tools.y + 2, tools.w, tools.h}), (kBtn / 2 + 2) * p.k, 12 * p.k, rgba(0, 0, 0, 0.45f));
  p.circle(tools.x + kBtn / 2, tools.y + kBtn / 2, kBtn / 2, rgba(20, 22, 26, 0.84f), 1.2f,
           s.tray_open ? with_alpha(kGold, 0.85f) : kEdge);
  if (s.tray_open) icon_close(p, tools.x + kBtn / 2, tools.y + kBtn / 2, 22, kText);
  else icon_tools(p, tools.x + kBtn / 2, tools.y + kBtn / 2, 24, kGoldText);
  add_item(out, p, tools, s, "tools");
  out.tray = p.P(tools);
  if (s.tray_open && bar.w > 0) {
    glass(p, bar, 14);
    for (int i = 0; i < kTools; ++i) {
      const Rect cell = m.portrait ? Rect{bar.x + 4, bar.bottom() - 4 - float(i + 1) * ch, cw, ch}
                                   : Rect{bar.x + 4 + float(i) * cw, bar.y + 4, cw, ch};
      tool_cell(p, i, cell);
      add_item(out, p, cell, s, kToolKeys[i]);
    }
    out.tray = p.P(bar);
  }
  return out;
}

}  // namespace aco::ui

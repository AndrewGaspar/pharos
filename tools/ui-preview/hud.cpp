// CPU preview of Aegis's in-world HUD (src/ui/hud), for design work without the game: draws it over
// a raw RGBA image, with the phone's own controls sketched in where the phone puts them (Pause, its
// menu, Interact and the move stick, whose zone is outlined).
// tools/ui-preview/hud builds this with the host compiler (-DUI_HOST) and converts PNGs.
//
//   hud <in.rgba> <out.rgba> <w> <h> <scene> [card 0..1] [tray 0|1] [pt_short]
//
// Scenes: before (today's phone buttons only, over the game's own HUD), hud. pt_short: the phone's
// short side in points (440: an iPhone 16 Pro Max; 393: a 15 Pro).
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "ui/hud.h"

using namespace aco::ui;

namespace {
// The phone's own controls (drawn by the phone, not Aegis): pale glass circles.
void phone_button(DrawList& dl, float k, Rect r, const char* label, const char* glyph) {
  const float rad = std::min(r.w, r.h) / 2;
  const Rect P{r.x * k, r.y * k, r.w * k, r.h * k};
  dl.panel(P, rad * k, rgba(200, 200, 205, 0.20f), rgba(160, 160, 168, 0.20f), std::max(1.0f, 1.2f * k),
           rgba(255, 255, 255, 0.42f));
  const float cx = (r.x + r.w / 2) * k, cy = (r.y + r.h / 2) * k;
  const Color w = rgba(255, 255, 255, 0.95f);
  const std::string g = glyph ? glyph : "";
  if (g == "pause") {
    dl.panel({cx - 6 * k, cy - 8 * k, 4 * k, 16 * k}, 1 * k, w, w);
    dl.panel({cx + 2 * k, cy - 8 * k, 4 * k, 16 * k}, 1 * k, w, w);
  } else if (g == "more") {
    for (int i = -1; i <= 1; ++i) dl.panel({cx + (i * 7 - 2) * k, cy - 2 * k, 4 * k, 4 * k}, 2 * k, w, w);
  } else if (g == "interact") {
    dl.panel({cx - 9 * k, cy - 9 * k, 18 * k, 18 * k}, 9 * k, {}, {}, 2 * k, w);
    dl.panel({cx - 3 * k, cy - 3 * k, 6 * k, 6 * k}, 3 * k, w, w);
  }
  if (label && *label) {
    const TextStyle st{Face::Bold, (g.empty() ? 13.0f : 10.5f) * k, 0, 1.2f};
    const TextLayout t = layout_text(utf32(label), st, r.w * k + 20 * k, 1);
    const float y = g.empty() ? cy - t.height / 2 : (r.y + r.h - 16) * k;
    dl.text(t, st, P.x - 10 * k, y, P.w + 20 * k, Align::Center, w);
  }
}
// The move stick: its zone outlined (dashes), the stick resting in the zone's corner.
void phone_stick(DrawList& dl, float k, Rect z) {
  const Color edge = rgba(255, 255, 255, 0.35f);
  for (float x = z.x; x < z.right(); x += 12) {
    dl.segment(x * k, z.y * k, std::min(x + 6, z.right()) * k, z.y * k, 0.6f * k, edge);
    dl.segment(x * k, z.bottom() * k, std::min(x + 6, z.right()) * k, z.bottom() * k, 0.6f * k, edge);
  }
  for (float y = z.y; y < z.bottom(); y += 12) {
    dl.segment(z.x * k, y * k, z.x * k, std::min(y + 6, z.bottom()) * k, 0.6f * k, edge);
    dl.segment(z.right() * k, y * k, z.right() * k, std::min(y + 6, z.bottom()) * k, 0.6f * k, edge);
  }
  const float cx = z.x + 70, cy = z.bottom() - 70;
  dl.panel({(cx - 56) * k, (cy - 56) * k, 112 * k, 112 * k}, 56 * k, rgba(200, 200, 205, 0.14f),
           rgba(160, 160, 168, 0.14f), std::max(1.0f, 1.2f * k), rgba(255, 255, 255, 0.35f));
  dl.panel({(cx - 24) * k, (cy - 24) * k, 48 * k, 48 * k}, 24 * k, rgba(230, 230, 235, 0.35f),
           rgba(200, 200, 205, 0.35f), std::max(1.0f, 1.2f * k), rgba(255, 255, 255, 0.6f));
}
bool overlaps(const Rect& a, const Rect& b) {
  return a.x < b.right() && b.x < a.right() && a.y < b.bottom() && b.y < a.bottom();
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 6) {
    fprintf(stderr, "usage: hud in.rgba out.rgba w h before|hud [card] [tray] [pt_short]\n");
    return 2;
  }
  const int W = atoi(argv[3]), H = atoi(argv[4]);
  const std::string scene = argv[5];
  const float card = argc > 6 ? float(atof(argv[6])) : 0;
  const bool tray = argc > 7 && atoi(argv[7]);
  const float pt_short = argc > 8 ? float(atof(argv[8])) : 440;
  std::ifstream in(argv[1], std::ios::binary);
  std::vector<uint8_t> img(std::istreambuf_iterator<char>(in), {});
  if (img.size() != size_t(W) * size_t(H) * 4) {
    fprintf(stderr, "image size %zu != %dx%dx4\n", img.size(), W, H);
    return 1;
  }
  const bool portrait = H > W;
  Metrics m = default_metrics(float(W), float(H), portrait, false);
  m.px_per_pt = float(portrait ? W : H) / pt_short;
  const float k = m.px_per_pt;
  // A Dynamic Island phone: the status bar and home indicator in portrait; the island's side and the
  // home indicator in landscape.
  m.safe = portrait ? Rect{0, 62 * k, float(W), float(H) - (62 + 34) * k}
                    : Rect{62 * k, 0, float(W) - 124 * k, float(H) - 21 * k};
  DrawList dl;
  const HudPhone ph = hud_phone(m);
  if (scene == "before") {
    // Today's explore layer (dist/touch/5059/discovery-tour.json, revision 24).
    const char* col[] = {"Map", "Tours", "Ikaros", "Photo mo…", "Torch"};
    for (int i = 0; i < 5; ++i) phone_button(dl, k, {ph.more.x, ph.more.y + 56 * float(i + 1), 48, 48}, col[i], nullptr);
    phone_button(dl, k, {ph.overlay.x, ph.stick.y - 12 - 48, 96, 48}, "Meditate", nullptr);
  }
  phone_stick(dl, k, ph.stick);
  phone_button(dl, k, ph.pause, nullptr, "pause");
  phone_button(dl, k, ph.more, nullptr, "more");
  phone_button(dl, k, ph.interact, nullptr, "interact");
  HudPlaced placed;
  if (scene != "before") {
    HudCompass c;
    c.heading = 20;
    c.markers = {{HudMarker::Kind::Station, 28, 26, true},
                 {HudMarker::Kind::Station, 77, 64, false},
                 {HudMarker::Kind::Guide, 318, 85, false}};
    HudTour t;
    t.active = true;
    t.title = U"The Urban Household";
    t.kicker = U"Daily Life";
    t.objective = U"Tour Stations";
    t.done = 2, t.total = 8, t.next_m = 26;
    HudState s;
    s.card = card;
    s.tray_open = tray;
    placed = draw_hud(dl, m, c, t, s);
  }
  host_render(dl, img.data(), W, H);
  std::ofstream(argv[2], std::ios::binary).write(reinterpret_cast<const char*>(img.data()), std::streamsize(img.size()));
  int small = 0, on_stick = 0, on_phone = 0;
  const Rect phone[] = {ph.pause, ph.more, ph.interact};
  for (const auto& it : placed.items) {
    const Rect r{it.r.x / k, it.r.y / k, it.r.w / k, it.r.h / k};
    if (r.w < 44 - 0.5f || r.h < 44 - 0.5f) ++small;
    if (overlaps(r, ph.stick)) ++on_stick;
    for (const Rect& b : phone) on_phone += overlaps(r, b);
  }
  printf("%s: %zu items (%d under 44 pt, %d over the stick's zone, %d over the phone's buttons)\n", scene.c_str(),
         placed.items.size(), small, on_stick, on_phone);
  for (const auto& it : placed.items)
    printf("  %s [%.0f,%.0f %.0fx%.0f]\n", it.id.c_str(), it.r.x / k, it.r.y / k, it.r.w / k, it.r.h / k);
  return (small || on_stick || on_phone) ? 3 : 0;
}

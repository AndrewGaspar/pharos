// CPU preview of Aegis's touch cards (src/ui), for working on their look without the game:
// draws the dialogue's test set over a raw RGBA image as the GPU path would. tools/ui-preview/run
// converts PNGs and builds this with the host compiler (-DUI_HOST).
//
//   preview <in.rgba> <out.rgba> <w> <h> <landscape|portrait|band> <right|left> <choices> [pt_h]
//
// pt_h: the phone's video height in points (default 393 landscape: the frame is the whole video).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "ui/cards.h"

using namespace aco::ui;

int main(int argc, char** argv) {
  if (argc < 8) {
    fprintf(stderr, "usage: preview in.rgba out.rgba w h landscape|portrait right|left choices [pt_h]\n");
    return 2;
  }
  const int W = atoi(argv[3]), H = atoi(argv[4]);
  // band: a portrait phone showing the landscape frame letterboxed (about 221 pt tall).
  const bool band = !strcmp(argv[5], "band");
  const bool portrait = band || !strcmp(argv[5], "portrait"), left = !strcmp(argv[6], "left");
  const int n = atoi(argv[7]);
  std::ifstream in(argv[1], std::ios::binary);
  std::vector<uint8_t> img(std::istreambuf_iterator<char>(in), {});
  if (img.size() != size_t(W) * size_t(H) * 4) {
    fprintf(stderr, "image size %zu != %dx%dx4\n", img.size(), W, H);
    return 1;
  }
  Metrics m = default_metrics(float(W), float(H), portrait, left);
  if (band) m.px_per_pt = float(W) / 393.0f;
  if (argc > 8) m.px_per_pt = float(H) / float(atof(argv[8]));
  // A phone's safe area in landscape: the notch side and the home indicator.
  if (band) m.safe = {0, 0, float(W), float(H)};
  else if (!portrait) m.safe = {0, 0, float(W), float(H) - 21 * m.px_per_pt};
  else m.safe = {0, 59 * m.px_per_pt, float(W), float(H) - 59 * m.px_per_pt - 34 * m.px_per_pt};
  const char* texts[] = {
      "<font face='DINPro_Bold'>I would like to begin the tour.</font>",
      "Who are you?",
      "What do you think of this place?",
      "Tell me about the philosophers who argue here, and why the Athenians listen to them for hours.",
      "Goodbye.",
      "What is the Stoa Poikile?",
  };
  const unsigned flags[] = {0x51, 0x52, 0x50, 0x50, 0x50, 0x50};
  std::vector<Card> cards;
  for (int i = 0; i < n && i < 6; ++i) {
    Card c;
    c.text = decode_ui_text(texts[i]);
    c.important = flags[i] & 1;
    c.seen = flags[i] & 2;
    c.highlighted = i == 2;
    cards.push_back(c);
  }
  Subtitle sub{U"ASPASIA", utf32("Where else could you find philosophers, merchants and politicians arguing in the same square?")};
  DrawList dl;
  const Placed p = draw_dialogue(dl, m, cards, &sub);
  host_render(dl, img.data(), W, H);
  std::ofstream(argv[2], std::ios::binary).write(reinterpret_cast<const char*>(img.data()), std::streamsize(img.size()));
  printf("px_per_pt %.3f, %zu cards", m.px_per_pt, p.cards.size());
  for (const auto& r : p.cards) printf(" [%.0f,%.0f %.0fx%.0f]", r.x, r.y, r.w, r.h);
  printf(", subtitle [%.0f,%.0f %.0fx%.0f]\n", p.subtitle.x, p.subtitle.y, p.subtitle.w, p.subtitle.h);
  return 0;
}

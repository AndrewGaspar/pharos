// CPU preview of Aegis's Learn More page for the phone (src/ui/learnmore.*), for design work
// without the game. tools/ui-preview/learnmore converts the PNGs and builds this (-DUI_HOST).
//
//   learnmore <photo.rgba> <pw> <ph> <page.txt> <out.rgba> <W> <H> <pt_per_px> <portrait|landscape>
//             <right|left> [key=value ...]
//
// page.txt: "title: …", "kicker: …", "credit: …" lines, then "---" and the body (paragraphs are
// separated by blank lines). Keys: scroll, scrollbar, transcript, audio, viewer, zoom, cx, cy, pan,
// chrome, flip (u, v or uv: the photo is stored mirrored that way), pressed (transcript|audio|photo|close|viewer_close).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

#include "ui/learnmore.h"

using namespace aco::ui;

int main(int argc, char** argv) {
  if (argc < 11) {
    fprintf(stderr, "usage: learnmore photo.rgba pw ph page.txt out.rgba W H px_per_pt portrait|landscape right|left [k=v ...]\n");
    return 2;
  }
  const int pw = atoi(argv[2]), ph = atoi(argv[3]);
  std::ifstream pin(argv[1], std::ios::binary);
  std::vector<uint8_t> photo(std::istreambuf_iterator<char>(pin), {});
  const int W = atoi(argv[6]), H = atoi(argv[7]);
  const float k = float(atof(argv[8]));
  const bool portrait = !strcmp(argv[9], "portrait"), left = !strcmp(argv[10], "left");
  LearnMorePage p;
  std::ifstream tin(argv[4]);
  std::string line, body;
  bool in_body = false;
  while (std::getline(tin, line)) {
    if (in_body) {
      body += line.empty() ? "\n" : (body.empty() || body.back() == '\n' ? "" : " ") + line;
      continue;
    }
    if (line == "---") in_body = true;
    else if (!line.compare(0, 7, "title: ")) p.title = utf32(line.substr(7));
    else if (!line.compare(0, 8, "kicker: ")) p.kicker = utf32(line.substr(8));
    else if (!line.compare(0, 8, "credit: ")) p.credit = utf32(line.substr(8));
  }
  p.body = decode_ui_text(body);
  p.photo = photo.size() == size_t(pw) * size_t(ph) * 4;
  p.photo_aspect = float(pw) / float(ph);
  LearnMoreView v;
  for (int i = 11; i < argc; ++i) {
    std::string a = argv[i];
    const size_t e = a.find('=');
    if (e == std::string::npos) continue;
    const std::string key = a.substr(0, e), val = a.substr(e + 1);
    const float f = float(atof(val.c_str()));
    if (key == "scroll") v.scroll = val == "max" ? 1e9f : f;
    else if (key == "scrollbar") v.scrollbar = f;
    else if (key == "transcript") p.transcript = f > 0;
    else if (key == "audio") p.audio = f > 0;
    else if (key == "viewer") v.viewer = f > 0;
    else if (key == "zoom") v.zoom = f;
    else if (key == "cx") v.cx = f;
    else if (key == "cy") v.cy = f;
    else if (key == "pan") v.photo_pan = f;
    else if (key == "chrome") v.chrome = f;
    else if (key == "flip") p.photo_flip_u = val.find('u') != std::string::npos, p.photo_flip_v = val.find('v') != std::string::npos;
    else if (key == "pressed")
      v.pressed = val == "transcript" ? int(LmItem::Transcript) : val == "audio" ? int(LmItem::Audio)
                : val == "photo" ? int(LmItem::Photo) : val == "close" ? int(LmItem::Close)
                : val == "viewer_close" ? int(LmItem::ViewerClose) : 0;
  }
  Metrics m;
  m.frame_w = float(W), m.frame_h = float(H), m.px_per_pt = k, m.portrait = portrait, m.left_hand = left;
  // An iPhone 16 Pro Max's safe area: the Dynamic Island and the home indicator.
  if (portrait) m.safe = {0, 62 * k, float(W), float(H) - 62 * k - 34 * k};
  else m.safe = {62 * k, 0, float(W) - 124 * k, float(H) - 21 * k};
  std::vector<uint8_t> img(size_t(W) * size_t(H) * 4, 0);
  for (size_t i = 3; i < img.size(); i += 4) img[i] = 255;
  DrawList dl;
  LearnMorePlaced out = draw_learn_more(dl, m, p, v);
  if (v.scroll >= 1e9f) {  // scroll=max: to the end
    v.scroll = out.scroll_max;
    dl.clear();
    out = draw_learn_more(dl, m, p, v);
  }
  host_render(dl, img.data(), W, H, p.photo ? photo.data() : nullptr, pw, ph);
  std::ofstream(argv[5], std::ios::binary).write(reinterpret_cast<const char*>(img.data()), std::streamsize(img.size()));
  printf("scroll_max %.0f pt, %zu items:", out.scroll_max, out.items.size());
  for (const auto& it : out.items)
    printf(" %d[%.0f,%.0f %.0fx%.0f pt]", int(it.what), it.r.x / k, it.r.y / k, it.r.w / k, it.r.h / k);
  printf("\n");
  return 0;
}

// Which view a b0/space1 block belongs to (camera::read), without a graphics card: made-up views, and with files as arguments also the views of captured frames
// (the CAMERA lines of tools/lab/probe-test's frame-N.txt; they stay out of the repository). The captured ones all have a lens that stands still, so the rule
// that compares the lenses themselves is the measure there: no view may change sides.
//   c++ -std=c++20 -O2 -Isrc tools/probe/anvil12_camera_test.cpp src/ports/anvil12_camera.cpp -o camera-test && ./camera-test [frame-1.txt ...]
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>

#include "ports/anvil12_camera.h"

using anvil12::camera::Main;
using anvil12::camera::View;
namespace {
using Block = std::vector<float>;
constexpr double fx = 1.357995, fy = 2.414214;
void put(Block& b, size_t at, const std::vector<double>& m) {
  for (size_t i = 0; i < m.size(); ++i) b[at / 4 + i] = float(m[i]);
}
std::vector<double> lens(double x, double y, double jx = .0005, double jy = -.0004, double z = 1.5e-6, double near_by = .1) { return {x, 0, jx, 0, 0, y, jy, 0, 0, 0, z, near_by, 0, 0, -1, 0}; }
std::vector<double> stands(double x, double y, double z) { return {1, 0, 0, x, 0, 0, -1, y, 0, 1, 0, z, 0, 0, 0, 1}; }
Block block(const std::vector<double>& own, const std::vector<double>& main, double x = -6268) {
  Block b(5376 / 4);
  put(b, 64, stands(x, 2315, 7)), put(b, 128, stands(-6268, 2315, 7)), put(b, 448, own), put(b, 640, main);
  return b;
}
int failed = 0;
void expect(const char* what, const Block& b, View view, double across = 0, double before = 0) {
  Main m;
  const View got = read(b.data(), b.size(), m);
  const bool good = got == view && (view != View::main || (std::abs(m.across - across) < 1e-5 && std::abs(m.across_before - before) < 1e-5));
  printf("%s: %s\n", good ? "right" : "WRONG", what), failed += !good;
}
// The rule until 0.1.0-dev.9.
View by_lens(const Block& b) {
  const float *own = b.data() + 112, *main = b.data() + 160;
  Main m;
  if (read(b.data(), b.size(), m) == View::none) return View::none;
  const auto same = [&](int i) { return std::abs(own[i] - main[i]) < 1e-3 * std::abs(main[i]); };
  return anvil12::shapes::perspective(own, true) && same(0) && same(5) ? View::main : View::other;
}
}  // namespace

int main(int count, char** files) {
  const auto now = lens(fx, fy);
  expect("the main view", block(now, now), View::main, fx, fx);
  expect("the lens glides: 1 % longer", block(lens(fx * 1.01, fy * 1.01), now), View::main, fx * 1.01, fx);
  expect("a cut to a lens 3.6 times as long", block(lens(fx * 3.6, fy * 3.6), now, -5000), View::main, fx * 3.6, fx);
  expect("the map: its lens and its near plane beside the world's", block(lens(fx / 1.26, fy / 1.26, 0, 0, 1.5e-6, 5), now, -3000), View::main, fx / 1.26, fx);
  expect("the map from far above: near 2 km, far 64.5 km", block(lens(fx / 1.26, fy / 1.26, 0, 0, .032, 2064), now, -3000), View::main, fx / 1.26, fx);
  expect("the main view with ordinary depth, as 26 captured blocks have it", block(lens(fx * 1.01, fy * 1.01, 0, 0, -1.000002, -.1), lens(fx, fy, 0, 0, -1.000002, -.1)), View::main, fx * 1.01, fx);
  expect("a reflection: the same lens, elsewhere", block(now, now, -6200), View::main, fx, fx);  // as before: it's drawn as the main view is
  const auto main_of_others = lens(fx, fy, .0005, -.0004, -1.000002, -.1);  // as captured: in their blocks the main projection counts depth the other way
  expect("a lamp's shadow map, as captured", block(lens(.36397, .36397, 0, 0, -1.09375, -.65625), main_of_others, -6271), View::other);
  expect("a square shadow map with reversed depth", block(lens(1, 1), now, -6271), View::other);
  expect("a shadow map of the picture's shape", block(lens(fx * .5, fy * .5, 0, 0, -1.09375, -.65625), now, -6271), View::other);
  expect("the same with the main projection as in shadow maps' blocks", block(lens(fx * .5, fy * .5, 0, 0, -1.09375, -.65625), main_of_others, -6271), View::other);
  expect("a picture of another shape, such as a portrait", block(lens(fy, fy), now, 5), View::other);
  expect("another shape by 1 %", block(lens(fx * 1.01, fy), now), View::other);
  expect("the sun's shadow map: no perspective", block({.02, 0, 0, 0, 0, .02, 0, 0, 0, 0, -.001, 0, 0, 0, 0, 1}, main_of_others, -6289), View::other);
  expect("no camera at all", Block(5376 / 4), View::none);

  // A block of 92 bytes with a view-projection in its first four rows, as Resynced's motion blur has it: of this frame or of the one before, and with a third row
  // that holds anything. The search by value says whose it is, and the move gives what a camera beside that one would have.
  for (const bool before : {false, true}) for (const bool odd : {false, true}) {
    Main m;
    auto turned = block(now, now);
    put(turned, 128, {std::cos(.02), std::sin(.02), 0, -6268.4, 0, 0, -1, 2315.3, -std::sin(.02), std::cos(.02), 0, 7.1, 0, 0, 0, 1});
    read(turned.data(), turned.size(), m);
    const auto& right = before ? m.right_before : m.right;
    const auto& eye = before ? m.eye_before : m.eye;
    const float* place = turned.data() + (before ? 32 : 16);
    const auto of = [&](double beside) {
      std::vector<float> b(23, 0);
      double view[3][4];
      for (int r = 0; r < 3; ++r) {
        view[r][3] = 0;
        for (int i = 0; i < 3; ++i) view[r][i] = place[i * 4 + r], view[r][3] -= view[r][i] * (eye[i] + right[i] * beside);
      }
      for (int i = 0; i < 4; ++i) b[i] = float(fx * view[0][i] + .0005 * view[2][i]), b[4 + i] = float(fy * view[1][i]), b[12 + i] = float(-view[2][i]);
      b[11] = .1f;
      if (odd) b[8] = 3, b[9] = 1, b[10] = 4;
      b[16] = 8, b[17] = .5f, b[18] = 1, b[19] = .25f, b[20] = 2;
      return b;
    };
    auto got = of(0);
    const auto want = of(.066);
    const auto fields = find(got.data(), got.size(), m, {0});
    move(got.data(), fields, m, .066);
    bool good = fields.size() == 1 && fields[0].kind == anvil12::camera::Kind::rows && fields[0].vectors == 4 && fields[0].before == before;
    for (int i = 0; i < 23; ++i) good &= (i >= 8 && i < 12) || std::abs(got[i] - want[i]) < 3e-3;
    printf("%s: the motion blur's matrix, of %s%s: %s\n", good ? "right" : "WRONG", before ? "the frame before" : "this frame", odd ? ", with anything in its third row" : "", describe(fields).c_str()), failed += !good;
  }

  std::map<std::string, unsigned> found;
  for (int i = 1; i < count; ++i) {
    std::ifstream in(files[i]);
    for (std::string line; std::getline(in, line);) {
      if (line.rfind("CAMERA", 0) || line.find("/5376 ") == line.npos) continue;
      Block b(5376 / 4);
      std::istringstream words(line);
      for (std::string w; words >> w;) {
        const auto at = w.find('@'), is = w.find('=');
        if (at == w.npos || is == w.npos) continue;
        const bool rows = w[is - 1] == 't';  // written as a row per line, as it lies in the block
        const size_t offset = std::stoul(w.substr(at + 1));
        std::istringstream numbers(w.substr(is + 1));
        std::vector<double> m;
        for (std::string n; std::getline(numbers, n, ',');) m.push_back(std::stod(n));
        if (rows && m.size() == 16 && offset + 64 <= 5376) put(b, offset, m);
      }
      Main m;
      const View a = by_lens(b), c = read(b.data(), b.size(), m);
      ++found[std::string(a == View::main ? "main" : a == View::other ? "other" : "none") + (a == c ? "" : c == View::main ? ", now MAIN" : c == View::other ? ", now OTHER" : ", now NONE")];
      failed += a != c;
      if (c == View::main && (std::abs(m.across - m.across_before) > 1e-4 || std::abs(b[122] - b[170]) > 1e-6 || std::abs(b[123] - b[171]) > 1e-6)) ++found["main, but another lens or depth beside it"];
    }
  }
  for (const auto& [what, n] : found) printf("captured: %u %s\n", n, what.c_str());
  puts(failed ? "FAILED: the camera test" : "  the camera test: all right");  // "PASSED" is the last line of the whole run alone: tools/lab/eyes-test looks for it
  return failed != 0;
}

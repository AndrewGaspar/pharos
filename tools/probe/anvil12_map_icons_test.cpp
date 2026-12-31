// What of Resynced's interface lies on the land of its map (src/ports/anvil12_map_icons.h), tried on made-up interfaces. No graphics card, no Wine: tools/lab/eyes-test.
#include <cstdio>
#include <string>

#include "ports/anvil12_map_icons.h"

using namespace anvil12::map_icons;
namespace {
constexpr float W = 1920, H = 1080;
int failed = 0;
std::string text(const Land& land) {
  std::string s;
  for (const auto& c : land) {
    for (bool b : c) s += b ? '1' : '0';
    s += ' ';
  }
  return s;
}
void is(const char* what, const std::vector<Call>& calls, const std::string& wanted) {
  const auto got = text(on_land(calls, W, H));
  if (got != wanted) ++failed, printf("FAILED: %s: %s, not %s\n", what, got.c_str(), wanted.c_str());
}
void is(const char* what, double got, double wanted) {
  if (std::abs(got - wanted) > .001) ++failed, printf("FAILED: %s: %g, not %g\n", what, got, wanted);
}
const Box whole{0, 0, W, H, .9f}, clear{0, 0, W, H, 1}, faint{1700, 500, 1720, 530, .2f}, icon{300, 300, 340, 340, 1}, half{-20, 600, 20, 640, 1}, dim{800, 200, 840, 240, .5f};
const Box ring{900, 480, 1020, 600, .8f}, text_below{920, 605, 1000, 625, .8f}, bar{-200, 1000, 2100, 1060, .9f}, key{80, 1010, 110, 1040, 1};
const Box panel{1030, 460, 1500, 620, 1}, title{1050, 480, 1300, 510, 1}, line{1050, 520, 1480, 524, .1f}, tab{1700, 40, 1800, 80, 1};
}  // namespace
int main() {
  const Call land{whole, clear, faint, faint, icon, half, dim, faint}, middle{ring, text_below}, around{bar, key};
  is("the map", {land, middle, around}, "00001111 11 00 ");
  is("the map with an info box between parts of the menu", {land, middle, {tab, panel, title, line, tab}, around}, "00001111 11 01110 00 ");
  Box left = panel;
  left.x0 = 420, left.x1 = 890;
  is("the info box at the ring's left", {land, middle, {tab, left, tab}}, "00001111 11 010 ");
  is("the map without anything on it", {{whole, clear, faint}, middle, around}, "000 11 00 ");
  is("the ring's call later", {land, around, middle}, "00001111 00 11 ");
  // What isn't the map.
  is("a spyglass: a round frame in the middle", {{whole, {200, 200, 260, 230, 1}}, {{700, 280, 1220, 800, 1}}, around}, "");
  is("a spyglass with a sight and something beside it", {{whole}, {ring, {1200, 520, 1300, 550, 1}}, around}, "");
  is("a spyglass with a sight alone", {{whole}, {ring}, around}, "");
  is("the compass and icons of play", {{{500, 20, 1400, 60, 1}, icon}, middle, around}, "");
  is("a tab of the menu without land", {{whole, tab, icon}, around, {icon, {300, 345, 340, 365, 1}}}, "");
  is("a ring that follows the mouse", {land, {{600, 480, 720, 600, .8f}, {620, 605, 700, 625, .8f}}, around}, "");
  is("a call that isn't known", {land, {}, around}, "");
  is("the first call isn't known", {{}, middle, around}, "");
  is("the ring is known and another isn't", {land, middle, {}, around}, "00001111 11  00 ");
  is("nothing", {}, "");
  // Its depth.
  std::vector<float> far_off(1000, 6000);
  is("the land's depth", depth_of_land(far_off), 6000);
  for (int i = 0; i < 850; ++i) far_off[i] = 0;
  is("mostly beyond the land", depth_of_land(far_off), 6000);
  for (int i = 0; i < 910; ++i) far_off[i] = INFINITY;
  is("nearly nothing there", depth_of_land(far_off), 0);
  std::vector<float> near_too(1000, 6000);
  for (int i = 0; i < 11; ++i) near_too[i * 50] = 5;
  is("something near", depth_of_land(near_too), 0);
  is("no picture", depth_of_land({}), 0);
  // How far: for the left eye as far as its picture, for the right one less by what it sees from beside.
  const auto s = shift_at(19, 4, 6000), near_by = shift_at(19, 4, 400), at_screen = shift_at(19, 4, 4);
  is("left", s.left, -19), is("right", s.right, 19), is("right, land 100 screens away", near_by.right, 19 - 0), is("the screen's own distance: the two cancel out", at_screen.right, -19);
  is("without a screen's distance", shift_at(0, 4, 6000).left, 0), is("without a land", shift_at(19, 4, 0).right, 0);
  if (!failed) printf("PASSED\n");
  return failed != 0;
}

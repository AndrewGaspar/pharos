#pragma once
#include <algorithm>
#include <cmath>
#include <vector>

// Which parts of Resynced's interface belong to the land of its world map, and which to the menu around it (docs/STEREO_PLAN.md, "The map"). The game doesn't
// say, so this goes by what r36's recording shows: where each element lies, how solid it is, and in which order they are drawn. Nothing else is needed, so
// tools/probe/anvil12_map_icons_test.cpp tries it without a graphics card. Whatever isn't recognised for certain stays at the screen.
namespace anvil12::map_icons {
struct Box {  // one element, in pixels of the picture
  float x0, y0, x1, y1;
  float solid;  // of its strongest corner, 0 to 1
};
using Call = std::vector<Box>;                // one draw call's elements, in their order
using Land = std::vector<std::vector<bool>>;  // for each element of each call: it lies on the land. Empty: this isn't the map

inline Land on_land(const std::vector<Call>& calls, float width, float height) {
  if (calls.size() < 2 || calls[0].empty() || !(width > 0) || !(height > 0)) return {};
  const float mid[2] = {width / 2, height / 2}, h = height;
  const auto covers = [&](const Box& b) { return b.x0 <= h * .01f && b.y0 <= h * .01f && b.x1 >= width - h * .01f && b.y1 >= height - h * .01f; };
  // The first call has the map's background, then a few faint ornaments of the menu, and from there on all that lies on the land.
  if (!covers(calls[0][0])) return {};
  // The ring stands in the middle of the picture, in a call of its own with its coordinates. Without it this is some other menu.
  size_t ring = 0;
  for (size_t c = 1; c < calls.size() && !ring; ++c) {
    const auto& call = calls[c];
    if (call.empty() || call.size() > 4) continue;
    const auto& b = call[0];
    const float wide = b.x1 - b.x0, tall = b.y1 - b.y0;
    if (!(wide > h * .05f && wide < h * .25f) || std::abs(wide - tall) > h * .003f || std::abs(b.x0 + b.x1 - width) > h * .006f || std::abs(b.y0 + b.y1 - height) > h * .006f) continue;
    // Its coordinates stand right below it. A spyglass or a sight may well have a ring in the middle, but nothing like that.
    const auto below = [&](const Box& e) {
      const float x = (e.x0 + e.x1) / 2 - mid[0], y = (e.y0 + e.y1) / 2 - mid[1];
      return std::abs(x) < h * .02f && y > tall * .3f && y < tall * .8f && e.y1 - e.y0 < tall / 2;
    };
    const auto close = [&](const Box& e) { return std::max(mid[0] - e.x0, e.x1 - mid[0]) < h * .2f && std::max(mid[1] - e.y0, e.y1 - mid[1]) < h * .2f; };
    if (std::all_of(call.begin(), call.end(), close) && std::any_of(call.begin() + 1, call.end(), below)) ring = c;
  }
  if (!ring) return {};
  Land land(calls.size());
  for (size_t c = 0; c < calls.size(); ++c) land[c].assign(calls[c].size(), c == ring);
  size_t i = 0;
  while (i < calls[0].size() && (covers(calls[0][i]) || calls[0][i].solid <= .25f)) ++i;
  for (; i < calls[0].size(); ++i) land[0][i] = true;
  // The box that explains what the ring stands on touches the ring at its left or right. Its panel is drawn first, and what belongs to it lies on it.
  const auto& r = calls[ring][0];
  for (size_t c = 1; c < calls.size(); ++c) {
    if (c == ring) continue;
    const Box* panel{};
    for (size_t k = 0; k < calls[c].size(); ++k) {
      const auto& b = calls[c][k];
      if (!panel) {
        const auto touches = [&](float gap) { return gap > h * -.03f && gap < h * .06f; };
        const bool beside = (b.x0 > mid[0] && touches(b.x0 - r.x1)) || (b.x1 < mid[0] && touches(r.x0 - b.x1));
        if (beside && b.y0 < mid[1] && b.y1 > mid[1] && b.y1 - b.y0 < h * .6f && b.x1 - b.x0 < h * .8f) panel = &b;
        land[c][k] = panel;
      } else {
        const float more = h * .03f;
        land[c][k] = b.x0 < panel->x1 + more && b.x1 > panel->x0 - more && b.y0 < panel->y1 + more && b.y1 > panel->y0 - more;
      }
    }
  }
  return land;
}
// Its depth, from places of the depth picture spread over it, in metres (not finite or 0: nothing there). 0: this isn't the map. Its camera stands thousands of metres up (5,800 to
// 10,200 in a log), and in play something is always nearer than one thousand. Beyond the drawn land, and on a loading screen, there is nothing at all.
inline float depth_of_land(std::vector<float> metres) {
  constexpr float near_by = 1000, far_off = 100000;
  const size_t all = metres.size();
  std::erase_if(metres, [](float m) { return !std::isfinite(m) || m <= 0 || m > far_off; });
  if (metres.size() * 10 < all || metres.empty()) return 0;
  if (size_t(std::count_if(metres.begin(), metres.end(), [](float m) { return m < near_by; })) * 100 > all) return 0;
  const auto middle = metres.begin() + ptrdiff_t(metres.size() / 2);
  std::nth_element(metres.begin(), middle, metres.end());
  return *middle;
}
struct Shift {  // whole pixels to the right
  int left, right;
};
// How far what lies at that depth has been moved in each eye's picture: both by the screen's distance (`by`, outwards), and the right eye's also because it stands beside the
// left one, by as much as makes the two cancel out at the screen.
inline Shift shift_at(int by, double screen, double metres) {
  if (by <= 0 || !(screen > 0) || !(metres > 0)) return {};
  return {-by, by - int(std::lround(2 * by * screen / metres))};
}
}  // namespace anvil12::map_icons

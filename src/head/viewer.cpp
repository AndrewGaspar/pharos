#include "head/viewer.h"

#include <windows.h>

#include "core/config.h"

namespace aco::head {
bool viewer_eyes(Eyes& out) {
  const HeadConfig& c = config().head;
  float at[3] = {c.at[0], c.at[1], c.at[2]};
  if (c.viewer == "sway") {
    LARGE_INTEGER now, hz;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&hz);
    const double turn = 6.283185307179586 * std::fmod(double(now.QuadPart) / double(hz.QuadPart) / std::max(c.period, .1f), 1.);
    at[0] += c.sway[0] * float(std::sin(turn));
    at[1] += c.sway[1] * float(std::sin(2 * turn));
    at[2] += c.sway[2] * float(std::cos(turn));
  } else if (c.viewer != "fixed") {
    return false;
  }
  const float half = c.ipd / 2000;
  out.left = {at[0] / 1000 - half, at[1] / 1000, at[2] / 1000};
  out.right = {at[0] / 1000 + half, at[1] / 1000, at[2] / 1000};
  out.tracking = true;
  return true;
}
}  // namespace aco::head

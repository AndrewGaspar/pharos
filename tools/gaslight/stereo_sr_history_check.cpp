#include "ports/anvil11_eye_history.h"
#include <array>
#include <cassert>
#include <cstdio>
using namespace anvil11::sr;
struct Camera { float x; };
int main() {
  std::array<EyeHistory<Camera>, 2> eyes;
  EyeStamp output;
  assert(!output.matches(0, 0) && !eyes[0].consecutive(0));
  eyes[0].attempted = 0;
  eyes[0].accept(0, 1000, {-0.032f});
  output = {0, 0};
  assert(!eyes[1].recent(0) && eyes[1].attempted == kNoFrame);
  assert(output.matches(0, 0) && !output.matches(0, 1));
  eyes[1].attempted = 0;
  eyes[1].accept(0, 1500, {0.032f});
  output = {0, 1};
  assert(!output.matches(0, 0) && output.matches(0, 1) && !output.matches(1, 1));
  assert(eyes[0].previous.x == -0.032f && eyes[1].previous.x == 0.032f);
  assert(eyes[0].evaluation_time == 1000 && eyes[1].evaluation_time == 1500);
  eyes[0].attempted = 1;
  eyes[0].accept(1, 2000, {1.0f});
  assert(eyes[0].consecutive(2) && !eyes[1].consecutive(2));
  assert(eyes[1].previous.x == 0.032f && eyes[1].evaluation_time == 1500);
  for (auto& eye : eyes) eye.reset();
  output = {};
  for (auto& eye : eyes)
    assert(!eye.consecutive(2) && !eye.recent(2) && eye.evaluation_time == 0 && eye.attempted == kNoFrame);
  assert(!output.matches(0, 1));
  puts("Independent eyes, per-eye timing and skipped frames restore safe reset; scratch rejects other eyes/ticks.");
}

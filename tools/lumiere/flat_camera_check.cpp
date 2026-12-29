// Which of a capture's b2 cameras the 3D code gives back to the game (flat_camera, src/ports/anvil11_stereo_camera.h).
// stdin, from flat_camera_check.py: per camera int32 bytes, int32 what it was used for (0 other, 1 HUD, 2 minimap), 164 floats.
#include "ports/anvil11_stereo_camera.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

int main() {
  struct { int32_t bytes, use; float b[164]; } in;
  unsigned seen[3]{}, wrong[3]{}, eyes = 0;
  while (std::fread(&in, sizeof in, 1, stdin) == 1) {
    anvil11::stereo_camera::Camera camera{};
    std::memcpy(camera.data(), in.b, unsigned(in.bytes));
    const bool flat = anvil11::stereo_camera::flat_camera(camera, unsigned(in.bytes));
    ++seen[in.use], wrong[in.use] += flat != (in.use != 0);
    // What is given back must be something no eye could use anyway.
    auto moved = camera;
    const auto size = [&](int i) { return unsigned(std::lround(1 / camera[32][i])); };
    if (flat && camera[32][0] > 0 && camera[32][1] > 0 && in.use == 2)
      eyes += anvil11::stereo_camera::reproject(moved, unsigned(in.bytes), size(0), size(1), .032f, 4);
  }
  std::printf("%u HUD, %u minimap, %u other cameras; wrong %u, %u, %u; minimaps an eye could use %u\n", seen[1], seen[2], seen[0], wrong[1], wrong[2], wrong[0], eyes);
  return !seen[2] || wrong[0] || wrong[1] || wrong[2] || eyes;
}

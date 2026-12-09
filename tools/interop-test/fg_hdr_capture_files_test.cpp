// CPU-only check for the evidence recorder. Supply a new local directory for the files.
// Build: x86_64-w64-mingw32-g++ -std=c++20 -Isrc -static fg_hdr_capture_files_test.cpp -ladvapi32
#include "ports/anvil11_hdr_fg_files.h"

#include <array>
#include <cassert>
#include <cstring>

using namespace anvil11::hdr_fg_capture;
using anvil11::hdr::HudPath;

int main(int argc, char** argv) {
  if (argc != 2) return 2;
  const std::string name = argv[1];
  const std::wstring dir(name.begin(), name.end());
  if (!CreateDirectoryW(dir.c_str(), nullptr)) return 2;
  struct Shot { Leg leg; std::string hash; };
  std::array<Shot, 7> shots{};
  Group four;
  Leg leg{12, 7, 82, 119, 0, 2, HudPath::spatial_native};
  for (unsigned i = 0; i < 5; ++i) {
    if (i) leg = {13, 7, 83, 119 + i, i == 4 ? 0u : i, 4, HudPath::spatial_native};
    assert(four.next(leg) == (i == 4 ? Decision::finish : Decision::keep));
    shots[i].leg = leg;
    four.accepted(leg);
    // Four real half-float components and a trailing padding pattern per row.
    // R=6.0, G=4.0, B=-0.25 and alpha=1.0 exercise scRGB beyond the SDR range.
    constexpr unsigned width = 16, height = 8, pitch = width * 8 + 16;
    std::array<unsigned char,pitch * height> pixels;
    pixels.fill(0xeb);
    const std::array<uint16_t,4> rgba{0x4600,0x4400,0xb400,0x3c00};
    for (unsigned y=0; y<height; ++y)
      for (unsigned x=0; x<width; ++x) std::memcpy(&pixels[y*pitch+x*8], rgba.data(), 8);
    if (!write_frame(dir, i, pixels.data(), pitch, width, height, shots[i].hash)) return 3;
  }
  if (!save_manifest(dir, four, shots)) return 4;

  for (unsigned multiplier=2; multiplier<=6; ++multiplier) {
    Group group;
    Leg first{44,5,91,900,0,3,HudPath::output_mirror};
    assert(group.next({44,5,91,899,1,3,HudPath::output_mirror})==Decision::skip);
    group.accepted(first);
    for (unsigned index=1; index<multiplier; ++index) {
      Leg g{45,5,92,900+index,index,multiplier,HudPath::output_mirror};
      assert(group.next(g)==Decision::keep);
      auto wrong=g; ++wrong.serial; assert(group.next(wrong)==Decision::reject);
      wrong=g; ++wrong.epoch; assert(group.next(wrong)==Decision::reject);
      wrong=g; ++wrong.world; assert(group.next(wrong)==Decision::reject);
      wrong=g; ++wrong.sequence; assert(group.next(wrong)==Decision::reject);
      wrong=g; --wrong.index; assert(group.next(wrong)==Decision::reject);
      wrong=g; wrong.index=0; assert(group.next(wrong)==Decision::reject);
      wrong=g; wrong.hud=HudPath::spatial_native; assert(group.next(wrong)==Decision::reject);
      wrong=g; wrong.hud=HudPath::none; assert(group.next(wrong)==Decision::reject);
      group.accepted(g);
    }
    Leg r{45,5,92,900+multiplier,0,multiplier,HudPath::output_mirror};
    assert(group.next(r)==Decision::finish);
    auto changed=r; changed.multiplier = multiplier==2 ? 3 : 2;
    assert(group.next(changed)==Decision::reject);
  }
  std::puts("Wrote a synthetic 4x FP16 evidence group. All sequence controls passed.");
  return 0;
}

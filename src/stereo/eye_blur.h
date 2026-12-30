#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace aco::eye_blur {
// [stereo] eye_size=width: passes of Origins 1.62 that blur by steps of one pixel, given as a share of the picture's
// width (docs/STEREO.md, "Half width in Origins"). With half the pixels in a row such a step covers twice as much of the
// monitor, so its sideways part is halved. Shaders by the first 8 bytes of their DXBC checksum (as in pharos.log), places from their
// reflection data; all read their constants from slot 5.
struct Pass {
  uint64_t hash;
  const char* cbuffer;  // the block's name and size: checked besides the hash
  uint32_t size;
  const char* field;    // the first step, at `offset`; one more each 16 bytes
  uint32_t offset, count;
  bool point;           // the picture is read without a filter
  uint32_t picture = 86;  // the texture that is blurred, or one of its size
  bool watch = false;     // left alone; in the lab the log says what its constants are at both widths
};
inline constexpr uint32_t slot = 5;

inline constexpr Pass passes[] = {
    // Depth of field: the radius in pixels (64 at most) times blurDir0..2.
    {0x1708b87c7db44d05ULL, "DOFCommon_cbuffer", 64, "blurDir0", 0, 3, false},
    {0x36739850a5d15169ULL, "DOFCommon_cbuffer", 64, "blurDir0", 0, 3, false},
    {0x52447a7c376ad9afULL, "DOFCommon_cbuffer", 64, "blurDir0", 0, 3, false},
    {0x989e26b4c72ce680ULL, "DOFCommon_cbuffer", 64, "blurDir0", 0, 3, false},
    {0x48fbf9f195b5131eULL, "DOFCommon_cbuffer", 64, "blurDir0", 0, 3, false},
    {0x0eeed98aee3bfc54ULL, "DOFCommon_cbuffer", 64, "blurDir0", 0, 3, false},
    // Glow.
    {0x300deee25d023b95ULL, "BloomFilterPass_cbuffer", 480, "sampleOffsets", 0, 15, true},
    {0x426bdf2879941b48ULL, "BloomFilterPass_cbuffer", 480, "sampleOffsets", 0, 15, true},
    {0x44d9de23bd2dad77ULL, "GaussianBloom7Pass_cbuffer", 224, "sampleOffsets", 0, 7, true},
    // Merges each block of pixels into one: the block is half as wide on the monitor already.
    {0xdaf8b0d83f5e0aabULL, "BloomPass_cbuffer", 64, "sampleOffsets", 32, 2, false, 86, true},
    // Not known yet what the engine writes here, or whether the pass runs at all.
    {0x11c281494ae85083ULL, "MotionBlurConsts_cbuffer", 160, "AspectRatioAndStrength", 128, 2, false, 86, true},
    {0x938d52acd2230f49ULL, "SSSBlurConsts_cbuffer", 304, "width", 0, 4, false, 99, true},
    {0xe822f157aa8199ceULL, "SSSBlurConsts_cbuffer", 304, "width", 0, 4, false, 99, true},
    {0xc3ffbd8f564eb916ULL, "SSSBlurConsts_cbuffer", 304, "width", 0, 4, false, 99, true},
    {0x0c4b5574c46cee00ULL, "SSSBlurConsts_cbuffer", 304, "width", 0, 4, false, 99, true},
    {0x08bac68d9d443be7ULL, "OutlineParams_cbuffer", 32, "UVStep", 0, 2, false, 86, true},
    {0x28c9957c45b8a26bULL, "RadialBlurPass_cbuffer", 64, "blurCenter", 0, 4, false, 86, true},
    {0x728797b3fbdce4f8ULL, "RadialBlurPass_cbuffer", 64, "blurCenter", 0, 4, false, 86, true},
    {0x74eb2a31bbf7e7cdULL, "GaussianBlur5x5Pass_cbuffer", 448, "blurWeights", 416, 2, false, 86, true},
    {0xb43860b1a93b623dULL, "GaussianBlur5x5Pass_cbuffer", 448, "sampleOffsets", 0, 6, false, 86, true},
    {0x24a4acebbe090578ULL, "GaussianBlur9x9GSPass_cbuffer", 208, "blurOffsetsVSGS", 0, 2, false, 86, true},
    {0xfe0dad80db198844ULL, "GaussianBlurNPass_cbuffer", 1312, "params", 0, 4, false, 86, true},
    {0x9cd39701b54163f6ULL, "StarFilterPass_cbuffer", 256, "sampleOffsets", 0, 4, false, 86, true},
    {0xfb08dfd89bdd7a65ULL, "StarFilterPass_cbuffer", 256, "sampleOffsets", 0, 4, false, 86, true},
    {0xf9ca1f89feabf6daULL, "FilterPass_cbuffer", 496, "sampleOffsets", 0, 4, false, 86, true},
    {0xd9d7f6286125850bULL, "CSFilterPass_cbuffer", 496, "sampleOffsets", 0, 4, false, 86, true},
    {0x1138ed0ea98ac1daULL, "CSFilterPass_cbuffer", 496, "sampleOffsets", 0, 4, false, 86, true},
    // Depth of field, the two that only work out the radius: no steps, but its focus (below).
    {0x583f483ccb64627bULL, "DOFCommon_cbuffer", 64, "blurDir0", 0, 0, false},
    {0x1da9499a90c83281ULL, "DOFCommon_cbuffer", 64, "blurDir0", 0, 0, false},
};

inline const Pass* find(uint64_t hash) {
  for (const Pass& p : passes)
    if (p.hash == hash) return &p;
  return nullptr;
}

// Whether a picture has half the pixels in a row that the view's shape (width / height) asks for. The glow goes down to a few
// pixels, and there both sides are rounded: a pixel each is let through, too.
inline bool half_as_wide(uint32_t w, uint32_t h, float aspect) {
  if (w < 1 || h < 2) return false;
  const float half = h * aspect / 2;
  return std::fabs(w - half) <= std::max(0.06f * half, 1 + aspect / 2);
}

// The engine shares its buffers between shaders. Steps are a few pixels of the picture; a camera, a colour or a position isn't.
inline bool plausible(const Pass& p, const uint8_t* block, uint32_t bytes, uint32_t w, uint32_t h) {
  if (bytes < p.offset + p.count * 16) return false;
  for (uint32_t i = 0; i < p.count; ++i) {
    float v[2];
    memcpy(v, block + p.offset + i * 16, sizeof(v));
    if (!(std::fabs(v[0]) * w <= 64 && std::fabs(v[1]) * h <= 64)) return false;  // not a number: false, too
  }
  return true;
}

// Depth of field blurs a point z metres from the camera by |a/z + b| pixels, a and b in x and y of its fourth register: sharp at
// -a/b, b pixels at infinity (static; the distance in metres is what Aegis finds its subjects by, live). The head window
// draws from another place than the game's camera, `back` metres farther away: there the subject is as much farther.
inline constexpr uint32_t focus_offset = 48;
inline bool has_focus(const Pass& p) { return !std::strcmp(p.cbuffer, "DOFCommon_cbuffer"); }
inline bool focus_of(const uint8_t* block, uint32_t bytes, float* metres) {
  float v[2];
  if (bytes < focus_offset + sizeof(v)) return false;
  memcpy(v, block + focus_offset, sizeof(v));
  *metres = std::fabs(v[1]) > 1e-6f ? -v[0] / v[1] : 0;
  return *metres > .05f && *metres < 5000;  // not a number: false, too
}
inline bool move_focus(uint8_t* block, uint32_t bytes, float back) {
  float metres, b;
  if (!focus_of(block, bytes, &metres)) return false;
  memcpy(&b, block + focus_offset + 4, sizeof(b));
  const float a = -b * std::max(metres + back, .1f);
  memcpy(block + focus_offset, &a, sizeof(a));
  return true;
}

// Halves x of every step of a block. Read without a filter, half of an odd number of pixels lies on the edge between two:
// a little less than half takes the inner one on both sides, so the glow stays in the middle.
inline bool halve(const Pass& p, uint8_t* block, uint32_t bytes) {
  if (bytes < p.offset + p.count * 16) return false;
  for (uint32_t i = 0; i < p.count; ++i) {
    float x;
    memcpy(&x, block + p.offset + i * 16, sizeof(x));
    x *= p.point ? 0.5f * (1 - 1.0f / 64) : 0.5f;
    memcpy(block + p.offset + i * 16, &x, sizeof(x));
  }
  return true;
}
}  // namespace aco::eye_blur

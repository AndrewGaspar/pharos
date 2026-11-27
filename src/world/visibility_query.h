#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "world/lodpatch.h"

namespace aco {

// Origins r42/cap-001: one 128-thread group tests up to 128 AABBs. Its
// uint results are copied to a CPU staging buffer just after the dispatch.
inline constexpr uint64_t kHzbQueryHash = 0x68e7cc98aeb34779ULL;

inline bool build_visible_hzb_query(const std::vector<uint8_t>& game, std::vector<uint8_t>& output) {
  constexpr uint8_t digest[] = {0x79,0x47,0xb3,0xae,0x98,0xcc,0xe7,0x68,
                                0xd7,0x38,0x8c,0x2b,0x8a,0xa7,0x03,0x95};
  constexpr char name[] = "HZBCommonCompute_BVComputeResults";
  constexpr size_t shex = 1396;
  constexpr size_t store = shex + 8 + 618 * sizeof(uint32_t);
  // store_structured u1.x, vThreadID.x, l(0), r0.x; ret
  constexpr uint32_t original[] = {0x080000a8, 0x0011e012, 1, 0x0002000a, 0x00004001, 0,
                                   0x0010000a, 0, 0x0100003e};
  output.clear();
  if (game.size() != 4068 || memcmp(game.data(), "DXBC", 4) ||
      memcmp(game.data() + 4, digest, sizeof(digest)) || memcmp(game.data() + 301, name, sizeof(name)) ||
      memcmp(game.data() + shex, "SHEX", 4) || memcmp(game.data() + store, original, sizeof(original))) return false;
  uint8_t computed[16];
  dxbc_checksum(game.data(), game.size(), computed);
  if (memcmp(computed, digest, sizeof(digest))) return false;
  // Preserve the thread group, bound views, dispatch count and write index.
  // Only the final result changes: the integer literal 1 means visible.
  constexpr uint32_t visible[] = {0x00004001, 1};
  output = game;
  memcpy(output.data() + store + 6 * sizeof(uint32_t), visible, sizeof(visible));
  dxbc_checksum(output.data(), output.size(), output.data() + 4);
  return true;
}

// Two optical-view passes in Origins r42. The cascaded-shadow permutation
// 9f9077fc9e64a676 is deliberately absent. The output mask is the same one
// these shaders select when the eye is within twice the cluster's radius.
inline constexpr uint64_t kGbufferClusterHash = 0xf102fd20b5eef90bULL;
inline constexpr uint64_t kPrepassClusterHash = 0xe92e8b4af208a49fULL;
inline constexpr uint64_t kTerrainClassifierHash = 0xa6f72cdac5815f4bULL;

inline bool build_full_cluster_masks(const std::vector<uint8_t>& game, std::vector<uint8_t>& output) {
  struct Signature {
    size_t length, instruction;
    uint64_t digest[2];
  };
  static constexpr Signature passes[] = {
      {16196, 15084, {kGbufferClusterHash, 0x289123dac281d41aULL}},
      {12252, 11140, {kPrepassClusterHash, 0xd91ce4610c68e7c5ULL}},
  };
  // movc r1.yz, r1.zzzz, l(0,-1,-1,0), r1.xxyx
  static constexpr uint32_t select_mask[] = {
      0x0c000037, 0x00100062, 1, 0x00100aa6, 1, 0x4002, 0, ~0U, ~0U, 0, 0x00100106, 1,
  };
  output.clear();
  for (const auto& pass : passes) {
    if (game.size() != pass.length || memcmp(game.data(), "DXBC", 4) ||
        memcmp(game.data() + 4, pass.digest, sizeof(pass.digest)) ||
        memcmp(game.data() + pass.instruction, select_mask, sizeof(select_mask))) continue;
    uint8_t digest[16];
    dxbc_checksum(game.data(), game.size(), digest);
    if (memcmp(digest, pass.digest, sizeof(digest))) return false;
    output = game;
    // Substitute the scalar true predicate at the existing near-eye select.
    // Counts, index offsets, export capacity checks and rasterization still
    // use the original code and draw state.
    constexpr uint32_t predicate[] = {0x4001, 1};
    memcpy(output.data() + pass.instruction + 3 * sizeof(uint32_t), predicate, sizeof(predicate));
    dxbc_checksum(output.data(), output.size(), output.data() + 4);
    return true;
  }
  return false;
}

inline bool build_terrain_visibility(const std::vector<uint8_t>& game, std::vector<uint8_t>& output) {
  // r42:1457. Only category zero requires passing all six b5 planes. The
  // second category already ignores this predicate. Both retain slope tests.
  constexpr uint64_t digest[] = {kTerrainClassifierHash, 0x0c0beac104268529ULL};
  constexpr size_t instruction = 12132;
  constexpr uint32_t all_planes[] = {0x07000020, 0x00100012, 3, 0x0010001a, 3, 0x4001, 6};
  output.clear();
  if (game.size() != 12912 || memcmp(game.data(), "DXBC", 4) ||
      memcmp(game.data() + 4, digest, sizeof(digest)) ||
      memcmp(game.data() + instruction, all_planes, sizeof(all_planes))) return false;
  uint8_t computed[16];
  dxbc_checksum(game.data(), game.size(), computed);
  if (memcmp(computed, digest, sizeof(digest))) return false;
  output = game;
  // ieq r3.x, r3.y, l(6) => ieq r3.x, r3.y, r3.y
  memcpy(output.data() + instruction + 5 * 4, all_planes + 3, 2 * 4);
  dxbc_checksum(output.data(), output.size(), output.data() + 4);
  return true;
}

// b5 uses 16-byte strides for scalar arrays. For each dispatched tile, both
// categories can independently emit up to three indices per input triangle.
inline bool terrain_ranges_fit(const uint32_t* params, uint32_t tiles, uint32_t indices, uint32_t args) {
  if (!tiles || tiles > 6 || args < 10 * tiles) return false;
  struct Span { uint64_t begin, end; };
  Span spans[12];
  unsigned count = 0;
  for (uint32_t i = 0; i < 2 * tiles; ++i) {
    uint64_t primitives = params[144 + 4 * (i / 2)];
    if (!primitives) continue;
    uint64_t offset = params[72 + 4 * i], end = offset + 3 * primitives;
    if (end > indices) return false;
    for (unsigned j = 0; j < count; ++j)
      if (offset < spans[j].end && spans[j].begin < end) return false;
    spans[count++] = {offset, end};
  }
  return count != 0;
}

} // namespace aco

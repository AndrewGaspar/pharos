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

} // namespace aco

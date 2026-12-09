#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace anvil11::hdr {

// Build a separate pixel shader, leaving the original tone-map draw untouched.
// The sidecar outputs the game's exposed, bloomed, vignetted linear light before
// film grain, the SDR shoulder/transfer, and creative LUTs.
bool linear_tap_shader(const void* bytecode, size_t size, std::vector<uint8_t>& sidecar);

}  // namespace anvil11::hdr

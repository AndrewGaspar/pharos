#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace aco {

// Builds the sample-frequency PS for a verified packed-MSAA particle material.
// Unsupported bytecode leaves out empty so the caller can use the game's PS.
bool particle_sample_shader(const void* bytecode, size_t length, std::vector<uint8_t>& out);

}  // namespace aco

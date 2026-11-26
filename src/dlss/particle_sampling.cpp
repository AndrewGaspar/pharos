#include "dlss/particle_sampling.h"

#include <cstring>

#include "core/d3d11_title.h"
#include "world/lodpatch.h"

namespace aco {
namespace {

struct Material {
  uint64_t hash, hash_tail;
  size_t length, shex_offset;
  unsigned first_input_word, varying_inputs;
};

// Full DXBC digests and declaration locations from the live particle shaders:
// Odyssey r14/cap-002 and Origins captures r9, r25, r27 and r33. The companion Origins shader
// 5e9af7ca3a0696c9 already uses precisely these sample interpolation modes.
constexpr Material kOdyssey[] = {
    {0x68d8235e1f0d2f57, 0x1208a47a14388670, 26636, 15672, 71, 5},
    {0x8400f74e361702eb, 0xa8198f74adc0b048, 21608, 14804, 64, 7},
    {0x8e476cd88a18ddba, 0xf4a49d350943da95, 12264, 8032, 52, 3},
    {0x8f124b6c5bdd9df8, 0xcf4b6464ba3f7086, 13624, 8476, 60, 5},
};
constexpr Material kOrigins[] = {
    {0x5fd5117176e6df28, 0x23f87db0b8272ebb, 13624, 7624, 55, 8},
    {0x8e7ca0425ce75d67, 0xfb7904c57756beaf, 10820, 6848, 40, 8},
    {0x9513aabf5c233162, 0x21ee5a8add5fc62b, 22864, 13700, 63, 4},
    {0xa3913ff4bf2639ec, 0x53ddb25ef44d34ed, 12300, 7392, 48, 5},
    {0xa7e4d5bf13ecd504, 0x37cf99fd51822e04, 11036, 7140, 44, 4},
    {0xc6e7bf62c0e7c816, 0x7fc8c2d79ee5c597, 12356, 7144, 40, 8},
    {0xcd09dc7ddb8e310d, 0x7fb205d7b2350c90, 13892, 7588, 48, 8},
    {0xe90be490fdae03d1, 0x6927918973880221, 12780, 7168, 44, 7},
};

template <class T>
T read(const uint8_t* p) {
  T value;
  std::memcpy(&value, p, sizeof(value));
  return value;
}

template <size_t N>
const Material* match(const Material (&materials)[N], const uint8_t* bytes, size_t length) {
  const uint64_t hash = read<uint64_t>(bytes + 4), tail = read<uint64_t>(bytes + 12);
  for (const auto& m : materials)
    if (length == m.length && hash == m.hash && tail == m.hash_tail) return &m;
  return nullptr;
}

void write(uint8_t* p, uint32_t value) { std::memcpy(p, &value, sizeof(value)); }

}  // namespace

bool particle_sample_shader(const void* bytecode, size_t length, std::vector<uint8_t>& out) {
  out.clear();
  const auto* bytes = static_cast<const uint8_t*>(bytecode);
  if (!bytes || length < 32 || std::memcmp(bytes, "DXBC", 4)) return false;
  const Material* m = title::origins ? match(kOrigins, bytes, length) : match(kOdyssey, bytes, length);
  if (!m || read<uint32_t>(bytes + 24) != length) return false;
  uint8_t digest[16];
  dxbc_checksum(bytes, length, digest);
  if (std::memcmp(bytes + 4, digest, sizeof(digest))) return false;

  // The table pins the exact container size and offsets. Require the original
  // ps_5_0 declarations too. SV_Position is noperspective and interpolants
  // carrying texture coordinates/particle varyings are perspective-correct.
  const uint8_t* chunk = bytes + m->shex_offset;
  const uint8_t* input = chunk + 8 + 4 * m->first_input_word;
  constexpr uint32_t position = 0x04002064;  // dcl_input_ps_siv linear noperspective
  constexpr uint32_t linear = 0x03001062;    // dcl_input_ps linear
  constexpr uint32_t flat = 0x03000862;      // dcl_input_ps constant
  if (std::memcmp(chunk, "SHEX", 4) || read<uint32_t>(chunk + 8) != 0x50 ||
      read<uint32_t>(input) != position || read<uint32_t>(input + 12) != 1) return false;
  for (unsigned i = 0; i < m->varying_inputs; ++i) {
    const auto declaration = read<uint32_t>(input + 16 + i * 12);
    if (declaration != linear && declaration != flat) return false;
  }

  out.assign(bytes, bytes + length);
  uint8_t* dst = out.data() + (input - bytes);
  write(dst, 0x04003864);  // dcl_input_ps_siv linear noperspective sample
  for (unsigned i = 0; i < m->varying_inputs; ++i) {
    uint8_t* varying = dst + 16 + i * 12;
    if (read<uint32_t>(varying) == linear)
      write(varying, 0x03003062);  // dcl_input_ps linear sample
  }
  dxbc_checksum(out.data(), out.size(), out.data() + 4);
  return true;
}

}  // namespace aco

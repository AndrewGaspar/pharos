#include "ports/anvil11_hdr_scene.h"

#include <cstring>

#include "world/lodpatch.h"

namespace anvil11::hdr {
namespace {

struct Tonemap {
  uint64_t hash, tail;
  size_t size, shex, code_bytes, vignette_end;
};

// Full DXBC checksums and SHEX offsets from the retail captures in the Anvil11 HDR
// trace inventory. Both exact programs leave pre-grain linear light in r0.xyz.
constexpr Tonemap kTonemap[] = {
    {0xcebd49b1c7b69643, 0x19c105453fb93685, 5316, 2028, 3124, 205},  // Unity
    {0x24ba79c3ea437f5b, 0x7e5ec29f6ae36632, 7664, 3032, 4468, 322},  // Syndicate
};

template <class T>
T read(const uint8_t* bytes) {
  T result;
  std::memcpy(&result, bytes, sizeof(result));
  return result;
}

void write(uint8_t* bytes, uint32_t word) { std::memcpy(bytes, &word, sizeof(word)); }

constexpr uint32_t kReturn[] = {
    0x05000036, 0x00102072, 0, 0x00100246, 0,           // mov o0.xyz, r0.xyzx
    0x05000036, 0x00102082, 0, 0x00004001, 0x3f800000,  // mov o0.w, l(1)
    0x0100003e,                                       // ret
};

}  // namespace

bool linear_tap_shader(const void* bytecode, size_t size, std::vector<uint8_t>& sidecar) {
  sidecar.clear();
  const auto* raw = static_cast<const uint8_t*>(bytecode);
  if (!raw || size < 52 || std::memcmp(raw, "DXBC", 4) || read<uint32_t>(raw + 24) != size ||
      read<uint32_t>(raw + 28) != 5)
    return false;
  const uint64_t hash = read<uint64_t>(raw + 4), tail = read<uint64_t>(raw + 12);
  const Tonemap* match = nullptr;
  for (const auto& candidate : kTonemap)
    if (hash == candidate.hash && tail == candidate.tail && size == candidate.size) match = &candidate;
  if (!match) return false;
  uint8_t digest[16];
  aco::dxbc_checksum(raw, size, digest);
  if (std::memcmp(raw + 4, digest, sizeof(digest))) return false;

  const size_t shex = match->shex;
  const size_t code = shex + 8;
  const size_t cut = code + match->vignette_end * sizeof(uint32_t);
  const size_t stat = code + match->code_bytes;
  constexpr size_t kShexOffset = 44, kStatOffset = 48;
  if (std::memcmp(raw + shex, "SHEX", 4) || std::memcmp(raw + stat, "STAT", 4) ||
      read<uint32_t>(raw + kShexOffset) != shex || read<uint32_t>(raw + kStatOffset) != stat ||
      read<uint32_t>(raw + shex + 4) != match->code_bytes || read<uint32_t>(raw + code) != 0x50 ||
      read<uint32_t>(raw + code + 4) != match->code_bytes / 4 ||
      read<uint32_t>(raw + cut) != 0x05000041)  // first grain instruction: round_ni
    return false;

  sidecar.assign(raw, raw + cut);
  sidecar.resize(cut + sizeof(kReturn));
  std::memcpy(sidecar.data() + cut, kReturn, sizeof(kReturn));
  const auto stat_offset = static_cast<uint32_t>(sidecar.size());
  const uint32_t code_bytes = stat_offset - static_cast<uint32_t>(code);
  sidecar.insert(sidecar.end(), raw + stat, raw + size);
  write(sidecar.data() + 24, static_cast<uint32_t>(sidecar.size()));
  write(sidecar.data() + kStatOffset, stat_offset);
  write(sidecar.data() + shex + 4, code_bytes);
  write(sidecar.data() + code + 4, code_bytes / 4);
  aco::dxbc_checksum(sidecar.data(), sidecar.size(), sidecar.data() + 4);
  return true;
}

}  // namespace anvil11::hdr

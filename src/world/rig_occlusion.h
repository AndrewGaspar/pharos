#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "core/log.h"

namespace aco::rig_cpu_occlusion {

inline std::atomic<unsigned> tested{}, disabled{}, already_off{}, skipped{};

template <std::size_t N>
inline bool instruction_matches(std::uintptr_t image, std::uintptr_t rva, const unsigned char (&bytes)[N]) {
  return std::memcmp(reinterpret_cast<const void*>(image + rva), bytes, N) == 0;
}

// Called only on the selected display's MainVisibilitySetup thread, after the
// native-range capture pass has validated the live view and the executable.
inline void disable_main_tests(std::uintptr_t image, std::uintptr_t view) {
  ++tested;
  static const bool supported = [image] {
    const unsigned char copy_flag[]{0x0f,0xb6,0x48,0x1c,0x88,0x8b,0x05,0x58,0,0};
    const unsigned char coarse_default[]{0x80,0xbf,0x05,0x58,0,0,0,0x48,0x89,0x6c,0x24,0x60,0x48,
                                          0x89,0x74,0x24,0x68,0xbe,1,0,0,0,0x8b,0xee,0x74,0x62};
    const unsigned char coarse_test[]{0xe8,0x05,0x7c,0xfc,0xff,0x8b,0xe8,0x83,0xf8,2,0x75,0x2a};
    const unsigned char pass_result[]{0x44,0x8b,0xcd,0x89,0x44,0x24,0x20};
    const unsigned char fine_test[]{0x41,0xf6,0x85,8,0x58,0,0,1,0x74,0x21,0x83,0xbc,0x24,
                                     0x88,0,0,0,1,0x74,0x17};
    return instruction_matches(image, 0x9639c9, copy_flag) &&
           instruction_matches(image, 0x968060, coarse_default) &&
           instruction_matches(image, 0x9680a6, coarse_test) &&
           instruction_matches(image, 0x9680f0, pass_result) &&
           instruction_matches(image, 0x94b514, fine_test);
  }();
  if (!supported) {
    ++skipped;
    return;
  }

  // CPUOcclusionSettings +0x1c is copied here during each native view setup.
  // When clear, the native cell callback uses parent classification 1. Its
  // object callback then skips the main raster test even if enabled by bit 0
  // at +0x5808. The shadow raster uses a separate flag at +0x5806.
  auto& main_test = *reinterpret_cast<unsigned char*>(view + 0x5805);
  if (main_test == 1) {
    main_test = 0;
    ++disabled;
  } else if (main_test == 0) {
    ++already_off;
  } else {
    ++skipped;
  }
}

inline void report() {
  const auto passes = tested.exchange(0);
  if (passes) {
    ACO_LOG("rig visibility: CPU occlusion passes=%u disabled=%u already_off=%u skipped=%u",
            passes, disabled.exchange(0), already_off.exchange(0), skipped.exchange(0));
  }
}

}  // namespace aco::rig_cpu_occlusion

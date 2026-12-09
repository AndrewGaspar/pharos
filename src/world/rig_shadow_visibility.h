#pragma once
#include <cstdint>

namespace aco::rig_shadow_visibility {
// Called only from the validated primary MainVisibilitySetup before dispatch.
void on_main(std::uintptr_t image, std::uintptr_t view, const float stock[6][4],
             const float envelope[6][4], bool expand);
void report();
}

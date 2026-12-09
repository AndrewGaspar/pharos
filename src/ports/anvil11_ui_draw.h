#pragma once

#include <array>
#include <cstdint>

namespace anvil11::ui_draw {

struct Shaders { uint64_t vs, ps; };

// Archived 2x MSAA UI draws from Sequence 4 gameplay and pause (aaoff-a, w16-a, pause-a).
constexpr std::array gaslight{
    Shaders{0xe14cf5786deec07aULL, 0x3bd13545c5ad9b9cULL},
    Shaders{0x22f7b9eff760b5d7ULL, 0x78dddc394cfc22c3ULL},
    Shaders{0xa0071eae59bb1b14ULL, 0xa6ddc08a0fad4b79ULL},
    Shaders{0x642bfcca2ee3a6e5ULL, 0x1f4510050a6af57fULL},
    Shaders{0xb59d1f0dea710280ULL, 0x3bd13545c5ad9b9cULL},
    Shaders{0x4f1de3d993b40239ULL, 0xa6ddc08a0fad4b79ULL},
    Shaders{0x6a9ef02651201736ULL, 0xc48f9b2bdde7f993ULL},
    Shaders{0x202d8ef357570989ULL, 0x8f54a9fc7a0e7a93ULL},
};

}  // namespace anvil11::ui_draw

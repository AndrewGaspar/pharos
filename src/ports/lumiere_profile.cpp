// Unity's passes and camera buffer for the shared SR engine (docs/LUMIERE.md, "The frame";
// measured in lab capture r13 cap-001, prologue cutscene, AntiAliasingMode=0, 1920x1080).
// The UI composite, copy and colour grade are the same shaders as Syndicate's; the linear-depth
// pass and the tonemap differ.
#include "ports/anvil11_profile.h"

namespace lumiere {
void install_desktop();  // lumiere_desktop.cpp
void window_message(unsigned msg, intptr_t* l);
void mode_shape(unsigned rw, unsigned rh, unsigned* sw, unsigned* sh);
}
namespace lumiere_game {
extern const anvil11::GameHooks kHooks;  // lumiere_game.cpp
}

namespace anvil11 {
namespace {
constexpr PassHash kPasses[] = {
    {0x72080aafa0b724ffULL, kComposite, "UI composite"},
    {0x286fe95ae4a8e233ULL, kCopy, "copy"},
    {0xe690363c39f774e6ULL, kLinearDepth, "linear depth"},
    {0xcebd49b1c7b69643ULL, kTonemap, "tonemap"},
    {0xaef3629947b07c15ULL, kGrade, "colour grade"},
    {0xe6114769e6f11784ULL, kMovie, "movie YUV conversion"},
};
// The GPU culling compute shaders that read the frustum planes in cb8 (560 bytes) and the
// occlusion camera in cb7 (272 bytes) in the layout anvil11_vert_cull.h widens (static: their
// disassembly in r116, the same hashes in r113 and r119; docs/LUMIERE.md, "Vert+").
constexpr uint64_t kCullShaders[] = {
    0xed7163eb436b94a6ULL, 0x0b699c2bcb1824e4ULL, 0x37f3ba9a42d945f3ULL, 0x63a6e9a82e5d752bULL,  // instances
    0xf9e8fb5143d0b7b6ULL, 0xb7e934b4788b3debULL, 0x4b510fd1e772f544ULL,                         // triangles
    0xb4399c59d898d1bcULL,                                                                       // occlusion only
};
// b2, 608 bytes = 38 rows, the same rows as Syndicate's 656-byte buffer: projection 10-13,
// view-projection 14-17, camera-relative view-projection 18-21, eye 22, inverse projection and
// inverse view-projection 23-30, 1/size 32, clip -> UV 33.
constexpr Profile kProfile = {kPasses, sizeof(kPasses) / sizeof(kPasses[0]),
                              {608, 10, 14, 18, 22, 23, 30, 32, 33},
                              1, DXGI_FORMAT_R8G8B8A8_UNORM, &lumiere_game::kHooks, true, lumiere::install_desktop,
                              lumiere::window_message, lumiere::mode_shape, true, true, 0x11dc3757bbff5a19ULL, 1280, 720,
                              kCullShaders, sizeof(kCullShaders) / sizeof(kCullShaders[0])};
}  // namespace
const Profile& profile() { return kProfile; }
}  // namespace anvil11

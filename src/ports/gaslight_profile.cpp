// Syndicate's passes and camera buffer for the shared SR engine (docs/GASLIGHT.md, "The frame" and
// "Camera constants"; measured in captures aaoff-a, msaa4-a, pause-a and w16-a).
#include "ports/anvil11_profile.h"

namespace gaslight_game {
extern const anvil11::GameHooks kHooks;  // gaslight_game.cpp
void install_stream_display_config();
}

namespace anvil11 {
namespace {
constexpr PassHash kPasses[] = {
    {0x72080aafa0b724ffULL, kComposite, "UI composite"},
    {0x286fe95ae4a8e233ULL, kCopy, "copy"},
    {0x7f6fde001d284fa0ULL, kLinearDepth, "linear depth"},
    {0x24ba79c3ea437f5bULL, kTonemap, "tonemap"},
    {0xaef3629947b07c15ULL, kGrade, "colour grade"},
    {0x059d6806949c811cULL, kMotionBase, "motion base"},
    {0x4dea28cc11b4b6a9ULL, kMotionFlagZ, "motion history flag Z"},
    {0xa052ac84d5e58a49ULL, kMotionFlagW, "motion history flag W"},
};
// b2, 656 bytes = 41 rows: projection 10-13, view-projection 14-17, camera-relative
// view-projection 18-21, eye 22, inverse projection and inverse view-projection 23-30, 1/size 32,
// clip -> UV 33.
constexpr Profile kProfile = {kPasses, sizeof(kPasses) / sizeof(kPasses[0]),
                              {656, 10, 14, 18, 22, 23, 30, 32, 33},
                              1, DXGI_FORMAT_R8G8B8A8_UNORM, &gaslight_game::kHooks, false,
                              gaslight_game::install_stream_display_config, nullptr,
                              nullptr, false, false, 0, 1600, 900};
}  // namespace
const Profile& profile() { return kProfile; }
}  // namespace anvil11

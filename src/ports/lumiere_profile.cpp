// Unity's passes and camera buffer for the shared SR engine (docs/LUMIERE.md, "The frame").
// Phase 0: not mapped yet. No pass is known and no buffer matches the camera layout (bytes = 0),
// so SR never jitters, takes a composite or evaluates DLSS.
#include "ports/anvil11_profile.h"

namespace anvil11 {
namespace {
constexpr PassHash kPasses[] = {
    {0, kNone, "none"},
};
constexpr Profile kProfile = {kPasses, 0, {0, 10, 14, 18, 22, 23, 30, 32, 33}, 1, DXGI_FORMAT_R8G8B8A8_UNORM};
}  // namespace
const Profile& profile() { return kProfile; }
}  // namespace anvil11

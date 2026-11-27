#pragma once

#include <cstdint>

namespace aco {
namespace rig { struct VisibilityPlan; }
// The worker owns this immutable reference until its next plan lookup.
const rig::VisibilityPlan* rig_visibility_primary_plan(uintptr_t view, uint32_t frame);
bool rig_visibility_splash_plan(uintptr_t view, uintptr_t camera, const float planes[6][4],
                               rig::VisibilityPlan& out);
// Origins lab only. Called from Present; the native graphics job owns the copied planes.
void rig_visibility_on_present();
}

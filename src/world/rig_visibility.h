#pragma once

namespace aco {
// Origins lab only. Called from Present; the native graphics job owns the copied planes.
void rig_visibility_on_present();
}

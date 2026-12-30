#pragma once

namespace aco {
// [stereo] eye_size=width, the engine's part (Origins 1.62; docs/STEREO.md, "Half width in Origins"): the main
// camera's render rect gets half its width while stereo_eye_size() says so. View, culling and the HUD stay.
void eye_width_init();   // at DLL attach: checks the code's bytes, installs both patches or neither
bool eye_width_ready();  // the patches are in: eye_size=width can be used
}  // namespace aco

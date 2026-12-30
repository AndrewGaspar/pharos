#pragma once

namespace aco {
// [stereo] eye_size=width, the engine's part (Origins 1.62; docs/STEREO.md, "Half width in Origins"): the main
// camera's render rect gets half its width while stereo_eye_size() says so. View, culling and the HUD stay.
void eye_width_init();   // at DLL attach: checks the code's bytes, installs both patches or neither
bool eye_width_ready();  // the patches are in: eye_size=width can be used

// Lab: whether the picture moves by as many pixels as the upscaler is told. The TAA jitter in the main camera's
// view-projection, in clip space; and what the upscaler reads (pixels) with the size it renders at.
void eye_width_drawn(float x, float y);
void eye_width_told(unsigned width, unsigned height, float x, float y);
}  // namespace aco

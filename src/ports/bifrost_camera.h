#pragma once
#include "dlss/upscaler.h"

namespace bifrost {
bool scene_camera_matches(const float* registers, unsigned bytes, const float* scene_camera);
// Move the active Valhalla view by metres along the camera right axis.
// The buffer is b0/space1, with four floats per register.
bool translate_camera(float* registers, unsigned bytes, const float* scene_camera, float eye_metres,
                      float convergence_metres);
// The same move for the camera that frame generation is given, which is the game's own: takes out the TAA jitter,
// then moves the current and the previous view. previous_right is the previous view's right axis (rows 10 to 12,
// first column). The projection's sideways offset is then the eye's, so the camera is marked off_axis.
void eye_camera(aco::FgCamera& camera, const float previous_right[3], float eye_metres, float convergence_metres);
}  // namespace bifrost

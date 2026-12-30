#pragma once

#include <cstdint>

namespace aco {
// [head]: the game's picture as a window in front of the viewer's eyes (docs/HEAD_WINDOW.md). Moves the
// engine's render camera and its frustum inside the job that builds them, so culling, lighting and motion
// vectors follow; the game's own camera, aim and AI never see it. Origins 1.62. Called from Present.
void head_camera_on_present();
void head_camera_init();  // the lab verb
// The game's camera, if `camera` is the copy the renderer has of it, else `camera`. While the cameras are built.
uintptr_t head_camera_original(uintptr_t camera);
}  // namespace aco

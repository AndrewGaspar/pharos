#pragma once
#include <d3d11.h>
#include "core/shaders.h"
#include "stereo/marker_label.h"

namespace aco {
void markers_init(ID3D11Device* dev);
bool panel_begin(ID3D11DeviceContext* ctx, ShaderClass shader, UINT* caption_offset);
enum class MarkerDraw { Game, Shift, RecordLogo, Measure };
// What this thread's last markers_begin made of its draw; role -1 if it gave up before the camera was asked (trace/ui_dump).
struct MarkerNote { int role = -1; MarkerGroup::Step step{}; };
MarkerNote markers_last();
MarkerDraw markers_begin(ID3D11DeviceContext* ctx, ShaderClass shader);
// After Measure and the game's draw: the same draw comes once more, and then markers_end.
MarkerDraw markers_measured(ID3D11DeviceContext* ctx);
void markers_note_aim_draw(int eye);
void markers_save_aim_depth(ID3D11DeviceContext* ctx, int eye);
void markers_reset_aim_depth();
void markers_end(ID3D11DeviceContext* ctx, MarkerDraw draw);
}  // namespace aco

#pragma once
#include <d3d11.h>

#include <atomic>

#include "core/shaders.h"
#include "stereo/markers.h"

struct IDXGISwapChain;

namespace aco {

// Lab only: the verb `uidump FRAMES [EVERY]` writes FRAMES frames, EVERY presents apart (at least 4, the default), to
// <out>\uidump\NNNN.json and NNNN.ppm: every UI draw of one frame with its shaders, textures, triangles as the game
// placed them (before a marker's shift; in 3D those of the eye drawn last) and what the markers made of it, the world
// positions of the game's markers, and the picture shown at the end of that frame. `uidump 0` stops, `uidump` alone
// tells how many are left. Once a context has drawn UI, all its draws of that frame are written, so also one whose
// shader nothing here knows.
void ui_dump_init(ID3D11Device* dev);
void ui_dump_on_present(IDXGISwapChain* sc);

extern std::atomic<bool> g_ui_dump;
inline bool ui_dumping() { return g_ui_dump.load(std::memory_order_relaxed); }
// Before the draw's own work. Returns the draw's number, or -1 if it isn't written. With *stream the caller issues the
// draw once more: it only streams its triangles out and rasterizes nothing. Then ui_dump_end.
int ui_dump_begin(ID3D11DeviceContext* ctx, const char* op, const char* args, ShaderClass c, bool* stream);
void ui_dump_end(ID3D11DeviceContext* ctx);
void ui_dump_marker(int draw, MarkerDraw result, const MarkerNote& note);

template <typename F>
int ui_dump_draw(ID3D11DeviceContext* ctx, const char* op, const char* args, ShaderClass c, F&& issue) {
  bool stream = false;
  const int draw = ui_dump_begin(ctx, op, args, c, &stream);
  if (stream) {
    issue();
    ui_dump_end(ctx);
  }
  return draw;
}

}  // namespace aco

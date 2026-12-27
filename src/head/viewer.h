#pragma once
#include <d3d11.h>
#include <dxgi.h>

#include "head/window.h"

namespace aco::head {
// The viewer's eyes now, from [head] viewer. False = no viewer: the game's own picture.
bool viewer_eyes(Eyes& out);
// The picture's width on the display in metres: OpenXR's when it says, else [head] screen_width.
float viewer_width();
// The finished picture, just before Present: [head] viewer=openxr shows it through OpenXR. `side_by_side` =
// both eyes are in it.
using PFN_GetBuffer = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, REFIID, void**);
void viewer_on_present(IDXGISwapChain* sc, PFN_GetBuffer real_get_buffer, bool side_by_side, bool nvidia);
}  // namespace aco::head

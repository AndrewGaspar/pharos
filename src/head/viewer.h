#pragma once
#include <d3d11.h>
#include <dxgi.h>

#include "head/window.h"

namespace aco::head {
// The viewer's eyes now, from [head] viewer. False = no viewer: the game's own picture.
bool viewer_eyes(Eyes& out);
// The picture's width, the nominal viewer and the comfort limits, for the display the viewer looks at.
void viewer_setup(Setup& s);
// The finished picture, just before Present: [head] viewer=openxr shows it through OpenXR. `side_by_side` =
// both eyes are in it; `wide` = each at full width.
using PFN_GetBuffer = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, REFIID, void**);
void viewer_on_present(IDXGISwapChain* sc, PFN_GetBuffer real_get_buffer, bool side_by_side, bool wide);
}  // namespace aco::head

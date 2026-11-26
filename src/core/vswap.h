#pragma once
#include <d3d11.h>
#include <dxgi.h>

namespace aco {

// A virtual swapchain size for the game (Aegis: Odyssey's dialogue in a portrait window,
// world/dialog_pan.h; docs/PORTS.md, "Dialogue in portrait").
//
// Odyssey sizes everything (render resolution, field of view, culling, UI) from its swapchain,
// which follows its window's client rectangle. While a virtual size is requested, the game is
// told its window has that size (WM_SIZE and GetClientRect, core/display.cpp), so it calls
// ResizeBuffers at it. That call doesn't reach DXGI: the real swapchain and the window keep their
// size (no real resize), the game gets a texture of ours at the virtual size from GetBuffer, and
// GetDesc reports the virtual size. At Present, Aegis blits a window-shaped crop of it (the
// window's aspect at the virtual height, `crop_x` from its left edge) into the frame that is
// presented: the real back buffer, or Frame Generation's proxy back buffer. The blit scales with a
// Catmull-Rom filter when the virtual height differs from the window's.
//
// Frame Generation pauses while the virtual size is in use: its inputs (motion, depth, camera)
// are the virtual frame's, and the presented frame is the crop.

// Requested size (0, 0 = none): the game follows at its next WM_SIZE (posted here).
void vswap_request(UINT w, UINT h);
bool vswap_active();  // the game renders at the virtual size now
// The virtual size in use and the crop's width in its pixels (0 when not active).
bool vswap_size(UINT* w, UINT* h, float* crop_w);

// Swapchain hooks (proxy.cpp). vswap_resize: the game's ResizeBuffers; true = handled here, the
// real ResizeBuffers must not run (returns S_OK to the game).
bool vswap_resize(IDXGISwapChain* sc, UINT w, UINT h, DXGI_FORMAT f);
bool vswap_get_buffer(IDXGISwapChain* sc, UINT index, REFIID riid, void** out);
void vswap_adjust_desc(IDXGISwapChain* sc, UINT* w, UINT* h);
// The real back buffer's size (the window's), whatever the game is shown.
bool vswap_real_size(IDXGISwapChain* sc, UINT* w, UINT* h);

// Present (render thread, before anything draws into the presented frame): the crop at crop_x
// (virtual pixels, clamped to the frame) into the presented frame.
void vswap_present(IDXGISwapChain* sc, float crop_x);
// The texture that is presented this frame (AddRef'd; null on failure): the target of
// vswap_present while active, else the game's back buffer. Overlays (the dialogue cards) draw here.
ID3D11Texture2D* vswap_frame(IDXGISwapChain* sc);

}  // namespace aco

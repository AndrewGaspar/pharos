#pragma once

#include <windows.h>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct IDXGISwapChain;

namespace aco {

// Stereoscopic 3D ([stereo] mode = sbs): both eyes from the same game frame.
//
// The game's frame is submitted once as usual (left eye) while the immediate-context recorder
// (stereo/record.h) keeps every call; at Present the left image is copied out, the frame is
// submitted again (right eye), and the two are composed side by side. See docs/STEREO.md.
void stereo_init(ID3D11Device* dev, ID3D11DeviceContext* imm);
using PFN_GetBuffer = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, REFIID, void**);
// Before anything else touches the back buffer; real_get_buffer = the swapchain's own GetBuffer.
void stereo_on_present(IDXGISwapChain* sc, PFN_GetBuffer real_get_buffer);
bool stereo_active();                 // side by side is running
// The Present of a frame stereo composed (Origins): generated and rendered eye pairs, in place of the
// caller's Present. False = nothing was presented (no Frame Generation, or Odyssey).
bool stereo_present_fg(IDXGISwapChain* sc, UINT sync, UINT flags, HRESULT(STDMETHODCALLTYPE* real)(IDXGISwapChain*, UINT, UINT),
                       HRESULT* hr);
bool stereo_wide(IDXGISwapChain* sc);  // sc is a 2x-wide (output = sbs) swapchain
// [stereo] eye_size, as it is in effect: only while 3D is packed into the window (hsbs), else `window`. The scene
// is drawn and upscaled to that size and stretched over the window under the UI, which stays at the window's size.
// Changes at Present only; any thread may ask.
enum class EyeSize {
  window,  // the window's size
  width,   // half its width, all of its height, with the view of the whole window (stereo/eye_width.h)
  half,    // half its width and height (dlss/render_scale.h)
};
EyeSize stereo_eye_size();
int stereo_eye();                     // 0 while the game's own submission runs, 1 during the replay

// UI the mod draws over the finished frame (Aegis's touch cards): called at Present for each eye's
// finished image (render-targetable, the game's size) before the two are composed, so it appears
// in both at the same place (screen depth). Not called for a held pair (both images kept from
// the frame before). Up to 4, drawn in registration order; adding the same one twice is a no-op.
using StereoOverlayFn = void (*)(ID3D11Device* dev, ID3D11DeviceContext* imm, ID3D11Texture2D* eye_image, int eye);
void stereo_set_overlay(StereoOverlayFn fn);

// Swapchain layout (proxy.cpp's DXGI hooks).
UINT stereo_swapchain_scale(HWND hwnd);  // width factor for a swapchain being created: 2 for output = sbs
void stereo_swapchain_created(IDXGISwapChain* sc, UINT game_w, UINT game_h);  // after a 2x creation
void stereo_swapchain_resized(IDXGISwapChain* sc, UINT game_w, UINT game_h);
void stereo_adjust_desc(IDXGISwapChain* sc, UINT* width);  // GetDesc(1): the game sees its width
// GetBuffer(0) of a 2x swapchain returns the game's one-eye back buffer; false = not ours.
bool stereo_get_buffer(IDXGISwapChain* sc, UINT index, REFIID riid, void** out, PFN_GetBuffer real);

} // namespace aco

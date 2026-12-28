#pragma once

#include <d3d11_1.h>
#include <dxgi.h>
#include <memory>

namespace anvil11::stereo {

// The full-width path copies one source texel to one output texel, including alpha.
inline void copy_full_pair(ID3D11DeviceContext* context, ID3D11Texture2D* target, UINT eye_width,
                           ID3D11Resource* left, ID3D11Resource* right, bool swapped) {
  context->CopySubresourceRegion(target, 0, 0, 0, 0, swapped ? right : left, 0, nullptr);
  context->CopySubresourceRegion(target, 0, eye_width, 0, 0, swapped ? left : right, 0, nullptr);
}

void install(ID3D11DeviceContext* immediate);
bool wants_packed_output(IDXGISwapChain* swapchain);
bool present(IDXGISwapChain* swapchain, bool wants_packed, bool hdr_carrier = false);
void end_frame();                       // after actual Present and releasing its replay recording
void resize();
void invalidate_native_eyes();
bool unjitter_ui_camera(bool right_eye);
bool observe_depth_camera(ID3D11DeviceContext* context);
// Valid only inside the outer game Present following a successful binocular pack.
// fg_colors AddRefs the two native-sized sources for the caller. wide: each eye has its own full half of the
// frame, else both are squeezed; swapped: the left eye is in the right half.
bool fg_colors(IDXGISwapChain* chain, ID3D11Texture2D** left, ID3D11Texture2D** right, bool* wide = nullptr,
               bool* swapped = nullptr);
bool compose_generated(ID3D11Texture2D* target, ID3D11Texture2D* left, ID3D11Texture2D* right);
bool packed_pair(IDXGISwapChain* chain);
void end_present();

unsigned filter_camera(ID3D11DeviceContext* context, bool scene_stage, UINT start, UINT count,
                       ID3D11Buffer* const* buffers, const UINT* first, const UINT* lengths,
                       ID3D11Buffer** output, UINT* offsets, UINT* sizes, std::shared_ptr<void>& pin);
void mapped(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, D3D11_MAP mode, const void* data);
void unmapped(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, float zoom);
void updated(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, const D3D11_BOX* box,
             const void* data, float zoom);
void camera_uploaded(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource);
struct HudDraw;
std::shared_ptr<HudDraw> begin_hud_draw(ID3D11DeviceContext* context, bool record);
void end_hud_draw(const std::shared_ptr<HudDraw>& draw, bool record);
void finish_list(ID3D11DeviceContext* context, ID3D11CommandList* list);
void before_list(ID3D11DeviceContext* context, ID3D11CommandList* list);
void drawn(ID3D11DeviceContext* context);
void after_draw(ID3D11DeviceContext* context);

}  // namespace anvil11::stereo

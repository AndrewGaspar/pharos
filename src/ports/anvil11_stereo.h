#pragma once

#include <d3d11_1.h>
#include <dxgi.h>

namespace anvil11::stereo {

void install(ID3D11DeviceContext* immediate);
bool present(IDXGISwapChain* swapchain);  // this frame already owns its physical back buffer
void resize();

unsigned filter_camera(ID3D11DeviceContext* context, bool scene_stage, UINT start, UINT count,
                       ID3D11Buffer* const* buffers, const UINT* first, const UINT* lengths,
                       ID3D11Buffer** output, UINT* offsets, UINT* sizes);
void mapped(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, D3D11_MAP mode, const void* data);
void unmapped(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource);
void updated(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, const D3D11_BOX* box,
             const void* data);
void finish_list(ID3D11DeviceContext* context, ID3D11CommandList* list);
void before_list(ID3D11DeviceContext* context, ID3D11CommandList* list);
void drawn(ID3D11DeviceContext* context);
void after_draw(ID3D11DeviceContext* context);

}  // namespace anvil11::stereo

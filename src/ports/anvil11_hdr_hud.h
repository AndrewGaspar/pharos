#pragma once

#include <cstdint>
#include <d3d11.h>

namespace anvil11::hdr::hud {

void begin_frame(ID3D11DeviceContext* context, uint64_t generation, uint64_t frame,
                 unsigned render_width, unsigned render_height, unsigned output_width, unsigned output_height);
void end_owner(ID3D11DeviceContext* context);

// Call only on a verified native HUD composite. A nonnull output owns one reference.
ID3D11ShaderResourceView* learn_composite(ID3D11DeviceContext* context, ID3D11ShaderResourceView* native,
                                         uint64_t generation, uint64_t frame);
bool still_ready(ID3D11DeviceContext* context, uint64_t generation, uint64_t frame);

using DrawAgain = void (*)(void* args);
// The optional immediate callback issues only the original indirect draw. The game draw is separate.
void before_draw(ID3D11DeviceContext* context, DrawAgain again = nullptr, void* args = nullptr);
void clear_color(ID3D11DeviceContext* context, ID3D11RenderTargetView* view, const float* color);
void clear_depth(ID3D11DeviceContext* context, ID3D11DepthStencilView* view, UINT flags, float depth, UINT8 stencil);
void foreign_write(ID3D11DeviceContext* context, ID3D11Resource* resource);
void foreign_write(ID3D11DeviceContext* context, ID3D11View* view);
void finish_deferred(ID3D11DeviceContext* context, ID3D11CommandList* list);
void execute_deferred(ID3D11DeviceContext* context, ID3D11CommandList* list);
bool observing();

}  // namespace anvil11::hdr::hud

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
// The optional immediate callback issues only the original draw. The game draw is separate.
void before_draw(ID3D11DeviceContext* context, DrawAgain again = nullptr, void* args = nullptr);
// A recording context whose target bindings reach bind_targets needs no before_draw.
bool watched_by_binds(ID3D11DeviceContext* context);
void watch_binds();
void bind_targets(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView* const* targets,
                  ID3D11DepthStencilView* depth);
void clear_color(ID3D11DeviceContext* context, ID3D11RenderTargetView* view, const float* color);
void clear_depth(ID3D11DeviceContext* context, ID3D11DepthStencilView* view, UINT flags, float depth, UINT8 stencil);
void foreign_write(ID3D11DeviceContext* context, ID3D11Resource* resource);
void foreign_write(ID3D11DeviceContext* context, ID3D11View* view);
// Any write to a buffer, or a null resource for unknown writes: the mirrored camera copy may be stale.
void buffer_written(ID3D11Resource* resource);
void finish_deferred(ID3D11DeviceContext* context, ID3D11CommandList* list);
void execute_deferred(ID3D11DeviceContext* context, ID3D11CommandList* list);
bool observing();

}  // namespace anvil11::hdr::hud

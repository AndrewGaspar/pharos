#pragma once
#include <d3d12.h>

// Looks into Mirage's interface draws, for the marker experiment in docs/FANOUS.md ("Markers at their target's depth"), and notes
// the texture bias of its samplers. Only in the lab, and only with [debug] icons=1 when the game starts.
namespace bifrost::icons {
bool on();
// The interface pass has read this image: draws into it are the interface's. Starts a new frame for this eye.
void layer(UINT64 image, UINT width, UINT height, int eye);
bool draws_into(UINT64 image, int eye);
// What the pass that writes the interface's draw arguments reads, as GPU addresses. `view`: the constants that say where
// the objects' records begin.
struct Objects {
  UINT64 count{}, view{}, records{}, batches{}, elements{};
  UINT batch_stride{}, element_stride{};
};
void objects(ID3D12GraphicsCommandList* list, const Objects& of);
// The next draw into the interface: which one it is, from 0. `slot`: its place in the argument buffer, -1 for a direct draw.
int draw(ID3D12GraphicsCommandList* list, int eye, int slot, UINT64 vs, UINT64 ps, UINT64 camera);
// How far to move draw `index` to the right, in pixels ([debug] icon_draw, icon_shift; read while the game runs).
float shift(int index, int eye);
void submitted(UINT count, ID3D12CommandList* const* lists, const float (*world_to_clip)[4]);
void sampler(float bias, const char* from);
void observe_samplers(ID3D12Device* dev);
}  // namespace bifrost::icons

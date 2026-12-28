#pragma once
#include "ports/anvil12_state.h"

// GPU time per compute pass, measured with timestamps written into the game's own command lists
// (docs/ANVIL12_VIEW.md). Built only into the anvil12-view target, off by default; the probe has none of it.
namespace anvil12::times {
extern bool g_on;                 // [times] enabled=1: set once, before the first device
extern std::atomic<int> g_phase;  // not 0: a measurement is running
enum class Work { compute, graphics, copy, structure, streamline, after };
void attach();
void begin(ID3D12CommandList* list, ID3D12PipelineState* pipeline);     // created open, or after Reset
void pipeline(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pipeline);
void targets(ID3D12GraphicsCommandList* list, const std::vector<D3D12_CPU_DESCRIPTOR_HANDLE>& views);  // draws are told apart by them
void work(ID3D12CommandList* list, Work what);                          // before it is recorded
void indirect(ID3D12GraphicsCommandList* list);                         // the pipeline says which kind
void close(ID3D12GraphicsCommandList* list);                            // before Close
void submitted(ID3D12CommandQueue* queue, UINT n, ID3D12CommandList* const* lists);  // after it was forwarded
void present();
}  // namespace anvil12::times

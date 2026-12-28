#pragma once
#include <string>

#include "ports/anvil12_rows.h"
#include "ports/anvil12_times.h"

// Where the GPU is, for the moment it never comes back (docs/ANVIL12_VIEW.md, "When it hangs"). At the end of each list the
// GPU writes a number into memory the CPU can read at any time: this list is done. In lists with one of the shaders of [steps] around=
// (or everywhere with around=all) it also writes two at each change of pass: this step has begun, and everything before it is done.
// The rows that were moved are noted on the way. Both go to a mapped file, view-steps.bin in the run folder, that survives a
// killed game. Built only into the anvil12-view target, off unless [steps] enabled=1.
namespace anvil12::steps {
extern bool g_on;  // set once, before the first device
using times::Work;
void attach();
void begin(ID3D12CommandList* list);  // created open, or after Reset
void pipeline(ID3D12CommandList* list, const Pipeline* pipeline);
void work(ID3D12CommandList* list, Work what);  // before it is recorded
void indirect(ID3D12CommandList* list);
void close(ID3D12CommandList* list);  // before Close
// Before it is forwarded, and before its rows are moved: a submission that hangs has to be known already.
void submitting(ID3D12CommandQueue* queue, UINT n, ID3D12CommandList* const* lists);
// A row about to be written into the game's memory for this thread's submission; `row` counts vec4s from the block's start.
void wrote(const rows::Rule* rule, UINT64 block, UINT row, ID3D12CommandList* list, const float* before, const float* after);
void present();
}  // namespace anvil12::steps

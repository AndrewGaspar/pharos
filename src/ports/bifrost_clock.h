#pragma once
#include <d3d12.h>
#include <wrl/client.h>

namespace bifrost {
// How far the GPU has come, in presents: the game's queue signals a fence of ours at each of the game's presents. For memory that
// lists use which the game submits itself, so that no fence of ours belongs to them.
void clock_present(ID3D12CommandQueue* game);
// What a list uses that is being recorded now, or was handed over earlier: done when the third present from here is. An engine
// submits a list at the latest a frame or two after it recorded it.
struct Moment {
  Microsoft::WRL::ComPtr<ID3D12Fence> fence;  // null: before the first present
  UINT64 value{};
  bool passed() const;
  bool elsewhere() const;  // the game presents from another queue now: this will never pass
};
Moment in_use_now();
// Gives up a texture that lists in flight may still use: it stays until its moment has passed.
void retire(Microsoft::WRL::ComPtr<ID3D12Resource>& old);
}  // namespace bifrost

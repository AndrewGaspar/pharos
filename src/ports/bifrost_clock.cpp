#include "ports/bifrost_clock.h"

#include <mutex>
#include <utility>
#include <vector>

#include "core/kept.h"
#include "core/log.h"

using Microsoft::WRL::ComPtr;
namespace bifrost {
namespace {
constexpr UINT64 ahead = 3;
std::mutex lock;
auto& queue = aco::kept<ComPtr<ID3D12CommandQueue>>();
auto &fence = aco::kept<ComPtr<ID3D12Fence>>(), &first_fence = aco::kept<ComPtr<ID3D12Fence>>();
UINT64 value{};
struct Retired {
  ComPtr<ID3D12Resource> texture;
  Moment until;
};
auto& retired = aco::kept<std::vector<Retired>>();
}  // namespace

bool Moment::passed() const {  // a lost device's fences are at the end
  if (fence) return fence->GetCompletedValue() >= value;
  std::lock_guard guard(lock);  // from before the first present: that one's fence counts
  return first_fence && first_fence->GetCompletedValue() >= value;
}
bool Moment::elsewhere() const {
  std::lock_guard guard(lock);
  return (fence ? fence : first_fence) != bifrost::fence;
}
void clock_present(ID3D12CommandQueue* game) {
  std::vector<Retired> gone;  // released after the lock
  std::lock_guard guard(lock);
  if (queue.Get() != game) {
    // Another queue says nothing about the lists of the one before. What waits for that one stays for good.
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12Fence> f;
    if (FAILED(game->GetDevice(IID_PPV_ARGS(&dev))) || FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)))) return;
    if (queue) ACO_LOG("Bifrost: the game presents from another queue");
    const bool first = !queue;
    queue = game, fence = f, value = 0;
    if (first) {
      first_fence = f;
      for (auto& r : retired) r.until = {fence, ahead};
    }
  }
  if (SUCCEEDED(queue->Signal(fence.Get(), value + 1))) ++value;
  std::erase_if(retired, [&](Retired& r) {
    if (!r.until.passed()) return false;
    gone.push_back(std::move(r));
    return true;
  });
}
Moment in_use_now() {
  std::lock_guard guard(lock);
  return {fence, value + ahead};
}
void retire(ComPtr<ID3D12Resource>& old) {
  if (!old) return;
  std::lock_guard guard(lock);
  retired.push_back({std::move(old), {fence, value + ahead}});
  old.Reset();
}
}  // namespace bifrost

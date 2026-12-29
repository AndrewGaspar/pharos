// The part of a constant block that no moving rule can change, copied for the right eye by the GPU, before the lists of the same
// submission. Resynced keeps its constants in the card's own memory: reading 2.4 MB of them back over the bus took 1.1 to 3.1 ms a frame
// (measured, r16 and r19), and only about a seventh of the bytes can hold a row that moves (counted in three captures).
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <utility>

#include "core/kept.h"
#include "core/log.h"
#include "ports/anvil12_eyes_hook.h"

namespace anvil12::eyes::tails {
namespace {
using D = ID3D12Device;
using L = ID3D12GraphicsCommandList;
using A = ID3D12CommandAllocator;
using Q = ID3D12CommandQueue;

constexpr UINT64 marks = 4096;  // more lists than are ever on their way
struct Work {
  ComPtr<A> allocator;
  ComPtr<L> list;
  UINT64 value{};  // of the fence, once it is signalled after this list; 0: not yet
};
struct Pages {  // of one buffer, a bit for each: that way neighbours are one copy, and all come in order
  Res* res{};
  std::vector<UINT64> bits;
  size_t low{~size_t{0}}, high{};
};
struct Queue {
  std::atomic<Q*> queue{};  // taken out by the thread that releases it
  D3D12_COMMAND_LIST_TYPE type{};
  ComPtr<ID3D12Fence> fence;
  UINT64 value{};
  unsigned signalled{~0u};  // in this frame
  std::vector<Work> sent, spare;
  Work now;  // being recorded
  std::vector<Pages> pages;
  UINT64 serial{};  // of the last list that was closed
  bool broken{};
};
struct All {
  std::array<Queue, queues> of;
  // The GPU copies each list's number to where the CPU can read it, as the list's last work.
  ComPtr<ID3D12Resource> numbers, seen;
  UINT64* number{};
  const volatile UINT64* reached{};
  bool failed{};
};
auto& g = aco::kept<All>();

ComPtr<ID3D12Resource> memory(D3D12_HEAP_TYPE type, UINT64 bytes, D3D12_RESOURCE_STATES state) {
  const D3D12_HEAP_PROPERTIES where{type};
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, d.Width = bytes, d.Height = d.DepthOrArraySize = d.MipLevels = 1;
  d.SampleDesc.Count = 1, d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ComPtr<ID3D12Resource> r;
  real<&D::CreateCommittedResource>(g_device.Get(), &where, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r));
  return r;
}
bool numbers() {
  if (g.reached) return true;
  if (g.failed) return false;
  g.failed = true;
  g.numbers = memory(D3D12_HEAP_TYPE_UPLOAD, queues * marks * 8, D3D12_RESOURCE_STATE_GENERIC_READ);
  g.seen = memory(D3D12_HEAP_TYPE_READBACK, queues * 8, D3D12_RESOURCE_STATE_COPY_DEST);
  void *number{}, *seen{};
  const D3D12_RANGE nothing{};
  if (!g.numbers || !g.seen || FAILED(g.numbers->Map(0, &nothing, &number)) || FAILED(g.seen->Map(0, nullptr, &seen))) return false;
  memset(seen, 0, queues * 8);
  g.failed = false, g.number = static_cast<UINT64*>(number), g.reached = static_cast<const volatile UINT64*>(seen);
  return true;
}
bool fresh(Queue& q) {
  if (q.now.list) return true;
  const UINT64 done = q.fence->GetCompletedValue();
  if (done == ~0ull) return false;  // the device is lost
  const auto end = std::find_if(q.sent.begin(), q.sent.end(), [&](const Work& w) { return !w.value || w.value > done; });
  std::move(q.sent.begin(), end, std::back_inserter(q.spare)), q.sent.erase(q.sent.begin(), end);
  if (!q.spare.empty()) {
    q.now = std::move(q.spare.back()), q.spare.pop_back();
    q.now.value = 0;
    if (SUCCEEDED(real<&A::Reset>(q.now.allocator.Get())) && SUCCEEDED(real<&L::Reset>(q.now.list.Get(), q.now.allocator.Get(), nullptr))) return true;
    return q.now = {}, false;
  }
  if (q.sent.size() > 1024) return false;
  auto* d = g_device.Get();
  if (SUCCEEDED(real<&D::CreateCommandAllocator>(d, q.type, IID_PPV_ARGS(&q.now.allocator))) &&
      SUCCEEDED(real<&D::CreateCommandList>(d, 0u, q.type, q.now.allocator.Get(), nullptr, IID_PPV_ARGS(&q.now.list))))
    return true;
  return q.now = {}, false;
}
}  // namespace

int open(Q* queue) {
  int i = 0;
  while (i < queues && g.of[i].queue != queue) ++i;
  if (i == queues) {
    for (i = 0; i < queues && g.of[i].queue; ++i) {}
    if (i == queues) return EYES_NOTE("constants on more than %d queues: the CPU copies them on the others", queues), -1;
    auto& q = g.of[i];
    if (!numbers() || (!q.fence && FAILED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&q.fence)))))
      return EYES_NOTE("no memory for the GPU's copies of constants"), -1;
    const auto type = queue->GetDesc().Type;
    if (type != q.type) q.now = {}, q.sent.clear(), q.spare.clear();  // of another kind, from a queue that is gone
    q.queue = queue, q.type = type, q.broken = false;
  }
  auto& q = g.of[i];
  if (q.broken || (q.type != D3D12_COMMAND_LIST_TYPE_DIRECT && q.type != D3D12_COMMAND_LIST_TYPE_COMPUTE)) return -1;
  // One signal a frame, after all lists of the frame before: from then on their allocators can be used again.
  if (const unsigned frame = g_frame; q.signalled != frame) {
    q.signalled = frame;
    if (std::any_of(q.sent.begin(), q.sent.end(), [](const Work& w) { return !w.value; })) {
      if (FAILED(queue->Signal(q.fence.Get(), ++q.value))) return q.broken = true, -1;
      for (auto& w : q.sent)
        if (!w.value) w.value = q.value;
    }
  }
  return q.serial + 1 - g.reached[i] < marks ? i : -1;
}
void add(int queue, Res* res, UINT64 from, UINT64 to) {
  auto& pages = g.of[queue].pages;
  auto p = std::find_if(pages.begin(), pages.end(), [&](const Pages& x) { return x.res == res; });
  if (p == pages.end()) pages.push_back({res, {}}), p = pages.end() - 1;
  const size_t end = size_t((to + page - 1) / page);
  if (p->bits.size() * 64 < end) p->bits.resize(size_t(res->size / page / 64 + 1));
  for (size_t i = size_t(from / page); i < end;) {
    const size_t word = i / 64, bit = i % 64, n = std::min(64 - bit, end - i);
    p->bits[word] |= (n == 64 ? ~0ull : (1ull << n) - 1) << bit;
    p->low = std::min(p->low, word), p->high = std::max(p->high, word + 1), i += n;
  }
}
ID3D12CommandList* close(int queue, Copied& copied) {
  auto& q = g.of[queue];
  const bool any = std::any_of(q.pages.begin(), q.pages.end(), [](const Pages& p) { return p.low < p.high; });
  if (!any) return nullptr;
  if (g_set.fault == Settings::nolist || (g_set.fault == Settings::seldom && g_frame / 16 % 2) || !fresh(q)) {
    for (auto& p : q.pages) std::fill(p.bits.begin(), p.bits.end(), 0), p.low = ~size_t{0}, p.high = 0;
    return nullptr;
  }
  auto* list = q.now.list.Get();
  std::vector<D3D12_RESOURCE_BARRIER> after;
  for (auto& p : q.pages) {
    if (p.low >= p.high) continue;
    const auto copy = [&](size_t from, size_t to) {
      const UINT64 at = UINT64(from) * page, end = std::min<UINT64>(UINT64(to) * page, p.res->size);
      if (at >= end) return;
      real<&L::CopyBufferRegion>(list, p.res->right.Get(), at, p.res->left, at, end - at);
      ++copied.runs, copied.bytes += end - at;
    };
    size_t from = 0;
    bool in = false;
    for (size_t w = p.low; w < p.high; ++w) {
      const auto bits = std::exchange(p.bits[w], 0);
      for (int i = 0; i < 64;) {
        i += std::min(64 - i, in ? std::countr_one(bits >> i) : std::countr_zero(bits >> i));
        if (i >= 64) break;
        if (in) copy(from, w * 64 + size_t(i));
        else from = w * 64 + size_t(i);
        in = !in;
      }
    }
    if (in) copy(from, p.high * 64);
    p.low = ~size_t{0}, p.high = 0;
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {p.res->right.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_GENERIC_READ};
    after.push_back(b);
  }
  real<&L::ResourceBarrier>(list, UINT(after.size()), after.data());
  // open() has seen to it that the list that last used this place has run.
  const UINT64 serial = q.serial + 1, at = UINT64(queue) * marks + serial % marks;
  g.number[at] = serial;
  real<&L::CopyBufferRegion>(list, g.seen.Get(), UINT64(queue) * 8, g.numbers.Get(), at * 8, UINT64{8});
  if (FAILED(real<&L::Close>(list))) return q.broken = true, q.now = {}, nullptr;
  q.serial = serial;
  q.sent.push_back(std::exchange(q.now, {}));
  return list;
}
UINT64 serial(int queue) { return g.of[queue].serial; }
bool done(int queue, UINT64 serial) { return !serial || (g.reached && g.reached[queue] >= serial); }
void gone(Q* queue) {
  for (auto& q : g.of)
    if (q.queue == queue) q.queue = nullptr;
}
void forget() {
  for (auto& q : g.of) q.pages.clear(), q.now = {}, q.sent.clear(), q.spare.clear();
}
}  // namespace anvil12::eyes::tails

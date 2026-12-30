// One simulation of particles for both eyes (docs/STEREO_PLAN.md, "White splashes in the right eye"). Resynced's splashes are born where a compute
// shader finds something in the camera's depth, by a camera block that no rule moves. Repeated with the right eye's depth it gives other splashes in
// other places. With [eyes] share=splashes the right list leaves these passes out, and its buffers get what the left ones hold after them.
//
// share=plants does the same for the plants on the ground, for another reason. They are laid out in clusters, each in a slot of a large buffer, from a list
// of free slots on the card: who comes first gets the first one. The CPU reads back which slot a cluster got, draws by that number and gives the slot
// back by it, but it only ever reads the left eye's. If the right eye hands its slots out in another order, those numbers are wrong there.
//
// Which passes these are, and where they write, says the list of rows ("watch particles <digest> u0/space5,u0/space3"). A pass is left out only if
// every place it writes to is a buffer that has a copy for the right eye. Else it runs for both eyes, as without this.
//
// The copy goes through a buffer of ours: the left list fills it right after the last pass, before anything can reuse or change what the passes have
// written, and the right list, which the GPU runs next, takes it from there at the same point. So neither list names the other eye's buffers, and it
// doesn't matter what else the right list did with its own before, such as clearing them. Both copies are recorded by the same call: nothing depends
// on what other threads record meanwhile.
#include <algorithm>

#include "core/kept.h"
#include "core/log.h"
#include "ports/anvil12_eyes_hook.h"

namespace anvil12::eyes::particles {
namespace {
using L = ID3D12GraphicsCommandList;
constexpr UINT64 most = 256ull << 20, grain = 16ull << 20;  // Resynced's splashes take 129 MB: 134,217,728 bytes of particles, the rest are small. Its plants' table has 209,780,736
struct Kind {  // [0] the splashes, [1] the plants
  std::atomic<bool> on{}, refused{};
  std::atomic<ID3D12CommandQueue*> queue{};
  std::atomic<UINT64> once{}, copies{}, bytes{};
  std::atomic<unsigned> frame{~0u}, frames{};  // in how many frames something was copied
} g_kinds[2];
const char* name(bool plants) { return plants ? "the plants' layout" : "the simulation"; }
// How long the plants' copies take on the card: four stamps for each, before and after on either list. Overwritten in turn, read now and then.
constexpr UINT timed = 64;
struct Clock {
  ComPtr<ID3D12QueryHeap> heap;
  ComPtr<ID3D12Resource> buffer;
  const UINT64* values{};
};
auto& g_clock = aco::kept<Clock>();
std::once_flag g_clock_made;
std::atomic<UINT> g_timed{};
std::atomic<UINT64> g_hz{};
bool clock_ready() {
  std::call_once(g_clock_made, [] {
    auto& c = g_clock;
    const D3D12_QUERY_HEAP_DESC q{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, timed * 4, 0};
    const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC b{};
    b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, b.Width = timed * 32, b.Height = b.DepthOrArraySize = b.MipLevels = 1, b.SampleDesc.Count = 1, b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* mapped{};
    if (SUCCEEDED(real<&ID3D12Device::CreateQueryHeap>(g_device.Get(), &q, IID_PPV_ARGS(&c.heap))) &&
        SUCCEEDED(real<&ID3D12Device::CreateCommittedResource>(g_device.Get(), &where, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&c.buffer))) &&
        SUCCEEDED(c.buffer->Map(0, nullptr, &mapped)))
      c.values = static_cast<const UINT64*>(mapped);
  });
  return g_clock.values;
}
void stamp(L* list, UINT i) {
  real<&L::EndQuery>(list, g_clock.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i);
  real<&L::ResolveQueryData>(list, g_clock.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i, 1u, g_clock.buffer.Get(), UINT64(i) * 8);
}
std::mutex g_lock;
auto& g_room = aco::kept<ComPtr<ID3D12Resource>>();

UINT bytes_of(DXGI_FORMAT f) {  // of the formats that such buffers have
  switch (f) {
    case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R16G16_FLOAT: return 4;
    case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R16G16B16A16_FLOAT: return 8;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT: return 16;
    default: return 0;
  }
}
bool own(const Res* r) { return r && r->va && r->writable && r->written && r->right && !r->cpu && !r->upload && !r->gone; }
Range range_of(const View& v) {  // res = null: not a buffer that can be copied
  if (v.kind != View::uav || !v.described || v.counter || v.u.ViewDimension != D3D12_UAV_DIMENSION_BUFFER || !own(v.res)) return {};
  const auto& b = v.u.Buffer;
  const UINT64 size = b.StructureByteStride ? b.StructureByteStride : bytes_of(v.u.Format), from = b.FirstElement * size;
  if (!size || !b.NumElements || from >= v.res->size) return {};
  return {v.res, from, std::min(from + b.NumElements * size, v.res->size)};
}
Range range_at(const Descriptors& heap, UINT64 at) {
  if (!heap.live || at >= heap.constants.size()) return {};
  const auto c = heap.constants[at];
  return c.view ? range_of(*reinterpret_cast<const View*>(c.va)) : Range{};
}
Shared::Seen find(const rows::Slot& slot, const Root& root, const std::vector<UINT64>& values) {
  for (size_t i = 0; i < root.params.size() && i < values.size(); ++i) {
    const auto& p = root.params[i];
    if (!values[i]) continue;
    if (p.type == D3D12_ROOT_PARAMETER_TYPE_UAV && p.base == slot.base && p.space == slot.space) {
      auto* r = res_at(values[i]);
      return {nullptr, 0, own(r) ? Range{r, values[i] - r->va, r->size} : Range{}};
    }
    for (const auto& w : p.writes)
      if (w.space == slot.space && slot.base >= w.base && slot.base - w.base < w.count) {
        const auto* h = heap_at_gpu(values[i]);
        if (!h) return {};
        const UINT64 at = (values[i] - h->gpu) / h->step + w.offset + (slot.base - w.base);
        return {h, at, range_at(*h, at)};
      }
  }
  return {};
}
UINT64 total(const std::vector<Range>& ranges) {
  UINT64 n = 0;
  for (const auto& r : ranges) n += (r.to - r.from + 255) & ~255ull;
  return n;
}
ComPtr<ID3D12Resource> room_for(UINT64 bytes) {
  std::lock_guard guard(g_lock);
  if (g_room && g_room->GetDesc().Width >= bytes) return g_room;
  const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, d.Width = (bytes + grain - 1) / grain * grain, d.Height = d.DepthOrArraySize = d.MipLevels = 1;
  d.SampleDesc.Count = 1, d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ComPtr<ID3D12Resource> made;
  if (FAILED(real<&ID3D12Device::CreateCommittedResource>(g_device.Get(), &where, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&made)))) return nullptr;
  ACO_LOG("eyes: %llu MB on the card to share what runs once", (unsigned long long)(d.Width >> 20));
  return g_room = made;
}
// Any doubt ends it for this run: from the next pass on both eyes simulate again.
bool refuse(bool plants, const char* why) {
  if (!g_kinds[plants].refused.exchange(true)) ACO_LOG("eyes: %s is no longer shared, because %s", name(plants), why);
  return false;
}
}  // namespace

void turn(const std::string& share) {
  for (const bool plants : {false, true}) {
    auto& k = g_kinds[plants];
    const bool now = share.find(plants ? "plants" : "splashes") != share.npos;
    if (k.on.exchange(now) == now) continue;
    k.refused = false, k.queue = nullptr;
    ACO_LOG("eyes: %s %s", plants ? "plants are laid out" : "splashes are simulated", now ? "once, for both eyes" : "for each eye");
  }
}
bool on(bool plants) { return g_kinds[plants].on.load(std::memory_order_relaxed) && !g_kinds[plants].refused.load(std::memory_order_relaxed); }

bool take(Shared& s, const Pipeline& pipeline, const Root& root, const std::vector<UINT64>& values) {
  const bool plants = pipeline.once.plants;
  auto ranges = s.pending;
  std::vector<Shared::Seen> seen;
  for (const auto& slot : pipeline.once.writes) {
    const auto found = find(slot, root, values);
    if (!found.range.res) return EYES_NOTE("a pass of %s (%s) writes to u%u/space%u, which is no buffer with a copy: it runs for both eyes", name(plants), pipeline.shaders.c_str(), slot.base, slot.space), false;
    seen.push_back(found), seen.back().plants = plants;
    const auto same = std::find_if(ranges.begin(), ranges.end(), [&](const Range& r) { return r.res == found.range.res; });
    if (same == ranges.end()) ranges.push_back(found.range);
    else same->from = std::min(same->from, found.range.from), same->to = std::max(same->to, found.range.to);
  }
  const UINT64 bytes = total(ranges);
  if (bytes > most) return EYES_NOTE("%s writes to %llu MB: too much to copy, it runs for both eyes", name(plants), (unsigned long long)(bytes >> 20)), false;
  auto room = room_for(bytes);
  if (!room) return EYES_NOTE("no memory to share %s: it runs for both eyes", name(plants)), false;
  s.pending = std::move(ranges), s.room = std::move(room), s.plants = plants;
  s.seen.insert(s.seen.end(), seen.begin(), seen.end());
  ++g_kinds[plants].once;
  return true;
}
void same_for_both(const Pipeline& pipeline, const Root& root, const std::vector<UINT64>& values) {
  for (const auto& slot : pipeline.same)
    if (const auto found = find(slot, root, values); found.range.res && !found.range.res->same.exchange(true))
      ACO_LOG("eyes: a buffer of %llu bytes is the same for both eyes: what is filled from it stays shared", (unsigned long long)found.range.res->size);
}
bool touched(const Shared& s, UINT n, const D3D12_RESOURCE_BARRIER* b) {
  if (s.pending.empty()) return false;
  return std::any_of(b, b + n, [&](const D3D12_RESOURCE_BARRIER& x) {
    if (x.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) return false;
    if (x.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) return true;  // what shares memory with a buffer may take it over
    return std::any_of(s.pending.begin(), s.pending.end(), [&](const Range& r) { return r.res->left == x.Transition.pResource; });
  });
}
void settle(Shared& s, L* left, L* right) {
  constexpr auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, from = D3D12_RESOURCE_STATE_COPY_SOURCE, to = D3D12_RESOURCE_STATE_COPY_DEST, common = D3D12_RESOURCE_STATE_COMMON;
  std::vector<D3D12_RESOURCE_BARRIER> barriers;
  const auto change = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    auto& x = barriers.emplace_back();
    x.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
  };
  const auto send = [&](L* list) { real<&L::ResourceBarrier>(list, UINT(barriers.size()), barriers.data()), barriers.clear(); };
  auto& kind = g_kinds[s.plants];
  const bool times = s.plants && clock_ready();
  const UINT turn = times ? g_timed++ % timed * 4 : 0;
  // The passes have just written them, so the left buffers are in that state. The right ones have had the game's barriers too.
  for (const bool second : {false, true}) {
    auto* list = second ? right : left;
    const auto here = second ? to : from, ours = second ? from : to;
    const auto all = [&](bool back) {
      for (const auto& r : s.pending) change(second ? r.res->right.Get() : r.res->left, back ? here : uav, back ? uav : here);
      change(s.room.Get(), back ? ours : common, back ? common : ours), send(list);
    };
    if (times) stamp(list, turn + second * 2);
    all(false);
    UINT64 at = 0;
    for (const auto& r : s.pending) {
      const UINT64 n = r.to - r.from;
      if (second) real<&L::CopyBufferRegion>(list, r.res->right.Get(), r.from, s.room.Get(), at, n);
      else real<&L::CopyBufferRegion>(list, s.room.Get(), at, r.res->left, r.from, n), kind.bytes += n;
      at += (n + 255) & ~255ull;
    }
    all(true);
    if (times) stamp(list, turn + second * 2 + 1);
  }
  ++kind.copies;
  if (const unsigned now = g_frame; kind.frame.exchange(now) != now) ++kind.frames;
  s.pending.clear();
}
// A game may write descriptors until the list is submitted. If one isn't what it was when the pass was recorded, the wrong buffer was copied.
void check(ID3D12CommandQueue* queue, const Shared& s) {
  if (UINT64 hz{}; !g_hz && SUCCEEDED(queue->GetTimestampFrequency(&hz))) g_hz = hz;
  for (const bool plants : {false, true}) {
    if (std::none_of(s.seen.begin(), s.seen.end(), [&](const auto& x) { return x.plants == plants; })) continue;
    ID3D12CommandQueue* first{};
    if (!g_kinds[plants].queue.compare_exchange_strong(first, queue) && first != queue) refuse(plants, "it runs on more than one queue");
  }
  for (const auto& x : s.seen) {
    if (!x.heap) continue;
    const auto now = range_at(*x.heap, x.at);
    if (now.res != x.range.res || now.from != x.range.from || now.to != x.range.to) {
      refuse(x.plants, "a view was written anew after a pass was recorded with it");
      return;
    }
  }
}
void report(double frames) {
  const auto splashes = [&](auto& n) { return double(n.exchange(0)) / frames; };
  auto &a = g_kinds[0], &b = g_kinds[1];
  const double once = splashes(a.once), copies = splashes(a.copies), bytes = splashes(a.bytes);
  if (on(false)) ACO_LOG("eyes: splashes, per frame: %.1f passes run once for both eyes, %.1f copies, %.1f MB", once, copies, bytes / 1048576);
  const auto passes = b.once.exchange(0), n = b.copies.exchange(0), taken = b.bytes.exchange(0);
  const auto in = b.frames.exchange(0);
  if (!on(true)) return;
  double sum = 0, worst = 0;
  UINT measured = 0;
  for (UINT i = 0; n && g_hz && g_clock.values && i < std::min<UINT64>(n, timed); ++i) {  // the last ones; a few of them the card may not have reached yet
    const UINT64* t = g_clock.values + (g_timed - 1 - i) % timed * 4;
    const UINT64 v[4] = {t[0], t[1], t[2], t[3]};
    if (!v[0] || v[1] < v[0] || v[2] < v[1] || v[3] < v[2]) continue;
    const double us = double(v[1] - v[0] + (v[3] - v[2])) * 1e6 / double(g_hz.load());
    sum += us, worst = std::max(worst, us), ++measured;
  }
  ACO_LOG("eyes: plants: laid out once for both eyes in %u of %.0f frames: %llu passes, %llu copies of %.1f MB, %.0f us each on the card, at most %.0f (%u measured)", in, frames,
          (unsigned long long)passes, (unsigned long long)n, n ? double(taken) / 1048576 / double(n) : 0, measured ? sum / measured : 0, worst, measured);
}
void forget() {  // a list that still waits holds it through its allocator
  std::lock_guard guard(g_lock);
  g_room.Reset();
}
}  // namespace anvil12::eyes::particles

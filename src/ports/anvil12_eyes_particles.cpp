// One simulation of particles for both eyes (docs/STEREO_PLAN.md, "White splashes in the right eye"). Resynced's splashes are born where a compute
// shader finds something in the camera's depth, by a camera block that no rule moves. Repeated with the right eye's depth it gives other splashes in
// other places. With [eyes] share=splashes the right list leaves these passes out, and its buffers get what the left ones hold after them.
//
// share=plants does the same for the plants on the ground, for another reason. They are laid out in clusters, each in a slot of a large buffer, from a list
// of free slots on the card: who comes first gets the first one. The CPU reads back which slot a cluster got, draws by that number and gives the slot
// back by it, but it only ever reads the left eye's. If the right eye hands its slots out in another order, those numbers are wrong there.
//
// share=streaming: the pieces of fine geometry that are loaded stand in a table on the card. One pass decides by it what is to be loaded or unloaded, marks
// that in the table and writes a list for the CPU, which only ever reads the left eye's. A piece that only the right eye marks as "to be unloaded" stays
// loaded, and nobody takes the mark back: the right eye draws something coarser there (docs/STEREO_PLAN.md, "Torn nets in the right eye").
//
// Which passes these are, and where they write, says the list of rows ("watch particles <digest> u0/space5,u0/space3"). A pass is left out only if
// every place it writes to is a buffer that has a copy for the right eye. Else it runs for both eyes, as without this.
//
// The copy goes through a buffer of ours: the left list fills it right after the last pass, before anything can reuse or change what the passes have
// written, and the right list, which the GPU runs next, takes it from there at the same point. So neither list names the other eye's buffers, and it
// doesn't matter what else the right list did with its own before, such as clearing them. Both copies are recorded by the same call: nothing depends
// on what other threads record meanwhile.
//
// The right list only begins when the left one is through. So each time that a list hands something over it takes the place in that buffer behind the last
// one: at the same place the right list would find the later contents already at the first. Every list begins at the front again. That counts on two
// things: a list is submitted directly before its right one (execute() in anvil12_eyes_lists.cpp), and all lists of a kind go to one queue. check() sees
// a second queue only when a list goes there: that submission still runs as recorded, and from the next pass on nothing of this kind is shared.
#include <algorithm>

#include "core/kept.h"
#include "core/log.h"
#include "ports/anvil12_eyes_hook.h"

namespace anvil12::eyes::particles {
namespace {
using L = ID3D12GraphicsCommandList;
constexpr UINT64 most_of_a_list = 512ull << 20;  // everything that one list hands over, of one kind
UINT64 most() { return g_set.fault == Settings::full ? 5000 : most_of_a_list; }
UINT64 grain() { return g_set.fault == Settings::full || g_set.fault == Settings::narrow ? 256 : 16ull << 20; }
// Resynced's splashes take 129 MB: 134,217,728 bytes of particles, the rest are small. Its plants' table has 209,780,736
struct State {
  std::atomic<bool> on{}, refused{};
  std::atomic<ID3D12CommandQueue*> queue{};
  std::atomic<UINT64> once{}, copies{}, bytes{};
  std::atomic<unsigned> frame{~0u}, frames{};  // in how many frames something was copied
} g_kinds[rows::kinds];
constexpr const char* names[] = {"the simulation", "the plants' layout", "the streaming of geometry"};
constexpr const char* words[] = {"splashes", "plants", "streaming"};
// How long the copies take on the card, but for the splashes': four stamps for each, before and after on either list. Overwritten in turn, read now and then.
constexpr UINT timed = 64;
struct Clock {
  ComPtr<ID3D12QueryHeap> heap;
  ComPtr<ID3D12Resource> buffer;
  const UINT64* values{};
};
auto& g_clock = aco::kept<Clock>();
std::once_flag g_clock_made;
std::atomic<UINT> g_timed[rows::kinds]{};
std::atomic<UINT64> g_hz{};
bool clock_ready() {
  std::call_once(g_clock_made, [] {
    auto& c = g_clock;
    const D3D12_QUERY_HEAP_DESC q{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, timed * 4 * rows::kinds, 0};
    const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC b{};
    b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, b.Width = timed * 32 * rows::kinds, b.Height = b.DepthOrArraySize = b.MipLevels = 1, b.SampleDesc.Count = 1, b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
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
struct Rooms {
  ComPtr<ID3D12Resource> of[rows::kinds];
};
auto& g_rooms = aco::kept<Rooms>();  // the largest so far of each kind; g_lock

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
ComPtr<ID3D12Resource> room_for(rows::Kind kind, UINT64 bytes) {
  std::lock_guard guard(g_lock);
  auto& room = g_rooms.of[kind];
  if (room && room->GetDesc().Width >= bytes) return room;
  const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, d.Width = (bytes + grain() - 1) / grain() * grain(), d.Height = d.DepthOrArraySize = d.MipLevels = 1;
  d.SampleDesc.Count = 1, d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ComPtr<ID3D12Resource> made;
  if (FAILED(real<&ID3D12Device::CreateCommittedResource>(g_device.Get(), &where, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&made)))) return nullptr;
  ACO_LOG("eyes: %.1f MB on the card to share what runs once (%s)", double(d.Width) / 1048576, words[kind]);
  return room = made;
}
// Any doubt ends it for this run: from the next pass on both eyes simulate again.
bool refuse(rows::Kind kind, const char* why) {
  if (!g_kinds[kind].refused.exchange(true)) ACO_LOG("eyes: %s is no longer shared, because %s", names[kind], why);
  return false;
}
// ---------------------------------------------------------------- how far the eyes' tables are apart
// Resynced's: 32 bytes, then 20 for each piece, whose first word says in bits 29 to 31 what becomes of it. A piece counts as there if the lower two of these
// say 1 (static, from the shaders). Both tables are copied behind a frame and read when the card is through, a few frames later.
struct Drift {
  Range table{};                 // g_lock
  ComPtr<ID3D12Resource> alive;  // the table itself, so that the game can't free it before it is copied; g_lock, but let go of outside
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<L> list;
  ComPtr<ID3D12Fence> fence;
  ComPtr<ID3D12Resource> buffer, held[2];  // held: what the card copies from
  const UINT* values{};
  UINT64 value{}, size{};
  unsigned frame{};  // of the copies that the card still has or that weren't read yet; 0: none
};
auto& g_drift = aco::kept<Drift>();
constexpr UINT64 before_pieces = 32, piece = 20;
void read_drift(Drift& d) {
  const UINT *left = d.values, *right = d.values + d.size / 4;
  UINT all = 0, apart = 0, only[2]{}, first = ~0u, states[8]{};
  for (UINT64 at = before_pieces / 4; at + piece / 4 <= d.size / 4; at += piece / 4) {
    const UINT a = left[at] >> 29, b = right[at] >> 29;
    const bool here = (a & 3) == 1, there = (b & 3) == 1;
    all += a || b, ++states[a];
    if (a == b) continue;
    if (!apart++) first = UINT((at - before_pieces / 4) / (piece / 4));
    if (here != there) ++only[there];
  }
  ACO_LOG("eyes: frame %u: the eyes' tables of loaded geometry: %u of %u pieces differ; %u are there for the left eye only, %u for the right one only%s; the left eye's by state, 0 to 7: %u %u %u %u %u %u %u %u", d.frame, apart, all, only[0], only[1],
          apart ? (", the first is " + std::to_string(first) + ": " + std::to_string(left[(before_pieces + first * piece) / 4] >> 29) + " and " + std::to_string(right[(before_pieces + first * piece) / 4] >> 29)).c_str() : "",
          states[0], states[1], states[2], states[3], states[4], states[5], states[6], states[7]);
}
bool copy_drift(Drift& d, Res* table, ID3D12CommandQueue* queue) {
  auto* dev = g_device.Get();
  if (!d.list && (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&d.fence))) ||
                   FAILED(real<&ID3D12Device::CreateCommandAllocator>(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&d.allocator))) ||
                   FAILED(real<&ID3D12Device::CreateCommandList>(dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, d.allocator.Get(), nullptr, IID_PPV_ARGS(&d.list))) || FAILED(real<&L::Close>(d.list.Get()))))
    return false;
  if (d.size != table->size) {
    const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC b{};
    b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, b.Width = table->size * 2, b.Height = b.DepthOrArraySize = b.MipLevels = 1, b.SampleDesc.Count = 1, b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* mapped{};
    d.size = 0;
    if (FAILED(real<&ID3D12Device::CreateCommittedResource>(dev, &where, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&d.buffer))) || FAILED(d.buffer->Map(0, nullptr, &mapped)))
      return false;
    d.values = static_cast<const UINT*>(mapped), d.size = table->size;
  }
  d.held[0] = table->left, d.held[1] = table->right;
  if (FAILED(real<&ID3D12CommandAllocator::Reset>(d.allocator.Get())) || FAILED(real<&L::Reset>(d.list.Get(), d.allocator.Get(), nullptr))) return false;
  real<&L::CopyBufferRegion>(d.list.Get(), d.buffer.Get(), 0, table->left, 0, d.size);  // buffers are in the common state between submissions
  real<&L::CopyBufferRegion>(d.list.Get(), d.buffer.Get(), d.size, table->right.Get(), 0, d.size);
  if (FAILED(real<&L::Close>(d.list.Get()))) return false;
  ID3D12CommandList* one[] = {d.list.Get()};
  real<&ID3D12CommandQueue::ExecuteCommandLists>(queue, 1u, one);
  return SUCCEEDED(queue->Signal(d.fence.Get(), ++d.value));
}
}  // namespace

void look(const Pipeline& pipeline, const Root& root, const std::vector<UINT64>& values) {
  Range table{};
  for (const auto& slot : pipeline.once.writes)
    if (const auto found = find(slot, root, values); found.range.res && (!table.res || found.range.res->size > table.res->size)) table = found.range;
  ComPtr<ID3D12Resource> alive = table.res ? table.res->left : nullptr;  // the game records with it at this moment, so it lives
  std::lock_guard guard(g_lock);
  g_drift.table = table, g_drift.alive.Swap(alive);
}
void drift(ID3D12CommandQueue* queue) {
  const unsigned every = g_set.streaming_check, now = g_frame;
  auto& d = g_drift;
  if (d.frame) {
    if (d.fence->GetCompletedValue() < d.value) return;
    read_drift(d), d.frame = 0, d.held[0].Reset(), d.held[1].Reset();
  }
  ComPtr<ID3D12Resource> gone;
  std::lock_guard guard(g_lock);
  if (!every || !g_set.stereo) return d.table = {}, d.alive.Swap(gone);
  if (!now || now % every) return;
  if (!own(d.table.res)) return EYES_NOTE("streaming_check: no pass was seen that decides what is loaded");
  if (copy_drift(d, d.table.res, queue)) d.frame = now;
  else EYES_NOTE("streaming_check: the tables can't be copied");
}
void turn(const std::string& share) {
  constexpr const char* what[] = {"splashes are simulated", "plants are laid out", "what is loaded of the fine geometry is decided"};
  for (unsigned i = 0; i < rows::kinds; ++i) {
    auto& k = g_kinds[i];
    const bool now = share.find(words[i]) != share.npos;
    if (k.on.exchange(now) == now) continue;
    k.refused = false, k.queue = nullptr;
    ACO_LOG("eyes: %s %s", what[i], now ? "once, for both eyes" : "for each eye");
  }
}
bool on(rows::Kind kind) { return g_kinds[kind].on.load(std::memory_order_relaxed) && !g_kinds[kind].refused.load(std::memory_order_relaxed); }

bool take(Shared& s, const Pipeline& pipeline, const Root& root, const std::vector<UINT64>& values) {
  const auto kind = pipeline.once.kind;
  auto ranges = s.pending;
  std::vector<Shared::Seen> seen;
  for (const auto& slot : pipeline.once.writes) {
    const auto found = find(slot, root, values);
    if (!found.range.res) return EYES_NOTE_OF(kind, "a pass of %s (%s) writes to u%u/space%u, which is no buffer with a copy: it runs for both eyes", names[kind], pipeline.shaders.c_str(), slot.base, slot.space), false;
    seen.push_back(found), seen.back().kind = kind;
    const auto same = std::find_if(ranges.begin(), ranges.end(), [&](const Range& r) { return r.res == found.range.res; });
    if (same == ranges.end()) ranges.push_back(found.range);
    else same->from = std::min(same->from, found.range.from), same->to = std::max(same->to, found.range.to);
  }
  const UINT64 bytes = total(ranges);
  auto& room = s.rooms[kind];
  if (room.all + bytes > most()) return EYES_NOTE_OF(kind, "%s has %.1f MB to copy in one list, too much: it runs for both eyes", names[kind], double(room.all + bytes) / 1048576), false;
  if (!room.buffer || room.buffer->GetDesc().Width < room.used + bytes) {  // the one that this list has had until now stays as it is: the right list reads from it
    auto made = room_for(kind, room.used + bytes);
    if (!made) return EYES_NOTE_OF(kind, "no memory to share %s: it runs for both eyes", names[kind]), false;
    if (made != room.buffer) room.buffer = std::move(made), room.used = 0;
  }
  s.pending = std::move(ranges), s.kind = kind;
  s.seen.insert(s.seen.end(), seen.begin(), seen.end());
  ++g_kinds[kind].once;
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
  auto& kind = g_kinds[s.kind];
  auto& room = s.rooms[s.kind];
  const bool times = s.kind != rows::splashes && clock_ready();
  const UINT turn = times ? (s.kind * timed + g_timed[s.kind]++ % timed) * 4 : 0;
  const UINT64 begin = room.used, bytes = total(s.pending);
  // The passes have just written them, so the left buffers are in that state. The right ones have had the game's barriers too.
  for (const bool second : {false, true}) {
    auto* list = second ? right : left;
    const auto here = second ? to : from, ours = second ? from : to;
    const auto all = [&](bool back) {
      for (const auto& r : s.pending) change(second ? r.res->right.Get() : r.res->left, back ? here : uav, back ? uav : here);
      change(room.buffer.Get(), back ? ours : common, back ? common : ours), send(list);
    };
    if (times) stamp(list, turn + second * 2);
    all(false);
    UINT64 at = begin;
    for (const auto& r : s.pending) {
      const UINT64 n = r.to - r.from;
      if (second) real<&L::CopyBufferRegion>(list, r.res->right.Get(), r.from, room.buffer.Get(), at, n);
      else real<&L::CopyBufferRegion>(list, room.buffer.Get(), at, r.res->left, r.from, n), kind.bytes += n;
      at += (n + 255) & ~255ull;
    }
    all(true);
    if (times) stamp(list, turn + second * 2 + 1);
  }
  room.used += bytes, room.all += bytes;
  ++kind.copies;
  if (const unsigned now = g_frame; kind.frame.exchange(now) != now) ++kind.frames;
  s.pending.clear();
}
// A game may write descriptors until the list is submitted. If one isn't what it was when the pass was recorded, the wrong buffer was copied.
void check(ID3D12CommandQueue* queue, const Shared& s) {
  if (UINT64 hz{}; !g_hz && SUCCEEDED(queue->GetTimestampFrequency(&hz))) g_hz = hz;
  for (unsigned i = 0; i < rows::kinds; ++i) {
    const auto kind = rows::Kind(i);
    if (std::none_of(s.seen.begin(), s.seen.end(), [&](const auto& x) { return x.kind == kind; })) continue;
    ID3D12CommandQueue* first{};
    if (!g_kinds[kind].queue.compare_exchange_strong(first, queue) && first != queue) refuse(kind, "it runs on more than one queue");
  }
  for (const auto& x : s.seen) {
    if (!x.heap) continue;
    const auto now = range_at(*x.heap, x.at);
    if (now.res != x.range.res || now.from != x.range.from || now.to != x.range.to) {
      refuse(x.kind, "a view was written anew after a pass was recorded with it");
      return;
    }
  }
}
void report(rows::Kind kind, double frames) {
  auto& b = g_kinds[kind];
  const auto passes = b.once.exchange(0), n = b.copies.exchange(0), taken = b.bytes.exchange(0);
  const auto in = b.frames.exchange(0);
  if (!on(kind)) return;
  double sum = 0, worst = 0;
  UINT measured = 0;
  for (UINT i = 0; n && g_hz && g_clock.values && i < std::min<UINT64>(n, timed); ++i) {  // the last ones; a few of them the card may not have reached yet
    const UINT64* t = g_clock.values + (kind * timed + (g_timed[kind] - 1 - i) % timed) * 4;
    const UINT64 v[4] = {t[0], t[1], t[2], t[3]};
    if (!v[0] || v[1] < v[0] || v[2] < v[1] || v[3] < v[2]) continue;
    const double us = double(v[1] - v[0] + (v[3] - v[2])) * 1e6 / double(g_hz.load());
    sum += us, worst = std::max(worst, us), ++measured;
  }
  ACO_LOG("eyes: %s: %s once for both eyes in %u of %.0f frames: %llu passes, %llu copies of %.1f MB, %.0f us each on the card, at most %.0f (%u measured)", words[kind], kind == rows::plants ? "laid out" : "decided", in, frames,
          (unsigned long long)passes, (unsigned long long)n, n ? double(taken) / 1048576 / double(n) : 0, measured ? sum / measured : 0, worst, measured);
}
void report(double frames) {
  const auto splashes = [&](auto& n) { return double(n.exchange(0)) / frames; };
  auto& a = g_kinds[rows::splashes];
  const double once = splashes(a.once), copies = splashes(a.copies), bytes = splashes(a.bytes);
  if (on(rows::splashes)) ACO_LOG("eyes: splashes, per frame: %.1f passes run once for both eyes, %.1f copies, %.1f MB", once, copies, bytes / 1048576);
  for (const auto kind : {rows::plants, rows::streaming}) report(kind, frames);
}
void forget() {  // a list that still waits holds it through its allocator
  ComPtr<ID3D12Resource> gone[3];  // let go of after the lock. drift() isn't called any more once 3D is off, so nobody else would let the game free its table
  std::lock_guard guard(g_lock);
  for (auto& r : g_rooms.of) r.Reset();
  auto& d = g_drift;
  d.alive.Swap(gone[0]), d.held[0].Swap(gone[1]), d.held[1].Swap(gone[2]);
  d.table = {}, d.frame = 0;
}
}  // namespace anvil12::eyes::particles

// Two command lists: what the game records on its list is recorded at once on a second one with the right eye's
// views, buffers and addresses, and lists are submitted alternately: left 1, right 1, left 2, right 2. Just before that,
// the constants both read are copied for the right eye, and the rows that shaders read as a camera are moved.
#include <smmintrin.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <utility>

#include "core/log.h"
#include "ports/anvil12_eyes_hook.h"
#include "ports/anvil12_eyes_sum.h"

namespace anvil12::eyes {
namespace {
using D = ID3D12Device;
using L = ID3D12GraphicsCommandList;
using L1 = ID3D12GraphicsCommandList1;
using L4 = ID3D12GraphicsCommandList4;
using A = ID3D12CommandAllocator;
using Q = ID3D12CommandQueue;

struct Use {  // constants that a piece of work reads: a range of a table, or an address
  Pipeline* pipeline;
  Descriptors* heap;
  UINT64 at;  // place in the heap, or the address
  UINT base, space, count;
  bool gbuffer;
};
struct Stage {
  Root* root{};
  std::vector<UINT64> values;
  bool dirty{};
};
struct Sum {
  ID3D12QueryHeap* heap;
  Queries* record;  // of that heap: stays, whatever the game releases
  D3D12_QUERY_TYPE type;
  UINT first, count;
  ID3D12Resource* to;
  UINT64 at;
};
struct Change {  // a texture's state after a barrier, or that it has its memory from here on
  Res* res;
  UINT part, state;
};
constexpr UINT takes_memory = ~0u;
struct List {
  L* left{};
  ComPtr<L> right;
  bool active{};  // recorded for both eyes since its Reset
  D3D12_COMMAND_LIST_TYPE type{};
  Pipeline* pipeline{};
  ID3D12PipelineState* object{};     // the pipeline itself
  ID3D12DescriptorHeap* heaps[2]{};  // the game's, as it set them
  Stage stage[2];  // graphics, compute
  std::atomic<bool> open{};
  std::vector<Change> changes;  // on every list, 3D or not
  std::vector<Use> uses;
  std::vector<Sum> sums;
  ComPtr<ID3D12Resource> scratch;
  bool rays{};               // builds for ray tracing or traces
  bool traces{}, builds{}, rebuilds{};  // rebuilds: builds after it has traced
  bool gbuffer{};            // draws into the five targets of the G-buffer
  std::vector<UINT> copies;  // of the motion texture, on request
  std::vector<std::shared_ptr<std::atomic<bool>>> sent;   // set when the second list is submitted
  std::vector<std::shared_ptr<std::atomic<bool>>> turns;  // of generated frames: set when this one is submitted, with the second or without
  std::vector<std::shared_ptr<lamps::Records>> lamps;
  particles::Shared shared;
  boxes::Items met;  // by rays; with tracing=1 only
  bool looks{};      // not recorded for both eyes, but its compute passes tell where the camera is, for the same reason
  std::vector<hud::Caught> huds;
  bool predicated{};
  unsigned upscaled_in{~0u};            // the frame in which DLSS was recorded, for the glide's count alone
  std::vector<interface_::Item> items;  // for the recording of the interface, with interface_keep=1 only
  interface_::Bound bound;
  std::vector<worldmap::Item> map;  // with the world map's icons on its land only
  struct Allocator* from{};  // recorded with now; the record outlives both
};
struct Allocator {
  A* left{};
  ComPtr<A> right;
  // A game may release a list while the GPU works on it, or begin it again with another allocator, but may not reset or release the
  // allocator: what a list uses belongs to each allocator that it was recorded with.
  std::vector<ComPtr<ID3D12Resource>> kept;
  std::vector<std::shared_ptr<lamps::Records>> lamps;
  std::vector<std::shared_ptr<void>> held;
};
std::mutex g_kept_lock;
unsigned g_kept{};  // by all allocators together, for the test program
void let_go(Allocator& a) {
  std::vector<ComPtr<ID3D12Resource>> gone;
  std::vector<std::shared_ptr<lamps::Records>> records;
  std::vector<std::shared_ptr<void>> held;
  std::lock_guard guard(g_kept_lock);
  gone.swap(a.kept), records.swap(a.lamps), held.swap(a.held);
  g_kept -= unsigned(gone.size());
}
Map<List, 1 << 14> g_lists;
Map<Allocator, 1 << 14> g_allocators;
std::mutex g_every_lock;
std::vector<List*> g_every;

UINT parts_of(DXGI_FORMAT f) {  // depth and stencil are parts of their own
  switch (f) {
    case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT: return 2;
    default: return 1;
  }
}

List* list_of(const void* list) {
  thread_local const void* last{};
  thread_local List* found{};
  if (found && list == last && found->left == list) return found;  // else that one is gone, and another list lies there
  auto* l = g_lists.find(list);
  if (l) last = list, found = l;
  return l;
}
// The GPU may use it until the allocator that the list was recorded with starts anew.
void keep(List& l, const ComPtr<ID3D12Resource>& r) {
  std::lock_guard guard(g_kept_lock);
  auto& kept = l.from->kept;
  if (std::find(kept.begin(), kept.end(), r) == kept.end()) kept.push_back(r), ++g_kept;
}
// What passes of the simulation have written on the left list alone goes to the right eye's buffers, on both lists.
void settle(List& l) {
  if (l.shared.pending.empty()) return;
  keep(l, l.shared.rooms[l.shared.kind].buffer);
  particles::settle(l.shared, l.left, l.right.Get());
}
void settle(const void* list) {
  if (auto* l = list_of(list); l && l->active) settle(*l);
}
// Between two passes of the simulation: what only prepares the next one. Everything else counts as work that may read their results.
template <auto M>
constexpr bool prepares = false;
template <> constexpr bool prepares<&L::SetDescriptorHeaps> = true;
template <> constexpr bool prepares<&L::SetComputeRootSignature> = true;
template <> constexpr bool prepares<&L::SetComputeRootDescriptorTable> = true;
template <> constexpr bool prepares<&L::SetComputeRoot32BitConstant> = true;
template <> constexpr bool prepares<&L::SetComputeRoot32BitConstants> = true;
template <> constexpr bool prepares<&L::SetComputeRootConstantBufferView> = true;
template <> constexpr bool prepares<&L::SetComputeRootShaderResourceView> = true;
template <> constexpr bool prepares<&L::SetComputeRootUnorderedAccessView> = true;

// ---------------------------------------------------------------- a call on both lists
// It has the memory that it shares with others, from here on. On every list, 3D or not.
void has_memory(List& l, const Res* r) {
  if (!r || !r->memory || g_set.fault == Settings::owner || (!l.changes.empty() && l.changes.back().state == takes_memory && l.changes.back().res == r)) return;
  l.changes.push_back({const_cast<Res*>(r), 0, takes_memory});
}
void copied_into(L* self, ID3D12Resource* to) {
  if (auto* r = res_of(to); r && r->memory)
    if (auto* l = list_of(self)) has_memory(*l, r);
}
const Res* cleared(D3D12_CPU_DESCRIPTOR_HANDLE target) {
  const auto* v = view_at(target);
  return v ? v->res : nullptr;
}
const Res* cleared(ID3D12Resource* r) { return res_of(r); }
template <class T, class... X>
const Res* cleared(D3D12_GPU_DESCRIPTOR_HANDLE, T, ID3D12Resource* r, X...) { return res_of(r); }
template <class T, class... X>
const Res* cleared(T target, X...) { return cleared(target); }
template <auto M>
constexpr bool clears = false;
template <>
constexpr bool clears<&L::DiscardResource> = true;
template <>
constexpr bool clears<&L::ClearRenderTargetView> = true;
template <>
constexpr bool clears<&L::ClearDepthStencilView> = true;
template <>
constexpr bool clears<&L::ClearUnorderedAccessViewUint> = true;
template <>
constexpr bool clears<&L::ClearUnorderedAccessViewFloat> = true;
// With tracing=1: what is drawn into the G-buffer is counted, on every list, 3D or not (boxes::drawn).
template <auto M>
constexpr bool draws = false;
template <> constexpr bool draws<&L::DrawInstanced> = true;
template <> constexpr bool draws<&L::DrawIndexedInstanced> = true;
template <> constexpr bool draws<&ID3D12GraphicsCommandList6::DispatchMesh> = true;
template <auto M>
constexpr bool aims = false;
template <> constexpr bool aims<&L::OMSetRenderTargets> = true;
template <> constexpr bool aims<&L4::BeginRenderPass> = true;
// On a list without a second one, what a compute pass is bound to: with ray tracing the camera is looked for there (look_for_camera).
enum class Binds { nothing, root, table, constants };
template <auto M>
constexpr Binds binds = Binds::nothing;
template <> constexpr Binds binds<&L::SetComputeRootSignature> = Binds::root;
template <> constexpr Binds binds<&L::SetComputeRootDescriptorTable> = Binds::table;
template <> constexpr Binds binds<&L::SetComputeRootConstantBufferView> = Binds::constants;
void set_root(List& l, bool compute, ID3D12RootSignature* signature);
void bind(List& l, bool compute, UINT index, UINT64 value);
template <Binds what, class... X>
void bound(List& l, X... x) {
  if constexpr (what == Binds::root) set_root(l, true, x...);
  if constexpr (what == Binds::table) [&](UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) { bind(l, true, i, h.ptr); }(x...);
  if constexpr (what == Binds::constants) bind(l, true, x...);
}
template <auto M>
constexpr bool writes = false;  // may write to buffers, as a dispatch does
template <> constexpr bool writes<&L4::DispatchRays> = true;
template <> constexpr bool writes<&ID3D12GraphicsCommandList6::DispatchMesh> = true;
bool into_world(UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rt, WINBOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE*) { return n == 5 && rt && !single && record::gbuffer(n, rt); }
bool into_world(UINT n, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rt, const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC*, D3D12_RENDER_PASS_FLAGS) {
  D3D12_CPU_DESCRIPTOR_HANDLE each[5]{};
  for (UINT i = 0; n == 5 && rt && i < n; ++i) each[i] = rt[i].cpuDescriptor;
  return n == 5 && rt && record::gbuffer(n, each);
}
template <auto M, auto Mirror, class S = decltype(M)>
struct Both;
template <auto M, auto Mirror, class C, class R, class... X>
struct Both<M, Mirror, R (C::*)(X...)> {
  static R WINAPI call(C* self, X... args) {
    if constexpr (!prepares<M>) settle(self);
    if constexpr (std::is_void_v<R>) real<M>(self, args...);
    {
      Fault fault;
      auto* l = list_of(self);
      if constexpr (clears<M>)
        if (l) has_memory(*l, cleared(args...));
      if constexpr (writes<M>)
        if (l) ++l->met.works;
      if constexpr (draws<M>)
        if (l && l->met.world) ++l->met.drawn;
      if constexpr (aims<M>)
        if (l && g_set.tracing) l->met.world = into_world(args...);
      if constexpr (binds<M> != Binds::nothing)
        if (l && l->looks && !l->active) bound<binds<M>>(*l, args...);
      if constexpr (writes<M> && std::is_same_v<decltype(M), decltype(&L4::DispatchRays)>)
        if (l && g_set.tracing) l->rays = l->traces = true, ++l->met.passes, rays_traced();
      if (l && l->active) Mirror(*l, args...);
    }
    if constexpr (!std::is_void_v<R>) return real<M>(self, args...);
  }
};
template <class I>
I* right(List& l) {
  return static_cast<I*>(l.right.Get());
}
// Constants: noted once for every change of pipeline or table, and read at submission: Anvil fills them after recording.
void work(List& l, bool compute) {
  auto& s = l.stage[compute];
  if (!s.dirty || !s.root) return;
  s.dirty = false;
  for (size_t i = 0; i < s.values.size(); ++i) {
    const auto& p = s.root->params[i];
    if (!s.values[i]) continue;
    if (p.type == D3D12_ROOT_PARAMETER_TYPE_CBV) l.uses.push_back({l.pipeline, nullptr, s.values[i], p.base, p.space, 1, l.gbuffer && !compute});
    if (p.constants.empty()) continue;
    if (auto* h = heap_at_gpu(s.values[i]))
      for (const auto& c : p.constants) l.uses.push_back({l.pipeline, h, (s.values[i] - h->gpu) / h->step + c.offset, c.base, c.space, c.count, l.gbuffer && !compute});
  }
}
void set_root(List& l, bool compute, ID3D12RootSignature* signature) {
  auto& s = l.stage[compute];
  auto* root = root_of(signature);
  if (root == s.root) return;
  s.root = root;
  s.values.assign(root ? root->params.size() : 0, 0);
}
void bind(List& l, bool compute, UINT index, UINT64 value) {
  auto& s = l.stage[compute];
  if (index >= s.values.size() || s.values[index] == value) return;
  s.values[index] = value;
  s.dirty |= s.root->params[index].type == D3D12_ROOT_PARAMETER_TYPE_CBV || !s.root->params[index].constants.empty();
}
void aim(List& l, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* targets) {
  const bool now = n == 5 && record::gbuffer(n, targets);
  if (now != l.gbuffer) l.gbuffer = now, l.stage[0].dirty = true;
}
void uses(List& l, const Pipeline* p) {
  if (p && p->blurs) motion_blurred();
  if (p && p->rays) l.rays = l.traces = true, rays_traced();
}
void set_pipeline(List& l, ID3D12PipelineState* pipeline) {
  auto* p = pipeline_of(pipeline);
  l.object = pipeline;
  if (p == l.pipeline) return;
  l.pipeline = p;
  l.stage[0].dirty = l.stage[1].dirty = true;
  uses(l, p);
}
void WINAPI pipeline_set(L* self, ID3D12PipelineState* pipeline) {
  auto* l = list_of(self);
  if (l && !l->active) {
    if (g_set.tracing) {  // the checks look while 3D is off too: a build after the rays
      l->pipeline = pipeline_of(pipeline), l->stage[1].dirty = true;
      if (l->pipeline && l->pipeline->rays) l->rays = l->traces = true, rays_traced();
    }
    l = nullptr;
  }
  if (l && !l->shared.pending.empty())
    if (auto* p = pipeline_of(pipeline); !p || p->once.writes.empty()) settle(*l);
  real<&L::SetPipelineState>(self, pipeline);
  if (!l) return;
  Fault fault;
  set_pipeline(*l, pipeline), real<&L::SetPipelineState>(l->right.Get(), pipeline);
}
// Whether this is a pass, of the simulation, the plants, the streaming or the exposure, that the right list leaves out. Asked before the left list gets it. Each pass is judged for itself: one that
// can't be shared runs for both eyes, from what the ones before it have left.
bool runs_once(List& l) {
  const auto& s = l.stage[1];
  if (l.pipeline && !l.pipeline->same.empty() && s.root) particles::same_for_both(*l.pipeline, *s.root, s.values);
  if (l.pipeline && particles::checked(l.pipeline->once.kind) && s.root) particles::look(*l.pipeline, *s.root, s.values);
  if (l.pipeline && !l.pipeline->once.writes.empty() && particles::on(l.pipeline->once.kind)) {
    if (l.shared.kind != l.pipeline->once.kind) settle(l);
    if (l.type != D3D12_COMMAND_LIST_TYPE_DIRECT || l.predicated || !s.root) EYES_NOTE_OF(l.pipeline->once.kind, "a pass that could run once is on another kind of list, or under a condition: it runs for both eyes (%s)", l.pipeline->shaders.c_str());
    else if (particles::take(l.shared, *l.pipeline, *s.root, s.values)) return true;
  }
  settle(l);
  return false;
}
D3D12_GPU_DESCRIPTOR_HANDLE right_table(D3D12_GPU_DESCRIPTOR_HANDLE handle) {
  auto* h = heap_at_gpu(handle.ptr);
  return h && h->right_gpu ? D3D12_GPU_DESCRIPTOR_HANDLE{h->right_gpu + (handle.ptr - h->gpu)} : handle;
}
void set_heaps(List& l, UINT n, ID3D12DescriptorHeap* const* heaps) {  // on the right list
  ID3D12DescriptorHeap* own[2]{};
  for (UINT i = 0; i < n && i < 2; ++i) {
    auto* h = descriptors_of(heaps[i]);
    own[i] = h && h->right ? h->right.Get() : heaps[i];
  }
  real<&L::SetDescriptorHeaps>(l.right.Get(), n, own);
}
// The game's pass that puts the HUD over the scene was recorded on both lists just now: the same without the HUD, for frame generation.
void catch_scene(List& l, UINT x, UINT y, UINT z) {
  const auto& s = l.stage[1];
  if (l.type != D3D12_COMMAND_LIST_TYPE_DIRECT || l.predicated || !s.root || !l.object || !l.heaps[0]) return EYES_NOTE("the HUD's pass on another kind of list, or under a condition: generated pictures move the HUD too");
  hud::Pass pass{l.left, l.right.Get(), s.root, &s.values, nullptr, x, y, z};
  for (auto* h : l.heaps)
    if (const auto* d = h ? descriptors_of(h) : nullptr; d && d->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) pass.samplers = h;
  hud::Caught caught;
  if (!hud::take(pass, caught)) return;
  {
    std::lock_guard guard(g_kept_lock);
    l.from->held.push_back(caught.clean), l.from->held.push_back(caught.room);
  }
  l.huds.push_back(std::move(caught));
  // All as the game left it: only tables hang on the heaps, and what else is bound wasn't touched.
  UINT n = l.heaps[1] ? 2 : 1;
  real<&L::SetDescriptorHeaps>(l.left, n, l.heaps), set_heaps(l, n, l.heaps);
  real<&L::SetPipelineState>(l.left, l.object), real<&L::SetPipelineState>(l.right.Get(), l.object);
  for (int compute = 0; compute < 2; ++compute)
    for (size_t i = 0; i < l.stage[compute].values.size(); ++i) {
      const D3D12_GPU_DESCRIPTOR_HANDLE h{l.stage[compute].values[i]};
      if (!h.ptr || l.stage[compute].root->params[i].type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
      const auto* in = heap_at_gpu(h.ptr);  // one from a heap that is no longer set can't be used by the game either
      if (!in || (in->left != l.heaps[0] && in->left != l.heaps[1])) continue;
      if (compute) real<&L::SetComputeRootDescriptorTable>(l.left, UINT(i), h), real<&L::SetComputeRootDescriptorTable>(l.right.Get(), UINT(i), right_table(h));
      else real<&L::SetGraphicsRootDescriptorTable>(l.left, UINT(i), h), real<&L::SetGraphicsRootDescriptorTable>(l.right.Get(), UINT(i), right_table(h));
    }
}
// A compute pass of the game's, on any list. True: it traces rays.
bool passes(List& l) {
  ++l.met.works;
  if (l.looks && !l.active) work(l, true);
  const bool rays = l.pipeline && l.pipeline->rays;
  l.met.passes += rays;
  return rays;
}
void WINAPI dispatch(L* self, UINT x, UINT y, UINT z) {
  auto* l = list_of(self);
  const bool rays = l && passes(*l);
  const bool once = l && l->active && runs_once(*l);
  real<&L::Dispatch>(self, x, y, z);
  if (!l || !l->active || once) return;
  Fault fault;
  work(*l, true), real<&L::Dispatch>(l->right.Get(), x, y, z);
  l->met.repeated += rays;
  if (l->pipeline && l->pipeline->composes && hud::wanted()) catch_scene(*l, x, y, z);
}
// A root constant view gives no size. It is the right eye's own only if a rule names its place, which has one.
const Rule* rule_at(const Pipeline* p, UINT base, UINT space) {
  for (auto* r : p ? p->rules : std::vector<const Rule*>{})
    if (!base && r->space == space) return r;
  return nullptr;
}
UINT64 right_root_constants(List& l, bool compute, UINT index, UINT64 va) {
  auto& s = l.stage[compute];
  if (!s.root || index >= s.root->params.size()) return va;
  if (rule_at(l.pipeline, s.root->params[index].base, s.root->params[index].space)) return right_constants(va);
  EYES_NOTE("constants bound by address without a rule for them: the right eye reads the game's");
  return right_va(va);
}
// Something the eyes share gets the left eye's result only. Right for both if it doesn't depend on the eye.
bool writes_own(ID3D12Resource* to, ID3D12Resource* from) {
  if (twin_of(to)) return true;
  auto* r = res_of(to);
  if (from && twin_of(from) && r && !r->cpu && !res_of(from)->same && !r->told.load(std::memory_order_relaxed) && !r->told.exchange(true)) {
    static std::atomic<unsigned> logged;
    if (const unsigned n = logged++; n < 48)
      ACO_LOG("eyes: only the left eye's arrives: a copy from [%s] into a shared one [%s]", described(*res_of(from)).c_str(), described(*r).c_str());
    else if (n == 48) ACO_LOG("eyes: more such copies aren't named");
  }
  return false;
}
ID3D12Resource* source(ID3D12Resource* r) {
  auto* t = twin_of(r);
  return t ? t : r;
}
// The world map's icons on its land: one call of the interface as several, in turn for the menu around the map and for what lies on the land. False: it isn't one of those.
bool on_the_map(List& l, ID3D12CommandSignature* s, UINT max, ID3D12Resource* args, UINT64 a, ID3D12Resource* count, UINT64 c) {
  if (!worldmap::on() || !l.active || !g_set.submit || !l.pipeline || !l.pipeline->interface_ || l.predicated || !only_draws(s)) return false;
  Fault fault;
  auto call = worldmap::take(l.map, l.bound, l.pipeline, l.stage[0].root, l.stage[0].values, args, a, max, count);
  if (!call) return false;
  {
    std::lock_guard guard(g_kept_lock);
    l.from->held.push_back(call);
  }
  work(l, false), work(l, true);
  if (interface_::records()) interface_::called(l.items, l.bound, l.pipeline, l.stage[0].root, l.stage[0].values, args, a, max, count, c, nullptr);
  for (auto* list : {l.left, l.right.Get()}) {
    auto view = l.bound.viewport;
    for (UINT run = 0; run < worldmap::most_runs; ++run) {
      view.TopLeftX = l.bound.viewport.TopLeftX + (run % 2 ? float(list == l.left ? call->shift.left : call->shift.right) : 0);
      real<&L::RSSetViewports>(list, 1u, &view);
      real<&L::ExecuteIndirect>(list, s, max, call->buffer.Get(), UINT64(run) * max * sizeof(worldmap::Draw), nullptr, 0ull);
    }
    if (g_set.fault != Settings::aside) real<&L::RSSetViewports>(list, 1u, &l.bound.viewport);
  }
  return true;
}
void WINAPI execute_indirect(L* self, ID3D12CommandSignature* s, UINT max, ID3D12Resource* args, UINT64 a, ID3D12Resource* count, UINT64 c) {
  auto* l = list_of(self);
  if (l) l->met.drawn += l->met.world;
  const bool rays = l && passes(*l);
  const bool once = l && l->active && runs_once(*l);
  if (l && !once && on_the_map(*l, s, max, args, a, count, c)) return;
  real<&L::ExecuteIndirect>(self, s, max, args, a, count, c);
  if (!l || !l->active || once) return;
  Fault fault;
  work(*l, false), work(*l, true);
  if (interface_::records() && l->pipeline && l->pipeline->interface_) interface_::called(l->items, l->bound, l->pipeline, l->stage[0].root, l->stage[0].values, args, a, max, count, c, nullptr);
  if (addresses_in(s)) EYES_NOTE("indirect arguments that carry addresses: the right eye gets the left one's");
  const bool own = !(g_set.off & indirect);
  real<&L::ExecuteIndirect>(l->right.Get(), s, max, own ? source(args) : args, a, own && count ? source(count) : count, c);
  l->met.repeated += rays;
}
D3D12_TEXTURE_COPY_LOCATION at(const D3D12_TEXTURE_COPY_LOCATION& l) {
  auto x = l;
  x.pResource = source(l.pResource);
  return x;
}
void changes(List& l, UINT n, const D3D12_RESOURCE_BARRIER* b) {
  for (UINT i = 0; i < n; ++i) {
    if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
      const auto& t = b[i].Transition;
      if (b[i].Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) continue;
      auto* r = res_of(t.pResource);
      if (r && !r->state.empty()) l.changes.push_back({r, t.Subresource, UINT(t.StateAfter)});
      has_memory(l, r);
    } else if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
      if (!b[i].Aliasing.pResourceAfter) EYES_NOTE("an aliasing barrier that names nothing: what has the memory is a guess");
      if (auto* r = res_of(b[i].Aliasing.pResourceAfter)) l.changes.push_back({r, 0, takes_memory});
    } else if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
      has_memory(l, res_of(b[i].UAV.pResource));
    }
  }
}
std::mutex g_state_lock;
// both: its second list is submitted too, and the copies change with it.
void apply(const List& l, bool both) {
  for (const auto& c : l.changes) {
    if (c.state == takes_memory) {
      c.res->activated = ++g_activations;
      continue;
    }
    const auto into = [&](std::vector<UINT>& s) {
      if (c.part == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) return s.assign(1, c.state);
      const auto& d = c.res->desc;
      const UINT all = std::max<UINT>(c.part + 1, d.MipLevels * (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : d.DepthOrArraySize) * parts_of(d.Format));
      if (s.size() < all) s.resize(all, s.back());
      s[c.part] = c.state;
      if (std::all_of(s.begin(), s.end(), [&](UINT x) { return x == s[0]; })) s.resize(1);
    };
    into(c.res->state);
    if (both && c.res->written && !c.res->right_state.empty()) into(c.res->right_state);
  }
}
void barriers(List& l, UINT n, const D3D12_RESOURCE_BARRIER* b) {
  thread_local std::vector<D3D12_RESOURCE_BARRIER> own;
  own.clear();
  for (UINT i = 0; i < n; ++i) {
    auto x = b[i];
    ID3D12Resource **a{}, **c{};
    if (x.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) x.Aliasing.pResourceBefore = twin_if_known(x.Aliasing.pResourceBefore);  // may be gone. Null: any
    if (x.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) a = &x.Transition.pResource;
    if (x.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) a = &x.UAV.pResource;
    if (x.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) c = &x.Aliasing.pResourceAfter;
    bool mine = true;  // the state of a shared resource has changed already
    for (auto** r : {a, c})
      if (r && *r) mine = (*r = twin_of(*r)) && mine;
    if (mine) own.push_back(x);
  }
  if (!own.empty()) real<&L::ResourceBarrier>(l.right.Get(), UINT(own.size()), own.data());
}
void barriers2(List& l, UINT32 n, const D3D12_BARRIER_GROUP* g) {
  for (UINT32 i = 0; i < n; ++i) {
    auto group = g[i];
    std::vector<D3D12_TEXTURE_BARRIER> textures;
    std::vector<D3D12_BUFFER_BARRIER> buffers;
    if (group.Type == D3D12_BARRIER_TYPE_TEXTURE) {
      for (UINT k = 0; k < group.NumBarriers; ++k)
        if (auto x = group.pTextureBarriers[k]; (x.pResource = twin_of(x.pResource))) textures.push_back(x);
      group.pTextureBarriers = textures.data(), group.NumBarriers = UINT(textures.size());
    } else if (group.Type == D3D12_BARRIER_TYPE_BUFFER) {
      for (UINT k = 0; k < group.NumBarriers; ++k)
        if (auto x = group.pBufferBarriers[k]; (x.pResource = twin_of(x.pResource))) buffers.push_back(x);
      group.pBufferBarriers = buffers.data(), group.NumBarriers = UINT(buffers.size());
    }
    if (group.NumBarriers) real<&ID3D12GraphicsCommandList7::Barrier>(right<ID3D12GraphicsCommandList7>(l), 1u, &group);
  }
}

// ---------------------------------------------------------------- visibility queries
// The game reads one count, later, on the CPU. It gets what the left and the right eye saw together.
constexpr UINT most_sums = 2048;
struct Adder {
  ComPtr<ID3D12RootSignature> root;
  ComPtr<ID3D12PipelineState> state;
};
const Adder* adder() {
  static const Adder& made = *new Adder([] {  // no destructor when the process ends: the GPU may still use it
    Adder a;
    auto serialize = reinterpret_cast<decltype(&D3D12SerializeRootSignature)>(system_export("D3D12SerializeRootSignature"));
    ComPtr<ID3DBlob> blob;
    D3D12_ROOT_PARAMETER p[2]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, p[0].Constants = {0, 0, 2};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    const D3D12_ROOT_SIGNATURE_DESC d{2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (!serialize || FAILED(serialize(&d, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)) ||
        FAILED(real<&D::CreateRootSignature>(g_device.Get(), 0u, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&a.root))))
      return a;
    D3D12_COMPUTE_PIPELINE_STATE_DESC c{};
    c.pRootSignature = a.root.Get(), c.CS = {sum_shader, sizeof(sum_shader)};
    real<&D::CreateComputePipelineState>(g_device.Get(), &c, IID_PPV_ARGS(&a.state));
    return a;
  }());
  return made.state ? &made : nullptr;
}
void add_up(List& l) {  // at the end of the right list, so nothing it sets matters any more
  auto* r = l.right.Get();
  auto* a = adder();
  if (!a) return EYES_NOTE("the counts of the eyes can't be added: the game sees the left eye's");
  if (!l.scratch) {
    const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, d.Width = most_sums * 16, d.Height = d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1, d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(real<&D::CreateCommittedResource>(g_device.Get(), &where, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&l.scratch))))
      return EYES_NOTE("no memory to add the counts of the eyes");
  }
  keep(l, l.scratch);
  const auto change = [&](D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {l.scratch.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    real<&L::ResourceBarrier>(r, 1u, &b);
  };
  real<&L::SetPredication>(r, nullptr, 0ull, D3D12_PREDICATION_OP_EQUAL_ZERO);
  change(D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
  UINT n = 0;
  for (const auto& s : l.sums) {
    real<&L::ResolveQueryData>(r, s.heap, s.type, s.first, s.count, l.scratch.Get(), UINT64(n) * 8);
    real<&L::ResolveQueryData>(r, s.record->right.Get(), s.type, s.first, s.count, l.scratch.Get(), UINT64(most_sums + n) * 8);
    n += s.count;
  }
  change(D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  real<&L::SetComputeRootSignature>(r, a->root.Get());
  real<&L::SetPipelineState>(r, a->state.Get());
  const UINT c[2] = {n, most_sums * 8};
  real<&L::SetComputeRoot32BitConstants>(r, 0u, 2u, c, 0u);
  real<&L::SetComputeRootUnorderedAccessView>(r, 1u, l.scratch->GetGPUVirtualAddress());
  real<&L::Dispatch>(r, (n + 63) / 64, 1u, 1u);
  change(D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  n = 0;
  for (const auto& s : l.sums) real<&L::CopyBufferRegion>(r, s.to, s.at, l.scratch.Get(), UINT64(n) * 8, UINT64(s.count) * 8), n += s.count;
  change(D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
}
void resolve(List& l, ID3D12QueryHeap* heap, D3D12_QUERY_TYPE type, UINT first, UINT count, ID3D12Resource* to, UINT64 offset) {
  auto* q = queries_of(heap);
  if (!q || !q->right) return;  // times and statistics stay the left eye's
  if (auto* own = twin_of(to)) return real<&L::ResolveQueryData>(l.right.Get(), q->right.Get(), type, first, count, own, offset);
  auto* r = res_of(to);
  UINT n = count;
  for (const auto& s : l.sums) n += s.count;
  if (!r || !r->cpu || n > most_sums) return EYES_NOTE("counts of a visibility query that can't be added: the game sees the left eye's");
  l.sums.push_back({heap, q, type, first, count, to, offset});
}

// ---------------------------------------------------------------- recording
Allocator* allocator_of(A* allocator, D3D12_COMMAND_LIST_TYPE type) {
  if (auto* a = g_allocators.find(allocator)) return a;
  auto* a = new Allocator;
  if (FAILED(real<&D::CreateCommandAllocator>(g_device.Get(), type, IID_PPV_ARGS(&a->right)))) EYES_NOTE("no second command allocator");
  a->left = allocator;
  g_allocators.set(allocator, a);
  EYES_AFTER(allocator, A, Reset, [](A* self, HRESULT hr) {
    if (auto* own = g_allocators.find(self); own && own->right && SUCCEEDED(hr)) let_go(*own), real<&A::Reset>(own->right.Get());
  });
  watch(allocator, [](void* p) {
    auto* gone = static_cast<Allocator*>(p);
    g_allocators.drop(gone->left, gone);
    let_go(*gone), gone->right.Reset();
  }, a);
  return a;
}
void begin(List& l, A* allocator, ID3D12PipelineState* pipeline) {
  Gate gate;
  l.active = false, l.open = true, l.looks = g_set.tracing && rays_lately();
  l.changes.clear(), l.uses.clear(), l.sums.clear(), l.copies.clear(), l.sent.clear(), l.turns.clear(), l.lamps.clear(), l.huds.clear(), l.items.clear(), l.map.clear(), l.upscaled_in = ~0u;
  l.bound = {};
  l.shared = {};
  boxes::begin(l.met);
  l.gbuffer = l.rays = l.traces = l.builds = l.rebuilds = l.predicated = false;
  l.stage[0] = l.stage[1] = {}, l.heaps[0] = l.heaps[1] = nullptr;
  uses(l, l.pipeline = pipeline_of(l.object = pipeline));
  if (!g_set.stereo) return;
  auto* a = allocator_of(allocator, l.type);
  if (!a->right) return;
  const HRESULT hr = l.right ? real<&L::Reset>(l.right.Get(), a->right.Get(), pipeline)
                             : real<&D::CreateCommandList>(g_device.Get(), 0u, l.type, a->right.Get(), pipeline, IID_PPV_ARGS(&l.right));
  l.active = SUCCEEDED(hr);
  if (l.active) l.from = a;
  if (!l.active) EYES_NOTE("no second command list: 0x%08lx", hr);
}
HRESULT WINAPI reset(L* self, A* allocator, ID3D12PipelineState* pipeline) {
  const auto hr = real<&L::Reset>(self, allocator, pipeline);
  if (auto* l = list_of(self); l && SUCCEEDED(hr)) begin(*l, allocator, pipeline);
  return hr;
}

// ---------------------------------------------------------------- submission
// A block of constants. A frame is submitted in several parts, on two queues, and each knows only its own pipelines: what one
// of them has moved must stay moved while the content is the same, because the GPU may not have read it yet.
struct alignas(64) Block {  // the lookup needs only the first line of most
  Res* res{};
  UINT64 va{};
  // This submission's.
  UINT64 serial{};
  const Pipeline* last{};  // that used it, and in which space: a table is often read by many draws, one after the other
  UINT last_space{};
  UINT order{};  // of its first use in the submission
  UINT wanted{};
  UINT size{};
  bool main{};  // bound where the main camera is
  bool ruled{};  // `own` isn't empty
  unsigned frame{};  // copied or compared last
  Moves moves;  // what it was moved by
  std::vector<const Rule*> rules;  // of all groups
  std::vector<float> left, before;  // as the game wrote it, and as it was at the last write
  std::vector<UINT> rows;  // that are moved in the right eye's
  // The CPU reads and writes the first `head` bytes, all that a rule can move. The rest, if any, is copied by the GPU: in `rest_frame` up to
  // `rest_to`, on the queues of `rest_on`.
  UINT head{}, rest_to{};
  UINT64 first{};  // who used it first in this frame: see Learned
  unsigned rest_frame{};
  UINT rest_on{};
  struct Rest {  // copies that may still be to come: where the first of them starts, and the last list with one on each queue
    UINT from{~0u};
    UINT64 by[tails::queues]{};
    bool done() const {
      for (int q = 0; q < tails::queues; ++q)
        if (!tails::done(q, by[q])) return false;
      return true;
    }
    void add(UINT at, int queue, UINT64 serial) { from = std::min(from, at), by[queue] = serial; }
  } rest, later;  // later: those that start behind `rest`, once `head` has grown
  // This submission's too.
  bool changed{};
  UINT64 moved{};  // the groups of which something moved
  bool refused{};  // it would have changed something that is no coordinate
  bool again{};    // the GPU may be reading it already: rows are only added
  std::vector<const Rule*> own;
  // For the glide's count alone:
  UINT64 read_by[glide::queues]{};  // the last submission on each queue that read it
  unsigned held_in{}, held_for{}, step{};
  bool met{}, held{};               // in this submission
  bool once_more{};                 // it was used in this frame before
  std::vector<glide::Row> judged;
};
// The same into what was read the last time; false: it is still the same. For cached memory only.
__attribute__((target("sse4.1"))) bool read_changes(float* to, const char* from, size_t bytes) {
  const auto* f = reinterpret_cast<const __m128i*>(from);
  auto* t = reinterpret_cast<__m128i*>(to);
  bool changed = false;
  for (size_t i = 0; i < bytes / 16; i += 4) {  // blocks are 256 bytes, or several times that
    __m128i now[4], other = _mm_setzero_si128();
    for (int k = 0; k < 4; ++k) now[k] = _mm_stream_load_si128(const_cast<__m128i*>(f + i + k));
    if (!changed) {
      for (int k = 0; k < 4; ++k) other = _mm_or_si128(other, _mm_xor_si128(now[k], _mm_loadu_si128(t + i + k)));
      if (_mm_testz_si128(other, other)) continue;
      changed = true;
    }
    for (int k = 0; k < 4; ++k) _mm_storeu_si128(t + i + k, now[k]);
  }
  return changed;
}
void WINAPI barrier(L* self, UINT n, const D3D12_RESOURCE_BARRIER* b) {
  if (t_alone) return real<&L::ResourceBarrier>(self, n, b);
  if (auto* l = list_of(self); l && l->active && particles::touched(l->shared, n, b)) settle(*l);
  if (record::wanted())
    if (auto* l = list_of(self); l && l->active) {
      Gate gate;
      record::before(self, l->right.Get(), n, b, l->copies);
    }
  real<&L::ResourceBarrier>(self, n, b);
  Fault fault;
  if (auto* l = list_of(self)) {
    changes(*l, n, b);
    if (l->active) barriers(*l, n, b);
  }
}
void WINAPI copy_buffer(L* self, ID3D12Resource* to, UINT64 a, ID3D12Resource* from, UINT64 b, UINT64 n) {
  settle(self);
  real<&L::CopyBufferRegion>(self, to, a, from, b, n);
  if (t_alone) return;
  Fault fault;
  feeds(to, from);
  copied_into(self, to);
  if (interface_::keeps())
    if (auto* l = list_of(self)) interface_::copied(l->items, to, a, from, b, n);
  if (worldmap::on())
    if (auto* l = list_of(self)) worldmap::copied(l->map, to, a, from, b, n);
  if (g_set.tracing)
    if (auto* l = list_of(self)) boxes::copied(l->met, to, a, from, b, n);
  if (auto* l = list_of(self); l && l->active && writes_own(to, from)) {
    if (auto records = lamps::on() ? lamps::take(to, a, from, b, n) : nullptr) {
      real<&L::CopyBufferRegion>(l->right.Get(), source(to), a, records->buffer.Get(), 0ull, n);
      l->lamps.push_back(records);
      std::lock_guard guard(g_kept_lock);
      l->from->lamps.push_back(std::move(records));
      return;
    }
    real<&L::CopyBufferRegion>(l->right.Get(), source(to), a, source(from), b, n);
  }
}
void WINAPI copy_texture(L* self, const D3D12_TEXTURE_COPY_LOCATION* to, UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* from, const D3D12_BOX* box) {
  settle(self);
  real<&L::CopyTextureRegion>(self, to, x, y, z, from, box);
  if (t_alone) return;
  Fault fault;
  feeds(to->pResource, from->pResource);
  copied_into(self, to->pResource);
  if (auto* l = list_of(self); l && l->active && writes_own(to->pResource, from->pResource)) {
    const auto t = at(*to), f = at(*from);
    real<&L::CopyTextureRegion>(l->right.Get(), &t, x, y, z, &f, box);
  }
}
void WINAPI copy_whole(L* self, ID3D12Resource* to, ID3D12Resource* from) {
  settle(self);
  real<&L::CopyResource>(self, to, from);
  if (t_alone) return;
  Fault fault;
  feeds(to, from);
  copied_into(self, to);
  if (interface_::keeps())
    if (auto* l = list_of(self)) interface_::copied(l->items, to, 0, from, 0, ~0ull);
  if (worldmap::on())
    if (auto* l = list_of(self)) worldmap::copied(l->map, to, 0, from, 0, ~0ull);
  if (g_set.tracing)
    if (auto* l = list_of(self)) boxes::copied(l->met, to, 0, from, 0, ~0ull);
  if (auto* l = list_of(self); l && l->active && writes_own(to, from)) real<&L::CopyResource>(l->right.Get(), source(to), source(from));
}
void WINAPI resolve_queries(L* self, ID3D12QueryHeap* heap, D3D12_QUERY_TYPE type, UINT first, UINT count, ID3D12Resource* to, UINT64 offset) {
  settle(self);
  real<&L::ResolveQueryData>(self, heap, type, first, count, to, offset);
  Fault fault;
  if (type == D3D12_QUERY_TYPE_OCCLUSION || type == D3D12_QUERY_TYPE_BINARY_OCCLUSION) feeds(to, nullptr);
  if (auto* l = list_of(self); l && l->active) resolve(*l, heap, type, first, count, to, offset);
}
HRESULT WINAPI close(L* self) {
  if (auto* l = list_of(self)) {
    if (l->active) {
      settle(*l);
      if (!l->sums.empty()) add_up(*l);
      if (FAILED(real<&L::Close>(l->right.Get()))) l->active = false, EYES_NOTE("a second list can't be closed: only the left eye is drawn");
    }
    l->open = false;
  }
  return real<&L::Close>(self);
}
// What DLSS records on NVIDIA cards doesn't pass through the list's own methods, but through vkd3d-proton's extension of it
// (its public header vkd3d_command_list_vkd3d_ext.idl). Not repeated yet: only noticed.
constexpr GUID extended[] = {{0x77a86b09, 0x2bea, 0x4801, {0xb8, 0x9a, 0x37, 0x64, 0x8e, 0x10, 0x4a, 0xf1}},
                             {0xd53b0028, 0xafb4, 0x4b65, {0xa4, 0xf1, 0x7b, 0x0d, 0xaa, 0xa6, 0x5b, 0x4f}}};
constexpr size_t launch_slot = 4, launch_slot2 = 5;
HRESULT WINAPI launch(IUnknown* self, void* code, UINT x, UINT y, UINT z, const void* p, UINT n) {
  if (!t_alone) other_code_drew();
  return aco::orig<decltype(launch)>(self, launch_slot)(self, code, x, y, z, p, n);
}
HRESULT WINAPI launch2(IUnknown* self, void* code, UINT x, UINT y, UINT z, UINT shared, const void* p, UINT n, const void* raw, UINT m) {
  if (!t_alone) other_code_drew();
  return aco::orig<decltype(launch2)>(self, launch_slot2)(self, code, x, y, z, shared, p, n, raw, m);
}
// Seen also while 3D is off: with ray tracing it may not come on.
// The right eye builds nothing: it traces against what the left one has built. Resynced's rays start at places in the world and its CPU lists the
// things in it, so nothing there hangs on the eye; and it builds only when that changes, so a copy would stay empty after a switch to 3D.
using Structure = D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC;
using Written = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC;
// The right eye's rays run after the whole of the left one's list. So a list that traces and then builds would write what they still read, or read it half
// written: the game's own barriers are for its own order. Hence one for everything before each build and one behind it, on the game's list.
template <class F>
void builds(L4* self, F&& work) {
  if (t_alone) return work();
  settle(self);
  rays_traced();
  auto* l = list_of(self);
  if (l) l->rays = l->builds = true, l->rebuilds |= l->traces;
  const bool guard = l && l->active && g_set.fault != Settings::bare;
  D3D12_RESOURCE_BARRIER all{};
  all.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  if (guard) real<&L::ResourceBarrier>(self, 1u, &all);
  work();
  if (guard) real<&L::ResourceBarrier>(self, 1u, &all);
}
void WINAPI build(L4* self, const Structure* d, UINT n, const Written* w) {
  if (g_set.tracing && !t_alone && d)
    if (auto* l = list_of(self)) boxes::built(l->met, *d);
  builds(self, [&] { real<&L4::BuildRaytracingAccelerationStructure>(self, d, n, w); });
}
void WINAPI copy_built(L4* self, UINT64 to, UINT64 from, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE m) {
  builds(self, [&] { real<&L4::CopyRaytracingAccelerationStructure>(self, to, from, m); });
}
std::mutex g_submitting;
camera::Main g_camera;
// For who records while another thread submits.
std::atomic<float> g_across{}, g_apart{};  // the projection's first number; metres between the eyes
std::atomic<unsigned> g_moves_changed{};
std::vector<Block*> g_touched;
UINT64 g_submission{};

// The lookup of a submission's blocks is shared too, without a lock: each address belongs to one of the shards, and a shard to one thread at a time.
struct Want {  // a constant view that a submission reads
  UINT64 va;
  const Use* use;
  UINT size, base;
  UINT order;  // of all in its part
};
constexpr UINT shards = 8;
struct alignas(64) Shard {
  std::unordered_map<UINT64, Block> blocks;  // which stay in place
  std::vector<Block*> touched;
  // The blocks of the last lookups. Whoever removes some from `blocks` empties this.
  struct Known {
    UINT64 va;
    Block* block;
  } known[2048]{};
  void forget() { std::fill(std::begin(known), std::end(known), Known{}); }
} g_shards[shards];
UINT64 mixed(UINT64 va) { return (va >> 8) * 0x9e3779b97f4a7c15ull; }
Shard& shard_of(UINT64 va) { return g_shards[mixed(va) >> 61]; }
Shard::Known& known_at(UINT64 va) { return shard_of(va).known[mixed(va) >> 50 & 2047]; }
struct Part {  // some of the submission's uses, in order, and what they read
  std::vector<std::pair<const Use*, const Use*>> uses;
  std::vector<Want> wants[shards];
};
std::vector<Part> g_parts(8);
void collect(size_t part) {
  auto& p = g_parts[part];
  for (auto& w : p.wants) w.clear();
  UINT order = UINT(part) << 24;
  const auto want = [&](UINT64 va, const Use& u, UINT size, UINT base) { p.wants[mixed(va) >> 61].push_back({va, &u, size, base, order++}); };
  for (const auto& [first, last] : p.uses)
    for (const auto* use = first; use != last; ++use) {
      const auto& u = *use;
      // Descriptors lie all over the memory: what comes a few steps later is fetched ahead.
      if (last - use > 12 && use[12].heap && use[12].at < use[12].heap->constants.size()) _mm_prefetch(reinterpret_cast<const char*>(&use[12].heap->constants[use[12].at]), _MM_HINT_T0);
      if (!u.heap) {
        if (auto* r = rule_at(u.pipeline, u.base, u.space); r && u.at) want(u.at, u, r->size, u.base);
        continue;
      }
      for (UINT j = 0; j < u.count && u.at + j < u.heap->constants.size(); ++j)
        if (const auto& c = u.heap->constants[u.at + j]; c.va && c.size) want(c.va, u, c.size, u.base + j);
    }
}
std::mutex g_moves_lock;
Moves g_moves;  // as last published
// Changes only between frames (move_by), so that all submissions of a frame move the same rows by the same distance.
struct {
  unsigned frame{~0u};
  Moves moves;
} g_moving;  // g_submitting
// Bytes from a block's start that a field at one of the rule's rows can reach. The search looks at a few rows more than it finds.
UINT reach(const Rule& rule, UINT size) {
  constexpr UINT more = 8;
  UINT rows = 0;
  for (const auto& s : rule.spans) {
    if (s.to >= size / 16) return size;
    rows = std::max(rows, s.to + more);
  }
  for (const UINT c : rule.clips) rows = std::max(rows, c + more);
  for (const auto* spans : {&rule.relatives, &rule.places})
    for (const auto& s : *spans) {
      if (s.to >= size / 16) return size;
      rows = std::max(rows, s.to + 1);
    }
  return std::min(rows * 16, size);
}
std::atomic<UINT> g_late{};
// A rule that joins after the GPU was told to copy its rows comes too late for that frame. From then on every block that is first used by the same
// pipeline in the same place has these rows read by the CPU at once. Threads read this while one of them adds to it; what is lost comes again.
struct Learned {
  std::atomic<UINT64> keys[1024]{};
  std::atomic<UINT> heads[1024]{};
  std::atomic<bool> any{};
  static UINT64 key(const Use& u, UINT base, UINT size) { return (mixed(UINT64(u.pipeline) << 4) ^ mixed((UINT64(u.space) << 40 | UINT64(base) << 32 | size) << 8)) | 1; }
  UINT head(UINT64 key) const {
    for (UINT i = key >> 54, n = 0; n < 1024; ++n, i = (i + 1) % 1024) {
      const auto k = keys[i].load(std::memory_order_relaxed);
      if (k == key) return heads[i].load(std::memory_order_relaxed);
      if (!k) break;
    }
    return 0;
  }
  void add(UINT64 key, UINT head) {
    static std::mutex lock;
    std::lock_guard guard(lock);
    for (UINT i = key >> 54, n = 0; n < 1024; ++n, i = (i + 1) % 1024) {
      const auto k = keys[i].load(std::memory_order_relaxed);
      if (k && k != key) continue;
      heads[i].store(std::max(heads[i].load(std::memory_order_relaxed), head), std::memory_order_relaxed);
      keys[i].store(key, std::memory_order_relaxed), any = true;
      return;
    }
  }
} g_learned;
int g_rest_queue{-1};  // of this submission; -1: the CPU does everything
UINT head_of(Block& b) {
  const bool whole = g_rest_queue < 0 || !b.res->gpu_fills || g_set.check || record::blocks_now();
  const auto need = [&](const Rule& r) { return r.in(g_moving.moves.groups) && !r.look ? (reach(r, b.wanted) + tails::page - 1) / tails::page * tails::page : 0; };
  UINT head = b.main ? tails::page * 3 : 0;  // what tells the main view from another
  for (auto* r : b.rules) head = std::max(head, need(*r));
  for (auto* r : b.own) head = std::max(head, need(*r));
  if (b.frame == g_moving.frame) head = std::max(head, b.head);  // only more, while the GPU may read it
  if (g_learned.any.load(std::memory_order_relaxed)) head = std::max(head, g_learned.head(b.first));
  if (head > b.rest.from) {
    while (b.rest.from != ~0u && b.rest.done()) b.rest = std::exchange(b.later, {});
    // The GPU may still be about to copy the game's rows over ours. Not if the content is new: before a game writes, it waits for the GPU.
    // Else this rule has to wait, while the next copies start behind its rows already.
    if (std::erase_if(b.own, [&](auto* r) { return need(*r) > b.rest.from && std::find(b.rules.begin(), b.rules.end(), r) == b.rules.end(); })) ++g_late, g_learned.add(b.first, head);
  }
  return whole ? b.wanted : std::min(head, b.wanted);
}
void touch(const Want& w) {
  const auto& u = *w.use;
  const UINT64 va = w.va;
  const UINT size = w.size, base = w.base;
  auto& known = known_at(va);
  if (known.va != va || !known.block) known = {va, &shard_of(va).blocks[va]};
  auto& b = *known.block;
  const bool cares = u.pipeline && !base && (u.space >= 64 || u.pipeline->spaces >> u.space & 1);  // it can have a rule for this
  if (b.serial == g_submission && size <= b.wanted && (!cares || (b.last == u.pipeline && b.last_space == u.space)) && (b.main || base != camera::layout.base || u.space != camera::layout.space)) return;
  if (b.serial != g_submission) {
    b.serial = g_submission, b.wanted = 0, b.last_space = ~0u, b.order = w.order;
    if (b.ruled) b.own.clear(), b.ruled = false;
    auto* r = res_at(va);
    r = r && r->upload && r->cpu_right ? r : nullptr;
    if (b.frame != g_moving.frame) b.first = g_rest_queue < 0 ? 0 : Learned::key(u, base, size);
    if (!b.va || r != b.res) b.va = va, b.res = r, b.size = 0, b.main = false, b.rules.clear(), b.left.clear();
    shard_of(va).touched.push_back(&b);
  }
  if (!b.res) return;
  // A block that is bound without a descriptor has the rule's size, which needn't be whole rows: its last one belongs to it all the same.
  b.wanted = UINT(std::min<UINT64>((std::max(b.wanted, size) + 15) & ~15u, b.res->va + b.res->size - va)) & ~15u;
  b.main |= base == camera::layout.base && u.space == camera::layout.space;
  if (cares) b.last = u.pipeline, b.last_space = u.space;
  if (cares)
    for (auto* r : u.pipeline->rules)
      if (r->space == u.space && r->fits(size) && std::find(b.own.begin(), b.own.end(), r) == b.own.end()) b.own.push_back(r), b.ruled = true;
}
void look_up(size_t shard) {
  g_shards[shard].touched.clear();
  for (UINT part = 0; part < g_parts.size(); ++part) {
    const auto& wants = g_parts[part].wants[shard];
    for (size_t i = 0, all = wants.size(); i < all; ++i) {
      if (i + 16 < all) _mm_prefetch(reinterpret_cast<const char*>(&known_at(wants[i + 16].va)), _MM_HINT_T0);
      if (i + 6 < all)
        if (const auto& k = known_at(wants[i + 6].va); k.va == wants[i + 6].va && k.block) _mm_prefetch(reinterpret_cast<const char*>(k.block), _MM_HINT_T0);
      touch(wants[i]);
    }
  }
  for (auto* b : g_shards[shard].touched) {
    if (!b->res) continue;
    b->head = head_of(*b);
    if (!b->head) b->frame = g_moving.frame, b->moves = g_moving.moves, b->size = 0, b->changed = false, b->left.clear(), b->rows.clear(), b->rules.clear();
  }
}
// Threads that share the blocks of a submission with the one that submits: 2.4 MB in Resynced's frame. Waking them takes longer than most
// submissions, so they are roused while the blocks are still being looked for, and stay awake, without sleeping, until all is written.
class Helpers {
  std::atomic<unsigned> round_{}, job_{};
  std::atomic<int> in_{};
  std::atomic<bool> awake_{}, open_{};
  std::atomic<size_t> next_{};
  size_t n_{}, at_once_{};
  int most_{};
  void (*work_)(size_t){};
  bool roused_{};
  void take() {
    _mm_mfence();  // what the game has written is read from the memory, not from a line that was fetched before
    for (size_t i; (i = next_.fetch_add(at_once_)) < n_;)
      for (size_t k = i; k < std::min(i + at_once_, n_); ++k) work_(k);
    _mm_sfence();  // and what we have written is there before the GPU is told
  }
  static DWORD WINAPI run(void* p) {
    auto& h = *static_cast<Helpers*>(p);
    for (unsigned seen = 0, done = 0;;) {
      while (h.round_.load() == seen) WaitOnAddress(&h.round_, &seen, sizeof(seen), INFINITE);
      seen = h.round_.load();
      while (h.awake_) {
        const unsigned job = h.job_;
        if (job == done || !h.open_) {
          YieldProcessor();
          continue;
        }
        // First in, then a look whether the door is open: share() does it the other way round.
        if (h.in_.fetch_add(1) < h.most_ && h.open_) h.take();
        --h.in_;
        done = job;
      }
    }
  }
  bool started() {
    static const bool all = [this] {
      for (int i = 0; i < g_set.helpers; ++i) {
        HANDLE t = CreateThread(nullptr, 0, run, this, 0, nullptr);
        if (!t) return false;
        CloseHandle(t);
      }
      return g_set.helpers > 0;
    }();
    return all && g_set.fault != Settings::alone;
  }

 public:
  void rouse() {
    if (roused_ || !started()) return;
    roused_ = awake_ = true;
    ++round_;
    WakeByAddressAll(&round_);
  }
  void rest() { roused_ = awake_ = false; }
  // Doesn't wait for a helper that hasn't woken up: a game can keep every core busy. worth: whether the work is long enough to wake them.
  bool share(size_t n, bool worth, size_t at_once, void (*work)(size_t), int most = 99) {  // most: helpers at a time. True: they were asked
    if (worth && n > 1) rouse();
    if (!worth || n < 2 || !roused_) {
      _mm_mfence();
      for (size_t i = 0; i < n; ++i) work(i);
      _mm_sfence();
      return false;
    }
    n_ = n, at_once_ = at_once, work_ = work, most_ = most, next_ = 0;
    ++job_;
    open_ = true;
    take();
    open_ = false;
    while (in_) YieldProcessor();
    return true;
  }
} g_helpers;
// A block can be bound again later in the frame, by a shader with rules of its own: which ones isn't known before. The GPU may be
// reading what was submitted, so then rows are only added, and all others stay as they are (`again`). So does a block that lies there
// unchanged since an earlier frame.
LONGLONG ticks() {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return t.QuadPart;
}
// Whether a glide could give this block another distance now, at its first use in a frame. Its moved rows are looked at alone: a view can reach into its neighbour,
// which the game may write anew while the card still reads these.
UINT64 g_done[glide::queues];  // before the blocks are read
std::atomic<LONGLONG> g_counting{};  // ticks, of all threads together
unsigned g_camera_in{~0u};           // the frame whose submissions brought g_camera: one that comes before the main view's block still meets the last frame's
bool camera_is_now() { return g_camera_in == g_moving.frame || g_set.fault == Settings::stale; }
template <class Copy>
bool counted(Block& b, Copy copy) {
  thread_local std::vector<float> rows;
  b.met = b.held = false, b.once_more = b.frame == g_moving.frame;
  if (b.frame == g_moving.frame || b.rows.empty() || !b.size || (*std::max_element(b.rows.begin(), b.rows.end()) + 1) * 4 > b.left.size()) return copy(b);
  rows.clear();
  const auto old = b.rows;
  for (const UINT r : old) rows.insert(rows.end(), b.left.begin() + ptrdiff_t(r * 4), b.left.begin() + ptrdiff_t(r * 4 + 4));
  const auto t = ticks();
  const bool result = copy(b);
  const auto copied = ticks() - t;
  bool same = b.size > 0;
  for (size_t i = 0; same && i < old.size(); ++i) same = (old[i] + 1) * 16 <= b.size && !memcmp(&b.left[old[i] * 4], &rows[i * 4], 16);
  if (g_set.fault == Settings::whole) same &= !result;
  bool reads = false;
  for (int q = 0; q < glide::queues; ++q) reads |= b.read_by[q] > g_done[q];
  b.met = true, b.held = same && reads;
  g_counting.fetch_add(ticks() - t - copied, std::memory_order_relaxed);
  return result;
}
bool copy_block(Block& b) {  // true: the right eye's must be written
  const bool new_rules = std::any_of(b.own.begin(), b.own.end(), [&](auto* r) { return std::find(b.rules.begin(), b.rules.end(), r) == b.rules.end(); });
  const bool alike = b.size && b.moves == g_moving.moves, known = !new_rules && b.size >= b.head && alike;
  // What was submitted in this frame can't have changed: the GPU may still read it.
  const bool submitted = b.frame == g_moving.frame;
  if (known && submitted) return false;
  const UINT size = b.head;
  const char* from = b.res->cpu_left + (b.va - b.res->va);
  if (b.res->cached && !submitted && b.size == size && size % 64 == 0) {  // nearly all blocks
    const bool same = !read_changes(b.left.data(), from, size);
    b.frame = g_moving.frame;
    if (same && known) return false;
    b.again = alike && same && g_set.fault != Settings::rewrite;
    if (b.again) b.before = b.left;
    else if (!same) b.rules.clear();
    for (auto* r : b.own)
      if (std::find(b.rules.begin(), b.rules.end(), r) == b.rules.end()) b.rules.push_back(r);
    b.moves = g_moving.moves;
    return true;
  }
  const auto* now = reinterpret_cast<const float*>(from);
  if (!b.res->cached) {
    thread_local std::vector<float> read;
    read.resize(size / 4);
    read_upload(read.data(), from, size);
    now = read.data();
  }
  const bool same = b.size && !memcmp(now, b.left.data(), std::min(b.size, size));
  b.frame = g_moving.frame;
  if (same && known) return false;
  b.again = alike && (same || submitted) && g_set.fault != Settings::rewrite;
  if (b.again) b.before = b.left;
  else if (!same) b.rules.clear(), b.size = 0;
  for (auto* r : b.own)
    if (std::find(b.rules.begin(), b.rules.end(), r) == b.rules.end()) b.rules.push_back(r);
  if (size >= b.size || b.head < b.wanted) b.left.assign(now, now + size / 4), b.size = size;
  else std::copy_n(now, size / 4, b.left.begin());
  b.moves = g_moving.moves;
  return true;
}
void write_block(Block& b) {
  b.moved = 0, b.refused = false;
  thread_local std::vector<const Rule*> on;
  on.clear();
  for (auto* r : b.rules)
    if (r->in(b.moves.groups)) on.push_back(r);
  if (!b.again && on.empty() && !g_set.check) {  // most blocks
    b.rows.clear();
    memcpy(b.res->cpu_right.load(std::memory_order_relaxed) + (b.va - b.res->va), b.left.data(), b.size);
    return;
  }
  thread_local std::vector<float> moved;
  moved = b.left;
  auto* data = moved.data();
  // Rows that aren't as they were at the last write are new.
  const auto stays = [&](UINT row) { return b.again && (row + 1) * 4 <= b.before.size() && !memcmp(&b.left[row * 4], &b.before[row * 4], 16); };
  if (b.again) std::erase_if(b.rows, [&](UINT row) { return !stays(row); });
  else b.rows.clear();
  std::vector<camera::Field> fields;
  if (b.moves.distance && g_camera.known && (!on.empty() || g_set.check)) {
    camera::Main own;
    const bool other = b.main && camera::read(data, b.size / 4, own) == camera::View::other;
    if (!other) {
      // Listed and there: a row that doesn't hold the camera, or isn't read as one, stays.
      // Most blocks of a kind have the same rules, one after the other.
      thread_local std::vector<const Rule*> last;
      thread_local std::vector<uint32_t> starts;
      if (on != last) last = on, starts = rows::starts(on);
      std::vector<camera::Field> stay;
      for (const auto& f : camera::find(data, b.size / 4, g_camera, starts)) rows::sort(on, f, fields, stay);
      if (glide::counts() && glide::judges(g_camera)) {
        if (camera_is_now()) glide::judge(on, fields, b.size, b.judged);
        else for (auto* r : on) b.judged.push_back({r, ~0u, glide::Row::early});
      }
      if (g_set.check) {  // the whole block, slowly
        std::vector<camera::Field> all, listed;
        stay.clear();
        for (const auto& f : camera::find(data, b.size / 4, g_camera)) rows::sort(b.rules, f, listed, stay), rows::sort(on, f, all, listed);
        for (const auto& f : stay) EYES_NOTE("row %u of a block of %u bytes holds the camera, and no rule lists it", f.at / 4, b.size);
        if (camera::describe(all) != camera::describe(fields))
          EYES_NOTE("a block of %u bytes: only at listed rows [%s], in the whole block [%s]", b.size, camera::describe(fields).c_str(), camera::describe(all).c_str());
      }
      // Matrices to clip space that can carry an object: a rule alone says where. Not where the search has found the camera's own.
      for (auto* r : on)
        for (const UINT row : r->clips) {
          const camera::Field f{row * 4, camera::Kind::clip, 1, r->clips.size() > 1 && row == r->clips.back()};  // of two, the second is the frame before's
          if ((row + 4) * 16 > b.size || std::any_of(fields.begin(), fields.end(), [&](const auto& o) { return f.at >= o.at && f.at < o.at + o.vectors * 4u; })) continue;
          const auto fit = camera::clip_at(data + f.at, g_camera);
          static std::atomic<UINT64> told[2];  // the groups that the log has said it of
          if (fit != camera::Clip::yes)
            if (auto& t = told[fit == camera::Clip::no]; !(t.load(std::memory_order_relaxed) & r->bit) && !(t.fetch_or(r->bit) & r->bit))
              ACO_LOG(fit == camera::Clip::no ? "eyes: %s, row %u: no matrix to clip space, left alone. Said once" : "eyes: %s, row %u: moved, but its depth isn't the main projection's. Said once",
                      r->group.c_str(), row);
          if (fit != camera::Clip::no) fields.push_back(f);
        }
      for (auto* r : on)
        for (const auto& s : r->relatives)
          for (UINT row = s.from; row <= s.to && (row + 1) * 16 <= b.size; row += s.step)
            if (camera::relative_at(data + row * 4) && std::none_of(fields.begin(), fields.end(), [&](const auto& o) { return row * 4 >= o.at && row * 4 < o.at + o.vectors * 4u; }))
              fields.push_back({row * 4, camera::Kind::relative, 1, false});
      for (auto* r : on)
        for (const auto& s : r->places)
          for (UINT row = s.from; row <= s.to && (row + 1) * 16 <= b.size; ++row) {
            if (!camera::place_at(data + row * 4) || std::find(b.rows.begin(), b.rows.end(), row) != b.rows.end()) continue;  // or moved already
            auto* last = fields.empty() ? nullptr : &fields.back();
            if (last && last->kind == camera::Kind::places && last->at / 4 + last->vectors == row && last->vectors < 255) ++last->vectors;
            else fields.push_back({row * 4, camera::Kind::places, 1, false});
          }
      std::erase_if(fields, [&](const camera::Field& f) {  // moved already
        const auto n = std::count_if(b.rows.begin(), b.rows.end(), [&](UINT row) { return row >= f.at / 4 && row < f.at / 4 + f.vectors; });
        if (n && n < f.vectors)
          EYES_NOTE("%s in a block of %u bytes: %d of its rows were moved before by another rule, so the rest stays", camera::describe({f}).c_str(), b.size, int(n));
        return n != 0;
      });
      camera::move(data, fields, g_camera, b.moves.distance);
      // Else the right eye gets the block as the game wrote it; if that was submitted already, only without the rows that came now.
      b.refused = !rows::coordinates_only("eyes", b.left.data(), data, fields, on, b.moves.distance);
      if (b.refused) fields.clear();
      for (const auto& f : fields)
        for (auto* r : on)
          if (r->moves(f)) b.moved |= r->bit;
    }
  }
  std::vector<UINT> added;
  for (const auto& f : fields)
    for (UINT i = 0; i < f.vectors; ++i) added.push_back(f.at / 4 + i);
  auto* to = b.res->cpu_right.load(std::memory_order_relaxed) + (b.va - b.res->va);
  if (!b.again) memcpy(to, data, b.size);
  else
    for (UINT row = 0; row < b.size / 16; ++row)
      if (!stays(row) || std::find(added.begin(), added.end(), row) != added.end()) memcpy(to + row * 16, data + row * 4, 16);
  b.rows.insert(b.rows.end(), added.begin(), added.end());
}
// Where a submission's time goes, logged every 512 frames ([eyes] report=).
struct Spent {
  LONGLONG find, read, move;
  struct {
    LONGLONG time;
    UINT64 bytes, times;
  } reads[2];  // by one thread, with helpers
  UINT64 uses, blocks, written, submissions;
  tails::Copied copied;
  LONGLONG copy;
  UINT64 moved[64], refused, joined;  // blocks, by the bit of a group; joined: rows added to one that was submitted
  unsigned since, moved_since;  // moved_since: also the last change of what moves
} g_spent;
// Which views' blocks came in a frame. While the lens changes, the block names the one before beside its own; whether that is so in the game too is what `followed` tells.
bool same_lens(double a, double b) { return std::abs(a - b) <= 1e-3 * std::abs(b); }
struct Views {  // g_submitting
  unsigned frame{}, frames{}, only_others{}, zooming{}, followed{}, two{};
  bool any_main{}, any_other{}, said{};
  camera::Main now, last;
  void turn() {
    if (frame == g_frame) return;
    if (any_main || any_other) {
      ++frames, only_others += !any_main;
      if (any_main && std::abs(now.across - now.across_before) > 1e-4 * now.across) ++zooming, followed += last.known && std::abs(now.across_before - last.across) < 1e-4 * last.across;
      if (any_main) last = now;
    }
    frame = g_frame, any_main = any_other = false;
  }
  void main(const camera::Main& m) {
    turn();
    if (!any_main) now = m, any_main = true;
    else if (!same_lens(m.across, now.across)) {
      ++two;
      if (!std::exchange(said, true))
        ACO_LOG("eyes: frame %u: two views of the picture's shape with different lenses: %.3f at %.1f %.1f %.1f and %.3f at %.1f %.1f %.1f. Said once", frame, now.across, now.eye[0], now.eye[1], now.eye[2],
                m.across, m.eye[0], m.eye[1], m.eye[2]);
    }
  }
  void other() { turn(), any_other = true; }
  void report(unsigned all) {
    turn();
    ACO_LOG("eyes: the main camera: another lens than the frame before in %u of %u frames, in %u of them the last frame's; other views only in %u, two lenses %u times, no camera's block in %u of all %u frames", zooming, frames,
            followed, only_others, two, all > frames ? all - frames : 0, all);
    frames = only_others = zooming = followed = two = 0;
  }
} g_views;
void report() {
  auto& s = g_spent;
  const unsigned frames = g_frame - s.since;
  if (frames < g_set.report) return;
  LARGE_INTEGER hz;
  QueryPerformanceFrequency(&hz);
  const auto us = [&](LONGLONG t) { return double(t) * 1e6 / double(hz.QuadPart) / frames; };
  ACO_LOG("eyes: constants, per frame: %.0f us to find %.0f blocks in %.0f uses, %.0f us to read them, %.0f us to move and write %.0f", us(s.find),
          double(s.blocks) / frames, double(s.uses) / frames, us(s.read), us(s.move), double(s.written) / frames);
  ACO_LOG("eyes: read, per frame, %d blocks at a time: with up to %d helpers %.1f times, %.0f KB in %.0f us; by one thread %.1f times, %.0f KB in %.0f us", batch(), std::min(g_set.helpers, readers()),
          double(s.reads[1].times) / frames, double(s.reads[1].bytes) / 1024 / frames, us(s.reads[1].time), double(s.reads[0].times) / frames, double(s.reads[0].bytes) / 1024 / frames, us(s.reads[0].time));
  ACO_LOG("eyes: per frame: %.1f submissions; the GPU copies %.0f KB in %.0f pieces, %.0f us to list them, while others read; %u times a rule came too late since the last line", double(s.submissions) / frames,
          double(s.copied.bytes) / 1024 / frames, double(s.copied.runs) / frames, us(s.copy), g_late.exchange(0));
  g_views.report(frames);
  lamps::report(frames);
  particles::report(frames);
  if (const unsigned n = left_shared()) ACO_LOG("eyes: %u buffers filled from the skinning stay shared", n);
  if (g_moving.moves.distance != 0) {
    std::string text;
    for (int i = 0; i < 64; ++i)
      if (s.moved[i]) text += " " + rows::names({UINT64(1) << i}) + " " + std::to_string(s.moved[i]);
    ACO_LOG("eyes: blocks moved in %u frames:%s; %llu left alone because of a value that is no coordinate, %llu with rows added after their first use", g_frame - s.moved_since,
            text.empty() ? " none" : text.c_str(), (unsigned long long)s.refused, (unsigned long long)s.joined);
  }
  s = {}, s.since = s.moved_since = g_frame;
}
// What this frame's work reads, for [eyes] record=: the main camera's block and b0/space4 of what draws the G-buffer, and what the group `look` names.
void write_down(UINT n, ID3D12CommandList* const* lists) {
  for (UINT i = 0; i < n; ++i) {
    auto* l = g_lists.find(lists[i]);
    if (!l || !l->active) continue;
    for (const auto& u : l->uses) {
      if (u.base || !u.heap || u.at >= u.heap->constants.size()) continue;
      const auto& c = u.heap->constants[u.at];
      const auto& blocks = shard_of(c.va).blocks;
      const auto found = blocks.find(c.va);
      if (!c.size || found == blocks.end() || !found->second.res || found->second.size < c.size) continue;
      const auto& b = found->second;
      const bool named = u.pipeline && std::any_of(u.pipeline->rules.begin(), u.pipeline->rules.end(), [&](auto* r) { return r->look && r->space == u.space && r->fits(c.size); });
      if (!named && !(u.gbuffer && (u.space == camera::layout.space || u.space == 4))) continue;
      record::block(c.va, named ? "look" : "g-buffer", u.pipeline, u.space, b.left.data(), reinterpret_cast<const float*>(b.res->cpu_right.load() + (b.va - b.res->va)), c.size);
    }
  }
}
// By address, as the card's memory is read best (a guess); and views that overlap show, which the GPU's copies can't take: a copy of what lies
// behind the head of one would go over the moved rows of the next, and so would the CPU's. So each byte goes with the view that begins last: the
// one before ends there, and what it had beyond the other's end goes with the other. A row that only the first one's shader moves stays as it is
// if it lies in the second. Only views of one submission are compared. None were found in five captured frames of Resynced.
void in_order() {
  static std::vector<std::pair<UINT64, Block*>> by;
  by.clear();
  for (auto* b : g_touched) by.push_back({b->va, b});
  std::sort(by.begin(), by.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  Block* before{};
  for (size_t i = 0; i < by.size(); ++i) {
    auto* b = g_touched[i] = by[i].second;
    if (before && before->va + before->wanted > b->va) {
      EYES_NOTE("constants at 0x%llx, %u bytes, reach into those at 0x%llx: the first of them ends where the second begins", (unsigned long long)before->va, before->wanted, (unsigned long long)b->va);
      const UINT64 end = before->va + before->wanted;
      before->wanted = UINT(b->va - before->va), before->head = std::min(before->head, before->wanted);
      if (before->size > before->wanted) before->left.resize(before->wanted / 4), before->size = before->wanted;  // it was read whole in an earlier frame
      if (end > b->va + b->wanted) {
        const bool all = b->head == b->wanted;
        b->wanted = UINT(end - b->va);
        if (all) b->head = b->wanted;
      }
    }
    before = b;
  }
}
// What the CPU leaves out: first on the list for the GPU. If that can't be made, the CPU does it after all. One thread does this while the others read.
ID3D12CommandList* copy_rest() {
  const auto t = ticks();
  const int q = g_rest_queue;
  static std::vector<Block*> rest;
  rest.clear();
  for (auto* b : g_touched) {
    if (b->rest_frame != g_moving.frame) b->rest_frame = g_moving.frame, b->rest_on = 0;
    if (b->head >= b->wanted) continue;
    if (b->rest_on >> q & 1 && b->rest_to >= b->wanted) continue;
    if (b->rest_to < b->wanted) b->rest_on = 0;
    b->rest_to = b->wanted, b->rest_on |= 1u << q;
    const UINT64 at = b->va - b->res->va;
    if (g_set.fault != Settings::rest) tails::add(q, b->res, at + b->head, at + b->wanted);
    rest.push_back(b);
  }
  auto* list = tails::close(q, g_spent.copied);
  if (list) {
    for (auto* b : rest) (b->rest.from == ~0u || b->head <= b->rest.from ? b->rest : b->later).add(b->head, q, tails::serial(q));
  } else if (g_set.fault != Settings::rest) {
    for (auto* b : rest) {
      const UINT64 at = b->va - b->res->va + b->head;
      std::vector<float> data((b->wanted - b->head) / 4);
      read_upload(data.data(), b->res->cpu_left + at, data.size() * 4);
      memcpy(b->res->cpu_right.load(std::memory_order_relaxed) + at, data.data(), data.size() * 4);
    }
    if (!rest.empty()) EYES_NOTE("the GPU's copies of constants can't be listed: the CPU does it"), _mm_sfence();
  }
  g_spent.copy += ticks() - t;
  return list;
}
// After all blocks of a submission are written.
void count_blocks(Q* queue, int on, const std::vector<Block*>& read, const std::vector<Block*>& changed) {
  const auto t = ticks();
  for (auto* b : read) {
    if (!b || !std::exchange(b->met, false)) continue;
    if (b->held) b->held_for = b->held_in + 1 == g_moving.frame ? b->held_for + 1 : 1, b->held_in = g_moving.frame;
    glide::met(b->last, b->wanted, b->held, b->held_for, b->step);
  }
  for (auto* b : changed) {
    // Not for a rule that joins later in the frame: the block's older rows have the distance that they had at its first use, held or not.
    if (!b->rows.empty() && !b->held && (!b->once_more || g_set.fault == Settings::lag)) glide::written(b->step);
    if (b->moved && !camera_is_now()) glide::early();
    if (b->again && b->moved) glide::joined(b->once_more);
    if (!b->judged.empty()) glide::judged(b->judged), b->judged.clear();
  }
  for (auto* b : read)
    if (b) b->held = false;
  if (on >= 0 && !(g_set.fault == Settings::direct && queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT)) {
    // Before the lists go out, and the signal comes after them: order_of(queue) is held from here to there.
    const UINT64 value = glide::value(on);
    for (auto* b : g_touched) b->read_by[on] = value;
  }
  glide::took(ticks() - t + g_counting.exchange(0));
}
ID3D12CommandList* constants_for(Q* queue, UINT n, ID3D12CommandList* const* lists) {  // to be submitted before them, if there is one
  std::lock_guard guard(g_submitting);
  const auto t0 = ticks();
  g_moving.frame = g_frame;
  ++g_submission;
  size_t uses = 0;
  for (UINT i = 0; i < n; ++i)
    if (auto* l = g_lists.find(lists[i]); l && l->active) uses += l->uses.size();
  g_spent.uses += uses, ++g_spent.submissions;
  g_rest_queue = uses && gpu_tails() ? tails::open(queue) : -1;
  const bool many = uses >= 256;
  if (many) g_helpers.rouse();
  for (auto& p : g_parts) p.uses.clear();
  size_t given = 0;
  for (UINT i = 0; i < n; ++i) {
    auto* l = g_lists.find(lists[i]);
    if (!l || !l->active) continue;
    for (const Use *at = l->uses.data(), *end = at + l->uses.size(); at != end;) {
      const size_t part = given * g_parts.size() / uses, until = ((part + 1) * uses + g_parts.size() - 1) / g_parts.size();
      const auto* to = at + std::min<size_t>(size_t(end - at), until - given);
      g_parts[part].uses.push_back({at, to});
      given += size_t(to - at), at = to;
    }
  }
  g_helpers.share(g_parts.size(), many, 1, collect);
  g_helpers.share(shards, many, 1, look_up);
  g_touched.clear();
  for (const auto& s : g_shards) g_touched.insert(g_touched.end(), s.touched.begin(), s.touched.end());
  const auto t1 = ticks();
  // First all are read, because one of them holds the camera that the others are moved by.
  std::erase_if(g_touched, [](Block* b) { return !b->res; });
  UINT64 slow = 0, quick = 0;  // bytes
  static std::vector<Block*> read;
  static ID3D12CommandList* first_list;
  read.clear(), first_list = nullptr;
  in_order();
  // The first share stands for copy_rest(), and for nothing else: the thread that takes it would read the blocks behind it last.
  if (g_rest_queue >= 0) read.assign(size_t(std::max(batch(), 16)), nullptr);
  for (auto* b : g_touched) {
    if (!b->head) continue;
    read.push_back(b);
    if (b->frame != g_moving.frame || b->size < b->head) (b->res->cached ? quick : slow) += b->head;
  }
  const int counted_on = glide::counts() ? glide::begins(queue) : -1;
  if (counted_on >= 0) glide::done(g_done);
  const auto r0 = ticks();
  const bool shared = g_helpers.share(read.size(), slow >= 2 << 10 || (g_rest_queue >= 0 && g_touched.size() >= 64) || quick >= 256 << 10, slow ? size_t(batch()) : 16, [](size_t i) {
    if (!read[i]) {
      if (!i) first_list = copy_rest();
      return;
    }
    if (i + 4 < read.size()) {
      const auto& b = *read[i + 4];
      _mm_prefetch(reinterpret_cast<const char*>(b.left.data()), _MM_HINT_T0);
      if (b.res->cached) _mm_prefetch(b.res->cpu_left + (b.va - b.res->va), _MM_HINT_T0);
    }
    read[i]->changed = glide::counts() ? counted(*read[i], copy_block) : copy_block(*read[i]);
  }, readers());
  if (auto& r = g_spent.reads[shared]; slow + quick) r.time += ticks() - r0, r.bytes += slow + quick, ++r.times;
  static std::vector<Block*> changed;
  changed.clear();
  for (auto* b : read)
    if (b && b->changed) changed.push_back(b);
  const auto camera_before = g_camera;
  std::pair first{true, ~0u};  // of the main view's blocks, the one that is read first
  bool others = false;
  for (auto* b : changed)
    if (camera::Main seen; b->main) {
      if (const auto view = camera::read(b->left.data(), b->size / 4, seen); view != camera::View::main) {
        others |= view == camera::View::other;
        if (static bool said; seen.other_depth && !std::exchange(said, true))
          ACO_LOG("eyes: frame %u: a view of the picture's shape isn't taken for the main one, for its depth: %g, %g. Said once", g_frame.load(), seen.deep, seen.near_by);
        continue;
      }
      g_views.main(seen);
      // One whose lens is the one beside it comes before one whose lens isn't, whatever is read first: the latter only counts where there is no other.
      const std::pair rank{!same_lens(seen.across, seen.across_before), b->order};
      if (rank >= first) continue;
      g_camera = seen, first = rank;
      if (g_set.generate) generate::camera(b->left.data());
      if (interface_::keeps()) interface_::camera(b->left.data(), b->size / 4);
    }
  if (g_set.tracing && first.second != ~0u) boxes::camera(g_camera);
  if (glide::counts() && first.second != ~0u) {
    // Two blocks for the same view may differ in the last place: that is no change.
    if (g_camera_in == g_moving.frame && (camera::apart(g_camera.eye, camera_before.eye) > camera::slack(g_camera.eye) || camera::apart(g_camera.right, camera_before.right) > camera::same_axis)) glide::camera_again();
    g_camera_in = g_moving.frame;
  }
  if (others) g_views.other();
  if (g_camera.known) g_across.store(float(g_camera.across), std::memory_order_relaxed);
  if (g_moving.moves.distance != 0 && !g_camera.known) EYES_NOTE("no block of the main camera seen yet: nothing is moved");
  const auto t2 = ticks();
  g_helpers.share(changed.size(), changed.size() >= 64, 16, [](size_t i) { write_block(*changed[i]); });
  for (const auto* b : changed) {
    for (auto bits = b->moved; bits; bits &= bits - 1) ++g_spent.moved[std::countr_zero(bits)];
    g_spent.refused += b->refused, g_spent.joined += b->again && b->moved;
  }
  if (glide::counts()) count_blocks(queue, counted_on, read, changed);
  g_helpers.rest();
  // A list may be submitted a second time without being recorded again, while the GPU still reads the first time's. So its records are filled once: the
  // right eye then has the first time's lamps, though the game may have written others since. Resynced's captured frames have no such list.
  static std::vector<lamps::Records*> records;
  records.clear();
  for (UINT i = 0; i < n; ++i)
    if (auto* l = g_lists.find(lists[i]); l && l->active)
      for (auto& r : l->lamps)
        if (!std::exchange(r->filled, true)) records.push_back(r.get());
  if (!records.empty()) {
    _mm_mfence();
    lamps::fill(records, g_camera, g_moving.moves.lamplight ? g_moving.moves.distance : 0);
    _mm_sfence();
  }
  if (record::blocks_now()) write_down(n, lists);
  g_spent.find += t1 - t0, g_spent.read += t2 - t1, g_spent.move += ticks() - t2, g_spent.blocks += g_touched.size(), g_spent.written += changed.size();
  report();
  if (g_submission % 256 == 0)
    for (auto& s : g_shards)
      if (std::erase_if(s.blocks, [](auto& x) { return g_frame - x.second.frame > 64; })) s.forget();
  return first_list;
}
std::mutex& order_of(Q* queue) {  // two queues may share one: nothing in there waits for the other
  static std::mutex locks[16];
  return locks[UINT64(queue) / 64 * 0x9e3779b97f4a7c15ull >> 60];
}
// Without the right eye's lists nobody reads the constants, and what the rays meet has to be measured by the camera all the same.
void look_for_camera(UINT n, ID3D12CommandList* const* lists) {
  constexpr auto& where = camera::layout;
  thread_local std::vector<UINT64> looked;
  looked.clear();
  camera::Main best;
  bool sure = false;  // its lens is the one beside it, as in constants_for
  for (UINT i = 0; i < n && !sure; ++i) {
    auto* l = g_lists.find(lists[i]);
    if (!l) continue;
    for (const auto& u : l->uses) {
      if (u.space != where.space || where.base < u.base || where.base - u.base >= std::max(u.count, 1u)) continue;
      UINT64 va = u.at, size = where.least;
      if (u.heap) {
        const UINT64 at = u.at + (where.base - u.base);
        if (at >= u.heap->constants.size()) continue;
        va = u.heap->constants[at].va, size = u.heap->constants[at].size;
      }
      if (!va || size < where.least || looked.size() >= 64 || std::find(looked.begin(), looked.end(), va) != looked.end()) continue;
      looked.push_back(va);
      float block[where.least / 4];
      auto* r = res_at(va);
      camera::Main seen;
      if (!r || !written_by_cpu(r, va - r->va, sizeof(block), block) || camera::read(block, std::size(block), seen) != camera::View::main) continue;
      const bool same = same_lens(seen.across, seen.across_before);
      if (!best.known || same) best = seen;
      if ((sure = same)) break;
    }
  }
  if (best.known) boxes::camera(best);
}
// What was recorded for the map's icons has no draws yet, so this comes before every way to the card, whatever the options say by now.
void fill_map(UINT n, ID3D12CommandList* const* lists, bool both) {
  thread_local std::vector<const std::vector<worldmap::Item>*> map;
  map.clear();
  for (UINT i = 0; i < n; ++i)
    if (auto* l = g_lists.find(lists[i]); l && !l->map.empty()) map.push_back(&l->map);
  if (!map.empty()) worldmap::submitted(map, both);
}
void WINAPI execute(Q* queue, UINT n, ID3D12CommandList* const* lists) {
  if (t_alone) return fill_map(n, lists, false), real<&Q::ExecuteCommandLists>(queue, n, lists);
  Gate gate;
  generate::begins(queue);
  const bool once = foreign(queue);
  // Without tracing=1 nothing that builds for ray tracing or traces may run for the right eye. It was recorded before it is sent, so this frame's
  // first such list is already known here, and from it on this frame is the left eye's alone; step() then ends 3D.
  bool rays = false;
  for (UINT i = 0; i < n; ++i)
    if (auto* l = g_lists.find(lists[i])) {
      rays |= l->rays;
      // Each right list runs directly behind its left one, so a build in a later list does no harm.
      if (g_set.tracing && l->met.drawn) boxes::drew(g_frame, l->met.drawn);
      if (!g_set.tracing || once || g_set.fault == Settings::trusting || g_set.fault == Settings::bare) continue;
      if (const auto found = l->rebuilds ? boxes::Finding{boxes::after, nullptr} : boxes::check(l->met); found.why != boxes::fine) rays_unfit(found, boxes::drawn(g_frame));
      else if (found.builds) rays_fit(found);
    }
  if (rays) rays_traced();
  const bool twice = g_set.stereo && g_set.submit && !once && (g_set.fault == Settings::rays || !rays_kept_out());
  if (twice && rays && !g_set.tracing) EYES_NOTE("a list with ray tracing runs for the right eye");
  if (g_set.submit && !once && !twice) {
    static std::atomic<unsigned> said{~0u};
    if (const unsigned f = g_frame; said.exchange(f) != f) ACO_LOG("eyes: frame %u: ray tracing begins: from here on only its own lists run", f);
  }
  {
    std::lock_guard guard(g_state_lock);
    for (UINT i = 0; i < n; ++i)
      if (auto* l = g_lists.find(lists[i])) apply(*l, twice && l->active);
  }
  if (interface_::keeps())
    for (UINT i = 0; i < n; ++i)
      if (auto* l = g_lists.find(lists[i])) interface_::submitted(l->items);
  fill_map(n, lists, twice);
  if (g_set.stereo && !once) {
    UINT without = 0;
    for (UINT i = 0; i < n; ++i)
      if (auto* l = g_lists.find(lists[i]); !l || !l->active) ++without;
    submitted(queue, without);
  }
  if (g_set.tracing && !once) {  // what each list was recorded with; the right eye's count only if its lists go too
    UINT passes = 0, repeated = 0;
    for (UINT i = 0; i < n; ++i)
      if (auto* l = g_lists.find(lists[i])) passes += l->met.passes, repeated += twice && l->active ? l->met.repeated : 0;
    if (passes) boxes::traced(passes, repeated);
    if (!twice && rays_lately()) look_for_camera(n, lists);
  }
  if (!twice) {
    real<&Q::ExecuteCommandLists>(queue, n, lists);
    if (!g_set.dlss) return;
    for (UINT i = 0; i < n; ++i)
      if (auto* l = g_lists.find(lists[i])) {
        l->sent.clear();  // a DLSS made on the second list was never made on the card: nobody holds the mark any more, so another is made
        if (l->turns.empty()) continue;
        for (auto& s : l->turns) *s = true;  // what was recorded for generated frames on this one runs all the same, so it isn't free yet
        generate::sent(queue, false);
      }
    return;
  }
  // Another thread's lists on this queue may count on what ours copies, so they come after it.
  auto& order = order_of(queue);
  std::lock_guard guard(order);
  for (UINT i = 0; i < n; ++i)
    if (auto* l = g_lists.find(lists[i]); l && l->active && !l->shared.seen.empty()) particles::check(queue, l->shared);
  auto* copies = constants_for(queue, n, lists);
  thread_local std::vector<ID3D12CommandList*> both;
  both.clear();
  if (copies) both.push_back(copies);
  for (UINT i = 0; i < n; ++i) {
    both.push_back(lists[i]);
    if (auto* l = g_lists.find(lists[i]); l && l->active) both.push_back(l->right.Get());
    else EYES_NOTE("a list without a second one is submitted");
  }
  real<&Q::ExecuteCommandLists>(queue, UINT(both.size()), both.data());
  if (glide::counts()) glide::sent(queue);
  for (UINT i = 0; i < n; ++i)
    if (auto* l = g_lists.find(lists[i]); l && l->active) {
      if (!l->copies.empty()) record::sent(queue, l->copies);
      for (auto& s : l->sent) *s = true;
      if (l->upscaled_in != ~0u) glide::upscaled(l->upscaled_in);
      for (auto& s : l->turns) *s = true;
      if (!l->turns.empty()) generate::sent(queue, true);
      for (auto& h : l->huds)
        if (hud::holds(h) && generate::caught(queue, h.clean)) {  // the frame holds it now; else the allocator goes on doing so
          std::lock_guard guard2(g_kept_lock);
          std::erase(l->from->held, h.clean);
          h.clean.reset();
        }
    }
}
}  // namespace
Alone::Alone(L* list) {
  if (list) settle(list);
  ++t_alone;
  if (auto* l = list ? list_of(list) : nullptr) list_ = l, active_ = std::exchange(l->active, false);
}
Alone::~Alone() {
  --t_alone;
  if (list_) static_cast<List*>(list_)->active = active_;
}
L* second_of(L* list) {
  auto* l = list_of(list);
  return l && l->active && g_set.submit ? l->right.Get() : nullptr;
}
void sends(L* left, const std::shared_ptr<std::atomic<bool>>& sent) {
  if (auto* l = list_of(left)) l->sent.push_back(sent);
}
void upscales(L* left) {
  if (auto* l = list_of(left)) l->upscaled_in = g_frame;
}
void sends_turn(L* left, const std::shared_ptr<std::atomic<bool>>& sent) {
  if (auto* l = list_of(left)) l->turns.push_back(sent);
}
unsigned moves_changed() { return g_moves_changed; }
camera::Main main_camera() {
  std::lock_guard guard(g_submitting);
  return g_camera;
}
int screen_shift(UINT width) {
  const double metres = convergence();
  return metres > 0 ? int(std::lround(g_across * g_apart / metres * width / 4)) : 0;
}
void publish(const Moves& moves) {
  std::lock_guard guard(g_moves_lock);
  g_moves = moves;
}
Moves published() {
  std::lock_guard guard(g_moves_lock);
  return g_moves;
}
Moves moving() {
  std::lock_guard guard(g_submitting);
  return g_moving.moves;
}
void move_by(const Moves& moves) {
  std::lock_guard guard(g_submitting);
  if (g_moving.moves == moves) return;
  g_moving.moves = moves;
  lamps::turn(moves.lamplight);
  g_apart = float(moves.distance), ++g_moves_changed;
  const unsigned frame = g_frame;
  ACO_LOG("eyes: from frame %u on: %.4f m, groups %s%s", frame, moves.distance, rows::names(moves.groups).c_str(), moves.lamplight ? ", and the light of lamps" : "");
  std::fill(std::begin(g_spent.moved), std::end(g_spent.moved), 0);
  g_spent.refused = g_spent.joined = 0, g_spent.moved_since = frame;
}
// The one place that reads what the CPU may only read slowly: the card's own memory over the bus, or memory written combined. 16 bytes at a time:
// 32 and 64 took longer on the RTX 5090 (measured, 28 December 2026), though not on the laptop. How many blocks a thread takes: batch().
__attribute__((target("sse4.1"))) void read_upload(void* to, const char* from, size_t bytes) {
  const auto* f = reinterpret_cast<const __m128i*>(from);
  auto* t = reinterpret_cast<__m128i*>(to);
  const size_t n = bytes / 16;
  for (size_t i = 0; i < n; ++i) _mm_storeu_si128(t + i, _mm_stream_load_si128(const_cast<__m128i*>(f + i)));
  if (bytes % 16) memcpy(t + n, f + n, bytes % 16);
}
unsigned scratches() {
  std::lock_guard guard(g_kept_lock);
  return g_kept;
}

void forget_blocks() {
  std::lock_guard guard(g_submitting);
  for (auto& s : g_shards) s.blocks.clear(), s.forget();
}
bool no_list_open() {
  std::lock_guard guard(g_every_lock);
  std::erase_if(g_every, [](List* l) { return !l->left; });
  if (std::any_of(g_every.begin(), g_every.end(), [](List* l) { return l->active && l->open; })) return false;
  for (auto* l : g_every) l->active = false;
  return true;
}
void created_list(L* list, A* allocator, ID3D12PipelineState* pipeline, bool open) {
  auto* l = new List;
  l->left = list, l->type = list->GetType();
  g_lists.set(list, l);
  {
    std::lock_guard guard(g_every_lock);
    g_every.push_back(l);
  }
  watch(list, [](void* p) {
    Gate gate;
    auto* gone = static_cast<List*>(p);
    g_lists.drop(gone->left, gone);
    gone->active = false, gone->right.Reset(), gone->left = nullptr;
    gone->scratch.Reset();  // its allocators hold it too
  }, l);
  if (open) begin(*l, allocator, pipeline);
}
void hook_queue(Q* queue) { aco::hook_vtable(queue, slot_of<&Q::ExecuteCommandLists>(), reinterpret_cast<void*>(execute)); }

bool follows_interface() { return interface_::keeps() || worldmap::on(); }
void hook_list(L* list) {
  if ((*reinterpret_cast<void***>(list))[slot_of<&L::Reset>()] == reinterpret_cast<void*>(reset)) return;
  static std::mutex lock;
  std::lock_guard guard(lock);
#define ON(I, m, ...) aco::hook_vtable(list, slot_of<&I::m>(), reinterpret_cast<void*>(Both<&I::m, __VA_ARGS__>::call))
#define SAME(I, m) ON(I, m, [](List& l, auto... a) { real<&I::m>(right<I>(l), a...); })
#define WORK(I, m, compute) ON(I, m, [](List& l, auto... a) { work(l, compute); real<&I::m>(right<I>(l), a...); })
  aco::hook_vtable(list, slot_of<&L::Close>(), reinterpret_cast<void*>(close));
  ON(L, ClearState, [](List& l, ID3D12PipelineState* p) {
    l.stage[0] = l.stage[1] = {}, l.predicated = false, l.heaps[0] = l.heaps[1] = nullptr, l.bound = {};
    set_pipeline(l, p);
    real<&L::ClearState>(l.right.Get(), p);
  });
  WORK(L, DrawInstanced, false);
  ON(L, DrawIndexedInstanced, [](List& l, UINT n, UINT instances, UINT first, INT base, UINT instance) {
    work(l, false);
    if (interface_::records() && l.pipeline && l.pipeline->interface_) {
      const UINT direct[5] = {n, instances, first, UINT(base), instance};
      interface_::called(l.items, l.bound, l.pipeline, l.stage[0].root, l.stage[0].values, nullptr, 0, 1, nullptr, 0, direct);
    }
    real<&L::DrawIndexedInstanced>(l.right.Get(), n, instances, first, base, instance);
  });
  aco::hook_vtable(list, slot_of<&L::Dispatch>(), reinterpret_cast<void*>(dispatch));
  aco::hook_vtable(list, slot_of<&L::ExecuteIndirect>(), reinterpret_cast<void*>(execute_indirect));
  aco::hook_vtable(list, slot_of<&L::CopyBufferRegion>(), reinterpret_cast<void*>(copy_buffer));
  aco::hook_vtable(list, slot_of<&L::CopyTextureRegion>(), reinterpret_cast<void*>(copy_texture));
  aco::hook_vtable(list, slot_of<&L::CopyResource>(), reinterpret_cast<void*>(copy_whole));
  ON(L, CopyTiles, [](List& l, ID3D12Resource* t, const D3D12_TILED_RESOURCE_COORDINATE* c, const D3D12_TILE_REGION_SIZE* s, ID3D12Resource* b, UINT64 o, D3D12_TILE_COPY_FLAGS f) {
    if (twin_of((f & D3D12_TILE_COPY_FLAG_SWIZZLED_TILED_RESOURCE_TO_LINEAR_BUFFER) ? b : t)) EYES_NOTE("CopyTiles into a resource with a copy: not built");
    (void)l, (void)c, (void)s, (void)o;
  });
  ON(L, ResolveSubresource, [](List& l, ID3D12Resource* to, UINT a, ID3D12Resource* from, UINT b, DXGI_FORMAT f) {
    if (writes_own(to, from)) real<&L::ResolveSubresource>(l.right.Get(), source(to), a, source(from), b, f);
  });
  SAME(L, IASetPrimitiveTopology);
  ON(L, RSSetViewports, [](List& l, UINT n, const D3D12_VIEWPORT* v) {
    if (follows_interface() && n) l.bound.viewport = *v, l.bound.viewports = n;
    real<&L::RSSetViewports>(l.right.Get(), n, v);
  });
  ON(L, RSSetScissorRects, [](List& l, UINT n, const D3D12_RECT* r) {
    if (follows_interface() && n) l.bound.scissor = *r;
    real<&L::RSSetScissorRects>(l.right.Get(), n, r);
  });
  SAME(L, OMSetBlendFactor);
  SAME(L, OMSetStencilRef);
  aco::hook_vtable(list, slot_of<&L::SetPipelineState>(), reinterpret_cast<void*>(pipeline_set));
  aco::hook_vtable(list, slot_of<&L::ResourceBarrier>(), reinterpret_cast<void*>(barrier));
  ON(L, ExecuteBundle, [](List& l, L* bundle) {
    auto* b = g_lists.find(bundle);
    if (b && b->active) real<&L::ExecuteBundle>(l.right.Get(), b->right.Get()), l.uses.insert(l.uses.end(), b->uses.begin(), b->uses.end());
    else EYES_NOTE("a bundle without a second one");
  });
  ON(L, SetDescriptorHeaps, [](List& l, UINT n, ID3D12DescriptorHeap* const* heaps) {
    for (UINT i = 0; i < 2; ++i) l.heaps[i] = i < n ? heaps[i] : nullptr;
    set_heaps(l, n, heaps);
  });
  ON(L, SetComputeRootSignature, [](List& l, ID3D12RootSignature* s) { set_root(l, true, s), real<&L::SetComputeRootSignature>(l.right.Get(), s); });
  ON(L, SetGraphicsRootSignature, [](List& l, ID3D12RootSignature* s) { set_root(l, false, s), real<&L::SetGraphicsRootSignature>(l.right.Get(), s); });
  ON(L, SetComputeRootDescriptorTable, [](List& l, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    bind(l, true, i, h.ptr), real<&L::SetComputeRootDescriptorTable>(l.right.Get(), i, right_table(h));
  });
  ON(L, SetGraphicsRootDescriptorTable, [](List& l, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    bind(l, false, i, h.ptr), real<&L::SetGraphicsRootDescriptorTable>(l.right.Get(), i, right_table(h));
  });
  SAME(L, SetComputeRoot32BitConstant);
  SAME(L, SetGraphicsRoot32BitConstant);
  SAME(L, SetComputeRoot32BitConstants);
  SAME(L, SetGraphicsRoot32BitConstants);
  ON(L, SetComputeRootConstantBufferView, [](List& l, UINT i, UINT64 va) {
    bind(l, true, i, va), real<&L::SetComputeRootConstantBufferView>(l.right.Get(), i, right_root_constants(l, true, i, va));
  });
  ON(L, SetGraphicsRootConstantBufferView, [](List& l, UINT i, UINT64 va) {
    bind(l, false, i, va), real<&L::SetGraphicsRootConstantBufferView>(l.right.Get(), i, right_root_constants(l, false, i, va));
  });
#define ADDRESS(m) ON(L, m, [](List& l, UINT i, UINT64 va) { real<&L::m>(l.right.Get(), i, right_va(va)); })
  ADDRESS(SetComputeRootShaderResourceView);
  ADDRESS(SetGraphicsRootShaderResourceView);
  ON(L, SetComputeRootUnorderedAccessView, [](List& l, UINT i, UINT64 va) { bind(l, true, i, va), real<&L::SetComputeRootUnorderedAccessView>(l.right.Get(), i, right_va(va)); });
  ADDRESS(SetGraphicsRootUnorderedAccessView);
  ON(L, IASetIndexBuffer, [](List& l, const D3D12_INDEX_BUFFER_VIEW* v) {
    auto x = v ? *v : D3D12_INDEX_BUFFER_VIEW{};
    if (follows_interface()) l.bound.indices = x;
    x.BufferLocation = right_va(x.BufferLocation);
    real<&L::IASetIndexBuffer>(l.right.Get(), v ? &x : nullptr);
  });
  ON(L, IASetVertexBuffers, [](List& l, UINT first, UINT n, const D3D12_VERTEX_BUFFER_VIEW* v) {
    D3D12_VERTEX_BUFFER_VIEW own[D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
    if (follows_interface())
      for (UINT i = first; i < 2 && i - first < n; ++i) (i ? l.bound.instances : l.bound.vertices) = v ? v[i - first] : D3D12_VERTEX_BUFFER_VIEW{};
    for (UINT i = 0; v && i < n && i < std::size(own); ++i) own[i] = v[i], own[i].BufferLocation = right_va(v[i].BufferLocation);
    real<&L::IASetVertexBuffers>(l.right.Get(), first, n, v ? own : nullptr);
  });
  ON(L, SOSetTargets, [](List& l, UINT first, UINT n, const D3D12_STREAM_OUTPUT_BUFFER_VIEW* v) {
    D3D12_STREAM_OUTPUT_BUFFER_VIEW own[4]{};
    for (UINT i = 0; v && i < n && i < 4; ++i) own[i] = v[i], own[i].BufferLocation = right_va(v[i].BufferLocation), own[i].BufferFilledSizeLocation = right_va(v[i].BufferFilledSizeLocation);
    real<&L::SOSetTargets>(l.right.Get(), first, n, v ? own : nullptr);
  });
  ON(L, OMSetRenderTargets, [](List& l, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rt, WINBOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE* ds) {
    D3D12_CPU_DESCRIPTOR_HANDLE own[8]{}, depth{};
    for (UINT i = 0; rt && i < (single ? std::min(n, 1u) : std::min(n, 8u)); ++i) own[i] = right_of(rt[i]);
    if (ds) depth = right_of(*ds);
    D3D12_CPU_DESCRIPTOR_HANDLE each[8]{};  // `single`: one handle for a range of descriptors
    for (UINT i = 0; rt && i < std::min(n, 8u); ++i) each[i] = single ? D3D12_CPU_DESCRIPTOR_HANDLE{rt[0].ptr + i * g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV)} : rt[i];
    aim(l, n, each);
    if (follows_interface()) {
      const auto* seen = rt && n ? view_at(rt[0]) : nullptr;
      l.bound.target = seen ? seen->res : nullptr;
      l.bound.format = !seen ? DXGI_FORMAT_UNKNOWN : seen->described && seen->r.Format ? seen->r.Format : seen->res ? seen->res->desc.Format : DXGI_FORMAT_UNKNOWN;
    }
    real<&L::OMSetRenderTargets>(l.right.Get(), n, rt ? own : nullptr, single, ds ? &depth : nullptr);
  });
  ON(L, ClearDepthStencilView, [](List& l, D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12_CLEAR_FLAGS f, FLOAT z, UINT8 s, UINT n, const D3D12_RECT* r) {
    if (right_has(h)) real<&L::ClearDepthStencilView>(l.right.Get(), right_of(h), f, z, s, n, r);
  });
  ON(L, ClearRenderTargetView, [](List& l, D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT* c, UINT n, const D3D12_RECT* r) {
    if (right_has(h)) real<&L::ClearRenderTargetView>(l.right.Get(), right_of(h), c, n, r);
  });
  ON(L, ClearUnorderedAccessViewUint, [](List& l, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c, ID3D12Resource* x, const UINT* v, UINT n, const D3D12_RECT* r) {
    if (auto* own = twin_of(x)) real<&L::ClearUnorderedAccessViewUint>(l.right.Get(), right_table(g), right_of(c), own, v, n, r);
  });
  ON(L, ClearUnorderedAccessViewFloat, [](List& l, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c, ID3D12Resource* x, const FLOAT* v, UINT n, const D3D12_RECT* r) {
    if (auto* own = twin_of(x)) real<&L::ClearUnorderedAccessViewFloat>(l.right.Get(), right_table(g), right_of(c), own, v, n, r);
  });
  ON(L, DiscardResource, [](List& l, ID3D12Resource* x, const D3D12_DISCARD_REGION* r) {
    if (auto* own = twin_of(x)) real<&L::DiscardResource>(l.right.Get(), own, r);
  });
  ON(L, BeginQuery, [](List& l, ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT i) {
    if (auto* q = queries_of(h); q && q->right) real<&L::BeginQuery>(l.right.Get(), q->right.Get(), t, i);
  });
  ON(L, EndQuery, [](List& l, ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT i) {
    if (auto* q = queries_of(h); q && q->right) real<&L::EndQuery>(l.right.Get(), q->right.Get(), t, i);
  });
  aco::hook_vtable(list, slot_of<&L::ResolveQueryData>(), reinterpret_cast<void*>(resolve_queries));
  ON(L, SetPredication, [](List& l, ID3D12Resource* x, UINT64 at, D3D12_PREDICATION_OP op) {
    l.predicated = x;
    real<&L::SetPredication>(l.right.Get(), x && !(g_set.off & predication) ? source(x) : x, at, op);
  });
#undef ON
  const auto newer = [&]<class I>(ComPtr<I>& p) { return SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&p))); };
#define ON(I, m, ...) aco::hook_vtable(p.Get(), slot_of<&I::m>(), reinterpret_cast<void*>(Both<&I::m, __VA_ARGS__>::call))
  if (ComPtr<L1> p; newer(p)) {
    ON(L1, AtomicCopyBufferUINT, [](List&, auto...) { EYES_NOTE("AtomicCopyBufferUINT isn't repeated"); });
    ON(L1, AtomicCopyBufferUINT64, [](List&, auto...) { EYES_NOTE("AtomicCopyBufferUINT64 isn't repeated"); });
    SAME(L1, OMSetDepthBounds);
    SAME(L1, SetSamplePositions);
    ON(L1, ResolveSubresourceRegion, [](List& l, ID3D12Resource* to, UINT a, UINT x, UINT y, ID3D12Resource* from, UINT b, D3D12_RECT* r, DXGI_FORMAT f, D3D12_RESOLVE_MODE m) {
      if (writes_own(to, from)) real<&L1::ResolveSubresourceRegion>(right<L1>(l), source(to), a, x, y, source(from), b, r, f, m);
    });
    SAME(L1, SetViewInstanceMask);
  }
  // WriteBufferImmediate is not repeated: progress marks that the CPU reads.
  if (ComPtr<L4> p; newer(p)) {
    ON(L4, BeginRenderPass, [](List& l, UINT n, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rt, const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* ds, D3D12_RENDER_PASS_FLAGS f) {
      D3D12_RENDER_PASS_RENDER_TARGET_DESC own[8];
      D3D12_RENDER_PASS_DEPTH_STENCIL_DESC depth;
      for (UINT i = 0; i < n && i < 8; ++i) {
        own[i] = rt[i], own[i].cpuDescriptor = right_of(rt[i].cpuDescriptor);
        if (!right_has(rt[i].cpuDescriptor)) {
          own[i].BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS;
          own[i].EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS;
          continue;
        }
        if (rt[i].EndingAccess.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_RESOLVE) {
          auto& r = own[i].EndingAccess.Resolve;
          r.pSrcResource = source(r.pSrcResource);
          if (auto* to = twin_of(r.pDstResource)) r.pDstResource = to;
          else own[i].EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
        }
      }
      D3D12_CPU_DESCRIPTOR_HANDLE each[8]{};
      for (UINT i = 0; i < n && i < 8; ++i) each[i] = rt[i].cpuDescriptor;
      aim(l, n, each);
      if (ds) depth = *ds, depth.cpuDescriptor = right_of(ds->cpuDescriptor);
      if (ds && !right_has(ds->cpuDescriptor)) {
        depth.DepthBeginningAccess.Type = depth.StencilBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS;
        depth.DepthEndingAccess.Type = depth.StencilEndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS;
      }
      real<&L4::BeginRenderPass>(right<L4>(l), n, own, ds ? &depth : nullptr, f);
    });
    SAME(L4, EndRenderPass);
    ON(L4, InitializeMetaCommand, [](List&, auto...) { EYES_NOTE("meta commands aren't repeated"); });
    ON(L4, ExecuteMetaCommand, [](List&, auto...) { EYES_NOTE("meta commands aren't repeated"); });
    aco::hook_vtable(p.Get(), slot_of<&L4::BuildRaytracingAccelerationStructure>(), reinterpret_cast<void*>(build));
    aco::hook_vtable(p.Get(), slot_of<&L4::CopyRaytracingAccelerationStructure>(), reinterpret_cast<void*>(copy_built));
    ON(L4, SetPipelineState1, [](List& l, ID3D12StateObject* s) {
      l.pipeline = nullptr, l.rays = l.traces = true, rays_traced();
      EYES_NOTE("a state object's constants have no rules yet");
      real<&L4::SetPipelineState1>(right<L4>(l), s);
    });
    ON(L4, DispatchRays, [](List& l, const D3D12_DISPATCH_RAYS_DESC* d) {
      l.rays = l.traces = true, rays_traced();
      work(l, true);
      auto x = *d;
      for (auto* va : {&x.RayGenerationShaderRecord.StartAddress, &x.MissShaderTable.StartAddress, &x.HitGroupTable.StartAddress, &x.CallableShaderTable.StartAddress})
        *va = right_va(*va);
      real<&L4::DispatchRays>(right<L4>(l), &x), ++l.met.repeated;
    });
  }
  if (ComPtr<ID3D12GraphicsCommandList5> p; newer(p)) {
    SAME(ID3D12GraphicsCommandList5, RSSetShadingRate);
    ON(ID3D12GraphicsCommandList5, RSSetShadingRateImage, [](List& l, ID3D12Resource* x) {
      real<&ID3D12GraphicsCommandList5::RSSetShadingRateImage>(right<ID3D12GraphicsCommandList5>(l), x ? source(x) : nullptr);
    });
  }
  if (ComPtr<ID3D12GraphicsCommandList6> p; newer(p)) WORK(ID3D12GraphicsCommandList6, DispatchMesh, false);
  if (ComPtr<ID3D12GraphicsCommandList7> p; newer(p)) {
    ON(ID3D12GraphicsCommandList7, Barrier, [](List& l, UINT32 n, const D3D12_BARRIER_GROUP* g) {
      EYES_NOTE("barriers of the newer kind: the state of textures isn't known, so 3D can only be on from the start");
      barriers2(l, n, g);
    });
  }
  if (ComPtr<List8> p; newer(p)) SAME(List8, OMSetFrontAndBackStencilRef);
  if (ComPtr<List9> p; newer(p)) {
    SAME(List9, RSSetDepthBias);
    SAME(List9, IASetIndexBufferStripCutValue);
  }
  if (ComPtr<List10> p; newer(p)) {
    ON(List10, SetProgram, [](List&, const void*) { EYES_NOTE("SetProgram isn't repeated"); });
    ON(List10, DispatchGraph, [](List&, const void*) { EYES_NOTE("DispatchGraph isn't repeated"); });
  }
#undef ON
  if (ComPtr<IUnknown> p; SUCCEEDED(list->QueryInterface(extended[0], reinterpret_cast<void**>(p.GetAddressOf()))))
    aco::hook_vtable(p.Get(), launch_slot, reinterpret_cast<void*>(launch));
  if (ComPtr<IUnknown> p; SUCCEEDED(list->QueryInterface(extended[1], reinterpret_cast<void**>(p.GetAddressOf()))))
    aco::hook_vtable(p.Get(), launch_slot2, reinterpret_cast<void*>(launch2));
  aco::hook_vtable(list, slot_of<&L::Reset>(), reinterpret_cast<void*>(reset));  // last: the sign that all are there
}
}  // namespace anvil12::eyes

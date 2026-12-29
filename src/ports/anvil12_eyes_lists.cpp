// Two command lists: what the game records on its list is recorded at once on a second one with the right eye's
// views, buffers and addresses, and lists are submitted alternately: left 1, right 1, left 2, right 2. Just before that,
// the constants both read are copied for the right eye, and the rows that shaders read as a camera are moved.
#include <smmintrin.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <unordered_map>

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
};
struct Stage {
  Root* root{};
  std::vector<UINT64> values;
  bool dirty{};
};
struct Sum {
  ID3D12QueryHeap* heap;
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
  Stage stage[2];  // graphics, compute
  std::atomic<bool> open{};
  std::vector<Change> changes;  // on every list, 3D or not
  std::vector<Use> uses;
  std::vector<Sum> sums;
  ComPtr<ID3D12Resource> scratch;
  struct Allocator* from{};  // recorded with now; the record outlives both
};
struct Allocator {
  ComPtr<A> right;
  // A game may release a list while the GPU works on it, or begin it again with another allocator, but may not reset or release the
  // allocator: what a list uses belongs to each allocator that it was recorded with.
  std::vector<ComPtr<ID3D12Resource>> kept;
};
std::mutex g_kept_lock;
unsigned g_kept{};  // by all allocators together, for the test program
void let_go(Allocator& a) {
  std::vector<ComPtr<ID3D12Resource>> gone;
  std::lock_guard guard(g_kept_lock);
  gone.swap(a.kept);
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
  if (list == last) return found;
  auto* l = g_lists.find(list);
  if (l) last = list, found = l;
  return l;
}
// ---------------------------------------------------------------- a call on both lists
template <auto M, auto Mirror, class S = decltype(M)>
struct Both;
template <auto M, auto Mirror, class C, class R, class... X>
struct Both<M, Mirror, R (C::*)(X...)> {
  static R WINAPI call(C* self, X... args) {
    if constexpr (std::is_void_v<R>) real<M>(self, args...);
    {
      Fault fault;
      if (auto* l = list_of(self); l && l->active) Mirror(*l, args...);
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
    if (p.type == D3D12_ROOT_PARAMETER_TYPE_CBV) l.uses.push_back({l.pipeline, nullptr, s.values[i], p.base, p.space, 1});
    if (p.constants.empty()) continue;
    if (auto* h = heap_at_gpu(s.values[i]))
      for (const auto& c : p.constants) l.uses.push_back({l.pipeline, h, (s.values[i] - h->gpu) / h->step + c.offset, c.base, c.space, c.count});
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
void set_pipeline(List& l, ID3D12PipelineState* pipeline) {
  auto* p = pipeline_of(pipeline);
  if (p == l.pipeline) return;
  l.pipeline = p;
  l.stage[0].dirty = l.stage[1].dirty = true;
}
D3D12_GPU_DESCRIPTOR_HANDLE right_table(D3D12_GPU_DESCRIPTOR_HANDLE handle) {
  auto* h = heap_at_gpu(handle.ptr);
  return h && h->right_gpu ? D3D12_GPU_DESCRIPTOR_HANDLE{h->right_gpu + (handle.ptr - h->gpu)} : handle;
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
  if (from && twin_of(from) && r && !r->cpu) EYES_NOTE("a copy from a resource with a right eye's version into a shared one: only the left eye's arrives");
  return false;
}
ID3D12Resource* source(ID3D12Resource* r) {
  auto* t = twin_of(r);
  return t ? t : r;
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
      if (auto* r = res_of(t.pResource); r && !r->state.empty()) l.changes.push_back({r, t.Subresource, UINT(t.StateAfter)});
    } else if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
      if (!b[i].Aliasing.pResourceAfter) EYES_NOTE("an aliasing barrier that names nothing: what has the memory is a guess");
      if (auto* r = res_of(b[i].Aliasing.pResourceAfter)) l.changes.push_back({r, 0, takes_memory});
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
    if (x.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) a = &x.Transition.pResource;
    if (x.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) a = &x.UAV.pResource;
    if (x.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) a = &x.Aliasing.pResourceBefore, c = &x.Aliasing.pResourceAfter;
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
void structure(List& l, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC& d) {
  auto* to = res_at(d.DestAccelerationStructureData);
  if (!to || !to->written) return EYES_NOTE("an acceleration structure without a copy: both eyes share the left one's");
  auto x = d;
  x.DestAccelerationStructureData = right_va(d.DestAccelerationStructureData);
  x.SourceAccelerationStructureData = right_va(d.SourceAccelerationStructureData);
  x.ScratchAccelerationStructureData = right_va(d.ScratchAccelerationStructureData);
  std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> parts;
  if (d.Inputs.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL) {
    x.Inputs.InstanceDescs = right_va(d.Inputs.InstanceDescs);
  } else {
    for (UINT i = 0; i < d.Inputs.NumDescs; ++i) {
      auto g = d.Inputs.DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY ? d.Inputs.pGeometryDescs[i] : *d.Inputs.ppGeometryDescs[i];
      if (g.Type == D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES) {
        g.Triangles.VertexBuffer.StartAddress = right_va(g.Triangles.VertexBuffer.StartAddress);
        g.Triangles.IndexBuffer = right_va(g.Triangles.IndexBuffer);
        g.Triangles.Transform3x4 = right_va(g.Triangles.Transform3x4);
      } else {
        g.AABBs.AABBs.StartAddress = right_va(g.AABBs.AABBs.StartAddress);
      }
      parts.push_back(g);
    }
    x.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY, x.Inputs.pGeometryDescs = parts.data();
  }
  real<&L4::BuildRaytracingAccelerationStructure>(right<L4>(l), &x, 0u, nullptr);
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
  {
    std::lock_guard guard(g_kept_lock);
    auto& kept = l.from->kept;
    if (std::find(kept.begin(), kept.end(), l.scratch) == kept.end()) kept.push_back(l.scratch), ++g_kept;
  }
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
    real<&L::ResolveQueryData>(r, queries_of(s.heap)->right.Get(), s.type, s.first, s.count, l.scratch.Get(), UINT64(most_sums + n) * 8);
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
  l.sums.push_back({heap, type, first, count, to, offset});
}

// ---------------------------------------------------------------- recording
Allocator* allocator_of(A* allocator, D3D12_COMMAND_LIST_TYPE type) {
  if (auto* a = g_allocators.find(allocator)) return a;
  auto* a = new Allocator;
  if (FAILED(real<&D::CreateCommandAllocator>(g_device.Get(), type, IID_PPV_ARGS(&a->right)))) EYES_NOTE("no second command allocator");
  g_allocators.set(allocator, a);
  EYES_AFTER(allocator, A, Reset, [](A* self, HRESULT hr) {
    if (auto* own = g_allocators.find(self); own && own->right && SUCCEEDED(hr)) let_go(*own), real<&A::Reset>(own->right.Get());
  });
  watch(allocator, [](void* p) {
    auto* gone = static_cast<Allocator*>(p);
    let_go(*gone), gone->right.Reset();
  }, a);
  return a;
}
void begin(List& l, A* allocator, ID3D12PipelineState* pipeline) {
  Gate gate;
  l.active = false, l.open = true;
  l.changes.clear(), l.uses.clear(), l.sums.clear();
  l.stage[0] = l.stage[1] = {};
  l.pipeline = pipeline_of(pipeline);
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
struct Block {
  Res* res{};
  UINT64 va{};
  UINT size{};
  bool main{};  // bound where the main camera is
  unsigned frame{};  // copied or compared last
  Moves moves;  // what it was moved by
  std::vector<const Rule*> rules;  // of all groups
  std::vector<float> left, before;  // as the game wrote it, and as it was at the last write
  std::vector<UINT> rows;  // that are moved in the right eye's
  // This submission's.
  UINT64 serial{};
  UINT wanted{};
  bool changed{};
  UINT64 moved{};  // the groups of which something moved
  bool refused{};  // it would have changed something that is no coordinate
  bool again{};    // the GPU may be reading it already: rows are only added
  std::vector<const Rule*> own;
};
// Upload memory is slow to read a word at a time; these loads take a whole line.
__attribute__((target("sse4.1"))) void read_upload(float* to, const char* from, size_t bytes) {
  const auto* f = reinterpret_cast<const __m128i*>(from);
  auto* t = reinterpret_cast<__m128i*>(to);
  for (size_t i = 0; i < bytes / 16; ++i) _mm_storeu_si128(t + i, _mm_stream_load_si128(const_cast<__m128i*>(f + i)));
}
void WINAPI barrier(L* self, UINT n, const D3D12_RESOURCE_BARRIER* b) {
  real<&L::ResourceBarrier>(self, n, b);
  Fault fault;
  if (auto* l = list_of(self)) {
    changes(*l, n, b);
    if (l->active) barriers(*l, n, b);
  }
}
void WINAPI copy_buffer(L* self, ID3D12Resource* to, UINT64 a, ID3D12Resource* from, UINT64 b, UINT64 n) {
  real<&L::CopyBufferRegion>(self, to, a, from, b, n);
  Fault fault;
  feeds(to, from);
  if (auto* l = list_of(self); l && l->active && writes_own(to, from)) real<&L::CopyBufferRegion>(l->right.Get(), source(to), a, source(from), b, n);
}
void WINAPI copy_texture(L* self, const D3D12_TEXTURE_COPY_LOCATION* to, UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* from, const D3D12_BOX* box) {
  real<&L::CopyTextureRegion>(self, to, x, y, z, from, box);
  Fault fault;
  feeds(to->pResource, from->pResource);
  if (auto* l = list_of(self); l && l->active && writes_own(to->pResource, from->pResource)) {
    const auto t = at(*to), f = at(*from);
    real<&L::CopyTextureRegion>(l->right.Get(), &t, x, y, z, &f, box);
  }
}
void WINAPI copy_whole(L* self, ID3D12Resource* to, ID3D12Resource* from) {
  real<&L::CopyResource>(self, to, from);
  Fault fault;
  feeds(to, from);
  if (auto* l = list_of(self); l && l->active && writes_own(to, from)) real<&L::CopyResource>(l->right.Get(), source(to), source(from));
}
void WINAPI resolve_queries(L* self, ID3D12QueryHeap* heap, D3D12_QUERY_TYPE type, UINT first, UINT count, ID3D12Resource* to, UINT64 offset) {
  real<&L::ResolveQueryData>(self, heap, type, first, count, to, offset);
  Fault fault;
  if (type == D3D12_QUERY_TYPE_OCCLUSION || type == D3D12_QUERY_TYPE_BINARY_OCCLUSION) feeds(to, nullptr);
  if (auto* l = list_of(self); l && l->active) resolve(*l, heap, type, first, count, to, offset);
}
HRESULT WINAPI close(L* self) {
  if (auto* l = list_of(self)) {
    if (l->active) {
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
  other_code_drew();
  return aco::orig<decltype(launch)>(self, launch_slot)(self, code, x, y, z, p, n);
}
HRESULT WINAPI launch2(IUnknown* self, void* code, UINT x, UINT y, UINT z, UINT shared, const void* p, UINT n, const void* raw, UINT m) {
  other_code_drew();
  return aco::orig<decltype(launch2)>(self, launch_slot2)(self, code, x, y, z, shared, p, n, raw, m);
}
std::mutex g_submitting;
camera::Main g_camera;
std::unordered_map<UINT64, Block> g_blocks;
std::vector<Block*> g_touched;
UINT64 g_submission{};

void touch(UINT64 va, UINT size, const Use& u, UINT base) {
  if (!va || !size) return;
  auto& b = g_blocks[va];
  if (b.serial != g_submission) {
    b.serial = g_submission, b.wanted = 0, b.own.clear();
    auto* r = res_at(va);
    r = r && r->upload && r->cpu_right ? r : nullptr;
    if (!b.va || r != b.res) b.va = va, b.res = r, b.size = 0, b.main = false, b.rules.clear(), b.left.clear();
    g_touched.push_back(&b);
  }
  if (!b.res) return;
  b.wanted = UINT(std::min<UINT64>(std::max(b.wanted, size), b.res->va + b.res->size - va)) & ~15u;
  b.main |= base == camera::layout.base && u.space == camera::layout.space;
  if (u.pipeline && !base)
    for (auto* r : u.pipeline->rules)
      if (r->space == u.space && r->fits(size) && std::find(b.own.begin(), b.own.end(), r) == b.own.end()) b.own.push_back(r);
}
// Three threads that share the blocks of a submission with the one that submits: 2.4 MB in Resynced's frame.
class Helpers {
  static constexpr int count = 3;
  std::atomic<unsigned> round_{};
  std::atomic<int> in_{};
  std::atomic<bool> open_{};
  std::atomic<size_t> next_{};
  size_t n_{};
  void (*work_)(size_t){};
  void take() {
    for (size_t i; (i = next_.fetch_add(16)) < n_;)
      for (size_t k = i; k < std::min(i + 16, n_); ++k) work_(k);
  }
  static DWORD WINAPI run(void* p) {
    auto& h = *static_cast<Helpers*>(p);
    for (unsigned seen = 0;;) {
      while (h.round_.load() == seen) WaitOnAddress(&h.round_, &seen, sizeof(seen), INFINITE);
      seen = h.round_.load();
      ++h.in_;  // first in, then a look whether the door is open: share() does it the other way round
      if (h.open_) h.take();
      --h.in_;
    }
  }

 public:
  // Doesn't wait for a helper that hasn't woken up: a game can keep every core busy.
  void share(size_t n, void (*work)(size_t)) {
    static const bool started = [this] {
      for (int i = 0; i < count; ++i) {
        HANDLE t = CreateThread(nullptr, 0, run, this, 0, nullptr);
        if (!t) return false;
        CloseHandle(t);
      }
      return true;
    }();
    if (n < 64 || !started || g_set.fault == Settings::alone) {
      for (size_t i = 0; i < n; ++i) work(i);
      return;
    }
    n_ = n, work_ = work, next_ = 0;
    open_ = true;
    ++round_;
    WakeByAddressAll(&round_);
    take();
    open_ = false;
    while (in_) YieldProcessor();
  }
} g_helpers;
std::mutex g_moves_lock;
Moves g_moves;  // as last published
// Taken once a frame, so that all of its submissions move the same rows by the same distance.
struct {
  unsigned frame{~0u};
  Moves moves;
} g_moving;  // g_submitting
// A block can be bound again later in the frame, by a shader with rules of its own: which ones isn't known before. The GPU may be
// reading what was submitted, so then rows are only added, and all others stay as they are (`again`). So does a block that lies there
// unchanged since an earlier frame.
bool copy_block(Block& b) {  // true: the right eye's must be written
  const bool new_rules = std::any_of(b.own.begin(), b.own.end(), [&](auto* r) { return std::find(b.rules.begin(), b.rules.end(), r) == b.rules.end(); });
  const bool alike = b.size && b.moves == g_moving.moves, known = !new_rules && b.size >= b.wanted && alike;
  // What was submitted in this frame can't have changed: the GPU may still read it.
  const bool submitted = b.frame == g_moving.frame;
  if (known && submitted) return false;
  const UINT size = b.wanted;
  thread_local std::vector<float> now;
  now.resize(size / 4);
  _mm_mfence();
  read_upload(now.data(), b.res->cpu_left + (b.va - b.res->va), size);
  const bool same = b.size && !memcmp(now.data(), b.left.data(), std::min(b.size, size));
  b.frame = g_moving.frame;
  if (same && known) return false;
  b.again = alike && (same || submitted) && g_set.fault != Settings::rewrite;
  if (b.again) b.before = b.left;
  else if (!same) b.rules.clear(), b.size = 0;
  for (auto* r : b.own)
    if (std::find(b.rules.begin(), b.rules.end(), r) == b.rules.end()) b.rules.push_back(r);
  if (size >= b.size) b.left = now, b.size = size;
  else std::copy(now.begin(), now.end(), b.left.begin());
  b.moves = g_moving.moves;
  return true;
}
void write_block(Block& b) {
  thread_local std::vector<float> moved;
  moved = b.left;
  auto* data = moved.data();
  b.moved = 0, b.refused = false;
  thread_local std::vector<const Rule*> on;
  on.clear();
  for (auto* r : b.rules)
    if (r->in(b.moves.groups)) on.push_back(r);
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
      if (g_set.check) {  // the whole block, slowly
        std::vector<camera::Field> all, listed;
        stay.clear();
        for (const auto& f : camera::find(data, b.size / 4, g_camera)) rows::sort(b.rules, f, listed, stay), rows::sort(on, f, all, listed);
        for (const auto& f : stay) EYES_NOTE("row %u of a block of %u bytes holds the camera, and no rule lists it", f.at / 4, b.size);
        if (camera::describe(all) != camera::describe(fields))
          EYES_NOTE("a block of %u bytes: only at listed rows [%s], in the whole block [%s]", b.size, camera::describe(fields).c_str(), camera::describe(all).c_str());
      }
      std::erase_if(fields, [&](const camera::Field& f) {  // moved already
        return std::any_of(b.rows.begin(), b.rows.end(), [&](UINT row) { return row >= f.at / 4 && row < f.at / 4 + f.vectors; });
      });
      camera::move(data, fields, g_camera, b.moves.distance);
      // Else the right eye gets the block as the game wrote it; if that was submitted already, only without the rows that came now.
      b.refused = !rows::coordinates_only("eyes", b.left.data(), data, fields, on, b.moves.distance);
      if (b.refused) fields.clear();
      for (const auto& f : fields)
        for (auto* r : on)
          if (r->allows(f.at / 4)) b.moved |= r->bit;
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
// Where a submission's time goes, logged every 512 frames.
struct Spent {
  LONGLONG find, read, move;
  UINT64 uses, blocks, written;
  UINT64 moved[64], refused, joined;  // blocks, by the bit of a group; joined: rows added to one that was submitted
  unsigned since, moved_since;  // moved_since: also the last change of what moves
} g_spent;
LONGLONG ticks() {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return t.QuadPart;
}
void report() {
  auto& s = g_spent;
  const unsigned frames = g_frame - s.since;
  if (frames < 512) return;
  LARGE_INTEGER hz;
  QueryPerformanceFrequency(&hz);
  const auto us = [&](LONGLONG t) { return double(t) * 1e6 / double(hz.QuadPart) / frames; };
  ACO_LOG("eyes: constants, per frame: %.0f us to find %.0f blocks in %.0f uses, %.0f us to read them, %.0f us to move and write %.0f", us(s.find),
          double(s.blocks) / frames, double(s.uses) / frames, us(s.read), us(s.move), double(s.written) / frames);
  if (g_moving.moves.distance != 0) {
    std::string text;
    for (int i = 0; i < 64; ++i)
      if (s.moved[i]) text += " " + rows::names({UINT64(1) << i}) + " " + std::to_string(s.moved[i]);
    ACO_LOG("eyes: blocks moved in %u frames:%s; %llu left alone because of a value that is no coordinate, %llu with rows added after their first use", g_frame - s.moved_since,
            text.empty() ? " none" : text.c_str(), (unsigned long long)s.refused, (unsigned long long)s.joined);
  }
  s = {}, s.since = s.moved_since = g_frame;
}
void constants_for(UINT n, ID3D12CommandList* const* lists) {
  std::lock_guard guard(g_submitting);
  const auto t0 = ticks();
  if (const unsigned frame = g_frame; g_moving.frame != frame) {
    const auto before = g_moving;
    g_moving = {frame, published()};
    if (!(g_moving.moves == before.moves)) {
      ACO_LOG("eyes: from frame %u on: %.4f m, groups %s", frame, g_moving.moves.distance, rows::names(g_moving.moves.groups).c_str());
      std::fill(std::begin(g_spent.moved), std::end(g_spent.moved), 0);
      g_spent.refused = g_spent.joined = 0, g_spent.moved_since = frame;
    }
  }
  ++g_submission;
  g_touched.clear();
  for (UINT i = 0; i < n; ++i) {
    auto* l = g_lists.find(lists[i]);
    if (!l || !l->active) continue;
    g_spent.uses += l->uses.size();
    for (const auto& u : l->uses) {
      if (!u.heap) {
        if (auto* r = rule_at(u.pipeline, u.base, u.space)) touch(u.at, r->size, u, u.base);
        continue;
      }
      for (UINT k = 0; k < u.count && u.at + k < u.heap->constants.size(); ++k) {
        const auto& c = u.heap->constants[u.at + k];
        touch(c.va, c.size, u, u.base + k);
      }
    }
  }
  const auto t1 = ticks();
  // First all are read, because one of them holds the camera that the others are moved by.
  std::erase_if(g_touched, [](Block* b) { return !b->res; });
  g_helpers.share(g_touched.size(), [](size_t i) { g_touched[i]->changed = copy_block(*g_touched[i]); });
  static std::vector<Block*> changed;
  changed.clear();
  for (auto* b : g_touched)
    if (b->changed) changed.push_back(b);
  for (auto* b : changed)
    if (camera::Main seen; b->main && camera::read(b->left.data(), b->size / 4, seen) == camera::View::main) {
      g_camera = seen, g_camera.known = true;
      break;
    }
  if (g_moving.moves.distance != 0 && !g_camera.known) EYES_NOTE("no block of the main camera seen yet: nothing is moved");
  const auto t2 = ticks();
  g_helpers.share(changed.size(), [](size_t i) { write_block(*changed[i]); });
  for (const auto* b : changed) {
    for (auto bits = b->moved; bits; bits &= bits - 1) ++g_spent.moved[std::countr_zero(bits)];
    g_spent.refused += b->refused, g_spent.joined += b->again && b->moved;
  }
  g_spent.find += t1 - t0, g_spent.read += t2 - t1, g_spent.move += ticks() - t2, g_spent.blocks += g_touched.size(), g_spent.written += changed.size();
  report();
  if (g_submission % 256 == 0) std::erase_if(g_blocks, [](auto& x) { return g_frame - x.second.frame > 64; });
}
void WINAPI execute(Q* queue, UINT n, ID3D12CommandList* const* lists) {
  Gate gate;
  const bool once = foreign(queue), twice = g_set.stereo && g_set.submit && !once;
  {
    std::lock_guard guard(g_state_lock);
    for (UINT i = 0; i < n; ++i)
      if (auto* l = g_lists.find(lists[i])) apply(*l, twice && l->active);
  }
  if (g_set.stereo && !once) {
    UINT without = 0;
    for (UINT i = 0; i < n; ++i)
      if (auto* l = g_lists.find(lists[i]); !l || !l->active) ++without;
    submitted(queue, without);
  }
  if (!twice) return real<&Q::ExecuteCommandLists>(queue, n, lists);
  constants_for(n, lists);
  thread_local std::vector<ID3D12CommandList*> both;
  both.clear();
  for (UINT i = 0; i < n; ++i) {
    both.push_back(lists[i]);
    if (auto* l = g_lists.find(lists[i]); l && l->active) both.push_back(l->right.Get());
    else EYES_NOTE("a list without a second one is submitted");
  }
  real<&Q::ExecuteCommandLists>(queue, UINT(both.size()), both.data());
}
}  // namespace
void publish(const Moves& moves) {
  if (g_set.fault == Settings::torn) {  // as if they were two settings
    { std::lock_guard guard(g_moves_lock); g_moves.distance = moves.distance; }
    Sleep(20);
  }
  std::lock_guard guard(g_moves_lock);
  g_moves = moves;
}
Moves published() {
  std::lock_guard guard(g_moves_lock);
  return g_moves;
}
unsigned scratches() {
  std::lock_guard guard(g_kept_lock);
  return g_kept;
}

void forget_blocks() {
  std::lock_guard guard(g_submitting);
  g_blocks.clear();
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
    gone->active = false, gone->right.Reset(), gone->left = nullptr;
    gone->scratch.Reset();  // its allocators hold it too
  }, l);
  if (open) begin(*l, allocator, pipeline);
}
void hook_queue(Q* queue) { aco::hook_vtable(queue, slot_of<&Q::ExecuteCommandLists>(), reinterpret_cast<void*>(execute)); }

void hook_list(L* list) {
  if ((*reinterpret_cast<void***>(list))[slot_of<&L::Reset>()] == reinterpret_cast<void*>(reset)) return;
  static std::mutex lock;
  std::lock_guard guard(lock);
#define ON(I, m, ...) aco::hook_vtable(list, slot_of<&I::m>(), reinterpret_cast<void*>(Both<&I::m, __VA_ARGS__>::call))
#define SAME(I, m) ON(I, m, [](List& l, auto... a) { real<&I::m>(right<I>(l), a...); })
#define WORK(I, m, compute) ON(I, m, [](List& l, auto... a) { work(l, compute); real<&I::m>(right<I>(l), a...); })
  aco::hook_vtable(list, slot_of<&L::Close>(), reinterpret_cast<void*>(close));
  ON(L, ClearState, [](List& l, ID3D12PipelineState* p) {
    l.stage[0] = l.stage[1] = {};
    set_pipeline(l, p);
    real<&L::ClearState>(l.right.Get(), p);
  });
  WORK(L, DrawInstanced, false);
  WORK(L, DrawIndexedInstanced, false);
  WORK(L, Dispatch, true);
  ON(L, ExecuteIndirect, [](List& l, ID3D12CommandSignature* s, UINT max, ID3D12Resource* args, UINT64 a, ID3D12Resource* count, UINT64 c) {
    work(l, false), work(l, true);
    if (addresses_in(s)) EYES_NOTE("indirect arguments that carry addresses: the right eye gets the left one's");
    const bool own = !(g_set.off & indirect);
    real<&L::ExecuteIndirect>(l.right.Get(), s, max, own ? source(args) : args, a, own && count ? source(count) : count, c);
  });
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
  SAME(L, RSSetViewports);
  SAME(L, RSSetScissorRects);
  SAME(L, OMSetBlendFactor);
  SAME(L, OMSetStencilRef);
  ON(L, SetPipelineState, [](List& l, ID3D12PipelineState* p) { set_pipeline(l, p), real<&L::SetPipelineState>(l.right.Get(), p); });
  aco::hook_vtable(list, slot_of<&L::ResourceBarrier>(), reinterpret_cast<void*>(barrier));
  ON(L, ExecuteBundle, [](List& l, L* bundle) {
    auto* b = g_lists.find(bundle);
    if (b && b->active) real<&L::ExecuteBundle>(l.right.Get(), b->right.Get()), l.uses.insert(l.uses.end(), b->uses.begin(), b->uses.end());
    else EYES_NOTE("a bundle without a second one");
  });
  ON(L, SetDescriptorHeaps, [](List& l, UINT n, ID3D12DescriptorHeap* const* heaps) {
    ID3D12DescriptorHeap* own[2]{};
    for (UINT i = 0; i < n && i < 2; ++i) {
      auto* h = descriptors_of(heaps[i]);
      own[i] = h && h->right ? h->right.Get() : heaps[i];
    }
    real<&L::SetDescriptorHeaps>(l.right.Get(), n, own);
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
  ADDRESS(SetComputeRootUnorderedAccessView);
  ADDRESS(SetGraphicsRootUnorderedAccessView);
  ON(L, IASetIndexBuffer, [](List& l, const D3D12_INDEX_BUFFER_VIEW* v) {
    auto x = v ? *v : D3D12_INDEX_BUFFER_VIEW{};
    x.BufferLocation = right_va(x.BufferLocation);
    real<&L::IASetIndexBuffer>(l.right.Get(), v ? &x : nullptr);
  });
  ON(L, IASetVertexBuffers, [](List& l, UINT first, UINT n, const D3D12_VERTEX_BUFFER_VIEW* v) {
    D3D12_VERTEX_BUFFER_VIEW own[D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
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
    ON(L4, BuildRaytracingAccelerationStructure, [](List& l, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC* d, UINT, const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC*) { structure(l, *d); });
    ON(L4, CopyRaytracingAccelerationStructure, [](List& l, UINT64 to, UINT64 from, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE m) {
      if (auto* r = res_at(to); r && r->written) real<&L4::CopyRaytracingAccelerationStructure>(right<L4>(l), right_va(to), right_va(from), m);
    });
    ON(L4, SetPipelineState1, [](List& l, ID3D12StateObject* s) {
      l.pipeline = nullptr;
      EYES_NOTE("a state object's constants have no rules yet");
      real<&L4::SetPipelineState1>(right<L4>(l), s);
    });
    ON(L4, DispatchRays, [](List& l, const D3D12_DISPATCH_RAYS_DESC* d) {
      work(l, true);
      auto x = *d;
      for (auto* va : {&x.RayGenerationShaderRecord.StartAddress, &x.MissShaderTable.StartAddress, &x.HitGroupTable.StartAddress, &x.CallableShaderTable.StartAddress})
        *va = right_va(*va);
      real<&L4::DispatchRays>(right<L4>(l), &x);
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

// The second eye's records and copies: what the GPU writes gets a copy for the right eye, made together with the
// game's object, and every descriptor heap a second one in which the same place holds the right eye's view.
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <unordered_map>

#include "core/kept.h"
#include "core/log.h"
#include "ports/anvil12_eyes_hook.h"

namespace anvil12::eyes {
Settings g_set;
ComPtr<ID3D12Device>& g_device = aco::kept<ComPtr<ID3D12Device>>();
std::atomic<unsigned> g_frame{};
std::atomic<UINT64> g_activations{};
thread_local int t_alone{};
namespace {
using D = ID3D12Device;
Map<Res, 1 << 18> g_resources;
Map<Memory, 1 << 14> g_memory;
Map<Descriptors, 1 << 12> g_descriptors;
Map<Root, 1 << 14> g_roots;
Map<Pipeline, 1 << 17> g_pipelines;
Map<Queries, 1 << 10> g_queries;
Map<const char, 1 << 12> g_signatures;  // only those whose arguments carry addresses
Map<const char, 1 << 12> g_plain_signatures;  // and those that are one draw with indices each

// ---------------------------------------------------------------- the end of an object
const GUID watch_key = {0x61b0a7c2, 0x3f6e, 0x4d0b, {0x8e, 0x11, 0x5a, 0x92, 0x0c, 0x77, 0xd4, 0x3e}};
struct Watch final : IUnknown {
  std::atomic<ULONG> refs{1};
  void (*gone)(void*);
  void* record;
  Watch(void (*g)(void*), void* r) : gone(g), record(r) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override {
    *out = this;
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG left = --refs;
    if (!left) gone(record), delete this;
    return left;
  }
};
// ---------------------------------------------------------------- addresses
// Buffers by address, a page of 64 KB at a time, which is how buffers are aligned. Readers never wait.
constexpr int page_bits = 16, leaf_bits = 16;
using Leaf = std::atomic<Res*>[1 << leaf_bits];
std::atomic<Leaf*> g_leaves[1 << (48 - page_bits - leaf_bits)];
std::mutex g_buffers_lock;
UINT64 g_serial{};

std::atomic<Res*>* page_at(UINT64 page, bool make) {
  page &= (1ull << (48 - page_bits)) - 1;  // AMD's driver gives buffers addresses with the upper 17 bits set
  auto& leaf = g_leaves[page >> leaf_bits];
  auto* l = leaf.load(std::memory_order_acquire);
  if (!l && make) leaf.store(l = reinterpret_cast<Leaf*>(new std::atomic<Res*>[1 << leaf_bits]{}), std::memory_order_release);  // g_buffers_lock
  return l ? &(*l)[page & ((1 << leaf_bits) - 1)] : nullptr;
}
// Of the buffers placed in the same memory, the newest one here.
Res* also_there(const Res& r, UINT64 begin, UINT64 end) {
  Res* best{};
  if (r.memory)
    for (auto* o : r.memory->placed)
      if (o->va && !o->gone && o->va < end && o->va + o->size > begin && (!best || o->serial > best->serial)) best = o;
  return best;
}
void add_buffer(Res* r) {
  std::lock_guard guard(g_buffers_lock);
  if (r->va & ((1 << page_bits) - 1)) EYES_NOTE("a buffer isn't aligned to 64 KB: one beside it may not be found");
  for (UINT64 p = r->va >> page_bits; p <= (r->va + r->size - 1) >> page_bits; ++p)
    if (auto* at = page_at(p, true)) {
      // Buffers that share memory: harmless while they lie the same way in the copy.
      if (auto* before = at->load(std::memory_order_relaxed); before && before->writable != r->writable)
        EYES_NOTE("buffers with and without a copy share an address: the newest is taken");
      at->store(r, std::memory_order_release);
    }
}
void forget_buffer(Res* r) {
  std::lock_guard guard(g_buffers_lock);
  for (UINT64 p = r->va >> page_bits; p <= (r->va + r->size - 1) >> page_bits; ++p)
    if (auto* at = page_at(p, false); at && at->load(std::memory_order_relaxed) == r)
      at->store(also_there(*r, p << page_bits, (p + 1) << page_bits), std::memory_order_release);
}

// ---------------------------------------------------------------- resources
constexpr auto gpu_writes =
    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

std::mutex g_all_lock;
std::vector<Res*> g_all;
std::vector<Queries*> g_all_queries;

struct How {
  Copies kind;
  D3D12_HEAP_PROPERTIES properties;
  D3D12_HEAP_FLAGS flags{};
  Memory* memory{};
  UINT64 at{};
  bool cached{};
};
Res* add_resource(ID3D12Resource* left, const How& how, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear) {
  auto* r = new Res;
  r->left = left, r->desc = left->GetDesc();
  r->kind = how.kind, r->properties = how.properties, r->flags = how.flags, r->memory = how.memory, r->at = how.at;
  // What rays are traced against has no copy: both eyes use the left one's. See lists.cpp, `build`.
  constexpr auto structure_flag = D3D12_RESOURCE_FLAGS(0x100);  // D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE, newer than our headers
  const bool structure = state == D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE || (r->desc.Flags & structure_flag);
  // Resynced's constants lie in heaps of the custom kind.
  const auto page = how.properties.CPUPageProperty;
  const bool custom = how.properties.Type == D3D12_HEAP_TYPE_CUSTOM;
  r->upload = how.properties.Type == D3D12_HEAP_TYPE_UPLOAD || (custom && page >= D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE);
  r->cpu = how.properties.Type == D3D12_HEAP_TYPE_READBACK || (custom && page == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK);
  r->writable = (r->desc.Flags & gpu_writes) && !r->upload && !r->cpu && !structure;
  r->cached = how.cached;
  r->activated = ++g_activations;
  if (r->writable && r->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) r->state = {UINT(state)};
  if (r->memory) {
    std::lock_guard guard(g_buffers_lock);
    r->memory->placed.push_back(r);
  }
  if (r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) r->va = left->GetGPUVirtualAddress(), r->size = r->desc.Width;
  {
    std::lock_guard guard(g_all_lock);
    r->serial = ++g_serial;
    g_all.push_back(r);
  }
  if (g_set.copies && r->writable && FAILED(make_twin(*r, state, clear))) EYES_NOTE("a resource the GPU writes has no copy: both eyes share it");
  if (r->va) add_buffer(r);
  if (!g_resources.set(left, r)) EYES_NOTE("too many resources");
  watch(left, [](void* p) {
    auto* gone = static_cast<Res*>(p);
    gone->gone = true;  // before the wait: while 3D is switched on, nothing may make a view of what no longer has an image
    Gate gate;
    g_resources.drop(gone->left, gone);
    if (gone->memory) {
      std::lock_guard guard(g_buffers_lock);
      std::erase(gone->memory->placed, gone);
    }
    if (gone->va) forget_buffer(gone);
    gone->right.Reset(), gone->written = false, gone->cpu_right = nullptr;
  }, r);
  return r;
}
template <class T>
T* made(HRESULT hr, void** out) {
  return SUCCEEDED(hr) && out ? static_cast<T*>(*out) : nullptr;
}
D3D12_HEAP_PROPERTIES default_memory() { return {D3D12_HEAP_TYPE_DEFAULT}; }

// ---------------------------------------------------------------- pipelines and root signatures
std::string digest(const D3D12_SHADER_BYTECODE& code) {
  std::string text;
  if (code.pShaderBytecode && code.BytecodeLength >= 20)
    for (int i = 4; i < 20; ++i) {
      char two[3];
      snprintf(two, 3, "%02x", static_cast<const BYTE*>(code.pShaderBytecode)[i]);
      text += two;
    }
  return text;
}
std::string formats_of(const DXGI_FORMAT* f, UINT n) {  // 28,28,29,28,26
  std::string text;
  for (UINT i = 0; i < n; ++i) text += (i ? "," : "") + std::to_string(int(f[i]));
  return text;
}
UINT bytes_of(DXGI_FORMAT f) {  // of what a vertex holds, for a layout that leaves the places to the runtime
  switch (f) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT: return 16;
    case DXGI_FORMAT_R32G32B32_FLOAT: return 12;
    case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R32G32_UINT: return 8;
    default: return 4;
  }
}
void keep_shaders(const std::vector<D3D12_SHADER_BYTECODE>& shaders) {
  const auto folder = aco::out_dir() + L"\\shaders";
  CreateDirectoryW(folder.c_str(), nullptr);
  for (const auto& s : shaders) {
    const auto name = digest(s);
    if (name.empty()) continue;
    if (FILE* f = _wfopen((folder + L"\\" + std::wstring(name.begin(), name.end()) + L".dxil").c_str(), L"wb"))
      fwrite(s.pShaderBytecode, 1, s.BytecodeLength, f), fclose(f);
  }
}
// What the compiler says of a shader beside its code: whether it asks for rays by itself (RayQuery).
bool asks_rays(const D3D12_SHADER_BYTECODE& code) {
  const auto* at = static_cast<const BYTE*>(code.pShaderBytecode);
  const auto number = [&](size_t where) { UINT v; return memcpy(&v, at + where, 4), v; };
  if (!at || code.BytecodeLength < 32 || memcmp(at, "DXBC", 4)) return false;
  for (UINT i = 0, n = number(28); i < n && 36 + i * 4 <= code.BytecodeLength; ++i)
    if (const size_t part = number(32 + i * 4); part + 16 <= code.BytecodeLength && !memcmp(at + part, "SFI0", 4)) return number(part + 8) & 0x100000;  // D3D_SHADER_REQUIRES_RAYTRACING_TIER_1_1
  return false;
}
void add_pipeline(void* object, const std::vector<D3D12_SHADER_BYTECODE>& shaders, const std::string& formats = "", const D3D12_INPUT_LAYOUT_DESC& layout = {}) {
  auto* p = new Pipeline;
  std::vector<std::string> digests;
  for (const auto& s : shaders)
    if (auto name = digest(s); !name.empty()) digests.push_back(std::move(name));
  p->rules = rows::of_shaders(digests, formats), p->blurs = rows::blurs(digests), p->composes = rows::composes(digests), p->once = rows::once(digests), p->same = rows::same(digests), p->rays = std::any_of(shaders.begin(), shaders.end(), asks_rays);
  for (const auto* r : p->rules) p->spaces |= r->space < 64 ? UINT64(1) << r->space : 0;
  for (const auto& d : digests) p->shaders += (p->shaders.empty() ? "" : " ") + d;
  if ((p->interface_ = rows::draws_interface(digests))) {
    UINT next[D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT]{};
    for (UINT i = 0; i < layout.NumElements; ++i) {
      const auto& e = layout.pInputElementDescs[i];
      const UINT slot = std::min<UINT>(e.InputSlot, std::size(next) - 1), at = e.AlignedByteOffset == D3D12_APPEND_ALIGNED_ELEMENT ? next[slot] : e.AlignedByteOffset;
      next[slot] = at + bytes_of(e.Format);
      char text[160];
      snprintf(text, sizeof(text), "%s[\"%.40s\",%u,%u,%u,%u,%u]", i ? "," : "", e.SemanticName, e.SemanticIndex, UINT(e.Format), at, e.InputSlot, e.InstanceDataStepRate);
      p->layout += text;
      if (!_stricmp(e.SemanticName, "POSITION") && !e.InputSlot && !at) p->corners = e.Format == DXGI_FORMAT_R32G32_FLOAT || e.Format == DXGI_FORMAT_R32G32B32_FLOAT;
      if (!_stricmp(e.SemanticName, "COLOR") && !e.InputSlot && !e.SemanticIndex && e.Format == DXGI_FORMAT_R8G8B8A8_UNORM) p->colour = at;
      const bool each = e.InputSlotClass == D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA;  // so in the game (r36)
      if (!_stricmp(e.SemanticName, "TEXCOORD") && e.SemanticIndex == 1 && slot == UINT(each) && e.Format == DXGI_FORMAT_R32_UINT)
        p->element = at, p->element_each = each, p->element_rate = e.InstanceDataStepRate;
    }
    p->layout = "[" + p->layout + "]";
    p->corners = p->corners && p->colour && rows::on_the_land(digests);
  }
  if (g_set.shaders && formats == "28,28,29,28,26" && !rows::named(digests)) keep_shaders(shaders);
  if (!g_pipelines.set(object, p)) EYES_NOTE("too many pipelines");
}
std::vector<D3D12_SHADER_BYTECODE> shaders_in(const D3D12_PIPELINE_STATE_STREAM_DESC& d, std::string& formats, D3D12_INPUT_LAYOUT_DESC& layout) {
  std::vector<D3D12_SHADER_BYTECODE> shaders;
  const auto* at = static_cast<const BYTE*>(d.pPipelineStateSubobjectStream);
  const auto* end = at + d.SizeInBytes;
  while (at + sizeof(void*) <= end) {
    // Each part starts on a pointer's boundary: its type, then the value on the value's own.
    using T = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE;
    const auto type = *reinterpret_cast<const T*>(at);
    size_t size{}, align = 4;
    switch (type) {
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: size = align = 8; break;
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
        size = sizeof(D3D12_SHADER_BYTECODE), align = 8;
        shaders.push_back(*reinterpret_cast<const D3D12_SHADER_BYTECODE*>(at + 8));
        break;
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: size = sizeof(D3D12_STREAM_OUTPUT_DESC), align = 8; break;
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: size = sizeof(D3D12_BLEND_DESC); break;
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: size = sizeof(D3D12_RASTERIZER_DESC); break;
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: size = sizeof(D3D12_DEPTH_STENCIL_DESC); break;
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: size = sizeof(D3D12_DEPTH_STENCIL_DESC1); break;
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:
        size = sizeof(D3D12_INPUT_LAYOUT_DESC), align = 8;
        layout = *reinterpret_cast<const D3D12_INPUT_LAYOUT_DESC*>(at + 8);
        break;
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: {
        size = sizeof(D3D12_RT_FORMAT_ARRAY);
        const auto& f = *reinterpret_cast<const D3D12_RT_FORMAT_ARRAY*>(at + sizeof(T));
        formats = formats_of(f.RTFormats, std::min(f.NumRenderTargets, 8u));
        break;
      }
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: size = sizeof(DXGI_SAMPLE_DESC); break;
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: size = sizeof(D3D12_CACHED_PIPELINE_STATE), align = 8; break;
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: size = sizeof(D3D12_VIEW_INSTANCING_DESC), align = 8; break;
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: size = 4; break;
      default:
        EYES_NOTE("a pipeline has a part of unknown type %d: the rest isn't read", int(type));
        return shaders;
    }
    const size_t whole = (sizeof(T) + align - 1) / align * align + size;
    at += (whole + sizeof(void*) - 1) / sizeof(void*) * sizeof(void*);
  }
  return shaders;
}
void add_root(ID3D12RootSignature* object, const void* bytes, SIZE_T size) {
  auto* root = new Root;
  root->object = object;
  g_roots.set(object, root);
  static auto make = reinterpret_cast<decltype(&D3D12CreateVersionedRootSignatureDeserializer)>(
      system_export("D3D12CreateVersionedRootSignatureDeserializer"));
  ComPtr<ID3D12VersionedRootSignatureDeserializer> read;
  const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* d{};
  if (!make || FAILED(make(bytes, size, IID_PPV_ARGS(&read))) ||
      FAILED(read->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &d)))
    return EYES_NOTE("a root signature can't be read: its constants stay where they are");
  for (UINT i = 0; i < d->Desc_1_1.NumParameters; ++i) {
    const auto& p = d->Desc_1_1.pParameters[i];
    Root::Param param{p.ParameterType, p.Descriptor.ShaderRegister, p.Descriptor.RegisterSpace, {}, {}, {}};
    if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
      UINT next = 0;
      for (UINT k = 0; k < p.DescriptorTable.NumDescriptorRanges; ++k) {
        const auto& r = p.DescriptorTable.pDescriptorRanges[k];
        const UINT at = r.OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND ? next : r.OffsetInDescriptorsFromTableStart;
        next = at + r.NumDescriptors;
        if (r.RangeType != D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) param.count = r.NumDescriptors == ~0u || param.count == ~0u ? ~0u : std::max(param.count, next);
        if (r.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV) param.reads.push_back({r.BaseShaderRegister, r.RegisterSpace, r.NumDescriptors, at});
        if (r.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) param.constants.push_back({r.BaseShaderRegister, r.RegisterSpace, r.NumDescriptors, at});
        if (r.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) param.writes.push_back({r.BaseShaderRegister, r.RegisterSpace, r.NumDescriptors, at});
      }
    }
    root->params.push_back(std::move(param));
  }
}

// ---------------------------------------------------------------- descriptors
constexpr int most_heaps = 4096;
std::atomic<Descriptors*> g_heaps[most_heaps];
std::atomic<int> g_heap_count{};
template <class In>
Descriptors* find_heap(Descriptors*& last, In in) {
  if (last && last->live.load(std::memory_order_relaxed) && in(*last)) return last;
  const int n = g_heap_count.load(std::memory_order_acquire);
  for (int i = 0; i < n; ++i)
    if (auto* h = g_heaps[i].load(std::memory_order_acquire); h && h->live.load(std::memory_order_relaxed) && in(*h)) return last = h;
  return nullptr;
}
bool second_heap(Descriptors& h);
void add_descriptors(ID3D12DescriptorHeap* heap, const D3D12_DESCRIPTOR_HEAP_DESC& desc) {
  if (t_alone) return;
  auto* h = new Descriptors;
  h->desc = desc, h->left = heap, h->step = g_device->GetDescriptorHandleIncrementSize(desc.Type);
  h->bytes = UINT64(desc.NumDescriptors) * h->step;
  h->within = h->step & (h->step - 1) || g_set.fault == Settings::near_heaps ? 0 : h->step - 1;
  const bool visible = desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  h->cpu = heap->GetCPUDescriptorHandleForHeapStart().ptr;
  if (visible) h->gpu = heap->GetGPUDescriptorHandleForHeapStart().ptr;
  if (desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
    if (g_set.copies && !second_heap(*h)) EYES_NOTE("no second descriptor heap: both eyes use the game's");
    h->constants.resize(desc.NumDescriptors);
  }
  g_descriptors.set(heap, h);
  static std::mutex lock;
  std::lock_guard guard(lock);
  // vkd3d-proton gives a dying heap's handles to the next one before its Watch hears of it (its source): the old record must not be found any more.
  for (int i = 0; i < g_heap_count; ++i)
    if (auto* old = g_heaps[i].load(); old->live && (old->cpu == h->cpu || (h->gpu && old->gpu == h->gpu))) old->live = false;
  int at = -1;
  for (int i = 0; i < g_heap_count && at < 0; ++i)  // the place of one that is gone
    if (!g_heaps[i].load()->live) at = i;
  if (at < 0) at = g_heap_count;
  if (at == most_heaps) return EYES_NOTE("too many descriptor heaps");
  g_heaps[at] = h;
  if (at == g_heap_count) ++g_heap_count;
  watch(heap, [](void* p) {
    Gate gate;
    auto* gone = static_cast<Descriptors*>(p);
    g_descriptors.drop(gone->left, gone);
    gone->live = false, gone->right.Reset(), gone->right_cpu = gone->right_gpu = 0;
  }, h);
}
Constants* constants_at(D3D12_CPU_DESCRIPTOR_HANDLE handle, UINT& left) {
  auto* h = heap_at(handle.ptr);
  if (!h || h->constants.empty()) return nullptr;
  const UINT i = UINT((handle.ptr - h->cpu) / h->step);
  left = h->desc.NumDescriptors - i;
  return &h->constants[i];
}
void set_constants(D3D12_CPU_DESCRIPTOR_HANDLE to, Constants value) {
  UINT left;
  if (auto* c = constants_at(to, left)) *c = value;
}
void copy_constants(D3D12_CPU_DESCRIPTOR_HANDLE to, D3D12_CPU_DESCRIPTOR_HANDLE from, UINT n) {
  UINT a, b;
  auto *t = constants_at(to, a), *f = constants_at(from, b);
  if (t && f) std::copy_n(f, std::min({n, a, b}), t);
}
// Views, kept once each: descriptors are copied all the time, and made rarely.
const View* view_of(View::Kind kind, ID3D12Resource* resource, ID3D12Resource* counter, const void* desc, size_t size) {
  View v;
  memset(static_cast<void*>(&v), 0, sizeof(v));
  v.kind = kind, v.res = res_of(resource), v.counter = res_of(counter), v.described = desc;
  if (desc) memcpy(static_cast<void*>(&v.s), desc, size);
  const std::string_view key(reinterpret_cast<const char*>(&v), sizeof(v));
  static std::mutex lock;
  static std::unordered_map<std::string_view, const View*> all;
  std::lock_guard guard(lock);
  if (auto i = all.find(key); i != all.end()) return i->second;
  auto* kept = new View(v);
  memcpy(static_cast<void*>(kept), &v, sizeof(v));
  all.emplace(std::string_view(reinterpret_cast<const char*>(kept), sizeof(v)), kept);
  if (all.size() == 1u << 20) EYES_NOTE("a million different views: their records take 100 MB");
  return kept;
}
// Nothing of the right eye may write into what the eyes share: such a view becomes an empty one.
ID3D12Resource* written_by_right(const Res* r) {
  if (!r) return nullptr;
  if (!r->written) EYES_NOTE("a view lets the GPU write a resource without a copy: the right eye's writes go nowhere");
  return r->twin();
}
void right_view(const View& v, D3D12_CPU_DESCRIPTOR_HANDLE at) {
  auto* d = g_device.Get();
  if ((v.res && v.res->gone) || (v.counter && v.counter->gone)) return;
  switch (v.kind) {
    case View::srv: {
      auto* r = !v.res ? nullptr : v.res->written ? v.res->twin() : v.res->left;
      return real<&D::CreateShaderResourceView>(d, r, v.described ? &v.s : nullptr, at);  // one for rays names the left eye's structure
    }
    case View::uav: {
      auto* own = written_by_right(v.res);
      const D3D12_UNORDERED_ACCESS_VIEW_DESC empty{DXGI_FORMAT_R32_FLOAT, D3D12_UAV_DIMENSION_TEXTURE2D};
      return real<&D::CreateUnorderedAccessView>(d, own, own && v.counter ? written_by_right(v.counter) : nullptr,
                                                 v.described ? &v.u : own ? nullptr : &empty, at);
    }
    case View::rtv: {
      auto* own = written_by_right(v.res);
      const D3D12_RENDER_TARGET_VIEW_DESC empty{DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RTV_DIMENSION_TEXTURE2D};
      return real<&D::CreateRenderTargetView>(d, own, v.described ? &v.r : own ? nullptr : &empty, at);
    }
    case View::dsv: {
      auto* own = written_by_right(v.res);
      const D3D12_DEPTH_STENCIL_VIEW_DESC empty{DXGI_FORMAT_D32_FLOAT, D3D12_DSV_DIMENSION_TEXTURE2D};
      return real<&D::CreateDepthStencilView>(d, own, v.described ? &v.d : own ? nullptr : &empty, at);
    }
  }
}
void right_block(const Constants& c, D3D12_CPU_DESCRIPTOR_HANDLE at) {
  const D3D12_CONSTANT_BUFFER_VIEW_DESC d{right_constants(c.va), c.size};
  real<&D::CreateConstantBufferView>(g_device.Get(), c.va ? &d : nullptr, at);
}
template <class Desc>
void made_view(View::Kind kind, ID3D12Resource* r, ID3D12Resource* counter, const Desc* d, D3D12_CPU_DESCRIPTOR_HANDLE to) {
  if (t_alone) return;
  auto* v = view_of(kind, r, counter, d, sizeof(Desc));
  set_constants(to, {UINT64(v), 0, true});
  if (const auto at = right_of(to); at.ptr != to.ptr) right_view(*v, at);
}
bool second_heap(Descriptors& h) {
  if (h.desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) return true;
  if (FAILED(real<&D::CreateDescriptorHeap>(g_device.Get(), &h.desc, IID_PPV_ARGS(&h.right)))) return false;
  if (h.gpu) h.right_gpu = h.right->GetGPUDescriptorHandleForHeapStart().ptr;
  h.right_cpu = h.right->GetCPUDescriptorHandleForHeapStart().ptr;
  return true;
}
void add_library(ID3D12PipelineLibrary* library) {
  EYES_AFTER(library, ID3D12PipelineLibrary, LoadGraphicsPipeline,
             [](ID3D12PipelineLibrary*, HRESULT hr, LPCWSTR, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d, REFIID, void** out) {
               if (auto* p = made<void>(hr, out)) add_pipeline(p, {d->VS, d->PS, d->DS, d->HS, d->GS}, formats_of(d->RTVFormats, std::min(d->NumRenderTargets, 8u)), d->InputLayout);
             });
  EYES_AFTER(library, ID3D12PipelineLibrary, LoadComputePipeline,
             [](ID3D12PipelineLibrary*, HRESULT hr, LPCWSTR, const D3D12_COMPUTE_PIPELINE_STATE_DESC* d, REFIID, void** out) {
               if (auto* p = made<void>(hr, out)) add_pipeline(p, {d->CS});
             });
  ComPtr<ID3D12PipelineLibrary1> newer;
  if (SUCCEEDED(library->QueryInterface(IID_PPV_ARGS(&newer))))
    EYES_AFTER(newer.Get(), ID3D12PipelineLibrary1, LoadPipeline,
               [](ID3D12PipelineLibrary1*, HRESULT hr, LPCWSTR, const D3D12_PIPELINE_STATE_STREAM_DESC* d, REFIID, void** out) {
                 std::string formats;
                 D3D12_INPUT_LAYOUT_DESC layout{};
                 if (auto* p = made<void>(hr, out)) {
                   const auto shaders = shaders_in(*d, formats, layout);
                   add_pipeline(p, shaders, formats, layout);
                 }
               });
}

// ---------------------------------------------------------------- memory for constants
// Resynced keeps its constants in the card's memory, written combined (its log: heap type 4, page 2, pool 2). The CPU writes there quickly, but each read goes over the
// bus, and every submission has to read them. [eyes] cached=<bytes> asks for ordinary memory of the system instead, for custom heaps and buffers of exactly that
// size: the right eye's constants always lie there. Off by default: it changes the game's own memory, so the left eye's shaders read it over the bus.
bool cached_memory(D3D12_HEAP_PROPERTIES& p, UINT64 size) {
  if (!g_set.cached || size != g_set.cached || p.Type != D3D12_HEAP_TYPE_CUSTOM || p.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE) return false;
  ACO_LOG("eyes: %llu bytes of upload memory (pool %d) are made readable for the CPU, in the system's memory", (unsigned long long)size, int(p.MemoryPoolPreference));
  p.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK, p.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
  return true;
}
HRESULT WINAPI create_committed(D* self, const D3D12_HEAP_PROPERTIES* memory, D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC* d, D3D12_RESOURCE_STATES state,
                                const D3D12_CLEAR_VALUE* clear, REFIID id, void** out) {
  auto other = memory ? *memory : D3D12_HEAP_PROPERTIES{};
  bool cached = memory && d && d->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && cached_memory(other, d->Width);
  auto hr = real<&D::CreateCommittedResource>(self, cached ? &other : memory, flags, d, state, clear, id, out);
  if (cached && FAILED(hr)) {
    EYES_NOTE("no such memory (0x%08lx): the game gets what it asked for", hr);
    cached = false, hr = real<&D::CreateCommittedResource>(self, memory, flags, d, state, clear, id, out);
  }
  Gate gate;
  Fault fault;
  if (t_alone) return hr;
  if (auto* r = made<ID3D12Resource>(hr, out)) add_resource(r, {committed, *memory, flags, nullptr, 0, cached}, state, clear);
  return hr;
}
HRESULT WINAPI create_heap(D* self, const D3D12_HEAP_DESC* d, REFIID id, void** out) {
  auto other = d ? *d : D3D12_HEAP_DESC{};
  bool cached = d && cached_memory(other.Properties, d->SizeInBytes);
  auto hr = real<&D::CreateHeap>(self, cached ? &other : d, id, out);
  if (cached && FAILED(hr)) {
    EYES_NOTE("no such memory (0x%08lx): the game gets what it asked for", hr);
    cached = false, hr = real<&D::CreateHeap>(self, d, id, out);
  }
  Gate gate;
  Fault fault;
  if (t_alone) return hr;
  if (auto* h = made<ID3D12Heap>(hr, out)) {
    auto* m = new Memory;
    m->left = h, m->desc = *d, m->cached = cached;
    g_memory.set(h, m);
    watch(h, [](void* p) {
      auto* gone = static_cast<Memory*>(p);
      g_memory.drop(gone->left, gone), gone->right.Reset();
    }, m);
  }
  return hr;
}
}  // namespace

void watch(ID3D12Object* object, void (*gone)(void*), void* record) {
  auto* w = new Watch(gone, record);
  object->SetPrivateDataInterface(watch_key, w);
  w->Release();
}
void note(std::atomic<unsigned>& count, const char* fmt, ...) {
  if (count++) return;
  char text[512];
  va_list args;
  va_start(args, fmt);
  vsnprintf(text, sizeof(text), fmt, args);
  va_end(args);
  ACO_LOG("eyes: note: %s", text);
}

void remake(const Constants& c, bool right, D3D12_CPU_DESCRIPTOR_HANDLE at) {
  if (!c.view) {  // the eyes' blocks are the same wherever no rule moves one
    const D3D12_CONSTANT_BUFFER_VIEW_DESC d{c.va, c.size};
    return real<&D::CreateConstantBufferView>(g_device.Get(), c.va ? &d : nullptr, at);
  }
  const auto& v = *reinterpret_cast<const View*>(c.va);
  if (v.kind != View::srv || (v.res && v.res->gone) || (!v.res && !v.described)) {
    D3D12_SHADER_RESOURCE_VIEW_DESC empty{DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, {}};
    empty.Texture2D.MipLevels = 1;
    return real<&D::CreateShaderResourceView>(g_device.Get(), nullptr, &empty, at);
  }
  if (right) return right_view(v, at);
  real<&D::CreateShaderResourceView>(g_device.Get(), v.res ? v.res->left : nullptr, v.described ? &v.s : nullptr, at);
}
const View* view_at(D3D12_CPU_DESCRIPTOR_HANDLE handle) {
  UINT left;
  auto* c = constants_at(handle, left);
  return c && c->view ? reinterpret_cast<const View*>(c->va) : nullptr;
}
std::string described(const Res& r) {
  static const GUID wide_name = {0x4cca5fd8, 0x921f, 0x42c8, {0x85, 0x66, 0x70, 0xca, 0xf2, 0xa9, 0xb7, 0x41}};  // WKPDID_D3DDebugObjectNameW: SetName's
  char name[128]{}, text[256];
  UINT size = sizeof(name) - 1;
  wchar_t wide[64]{};
  UINT wide_size = sizeof(wide) - 2;
  if (!r.gone && SUCCEEDED(r.left->GetPrivateData(wide_name, &wide_size, wide))) snprintf(name, sizeof(name), "%ls", wide);
  else if (r.gone || FAILED(r.left->GetPrivateData(WKPDID_D3DDebugObjectName, &size, name))) strcpy(name, "no name");
  const auto& d = r.desc;
  if (r.va) snprintf(text, sizeof(text), "%s, a buffer of %llu bytes, flags 0x%x, heap type %d", name, (unsigned long long)d.Width, unsigned(d.Flags), int(r.properties.Type));
  else snprintf(text, sizeof(text), "%s, a texture %llux%ux%u, format %d, %u mips, flags 0x%x", name, (unsigned long long)d.Width, d.Height, d.DepthOrArraySize, int(d.Format), d.MipLevels, unsigned(d.Flags));
  return text;
}
Res* res_of(ID3D12Resource* resource) {
  if (!resource) return nullptr;
  if (auto* r = g_resources.find(resource)) return r;
  // A swapchain's buffer, or one made by a call that isn't hooked.
  Gate gate;
  static std::mutex lock;
  std::lock_guard guard(lock);
  if (auto* r = g_resources.find(resource)) return r;
  How how{committed, default_memory()};
  if (FAILED(resource->GetHeapProperties(&how.properties, &how.flags))) how.properties = default_memory();
  how.flags = D3D12_HEAP_FLAG_NONE;
  EYES_NOTE("a resource is seen only when it is used: a swapchain's buffer, or made by a call that isn't followed");
  return add_resource(resource, how, D3D12_RESOURCE_STATE_COMMON, nullptr);
}
HRESULT make_twin(Res& r, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear) {
  if (g_set.off & (r.fed ? fed : r.kind)) {
    EYES_NOTE("a kind of copy is switched off");
    return S_OK;
  }
  auto* d = g_device.Get();
  HRESULT hr = E_NOTIMPL;
  auto out = [&] { return r.right.ReleaseAndGetAddressOf(); };
  if (r.fed) {  // small and few: each its own memory
    const auto where = default_memory();
    hr = real<&D::CreateCommittedResource>(d, &where, D3D12_HEAP_FLAG_NONE, &r.desc, state, nullptr, IID_PPV_ARGS(out()));
  } else if (r.kind == placed) {
    // Placed like the game's: what shares memory there shares it here, and the copies need no more room than the originals.
    if (!r.memory) return E_FAIL;
    std::lock_guard guard(r.memory->lock);
    hr = r.memory->right ? S_OK : real<&D::CreateHeap>(d, &r.memory->desc, IID_PPV_ARGS(&r.memory->right));
    if (SUCCEEDED(hr)) hr = real<&D::CreatePlacedResource>(d, r.memory->right.Get(), r.at, &r.desc, state, clear, IID_PPV_ARGS(out()));
  } else if (r.kind == reserved) {
    // An ordinary buffer of the full size: no tile mappings to repeat.
    const auto where = default_memory();
    if (r.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) EYES_NOTE("a reserved texture that the GPU writes: not built");
    else hr = real<&D::CreateCommittedResource>(d, &where, D3D12_HEAP_FLAG_NONE, &r.desc, state, clear, IID_PPV_ARGS(out()));
  } else {
    hr = real<&D::CreateCommittedResource>(d, &r.properties, r.flags, &r.desc, state, clear, IID_PPV_ARGS(out()));
  }
  if (FAILED(hr)) {
    ACO_LOG("eyes: no copy of a %llu x %u resource, dimension %d: 0x%08lx", (unsigned long long)r.desc.Width, r.desc.Height, r.desc.Dimension, hr);
    return hr;
  }
  r.right_state.assign(1, UINT(state));
  if (r.va) r.right_va = r.right->GetGPUVirtualAddress();
  // The right eye's own objects can come back through a view or a copy.
  auto* own = new Res;
  own->left = r.right.Get(), own->desc = r.desc;
  g_resources.set(own->left, own);
  watch(own->left, [](void* p) {
    auto* gone = static_cast<Res*>(p);
    gone->gone = true;
    g_resources.drop(gone->left, gone);
  }, own);
  r.written = true;
  return hr;
}
std::atomic<unsigned> g_fed{}, g_left_shared{};
unsigned left_shared() { return g_left_shared.exchange(0); }
void feeds(ID3D12Resource* to, ID3D12Resource* from) {
  constexpr UINT64 most = 16 << 20;
  auto* t = res_of(to);
  if (!t || !t->va || t->writable || t->fed || t->upload || t->cpu) return;
  if (from)
    if (auto* f = res_of(from); !f || !(f->writable || f->fed)) return;
  // What figures' skinning has written is the same for both eyes. A buffer that is filled from it once stays shared: a copy for the right eye would mean that
  // the eye starts again, flat for 0.3 s. If it is filled in another frame too, somebody may still have to read the old content, so it gets one after all.
  if (from && res_of(from)->same) {
    unsigned before = 0;
    const unsigned now = g_frame + 1;
    if (t->filled.compare_exchange_strong(before, now)) return void(++g_left_shared);
    if (before == now) return;
  }
  if (t->size > most) return EYES_NOTE("a buffer of more than 16 MB is filled from one that the GPU writes: both eyes share it");
  if (t->fed.exchange(true)) return;
  ++g_fed;
  ACO_LOG("eyes: a buffer of %llu bytes is filled from %s: it gets a copy", (unsigned long long)t->size, from ? "what the GPU writes" : "a query");
}
ID3D12Resource* twin_of(ID3D12Resource* resource) {
  auto* r = res_of(resource);
  return r ? r->twin() : nullptr;
}
ID3D12Resource* twin_if_known(ID3D12Resource* resource) {
  auto* r = g_resources.find(resource);
  return r ? r->twin() : nullptr;
}
Res* res_at(UINT64 va) {
  auto* page = page_at(va >> page_bits, false);
  auto* r = page ? page->load(std::memory_order_acquire) : nullptr;
  if (!r || va - r->va < r->size) return r;
  std::lock_guard guard(g_buffers_lock);  // past the end of the newest one here
  return also_there(*r, va, va + 1);
}
UINT64 right_va(UINT64 va) {
  auto* r = res_at(va);
  return r && r->written ? r->right_va + (va - r->va) : va;
}
UINT64 right_constants(UINT64 va) {
  auto* r = res_at(va);
  if (!r) return va;
  if (r->upload && g_set.copies && !r->cpu_right.load(std::memory_order_acquire) && !(g_set.off & constants)) {
    static std::mutex lock;
    std::lock_guard guard(lock);
    if (!r->cpu_right) {
      // Where the game's lies, or else in the system's memory; of the custom kind, because the GPU may not write to an ordinary upload heap.
      const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE,
                                        r->properties.MemoryPoolPreference == D3D12_MEMORY_POOL_L1 ? D3D12_MEMORY_POOL_L1 : D3D12_MEMORY_POOL_L0},
          upload{D3D12_HEAP_TYPE_UPLOAD};
      const D3D12_RANGE nothing{};
      void *a{}, *b{};
      auto desc = r->desc;
      desc.Flags = D3D12_RESOURCE_FLAG_NONE;
      ComPtr<ID3D12Resource> right;
      r->gpu_fills = SUCCEEDED(real<&D::CreateCommittedResource>(g_device.Get(), &where, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&right)));
      if ((!r->gpu_fills && FAILED(real<&D::CreateCommittedResource>(g_device.Get(), &upload, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&right)))) ||
          FAILED(right->Map(0, &nothing, &b)) || FAILED(r->left->Map(0, nullptr, &a))) {
        EYES_NOTE("no second upload buffer: the right eye gets the left one's constants");
        return va;
      }
      // Where the game's lies decides how long reading it takes: system memory, or (pool 2) the card's.
      ACO_LOG("eyes: constants in a buffer of %llu bytes, heap type %d, page %d, pool %d; the copy %s", (unsigned long long)r->size, int(r->properties.Type),
              int(r->properties.CPUPageProperty), int(r->properties.MemoryPoolPreference), r->gpu_fills ? "in the same kind" : "in an ordinary upload heap");
      r->right_va = right->GetGPUVirtualAddress(), r->cpu_left = static_cast<char*>(a);
      r->right = right;
      r->cpu_right.store(static_cast<char*>(b), std::memory_order_release);
    }
  }
  return r->written || r->cpu_right.load(std::memory_order_acquire) ? r->right_va + (va - r->va) : va;
}
// vkd3d-proton's handles for the CPU are no plain addresses. A heap of 512 views began at ...58009 and took up 16 KB of handles, and a depth view's handle,
// ...5bbc0, lay among them (measured, 29 December 2026). What tells them apart is the place within a step: here 9 and 0.
Descriptors* heap_at(UINT64 cpu) {
  thread_local Descriptors* last{};
  return find_heap(last, [=](const Descriptors& h) { return cpu - h.cpu < h.bytes && !((cpu - h.cpu) & h.within); });
}
Descriptors* heap_at_gpu(UINT64 gpu) {
  thread_local Descriptors* last{};
  return find_heap(last, [=](const Descriptors& h) { return h.gpu && gpu - h.gpu < h.bytes; });
}
Descriptors* descriptors_of(ID3D12DescriptorHeap* heap) { return g_descriptors.find(heap); }
D3D12_CPU_DESCRIPTOR_HANDLE right_of(D3D12_CPU_DESCRIPTOR_HANDLE handle) {
  auto* h = heap_at(handle.ptr);
  return h && h->right_cpu ? D3D12_CPU_DESCRIPTOR_HANDLE{SIZE_T(h->right_cpu + (handle.ptr - h->cpu))} : handle;
}
bool right_has(D3D12_CPU_DESCRIPTOR_HANDLE target) {
  UINT left;
  auto* c = constants_at(target, left);
  if (!c || !c->view) return true;
  auto* r = reinterpret_cast<const View*>(c->va)->res;
  return r && r->written;
}
Root* root_of(ID3D12RootSignature* root) { return g_roots.find(root); }
Pipeline* pipeline_of(ID3D12PipelineState* pipeline) { return g_pipelines.find(pipeline); }
Queries* queries_of(ID3D12QueryHeap* heap) { return g_queries.find(heap); }
bool addresses_in(ID3D12CommandSignature* signature) { return g_signatures.find(signature); }
bool only_draws(ID3D12CommandSignature* signature) { return g_plain_signatures.find(signature); }

std::vector<Res*> all_resources() {
  std::lock_guard guard(g_all_lock);
  std::erase_if(g_all, [](Res* r) { return r->gone.load(); });
  return g_all;
}
Need needed() {
  Need n;
  std::vector<Memory*> heaps;
  for (auto* r : all_resources()) {
    if (r->fed) n.committed += std::max<UINT64>(r->size, 65536);
    if (!r->writable) continue;
    if (r->kind == placed && r->memory) heaps.push_back(r->memory);
    if (r->kind == reserved) n.reserved += r->desc.Width;
    if (r->kind == committed) {
      const auto size = g_device->GetResourceAllocationInfo(0, 1, &r->desc).SizeInBytes;
      if (size != ~0ull) n.committed += size;
    }
  }
  std::sort(heaps.begin(), heaps.end());
  heaps.erase(std::unique(heaps.begin(), heaps.end()), heaps.end());
  for (auto* m : heaps) n.heaps += m->desc.SizeInBytes;
  std::vector<Res*> blocks;
  for (int i = 0; i < g_heap_count; ++i)
    if (auto* h = g_heaps[i].load(); h->live)
      for (const auto& c : h->constants)
        if (!c.view && c.va)
          if (auto* r = res_at(c.va); r && r->upload && (blocks.empty() || blocks.back() != r)) blocks.push_back(r);
  std::sort(blocks.begin(), blocks.end());
  blocks.erase(std::unique(blocks.begin(), blocks.end()), blocks.end());
  for (auto* r : blocks) (r->properties.MemoryPoolPreference == D3D12_MEMORY_POOL_L1 ? n.committed : n.constants) += r->size;
  return n;
}
bool make_copies() {
  g_set.copies = true;
  for (auto* r : all_resources())
    if ((r->writable || r->fed) && !r->written) {
      const auto state = r->state.empty() ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATES(r->state[0]);
      if (const auto hr = make_twin(*r, state, nullptr); hr == E_OUTOFMEMORY) return false;
      else if (FAILED(hr)) EYES_NOTE("a resource the GPU writes has no copy: both eyes share it");
    }
  UINT views = 0, blocks = 0;
  for (int i = 0; i < g_heap_count; ++i) {
    auto* h = g_heaps[i].load();
    if (!h->live || h->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) continue;
    if (!h->right && !second_heap(*h)) return false;
    for (size_t k = 0; k < h->constants.size(); ++k) {
      const auto& c = h->constants[k];
      const D3D12_CPU_DESCRIPTOR_HANDLE at{SIZE_T(h->right_cpu + k * h->step)};
      if (c.view) right_view(*reinterpret_cast<const View*>(c.va), at), ++views;
      else if (c.va) right_block(c, at), ++blocks;
    }
  }
  std::lock_guard guard(g_all_lock);
  for (auto* q : g_all_queries)
    if (!q->gone && !q->right && !(g_set.off & queries)) real<&D::CreateQueryHeap>(g_device.Get(), &q->desc, IID_PPV_ARGS(&q->right));
  ACO_LOG("eyes: %u views and %u constant views written for the right eye", views, blocks);
  return true;
}
void drop_copies() {
  g_set.copies = false;
  tails::forget();
  lamps::forget();
  particles::forget();
  boxes::forget();
  hud::forget();
  worldmap::forget();
  forget_blocks();
  for (auto* r : all_resources()) {
    r->written = false, r->cpu_right = nullptr, r->right_va = 0, r->right.Reset();
    if (r->memory) r->memory->right.Reset();
  }
  for (int i = 0; i < g_heap_count; ++i) {
    auto* h = g_heaps[i].load();
    h->right_cpu = h->right_gpu = 0, h->right.Reset();
  }
  std::lock_guard guard(g_all_lock);
  for (auto* q : g_all_queries) q->right.Reset();
}

void hook_device(D* device) {
  static std::once_flag once;
  std::call_once(once, [&] {
    g_device = device;
#define ON(m, ...) EYES_AFTER(device, D, m, __VA_ARGS__)
    ON(CreateCommandQueue, [](D*, HRESULT hr, const D3D12_COMMAND_QUEUE_DESC* d, REFIID, void** out) {
      if (auto* q = made<ID3D12CommandQueue>(hr, out)) hook_queue(q), queue_made(q, *d);
    });
    ON(CreateCommandList, [](D*, HRESULT hr, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator* a, ID3D12PipelineState* p, REFIID, void** out) {
      if (auto* l = made<ID3D12GraphicsCommandList>(hr, out); l && !t_alone) hook_list(l), created_list(l, a, p, true);
    });
    aco::hook_vtable(device, slot_of<&D::CreateCommittedResource>(), reinterpret_cast<void*>(create_committed));
    aco::hook_vtable(device, slot_of<&D::CreateHeap>(), reinterpret_cast<void*>(create_heap));
    ON(CreatePlacedResource, [](D*, HRESULT hr, ID3D12Heap* heap, UINT64 at, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES state,
                                const D3D12_CLEAR_VALUE* clear, REFIID, void** out) {
      if (t_alone) return;
      auto* r = made<ID3D12Resource>(hr, out);
      auto* m = g_memory.find(heap);
      if (r) add_resource(r, {placed, m ? m->desc.Properties : default_memory(), D3D12_HEAP_FLAG_NONE, m, at, m && m->cached}, state, clear);
    });
    ON(CreateReservedResource, [](D*, HRESULT hr, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, REFIID,
                                  void** out) {
      if (auto* r = made<ID3D12Resource>(hr, out); r && !t_alone) add_resource(r, {reserved, default_memory()}, state, clear);
    });
    ON(CreateDescriptorHeap, [](D*, HRESULT hr, const D3D12_DESCRIPTOR_HEAP_DESC* d, REFIID, void** out) {
      if (auto* h = made<ID3D12DescriptorHeap>(hr, out)) add_descriptors(h, *d);
    });
    ON(CreateQueryHeap, [](D*, HRESULT hr, const D3D12_QUERY_HEAP_DESC* d, REFIID, void** out) {
      if (auto* h = made<ID3D12QueryHeap>(hr, out); h && d->Type == D3D12_QUERY_HEAP_TYPE_OCCLUSION) {
        auto* q = new Queries;
        q->left = h, q->desc = *d;
        watch(h, [](void* p) {
          Gate gate;
          auto* gone = static_cast<Queries*>(p);
          gone->gone = true, g_queries.drop(gone->left, gone), gone->right.Reset();
        }, q);
        {
          std::lock_guard guard(g_all_lock);
          std::erase_if(g_all_queries, [](Queries* old) { return old->gone.load(); });
          g_all_queries.push_back(q);
        }
        if (g_set.copies && !(g_set.off & queries)) real<&D::CreateQueryHeap>(g_device.Get(), d, IID_PPV_ARGS(&q->right));
        g_queries.set(h, q);
      }
    });
    ON(CreateRootSignature, [](D*, HRESULT hr, UINT, const void* bytes, SIZE_T n, REFIID, void** out) {
      if (auto* r = made<ID3D12RootSignature>(hr, out)) add_root(r, bytes, n);
    });
    ON(CreateGraphicsPipelineState, [](D*, HRESULT hr, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d, REFIID, void** out) {
      if (auto* p = made<void>(hr, out)) add_pipeline(p, {d->VS, d->PS, d->DS, d->HS, d->GS}, formats_of(d->RTVFormats, std::min(d->NumRenderTargets, 8u)), d->InputLayout);
    });
    ON(CreateComputePipelineState, [](D*, HRESULT hr, const D3D12_COMPUTE_PIPELINE_STATE_DESC* d, REFIID, void** out) {
      if (auto* p = made<void>(hr, out)) add_pipeline(p, {d->CS});
    });
    ON(CreateCommandSignature, [](D*, HRESULT hr, const D3D12_COMMAND_SIGNATURE_DESC* d, ID3D12RootSignature*, REFIID, void** out) {
      auto* s = made<void>(hr, out);
      constexpr const char* draws = "draws";
      if (s && d->NumArgumentDescs == 1 && d->pArgumentDescs[0].Type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED && d->ByteStride == sizeof(worldmap::Draw)) g_plain_signatures.set(s, draws);
      else if (s && g_plain_signatures.find(s)) g_plain_signatures.drop(s, draws);  // another one has lain at this address
      for (UINT i = 0; s && i < d->NumArgumentDescs; ++i)
        switch (d->pArgumentDescs[i].Type) {
          case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW: case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW:
          case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW: case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
          case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW: g_signatures.set(s, "addresses"); break;
          default: break;
        }
    });
    ON(CreateConstantBufferView, [](D*, const D3D12_CONSTANT_BUFFER_VIEW_DESC* c, D3D12_CPU_DESCRIPTOR_HANDLE to) {
      const auto block = c ? Constants{c->BufferLocation, c->SizeInBytes} : Constants{};
      set_constants(to, block);
      if (const auto at = right_of(to); at.ptr != to.ptr) right_block(block, at);
    });
    ON(CreateShaderResourceView, [](D*, ID3D12Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* v, D3D12_CPU_DESCRIPTOR_HANDLE to) {
      made_view(View::srv, r, nullptr, v, to);
    });
    ON(CreateUnorderedAccessView, [](D*, ID3D12Resource* r, ID3D12Resource* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* v,
                                     D3D12_CPU_DESCRIPTOR_HANDLE to) { made_view(View::uav, r, counter, v, to); });
    ON(CreateRenderTargetView, [](D*, ID3D12Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* v, D3D12_CPU_DESCRIPTOR_HANDLE to) {
      made_view(View::rtv, r, nullptr, v, to);
    });
    ON(CreateDepthStencilView, [](D*, ID3D12Resource* r, const D3D12_DEPTH_STENCIL_VIEW_DESC* v, D3D12_CPU_DESCRIPTOR_HANDLE to) {
      made_view(View::dsv, r, nullptr, v, to);
    });
    ON(CopyDescriptorsSimple, [](D* d, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE to, D3D12_CPU_DESCRIPTOR_HANDLE from, D3D12_DESCRIPTOR_HEAP_TYPE type) {
      if (const auto at = right_of(to); at.ptr != to.ptr) real<&D::CopyDescriptorsSimple>(d, n, at, right_of(from), type);
      if (type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) copy_constants(to, from, n);
    });
    ON(CopyDescriptors, [](D* d, UINT nt, const D3D12_CPU_DESCRIPTOR_HANDLE* to, const UINT* tn, UINT nf, const D3D12_CPU_DESCRIPTOR_HANDLE* from,
                           const UINT* fn, D3D12_DESCRIPTOR_HEAP_TYPE type) {
      if (type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) return;
      thread_local std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> a, b;
      a.assign(to, to + nt), b.assign(from, from + nf);
      for (auto& h : a) h = right_of(h);
      for (auto& h : b) h = right_of(h);
      real<&D::CopyDescriptors>(d, nt, a.data(), tn, nf, b.data(), fn, type);
      const UINT step = g_device->GetDescriptorHandleIncrementSize(type);
      for (UINT i = 0, k = 0, x = 0, y = 0; i < nt && k < nf;) {  // the ranges need not match
        const UINT p = tn ? tn[i] : 1, q = fn ? fn[k] : 1, n = std::min(p - x, q - y);
        copy_constants({to[i].ptr + x * step}, {from[k].ptr + y * step}, n);
        if ((x += n) == p) ++i, x = 0;
        if ((y += n) == q) ++k, y = 0;
      }
    });
#undef ON
    ComPtr<ID3D12Device1> d1;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&d1))))
      EYES_AFTER(d1.Get(), ID3D12Device1, CreatePipelineLibrary, [](ID3D12Device1*, HRESULT hr, const void*, SIZE_T, REFIID, void** out) {
        ComPtr<ID3D12PipelineLibrary> library;
        if (auto* p = made<IUnknown>(hr, out); p && SUCCEEDED(p->QueryInterface(IID_PPV_ARGS(&library)))) add_library(library.Get());
      });
    ComPtr<ID3D12Device2> d2;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&d2))))
      EYES_AFTER(d2.Get(), ID3D12Device2, CreatePipelineState, [](ID3D12Device2*, HRESULT hr, const D3D12_PIPELINE_STATE_STREAM_DESC* d, REFIID, void** out) {
        std::string formats;
        D3D12_INPUT_LAYOUT_DESC layout{};
        if (auto* p = made<void>(hr, out)) {
          const auto shaders = shaders_in(*d, formats, layout);
          add_pipeline(p, shaders, formats, layout);
        }
      });
    ComPtr<ID3D12Device4> d4;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&d4)))) {
      EYES_AFTER(d4.Get(), ID3D12Device4, CreateCommandList1, [](ID3D12Device4*, HRESULT hr, UINT, D3D12_COMMAND_LIST_TYPE, D3D12_COMMAND_LIST_FLAGS, REFIID, void** out) {
        if (auto* l = made<ID3D12GraphicsCommandList>(hr, out)) hook_list(l), created_list(l, nullptr, nullptr, false);
      });
      EYES_AFTER(d4.Get(), ID3D12Device4, CreateCommittedResource1, [](auto&&...) { EYES_NOTE("CreateCommittedResource1 isn't followed"); });
      EYES_AFTER(d4.Get(), ID3D12Device4, CreateHeap1, [](auto&&...) { EYES_NOTE("CreateHeap1 isn't followed"); });
      EYES_AFTER(d4.Get(), ID3D12Device4, CreateReservedResource1, [](auto&&...) { EYES_NOTE("CreateReservedResource1 isn't followed"); });
    }
    ComPtr<ID3D12Device8> d8;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&d8)))) {
      EYES_AFTER(d8.Get(), ID3D12Device8, CreateCommittedResource2, [](auto&&...) { EYES_NOTE("CreateCommittedResource2 isn't followed"); });
      EYES_AFTER(d8.Get(), ID3D12Device8, CreatePlacedResource1, [](auto&&...) { EYES_NOTE("CreatePlacedResource1 isn't followed"); });
    }
    ComPtr<ID3D12Device10> d10;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&d10)))) {
      EYES_AFTER(d10.Get(), ID3D12Device10, CreateCommittedResource3, [](auto&&...) { EYES_NOTE("CreateCommittedResource3 isn't followed"); });
      EYES_AFTER(d10.Get(), ID3D12Device10, CreatePlacedResource2, [](auto&&...) { EYES_NOTE("CreatePlacedResource2 isn't followed"); });
      EYES_AFTER(d10.Get(), ID3D12Device10, CreateReservedResource2, [](auto&&...) { EYES_NOTE("CreateReservedResource2 isn't followed"); });
    }
  });
}
}  // namespace anvil12::eyes

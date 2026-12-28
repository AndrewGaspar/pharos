// The second eye's records and copies: what the GPU writes gets a copy for the right eye, made together with the
// game's object, and every descriptor heap a second one in which the same place holds the right eye's view.
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>

#include "core/log.h"
#include "ports/anvil12_eyes_hook.h"

namespace anvil12::eyes {
Settings g_set;
ComPtr<ID3D12Device> g_device;
std::atomic<unsigned> g_frame{};
namespace {
using D = ID3D12Device;
Map<Res, 1 << 18> g_resources;
Map<Memory, 1 << 14> g_memory;
Map<Descriptors, 1 << 12> g_descriptors;
Map<Root, 1 << 14> g_roots;
Map<Pipeline, 1 << 17> g_pipelines;
Map<Queries, 1 << 10> g_queries;
Map<const char, 1 << 12> g_signatures;  // only those whose arguments carry addresses
std::vector<Rule> g_rules;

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
// Buffers by address, as pieces that don't overlap. Replaced as a whole, so that a reader never waits.
struct Piece {
  UINT64 begin, end;
  Res* res;
};
using Pieces = std::vector<Piece>;
std::atomic<const Pieces*> g_pieces{};
std::mutex g_buffers_lock;
std::set<Res*> g_buffers;
std::vector<std::pair<unsigned, const Pieces*>> g_old;
UINT64 g_serial{};

void rebuild() {  // g_buffers_lock
  struct End {
    UINT64 at;
    bool begins;
    Res* res;
  };
  std::vector<End> ends;
  for (auto* r : g_buffers) ends.push_back({r->va, true, r}), ends.push_back({r->va + r->size, false, r});
  std::sort(ends.begin(), ends.end(), [](const End& a, const End& b) { return a.at < b.at; });
  auto newer = [](Res* a, Res* b) { return a->serial > b->serial; };
  std::set<Res*, decltype(newer)> here(newer);
  auto* pieces = new Pieces;
  for (size_t i = 0; i < ends.size();) {
    const UINT64 at = ends[i].at;
    for (; i < ends.size() && ends[i].at == at; ++i)
      if (ends[i].begins) here.insert(ends[i].res);
      else here.erase(ends[i].res);
    if (here.empty() || i == ends.size()) continue;
    // Buffers that share memory: harmless while they lie the same way in the copy.
    auto* top = *here.begin();
    for (auto* r : here)
      if (r->written != top->written || (r->written && r->right_va - r->va != top->right_va - top->va))
        EYES_NOTE("buffers with and without a copy share an address: the newest is taken");
    pieces->push_back({at, ends[i].at, top});
  }
  if (auto* old = g_pieces.exchange(pieces)) g_old.push_back({g_frame, old});
}
void forget_buffer(Res* r) {
  std::lock_guard guard(g_buffers_lock);
  if (g_buffers.erase(r)) rebuild();
}

// ---------------------------------------------------------------- resources
constexpr auto gpu_writes =
    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

template <class Make>
Res* add_resource(ID3D12Resource* left, const D3D12_HEAP_PROPERTIES& memory, unsigned kind, bool structure, Make make) {
  auto* r = new Res;
  const auto desc = left->GetDesc();
  r->left = left;
  r->upload = memory.Type == D3D12_HEAP_TYPE_UPLOAD;
  r->cpu = memory.Type == D3D12_HEAP_TYPE_READBACK || memory.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
  if ((desc.Flags & gpu_writes) && !r->upload) {
    if (g_set.off & (kind | (structure ? structures : 0))) {
      EYES_NOTE("a kind of copy is switched off");
    } else if (FAILED(make(&r->right))) {
      ACO_LOG("eyes: no copy of a %llu x %u resource, dimension %d", (unsigned long long)desc.Width, desc.Height, desc.Dimension);
      EYES_NOTE("a resource the GPU writes has no copy: both eyes share it");
    } else {
      r->written = true;
      // The right eye's own objects can come back through a view or a copy.
      auto* own = new Res;
      own->left = r->right.Get();
      g_resources.set(own->left, own);
    }
  }
  if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
    r->va = left->GetGPUVirtualAddress(), r->size = desc.Width;
    if (r->right) r->right_va = r->right->GetGPUVirtualAddress();
    std::lock_guard guard(g_buffers_lock);
    r->serial = ++g_serial;
    g_buffers.insert(r);
    rebuild();
  }
  if (!g_resources.set(left, r)) EYES_NOTE("too many resources");
  watch(left, [](void* p) {
    auto* gone = static_cast<Res*>(p);
    if (gone->va) forget_buffer(gone);
    gone->right.Reset();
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
void add_pipeline(void* object, const std::vector<D3D12_SHADER_BYTECODE>& shaders) {
  auto* p = new Pipeline;
  for (const auto& s : shaders) {
    const auto name = digest(s);
    for (const auto& rule : g_rules)
      if (!name.empty() && (rule.shader == "*" || name.starts_with(rule.shader)) &&
          std::find(p->rules.begin(), p->rules.end(), &rule) == p->rules.end())
        p->rules.push_back(&rule);
  }
  if (!g_pipelines.set(object, p)) EYES_NOTE("too many pipelines");
}
std::vector<D3D12_SHADER_BYTECODE> shaders_in(const D3D12_PIPELINE_STATE_STREAM_DESC& d) {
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
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: size = sizeof(D3D12_INPUT_LAYOUT_DESC), align = 8; break;
      case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: size = sizeof(D3D12_RT_FORMAT_ARRAY); break;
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
    Root::Param param{p.ParameterType, p.Descriptor.ShaderRegister, p.Descriptor.RegisterSpace, {}};
    if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
      UINT next = 0;
      for (UINT k = 0; k < p.DescriptorTable.NumDescriptorRanges; ++k) {
        const auto& r = p.DescriptorTable.pDescriptorRanges[k];
        const UINT at = r.OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND ? next : r.OffsetInDescriptorsFromTableStart;
        next = at + r.NumDescriptors;
        if (r.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) param.constants.push_back({r.BaseShaderRegister, r.RegisterSpace, r.NumDescriptors, at});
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
void add_descriptors(ID3D12DescriptorHeap* heap, const D3D12_DESCRIPTOR_HEAP_DESC& desc) {
  auto* h = new Descriptors;
  h->desc = desc, h->left = heap, h->step = g_device->GetDescriptorHandleIncrementSize(desc.Type);
  h->bytes = UINT64(desc.NumDescriptors) * h->step;
  const bool visible = desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  h->cpu = heap->GetCPUDescriptorHandleForHeapStart().ptr;
  if (visible) h->gpu = heap->GetGPUDescriptorHandleForHeapStart().ptr;
  if (desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
    if (FAILED(real<&D::CreateDescriptorHeap>(g_device.Get(), &desc, IID_PPV_ARGS(&h->right)))) {
      EYES_NOTE("no second descriptor heap: both eyes use the game's");
    } else {
      h->right_cpu = h->right->GetCPUDescriptorHandleForHeapStart().ptr;
      if (visible) h->right_gpu = h->right->GetGPUDescriptorHandleForHeapStart().ptr;
    }
    if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) h->constants.resize(desc.NumDescriptors);
  }
  g_descriptors.set(heap, h);
  static std::mutex lock;
  std::lock_guard guard(lock);
  int at = -1;
  for (int i = 0; i < g_heap_count && at < 0; ++i)  // the place of one that is gone
    if (!g_heaps[i].load()->live) at = i;
  if (at < 0) at = g_heap_count;
  if (at == most_heaps) return EYES_NOTE("too many descriptor heaps");
  g_heaps[at] = h;
  if (at == g_heap_count) ++g_heap_count;
  watch(heap, [](void* p) {
    auto* gone = static_cast<Descriptors*>(p);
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
ID3D12Resource* for_right(ID3D12Resource* r) {
  auto* t = r ? twin_of(r) : nullptr;
  return t ? t : r;
}
// Nothing of the right eye may write into what the eyes share: such a view becomes an empty one.
ID3D12Resource* written_by_right(ID3D12Resource* r) {
  if (!r) return nullptr;
  auto* t = twin_of(r);
  if (!t) EYES_NOTE("a view lets the GPU write a resource without a copy: the right eye's writes go nowhere");
  return t;
}

// ---------------------------------------------------------------- settings
Rule parse_rule(const std::string& text) {  // SHADER bB/SPACE SIZE ROW,ROW...
  Rule r;
  char shader[40]{}, rows[400]{};
  if (sscanf(text.c_str(), "%39s b%u/%u %u %399s", shader, &r.base, &r.space, &r.size, rows) != 5) return {};
  r.shader = shader;
  for (char* t = strtok(rows, ","); t; t = strtok(nullptr, ",")) r.rows.push_back(UINT(atoi(t)));
  return r;
}
}  // namespace

void watch(ID3D12Object* object, void (*gone)(void*), void* record) {
  auto* w = new Watch(gone, record);
  object->SetPrivateDataInterface(watch_key, w);
  w->Release();
}
void begin_settings() {
  const auto file = aco::module_dir() + L"\\anvil12-eyes.ini";
  const auto text = [&](const wchar_t* key, const wchar_t* section = L"eyes") {
    wchar_t v[512]{};
    GetPrivateProfileStringW(section, key, L"", v, 512, file.c_str());
    std::string narrow;
    for (const wchar_t* c = v; *c; ++c) narrow += char(*c);
    return narrow;
  };
  g_set.on = atoi(text(L"enabled").c_str());
  g_set.stereo = atoi(text(L"stereo").c_str());
  g_set.check = atoi(text(L"check").c_str());
  g_set.distance = atof(text(L"distance").c_str());
  const auto off = text(L"off"), fault = text(L"fault");
  const std::pair<const char*, unsigned> kinds[] = {{"reserved", reserved}, {"placed", placed}, {"committed", committed}, {"constants", constants},
                                                    {"predication", predication}, {"queries", queries}, {"indirect", indirect}, {"structures", structures}};
  for (auto [name, bit] : kinds)
    if (off.find(name) != off.npos) g_set.off |= bit;
  g_set.fault = fault == "delay" ? Settings::delay : fault == "lock" ? Settings::lock : Settings::none;
  for (int i = 1; i < 1000; ++i) {
    const auto line = text(std::to_wstring(i).c_str(), L"rows");
    if (line.empty()) break;
    if (auto r = parse_rule(line); r.rows.empty()) ACO_LOG("eyes: [rows] %d can't be read: %s", i, line.c_str());
    else g_rules.push_back(std::move(r));
  }
  ACO_LOG("eyes: %s, stereo %d, distance %.4f, %zu rules, off 0x%x, fault %d", g_set.on ? "on" : "off", g_set.stereo, g_set.distance,
          g_rules.size(), g_set.off, int(g_set.fault));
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

Res* res_of(ID3D12Resource* resource) {
  if (!resource) return nullptr;
  if (auto* r = g_resources.find(resource)) return r;
  // A swapchain's buffer, or one made by a call that isn't hooked.
  static std::mutex lock;
  std::lock_guard guard(lock);
  if (auto* r = g_resources.find(resource)) return r;
  D3D12_HEAP_PROPERTIES memory{};
  D3D12_HEAP_FLAGS flags{};
  if (FAILED(resource->GetHeapProperties(&memory, &flags))) memory = default_memory();
  EYES_NOTE("a resource is seen only when it is used: a swapchain's buffer, or made by a call that isn't followed");
  return add_resource(resource, memory, committed, false, [&](ComPtr<ID3D12Resource>* out) {
    const auto desc = resource->GetDesc();
    const auto where = default_memory();
    return real<&D::CreateCommittedResource>(g_device.Get(), &where, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                             IID_PPV_ARGS(out->GetAddressOf()));
  });
}
ID3D12Resource* twin_of(ID3D12Resource* resource) {
  auto* r = res_of(resource);
  return r ? r->twin() : nullptr;
}
Res* res_at(UINT64 va) {
  auto* p = g_pieces.load(std::memory_order_acquire);
  if (!p || !va) return nullptr;
  auto i = std::upper_bound(p->begin(), p->end(), va, [](UINT64 a, const Piece& x) { return a < x.begin; });
  return i != p->begin() && va < (--i)->end ? i->res : nullptr;
}
UINT64 right_va(UINT64 va) {
  auto* r = res_at(va);
  return r && r->written ? r->right_va + (va - r->va) : va;
}
UINT64 right_constants(UINT64 va) {
  auto* r = res_at(va);
  if (!r) return va;
  if (r->upload && !(g_set.off & constants))
    std::call_once(r->once, [&] {
      auto desc = r->left->GetDesc();
      const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_UPLOAD};
      const D3D12_RANGE nothing{};
      void *a{}, *b{};
      ComPtr<ID3D12Resource> right;
      if (FAILED(real<&D::CreateCommittedResource>(g_device.Get(), &where, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                   nullptr, IID_PPV_ARGS(&right))) ||
          FAILED(right->Map(0, &nothing, &b)) || FAILED(r->left->Map(0, nullptr, &a)))
        return EYES_NOTE("no second upload buffer: the right eye gets the left one's constants");
      r->right_va = right->GetGPUVirtualAddress(), r->cpu_left = static_cast<char*>(a), r->cpu_right = static_cast<char*>(b);
      r->right = right;
    });
  return r->right_va ? r->right_va + (va - r->va) : va;
}
Descriptors* heap_at(UINT64 cpu) {
  thread_local Descriptors* last{};
  return find_heap(last, [=](const Descriptors& h) { return cpu - h.cpu < h.bytes; });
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
Root* root_of(ID3D12RootSignature* root) { return g_roots.find(root); }
Pipeline* pipeline_of(ID3D12PipelineState* pipeline) { return g_pipelines.find(pipeline); }
Queries* queries_of(ID3D12QueryHeap* heap) { return g_queries.find(heap); }
bool addresses_in(ID3D12CommandSignature* signature) { return g_signatures.find(signature); }

void frame() {
  const unsigned now = ++g_frame;
  std::lock_guard guard(g_buffers_lock);
  std::erase_if(g_old, [&](auto& old) { return now - old.first > 8 && (delete old.second, true); });
}

void hook_device(D* device) {
  static std::once_flag once;
  std::call_once(once, [&] {
    g_device = device;
#define ON(m, ...) EYES_AFTER(device, D, m, __VA_ARGS__)
    ON(CreateCommandQueue, [](D*, HRESULT hr, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void** out) {
      if (auto* q = made<ID3D12CommandQueue>(hr, out)) hook_queue(q);
    });
    ON(CreateCommandList, [](D*, HRESULT hr, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator* a, ID3D12PipelineState* p, REFIID, void** out) {
      if (auto* l = made<ID3D12GraphicsCommandList>(hr, out)) hook_list(l), created_list(l, a, p, true);
    });
    ON(CreateCommittedResource, [](D*, HRESULT hr, const D3D12_HEAP_PROPERTIES* memory, D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC* d,
                                   D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, REFIID, void** out) {
      if (auto* r = made<ID3D12Resource>(hr, out))
        add_resource(r, *memory, committed, state == D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, [&](ComPtr<ID3D12Resource>* right) {
          return real<&D::CreateCommittedResource>(g_device.Get(), memory, flags, d, state, clear, IID_PPV_ARGS(right->GetAddressOf()));
        });
    });
    ON(CreateHeap, [](D*, HRESULT hr, const D3D12_HEAP_DESC* d, REFIID, void** out) {
      if (auto* h = made<ID3D12Heap>(hr, out)) {
        auto* m = new Memory;
        m->desc = *d;
        g_memory.set(h, m);
        watch(h, [](void* p) { static_cast<Memory*>(p)->right.Reset(); }, m);
      }
    });
    // Placed like the game's: what shares memory there shares it here, and the copies need no more room than the originals.
    ON(CreatePlacedResource, [](D*, HRESULT hr, ID3D12Heap* heap, UINT64 at, const D3D12_RESOURCE_DESC* d, D3D12_RESOURCE_STATES state,
                                const D3D12_CLEAR_VALUE* clear, REFIID, void** out) {
      auto* r = made<ID3D12Resource>(hr, out);
      auto* m = g_memory.find(heap);
      if (!r) return;
      add_resource(r, m ? m->desc.Properties : default_memory(), placed, state == D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
                   [&](ComPtr<ID3D12Resource>* right) -> HRESULT {
                     if (!m) return E_FAIL;
                     std::lock_guard guard(m->lock);
                     if (!m->right)
                       if (const auto bad = real<&D::CreateHeap>(g_device.Get(), &m->desc, IID_PPV_ARGS(&m->right)); FAILED(bad)) return bad;
                     return real<&D::CreatePlacedResource>(g_device.Get(), m->right.Get(), at, d, state, clear, IID_PPV_ARGS(right->GetAddressOf()));
                   });
    });
    // An ordinary buffer of the full size: no tile mappings to repeat.
    ON(CreateReservedResource, [](D*, HRESULT hr, const D3D12_RESOURCE_DESC* d, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, REFIID,
                                  void** out) {
      if (auto* r = made<ID3D12Resource>(hr, out))
        add_resource(r, default_memory(), reserved, false, [&](ComPtr<ID3D12Resource>* right) -> HRESULT {
          if (d->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            EYES_NOTE("a reserved texture that the GPU writes: not built");
            return E_NOTIMPL;
          }
          const auto where = default_memory();
          return real<&D::CreateCommittedResource>(g_device.Get(), &where, D3D12_HEAP_FLAG_NONE, d, state, clear, IID_PPV_ARGS(right->GetAddressOf()));
        });
    });
    ON(CreateDescriptorHeap, [](D*, HRESULT hr, const D3D12_DESCRIPTOR_HEAP_DESC* d, REFIID, void** out) {
      if (auto* h = made<ID3D12DescriptorHeap>(hr, out)) add_descriptors(h, *d);
    });
    ON(CreateQueryHeap, [](D*, HRESULT hr, const D3D12_QUERY_HEAP_DESC* d, REFIID, void** out) {
      if (auto* h = made<ID3D12QueryHeap>(hr, out); h && d->Type == D3D12_QUERY_HEAP_TYPE_OCCLUSION) {
        auto* q = new Queries;
        if (!(g_set.off & queries)) real<&D::CreateQueryHeap>(g_device.Get(), d, IID_PPV_ARGS(&q->right));
        g_queries.set(h, q);
      }
    });
    ON(CreateRootSignature, [](D*, HRESULT hr, UINT, const void* bytes, SIZE_T n, REFIID, void** out) {
      if (auto* r = made<ID3D12RootSignature>(hr, out)) add_root(r, bytes, n);
    });
    ON(CreateGraphicsPipelineState, [](D*, HRESULT hr, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d, REFIID, void** out) {
      if (auto* p = made<void>(hr, out)) add_pipeline(p, {d->VS, d->PS, d->DS, d->HS, d->GS});
    });
    ON(CreateComputePipelineState, [](D*, HRESULT hr, const D3D12_COMPUTE_PIPELINE_STATE_DESC* d, REFIID, void** out) {
      if (auto* p = made<void>(hr, out)) add_pipeline(p, {d->CS});
    });
    ON(CreateCommandSignature, [](D*, HRESULT hr, const D3D12_COMMAND_SIGNATURE_DESC* d, ID3D12RootSignature*, REFIID, void** out) {
      auto* s = made<void>(hr, out);
      for (UINT i = 0; s && i < d->NumArgumentDescs; ++i)
        switch (d->pArgumentDescs[i].Type) {
          case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW: case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW:
          case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW: case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
          case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW: g_signatures.set(s, "addresses"); break;
          default: break;
        }
    });
    ON(CreateConstantBufferView, [](D* d, const D3D12_CONSTANT_BUFFER_VIEW_DESC* c, D3D12_CPU_DESCRIPTOR_HANDLE to) {
      auto right = c ? *c : D3D12_CONSTANT_BUFFER_VIEW_DESC{};
      right.BufferLocation = right_constants(right.BufferLocation);
      set_constants(to, c ? Constants{c->BufferLocation, c->SizeInBytes} : Constants{});
      if (const auto at = right_of(to); at.ptr != to.ptr) real<&D::CreateConstantBufferView>(d, c ? &right : nullptr, at);
    });
    ON(CreateShaderResourceView, [](D* d, ID3D12Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* v, D3D12_CPU_DESCRIPTOR_HANDLE to) {
      set_constants(to, {});
      const auto at = right_of(to);
      if (at.ptr == to.ptr) return;
      auto right = v ? *v : D3D12_SHADER_RESOURCE_VIEW_DESC{};
      if (v && v->ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE)
        right.RaytracingAccelerationStructure.Location = right_va(right.RaytracingAccelerationStructure.Location);
      real<&D::CreateShaderResourceView>(d, for_right(r), v ? &right : nullptr, at);
    });
    ON(CreateUnorderedAccessView, [](D* d, ID3D12Resource* r, ID3D12Resource* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* v,
                                     D3D12_CPU_DESCRIPTOR_HANDLE to) {
      set_constants(to, {});
      const auto at = right_of(to);
      if (at.ptr == to.ptr) return;
      auto* own = written_by_right(r);
      D3D12_UNORDERED_ACCESS_VIEW_DESC empty{DXGI_FORMAT_R32_FLOAT, D3D12_UAV_DIMENSION_TEXTURE2D};
      real<&D::CreateUnorderedAccessView>(d, own, own && counter ? written_by_right(counter) : nullptr, v ? v : own ? nullptr : &empty, at);
    });
    ON(CreateRenderTargetView, [](D* d, ID3D12Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* v, D3D12_CPU_DESCRIPTOR_HANDLE to) {
      if (const auto at = right_of(to); at.ptr != to.ptr) {
        const D3D12_RENDER_TARGET_VIEW_DESC empty{DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RTV_DIMENSION_TEXTURE2D};
        auto* own = written_by_right(r);
        real<&D::CreateRenderTargetView>(d, own, v ? v : own ? nullptr : &empty, at);
      }
    });
    ON(CreateDepthStencilView, [](D* d, ID3D12Resource* r, const D3D12_DEPTH_STENCIL_VIEW_DESC* v, D3D12_CPU_DESCRIPTOR_HANDLE to) {
      if (const auto at = right_of(to); at.ptr != to.ptr) {
        const D3D12_DEPTH_STENCIL_VIEW_DESC empty{DXGI_FORMAT_D32_FLOAT, D3D12_DSV_DIMENSION_TEXTURE2D};
        auto* own = written_by_right(r);
        real<&D::CreateDepthStencilView>(d, own, v ? v : own ? nullptr : &empty, at);
      }
    });
    ON(CopyDescriptorsSimple, [](D* d, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE to, D3D12_CPU_DESCRIPTOR_HANDLE from, D3D12_DESCRIPTOR_HEAP_TYPE type) {
      if (const auto at = right_of(to); at.ptr != to.ptr) real<&D::CopyDescriptorsSimple>(d, n, at, right_of(from), type);
      if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) copy_constants(to, from, n);
    });
    ON(CopyDescriptors, [](D* d, UINT nt, const D3D12_CPU_DESCRIPTOR_HANDLE* to, const UINT* tn, UINT nf, const D3D12_CPU_DESCRIPTOR_HANDLE* from,
                           const UINT* fn, D3D12_DESCRIPTOR_HEAP_TYPE type) {
      if (type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) return;
      thread_local std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> a, b;
      a.assign(to, to + nt), b.assign(from, from + nf);
      for (auto& h : a) h = right_of(h);
      for (auto& h : b) h = right_of(h);
      real<&D::CopyDescriptors>(d, nt, a.data(), tn, nf, b.data(), fn, type);
      if (type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) return;
      const UINT step = g_device->GetDescriptorHandleIncrementSize(type);
      for (UINT i = 0, k = 0, x = 0, y = 0; i < nt && k < nf;) {  // the ranges need not match
        const UINT p = tn ? tn[i] : 1, q = fn ? fn[k] : 1, n = std::min(p - x, q - y);
        copy_constants({to[i].ptr + x * step}, {from[k].ptr + y * step}, n);
        if ((x += n) == p) ++i, x = 0;
        if ((y += n) == q) ++k, y = 0;
      }
    });
#undef ON
    ComPtr<ID3D12Device2> d2;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&d2))))
      EYES_AFTER(d2.Get(), ID3D12Device2, CreatePipelineState, [](ID3D12Device2*, HRESULT hr, const D3D12_PIPELINE_STATE_STREAM_DESC* d, REFIID, void** out) {
        if (auto* p = made<void>(hr, out)) add_pipeline(p, shaders_in(*d));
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

#include "ports/anvil12_state.h"

#include "ports/anvil12_shapes.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <unordered_set>
#include <utility>

#include "core/kept.h"
#include "core/log.h"
#include "ports/anvil12_out.h"
#include "ports/anvil12_streamline.h"
#ifdef ANVIL12_VIEW
#include "ports/anvil12_steps.h"
#include "ports/anvil12_times.h"
#endif

namespace anvil12 {
thread_local unsigned t_inside{};
std::atomic<unsigned> g_epoch{};
std::atomic<bool> g_capturing{};
const Follower* g_follower{};
namespace {
constexpr GUID key(BYTE n) { return {0x5b0f7a11, 0x3f52, 0x4c1e, {0x9a, 0x27, 0x61, 0xd4, 0x0e, 0x88, 0x12, n}}; }
constexpr GUID record_key = key(1), life_key = key(2), id_key = key(3), list_key = key(4);

template <class T>
T* record_of(ID3D12Object* object) {
  T* result{};
  UINT bytes = sizeof(result);
  if (!object || FAILED(object->GetPrivateData(record_key, &bytes, &result)) || bytes != sizeof(result)) return nullptr;
  return result;
}
template <class T>
void attach_record(ID3D12Object* object, T* record) {
  object->SetPrivateData(record_key, sizeof(record), &record);
}

auto& g_device = aco::kept<ComPtr<ID3D12Device>>();  // held: record->object may be gone at any time
std::shared_mutex g_buffers_lock;
std::multimap<UINT64, Resource*> g_buffers;
UINT64 g_largest_buffer{};
// Looked up at every descriptor the game writes or copies, on all its threads: a reader takes no lock (MinGW's shared one costs
// microseconds when threads meet there). A change publishes a new index and leaves the old one to its readers; heaps are few.
struct HeapIndex {
  struct Entry {
    UINT64 start;
    DescriptorHeap* heap;
  };
  std::atomic<const std::vector<Entry>*> entries{};
  void put(UINT64 start, DescriptorHeap* heap, bool add) {  // g_heaps_lock
    const auto* old = entries.load(std::memory_order_relaxed);
    auto* next = old ? new std::vector<Entry>(*old) : new std::vector<Entry>;
    std::erase_if(*next, [&](const Entry& e) { return e.start == start && (add || e.heap == heap); });
    if (add) next->insert(std::upper_bound(next->begin(), next->end(), start, before), {start, heap});
    entries.store(next, std::memory_order_release);
  }
  DescriptorHeap* find(UINT64 handle, UINT& index) const {
    const auto* all = entries.load(std::memory_order_acquire);
    if (!all) return nullptr;
    // vkd3d-proton's CPU handles are no plain addresses: a heap's can span more than its memory, and another heap can lie in that tail. The place
    // within a step tells them apart (its handles begin at the object's address + log2 of their number). So the nearest start need not be the right one.
    for (auto i = std::upper_bound(all->begin(), all->end(), handle, before); i != all->begin();) {
      const auto& e = *--i;
      if (!e.heap->views || !e.heap->stride) continue;
      const UINT64 n = (handle - e.start) / e.heap->stride;
      if (n >= e.heap->desc.NumDescriptors || n * e.heap->stride != handle - e.start) continue;
      index = UINT(n);
      return e.heap;
    }
    return nullptr;
  }
  static bool before(UINT64 handle, const Entry& e) { return handle < e.start; }
};
std::mutex g_heaps_lock;
HeapIndex g_cpu, g_gpu;

// Clears `live` and drops the lookups when the game releases the object.
struct Life final : IUnknown {
  std::atomic<ULONG> refs{1};
  std::atomic<bool>* live{};
  Resource* buffer{};
  DescriptorHeap* heap{};
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (id != __uuidof(IUnknown)) return E_NOINTERFACE;
    *out = static_cast<IUnknown*>(this);
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    const auto n = --refs;
    if (n) return n;
    if (live) *live = false;
    if (buffer) {
      std::unique_lock guard(g_buffers_lock);
      auto [i, end] = g_buffers.equal_range(buffer->va);
      for (; i != end; ++i)
        if (i->second == buffer) {
          g_buffers.erase(i);
          break;
        }
    }
    if (heap) {
      std::lock_guard guard(g_heaps_lock);
      g_cpu.put(heap->cpu, heap, false);
      if (heap->gpu) g_gpu.put(heap->gpu, heap, false);
      free(heap->views);
      heap->views = nullptr;
    }
    delete this;
    return 0;
  }
};
void follow(ID3D12Object* object, std::atomic<bool>& live, Resource* buffer = nullptr, DescriptorHeap* heap = nullptr) {
  auto* life = new Life;
  life->live = &live;
  life->buffer = buffer;
  life->heap = heap;
  if (FAILED(object->SetPrivateDataInterface(life_key, life))) life->live = nullptr;
  life->Release();
}

// Records are kept for the whole run, numbered from 1.
template <class T>
struct Table {
  std::mutex lock;
  std::deque<T> items;
  template <class Fill>
  T* add(Fill fill) {  // filled in under the lock: a capture lists the table at any time
    std::lock_guard guard(lock);
    auto& item = items.emplace_back();
    item.id = UINT(items.size());
    fill(item);
    return &item;
  }
};
Table<Heap> g_heap_records;
Table<Resource> g_resources;
Table<DescriptorHeap> g_descriptor_heaps;
Table<Root> g_roots;
Table<Pipeline> g_pipelines;
Table<Signature> g_signatures;
std::atomic<UINT> g_ids{};

std::string formatted(const char* fmt, va_list ap) {
  char buffer[1024];
  va_list copy;
  va_copy(copy, ap);
  const int n = vsnprintf(buffer, sizeof(buffer), fmt, copy);
  va_end(copy);
  if (n < 0) return {};
  if (size_t(n) < sizeof(buffer)) return std::string(buffer, n);
  std::string text(n + 1, '\0');
  vsnprintf(text.data(), text.size(), fmt, ap);
  text.resize(n);
  return text;
}
Resource* buffer_at(UINT64 va, UINT64& offset) {
  // Placed buffers can overlap; take the nearest start that still covers the address.
  auto i = g_buffers.upper_bound(va);
  for (unsigned steps = 0; i != g_buffers.begin() && steps < 4096; ++steps) {
    --i;
    offset = va - i->first;
    if (offset >= g_largest_buffer) break;
    if (offset < i->second->desc.Width) return i->second;
  }
  return nullptr;
}
}  // namespace

std::string format(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  auto text = formatted(fmt, ap);
  va_end(ap);
  return text;
}

// ---------------------------------------------------------------- objects
Resource* buffer_of(UINT64 va, UINT64& offset) {
  std::shared_lock guard(g_buffers_lock);
  return buffer_at(va, offset);
}
Heap* heap_of(ID3D12Heap* heap) { return record_of<Heap>(heap); }
void add_heap(void* object) {
  ComPtr<ID3D12Heap> heap;
  if (!object || FAILED(static_cast<IUnknown*>(object)->QueryInterface(IID_PPV_ARGS(&heap))) || heap_of(heap.Get()))
    return;
  auto* record = g_heap_records.add([&](Heap& h) { h.desc = heap->GetDesc(); });
  attach_record(heap.Get(), record);
  follow(heap.Get(), record->live);
}
namespace {
Resource* add(ID3D12Resource* resource, char how, ID3D12Heap* memory, UINT64 offset) {
  if (memory) add_heap(memory);
  auto* record = g_resources.add([&](Resource& r) {
    r.how = how;
    r.desc = resource->GetDesc();
    r.object = resource;
    r.offset = offset;
    D3D12_HEAP_PROPERTIES properties{};
    D3D12_HEAP_FLAGS flags{};
    if (how != 'r' && SUCCEEDED(resource->GetHeapProperties(&properties, &flags))) {
      r.heap = properties.Type;
      r.cpu = properties.Type == D3D12_HEAP_TYPE_UPLOAD || properties.Type == D3D12_HEAP_TYPE_READBACK ||
              properties.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE ||
              properties.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK ||
              UINT(properties.Type) == 5;  // GPU_UPLOAD
    }
    r.memory = heap_of(memory);
    if (r.memory && r.writable()) r.memory->writable = true;
    if (r.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) r.va = resource->GetGPUVirtualAddress();
  });
  const bool buffer = record->va != 0;
  attach_record(resource, record);
  if (buffer) {
    std::unique_lock guard(g_buffers_lock);
    g_buffers.emplace(record->va, record);
    g_largest_buffer = std::max(g_largest_buffer, record->desc.Width);
  }
  follow(resource, record->live, buffer ? record : nullptr);
  return record;
}
}  // namespace
Resource* resource_of(ID3D12Resource* resource) {
  if (!resource) return nullptr;
  if (auto* record = record_of<Resource>(resource)) return record;
  return add(resource, 's', nullptr, 0);
}
void add_resource(void* object, char how, ID3D12Heap* memory, UINT64 offset) {
  ComPtr<ID3D12Resource> resource;
  if (!object || FAILED(static_cast<IUnknown*>(object)->QueryInterface(IID_PPV_ARGS(&resource)))) return;
  if (!record_of<Resource>(resource.Get())) add(resource.Get(), how, memory, offset);
}
void add_descriptor_heap(ID3D12Device* device, void* object) {
  ComPtr<ID3D12DescriptorHeap> heap;
  if (!object || FAILED(static_cast<IUnknown*>(object)->QueryInterface(IID_PPV_ARGS(&heap))) ||
      descriptor_heap_of(heap.Get()))
    return;
  auto* record = g_descriptor_heaps.add([&](DescriptorHeap& h) {
    h.desc = heap->GetDesc();
    h.stride = device->GetDescriptorHandleIncrementSize(h.desc.Type);
    h.cpu = heap->GetCPUDescriptorHandleForHeapStart().ptr;
    if (h.desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
      h.gpu = heap->GetGPUDescriptorHandleForHeapStart().ptr;
  });
  attach_record(heap.Get(), record);
  if (record->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
    record->views = static_cast<View*>(calloc(record->desc.NumDescriptors, sizeof(View)));
    std::lock_guard guard(g_heaps_lock);
    g_cpu.put(record->cpu, record, true);
    if (record->gpu) g_gpu.put(record->gpu, record, true);
  }
  follow(heap.Get(), record->live, nullptr, record);
}
DescriptorHeap* descriptor_heap_of(ID3D12DescriptorHeap* heap) { return record_of<DescriptorHeap>(heap); }
View* view_at(D3D12_CPU_DESCRIPTOR_HANDLE handle) {
  UINT index{};
  auto* heap = g_cpu.find(handle.ptr, index);
  return heap ? heap->views + index : nullptr;
}
DescriptorHeap* heap_at(D3D12_GPU_DESCRIPTOR_HANDLE handle, UINT& index) {
  return g_gpu.find(handle.ptr, index);
}
void write_view(D3D12_CPU_DESCRIPTOR_HANDLE handle, const View& view) {
  UINT index{};
  if (auto* heap = g_cpu.find(handle.ptr, index)) heap->views[index] = view;
}
void copy_views(D3D12_CPU_DESCRIPTOR_HANDLE to, D3D12_CPU_DESCRIPTOR_HANDLE from, UINT count) {
  UINT a{}, b{};
  auto* target = g_cpu.find(to.ptr, a);
  auto* source = g_cpu.find(from.ptr, b);
  if (!target || !source) return;
  count = std::min({count, target->desc.NumDescriptors - a, source->desc.NumDescriptors - b});
  memmove(target->views + a, source->views + b, count * sizeof(View));
}

namespace {
template <class Desc>
void read_root(Root& root, const Desc& desc) {
  root.text = format("flags=0x%x samplers=%u", UINT(desc.Flags), desc.NumStaticSamplers);
  root.params.resize(desc.NumParameters);
  for (UINT i = 0; i < desc.NumParameters; ++i) {
    const auto& p = desc.pParameters[i];
    auto& out = root.params[i];
    out.type = p.ParameterType;
    root.text += format(" p%u:v%u:", i, UINT(p.ShaderVisibility));
    if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
      UINT next = 0;
      for (UINT j = 0; j < p.DescriptorTable.NumDescriptorRanges; ++j) {
        const auto& r = p.DescriptorTable.pDescriptorRanges[j];
        const UINT offset = r.OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND
                                ? next
                                : r.OffsetInDescriptorsFromTableStart;
        out.ranges.push_back({r.RangeType, r.BaseShaderRegister, r.RegisterSpace, r.NumDescriptors, offset});
        next = r.NumDescriptors == UINT_MAX ? UINT_MAX : offset + r.NumDescriptors;
        root.text += format("%s%c%u/%u", j ? "," : "", "tubs"[r.RangeType], r.BaseShaderRegister, r.RegisterSpace);
        root.text += r.NumDescriptors == UINT_MAX ? std::string("+all") : format("+%u", r.NumDescriptors);
        root.text += format("@%u", offset);
      }
    } else if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
      out.base = p.Constants.ShaderRegister, out.space = p.Constants.RegisterSpace;
      out.count = p.Constants.Num32BitValues;
      root.text += format("const:b%u/%u+%u", out.base, out.space, out.count);
    } else {
      out.base = p.Descriptor.ShaderRegister, out.space = p.Descriptor.RegisterSpace;
      root.text += format("root:%c%u/%u",
                          p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV   ? 'b'
                          : p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_SRV ? 't'
                                                                             : 'u',
                          out.base, out.space);
    }
  }
}
}  // namespace
void add_root(void* object, const void* bytes, SIZE_T size) {
  ComPtr<ID3D12RootSignature> root;
  if (!object || FAILED(static_cast<IUnknown*>(object)->QueryInterface(IID_PPV_ARGS(&root))) || root_of(root.Get()))
    return;
  static auto decode = [] {
    wchar_t dir[MAX_PATH];
    const UINT n = GetSystemDirectoryW(dir, MAX_PATH);
    HMODULE dll = n && n < MAX_PATH ? LoadLibraryW((std::wstring(dir) + L"\\d3d12.dll").c_str()) : nullptr;
    return dll ? reinterpret_cast<decltype(&D3D12CreateVersionedRootSignatureDeserializer)>(
                     GetProcAddress(dll, "D3D12CreateVersionedRootSignatureDeserializer"))
               : nullptr;
  }();
  auto* record = g_roots.add([&](Root& r) {
    ComPtr<ID3D12VersionedRootSignatureDeserializer> reader;
    if (!decode || FAILED(decode(bytes, size, IID_PPV_ARGS(&reader)))) {
      r.text = "not decoded";
      return;
    }
    const auto* desc = reader->GetUnconvertedRootSignatureDesc();
    if (desc->Version == D3D_ROOT_SIGNATURE_VERSION_1_0)
      read_root(r, desc->Desc_1_0);
    else
      read_root(r, desc->Desc_1_1);  // 1.2 only adds to the static samplers
    r.text = format("version=%u ", UINT(desc->Version)) + r.text;
  });
  attach_record(root.Get(), record);
}
Root* root_of(ID3D12RootSignature* root) { return record_of<Root>(root); }
void add_pipeline(void* object, std::string text) {
  ComPtr<ID3D12PipelineState> pipeline;
  if (!object || FAILED(static_cast<IUnknown*>(object)->QueryInterface(IID_PPV_ARGS(&pipeline))) ||
      pipeline_of(pipeline.Get()))
    return;
  auto* record = g_pipelines.add([&](Pipeline& p) { p.text = std::move(text); });
  attach_record(pipeline.Get(), record);
}
Pipeline* pipeline_of(ID3D12PipelineState* pipeline) { return record_of<Pipeline>(pipeline); }
void add_signature(void* object, const D3D12_COMMAND_SIGNATURE_DESC& desc, ID3D12RootSignature* root) {
  ComPtr<ID3D12CommandSignature> signature;
  if (!object || FAILED(static_cast<IUnknown*>(object)->QueryInterface(IID_PPV_ARGS(&signature))) ||
      signature_of(signature.Get()))
    return;
  static const char* const names[] = {"draw", "draw-indexed", "dispatch", "vertex-buffer", "index-buffer", "constant",
                                      "cbv",  "srv",          "uav",      "dispatch-rays", "dispatch-mesh"};
  auto* r = root_of(root);
  auto* record = g_signatures.add([&](Signature& s) {
    s.text = format("stride=%u root=S%u", desc.ByteStride, r ? r->id : 0);
    for (UINT i = 0; i < desc.NumArgumentDescs; ++i) {
      const UINT type = desc.pArgumentDescs[i].Type;
      s.text += " " + (type < std::size(names) ? std::string(names[type]) : format("type%u", type));
      if (type == 3 || type == 4 || (type >= 6 && type <= 9)) s.addresses = true;
    }
    if (s.addresses) s.text += " ADDRESSES";
  });
  attach_record(signature.Get(), record);
}
Signature* signature_of(ID3D12CommandSignature* signature) { return record_of<Signature>(signature); }
UINT id_of(ID3D12Object* object) {
  UINT id{}, bytes = sizeof(id);
  if (!object) return 0;
  if (SUCCEEDED(object->GetPrivateData(id_key, &bytes, &id)) && id) return id;
  id = ++g_ids;
  object->SetPrivateData(id_key, sizeof(id), &id);
  return id;
}

std::string name(const Resource* resource) { return resource ? format("R%u", resource->id) : "R-"; }
std::string name(ID3D12Resource* resource) { return name(resource_of(resource)); }
std::string name(const View& v) {
  if (!v.kind) return "-";
  if (v.kind == 'b') return "b:" + address(v.va) + format("/%u", v.size);
  if (!v.res && v.va) return format("%c:accel:", v.kind) + address(v.va);
  auto text = format("%c:", v.kind) + name(v.res);
  if (v.format) text += format(":f%u", v.format);
  if (v.mip) text += format(":m%u", v.mip);
  return text;
}
std::string address(UINT64 va) {
  if (!va) return "0";
  std::shared_lock guard(g_buffers_lock);
  UINT64 offset{};
  auto* r = buffer_at(va, offset);
  return r ? format("R%u+0x%llx", r->id, (unsigned long long)offset) : format("0x%llx", (unsigned long long)va);
}
std::string digest(const D3D12_SHADER_BYTECODE& code) {
  // Only the container's own 16-byte digest: enough to look the shader up in the game's shader bank.
  if (!code.pShaderBytecode || code.BytecodeLength < 32 || memcmp(code.pShaderBytecode, "DXBC", 4)) return "none";
  const auto* bytes = static_cast<const unsigned char*>(code.pShaderBytecode) + 4;
  std::string text;
  for (int i = 0; i < 16; ++i) text += format("%02x", bytes[i]);
  return text;
}

// ---------------------------------------------------------------- methods
namespace {
std::mutex g_methods_lock;
std::vector<Method*> g_methods;
}  // namespace
void add_method(Method& method, const char* text, char on) {
  std::lock_guard guard(g_methods_lock);
  if (method.name) return;
  method.on = on;
  method.index = unsigned(g_methods.size());
  method.name = text;
  g_methods.push_back(&method);
}
void first_use(Method& method) { out::line("first use %c %s", method.on, method.name); }

// ---------------------------------------------------------------- recording
HRESULT Recording::QueryInterface(REFIID id, void** out) {
  if (!out) return E_POINTER;
  *out = nullptr;
  if (id != __uuidof(IUnknown)) return E_NOINTERFACE;
  *out = static_cast<IUnknown*>(this);
  AddRef();
  return S_OK;
}
ULONG Recording::Release() {
  const auto n = --refs;
  if (!n) delete this;
  return n;
}
void Recording::line(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  text += "  ";
  text += formatted(fmt, ap);
  text += '\n';
  va_end(ap);
}
void start(ID3D12CommandList* list) {
  const auto epoch = g_epoch.load();
  if (!epoch || !list) return;
  auto* r = new Recording;
  r->epoch = epoch;
  r->list = id_of(list);
  list->SetPrivateDataInterface(list_key, r);
  r->Release();
}
Recording* recorded(ID3D12Object* list) {
  Recording* r{};
  UINT bytes = sizeof(r);
  if (!list || FAILED(list->GetPrivateData(list_key, &bytes, &r)) || !r) return nullptr;
  r->Release();  // the list keeps it
  return r->epoch == g_epoch.load(std::memory_order_relaxed) ? r : nullptr;
}

namespace {
constexpr size_t max_pending = 20000, max_capture = size_t(512) << 20;
constexpr unsigned warm_frames = 3;
std::mutex g_out_lock;
std::vector<std::string> g_pending;
size_t g_dropped{};
std::string g_frame;  // the captured frame, in submission order
std::vector<unsigned> g_calls;
struct Block {
  Constants at;
  std::vector<float> values;  // kept only until the capture is written: see anvil12_shapes.h for what is logged
};
std::vector<Block> g_constants;
size_t g_constants_bytes{}, g_constants_skipped{};
std::unordered_set<UINT64> g_constants_seen;
bool g_output{};
std::mutex g_present_lock;
unsigned long long g_present{};
unsigned g_warming{}, g_captures{}, g_unrecorded{}, g_presents_left{};
const char* list_type(D3D12_COMMAND_LIST_TYPE type) {
  switch (type) {
    case D3D12_COMMAND_LIST_TYPE_DIRECT: return "direct";
    case D3D12_COMMAND_LIST_TYPE_BUNDLE: return "bundle";
    case D3D12_COMMAND_LIST_TYPE_COMPUTE: return "compute";
    case D3D12_COMMAND_LIST_TYPE_COPY: return "copy";
    default: return "other";
  }
}

// The block behind a bound constant buffer, if the CPU can read it. Root CBVs carry no size: 4 KB, cut
// at the end of the buffer.
std::vector<float> read_block(const Constants& c) {
  std::vector<float> values;
  {
    std::shared_lock guard(g_buffers_lock);
    UINT64 offset{};
    auto* r = buffer_at(c.va, offset);
    if (!r || !r->cpu || !r->live) return {};
    const auto bytes = std::min<UINT64>(std::min<UINT64>(c.size ? c.size : 4096, 65536), r->desc.Width - offset);
    if (bytes < 64) return {};
    D3D12_RANGE read{SIZE_T(offset), SIZE_T(offset + bytes)}, none{};
    void* data{};
    if (FAILED(r->object->Map(0, &read, &data)) || !data) return {};
    values.resize(size_t(bytes / 4));
    memcpy(values.data(), static_cast<char*>(data) + offset, values.size() * 4);
    r->object->Unmap(0, &none);
  }
  return values;
}

std::string tables() {
  std::string text;
  UINT64 committed{}, placed{}, textures{};
  UINT n_committed{}, n_placed{}, n_reserved{};
  {
    std::lock_guard guard(g_resources.lock);
    for (auto& r : g_resources.items) {
      if (!r.live) continue;
      const auto& d = r.desc;
      UINT64 bytes = d.Width;
      if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        // The size the runtime would allocate for a second copy.
        bytes = r.writable() && g_device ? g_device->GetResourceAllocationInfo(0, 1, &d).SizeInBytes : 0;
      }
      if (r.writable()) {
        if (r.how == 'r')
          ++n_reserved;
        else if (r.how == 'p')
          ++n_placed, placed += bytes;
        else
          ++n_committed, committed += bytes;
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) textures += bytes;
      }
      text += format("RES R%u %c heap%u%s dim%u %llux%ux%u mips%u f%u samples%u flags0x%x", r.id, r.how, UINT(r.heap),
                     r.cpu ? "c" : "", UINT(d.Dimension), (unsigned long long)d.Width, d.Height,
                     UINT(d.DepthOrArraySize), UINT(d.MipLevels), UINT(d.Format), d.SampleDesc.Count, UINT(d.Flags));
      if (r.memory) text += format(" in M%u+0x%llx", r.memory->id, (unsigned long long)r.offset);
      if (bytes && r.writable()) text += format(" bytes%llu", (unsigned long long)bytes);
      text += '\n';
    }
  }
  UINT64 heaps{};
  {
    std::lock_guard guard(g_heap_records.lock);
    for (auto& h : g_heap_records.items) {
      if (!h.live) continue;
      if (h.writable) heaps += h.desc.SizeInBytes;
      text += format("MEM M%u type%u %llu flags0x%x%s\n", h.id, UINT(h.desc.Properties.Type),
                     (unsigned long long)h.desc.SizeInBytes, UINT(h.desc.Flags), h.writable ? " writable" : "");
    }
  }
  text += format(
      "WRITABLE committed %u %llu placed %u %llu reserved %u textures %llu heaps-with-writable %llu\n", n_committed,
      (unsigned long long)committed, n_placed, (unsigned long long)placed, n_reserved, (unsigned long long)textures,
      (unsigned long long)heaps);
  {
    std::lock_guard guard(g_descriptor_heaps.lock);
    for (auto& h : g_descriptor_heaps.items)
      if (h.live)
        text += format("DESC H%u type%u n%u flags0x%x\n", h.id, UINT(h.desc.Type), h.desc.NumDescriptors,
                       UINT(h.desc.Flags));
  }
  {
    std::lock_guard guard(g_roots.lock);
    for (auto& r : g_roots.items) text += format("ROOT S%u ", r.id) + r.text + '\n';
  }
  {
    std::lock_guard guard(g_signatures.lock);
    for (auto& s : g_signatures.items) text += format("CSIG C%u ", s.id) + s.text + '\n';
  }
  {
    std::lock_guard guard(g_pipelines.lock);
    for (auto& p : g_pipelines.items) text += format("PSO P%u ", p.id) + p.text + '\n';
  }
  return text;
}

void write_capture() {
  Inside inside;
  std::string body;
  std::vector<unsigned> calls;
  std::vector<Block> constants;
  size_t skipped{};
  {
    std::lock_guard guard(g_out_lock);
    body.swap(g_frame);
    calls.swap(g_calls);
    constants.swap(g_constants);
    g_constants_seen.clear();
    g_constants_bytes = 0, skipped = std::exchange(g_constants_skipped, 0);
  }
  const auto dir = aco::out_dir() + L"\\probe";
  CreateDirectoryW(dir.c_str(), nullptr);
  const auto path = dir + L"\\frame-" + std::to_wstring(++g_captures) + L".txt";
  FILE* f = _wfopen(path.c_str(), L"wb");
  if (!f) {
    ACO_LOG("probe: can't write %ls", path.c_str());
    return;
  }
  fprintf(f, "ANVIL12 1 present %llu unrecorded-lists %u constants %zu\n", g_present, g_unrecorded, constants.size());
  {
    std::lock_guard guard(g_methods_lock);
    for (auto* m : g_methods) {
      const unsigned n = m->on == 'l' ? (m->index < calls.size() ? calls[m->index] : 0) : m->frame.exchange(0);
      if (n || m->seen) fprintf(f, "COUNT %c %s %u\n", m->on, m->name, n);
    }
  }
  const auto objects = tables();
  fwrite(objects.data(), 1, objects.size(), f);
  fwrite(body.data(), 1, body.size(), f);
  std::vector<shapes::Camera> known;
  for (const auto& b : constants) shapes::collect(b.values, known);
  for (const auto& b : constants)
    if (const auto text = shapes::describe(b.values, known, [](auto... a) { return format(a...); }); !text.empty())
      fprintf(f, "CAMERA %s/%u b%u/%u%s\n", address(b.at.va).c_str(), b.at.size, b.at.base, b.at.space, text.c_str());
  if (skipped) fprintf(f, "NOTE %zu constant blocks not read\n", skipped);
  fprintf(f, "END\n");
  const bool failed = ferror(f) != 0;
  fclose(f);
  ACO_LOG("probe: frame %u %s: %zu KB of calls, %u lists not recorded", g_captures, failed ? "NOT fully written" : "written",
          body.size() / 1024, g_unrecorded);
}
void flush() {
  std::vector<std::string> lines;
  size_t dropped{};
  {
    std::lock_guard guard(g_out_lock);
    if (g_pending.empty()) return;
    lines.swap(g_pending);
    std::swap(dropped, g_dropped);
  }
  for (const auto& l : lines) ACO_LOG("%s", l.c_str());
  if (dropped) ACO_LOG("probe: %zu lines dropped", dropped);
}
}  // namespace

void begin_output() {
  std::lock_guard guard(g_out_lock);
  g_output = true;
}
void keep_device(ID3D12Device* device) {
  std::lock_guard guard(g_present_lock);
  if (!g_device) g_device = device;
  flush();
}
void event(const char* fmt, ...) {
  if (!g_capturing.load(std::memory_order_relaxed)) return;
  va_list ap;
  va_start(ap, fmt);
  auto text = formatted(fmt, ap);
  va_end(ap);
  std::lock_guard guard(g_out_lock);
  if (g_capturing && g_frame.size() < max_capture) g_frame += text + '\n';
}
void submit(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists) {
  if (!g_capturing.load(std::memory_order_relaxed)) return;
  Inside inside;
  std::vector<Constants> fresh;
  {
    std::lock_guard guard(g_out_lock);
    if (!g_capturing) return;
    const UINT q = id_of(queue);
    g_frame += format("SUBMIT q%u %s lists=%u thread=%lu\n", q, list_type(queue->GetDesc().Type), count,
                      GetCurrentThreadId());
    for (UINT i = 0; i < count; ++i) {
      auto* r = recorded(lists[i]);
      if (!r) {
        ++g_unrecorded;
        g_frame += format(" LIST l%u %s NOT RECORDED\n", id_of(lists[i]), list_type(lists[i]->GetType()));
        continue;
      }
      g_frame += format(" LIST l%u %s\n", r->list, list_type(lists[i]->GetType()));
      if (g_frame.size() < max_capture)
        g_frame += r->text;
      else
        g_frame += "  TRUNCATED\n";
      if (g_calls.size() < r->calls.size()) g_calls.resize(r->calls.size());
      for (size_t k = 0; k < r->calls.size(); ++k) g_calls[k] += r->calls[k];
      for (const auto& c : r->constants)
        if (g_constants_seen.insert(c.va).second) fresh.push_back(c);
    }
  }
  // Upload memory holds this frame's values now; later it may be reused.
  std::vector<Block> blocks;
  for (const auto& c : fresh)
    if (auto values = read_block(c); !values.empty()) blocks.push_back({c, std::move(values)});
  std::lock_guard guard(g_out_lock);
  if (!g_capturing) return;
  g_constants_skipped += fresh.size() - blocks.size();
  for (auto& b : blocks) {
    if (g_constants_bytes += b.values.size() * 4; g_constants_bytes < size_t(128) << 20)
      g_constants.push_back(std::move(b));
    else
      ++g_constants_skipped;
  }
}
// The file may hold a number: how many presents to capture. With frame generation a frame of the game's own spans several.
bool triggered(const std::wstring& path, unsigned& length) {
  if (FILE* f = _wfopen(path.c_str(), L"rb")) {
    char text[16]{};
    fread(text, 1, sizeof(text) - 1, f);
    fclose(f);
    length = unsigned(std::clamp(atoi(text), 1, 16));
  }
  return DeleteFileW(path.c_str());
}
// Presents against the frames the game told Streamline about, since the last request: with frame generation at 2x, two to one.
void rate() {
  static unsigned long long presents, frames;
  static ULONGLONG since = GetTickCount64();
  const auto now = GetTickCount64(), told = streamline::frames();
  const double seconds = double(now - since) / 1000;
  ACO_LOG("probe: %llu presents and %llu Streamline frames in %.1f s", g_present - presents, told - frames, seconds);
  presents = g_present, frames = told, since = now;
}
void presented(const std::string& what) {
  if (t_inside) return;
  std::lock_guard present(g_present_lock);
  ++g_present;
  if (g_follower) g_follower->present();
#ifdef ANVIL12_VIEW
  if (times::g_on) times::present();
  if (steps::g_on) steps::present();
#endif
  if (g_capturing) {
    event("PRESENT %s thread=%lu", what.c_str(), GetCurrentThreadId());
    if (--g_presents_left) return;
    streamline::frame_end();
    {
      std::lock_guard guard(g_out_lock);
      g_capturing = false;
    }
    g_epoch = 0;
    write_capture();
  } else if (g_warming) {
    if (--g_warming == 0) {
      {
        std::lock_guard guard(g_out_lock);
        g_unrecorded = 0;
        g_capturing = true;
      }
      event("BEGIN after %s", what.c_str());
      streamline::frame_begin(g_present);
    }
  } else {
    // On request: a file named probe-capture in the run folder, or [probe] capture_at=N presents.
    static const auto trigger = aco::out_dir() + L"\\probe-capture";
    static const unsigned long long at = option(L"capture_at", 0);
    unsigned length = 1;
    if ((at && g_present == at) || (g_present % 30 == 0 && triggered(trigger, length))) {
      static unsigned epoch;
      g_presents_left = length;
      rate();
      ACO_LOG("probe: capture requested at present %llu (%s)", g_present, what.c_str());
      g_warming = warm_frames;
      g_epoch = ++epoch;  // lists are recorded from their next Reset
    }
  }
  if (g_present == 1) ACO_LOG("probe: first present, %s", what.c_str());
  flush();
}

namespace out {
void line(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  auto text = formatted(fmt, ap);
  va_end(ap);
  std::lock_guard guard(g_out_lock);
  if (!g_output) return;
  if (g_capturing) {
    if (g_frame.size() < max_capture) g_frame += "NOTE " + text + '\n';
  } else if (g_pending.size() < max_pending) {
    g_pending.push_back(std::move(text));
  } else {
    ++g_dropped;
  }
}
void on_list(ID3D12CommandList* list, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  auto text = formatted(fmt, ap);
  va_end(ap);
  if (recording())
    if (auto* r = recorded(list)) {
      r->line("NOTE %s", text.c_str());
      return;
    }
  line("%s", text.c_str());
}
bool capturing() { return g_capturing.load(std::memory_order_relaxed); }
}  // namespace out
}  // namespace anvil12

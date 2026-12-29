#include "ports/bifrost_uploads.h"
// Follow the game's CPU descriptor copies and bound GPU tables to the inputs of
// each pass.
#include <wrl/client.h>

#include <array>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string_view>
#include <unordered_set>

#include "core/hook.h"
#include "ports/bifrost_present.h"
#include "ports/bifrost_resources.h"
#include "ports/bifrost_scene.h"
#include "ports/bifrost_composite.h"
#include "ports/bifrost_replay.h"
#include "ports/bifrost_eye.h"
#include "ports/bifrost_guides.h"
#include "ports/bifrost_dual.h"
#include "ports/bifrost_lists.h"
#include "ports/bifrost_markers.h"
#include "ports/bifrost_ranges.h"
#include "ports/bifrost_timing.h"
#if defined(PORT_MIRAGE)
#include "ports/fanous_lab.h"
#endif

using aco::orig;
using Microsoft::WRL::ComPtr;
namespace port {
extern const size_t dispatch, make_dsv, set_ctable, set_croot, topology, viewports, scissors;
extern const size_t create_heap, make_srv, make_uav, make_cbv, make_rtv, copy_ranges, copy_simple, set_heaps,
    set_gtable, set_groot, set_targets, draw, draw_indexed, indirect, clear_state;
}  // namespace port
namespace bifrost {
namespace {
const GUID layout_tag{0xab064932, 0x44f0, 0x4321, {0xb2, 0x88, 0x11, 0x54, 0x26, 0xd8, 0x78, 0x90}};
const GUID camera_source_tag{0x5f0f3c1a, 0x2f0b, 0x4c55, {0x9b, 0x1e, 0x6a, 0x2d, 0x77, 0x10, 0x4e, 0x31}};
const GUID heap_tag{0x2d0e7a55, 0x61c3, 0x4b0f, {0x8e, 0x31, 0x5c, 0x90, 0x7e, 0x24, 0xd1, 0x68}};
const GUID list_tag{0xb71ab932, 0x7635, 0x4a01, {0xb1, 0x88, 0x11, 0x54, 0x26, 0xd8, 0x78, 0x91}};
const GUID pass_tag{0xb4102301, 0x98f0, 0x4391, {0xb2, 0x88, 0x11, 0x54, 0x26, 0xd8, 0x78, 0x92}};
const GUID hud_tag{0xb4102301, 0x98f0, 0x4391, {0xb2, 0x88, 0x11, 0x54, 0x26, 0xd8, 0x78, 0x93}};
struct HudShaders {
  UINT64 vs{}, ps{};
};
std::atomic<bool> capture_hud{};
std::atomic<UINT64> hidden_hud{};
std::atomic<UINT64> hidden_page{};
std::atomic<bool> map_seen{}, map_active{}, bars_seen{}, bars_active{}, dot_seen{}, dot_active{};
bool trace_hud() {
  static const bool enabled = GetEnvironmentVariableW(L"QUIVER_LAB", nullptr, 0) && option(L"stereo", L"trace_hud", 0);
  return enabled;
}

struct Slot {
  UINT root{}, offset{}, count{};
};
struct Table {
  Slot cbv, srv;
};
struct Layout {
  Table pass, temporal, material, composite;
};
struct Pass {
  Table camera, resources;
  port::Entry* entry{};
  MarkerKind marker{};
  Slot material;
};
struct Heap {
  UINT64 gpu{}, cpu{}, length{};
  UINT stride{};
};
struct Bindings {
  Pass pass;
  Heap heap;
  ID3D12DescriptorHeap* sampler{};
  UINT64 roots[16]{};
  ID3D12RootSignature* signature{};
  Slot graphics_camera, compute_camera;
  UINT64 graphics_eye_address{}, compute_view{};
  UINT compute_view_bytes{};
  UINT graphics_eye{UINT_MAX}, compute_eye{UINT_MAX};
  DrawState draw;
};
struct View {
  // Identity only. The metadata survives descriptor copies without owning a
  // game resource.
  UINT64 id{}, width{};
  UINT height{};
  DXGI_FORMAT format{};
  char kind{};
  UINT first{};  // a buffer's view: where it begins, in bytes (srv() only)
};
// What each descriptor shows, one array per heap. The game may not read or copy a descriptor while another thread
// writes it, so the arrays need no lock either.
struct Views {
  View* first;
  UINT stride;
  bool operator==(const Views&) const = default;
};
Ranges<Views> heaps;
struct HeapViews final : IUnknown {
  std::atomic<ULONG> refs{1};
  const UINT64 start;
  const UINT stride;
  View* const first;
  HeapViews(UINT64 at, UINT count, UINT step)
      : start(at), stride(step), first(static_cast<View*>(VirtualAlloc(nullptr, SIZE_T(count) * sizeof(View), MEM_COMMIT | MEM_RESERVE,
                                                         PAGE_READWRITE))) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != __uuidof(IUnknown)) return E_NOINTERFACE;
    *out = static_cast<IUnknown*>(this);
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    const auto n = --refs;
    if (!n) {
      heaps.remove(start, {first, stride});
      if (first) VirtualFree(first, 0, MEM_RELEASE);
      delete this;
    }
    return n;
  }
};
View* slot_at(UINT64 cpu, UINT64* left = nullptr) {
  const auto* heap = cpu ? heaps.find(cpu) : nullptr;
  if (!heap) return nullptr;
  const auto index = (cpu - heap->start) / heap->value.stride;
  if (left) *left = heap->bytes / heap->value.stride - index;
  return heap->value.first + index;
}
const View* view_at(UINT64 cpu) {
  const auto* view = slot_at(cpu);
  return view && view->kind ? view : nullptr;
}
timing::Mutex lock{timing::Lock::descriptors};
std::unordered_set<port::Entry*> sampled;

template <class Obj, class T>
T get(Obj* o, REFGUID key) {
  T result{};
  UINT size = sizeof(T);
  timing::Scope timed(timing::Site::state);
  if (!o || FAILED(o->GetPrivateData(key, &size, &result)) || size != sizeof(T)) return {};
  return result;
}
// What is bound on a list. It belongs to the list, and only the thread that records the list uses it. Saving a
// copy as private data on every call allocates memory, and the recording threads then wait for each other.
struct ListState final : IUnknown {
  std::atomic<ULONG> refs{1};
  Bindings bindings;
#if defined(PORT_MIRAGE)
  UINT64 compute_roots[16]{};  // only followed while icons::on()
  ID3D12RootSignature* compute_signature{};
#endif
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != __uuidof(IUnknown)) return E_NOINTERFACE;
    *out = static_cast<IUnknown*>(this);
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    const auto n = --refs;
    if (!n) delete this;
    return n;
  }
};
ListState* state_of(ID3D12GraphicsCommandList* list) {
  IUnknown* held{};
  UINT size = sizeof(held);
  if (SUCCEEDED(list->GetPrivateData(list_tag, &size, &held)) && held) {
    held->Release();  // the list keeps it
    return static_cast<ListState*>(held);
  }
  auto* fresh = new ListState;
  const bool kept = SUCCEEDED(list->SetPrivateDataInterface(list_tag, fresh));
  fresh->Release();
  return kept ? fresh : nullptr;
}
Bindings& bound(ID3D12GraphicsCommandList* list) {
  timing::Scope timed(timing::Site::state);
  if (auto* state = state_of(list)) return state->bindings;
  thread_local Bindings lost;
  return lost = {};
}
template <class Desc>
Layout ranges(const Desc& desc) {
  Layout l{};
  for (UINT i = 0; i < desc.NumParameters && i < 16; ++i) {
    const auto& p = desc.pParameters[i];
    if (p.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ||
        (p.ShaderVisibility != D3D12_SHADER_VISIBILITY_ALL && p.ShaderVisibility != D3D12_SHADER_VISIBILITY_PIXEL))
      continue;
    UINT offset = 0;
    for (UINT j = 0; j < p.DescriptorTable.NumDescriptorRanges; ++j) {
      const auto& r = p.DescriptorTable.pDescriptorRanges[j];
      if (r.OffsetInDescriptorsFromTableStart != D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND)
        offset = r.OffsetInDescriptorsFromTableStart;
      Table* t = r.RegisterSpace == 1   ? &l.pass
                 : r.RegisterSpace == 2 ? &l.temporal
                 : r.RegisterSpace == 3 ? &l.material
                 : r.RegisterSpace == 4 ? &l.composite
                                        : nullptr;
      if (t && r.BaseShaderRegister == 0) {
        if (r.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV) t->srv = {i, offset, r.NumDescriptors};
        if (r.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) t->cbv = {i, offset, r.NumDescriptors};
      }
      offset += r.NumDescriptors;
    }
  }
  return l;
}
View describe(ID3D12Resource* res, DXGI_FORMAT format, char kind) {
  if (!res) return {};
  auto d = res->GetDesc();
  return {reinterpret_cast<UINT64>(res), d.Width, d.Height, format == DXGI_FORMAT_UNKNOWN ? d.Format : format, kind};
}
#if defined(PORT_MIRAGE)
// Buffers only, and only the views the interface's argument pass uses. `height` holds the bytes per element.
View describe_buffer(ID3D12Resource* res, const D3D12_SHADER_RESOURCE_VIEW_DESC& d) {
  const auto& b = d.Buffer;
  const UINT step = b.StructureByteStride                          ? b.StructureByteStride
                    : d.Format == DXGI_FORMAT_R32G32B32A32_FLOAT ||
                            d.Format == DXGI_FORMAT_R32G32B32A32_UINT ? 16
                                                                   : 4;
  auto view = describe(res, d.Format, 't');
  view.first = UINT(b.FirstElement * step);
  view.height = step;
  return view;
}
#endif
void write_descriptor(D3D12_CPU_DESCRIPTOR_HANDLE dest, const View& v) {
  if (auto* view = slot_at(dest.ptr)) *view = v;
}
void WINAPI srv(ID3D12Device* dev, ID3D12Resource* res, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                D3D12_CPU_DESCRIPTOR_HANDLE dest) {
  timing::Scope timed(timing::Site::views);
  orig<decltype(srv)>(dev, port::make_srv)(dev, res, desc, dest);
  write_descriptor(dest, describe(res, desc ? desc->Format : DXGI_FORMAT_UNKNOWN, 't'));
#if defined(PORT_MIRAGE)
  if (icons::on() && res && desc && desc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER)
    write_descriptor(dest, describe_buffer(res, *desc));
#endif
  if (dual::game_call()) {
    auto h = dual::other(dest);
    if (h.ptr != dest.ptr) {
      auto* r = dual::other(res);
      orig<decltype(srv)>(dev, port::make_srv)(dev, r, desc, h);
      write_descriptor(h, describe(r, desc ? desc->Format : DXGI_FORMAT_UNKNOWN, 't'));
    }
  }
}
// Lab: names what the GPU writes that both eyes share.
void report_shared(ID3D12Resource* res, const char* view) {
  static const bool lab = GetEnvironmentVariableW(L"QUIVER_LAB", nullptr, 0) != 0;
  if (!lab || !dual::enabled() || !res || dual::other(res) != res) return;
  static std::mutex guard;
  static std::set<ID3D12Resource*> seen;
  {
    std::lock_guard lock(guard);
    if (seen.size() >= 200 || !seen.insert(res).second) return;
  }
  auto d = res->GetDesc();
  D3D12_HEAP_PROPERTIES hp{};
  D3D12_HEAP_FLAGS flags{};
  const auto hr = res->GetHeapProperties(&hp, &flags);
  ACO_LOG("Bifrost: both eyes write one %s: %llux%ux%u format %d flags 0x%x dimension %d heap %d (0x%lx) #%p", view,
          d.Width, d.Height, d.DepthOrArraySize, int(d.Format), UINT(d.Flags), int(d.Dimension), int(hp.Type), hr, res);
}
void WINAPI rtv(ID3D12Device* dev, ID3D12Resource* res, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                D3D12_CPU_DESCRIPTOR_HANDLE dest) {
  orig<decltype(rtv)>(dev, port::make_rtv)(dev, res, desc, dest);
  if (dual::game_call()) report_shared(res, "render target");
  write_descriptor(dest, describe(res, desc ? desc->Format : DXGI_FORMAT_UNKNOWN, 'r'));
  if (dual::game_call()) {
    auto h = dual::other(dest);
    if (h.ptr != dest.ptr) {
      auto* r = dual::other(res);
      orig<decltype(rtv)>(dev, port::make_rtv)(dev, r, desc, h);
      write_descriptor(h, describe(r, desc ? desc->Format : DXGI_FORMAT_UNKNOWN, 'r'));
    }
  }
}
void WINAPI cbv(ID3D12Device* dev, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
  timing::Scope timed(timing::Site::views);
  orig<decltype(cbv)>(dev, port::make_cbv)(dev, desc, dest);
  write_descriptor(dest, desc ? View{desc->BufferLocation, desc->SizeInBytes, 1, DXGI_FORMAT_UNKNOWN, 'b'} : View{});
  if (dual::game_call()) {
    auto h = dual::other(dest);
    if (h.ptr != dest.ptr) {
      auto d = desc ? *desc : D3D12_CONSTANT_BUFFER_VIEW_DESC{};
      d.BufferLocation = dual::address(d.BufferLocation);
      orig<decltype(cbv)>(dev, port::make_cbv)(dev, desc ? &d : nullptr, h);
      write_descriptor(h, desc ? View{d.BufferLocation, d.SizeInBytes, 1, DXGI_FORMAT_UNKNOWN, 'b'} : View{});
    }
  }
}
void WINAPI uav(ID3D12Device* dev, ID3D12Resource* res, ID3D12Resource* counter,
                const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
  timing::Scope timed(timing::Site::views);
  orig<decltype(uav)>(dev, port::make_uav)(dev, res, counter, desc, dest);
  if (dual::game_call()) report_shared(res, "UAV");
  write_descriptor(dest, describe(res, desc ? desc->Format : DXGI_FORMAT_UNKNOWN, 'u'));
  if (dual::game_call()) {
    auto h = dual::other(dest);
    if (h.ptr != dest.ptr) {
      auto* r = dual::other(res);
      orig<decltype(uav)>(dev, port::make_uav)(dev, r, dual::other(counter), desc, h);
      write_descriptor(h, describe(r, desc ? desc->Format : DXGI_FORMAT_UNKNOWN, 'u'));
    }
  }
}
void WINAPI dsv(ID3D12Device* dev, ID3D12Resource* res, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                D3D12_CPU_DESCRIPTOR_HANDLE dest) {
  auto fn = orig<decltype(dsv)>(dev, port::make_dsv);
  fn(dev, res, desc, dest);
  if (dual::game_call()) report_shared(res, "depth buffer");
  if (dual::game_call()) {
    auto h = dual::other(dest);
    if (h.ptr != dest.ptr) fn(dev, dual::other(res), desc, h);
  }
}
bool tracked(D3D12_DESCRIPTOR_HEAP_TYPE t) {
  return t == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || t == D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
}
HRESULT WINAPI create_heap(ID3D12Device* dev, const D3D12_DESCRIPTOR_HEAP_DESC* desc, REFIID iid, void** out) {
  auto hr = orig<decltype(create_heap)>(dev, port::create_heap)(dev, desc, iid, out);
  ComPtr<ID3D12DescriptorHeap> heap;
  if (SUCCEEDED(hr) && desc && (tracked(desc->Type) || dual::game_call()) && out && *out &&
      SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&heap)))) {
    dual::descriptors(dev, heap.Get(), *desc);
    if (!tracked(desc->Type)) return hr;
    auto start = heap->GetCPUDescriptorHandleForHeapStart().ptr;
    auto bytes = UINT64(desc->NumDescriptors) * dev->GetDescriptorHandleIncrementSize(desc->Type);
    auto* views = new HeapViews(start, desc->NumDescriptors, dev->GetDescriptorHandleIncrementSize(desc->Type));
    if (views->first && SUCCEEDED(heap->SetPrivateDataInterface(heap_tag, views)))
      heaps.add(start, bytes, {views->first, views->stride}, views->stride);
    views->Release();
  }
  return hr;
}
void copy(ID3D12Device* dev, UINT nd, const D3D12_CPU_DESCRIPTOR_HANDLE* dst, const UINT* dl, UINT ns,
          const D3D12_CPU_DESCRIPTOR_HANDLE* src, const UINT* sl, D3D12_DESCRIPTOR_HEAP_TYPE type) {
  if (!tracked(type)) return;
  const UINT stride = dev->GetDescriptorHandleIncrementSize(type);
  UINT64 d = 0, s = 0, di = 0, si = 0;
  while (d < nd && s < ns) {
    const UINT64 dn = dl ? dl[d] : 1, sn = sl ? sl[s] : 1;
    if (di >= dn) {
      ++d, di = 0;
      continue;
    }
    if (si >= sn) {
      ++s, si = 0;
      continue;
    }
    // As many as both ranges and both heaps still hold.
    UINT64 n = std::min(dn - di, sn - si), left = n;
    auto* to = slot_at(dst[d].ptr + di * stride, &left);
    n = std::min(n, left);
    left = n;
    const auto* from = slot_at(src[s].ptr + si * stride, &left);
    n = std::min(n, left);
    if (to && from)
      memmove(to, from, n * sizeof(View));
    else if (to)
      std::fill_n(to, n, View{});
    di += n, si += n;
  }
}
void WINAPI copy_ranges(ID3D12Device* dev, UINT nd, const D3D12_CPU_DESCRIPTOR_HANDLE* dst, const UINT* dl, UINT ns,
                        const D3D12_CPU_DESCRIPTOR_HANDLE* src, const UINT* sl, D3D12_DESCRIPTOR_HEAP_TYPE type) {
  timing::Scope timed(timing::Site::copies);
  orig<decltype(copy_ranges)>(dev, port::copy_ranges)(dev, nd, dst, dl, ns, src, sl, type);
  copy(dev, nd, dst, dl, ns, src, sl, type);
  if (dual::game_call() && nd && type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> dest(nd), source(ns);
    std::transform(dst, dst + nd, dest.begin(), [](auto h) { return dual::other(h); });
    std::transform(src, src + ns, source.begin(), [](auto h) { return dual::other(h); });
    UINT mapped = 0;
    for (UINT i = 0; i < nd; ++i) mapped += dest[i].ptr != dst[i].ptr;
    if (!mapped) return;
    auto fn = orig<decltype(copy_ranges)>(dev, port::copy_ranges);
    if (mapped == nd) {
      fn(dev, nd, dest.data(), dl, ns, source.data(), sl, type);
      copy(dev, nd, dest.data(), dl, ns, source.data(), sl, type);
      return;
    }
    // A mixed batch can include private heaps from another renderer. Advance
    // through their source ranges too, while writing only our paired heaps.
    UINT s = 0, used = 0;
    const auto stride = dev->GetDescriptorHandleIncrementSize(type);
    for (UINT d = 0; d < nd; ++d) {
      UINT size = dl ? dl[d] : 1;
      for (UINT pos = 0; pos < size && s < ns;) {
        UINT available = (sl ? sl[s] : 1) - used;
        UINT count = std::min(available, size - pos);
        if (count && dest[d].ptr != dst[d].ptr) {
          D3D12_CPU_DESCRIPTOR_HANDLE to{dest[d].ptr + SIZE_T(pos) * stride};
          D3D12_CPU_DESCRIPTOR_HANDLE from{source[s].ptr + SIZE_T(used) * stride};
          fn(dev, 1, &to, &count, 1, &from, &count, type);
          copy(dev, 1, &to, &count, 1, &from, &count, type);
        }
        pos += count;
        used += count;
        if (count == available) { ++s; used = 0; }
      }
    }
  }
}
void WINAPI simple(ID3D12Device* dev, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dst, D3D12_CPU_DESCRIPTOR_HANDLE src,
                   D3D12_DESCRIPTOR_HEAP_TYPE type) {
  timing::Scope timed(timing::Site::copies);
  orig<decltype(simple)>(dev, port::copy_simple)(dev, count, dst, src, type);
  copy(dev, 1, &dst, &count, 1, &src, &count, type);
  if (dual::game_call() && type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
    auto dest = dual::other(dst), source = dual::other(src);
    if (dest.ptr != dst.ptr) {
      orig<decltype(simple)>(dev, port::copy_simple)(dev, count, dest, source, type);
      copy(dev, 1, &dest, &count, 1, &source, &count, type);
    }
  }
}
void WINAPI set_heaps(ID3D12GraphicsCommandList* list, UINT count, ID3D12DescriptorHeap* const* heaps) {
  orig<decltype(set_heaps)>(list, port::set_heaps)(list, count, heaps);
  auto& st = bound(list);
  Heap h{};
  ID3D12DescriptorHeap* sampler = nullptr;
  for (UINT i = 0; i < count; ++i) {
    auto d = heaps[i]->GetDesc();
    if (d.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) sampler = heaps[i];
    if (d.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) continue;
    ComPtr<ID3D12Device> dev;
    if (FAILED(heaps[i]->GetDevice(IID_PPV_ARGS(&dev)))) continue;
    UINT stride = dev->GetDescriptorHandleIncrementSize(d.Type);
    h = {heaps[i]->GetGPUDescriptorHandleForHeapStart().ptr, heaps[i]->GetCPUDescriptorHandleForHeapStart().ptr,
         UINT64(stride) * d.NumDescriptors, stride};
  }
  if (st.heap.gpu != h.gpu || st.sampler != sampler) std::fill(std::begin(st.roots), std::end(st.roots), 0);
  st.sampler = sampler;
  st.heap = h;
  if (auto* r = dual::list(list)) {
    std::vector<ID3D12DescriptorHeap*> second(count);
    for (UINT i = 0; i < count; ++i) second[i] = dual::other(heaps[i]);
    set_heaps(r, count, second.data());
  }
}
void note_camera(ID3D12GraphicsCommandList* list, Bindings& st, bool compute, UINT root,
                 D3D12_GPU_DESCRIPTOR_HANDLE h) {
  const auto slot = compute ? st.compute_camera : st.graphics_camera;
  if (!slot.count || root != slot.root || !st.heap.stride || h.ptr < st.heap.gpu) return;
  auto offset = h.ptr - st.heap.gpu + UINT64(slot.offset) * st.heap.stride;
  if (offset >= st.heap.length) return;
  View view{};
  if (const auto* v = view_at(st.heap.cpu + offset); v && v->kind == 'b') view = *v;
  if (compute) st.compute_view = view.id, st.compute_view_bytes = UINT(view.width);
  if (view.id && replay::tracking()) replay::camera(list, view.id, UINT(view.width));
  UINT parameter = compute ? st.compute_eye : st.graphics_eye;
  if (parameter != UINT_MAX) {
    auto va = eye::bind(list, view.id, UINT(view.width));
    if (compute)
      list->SetComputeRootConstantBufferView(parameter, va);
    else {
      st.graphics_eye_address = va;
      list->SetGraphicsRootConstantBufferView(parameter, va);
    }
  }
}
void WINAPI compute_table(ID3D12GraphicsCommandList* list, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) {
  timing::Scope timed(timing::Site::tables);
  orig<decltype(compute_table)>(list, port::set_ctable)(list, i, h);
  auto& st = bound(list);
#if defined(PORT_MIRAGE)
  if (icons::on() && i < 16)
    if (auto* state = state_of(list)) state->compute_roots[i] = h.ptr;
#endif
  note_camera(list, st, true, i, h);
  if (auto* r = dual::list(list)) compute_table(r, i, dual::other(h));
}
void WINAPI compute_root(ID3D12GraphicsCommandList* list, ID3D12RootSignature* sig) {
  orig<decltype(compute_root)>(list, port::set_croot)(list, sig);
  auto& st = bound(list);
  st.compute_eye = eye::root_index(sig);
  st.compute_camera = get<ID3D12RootSignature, Layout>(sig, layout_tag).pass.cbv;
#if defined(PORT_MIRAGE)
  if (icons::on())
    if (auto* state = state_of(list); state && state->compute_signature != sig) {
      std::fill(std::begin(state->compute_roots), std::end(state->compute_roots), 0);
      state->compute_signature = sig;
    }
#endif
  if (auto* r = dual::list(list)) compute_root(r, sig);
}
void WINAPI table(ID3D12GraphicsCommandList* list, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) {
  timing::Scope timed(timing::Site::tables);
  orig<decltype(table)>(list, port::set_gtable)(list, i, h);
  if (i >= 16) return;
  auto& st = bound(list);
  if (eye::enabled() || replay::tracking()) note_camera(list, st, false, i, h);
  st.roots[i] = h.ptr;
  if (auto* r = dual::list(list)) table(r, i, dual::other(h));
}
void WINAPI root(ID3D12GraphicsCommandList* list, ID3D12RootSignature* sig) {
  orig<decltype(root)>(list, port::set_groot)(list, sig);
  auto& st = bound(list);
  if (st.signature != sig) {
    std::fill(std::begin(st.roots), std::end(st.roots), 0);
    st.graphics_eye_address = 0;
    if (eye::enabled()) st.graphics_eye = eye::root_index(sig);
    if (eye::enabled() || replay::tracking())
      st.graphics_camera = get<ID3D12RootSignature, Layout>(sig, layout_tag).pass.cbv;
    st.signature = sig;
    st.draw.signature = sig;
  }
  if (auto* r = dual::list(list)) root(r, sig);
}
void WINAPI targets(ID3D12GraphicsCommandList* list, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* handles,
                    BOOL contiguous, const D3D12_CPU_DESCRIPTOR_HANDLE* depth) {
  orig<decltype(targets)>(list, port::set_targets)(list, n, handles, contiguous, depth);
  auto& st = bound(list);
  ComPtr<ID3D12Device> dev;
  UINT stride = 0;
  if (contiguous && n > 1 && SUCCEEDED(list->GetDevice(IID_PPV_ARGS(&dev))))
    stride = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  st.draw.num_targets = std::min(n, 8u);
  st.draw.depth = depth ? *depth : D3D12_CPU_DESCRIPTOR_HANDLE{};
  for (UINT i = 0; i < 8; ++i)
    st.draw.targets[i].ptr = i >= n ? 0 : contiguous ? handles[0].ptr + i * stride : handles[i].ptr;
  if (auto* r = dual::list(list)) {
    D3D12_CPU_DESCRIPTOR_HANDLE targets_eye[8]{};
    for (UINT i = 0; i < st.draw.num_targets; ++i) targets_eye[i] = dual::other(st.draw.targets[i]);
    auto depth_eye = dual::other(st.draw.depth);
    targets(r, st.draw.num_targets, targets_eye, FALSE, depth ? &depth_eye : nullptr);
  }
}
UINT64 address(const Bindings& st, Slot slot, UINT reg) {
  if (reg >= slot.count) return 0;
  auto offset = st.roots[slot.root] - st.heap.gpu;
  if (offset >= st.heap.length) return 0;
  offset += (UINT64(slot.offset) + reg) * st.heap.stride;
  return offset < st.heap.length ? st.heap.cpu + offset : 0;
}
void WINAPI topology(ID3D12GraphicsCommandList* list, D3D12_PRIMITIVE_TOPOLOGY t) {
  orig<decltype(topology)>(list, port::topology)(list, t);
  auto& st = bound(list);
  st.draw.topology = t;
  if (auto* r = dual::list(list)) topology(r, t);
}
void WINAPI viewports(ID3D12GraphicsCommandList* list, UINT n, const D3D12_VIEWPORT* v) {
  orig<decltype(viewports)>(list, port::viewports)(list, n, v);
  auto& st = bound(list);
  st.draw.viewport_count = std::min(n, UINT(std::size(st.draw.viewports)));
  std::copy_n(v, st.draw.viewport_count, st.draw.viewports);
  if (auto* r = dual::list(list)) viewports(r, n, v);
}
void WINAPI scissors(ID3D12GraphicsCommandList* list, UINT n, const D3D12_RECT* v) {
  orig<decltype(scissors)>(list, port::scissors)(list, n, v);
  auto& st = bound(list);
  st.draw.scissor_count = std::min(n, UINT(std::size(st.draw.scissors)));
  std::copy_n(v, st.draw.scissor_count, st.draw.scissors);
  if (auto* r = dual::list(list)) scissors(r, n, v);
}
// The permutation that resolves the scene (not its sky or dither tiles). Mirage's also sharpens.
bool scene_taa(std::string_view detail) {
  for (std::string_view prefix : {"TemporalAATilesColorBoxYCoCgClampNoUpsample", "TemporalAATilesColorBoxYCoCgClamp"})
    for (std::string_view end : {",", "WithSharpen,"})
      if (detail.starts_with(prefix) && detail.substr(prefix.size()).starts_with(end)) return true;
  return false;
}
// Mirage: DLSS, XeSS and FSR all follow this pass, which reads the scene's camera.
constexpr std::string_view upscale_inputs = "CS/upscaleutils.hlsl/CS_GeneralUpscalePreprocess";
#if defined(PORT_MIRAGE)
constexpr std::string_view interface_arguments = "FillBatchInstanceBufferClusteredIndexedNoCulling,";
#endif
bool inspect(ID3D12GraphicsCommandList* list, const std::function<void()>& draw) {
  const auto st = bound(list);  // a copy: drawing can bind something else
  replay::draw(list);
  if (capture_hud.load(std::memory_order_relaxed) || hidden_hud.load(std::memory_order_relaxed)) {
    auto sh = get<ID3D12PipelineState, HudShaders>(st.draw.pso, hud_tag);
    if (sh.ps && sh.ps == hidden_hud.load()) {
      const auto page = hidden_page.load();
      if (!page) return true;
      auto layout = get<ID3D12RootSignature, Layout>(st.draw.signature, layout_tag);
      std::lock_guard guard(lock);
      auto it = view_at(address(st, layout.material.srv, 0));
      if (it &&
          page == ((it->width << 32) | (UINT64(it->height) << 16) | UINT(it->format)))
        return true;
    }
    if (sh.ps && capture_hud.load() && st.draw.num_targets == 1) {
      auto layout = get<ID3D12RootSignature, Layout>(st.draw.signature, layout_tag);
      std::lock_guard guard(lock);
      auto rt = view_at(st.draw.targets[0].ptr);
      if (rt && rt->width >= 640 && rt->height >= 320) {
        std::ostringstream assets;
        for (auto [space, table] : {std::pair{1, layout.pass}, std::pair{2, layout.temporal},
                                    std::pair{3, layout.material}, std::pair{4, layout.composite}}) {
          for (UINT i = 0; i < std::min(table.srv.count, 16u); ++i) {
            auto t = view_at(address(st, table.srv, i));
            if (t && t->kind == 't' && t->height > 1)
              assets << " " << space << "/" << i << "=" << t->width << "x" << t->height << "/"
                     << int(t->format);
          }
        }
        ACO_LOG("Bifrost HUD: vs %016llx ps %016llx rt %llx %llux%u%s", sh.vs, sh.ps, rt->id, rt->width,
                rt->height, assets.str().c_str());
      }
    }
  }
  auto e = st.pass.entry;
  if (st.pass.marker != MarkerKind::None && st.draw.num_targets == 1 && st.draw.viewport_count &&
      st.draw.viewports[0].Width >= 640 && st.draw.viewports[0].Height >= 320) {
    auto kind = st.pass.marker;
    {
      std::lock_guard guard(lock);
      auto page = view_at(address(st, st.pass.material, 0));
      if (!page || page->kind != 't')
        kind = MarkerKind::None;
      else {
        auto& p = *page;
        kind = MarkerKind::None;
        if (st.pass.marker == MarkerKind::Reticle && p.width == 1920 && p.height == 1080 &&
            p.format == DXGI_FORMAT_BC4_UNORM)
          map_seen.store(true, std::memory_order_relaxed);
        if (p.format == DXGI_FORMAT_BC7_UNORM) {
          if (st.pass.marker == MarkerKind::Reticle && p.width == 64 && p.height == 64)
            kind = MarkerKind::Reticle;
          else if (st.pass.marker == MarkerKind::World && p.width == 160 && p.height == 80)
            kind = MarkerKind::World;
          else if (st.pass.marker == MarkerKind::World && p.width == 32 && p.height == 16) {
            bars_seen.store(true, std::memory_order_relaxed);
            kind = MarkerKind::Reticle;
          } else if (st.pass.marker == MarkerKind::World && p.width == 16 && p.height == 16 &&
                     !map_active.load(std::memory_order_relaxed)) {
            dot_seen.store(true, std::memory_order_relaxed);
            kind = MarkerKind::BowDot;
          } else if (st.pass.marker == MarkerKind::World && (p.width == 256 || p.width == 64) && p.width == p.height &&
                   map_active.load(std::memory_order_relaxed))
            kind = MarkerKind::MapCursor;
        }
      }
    }
    if (kind != MarkerKind::None &&
        draw_marker(list, st.draw.pso, st.graphics_eye, st.graphics_eye_address, kind, draw))
      return true;
  }
  if (!e) return false;
  std::unique_lock guard(lock);
  if (e->role == "PS/temporalaa.hlsl/PS_TemporalAA" && scene_taa(e->detail)) {
    auto read = [&](Slot slot) {
      auto i = view_at(address(st, slot, 0));
      return i && i->kind == 'b' ? read_constants(i->id, UINT(i->width))
                                                             : std::vector<float>{};
    };
    auto camera = read(st.pass.camera.cbv), temporal = read(st.pass.resources.cbv);
    const auto scene = view_at(address(st, st.pass.resources.srv, 0));
    if (scene && scene->kind == 't' && camera.size() >= 82 * 4 &&
        temporal.size() >= 7 * 4) {
      FrameInfo info{};
      info.width = UINT(temporal[8]);
      info.height = UINT(temporal[9]);
      if (info.width && info.width <= scene->width && info.height && info.height <= scene->height) {
        info.jitter[0] = temporal[12];
        info.jitter[1] = temporal[13];
        memcpy(info.camera.view_to_world, camera.data() + 6 * 4, sizeof(info.camera.view_to_world));
        memcpy(info.camera.clip_to_view, camera.data() + 69 * 4, sizeof(info.camera.clip_to_view));
        memcpy(info.camera.prev_view_proj, camera.data() + 38 * 4, sizeof(info.camera.prev_view_proj));
        memcpy(info.world_to_clip, camera.data() + 30 * 4, sizeof(info.world_to_clip));
        info.camera.valid = true;
        const auto out = view_at(st.draw.targets[0].ptr);
        auto* native = out && out->kind == 'r'
                           ? reinterpret_cast<ID3D12Resource*>(out->id)
                           : nullptr;
        guard.unlock();
        record_frame_size(list, info.width, info.height);
        record_scene(list, st.draw, info, native);
        guard.lock();
      }
    }
    static ULONGLONG next = 0;
    static bool done = false;
    const auto now = GetTickCount64();
    if (!done && now >= next) {
      next = now + 500;
      static const auto trigger = aco::out_dir() + L"\\capture-camera";
      if (GetFileAttributesW(trigger.c_str()) != INVALID_FILE_ATTRIBUTES) {
        if (!camera.empty() && !temporal.empty()) {
          auto file = _wfopen((aco::out_dir() + L"\\bifrost-camera.tsv").c_str(), L"w");
          if (file) {
            auto dump = [&](const char* name, const std::vector<float>& v) {
              for (size_t i = 0; i + 3 < v.size(); i += 4)
                fprintf(file, "%s\t%zu\t%.9g\t%.9g\t%.9g\t%.9g\n", name, i / 4, v[i], v[i + 1], v[i + 2], v[i + 3]);
            };
            dump("camera", camera);
            dump("temporal", temporal);
            done = fclose(file) == 0;
            ACO_LOG(
                "Bifrost: read camera %zu and temporal %zu floats from the "
                "active GPU upload ranges",
                camera.size(), temporal.size());
          }
        }
      }
    }
  }
  // The interface pass has one shader for SDR and others for HDR and its calibration page.
  if (e->role == "PS/uicompositing.hlsl/PS_ShadePixel" && e->detail.starts_with("CompositeTextureInvSrcAlpha")) {
    const bool sdr = e->detail.starts_with("CompositeTextureInvSrcAlpha,"),
               hdr10 = e->detail.starts_with("CompositeTextureInvSrcAlphaHDR,") ||
                       e->detail.starts_with("CompositeTextureInvSrcAlphaHDRGameDVR,");
    auto scene = view_at(address(st, st.pass.resources.srv, 1)),
         out = view_at(st.draw.targets[0].ptr);
#if defined(PORT_MIRAGE)
    if (icons::on())
      if (const auto over = view_at(address(st, st.pass.resources.srv, 0)); over && over->kind == 't')
        icons::layer(over->id, UINT(over->width), over->height, dual::enabled() && !dual::list(list) ? 1 : 0);
#endif
    if (scene && out) {
      record_composite(list, scene->id, out->id);
      if (scene->kind == 't') {
        auto* native = reinterpret_cast<ID3D12Resource*>(scene->id);
        guard.unlock();
        if (guides::wanted() && out->kind == 'r' && (sdr || hdr10))
          guides::picture(list, st.draw, UINT(scene->width), scene->height, UINT(out->width), out->height, out->format,
                          dual::enabled() && !dual::list(list) ? 1 : 0, hdr10);
        if (sdr && composite(list, native, st.draw.pso, st.signature, st.roots, st.graphics_eye, st.graphics_eye_address,
                      draw))
          return true;
        guard.lock();
      }
    }
  }
  if (sampled.count(e)) return false;
  std::ostringstream s;
  auto append = [&](UINT64 addr, const char* name, UINT slot, char kind) {
    auto it = view_at(addr);
    if (!it || it->kind != kind) return false;
    auto& v = *it;
    s << " " << name << slot << "=" << v.width << "x" << v.height << "/fmt" << int(v.format) << "#" << std::hex << v.id
      << std::dec;
    return true;
  };
  append(address(st, st.pass.camera.cbv, 0), "camera-b", 0, 'b');
  append(address(st, st.pass.resources.cbv, 0), "b", 0, 'b');
  UINT textures = 0;
  for (UINT i = 0; i < 8; ++i) textures += append(address(st, st.pass.resources.srv, i), "t", i, 't');
  for (UINT i = 0; i < 8; ++i) append(st.draw.targets[i].ptr, "rt", i, 'r');
  if (textures) {
    sampled.insert(e);
    ACO_LOG("submitted %s %s%s", e->role.c_str(), e->detail.c_str(), s.str().c_str());
  }
  return false;
}
template <class T>
T eye_arg(T value) {
  return value;
}
ID3D12Resource* eye_arg(ID3D12Resource* value) { return dual::other(value); }
#if defined(PORT_MIRAGE)
// Lab: numbers a draw into the interface, and moves the one that [debug] icon_draw names while `draw` runs.
void interface_draw(ID3D12GraphicsCommandList* list, int slot, const std::function<void()>& draw) {
  const auto& st = bound(list);
  const auto* to = st.draw.num_targets == 1 ? view_at(st.draw.targets[0].ptr) : nullptr;
  const int eye = dual::enabled() && !dual::list(list) ? 1 : 0;
  if (!to || !icons::draws_into(to->id, eye)) return draw();
  const auto shaders = get<ID3D12PipelineState, HudShaders>(st.draw.pso, hud_tag);
  const auto* camera = view_at(address(st, st.graphics_camera, 0));
  const int index = icons::draw(list, eye, slot, shaders.vs, shaders.ps, camera && camera->kind == 'b' ? camera->id : 0);
  const float by = icons::shift(index, eye);
  if (!by || !st.draw.viewport_count) return draw();
  auto set = orig<decltype(viewports)>(list, port::viewports);
  auto moved = st.draw;
  for (UINT i = 0; i < moved.viewport_count; ++i) moved.viewports[i].TopLeftX += by;
  set(list, moved.viewport_count, moved.viewports);
  draw();
  set(list, st.draw.viewport_count, st.draw.viewports);
}
int argument_slot(UINT, UINT, UINT, UINT) { return -1; }
int argument_slot(UINT, UINT, UINT, INT, UINT) { return -1; }
int argument_slot(ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64 offset, ID3D12Resource*, UINT64) {
  return int(offset / sizeof(D3D12_DRAW_INDEXED_ARGUMENTS));
}
#endif
template <const size_t& slot, typename... Args>
void WINAPI submit(ID3D12GraphicsCommandList* list, Args... args) {
  timing::Scope timed(timing::Site::draws);
  auto draw = [&] { orig<decltype(submit<slot, Args...>)>(list, slot)(list, args...); };
#if defined(PORT_MIRAGE)
  if (icons::on()) {
    if (!inspect(list, draw)) interface_draw(list, argument_slot(args...), draw);
    if (auto* r = dual::list(list)) submit<slot, Args...>(r, eye_arg(args)...);
    return;
  }
#endif
  if (!inspect(list, draw)) draw();
  if (auto* r = dual::list(list)) submit<slot, Args...>(r, eye_arg(args)...);
}
void WINAPI clear(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso) {
  orig<decltype(clear)>(list, port::clear_state)(list, pso);
  reset_inputs(list, pso);
  if (auto* r = dual::list(list)) clear(r, pso);
}
}  // namespace
struct CameraSource {
  UINT64 view{};
  UINT bytes{}, width{}, height{};
};
static void WINAPI dispatch(ID3D12GraphicsCommandList* list, UINT x, UINT y, UINT z) {
  inspect_dispatch(list, x, y);
  orig<decltype(dispatch)>(list, port::dispatch)(list, x, y, z);
}
void inspect_dispatch(ID3D12GraphicsCommandList* list, UINT x, UINT y) {
#if defined(PORT_MIRAGE)  // Valhalla has its camera from TAA
  if (!dual::enabled() && !guides::wanted()) return;
  timing::Scope timed(timing::Site::dispatch_state);
  auto& st = bound(list);
  if (icons::on() && st.pass.entry && st.pass.entry->detail.starts_with(interface_arguments)) {
    auto* state = state_of(list);
    const auto layout = state ? get<ID3D12RootSignature, Layout>(state->compute_signature, layout_tag) : Layout{};
    if (!state) return;
    auto at = st;
    std::copy(std::begin(state->compute_roots), std::end(state->compute_roots), at.roots);
    const auto constants = [&](const Slot& slot) {
      const auto* v = view_at(address(at, slot, 0));
      return v && v->kind == 'b' ? v->id : 0;
    };
    const auto buffer = [&](const Slot& slot, UINT i, UINT* step) -> UINT64 {
      const auto* v = view_at(address(at, slot, i));
      if (!v || v->kind != 't') return 0;
      if (step) *step = v->height;
      return reinterpret_cast<ID3D12Resource*>(v->id)->GetGPUVirtualAddress() + v->first;
    };
    icons::Objects of;
    of.count = constants(layout.material.cbv);
    of.view = constants(layout.temporal.cbv);
    of.records = buffer(layout.temporal.srv, 0, nullptr);
    of.batches = buffer(layout.material.srv, 0, &of.batch_stride);
    of.elements = buffer(layout.material.srv, 1, &of.element_stride);
    icons::objects(list, of);
    return;
  }
  if (!st.pass.entry || st.pass.entry->role != upscale_inputs) return;
  // The game fills the block after recording this, so read_dispatch_camera reads it at submission. The block
  // leaves the picture size at 0 here (row 52), so it comes from the 16x16 groups: rounded up to a multiple of 16.
  CameraSource source{st.compute_view, st.compute_view_bytes, 16 * x, 16 * y};
  list->SetPrivateData(camera_source_tag, sizeof(source), &source);
#else
  (void)list, (void)x, (void)y;
#endif
}
void forget_dispatch_camera(ID3D12Object* list) { list->SetPrivateData(camera_source_tag, 0, nullptr); }
void read_dispatch_camera(ID3D12Object* list) {
  CameraSource source{};
  UINT n = sizeof(source);
  if (FAILED(list->GetPrivateData(camera_source_tag, &n, &source)) || n != sizeof(source)) return;
  forget_dispatch_camera(list);
  const auto camera = read_constants(source.view, source.bytes);
  const auto finite = [](float v) { return std::isfinite(v); };
  // Row 69 starts the inverse projection.
  if (camera.size() < 82 * 4 || camera[69 * 4] == 0 || !std::all_of(&camera[24], &camera[42 * 4], finite)) {
    static std::atomic<unsigned> missed{};
    if (++missed <= 3 || missed % 1800 == 0)
      ACO_LOG("Bifrost: no camera at the upscaler's inputs (view %llx of %u bytes, %zu floats)", source.view, source.bytes,
              camera.size());
    return;
  }
  FrameInfo info{};
  info.width = source.width;
  info.height = source.height;
  info.jitter[0] = camera[4];
  info.jitter[1] = camera[5];
  memcpy(info.camera.view_to_world, camera.data() + 6 * 4, sizeof(info.camera.view_to_world));
  memcpy(info.camera.clip_to_view, camera.data() + 69 * 4, sizeof(info.camera.clip_to_view));
  memcpy(info.camera.prev_view_proj, camera.data() + 38 * 4, sizeof(info.camera.prev_view_proj));
  memcpy(info.world_to_clip, camera.data() + 30 * 4, sizeof(info.world_to_clip));
  for (int i = 0; i < 3; ++i) info.previous_right[i] = camera[(10 + i) * 4];
  info.camera.valid = true;
  ComPtr<ID3D12GraphicsCommandList> commands;
  if (FAILED(list->QueryInterface(IID_PPV_ARGS(&commands)))) return;
  record_frame_size(commands.Get(), info.width, info.height);
  record_camera(commands.Get(), info, source.view);
  static std::atomic<bool> logged{};
  if (!logged.exchange(true))
    ACO_LOG("Bifrost: scene camera from the upscaler's inputs, %ux%u", info.width, info.height);
}
void tag_hud(ID3D12Device* dev, ID3D12PipelineState* pso, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d) {
  if (dual::enabled()) {
    auto kind = prepare_marker_pipeline(dev, d, pso);
    if (kind != MarkerKind::None) {
      auto pass = get<ID3D12PipelineState, Pass>(pso, pass_tag);
      pass.marker = kind;
      pass.material = get<ID3D12RootSignature, Layout>(d.pRootSignature, layout_tag).material.srv;
      pso->SetPrivateData(pass_tag, sizeof(pass), &pass);
    }
  }
#if defined(PORT_MIRAGE)
  if (icons::on() && d.VS.BytecodeLength >= 20 && d.PS.BytecodeLength >= 20) {
    HudShaders ids{};
    memcpy(&ids.vs, static_cast<const BYTE*>(d.VS.pShaderBytecode) + 4, 8);
    memcpy(&ids.ps, static_cast<const BYTE*>(d.PS.pShaderBytecode) + 4, 8);
    pso->SetPrivateData(hud_tag, sizeof(ids), &ids);
  }
#endif
  if (!trace_hud() || d.NumRenderTargets != 1 || !d.BlendState.RenderTarget[0].BlendEnable ||
      d.VS.BytecodeLength < 20 || d.PS.BytecodeLength < 20)
    return;
  HudShaders sh{};
  auto shader = [&](const D3D12_SHADER_BYTECODE& code, UINT64& id, const wchar_t* stage) {
    const auto* blob = static_cast<const BYTE*>(code.pShaderBytecode);
    memcpy(&id, blob + 4, sizeof(id));
    wchar_t file[64];
    swprintf(file, 64, L"\\hud-%016llx.%ls.dxbc", id, stage);
    auto path = aco::out_dir() + file;
    static std::mutex dump_lock;
    std::lock_guard lock(dump_lock);
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
      if (auto f = _wfopen(path.c_str(), L"wb")) {
        fwrite(blob, 1, code.BytecodeLength, f);
        fclose(f);
      }
  };
  shader(d.VS, sh.vs, L"vs");
  shader(d.PS, sh.ps, L"ps");
  pso->SetPrivateData(hud_tag, sizeof(sh), &sh);
}
bool bow_dot_present() { return dot_active.load(std::memory_order_relaxed); }
bool bow_bars_present() { return bars_active.load(std::memory_order_relaxed); }
void hud_capture_present() {
  if (dual::enabled()) {
    map_active = map_seen.exchange(false);
    bars_active = bars_seen.exchange(false);
    dot_active = dot_seen.exchange(false);
  }
  if (!trace_hud()) return;
  static const auto trigger = aco::out_dir() + L"\\capture-hud";
  static const auto skip = aco::out_dir() + L"\\skip-hud";
  capture_hud = false;
  static ULONGLONG next{};
  auto now = GetTickCount64();
  if (now < next) return;
  next = now + 400;
  capture_hud = DeleteFileW(trigger.c_str()) != 0;
  UINT64 id{}, page{};
  if (auto f = _wfopen(skip.c_str(), L"r")) {
    unsigned w{}, h{}, format{};
    if (fscanf(f, "%llx %u %u %u", &id, &w, &h, &format) == 4) page = (UINT64(w) << 32) | (UINT64(h) << 16) | format;
    fclose(f);
  }
  hidden_page = page;
  hidden_hud = id;
}
void read_layout(ID3D12RootSignature* root, const D3D12_VERSIONED_ROOT_SIGNATURE_DESC& d) {
  Layout l{};
  if (d.Version == D3D_ROOT_SIGNATURE_VERSION_1_0)
    l = ranges(d.Desc_1_0);
  else if (d.Version == D3D_ROOT_SIGNATURE_VERSION_1_1)
    l = ranges(d.Desc_1_1);
  root->SetPrivateData(layout_tag, sizeof(l), &l);
#if defined(PORT_MIRAGE)
  if (!icons::on()) return;
  const auto note = [](const auto& desc) {
    for (UINT i = 0; i < desc.NumStaticSamplers; ++i) icons::sampler(desc.pStaticSamplers[i].MipLODBias, "a root signature");
  };
  if (d.Version == D3D_ROOT_SIGNATURE_VERSION_1_0) note(d.Desc_1_0);
  if (d.Version == D3D_ROOT_SIGNATURE_VERSION_1_1) note(d.Desc_1_1);
#endif
}
void tag_inputs(ID3D12PipelineState* pso, ID3D12RootSignature* root, port::Entry& e) {
  bool taa = e.role == "PS/temporalaa.hlsl/PS_TemporalAA";
  if (!taa && !e.role.starts_with("PS/convertlinearz.") && !e.role.starts_with("PS/uicompositing.") &&
      e.role != upscale_inputs
#if defined(PORT_MIRAGE)
      && !(icons::on() && e.detail.starts_with(interface_arguments))
#endif
  )
    return;
  auto l = get<ID3D12RootSignature, Layout>(root, layout_tag);
  Pass pass{l.pass, taa ? l.temporal : l.composite, &e};
  pso->SetPrivateData(pass_tag, sizeof(pass), &pass);
}
void bind_inputs(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso) {
  auto& st = bound(list);
  st.draw.pso = pso;
  st.pass = get<ID3D12PipelineState, Pass>(pso, pass_tag);
}
void reset_inputs(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso) {
  auto& st = bound(list);
  st = {};
  st.draw.pso = pso;
  st.pass = get<ID3D12PipelineState, Pass>(pso, pass_tag);
}
void observe_descriptors(ID3D12Device* dev) {
  observe_uploads(dev);
#if defined(PORT_MIRAGE)
  icons::observe_samplers(dev);
#endif
#define HOOK(slot, fn) aco::hook_vtable(dev, port::slot, reinterpret_cast<void*>(fn))
  if (dual::enabled()) HOOK(make_dsv, dsv);
  HOOK(make_cbv, cbv);
  HOOK(make_srv, srv);
  HOOK(make_uav, uav);
  HOOK(make_rtv, rtv);
  HOOK(copy_ranges, copy_ranges);
  HOOK(copy_simple, simple);
  HOOK(create_heap, create_heap);
#undef HOOK
}
void observe_commands(ID3D12GraphicsCommandList* list) {
#define HOOK(slot, ...) aco::hook_vtable(list, port::slot, reinterpret_cast<void*>(__VA_ARGS__))
  if (eye::enabled() || replay::tracking() || guides::wanted()) {
    HOOK(set_ctable, compute_table);
    HOOK(set_croot, compute_root);
    replay::observe(list);
  }
  dual::install(list);
  if (guides::wanted() && !dual::enabled()) HOOK(dispatch, dispatch);  // 3D has its own, which calls inspect_dispatch
  HOOK(topology, topology);
  HOOK(viewports, viewports);
  HOOK(scissors, scissors);
  HOOK(set_heaps, set_heaps);
  HOOK(set_gtable, table);
  HOOK(set_groot, root);
  HOOK(set_targets, targets);
  HOOK(clear_state, clear);
  HOOK(draw, submit<port::draw, UINT, UINT, UINT, UINT>);
  HOOK(draw_indexed, submit<port::draw_indexed, UINT, UINT, UINT, INT, UINT>);
  HOOK(indirect,
       submit<port::indirect, ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64>);
#undef HOOK
}
}  // namespace bifrost

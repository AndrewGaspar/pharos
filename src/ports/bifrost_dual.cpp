// The right eye uses its own mutable textures and buffers. Preserve placed-resource
// aliasing by using the same offsets on a second heap. Static assets remain shared.
#include "ports/bifrost_dual.h"
#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>

#include "core/hook.h"
#include "core/hyprland.h"
#include "ports/bifrost_present.h"
#include "ports/common.h"
#include "ports/bifrost_ranges.h"
#include "ports/bifrost_timing.h"

namespace bifrost::dual {
namespace {
using Microsoft::WRL::ComPtr;
constexpr GUID tag(BYTE n) { return {0xdc31d461, 0x2704, 0x49d6, {0x9d, 0x41, 0xaa, 0x74, 0xec, 0x1b, 0xe7, n}}; }
constexpr GUID twin_tag = tag(1), addresses_tag = tag(2);
thread_local unsigned inside{};
std::mutex heaps;
template <class T>
T* twin(T* p) {
  if (!p) return nullptr;
  timing::Scope timed(timing::Site::twins);
  T* right{};
  UINT bytes = sizeof(right);
  if (FAILED(p->GetPrivateData(twin_tag, &bytes, &right)) || !right) return nullptr;
  // The caller owns the source for the duration of its D3D12 call.
  right->Release();
  return right;
}
struct Span {
  UINT64 bytes, base;
};
Ranges<UINT64> cpu, gpu;  // descriptor heaps: the start of the right eye's
using Aliases = std::multimap<UINT64, Span>;
Aliases virtual_addresses;
UINT64 largest_buffer{};
timing::Mutex addresses{timing::Lock::addresses};
struct Lifetime final : IUnknown {
  std::atomic<ULONG> refs{1};
  UINT64 cpu{}, gpu{}, right_cpu{}, right_gpu{};
  Aliases::iterator buffer = virtual_addresses.end();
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
    auto n = --refs;
    if (!n) {
      if (cpu) dual::cpu.remove(cpu, right_cpu);
      if (gpu) dual::gpu.remove(gpu, right_gpu);
      std::lock_guard guard(addresses);
      if (buffer != virtual_addresses.end()) virtual_addresses.erase(buffer);
      delete this;
    }
    return n;
  }
};
UINT64 translated(const Ranges<UINT64>& map, UINT64 a) {
  const auto* range = a ? map.find(a) : nullptr;
  return range ? range->value + (a - range->start) : a;
}
void record(ID3D12Resource* resource, ID3D12Resource* right) {
  if (FAILED(resource->SetPrivateDataInterface(twin_tag, right))) return;
  auto desc = resource->GetDesc();
  if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return;
  UINT64 va = resource->GetGPUVirtualAddress(), other = right->GetGPUVirtualAddress();
  if (!va || !other) return;
  auto* token = new Lifetime;
  if (SUCCEEDED(resource->SetPrivateDataInterface(addresses_tag, token))) {
    std::lock_guard guard(addresses);
    token->buffer = virtual_addresses.emplace(va, Span{desc.Width, other});
    largest_buffer = std::max(largest_buffer, desc.Width);
  }
  token->Release();
}
bool writable(const D3D12_RESOURCE_DESC& d) {
  return (d.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) != 0;
}
std::atomic<bool> failed{};
}  // namespace
void fail(const char* action, HRESULT hr) {
  if (!failed.exchange(true)) ACO_LOG("Bifrost: second-eye %s failed (0x%08lx)", action, hr);
}
bool healthy() { return !failed.load(std::memory_order_relaxed); }
bool enabled() {
  static const bool active = [] {
    auto mode = option_text(L"stereo", L"mode", L"off");
    return mode == L"sbs" || (mode == L"auto" && aco::hypr_display_stereo_now() == 1) || option(L"stereo", L"dual", 0);
  }();
  return active;
}
Internal::Internal() { ++inside; }
Internal::~Internal() { --inside; }
bool game_call() { return !inside && enabled() && healthy(); }
ID3D12Resource* other(ID3D12Resource* r) {
  auto* next = twin(r);
  return next ? next : r;
}
ID3D12DescriptorHeap* other(ID3D12DescriptorHeap* h) {
  auto* next = twin(h);
  return next ? next : h;
}
D3D12_CPU_DESCRIPTOR_HANDLE other(D3D12_CPU_DESCRIPTOR_HANDLE h) { return {SIZE_T(translated(cpu, h.ptr))}; }
D3D12_GPU_DESCRIPTOR_HANDLE other(D3D12_GPU_DESCRIPTOR_HANDLE h) { return {translated(gpu, h.ptr)}; }
UINT64 address(UINT64 va) {
  if (!va) return 0;
  // Placed buffers can overlap. A smaller alias can end before the requested
  // offset even when an older, larger resource still covers it.
  std::lock_guard guard(addresses);
  auto i = virtual_addresses.upper_bound(va);
  while (i != virtual_addresses.begin()) {
    --i;
    auto offset = va - i->first;
    if (offset >= largest_buffer) break;
    if (offset < i->second.bytes) return i->second.base + offset;
  }
  return va;
}
void committed(ID3D12Device* dev, const D3D12_HEAP_PROPERTIES& hp, D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC& d,
               D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, void* object) {
  if (!game_call() || !object || !writable(d) || hp.Type == D3D12_HEAP_TYPE_UPLOAD ||
      hp.Type == D3D12_HEAP_TYPE_READBACK)
    return;
  ComPtr<ID3D12Resource> original, right;
  if (FAILED(static_cast<IUnknown*>(object)->QueryInterface(IID_PPV_ARGS(&original)))) return;
  Internal scope;
  auto hr = dev->CreateCommittedResource(&hp, flags, &d, state, clear, IID_PPV_ARGS(&right));
  if (SUCCEEDED(hr))
    record(original.Get(), right.Get());
  else
    fail("committed resource", hr);
}
void placed(ID3D12Device* dev, ID3D12Heap* heap, UINT64 off, const D3D12_RESOURCE_DESC& d, D3D12_RESOURCE_STATES state,
            const D3D12_CLEAR_VALUE* clear, void* object) {
  if (!game_call() || !object || !writable(d)) return;
  ComPtr<ID3D12Resource> original, right;
  if (FAILED(static_cast<IUnknown*>(object)->QueryInterface(IID_PPV_ARGS(&original)))) return;
  Internal scope;
  ComPtr<ID3D12Heap> paired;
  {
    std::lock_guard guard(heaps);
    paired = twin(heap);
    if (!paired) {
      auto h = heap->GetDesc();
      if (h.Properties.Type == D3D12_HEAP_TYPE_UPLOAD || h.Properties.Type == D3D12_HEAP_TYPE_READBACK) return;
      auto hr = dev->CreateHeap(&h, IID_PPV_ARGS(&paired));
      if (FAILED(hr)) {
        fail("placed heap", hr);
        return;
      }
      heap->SetPrivateDataInterface(twin_tag, paired.Get());
    }
  }
  auto hr = dev->CreatePlacedResource(paired.Get(), off, &d, state, clear, IID_PPV_ARGS(&right));
  if (SUCCEEDED(hr))
    record(original.Get(), right.Get());
  else
    fail("placed resource", hr);
}
// Mirage and Valhalla keep GPU working buffers in reserved resources. With one copy for both eyes, the right eye's
// commands clear and refill a buffer while the left eye may still be reading it: bright tiles in the left eye (Mirage).
// The second copy is an ordinary buffer of the full size, so the game's tile mappings don't have to be repeated.
void reserved(ID3D12Device* dev, const D3D12_RESOURCE_DESC& d, void* object) {
  if (!game_call() || !object || !writable(d)) return;
  if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
    ACO_LOG("Bifrost: a reserved texture stays shared by both eyes: %llux%u format %d", d.Width, d.Height, int(d.Format));
    return;
  }
  ComPtr<ID3D12Resource> original, right;
  if (FAILED(static_cast<IUnknown*>(object)->QueryInterface(IID_PPV_ARGS(&original)))) return;
  D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
  hp.CreationNodeMask = hp.VisibleNodeMask = 1;
  Internal scope;
  auto hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                         IID_PPV_ARGS(&right));
  if (SUCCEEDED(hr))
    record(original.Get(), right.Get());
  else
    fail("reserved buffer", hr);
}
void descriptors(ID3D12Device* dev, ID3D12DescriptorHeap* heap, const D3D12_DESCRIPTOR_HEAP_DESC& d) {
  if (!game_call() || d.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) return;
  Internal scope;
  ComPtr<ID3D12DescriptorHeap> right;
  auto hr = dev->CreateDescriptorHeap(&d, IID_PPV_ARGS(&right));
  if (FAILED(hr)) {
    fail("descriptor heap", hr);
    return;
  }
  if (FAILED(heap->SetPrivateDataInterface(twin_tag, right.Get()))) return;
  auto* token = new Lifetime;
  if (SUCCEEDED(heap->SetPrivateDataInterface(addresses_tag, token))) {
    const UINT64 step = dev->GetDescriptorHandleIncrementSize(d.Type), size = d.NumDescriptors * step;
    token->cpu = heap->GetCPUDescriptorHandleForHeapStart().ptr;
    token->right_cpu = right->GetCPUDescriptorHandleForHeapStart().ptr;
    cpu.add(token->cpu, size, token->right_cpu, step);
    if (d.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) {
      token->gpu = heap->GetGPUDescriptorHandleForHeapStart().ptr;
      token->right_gpu = right->GetGPUDescriptorHandleForHeapStart().ptr;
      gpu.add(token->gpu, size, token->right_gpu, step);
    }
  }
  token->Release();
}
void backbuffers(IDXGISwapChain* chain, ID3D12CommandQueue* queue, const GetBackbuffer& get) {
  if (!game_call()) return;
  DXGI_SWAP_CHAIN_DESC d{};
  ComPtr<ID3D12Device> dev;
  if (FAILED(chain->GetDesc(&d)) || FAILED(queue->GetDevice(IID_PPV_ARGS(&dev)))) return;
  for (UINT i = 0; i < d.BufferCount; ++i) {
    ComPtr<ID3D12Resource> bb;
    if (FAILED(get ? get(i, &bb) : chain->GetBuffer(i, IID_PPV_ARGS(&bb))) || !bb || twin(bb.Get())) continue;
    auto desc = bb->GetDesc();
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    hp.CreationNodeMask = hp.VisibleNodeMask = 1;
    Internal scope;
    ComPtr<ID3D12Resource> right;
    auto hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_PRESENT, nullptr,
                                           IID_PPV_ARGS(&right));
    if (FAILED(hr)) {
      fail("backbuffer", hr);
      return;
    }
    record(bb.Get(), right.Get());
  }
}
}  // namespace bifrost::dual

// Whether Bifrost's and Fanous's search for a descriptor's heap (src/ports/bifrost_ranges.h) finds the right one with the handles that Direct3D really gives:
// with vkd3d-proton those of two heaps can lie among each other. tools/lab/bifrost-ranges-test
#include <d3d12.h>
#include <wrl/client.h>

#include <cstdio>
#include <vector>

#include "ports/bifrost_ranges.h"

using Microsoft::WRL::ComPtr;

int main() {
  ComPtr<ID3D12Device> dev;
  if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) return printf("FAILED: no device\n"), 1;
  struct Heap {
    ComPtr<ID3D12DescriptorHeap> heap;
    UINT64 start, step;
    UINT count;
  };
  std::vector<Heap> heaps;
  const auto make = [&](D3D12_DESCRIPTOR_HEAP_TYPE type, UINT n, bool shown) {
    const D3D12_DESCRIPTOR_HEAP_DESC d{type, n, shown ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    Heap h{{}, 0, dev->GetDescriptorHandleIncrementSize(type), n};
    if (FAILED(dev->CreateDescriptorHeap(&d, IID_PPV_ARGS(&h.heap)))) return;
    h.start = h.heap->GetCPUDescriptorHandleForHeapStart().ptr;
    heaps.push_back(h);
  };
  make(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 100000, true);
  for (int i = 0; i < 40; ++i) {
    make(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64u << i % 7, false);
    for (int k = 0; k < 8; ++k) make(k % 2 ? D3D12_DESCRIPTOR_HEAP_TYPE_RTV : D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1u << k % 4, false);
  }
  unsigned overlaps = 0;
  for (const auto& a : heaps)
    for (const auto& b : heaps) overlaps += &a != &b && b.start - a.start < a.count * a.step;
  const auto wrong = [&](bool steps, bool half) {  // half: every second heap is gone again
    bifrost::Ranges<UINT64> ranges;
    for (size_t i = 0; i < heaps.size(); ++i) {
#ifdef BEFORE
      ranges.add(heaps[i].start, heaps[i].count * heaps[i].step, i);
#else
      ranges.add(heaps[i].start, heaps[i].count * heaps[i].step, i, steps ? heaps[i].step : 1);
#endif
    }
    for (size_t i = 0; half && i < heaps.size(); i += 2) ranges.remove(heaps[i].start, i);
    unsigned n = 0;
    for (size_t i = 0; i < heaps.size(); ++i)
      for (UINT k = 0; k < heaps[i].count; ++k) {
        const auto* found = ranges.find(heaps[i].start + k * heaps[i].step);
        n += half && i % 2 == 0 ? found != nullptr : !found || found->value != i;
      }
    if (ranges.find(1) || ranges.find(~0ull)) ++n;
    return n;
  };
  UINT64 all = 0;
  for (const auto& h : heaps) all += h.count;
  printf("%zu heaps, %llu handles, %u heaps begin among another one's handles\n", heaps.size(), (unsigned long long)all, overlaps);
#ifdef BEFORE
  printf("before: %u handles are taken for another heap's, or for none's\n", wrong(true, false));
#else
  const auto full = wrong(true, false), half = wrong(true, true), plain = wrong(false, false);
  printf("%u wrong, %u with half of the heaps gone; without the steps %u\n", full, half, plain);
  if (!overlaps) return printf("NOT TESTED: no overlap here\n"), 2;
  if (full || half || !plain) return printf("FAILED\n"), 1;
  printf("PASSED\n");
#endif
}

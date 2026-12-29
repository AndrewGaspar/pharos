#pragma once
// For the second eye's test with generated frames (anvil12_eyes_test.cpp, EYES_SHOWN=1): stands between our DLL and DXGI, and looks at every picture that is
// really presented, on the queue that the swapchain was made on. It is put in place before our DLL, so that ours comes on top.
#include <d3d12.h>
#include <dxgi1_4.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <mutex>
#include <vector>

namespace shown {
using Microsoft::WRL::ComPtr;
struct Picture {
  double ms;            // since the first one
  unsigned thread;
  unsigned char number[2][3], mark[2][3];  // of the left and the right half
  unsigned long long hash[2];              // without the rows that number and mark are in
  unsigned moved[2], torn[2];              // pixels in the colours that the stand-in for the generator marks mistakes with
  // EYES_HUD: how many pixels among the marks (rows 96 to 113) are in the HUD's green or in the red of what is drawn later, how many are nearly so, and where
  // the first one is; how many of the generator's pattern (anvil12_eyes.hlsl, `between`) are wrong; and a part of one row.
  unsigned marks[2][7];
  unsigned char row[2][600];
};
constexpr unsigned top = 48;  // rows
inline std::vector<Picture> all;
inline ComPtr<ID3D12Device> device;
inline ComPtr<ID3D12CommandQueue> queue;
inline ComPtr<ID3D12CommandAllocator> memory;
inline ComPtr<ID3D12GraphicsCommandList> list;
inline ComPtr<ID3D12Fence> fence;
inline ComPtr<ID3D12Resource> back;
inline UINT64 value{};
inline UINT64 room{};
using GetBuffer = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, REFIID, void**);
using Index = UINT(WINAPI*)(IDXGISwapChain3*);
using Present = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT);
using Make = HRESULT(WINAPI*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
inline GetBuffer get_buffer{};
inline Index index_now{};
inline Present present_real{};
inline Make make_real{};
inline std::mutex lock;

inline void* replace(void* object, unsigned slot, void* by) {
  void** table = *reinterpret_cast<void***>(object);
  DWORD old;
  VirtualProtect(table + slot, sizeof(void*), PAGE_READWRITE, &old);
  void* was = table[slot];
  table[slot] = by;
  VirtualProtect(table + slot, sizeof(void*), old, &old);
  return was;
}
inline void fail(const char* what) { printf("FAILED: %s\n", what), fflush(stdout), TerminateProcess(GetCurrentProcess(), 3); }

inline HRESULT WINAPI present(IDXGISwapChain* chain, UINT sync, UINT flags) {
  if (flags & DXGI_PRESENT_TEST) return present_real(chain, sync, flags);
  LARGE_INTEGER now, hz;
  QueryPerformanceCounter(&now), QueryPerformanceFrequency(&hz);
  std::lock_guard guard(lock);
  static const long long first = now.QuadPart;
  static bool inside;
  if (inside) fail("two threads present at once");
  inside = true;
  ComPtr<ID3D12Resource> r;
  if (FAILED(get_buffer(chain, index_now(static_cast<IDXGISwapChain3*>(chain)), __uuidof(ID3D12Resource), reinterpret_cast<void**>(r.GetAddressOf())))) fail("no picture to look at");
  const auto d = r->GetDesc();
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT f{0, {d.Format, UINT(d.Width), d.Height, 1, (UINT(d.Width) * 4 + 255) & ~255u}};
  const UINT64 need = UINT64(f.Footprint.RowPitch) * d.Height;
  if (room < need) {
    D3D12_RESOURCE_DESC b{};
    b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, b.Width = room = need, b.Height = b.DepthOrArraySize = b.MipLevels = 1, b.SampleDesc.Count = 1, b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_READBACK};
    if (FAILED(device->CreateCommittedResource(&where, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(back.ReleaseAndGetAddressOf())))) fail("no memory to look at pictures");
  }
  memory->Reset(), list->Reset(memory.Get(), nullptr);
  D3D12_RESOURCE_BARRIER x{};
  x.Transition = {r.Get(), 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE};
  list->ResourceBarrier(1, &x);
  D3D12_TEXTURE_COPY_LOCATION to{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, from{r.Get()};
  to.PlacedFootprint = f;
  list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
  std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
  list->ResourceBarrier(1, &x);
  list->Close();
  ID3D12CommandList* one[] = {list.Get()};
  queue->ExecuteCommandLists(1, one);
  queue->Signal(fence.Get(), ++value);
  for (int i = 0; fence->GetCompletedValue() < value; ++i) {
    if (i > 20000) fail("a picture to look at was never done");
    Sleep(1);
  }
  void* mapped{};
  back->Map(0, nullptr, &mapped);
  const auto* p = static_cast<const unsigned char*>(mapped);
  Picture out{double(now.QuadPart - first) * 1000 / double(hz.QuadPart), GetCurrentThreadId()};
  const UINT half = UINT(d.Width) / 2;
  for (UINT h = 0; h < 2; ++h) {
    const auto* at = p + h * half * 4;
    memcpy(out.number[h], at + 12 * f.Footprint.RowPitch + 6 * 4, 3), memcpy(out.mark[h], at + 40 * f.Footprint.RowPitch + 6 * 4, 3);
    out.hash[h] = 1469598103934665603ull;
    for (UINT y = top; y < d.Height; ++y) {
      const auto* row = reinterpret_cast<const UINT*>(at + UINT64(y) * f.Footprint.RowPitch);
      for (UINT i = 0; i < half; ++i) {
        const UINT c = row[i] & 0xffffff;
        out.hash[h] = (out.hash[h] ^ c) * 1099511628211ull;
        out.moved[h] += c == 0xffff00, out.torn[h] += c == 0xff00ff;  // cyan, magenta
      }
    }
    if (half < 260) continue;
    auto& m = out.marks[h];
    m[2] = m[5] = ~0u;
    for (UINT y = 96; y < 114; ++y)
      for (UINT i = 0; i < half; ++i) {
        const auto* c = at + UINT64(y) * f.Footprint.RowPitch + i * 4;
        const int r = c[0], g = c[1], b = c[2];
        for (int green = 0; green < 2; ++green) {
          const int own = green ? g : r, other = green ? r : g;
          if (own == 255 && !other && !b) ++m[green * 3], m[green * 3 + 2] = std::min(m[green * 3 + 2], i);
          m[green * 3 + 1] += own - other > 100;
        }
      }
    if (out.mark[h][0] == 255)
      for (UINT y = 34; y < 46; ++y)
        for (UINT i = 16; i < 32; ++i) {
          const auto* c = at + UINT64(y) * f.Footprint.RowPitch + i * 4;
          m[6] += c[0] != BYTE(i * 7 + y * 13 + out.mark[h][1] / 16 * 5) || c[1] != BYTE(i * 3 + y * 29) || c[2] != BYTE(i * 11 + y);
        }
    for (UINT i = 0; i < 200; ++i) memcpy(out.row[h] + i * 3, at + 220 * f.Footprint.RowPitch + (60 + i) * 4, 3);
  }
  back->Unmap(0, nullptr);
  all.push_back(out);
  r.Reset();
  inside = false;
  return present_real(chain, sync, flags);
}
inline HRESULT WINAPI make(IDXGIFactory2* f, IUnknown* on, HWND w, const DXGI_SWAP_CHAIN_DESC1* d, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* full, IDXGIOutput* only, IDXGISwapChain1** out) {
  const HRESULT hr = make_real(f, on, w, d, full, only, out);
  if (FAILED(hr) || FAILED(on->QueryInterface(IID_PPV_ARGS(queue.ReleaseAndGetAddressOf()))) || present_real) return hr;
  if ( FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) ||
      FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&memory))) ||
      FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, memory.Get(), nullptr, IID_PPV_ARGS(&list))) || FAILED(list->Close()) ||
      FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
    fail("nothing to look at pictures with");
  void** table = *reinterpret_cast<void***>(*out);
  get_buffer = reinterpret_cast<GetBuffer>(table[9]), index_now = reinterpret_cast<Index>(table[36]);
  present_real = reinterpret_cast<Present>(replace(*out, 8, reinterpret_cast<void*>(present)));
  return hr;
}
inline void watch() {  // before our DLL has seen a device
  ComPtr<IDXGIFactory2> factory;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) fail("no DXGI");
  make_real = reinterpret_cast<Make>(replace(factory.Get(), 15, reinterpret_cast<void*>(make)));
}
inline void write(const char* file) {
  std::lock_guard guard(lock);
  FILE* f = fopen(file, "wb");
  const auto three = [&](const unsigned char* c) { fprintf(f, " %u,%u,%u", c[0], c[1], c[2]); };
  for (const auto& p : all) {
    fprintf(f, "%.3f %u", p.ms, p.thread);
    for (int h = 0; h < 2; ++h) three(p.number[h]), three(p.mark[h]), fprintf(f, " %016llx %u %u", p.hash[h], p.moved[h], p.torn[h]);
    fprintf(f, "\n");
  }
  fclose(f);
  if (!getenv("EYES_HUD")) return;
  f = fopen("hud.txt", "wb");
  FILE* rows = fopen("hud.rows", "wb");
  for (const auto& p : all) {
    for (const auto& m : p.marks)
      for (const unsigned v : m) fprintf(f, "%d ", int(v));
    fprintf(f, "\n"), fwrite(p.row, 1, sizeof(p.row), rows);
  }
  fclose(f), fclose(rows);
}
}  // namespace shown

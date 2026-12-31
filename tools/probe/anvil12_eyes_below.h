#pragma once
// For the second eye's test (anvil12_eyes_test.cpp, EYES_REBUILD): stands below our DLL, in vkd3d-proton's own command lists, and sees which barriers really
// go out around each build for ray tracing. It is put in place before our DLL has seen a device, so that ours calls it.
#include <d3d12.h>
#include <windows.h>
#include <wrl/client.h>

#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>

namespace below {
using List = ID3D12GraphicsCommandList;
using Structure = D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC;
using Written = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC;
struct State {
  bool covered, open;  // everything before is waited for; a build waits for its barrier
};
inline std::mutex lock;
inline std::unordered_map<void*, State> lists;
inline unsigned builds, before, behind;
inline void(WINAPI* barrier_real)(List*, UINT, const D3D12_RESOURCE_BARRIER*);
inline void(WINAPI* dispatch_real)(List*, UINT, UINT, UINT);
inline void(WINAPI* build_real)(ID3D12GraphicsCommandList4*, const Structure*, UINT, const Written*);

inline void WINAPI barrier(List* l, UINT n, const D3D12_RESOURCE_BARRIER* b) {
  {
    std::lock_guard guard(lock);
    for (UINT i = 0; i < n; ++i)
      if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV && !b[i].UAV.pResource) {
        auto& s = lists[l];
        behind += s.open, s = {true, false};
      }
  }
  barrier_real(l, n, b);
}
inline void WINAPI dispatch(List* l, UINT x, UINT y, UINT z) {  // rays among others: here only compute shaders trace
  {
    std::lock_guard guard(lock);
    lists[l] = {};
  }
  dispatch_real(l, x, y, z);
}
inline void WINAPI build(ID3D12GraphicsCommandList4* l, const Structure* d, UINT n, const Written* w) {
  {
    std::lock_guard guard(lock);
    auto& s = lists[static_cast<List*>(l)];
    ++builds, before += s.covered, s = {false, true};
  }
  build_real(l, d, n, w);
}
template <class F>
void replace(void* object, unsigned slot, F& was, F by) {
  void** table = *reinterpret_cast<void***>(object);
  DWORD old;
  VirtualProtect(table + slot, sizeof(void*), PAGE_READWRITE, &old);
  was = reinterpret_cast<F>(table[slot]), table[slot] = reinterpret_cast<void*>(by);
  VirtualProtect(table + slot, sizeof(void*), old, &old);
}
inline void watch() {
  char path[MAX_PATH]{};
  GetSystemDirectoryA(path, MAX_PATH);
  using Create = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
  auto* create = reinterpret_cast<Create>(GetProcAddress(LoadLibraryA((std::string(path) + "\\d3d12.dll").c_str()), "D3D12CreateDevice"));
  static Microsoft::WRL::ComPtr<ID3D12Device> device;  // these stay, so that the lists' functions do
  static Microsoft::WRL::ComPtr<ID3D12CommandAllocator> memory;
  static Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList4> list;
  if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))) || FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&memory))) ||
      FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, memory.Get(), nullptr, IID_PPV_ARGS(&list))) || FAILED(list->Close()))
    printf("FAILED: nothing to look at builds with\n"), fflush(stdout), TerminateProcess(GetCurrentProcess(), 3);
  replace(list.Get(), 26, barrier_real, &barrier), replace(list.Get(), 14, dispatch_real, &dispatch), replace(list.Get(), 72, build_real, &build);
}
inline void report() { printf("below: %u builds, %u with a barrier for everything before, %u with one behind\n", builds, before, behind); }
}  // namespace below

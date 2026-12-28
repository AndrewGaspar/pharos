// What the probe's hooks cost the game's own threads (docs/ANVIL12_PROBE.md, "What it costs"): every thread repeats the calls that a
// frame of Black Flag Resynced makes most. Run with and without the DLL beside it.
//   anvil12-cost-test [threads]
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>
using Microsoft::WRL::ComPtr;
#define CHECK(x) \
  if (FAILED(x)) return printf("FAILED line %d\n", __LINE__), 1

int main(int argc, char** argv) {
  const int threads = argc > 1 ? atoi(argv[1]) : 8;
  constexpr int rounds = 200000;
  ComPtr<ID3D12Device> dev;
  CHECK(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)));
  const D3D12_HEAP_PROPERTIES upload{D3D12_HEAP_TYPE_UPLOAD, {}, {}, 1, 1}, local{D3D12_HEAP_TYPE_DEFAULT, {}, {}, 1, 1};
  D3D12_RESOURCE_DESC bd{};
  bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, bd.Width = 65536, bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1, bd.SampleDesc.Count = 1;
  bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  auto td = bd;
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, td.Width = td.Height = 64, td.Format = DXGI_FORMAT_R8G8B8A8_UNORM, td.Layout = {};
  ComPtr<ID3D12Resource> buffer;
  std::vector<ComPtr<ID3D12Resource>> textures(threads);
  CHECK(dev->CreateCommittedResource(&upload, {}, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&buffer)));
  for (auto& t : textures) CHECK(dev->CreateCommittedResource(&local, {}, &td, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&t)));
  D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64u * UINT(threads), {}, 0};
  ComPtr<ID3D12DescriptorHeap> from, to;
  CHECK(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&from)));
  hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  CHECK(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&to)));
  const SIZE_T step = dev->GetDescriptorHandleIncrementSize(hd.Type);
  const auto va = buffer->GetGPUVirtualAddress();
  D3D12_ROOT_PARAMETER param{D3D12_ROOT_PARAMETER_TYPE_CBV, {}, D3D12_SHADER_VISIBILITY_ALL};
  const D3D12_ROOT_SIGNATURE_DESC rd{1, &param, 0, nullptr, {}};
  ComPtr<ID3DBlob> blob;
  ComPtr<ID3D12RootSignature> root;
  CHECK(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
  CHECK(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));

  auto measure = [&](const char* name, auto&& call) {
    std::atomic<bool> go{};
    std::atomic<int> ready{};
    std::vector<std::thread> all;
    for (int t = 0; t < threads; ++t)
      all.emplace_back([&, t] {
        ++ready;
        while (!go) {}
        for (int i = 0; i < rounds; ++i) call(t, UINT(t * 64 + i % 64));
      });
    while (ready < threads) {}
    const auto start = std::chrono::steady_clock::now();
    go = true;
    for (auto& t : all) t.join();
    printf("%s %.0f ns\n", name, std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / rounds);
  };
  auto cpu = [&](ID3D12DescriptorHeap* h, UINT i) {
    auto at = h->GetCPUDescriptorHandleForHeapStart();
    at.ptr += i * step;
    return at;
  };
  measure("constant-view", [&](int, UINT i) {
    const D3D12_CONSTANT_BUFFER_VIEW_DESC d{va + i % 64 * 256, 256};
    dev->CreateConstantBufferView(&d, cpu(from.Get(), i));
  });
  measure("texture-view", [&](int t, UINT i) { dev->CreateShaderResourceView(textures[t].Get(), nullptr, cpu(from.Get(), i)); });
  measure("shared-texture-view", [&](int, UINT i) { dev->CreateShaderResourceView(textures[0].Get(), nullptr, cpu(from.Get(), i)); });
  measure("copy-1", [&](int, UINT i) { dev->CopyDescriptorsSimple(1, cpu(to.Get(), i), cpu(from.Get(), i), hd.Type); });
  std::vector<ComPtr<ID3D12CommandAllocator>> allocators(threads);
  std::vector<ComPtr<ID3D12GraphicsCommandList>> lists(threads);
  for (int t = 0; t < threads; ++t) {
    CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocators[t])));
    CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[t].Get(), nullptr, IID_PPV_ARGS(&lists[t])));
    lists[t]->SetGraphicsRootSignature(root.Get());
  }
  measure("bind", [&](int t, UINT i) { lists[t]->SetGraphicsRootConstantBufferView(0, va + i % 64 * 256); });
  // Pipelines: a pair for each thread, then one pair that all threads set, as the engine does with its common ones.
  auto compile = reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(LoadLibraryW(L"d3dcompiler_47.dll"), "D3DCompile"));
  std::vector<ComPtr<ID3D12PipelineState>> pipelines(threads * 2);
  for (size_t i = 0; i < pipelines.size(); ++i) {
    char text[80];
    sprintf(text, "[numthreads(%d,1,1)] void main() {}", int(i % 64) + 1);
    ComPtr<ID3DBlob> code;
    CHECK(compile(text, strlen(text), nullptr, nullptr, nullptr, "main", "cs_5_1", 0, 0, &code, nullptr));
    D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root.Get(), d.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    CHECK(dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&pipelines[i])));
  }
  measure("pipeline", [&](int t, UINT i) { lists[t]->SetPipelineState(pipelines[t * 2 + i % 2].Get()); });
  measure("shared-pipeline", [&](int t, UINT i) { lists[t]->SetPipelineState(pipelines[i % 2].Get()); });
  for (auto& l : lists) l->Close();
  return 0;
}

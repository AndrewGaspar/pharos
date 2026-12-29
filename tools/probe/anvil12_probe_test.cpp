// Draws a few known frames with Direct3D 12, to check the probe without a game (tools/lab/probe-test).
// Prints a hash of the finished picture: it has to be the same with and without the probe. The frame uses
// what the probe has to report: two camera views, tables filled by descriptor copies, a stream
// pipeline, indirect draws, a compute queue, a render pass, placed and reserved resources, an
// acceleration structure build and an enhanced barrier. Eight threads record 500 more draws each, clipped
// away, with descriptors copied for every draw: the load an engine like Anvil puts on the probe.
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>

#include "ports/anvil12_streamline_types.h"

using Microsoft::WRL::ComPtr;
namespace sl = anvil12::sl;
namespace {
// Ends at once: exit() or a return would release what the GPU may still be using, which can hang it.
[[noreturn]] void fail() {
  fflush(stdout);
  TerminateProcess(GetCurrentProcess(), 1);
  abort();
}
#define CHECK(x)                                                       \
  do {                                                                 \
    const HRESULT hr_ = (x);                                           \
    if (FAILED(hr_)) {                                                 \
      printf("FAILED 0x%08lx line %d: %s\n", hr_, __LINE__, #x);       \
      fail();                                                          \
    }                                                                  \
  } while (0)
constexpr UINT W = 640, H = 360, in_flight = 2, workers = 8, draws = 500, main_views = 128;
const char shaders[] = R"(
cbuffer Camera : register(b0, space1) { row_major float4x4 view, proj; float4 tint; };
cbuffer Small : register(b1) { float2 shift; };
Texture2D<float4> image : register(t0);
Buffer<float4> offsets : register(t1);
RWTexture2D<float4> output : register(u0);
SamplerState point_sampler : register(s0);
struct V { float4 p : SV_Position; float2 uv : UV; };
V vs(uint i : SV_VertexID, uint n : SV_InstanceID) {
  float2 q = float2(i & 1, i >> 1);
  V v; v.uv = q;
  v.p = mul(mul(float4((q - .5) * 2 + shift + offsets[n].xy, 5 + n, 1), view), proj);
  return v;
}
float4 ps(V v) : SV_Target { return image.SampleLevel(point_sampler, v.uv, 0) * tint; }
[numthreads(8, 8, 1)] void cs(uint3 id : SV_DispatchThreadID) {
  output[id.xy] = float4(id.xy / 64.0, ((id.x ^ id.y) & 8) ? 1 : 0, 1);
}
)";
ComPtr<ID3DBlob> compile(const char* entry, const char* target) {
  static auto fn =
      reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(LoadLibraryW(L"d3dcompiler_47.dll"), "D3DCompile"));
  ComPtr<ID3DBlob> code, errors;
  const HRESULT hr =
      fn(shaders, sizeof(shaders) - 1, "test", nullptr, nullptr, entry, target, 0, 0, &code, &errors);
  if (FAILED(hr)) {
    printf("FAILED shader %s: %s\n", entry, errors ? static_cast<char*>(errors->GetBufferPointer()) : "?");
    exit(1);
  }
  return code;
}
D3D12_RESOURCE_DESC buffer(UINT64 size, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  d.Width = size, d.Height = 1, d.DepthOrArraySize = 1, d.MipLevels = 1, d.SampleDesc.Count = 1;
  d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, d.Flags = flags;
  return d;
}
D3D12_RESOURCE_DESC texture(UINT w, UINT h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS flags) {
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = w, d.Height = h, d.DepthOrArraySize = 1, d.MipLevels = 1, d.Format = f, d.SampleDesc.Count = 1;
  d.Flags = flags;
  return d;
}
ComPtr<ID3D12Resource> committed(ID3D12Device* dev, D3D12_HEAP_TYPE type, const D3D12_RESOURCE_DESC& d,
                                 D3D12_RESOURCE_STATES state) {
  D3D12_HEAP_PROPERTIES hp{type};
  ComPtr<ID3D12Resource> r;
  CHECK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)));
  return r;
}
D3D12_RESOURCE_BARRIER change(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
  D3D12_RESOURCE_BARRIER x{};
  x.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
  return x;
}
template <class T, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type>
struct alignas(void*) Sub {
  D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
  T value{};
};
struct Fence {
  ComPtr<ID3D12Fence> fence;
  UINT64 value{};
  void wait() {
    if (fence->GetCompletedValue() >= value) return;
    HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CHECK(fence->SetEventOnCompletion(value, e));
    if (WaitForSingleObject(e, 20000) != WAIT_OBJECT_0) printf("FAILED: the GPU did not finish\n"), fail();
    CloseHandle(e);
  }
};
// What engines derive from a camera, none of it a plain projection or transform: the view-projection both ways
// round, its inverse, the side planes both ways round, the eye. In 512 bytes.
void culling(float* out, const float* m) {
  double vp[4][4]{}, a[4][8]{};
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j)
      for (int k = 0; k < 4; ++k) vp[i][j] += double(m[i * 4 + k]) * m[16 + k * 4 + j];
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) a[i][j] = vp[i][j], a[i][j + 4] = i == j;
  for (int c = 0; c < 4; ++c) {
    int best = c;
    for (int i = c; i < 4; ++i)
      if (fabs(a[i][c]) > fabs(a[best][c])) best = i;
    for (int j = 0; j < 8; ++j) std::swap(a[c][j], a[best][j]);
    for (int j = 7; j >= 0; --j) a[c][j] /= a[c][c];
    for (int i = 0; i < 4; ++i)
      if (i != c)
        for (int j = 7; j >= 0; --j) a[i][j] -= a[i][c] * a[c][j];
  }
  memset(out, 0, 512);
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j)
      out[i * 4 + j] = float(vp[i][j]), out[16 + j * 4 + i] = float(vp[i][j]), out[32 + i * 4 + j] = float(a[i][j + 4]);
  for (int n = 0; n < 4; ++n) {
    double p[4], length = 0;
    for (int i = 0; i < 4; ++i) p[i] = vp[i][3] + (n & 1 ? -1 : 1) * vp[i][n / 2];
    for (int i = 0; i < 3; ++i) length += p[i] * p[i];
    for (int i = 0; i < 4; ++i) out[48 + n * 4 + i] = out[68 + i * 4 + n] = float(p[i] / sqrt(length));
  }
  for (int i = 0; i < 3; ++i) out[64 + i] = -(m[12] * m[i * 4] + m[13] * m[i * 4 + 1] + m[14] * m[i * 4 + 2]);
}
// Row vectors, camera turned by `yaw` and moved by `x`: known values for the probe to find.
void camera(float* m, float yaw, float x, float fov) {
  const float c = std::cos(yaw), s = std::sin(yaw), f = 1 / std::tan(fov / 2);
  const float view[16] = {c, 0, s, 0, 0, 1, 0, 0, -s, 0, c, 0, x, 0, 0, 1};
  const float proj[16] = {f * H / W, 0, 0, 0, 0, f, 0, 0, .001f, -.002f, 0, 1, 0, 0, .1f, 0};
  memcpy(m, view, 64), memcpy(m + 16, proj, 64);
}
// Calls a stand-in for NVIDIA's Streamline the way a game does, with known values, and checks that the
// calls arrive and return unchanged.
struct Streamline {
  HMODULE module = LoadLibraryW(L"sl.interposer.dll");
  template <class F>
  F* get(const char* name) {
    auto* f = module ? reinterpret_cast<F*>(GetProcAddress(module, name)) : nullptr;
    if (!f) printf("FAILED: no %s in the stand-in\n", name), fail();
    return f;
  }
  sl::SetConstants* constants = get<sl::SetConstants>("slSetConstants");
  sl::SetTag* tag = get<sl::SetTag>("slSetTag");
  sl::SetTagForFrame* tag_frame = get<sl::SetTagForFrame>("slSetTagForFrame");
  sl::Evaluate* evaluate = get<sl::Evaluate>("slEvaluateFeature");
  unsigned (*calls)(const void**) = get<unsigned(const void**)>("standin_calls");
  unsigned expected{};
  void arrived(const char* what, int result, int wanted, std::vector<const void*> arguments) {
    const void* seen[5]{};
    const bool counted = calls(seen) == ++expected;
    arguments.resize(5);
    if (!counted || result != wanted || memcmp(seen, arguments.data(), sizeof(seen)))
      printf("FAILED: %s was not passed on unchanged\n", what), fail();
  }
  static const void* number(size_t n) { return reinterpret_cast<const void*>(n); }
  void frame(ID3D12Resource* color, ID3D12GraphicsCommandList* list, UINT index) {
    int frames[2]{};
    auto* token = reinterpret_cast<const sl::Token*>(&frames[index % 2]);
    for (uint32_t eye = 0; eye < 2; ++eye) {
      sl::Viewport view{{nullptr, sl::Viewport::id, 1}, eye + 7};
      sl::Constants c{};
      c.type = sl::Constants::id, c.version = 2;
      for (int i = 0; i < 16; ++i) c.view_to_clip[i] = float(i) + eye * 100;
      c.jitter[0] = .25f, c.jitter[1] = -.125f, c.position[0] = eye ? .5f : -.5f, c.fov = .9f, c.depth_inverted = 1;
      arrived("slSetConstants", constants(&c, token, &view), 101, {&c, token, &view});
      sl::Resource r{};
      r.type = sl::Resource::id, r.version = 1, r.native = color, r.state = 4;
      const sl::Tag tags[2] = {{{nullptr, sl::Tag::id, 1}, &r, 3, 0, {0, 0, W, H}},
                               {{nullptr, sl::Tag::id, 1}, nullptr, 2, 1, {}}};
      arrived("slSetTagForFrame", tag_frame(token, &view, tags, 2, list), 0, {token, &view, tags, number(2), list});
      const sl::Base odd{nullptr, {0xabcdef01}, 9};
      const sl::Base* inputs[] = {&view, &tags[0], &odd};
      arrived("slEvaluateFeature", evaluate(0, token, inputs, 3, list), 0, {number(0), token, inputs, number(3), list});
    }
    // The older call, no list, and a structure the probe doesn't know.
    sl::Viewport view{{nullptr, sl::Viewport::id, 1}, 7};
    const sl::Tag strange{{nullptr, {0x12345678}, 3}, nullptr, 0, 0, {}};
    arrived("slSetTag", tag(&view, &strange, 1, nullptr), 102, {&view, &strange, number(1), nullptr});
    arrived("slSetConstants", constants(nullptr, token, &view), 101, {nullptr, token, &view});
  }
};
}  // namespace

int main(int argc, char** argv) {
  // picture file, frames (every 40th shows the same), how often the compute pass is repeated: a known amount of work
  const UINT frames = argc > 2 ? UINT(atoi(argv[2])) : 40, repeats = argc > 3 ? UINT(atoi(argv[3])) : 1;
  Streamline streamline;  // the runner puts a stand-in there: the probe has to notice it
  ComPtr<ID3D12Device> dev;
  CHECK(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)));
  ComPtr<ID3D12CommandQueue> queue, async;
  D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));
  qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  CHECK(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&async)));

  WNDCLASSW wc{};
  wc.lpfnWndProc = DefWindowProcW, wc.hInstance = GetModuleHandleW(nullptr), wc.lpszClassName = L"probe-test";
  RegisterClassW(&wc);
  HWND window =
      CreateWindowW(wc.lpszClassName, L"probe-test", WS_POPUP, 0, 0, W, H, nullptr, nullptr, wc.hInstance, nullptr);
  ComPtr<IDXGIFactory2> factory;
  CHECK(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
  for (UINT i = 0;; ++i) {
    ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(factory->EnumAdapters1(i, &adapter))) break;
    DXGI_ADAPTER_DESC1 desc{};
    adapter->GetDesc1(&desc);
    const auto luid = dev->GetAdapterLuid();
    if (!memcmp(&desc.AdapterLuid, &luid, sizeof(luid))) printf("GPU %ls (vendor %04x)\n", desc.Description, desc.VendorId);
  }
  DXGI_SWAP_CHAIN_DESC1 sd{};
  sd.Width = W, sd.Height = H, sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM, sd.SampleDesc.Count = 1;
  sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, sd.BufferCount = 3, sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  ComPtr<IDXGISwapChain1> chain1;
  ComPtr<IDXGISwapChain3> chain;
  CHECK(factory->CreateSwapChainForHwnd(queue.Get(), window, &sd, nullptr, nullptr, &chain1));
  CHECK(chain1.As(&chain));

  // Root signature: camera as a root CBV in space1, constants, one table of SRVs, one of a UAV and
  // the culling constants in space4 (bound, not read by the shader).
  D3D12_DESCRIPTOR_RANGE srvs{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0},
      uavs[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 4, 1}};
  D3D12_ROOT_PARAMETER rp[4]{};
  rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV, rp[0].Descriptor = {0, 1};
  rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, rp[1].Constants = {1, 0, 2};
  rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, rp[2].DescriptorTable = {1, &srvs};
  rp[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, rp[3].DescriptorTable = {2, uavs};
  D3D12_STATIC_SAMPLER_DESC sampler{};
  sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  D3D12_ROOT_SIGNATURE_DESC rsd{4, rp, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ComPtr<ID3DBlob> blob;
  CHECK(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
  ComPtr<ID3D12RootSignature> root;
  CHECK(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));

  auto vs = compile("vs", "vs_5_1"), ps = compile("ps", "ps_5_1"), cs = compile("cs", "cs_5_1");
  D3D12_GRAPHICS_PIPELINE_STATE_DESC gd{};
  gd.pRootSignature = root.Get();
  gd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()}, gd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
  gd.BlendState.RenderTarget[0].RenderTargetWriteMask = 15;
  gd.SampleMask = ~0u, gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE, gd.RasterizerState.DepthClipEnable = TRUE;
  gd.DepthStencilState.DepthEnable = TRUE, gd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
  gd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
  gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  gd.NumRenderTargets = 1, gd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM, gd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
  gd.SampleDesc.Count = 1;
  ComPtr<ID3D12PipelineState> draw, fill;
  CHECK(dev->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&draw)));
  struct {
    Sub<ID3D12RootSignature*, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE> root;
    Sub<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS> cs;
  } stream;
  stream.root.value = root.Get(), stream.cs.value = {cs->GetBufferPointer(), cs->GetBufferSize()};
  D3D12_PIPELINE_STATE_STREAM_DESC streamed{sizeof(stream), &stream};
  ComPtr<ID3D12Device2> dev2;
  CHECK(dev.As(&dev2));
  CHECK(dev2->CreatePipelineState(&streamed, IID_PPV_ARGS(&fill)));

  // Resources: a placed image the compute queue writes, a committed colour and depth target, buffers.
  auto image_desc = texture(64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  D3D12_HEAP_DESC hd{1 << 20, {D3D12_HEAP_TYPE_DEFAULT}, 0, D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES};
  ComPtr<ID3D12Heap> heap;
  CHECK(dev->CreateHeap(&hd, IID_PPV_ARGS(&heap)));
  ComPtr<ID3D12Resource> image;
  CHECK(dev->CreatePlacedResource(heap.Get(), 65536, &image_desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                  IID_PPV_ARGS(&image)));
  auto color = committed(dev.Get(), D3D12_HEAP_TYPE_DEFAULT,
                         texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET),
                         D3D12_RESOURCE_STATE_COPY_SOURCE);
  auto depth = committed(dev.Get(), D3D12_HEAP_TYPE_DEFAULT,
                         texture(W, H, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL),
                         D3D12_RESOURCE_STATE_DEPTH_WRITE);
  auto upload = committed(dev.Get(), D3D12_HEAP_TYPE_UPLOAD, buffer(65536), D3D12_RESOURCE_STATE_GENERIC_READ);
  char* mapped{};
  CHECK(upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped)));
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT print{};
  UINT64 total{};
  auto color_desc = color->GetDesc();
  dev->GetCopyableFootprints(&color_desc, 0, 1, 0, &print, nullptr, nullptr, &total);
  auto readback = committed(dev.Get(), D3D12_HEAP_TYPE_READBACK, buffer(total), D3D12_RESOURCE_STATE_COPY_DEST);
  ComPtr<ID3D12Resource> reserved;
  auto tiled = buffer(1 << 20);
  CHECK(dev->CreateReservedResource(&tiled, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&reserved)));

  // Views are written to a CPU heap and copied into the visible one each frame, as Anvil does.
  auto descriptors = [&](D3D12_DESCRIPTOR_HEAP_TYPE type, UINT n, bool visible) {
    D3D12_DESCRIPTOR_HEAP_DESC d{
        type, n, visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
    ComPtr<ID3D12DescriptorHeap> h;
    CHECK(dev->CreateDescriptorHeap(&d, IID_PPV_ARGS(&h)));
    return h;
  };
  auto staging = descriptors(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, false);
  auto visible = descriptors(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, main_views + in_flight * workers * draws * 2, true);
  auto rtvs = descriptors(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
  auto dsvs = descriptors(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, false);
  const UINT step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  auto cpu = staging->GetCPUDescriptorHandleForHeapStart();
  // PROBE_HEAPS=N: the views lie in a large heap, behind the start of a depth view's heap that is among the large one's handles. With vkd3d-proton that
  // happens by chance, with small heaps beside larger ones; each N tries it with others. No more than 14 large ones: each takes 120 MB on lavapipe.
  static std::vector<ComPtr<ID3D12DescriptorHeap>> large, small;
  const int with = getenv("PROBE_HEAPS") ? atoi(getenv("PROBE_HEAPS")) : 0;
  for (int i = 0; with && i < 14 * 9; ++i) {
    if (i % 9 == 0) large.push_back(descriptors(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64u << (i / 9 * with + with - 1) % 7, false));
    small.push_back(descriptors(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1u << i % (3 + with), false));
    const auto at = small.back()->GetCPUDescriptorHandleForHeapStart().ptr;
    const auto over = std::find_if(large.begin(), large.end(), [&](auto& h) {
      return at - h->GetCPUDescriptorHandleForHeapStart().ptr < (UINT64(h->GetDesc().NumDescriptors) - 1 - staging->GetDesc().NumDescriptors) * step;
    });
    if (over == large.end()) continue;
    const auto start = (*over)->GetCPUDescriptorHandleForHeapStart().ptr;
    cpu.ptr = start + ((at - start) / step + 1) * step;
    printf("other heap: a depth view's handle lies among its %u handles, found with %d heaps\n", (*over)->GetDesc().NumDescriptors, i + 1);
    break;
  }
  dev->CreateShaderResourceView(image.Get(), nullptr, cpu);
  D3D12_SHADER_RESOURCE_VIEW_DESC offsets{};
  offsets.Format = DXGI_FORMAT_R32G32B32A32_FLOAT, offsets.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  offsets.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, offsets.Buffer.FirstElement = 1024;
  offsets.Buffer.NumElements = 16;
  dev->CreateShaderResourceView(upload.Get(), &offsets, {cpu.ptr + step});
  dev->CreateUnorderedAccessView(image.Get(), nullptr, nullptr, {cpu.ptr + 2 * step});
  const auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart(), dsv = dsvs->GetCPUDescriptorHandleForHeapStart();
  dev->CreateRenderTargetView(color.Get(), nullptr, rtv);
  dev->CreateDepthStencilView(depth.Get(), nullptr, dsv);

  // Upload memory: two cameras per frame, then indirect arguments, a triangle and the instance offsets.
  const D3D12_DRAW_ARGUMENTS args{4, 3, 0, 0};
  memcpy(mapped + 8192, &args, sizeof(args));
  const float triangle[9] = {0, 0, 0, 1, 0, 0, 0, 1, 0};
  memcpy(mapped + 12288, triangle, sizeof(triangle));
  for (int i = 0; i < 16; ++i) {
    const float o[4] = {i * .7f - .7f, i * .3f, 0, 0};
    memcpy(mapped + 16384 + i * 16, o, 16);
  }
  D3D12_INDIRECT_ARGUMENT_DESC ad{};
  ad.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
  D3D12_COMMAND_SIGNATURE_DESC csd{sizeof(D3D12_DRAW_ARGUMENTS), 1, &ad, 0};
  ComPtr<ID3D12CommandSignature> signature;
  CHECK(dev->CreateCommandSignature(&csd, nullptr, IID_PPV_ARGS(&signature)));

  ComPtr<ID3D12CommandAllocator> allocators[in_flight][2];
  ComPtr<ID3D12GraphicsCommandList> list, compute;
  for (auto& a : allocators) {
    CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a[0])));
    CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&a[1])));
  }
  CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[0][0].Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());
  ComPtr<ID3D12Device4> dev4;
  CHECK(dev.As(&dev4));
  CHECK(dev4->CreateCommandList1(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, D3D12_COMMAND_LIST_FLAG_NONE, IID_PPV_ARGS(&compute)));

  // Newer calls, each only where the runtime has them. The runner checks the ones printed here.
  ComPtr<ID3D12Device5> dev5;
  ComPtr<ID3D12GraphicsCommandList4> list4;
  ComPtr<ID3D12GraphicsCommandList7> list7;
  list.As(&list4), list.As(&list7);
  D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5{};
  D3D12_FEATURE_DATA_D3D12_OPTIONS12 o12{};
  dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof(o5));
  dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &o12, sizeof(o12));
  const bool rays = o5.RaytracingTier && list4 && SUCCEEDED(dev.As(&dev5));
  const bool barriers = o12.EnhancedBarriersSupported && list7;
  printf("raytracing %d enhanced-barriers %d render-pass %d\n", rays, barriers, list4 != nullptr);
  D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
  geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT, geometry.Triangles.VertexCount = 3;
  geometry.Triangles.VertexBuffer = {upload->GetGPUVirtualAddress() + 12288, 12};
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
  build.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
  build.Inputs.NumDescs = 1, build.Inputs.pGeometryDescs = &geometry;
  ComPtr<ID3D12Resource> accel, scratch;
  if (rays) {
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
    dev5->GetRaytracingAccelerationStructurePrebuildInfo(&build.Inputs, &info);
    accel = committed(dev.Get(), D3D12_HEAP_TYPE_DEFAULT,
                      buffer(info.ResultDataMaxSizeInBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
                      D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
    scratch = committed(dev.Get(), D3D12_HEAP_TYPE_DEFAULT,
                        buffer(info.ScratchDataSizeInBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
                        D3D12_RESOURCE_STATE_COMMON);
    build.DestAccelerationStructureData = accel->GetGPUVirtualAddress();
    build.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
  }

  // The recording threads' own lists, a query heap and a buffer they write to.
  ComPtr<ID3D12CommandAllocator> worker_allocators[in_flight][workers];
  ComPtr<ID3D12GraphicsCommandList> worker_lists[workers];
  for (UINT i = 0; i < workers; ++i) {
    for (auto& slot : worker_allocators)
      CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot[i])));
    CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, worker_allocators[0][i].Get(), nullptr,
                                 IID_PPV_ARGS(&worker_lists[i])));
    CHECK(worker_lists[i]->Close());
  }
  D3D12_QUERY_HEAP_DESC qhd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, workers};
  ComPtr<ID3D12QueryHeap> queries;
  CHECK(dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&queries)));
  auto results = committed(dev.Get(), D3D12_HEAP_TYPE_DEFAULT, buffer(4096, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
                           D3D12_RESOURCE_STATE_COPY_DEST);
  const USHORT indices[6] = {0, 1, 2, 2, 1, 3};
  memcpy(mapped + 20480, indices, sizeof(indices));
  auto work = [&](UINT i, UINT slot) {
    auto* l = worker_lists[i].Get();
    CHECK(worker_allocators[slot][i]->Reset());
    CHECK(l->Reset(worker_allocators[slot][i].Get(), draw.Get()));
    l->SetMarker(1, "worker", 7);
    ID3D12DescriptorHeap* heaps[] = {visible.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetGraphicsRootSignature(root.Get());
    if (i == 0) {
      const auto begin = change(color.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
      l->ResourceBarrier(1, &begin);
    }
    l->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    const D3D12_VIEWPORT vp{0, 0, W, H, 0, 1};
    const D3D12_RECT nothing{};
    l->RSSetViewports(1, &vp);
    l->RSSetScissorRects(1, &nothing);
    l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const D3D12_INDEX_BUFFER_VIEW ib{upload->GetGPUVirtualAddress() + 20480, 12, DXGI_FORMAT_R16_UINT};
    l->IASetIndexBuffer(&ib);
    l->IASetVertexBuffers(0, 1, nullptr);
    l->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    l->SetGraphicsRootConstantBufferView(0, upload->GetGPUVirtualAddress() + slot * 512);
    for (UINT d = 0; d < draws; ++d) {
      const UINT at = main_views + ((slot * workers + i) * draws + d) * 2;
      const D3D12_CPU_DESCRIPTOR_HANDLE to{visible->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(at) * step};
      const D3D12_CPU_DESCRIPTOR_HANDLE from[2] = {cpu, {cpu.ptr + step}};
      const UINT two = 2;
      dev->CopyDescriptors(1, &to, &two, 2, from, nullptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      l->SetGraphicsRootDescriptorTable(2, {visible->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(at) * step});
      l->SetGraphicsRoot32BitConstant(1, d, 1);
      l->DrawIndexedInstanced(6, 1, 0, 0, 0);
    }
    l->EndQuery(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i);
    if (i == 0) {
      l->CopyBufferRegion(results.Get(), 1024, upload.Get(), 8192, 16);
      l->ResolveQueryData(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 1, results.Get(), 0);
      ComPtr<ID3D12GraphicsCommandList2> l2;
      if (SUCCEEDED(l->QueryInterface(IID_PPV_ARGS(&l2)))) {
        const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER value{results->GetGPUVirtualAddress() + 2048, 7};
        l2->WriteBufferImmediate(1, &value, nullptr);
      }
    }
    if (i == workers - 1) {
      const auto end = change(color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
      l->ResourceBarrier(1, &end);
    }
    CHECK(l->Close());
  };

  Fence done[in_flight], between;
  for (auto& f : done) CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f.fence)));
  CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&between.fence)));
  LARGE_INTEGER t0, t1, hz;
  QueryPerformanceFrequency(&hz), QueryPerformanceCounter(&t0);
  for (UINT frame = 0; frame < frames; ++frame) {
    const UINT slot = frame % in_flight;
    done[slot].wait();
    const UINT base = (frame % 32) * 4;
    dev->CopyDescriptorsSimple(3, {visible->GetCPUDescriptorHandleForHeapStart().ptr + base * step}, cpu,
                               D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const auto gpu = visible->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(base) * step;

    float seen[36], derived[128];
    camera(seen, .3f, 6030.25f, 1.f);
    culling(derived, seen);
    memcpy(mapped + 24576 + slot * 512, derived, sizeof(derived));
    const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{upload->GetGPUVirtualAddress() + 24576 + slot * 512, 512};
    dev->CreateConstantBufferView(&cbv, {visible->GetCPUDescriptorHandleForHeapStart().ptr + (base + 3) * step});

    CHECK(allocators[slot][1]->Reset());
    CHECK(compute->Reset(allocators[slot][1].Get(), fill.Get()));
    ID3D12DescriptorHeap* heaps[] = {visible.Get()};
    compute->SetDescriptorHeaps(1, heaps);
    compute->SetComputeRootSignature(root.Get());
    compute->SetComputeRootDescriptorTable(3, {gpu + 2 * step});
    auto barrier = change(image.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    compute->ResourceBarrier(1, &barrier);
    for (UINT i = 0; i < repeats; ++i) {
      compute->Dispatch(8, 8, 1);
      D3D12_RESOURCE_BARRIER wait{D3D12_RESOURCE_BARRIER_TYPE_UAV};
      wait.UAV.pResource = image.Get();
      if (i + 1 < repeats) compute->ResourceBarrier(1, &wait);
    }
    barrier = change(image.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    compute->ResourceBarrier(1, &barrier);
    CHECK(compute->Close());
    ID3D12CommandList* c[] = {compute.Get()};
    const auto& before = done[(frame + in_flight - 1) % in_flight];  // the last frame still reads the image
    CHECK(async->Wait(before.fence.Get(), before.value));
    async->ExecuteCommandLists(1, c);
    CHECK(async->Signal(between.fence.Get(), ++between.value));
    CHECK(queue->Wait(between.fence.Get(), between.value));

    CHECK(allocators[slot][0]->Reset());
    CHECK(list->Reset(allocators[slot][0].Get(), nullptr));
    list->BeginEvent(1, "scene", 6);
    D3D12_RESOURCE_BARRIER built{D3D12_RESOURCE_BARRIER_TYPE_UAV};  // the last frame's build, into the same memory
    if (rays) list->ResourceBarrier(1, &built), list4->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
    barrier = change(color.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    list->ResourceBarrier(1, &barrier);
    const float clear[4] = {.1f, .2f, .3f, 1};
    list->ClearRenderTargetView(rtv, clear, 0, nullptr);
    list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0, 0, 0, nullptr);
    list->SetDescriptorHeaps(1, heaps);
    list->SetGraphicsRootSignature(root.Get());
    list->SetPipelineState(draw.Get());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    list->SetGraphicsRootDescriptorTable(2, {gpu});
    const float shift[2] = {(frame % 40) * .01f, 0};
    list->SetGraphicsRoot32BitConstants(1, 2, shift, 0);
    for (UINT eye = 0; eye < 2; ++eye) {
      float m[36];
      camera(m, eye ? .2f : -.1f, eye ? .5f : -.5f, eye ? 1.1f : .9f);
      const float tint[4] = {1, eye ? .5f : 1, 1, 1};
      memcpy(m + 32, tint, 16);
      const UINT at = (slot * 2 + eye) * 256;
      memcpy(mapped + at, m, sizeof(m));
      const D3D12_VIEWPORT vp{eye * W / 2.f, 0, W / 2.f, H, 0, 1};
      const D3D12_RECT rect{LONG(eye * W / 2), 0, LONG((eye + 1) * W / 2), H};
      list->RSSetViewports(1, &vp);
      list->RSSetScissorRects(1, &rect);
      list->SetGraphicsRootConstantBufferView(0, upload->GetGPUVirtualAddress() + at);
      if (eye && list4) {
        D3D12_RENDER_PASS_RENDER_TARGET_DESC rt{rtv};
        rt.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
        rt.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
        D3D12_RENDER_PASS_DEPTH_STENCIL_DESC ds{dsv};
        ds.DepthBeginningAccess = rt.BeginningAccess, ds.DepthEndingAccess = rt.EndingAccess;
        ds.StencilBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS;
        ds.StencilEndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS;
        list4->BeginRenderPass(1, &rt, &ds, D3D12_RENDER_PASS_FLAG_NONE);
        list->ExecuteIndirect(signature.Get(), 1, upload.Get(), 8192, nullptr, 0);
        list4->EndRenderPass();
      } else {
        list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
        list->DrawInstanced(4, 3, 0, 0);
      }
    }
    barrier = change(color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->ResourceBarrier(1, &barrier);
    if (barriers) {
      D3D12_GLOBAL_BARRIER all{D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_ACCESS_COMMON,
                               D3D12_BARRIER_ACCESS_COMMON};
      D3D12_BARRIER_GROUP group{D3D12_BARRIER_TYPE_GLOBAL, 1};
      group.pGlobalBarriers = &all;
      list7->Barrier(1, &group);
    }
    ComPtr<ID3D12Resource> back;
    CHECK(chain->GetBuffer(chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back)));
    barrier = change(back.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
    list->ResourceBarrier(1, &barrier);
    list->CopyResource(back.Get(), color.Get());
    barrier = change(back.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
    list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION to{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, from{color.Get()};
    to.PlacedFootprint = print;
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    streamline.frame(color.Get(), list.Get(), frame);
    list->EndEvent();
    CHECK(list->Close());
    ID3D12CommandList* l[] = {list.Get()};
    queue->ExecuteCommandLists(1, l);
    // The same targets again, clipped to nothing.
    {
      std::vector<std::thread> threads;
      for (UINT i = 0; i < workers; ++i) threads.emplace_back(work, i, slot);
      for (auto& t : threads) t.join();
    }
    ID3D12CommandList* batch[workers];
    for (UINT i = 0; i < workers; ++i) batch[i] = worker_lists[i].Get();
    queue->ExecuteCommandLists(workers, batch);
    CHECK(chain->Present(0, 0));
    CHECK(queue->Signal(done[slot].fence.Get(), ++done[slot].value));
  }
  for (auto& f : done) f.wait();
  QueryPerformanceCounter(&t1);
  CHECK(dev->GetDeviceRemovedReason());

  unsigned char* pixels{};
  CHECK(readback->Map(0, nullptr, reinterpret_cast<void**>(&pixels)));
  unsigned long long hash = 1469598103934665603ull;
  UINT drawn[2]{};  // pixels of each view that aren't the clear colour
  FILE* image_file = argc > 1 ? fopen(argv[1], "wb") : nullptr;
  if (image_file) fprintf(image_file, "P6 %u %u 255\n", W, H);
  for (UINT y = 0; y < H; ++y)
    for (UINT x = 0; x < W; ++x) {
      const auto* p = pixels + y * print.Footprint.RowPitch + x * 4;
      for (int i = 0; i < 4; ++i) hash = (hash ^ p[i]) * 1099511628211ull;
      const bool clear = abs(p[0] - 26) < 2 && abs(p[1] - 51) < 2 && abs(p[2] - 77) < 2;
      drawn[x >= W / 2] += !clear;
      if (image_file) fwrite(p, 1, 3, image_file);
    }
  if (image_file) fclose(image_file);
  printf("picture %016llx drawn %u and %u of %u, %u frames in %.1f ms\n", hash, drawn[0], drawn[1], W * H / 2, frames,
         double(t1.QuadPart - t0.QuadPart) * 1000 / double(hz.QuadPart));
  fflush(stdout);
  printf("streamline %u calls\n", streamline.expected);
  fflush(stdout);
  // Both views show something, and neither is all quad: a wrong matrix or an empty frame fails here.
  for (auto n : drawn)
    if (n < 1000 || n > W * H / 2 - 1000) return printf("FAILED: a view is empty or full\n"), 1;
  return 0;
}

// Checks the sideways move (src/ports/anvil12_shift.cpp) without a game: writes constant blocks shaped like
// Resynced's, lets the GPU copy out what it reads, and compares that with blocks made for a camera that really
// stands there.
//   anvil12-view-test DISTANCE [SECOND [MOTION [near]]]    the distance the DLL was set to; SECOND is set live, without
//                                                          the group cull and with the group unnamed
//   MOTION: walk (and turn), spot (turn fast without moving), slow (stand still, then present slowly: the move must end by
//   itself), long (one dispatch takes over a second: the marks must name it), or millimetres a frame. near: close to the world's origin.
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "anvil12_scene.h"
#include "ports/anvil12_camera.h"
#include "ports/anvil12_streamline_types.h"

using Microsoft::WRL::ComPtr;
namespace {
// Ends at once: exit() or a return would release what the GPU may still be using, which can hang it.
[[noreturn]] void fail() {
  fflush(stdout);
  TerminateProcess(GetCurrentProcess(), 1);
  abort();
}
#define CHECK(x)                                                                                       \
  do {                                                                                                 \
    const HRESULT hr_ = (x);                                                                           \
    if (FAILED(hr_)) printf("FAILED 0x%08lx line %d: %s\n", hr_, __LINE__, #x), fail();                 \
  } while (0)
constexpr UINT frames = 200, turn_ends = 40, live_at = 96, live_by = 140, slow_from = 170, long_at = 80, left_at = 50;
  UINT rounds = 0;  // of the long work
constexpr UINT unbound_from = 60, unbound_to = 150;  // the still block isn't used in between
constexpr UINT cull_size = 1280, still_size = 512;  // bytes
const char shader[] = R"(
cbuffer Scene : register(b0, space1) { float4 scene[336]; };
cbuffer Cull : register(b0, space4) { float4 cull[80]; };
cbuffer Still : register(b0, space5) { float4 still[32]; };
cbuffer What : register(b1) { uint what, first; };
RWStructuredBuffer<float4> output : register(u0);
#ifdef BURN  // keeps the GPU busy
[numthreads(1, 1, 1)] void main() {
  uint x = first + 1;
  [loop] for (uint i = 0; i < first; ++i) x ^= x << 13, x ^= x >> 17, x ^= x << 5;
  if (!x) output[0] = 0;
}
#elif defined(STRAY)  // reads the slot of the culling constants, but isn't in the list
[numthreads(1, 1, 1)] void main(uint3 id : SV_DispatchThreadID) { output[first + id.x] = cull[id.x]; }
#else
[numthreads(1, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
  // Not ?:, which reads all three: a root constant buffer has no bounds, and a read outside its memory stops the GPU.
  float4 row = 0;
  [branch] if (what == 0) row = scene[id.x];
  else [branch] if (what == 1) row = cull[id.x];
  else row = still[id.x];
  output[first + id.x] = row;
}
#endif
)";

Camera light(const Frame& f) { return {.7, -.9, {f.now.eye[0] - 80, f.now.eye[1] + 40, 120}}; }
Out shadow(const Frame& f) {  // a sun shadow map's: its own view, an orthographic lens, the main camera's data beside it
  Out o = scene(f, 0);
  o.put(64, light(f).to_world()), o.put(256, light(f).to_view());
  o.put(448, M{{{.02, 0, 0, 0}, {0, .02, 0, 0}, {0, 0, .001, .5}, {0, 0, 0, 1}}});
  return o;
}
Out cull(const Frame& f, double s) {
  const M view = f.now.beside(s).to_view(), vp = lens(fx, fy, f.jx, f.jy) * view;
  Out o(cull_size);
  o.put(0, view), o.put(64, lens(fx, fy, f.jx, f.jy));
  M planes;
  for (int n = 0; n < 4; ++n) {
    double length = 0;
    for (int i = 0; i < 4; ++i) planes.m[n][i] = vp.m[3][i] + (n & 1 ? -1 : 1) * vp.m[n / 2][i];
    for (int i = 0; i < 3; ++i) length += planes.m[n][i] * planes.m[n][i];
    for (double& x : planes.m[n]) x /= std::sqrt(length);
  }
  o.put(128, planes), o.put(192, planes.turned()), o.put(256, vp.turned());
  // Side planes that aren't neighbours: near, left, far, right.
  M mixed;
  for (int i = 0; i < 4; ++i) mixed.m[0][i] = vp.m[3][i], mixed.m[1][i] = planes.m[0][i], mixed.m[2][i] = -vp.m[3][i], mixed.m[3][i] = planes.m[1][i];
  mixed.m[0][3] -= .1, mixed.m[2][3] += 5000;
  o.put(320, mixed);
  // Micropolygon culling: a record for each of several views, with a camera-relative matrix and the eye in a high and a low part.
  auto record = [&](size_t at, const Camera& unmoved, double by, double step) {
    const M turn = unmoved.rotation().turned();
    o.put(at, lens(fx, fy, f.jx, f.jy) * turn);
    double high[3], low[3];
    const auto moved = unmoved.beside(by);
    for (int i = 0; i < 3; ++i) {
      const double coarse = step ? std::round(unmoved.eye[i] / step) * step : double(float(unmoved.eye[i]));
      low[i] = unmoved.eye[i] - coarse, high[i] = coarse + moved.eye[i] - unmoved.eye[i];
    }
    const double size[3] = {1280, 720, 1. / 1280};
    o.put(at + 64, high, 1, 0), o.put(at + 80, low, 1, 0), o.put(at + 96, size, 1, 1. / 720);
  };
  record(384, f.now, s, 0);
  record(496, light(f), 0, 0);
  record(608, f.now, s, 8);
  return o;
}
Out still(const Frame& f, double s) {
  Out o(still_size);
  o.put(0, f.now.beside(s).to_view()), o.put(128, f.now.beside(s).eye, 1, 1);
  return o;
}
// The largest difference, in units of what 32 bits can hold at the size of the numbers involved.
// What the list lets move: all but row 10, the third of four planes in a row.
std::vector<float> cull_moved(const Frame& f, double s) {
  auto v = cull(f, s).v;
  const auto still = cull(f, 0).v;
  std::copy_n(still.begin() + 40, 4, v.begin() + 40);
  return v;
}
bool equal(const char* what, UINT frame, const float* got, const std::vector<float>& want, bool exact) {
  for (size_t i = 0; i < want.size(); ++i) {
    const double allowed = exact ? 0 : 2e-3 + 4e-7 * std::abs(want[i]);
    if (std::abs(double(got[i]) - want[i]) > allowed) {
      printf("FAILED: frame %u, %s byte %zu: the GPU read %.7g, expected %.7g\n", frame, what, i * 4, got[i], want[i]);
      return false;
    }
  }
  return true;
}
}  // namespace

int main(int argc, char** argv) {
  const double first = argc > 1 ? atof(argv[1]) : 0, second = argc > 2 ? atof(argv[2]) : first;
  const std::string motion = argc > 3 ? argv[3] : "walk";
  {  // whole numbers, not-a-numbers and far too large steps are no coordinates
    using anvil12::camera::plausible;
    const auto whole = [](uint32_t n) { return std::bit_cast<float>(n); };
    if (!plausible(-6267.8f, -6267.3f, .5) || !plausible(0, .5f, .5) || !plausible(100, -900, .5) || plausible(whole(128), .5f, .5) ||
        plausible(.5f, whole(7), .5) || plausible(1, NAN, .5) || plausible(INFINITY, INFINITY, .5) || plausible(1, 1e9f, .5) || plausible(1, 2, 0))
      printf("FAILED: what counts as a coordinate\n"), fail();
  }
  ComPtr<ID3D12Device> dev;
  CHECK(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)));
  ComPtr<ID3D12CommandQueue> queue;
  D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));
  WNDCLASSW wc{};
  wc.lpfnWndProc = DefWindowProcW, wc.hInstance = GetModuleHandleW(nullptr), wc.lpszClassName = L"view-test";
  RegisterClassW(&wc);
  HWND window = CreateWindowW(L"view-test", L"view-test", WS_POPUP, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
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
  sd.Width = sd.Height = 64, sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM, sd.SampleDesc.Count = 1;
  sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, sd.BufferCount = 2, sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  ComPtr<IDXGISwapChain1> chain;
  CHECK(factory->CreateSwapChainForHwnd(queue.Get(), window, &sd, nullptr, nullptr, &chain));

  const D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 1, 0},
                                            {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 4, 1}};
  D3D12_ROOT_PARAMETER rp[4]{};
  rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, rp[0].DescriptorTable = {2, ranges};
  rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV, rp[1].Descriptor = {0, 5};
  rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, rp[2].Constants = {1, 0, 2};
  rp[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  const D3D12_ROOT_SIGNATURE_DESC rsd{4, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ComPtr<ID3DBlob> blob, code, errors;
  CHECK(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
  ComPtr<ID3D12RootSignature> root;
  CHECK(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
  auto compile = reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(LoadLibraryW(L"d3dcompiler_47.dll"), "D3DCompile"));
  ComPtr<ID3D12PipelineState> pipeline, stray, burn;
  std::string digest;
  for (ComPtr<ID3D12PipelineState>* made : {std::addressof(burn), std::addressof(stray), std::addressof(pipeline)}) {
    const D3D_SHADER_MACRO macros[] = {{made == std::addressof(burn) ? "BURN" : "STRAY", "1"}, {}};
    if (FAILED(compile(shader, sizeof(shader) - 1, "test", made != std::addressof(pipeline) ? macros : nullptr, nullptr, "main", "cs_5_1", 0, 0,
                       &code, &errors)))
      return printf("FAILED shader: %s\n", errors ? static_cast<char*>(errors->GetBufferPointer()) : "?"), 1;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root.Get(), pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    CHECK(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(made->GetAddressOf())));
    digest.clear();
    for (int i = 0; i < 16; ++i) {
      char two[3];
      sprintf(two, "%02x", static_cast<const unsigned char*>(code->GetBufferPointer())[4 + i]);
      digest += two;
    }
    if (made == std::addressof(burn) && argc > 3 && !strcmp(argv[3], "long")) printf("long work: %s\n", digest.c_str());
  }

  {  // what tools/lab/view-rows would write for this program
    FILE* list = fopen("anvil12-rows.txt", "wb");
    if (!list) return printf("FAILED: can't write the list\n"), 1;
    fprintf(list, "* main 1 5376 4,8,16,32,36,44,57-60,64 *\n%s cull 4 1280 0-9,11-79 main\n%s still 5 512 0+8 main\n"
            "unnamed unnamed 4 1280 0-9,11-79 unnamed\n", digest.c_str(), digest.c_str());
    fclose(list);
  }

  auto buffer = [&](D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp{type};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, d.Width = size, d.Height = 1, d.DepthOrArraySize = 1, d.MipLevels = 1;
    d.SampleDesc.Count = 1, d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, d.Flags = flags;
    ComPtr<ID3D12Resource> r;
    CHECK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)));
    return r;
  };
  // A ring of upload memory, like the game's, that comes round to the same addresses every fourth frame.
  constexpr UINT slot_size = 16384, still_at = 4 * slot_size, idle_at = still_at + 8192;
  auto upload = buffer(D3D12_HEAP_TYPE_UPLOAD, idle_at + 8192, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto output = buffer(D3D12_HEAP_TYPE_DEFAULT, slot_size, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
  auto readback = buffer(D3D12_HEAP_TYPE_READBACK, slot_size, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
  char *mapped{}, *result{};
  CHECK(upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped)));
  CHECK(readback->Map(0, nullptr, reinterpret_cast<void**>(&result)));
  memset(mapped, 0, idle_at + 8192);
  const auto va = upload->GetGPUVirtualAddress();
  // A buffer of its own with a block that is moved. The program lets it go while our rows are still in it.
  auto leaving = buffer(D3D12_HEAP_TYPE_UPLOAD, 8192, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
  char* leaving_mapped{};
  CHECK(leaving->Map(0, nullptr, reinterpret_cast<void**>(&leaving_mapped)));

  D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 24, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ComPtr<ID3D12DescriptorHeap> visible;
  CHECK(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&visible)));
  const UINT step = dev->GetDescriptorHandleIncrementSize(hd.Type);
  ComPtr<ID3D12CommandAllocator> allocator, early_allocator;
  CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&early_allocator)));
  ComPtr<ID3D12GraphicsCommandList> list;
  CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());
  ComPtr<ID3D12GraphicsCommandList> early;
  CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, early_allocator.Get(), nullptr, IID_PPV_ARGS(&early)));
  CHECK(early->Close());
  namespace sl = anvil12::sl;
  HMODULE interposer = LoadLibraryW(L"sl.interposer.dll");
  auto* set_constants = interposer ? reinterpret_cast<sl::SetConstants*>(GetProcAddress(interposer, "slSetConstants")) : nullptr;
  if (!set_constants) return printf("FAILED: no stand-in for Streamline\n"), 1;
  ComPtr<ID3D12Fence> fence;
  CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
  HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

  // Lists of one frame can come after the next one's, and a frame can be submitted before the last is presented.
  Camera last{.107, -.035, {-6267.691, 2315.388, 2.973}};
  if (argc > 4) last.eye[0] = -267.691, last.eye[1] = 215.388;
  unsigned checked = 0;
  for (UINT frame = 0; frame < frames; ++frame) {
    Frame f{last, last, 1e-4 * (frame % 7) - 3e-4, 1e-3 * (frame % 5) - 2e-3, motion == "spot"};
    f.spot &= frame && frame < turn_ends;
    if (frame && frame < turn_ends) {
      if (motion == "walk")
        f.now.eye[0] += .08, f.now.eye[1] -= .03, f.now.yaw += .002;
      else if (motion == "spot")
        f.now.yaw += .05;
      else
        f.now.eye[0] += atof(motion.c_str()) / 1000;
    }
    last = f.now;
    {
      sl::Constants c{};
      c.type = sl::Constants::id, c.version = 2;
      const M axes = f.now.rotation();
      for (int i = 0; i < 3; ++i) c.position[i] = float(f.now.eye[i]), c.right[i] = float(axes.m[i][0]);
      sl::Viewport view{{nullptr, sl::Viewport::id, 1}, 0};
      set_constants(&c, nullptr, &view);
    }
    const UINT slot = frame % 4, at = slot * slot_size;
    // The game writes: the main view, a shadow view, the culling constants. The still block is written only once.
    const auto a = scene(f, 0), b = shadow(f), c = cull(f, 0);
    memcpy(mapped + at, a.v.data(), scene_size);
    memcpy(mapped + at + 5632, b.v.data(), scene_size);
    memcpy(mapped + at + 11264, c.v.data(), cull_size);
    memcpy(mapped + at + 12544, c.v.data(), cull_size);  // the same for the pipeline that isn't listed
    if (frame <= turn_ends) memcpy(mapped + still_at, still(f, 0).v.data(), still_size);
    const bool with_leaving = frame < left_at;
    if (with_leaving && frame <= turn_ends) memcpy(leaving_mapped, still(f, 0).v.data(), still_size);
    // Every frame waits for the GPU, so nothing reads it any more.
    if (frame == left_at) printf("let go of a buffer, %lu references left\n", leaving.Detach()->Release());
    const auto cpu = visible->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(slot) * 6 * step;
    const UINT64 where[6] = {va + at, va + at + 11264, va + at + 5632, va + at + 11264, va + at, va + at + 12544};
    for (UINT i = 0; i < 6; ++i) {
      const D3D12_CONSTANT_BUFFER_VIEW_DESC view{where[i], i & 1 ? cull_size : scene_size};
      dev->CreateConstantBufferView(&view, {cpu + SIZE_T(i) * step});
    }
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), pipeline.Get()));
    CHECK(early_allocator->Reset());
    CHECK(early->Reset(early_allocator.Get(), pipeline.Get()));
    ID3D12DescriptorHeap* heaps[] = {visible.Get()};
    const bool with_still = frame < unbound_from || frame >= unbound_to;
    for (auto* l : {early.Get(), list.Get()}) {
      l->SetDescriptorHeaps(1, heaps);
      l->SetComputeRootSignature(root.Get());
      // Never left unset: that would be address 0, and the shader names it.
      l->SetComputeRootConstantBufferView(1, va + (with_still && l == list.Get() ? still_at : idle_at));
      l->SetComputeRootUnorderedAccessView(3, output->GetGPUVirtualAddress());
    }
    const auto gpu = visible->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(slot) * 6 * step;
    auto copy = [&](ID3D12GraphicsCommandList* l, UINT table, UINT what, UINT to, UINT bytes) {
      l->SetComputeRootDescriptorTable(0, {gpu + UINT64(table) * step});
      const UINT values[2] = {what, to / 16};
      l->SetComputeRoot32BitConstants(2, 2, values, 0);
      l->Dispatch(bytes / 16, 1, 1);
    };
    // The culling and shadow passes are submitted before anything that reads the main view's block.
    copy(early.Get(), 2, 0, 5632, scene_size), copy(early.Get(), 2, 1, 11264, cull_size);
    CHECK(early->Close());
    copy(list.Get(), 0, 0, 0, scene_size);
    list->SetPipelineState(stray.Get());
    copy(list.Get(), 4, 1, 13312, cull_size);
    list->SetPipelineState(pipeline.Get());
    // Long work in the middle of a list: a short run first, to know how much takes 1.4 seconds.
    if (motion == "long" && (frame == long_at - 1 || frame == long_at)) {
      const UINT values[2] = {0, frame == long_at ? rounds : 2000000};
      list->SetPipelineState(burn.Get());
      list->SetComputeRoot32BitConstants(2, 2, values, 0);
      list->Dispatch(1, 1, 1);
      list->SetPipelineState(pipeline.Get());
    }
    if (with_still) copy(list.Get(), 0, 2, 12544, still_size);
    if (with_leaving) {
      list->SetComputeRootConstantBufferView(1, leaving->GetGPUVirtualAddress());
      copy(list.Get(), 0, 2, 14592, still_size);
    }
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Transition = {output.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->ResourceBarrier(1, &barrier);
    list->CopyResource(readback.Get(), output.Get());
    CHECK(list->Close());
    ID3D12CommandList* lists[] = {early.Get(), list.Get()};
    const auto submitted = GetTickCount64();
    queue->ExecuteCommandLists(1, lists);
    queue->ExecuteCommandLists(1, lists + 1);
    CHECK(queue->Signal(fence.Get(), frame + 1));
    CHECK(fence->SetEventOnCompletion(frame + 1, event));
    if (WaitForSingleObject(event, 20000) != WAIT_OBJECT_0) printf("FAILED: the GPU did not finish\n"), fail();
    if (motion == "long" && frame == long_at - 1) {
      const double ms = double(std::max<ULONGLONG>(GetTickCount64() - submitted, 1));
      rounds = UINT(std::min(2e6 * 1400 / ms, 4e9));
    }

    // The setting is read every 30 presents.
    const bool changed = argc > 2;
    if (changed && frame == live_at) {
      const std::string path = std::string(getenv("QUIVER_LAB_RUN_DIR")) + "\\anvil12-shift.ini";
      FILE* ini = fopen(path.c_str(), "wb");
      if (!ini) return printf("FAILED: no %s\n", path.c_str()), 1;
      fprintf(ini, "[shift]\r\ndistance=%g\r\ngroups=main, still, unnamed\r\n", second);
      fclose(ini);
    }
    const bool slow = motion == "slow" && frame >= slow_from;
    if (slow && frame < slow_from + 5) Sleep(200);
    if (slow ? frame > slow_from + 5 : !changed || frame < live_at || frame > live_by) {
      const bool late = changed && frame > live_by;
      const double s = slow ? 0 : late ? second : first, culled = late ? 0 : s, strayed = late ? s : 0;
      const auto* got = reinterpret_cast<const float*>(result);
      if (!equal("main view", frame, got, scene(f, s).v, !s) || !equal("shadow view", frame, got + 1408, b.v, true) ||
          // Nothing can know the camera before the very first frame has shown it.
          (frame && !equal("culling", frame, got + 2816, cull_moved(f, culled), !culled)) ||
          !equal("another pipeline's block", frame, got + 3328, cull_moved(f, strayed), !strayed) ||
          (with_still && !equal("still block", frame, got + 3136, still(f, s).v, !s)) ||
          (with_leaving && !equal("leaving block", frame, got + 3648, still(f, s).v, !s)))
        return 1;
      ++checked;
    }
    // While the camera moves, two frames are submitted before two presents.
    if (frame >= turn_ends || frame % 2)
      for (UINT i = 0; i < (frame < turn_ends ? 2 : 1); ++i) CHECK(chain->Present(0, 0));
  }
  CHECK(dev->GetDeviceRemovedReason());
  printf("moved %g then %g: %u frames right\n", first, second, checked);
  return 0;
}

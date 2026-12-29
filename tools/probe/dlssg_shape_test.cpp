// Does NVIDIA's frame generation (DLSS-G) take one eye squeezed to half its width, with motion and depth in the drawn shape? docs/STEREO_PLAN.md, "Frame
// generation in 3D", step F2. No game, no window, no swapchain: a traced scene (dlssg_shape.hlsl), two eyes, a feature for each, and for every generated
// picture the scene as it would really be at that moment, to compare with.
//   dlssg-shape-test.exe standin|dlssg [DIVIDE] [CASE ...]     DIVIDE: all sizes by this much smaller, for a software driver
// `standin`: a pass that moves the picture along the given motion (dlssg_shape_standin.hlsl) instead of DLSS-G. With it each case has a known outcome,
// so it shows that the scene's motion is right and that a wrong scale is noticed. Run by tools/lab/dlssg-shape-test.
#include <d3d12.h>
#include <dxgi1_6.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_defs_dlssg.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "dlss/ngx.h"
#include "give_up.h"

using Microsoft::WRL::ComPtr;
#define CHECK(x)                                                                                          \
  do {                                                                                                    \
    const HRESULT hr_ = (x);                                                                              \
    if (FAILED(hr_)) printf("FAILED 0x%08lx line %d: %s\n", hr_, __LINE__, #x), give_up();                  \
  } while (0)
namespace {
using List = ID3D12GraphicsCommandList;
constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
constexpr UINT frames = 10, measured = 4;  // of each case; the last ones are compared

struct Size {
  UINT w, h;
};
// What a case tells the generator. The picture always shows the same view, 16:9 wide.
struct Case {
  const char* name;
  Size out, guides;
  UINT more = 1;           // generated pictures for each drawn one
  double shift = 0;        // the picture is moved sideways for the screen's distance, by this share of its width ...
  bool guides_too = true;  // ... and motion, depth and camera with it
  double scale_x = 1;      // the motion's scale is told this many times too large
  bool squeezed_camera{};  // the camera's shape is told as the picture's, not as the view's
  bool still{};            // no motion is told
  bool pair{};             // both eyes in one texture, each a part of it
  bool right = true;       // with the stand-in: the edges lie where they belong
};
constexpr Case cases[] = {
    {"full", {3840, 2160}, {2560, 1440}},
    {"squeezed", {1920, 2160}, {2560, 1440}},
    {"squeezed-performance", {1920, 2160}, {1920, 1080}},
    {"squeezed-ultra", {1920, 2160}, {1280, 720}},
    {"squeezed-native", {1920, 2160}, {3840, 2160}},
    {"squeezed-guides", {1920, 2160}, {1280, 1440}},
    {"squeezed-camera", {1920, 2160}, {2560, 1440}, 1, 0, true, 1, true},
    {"squeezed-4x", {1920, 2160}, {2560, 1440}, 3},
    {"squeezed-pair", {1920, 2160}, {2560, 1440}, 1, 0, true, 1, false, false, true},
    {"shifted", {1920, 2160}, {2560, 1440}, 1, 21. / 3840},
    {"shifted-picture", {1920, 2160}, {2560, 1440}, 1, 21. / 3840, false},
    {"wrong-scale", {1920, 2160}, {2560, 1440}, 1, 0, true, .5, false, false, false, false},
    {"no-motion", {1920, 2160}, {2560, 1440}, 1, 0, true, 1, false, true, false, false},
};

ComPtr<ID3D12Device> dev;
ComPtr<ID3D12CommandQueue> queue;
ComPtr<ID3D12CommandAllocator> allocator;
ComPtr<List> list;
ComPtr<ID3D12Fence> fence;
UINT64 fence_value{};
ComPtr<ID3D12RootSignature> root;
ComPtr<ID3D12PipelineState> draw_state, guide_state, standin_state;
ComPtr<ID3D12DescriptorHeap> heap;
UINT heap_step{}, heap_used{};
ComPtr<ID3D12QueryHeap> clocks;
ComPtr<ID3D12Resource> clocks_read;
bool standin{};

template <class F>
F ngx(const char* name) {
  auto* p = GetProcAddress(aco::ngx::core_module(), name);
  if (!p) printf("FAILED: the driver's _nvngx.dll has no %s\n", name), give_up();
  return reinterpret_cast<F>(reinterpret_cast<void*>(p));
}

// ---- Direct3D
void begin() { CHECK(allocator->Reset()); CHECK(list->Reset(allocator.Get(), nullptr)); }
// Submits and waits. If the GPU doesn't come back nothing is tried again, and nothing is released.
void finish() {
  CHECK(list->Close());
  ID3D12CommandList* one[] = {list.Get()};
  queue->ExecuteCommandLists(1, one);
  CHECK(queue->Signal(fence.Get(), ++fence_value));
  for (const auto end = GetTickCount64() + (standin ? 120000 : 10000); fence->GetCompletedValue() < fence_value; Sleep(1))
    if (GetTickCount64() > end) printf("FAILED: the GPU doesn't finish\n"), give_up();
  CHECK(dev->GetDeviceRemovedReason());
}
void change(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
  D3D12_RESOURCE_BARRIER x{};
  x.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
  list->ResourceBarrier(1, &x);
}
ComPtr<ID3D12Resource> texture(Size s, DXGI_FORMAT f) {
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, d.Width = s.w, d.Height = s.h, d.DepthOrArraySize = d.MipLevels = 1, d.Format = f, d.SampleDesc.Count = 1;
  d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_DEFAULT};
  ComPtr<ID3D12Resource> r;
  CHECK(dev->CreateCommittedResource(&where, D3D12_HEAP_FLAG_NONE, &d, read, nullptr, IID_PPV_ARGS(&r)));
  return r;
}
ComPtr<ID3D12Resource> readback(UINT64 bytes) {
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, d.Width = bytes, d.Height = d.DepthOrArraySize = d.MipLevels = 1, d.SampleDesc.Count = 1, d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_READBACK};
  ComPtr<ID3D12Resource> r;
  CHECK(dev->CreateCommittedResource(&where, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&r)));
  return r;
}
std::vector<char> file(const char* name) {
  std::ifstream f(name, std::ios::binary);
  std::vector<char> all((std::istreambuf_iterator<char>(f)), {});
  if (all.empty()) printf("FAILED: no %s\n", name), give_up();
  return all;
}
D3D12_GPU_DESCRIPTOR_HANDLE table(std::initializer_list<ID3D12Resource*> all, bool writes) {
  if (heap_used + all.size() > 4096) heap_used = 0;  // all that was submitted is done
  const UINT first = heap_used;
  for (auto* r : all) {
    const D3D12_CPU_DESCRIPTOR_HANDLE at{heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(heap_used++) * heap_step};
    D3D12_UNORDERED_ACCESS_VIEW_DESC none{};
    none.Format = DXGI_FORMAT_R32_FLOAT, none.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    if (writes) dev->CreateUnorderedAccessView(r, nullptr, r ? nullptr : &none, at);
    else dev->CreateShaderResourceView(r, nullptr, at);
  }
  return {heap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(first) * heap_step};
}
void use(ID3D12PipelineState* state) {  // DLSS-G leaves other things set
  ID3D12DescriptorHeap* one[] = {heap.Get()};
  list->SetDescriptorHeaps(1, one), list->SetComputeRootSignature(root.Get()), list->SetPipelineState(state);
}
void open() {
  ComPtr<IDXGIFactory4> factory;
  ComPtr<IDXGIAdapter1> adapter;
  CHECK(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
  CHECK(factory->EnumAdapters1(0, &adapter));
  DXGI_ADAPTER_DESC1 d{};
  adapter->GetDesc1(&d);
  printf("card: %ls\n", d.Description);
  if (!standin && d.VendorId != 0x10de) printf("FAILED: DLSS-G needs an NVIDIA card\n"), give_up();
  CHECK(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)));
  const D3D12_COMMAND_QUEUE_DESC q{};
  CHECK(dev->CreateCommandQueue(&q, IID_PPV_ARGS(&queue)));
  CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());
  CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
  const D3D12_DESCRIPTOR_HEAP_DESC h{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4096, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  CHECK(dev->CreateDescriptorHeap(&h, IID_PPV_ARGS(&heap)));
  heap_step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  const D3D12_QUERY_HEAP_DESC c{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2};
  CHECK(dev->CreateQueryHeap(&c, IID_PPV_ARGS(&clocks)));
  clocks_read = readback(16);

  const D3D12_DESCRIPTOR_RANGE writes{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, 0}, reads{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
  D3D12_ROOT_PARAMETER p[3]{};
  p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, p[0].Constants = {0, 0, 32};
  p[1].ParameterType = p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  p[1].DescriptorTable = {1, &writes}, p[2].DescriptorTable = {1, &reads};
  D3D12_STATIC_SAMPLER_DESC s{};
  s.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT, s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  s.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS, s.MaxLOD = D3D12_FLOAT32_MAX;
  const D3D12_ROOT_SIGNATURE_DESC r{3, p, 1, &s, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ComPtr<ID3DBlob> blob;
  CHECK(D3D12SerializeRootSignature(&r, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, nullptr));
  CHECK(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
  for (auto [name, state] : {std::pair{"draw.dxil", std::addressof(draw_state)}, {"guide.dxil", std::addressof(guide_state)}, {"standin.dxil", std::addressof(standin_state)}}) {
    const auto code = file(name);
    D3D12_COMPUTE_PIPELINE_STATE_DESC x{};
    x.pRootSignature = root.Get(), x.CS = {code.data(), code.size()};
    CHECK(dev->CreateComputePipelineState(&x, IID_PPV_ARGS(state->ReleaseAndGetAddressOf())));
  }
}

// ---- The camera: it steps to the right and turns a little. As in dlssg_shape.hlsl.
struct Camera {
  float at[3], time, right[3], focal, forward[3], tall;
};
struct Constants {
  UINT size[2], base[2];
  Camera now, before;
  float near_, shift;
  UINT samples, still;
};
static_assert(sizeof(Constants) == 128);
constexpr double near_plane = .1, view_shape = 16. / 9, tall = 1.7320508;  // 60 degrees high
Camera camera(double t, int eye) {
  const double turn = .1 - .005 * t, side = (eye ? .0325 : -.0325) + .1 * t;
  const double r[3] = {cos(turn), 0, sin(turn)}, f[3] = {sin(turn), 0, -cos(turn)};
  Camera c{};
  for (int i = 0; i < 3; ++i) c.at[i] = float(r[i] * side), c.right[i] = float(r[i]), c.forward[i] = float(f[i]);
  c.time = float(t), c.focal = float(tall / view_shape), c.tall = float(tall);
  return c;
}
using Matrix = std::array<double, 16>;  // for row vectors, one row after the other
Matrix times(const Matrix& a, const Matrix& b) {
  Matrix m{};
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 4; ++c)
      for (int i = 0; i < 4; ++i) m[r * 4 + c] += a[r * 4 + i] * b[i * 4 + c];
  return m;
}
Matrix inverse(Matrix a) {
  Matrix b{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  for (int c = 0; c < 4; ++c) {
    int best = c;
    for (int r = c; r < 4; ++r)
      if (std::abs(a[r * 4 + c]) > std::abs(a[best * 4 + c])) best = r;
    for (int i = 0; i < 4; ++i) std::swap(a[c * 4 + i], a[best * 4 + i]), std::swap(b[c * 4 + i], b[best * 4 + i]);
    const double by = a[c * 4 + c];
    for (int i = 0; i < 4; ++i) a[c * 4 + i] /= by, b[c * 4 + i] /= by;
    for (int r = 0; r < 4; ++r)
      if (const double k = a[r * 4 + c]; r != c)
        for (int i = 0; i < 4; ++i) a[r * 4 + i] -= k * a[c * 4 + i], b[r * 4 + i] -= k * b[c * 4 + i];
  }
  return b;
}
Matrix view_of(const Camera& c) {  // z is the distance in front of the camera
  Matrix m{};
  const float up[3] = {0, 1, 0};
  for (int i = 0; i < 3; ++i) {
    m[i * 4] = c.right[i], m[i * 4 + 1] = up[i], m[i * 4 + 2] = c.forward[i];
    m[12] -= c.at[i] * c.right[i], m[13] -= c.at[i] * up[i], m[14] -= c.at[i] * c.forward[i];
  }
  m[15] = 1;
  return m;
}
Matrix clip_of(const Camera& c, double shift) {  // depth is near / distance; the shift moves the picture to the left
  return {c.focal, 0, 0, 0, 0, c.tall, 0, 0, -2 * shift, 0, 0, 1, 0, 0, near_plane, 0};
}

// ---- The generator
using Create = NVSDK_NGX_Result (*)(List*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using Evaluate = NVSDK_NGX_Result (*)(List*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, void*);
struct Eye {
  ComPtr<ID3D12Resource> colour[2], motion, depth, made, truth;
  NVSDK_NGX_Parameter* params{};
  NVSDK_NGX_Handle* feature{};
  float matrices[4][16];
};
NVSDK_NGX_Result create(const Case& c, Eye& e) {
  if (!e.params) ngx<NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter**)>("NVSDK_NGX_D3D12_AllocateParameters")(&e.params);
  aco::ngx::Params p(e.params);
  if (!p) return NVSDK_NGX_Result_Fail;
  p.set(NVSDK_NGX_Parameter_CreationNodeMask, 1u), p.set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
  p.set(NVSDK_NGX_Parameter_Width, c.out.w), p.set(NVSDK_NGX_Parameter_Height, c.out.h);
  p.set(NVSDK_NGX_DLSSG_Parameter_Width, c.out.w), p.set(NVSDK_NGX_DLSSG_Parameter_Height, c.out.h);
  p.set(NVSDK_NGX_DLSSG_Parameter_InternalWidth, c.guides.w), p.set(NVSDK_NGX_DLSSG_Parameter_InternalHeight, c.guides.h);
  p.set(NVSDK_NGX_DLSSG_Parameter_BackbufferFormat, UINT(DXGI_FORMAT_R8G8B8A8_UNORM));
  p.set(NVSDK_NGX_DLSSG_Parameter_MultiFrameCount, c.more), p.set(NVSDK_NGX_DLSSG_Parameter_DynamicResolution, 0u);
  return ngx<Create>("NVSDK_NGX_D3D12_CreateFeature")(list.Get(), NVSDK_NGX_Feature_FrameGeneration, e.params, &e.feature);
}
NVSDK_NGX_Result generate(const Case& c, Eye& e, int eye, UINT frame, UINT index, const Camera& now, const Camera& before, ID3D12Resource* real) {
  const UINT base = c.pair && eye ? c.out.w : 0;
  if (standin) {
    struct {
      UINT size[2], base[2];
      float scale[2], part;
      UINT copies;
    } k{{c.out.w, c.out.h}, {base, 0}, {float(c.scale_x), 1}, float(index) / float(c.more + 1), frame ? 0u : 1u};
    use(standin_state.Get());
    list->SetComputeRoot32BitConstants(0, 8, &k, 0);
    list->SetComputeRootDescriptorTable(1, table({e.made.Get(), nullptr, nullptr}, true));
    list->SetComputeRootDescriptorTable(2, table({real, e.motion.Get()}, false));
    list->Dispatch((c.out.w + 7) / 8, (c.out.h + 7) / 8, 1);
    return NVSDK_NGX_Result_Success;
  }
  aco::ngx::Params p(e.params);
  p.reset();
  const double shift = c.guides_too ? c.shift : 0;
  const auto to_clip = clip_of(now, shift), to_prev = times(times(inverse(to_clip), times(inverse(view_of(now)), view_of(before))), clip_of(before, shift));
  const Matrix all[4] = {to_clip, inverse(to_clip), to_prev, inverse(to_prev)};
  for (int m = 0; m < 4; ++m)
    for (int i = 0; i < 16; ++i) e.matrices[m][i] = float(all[m][i]);
  static float same[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  p.set(NVSDK_NGX_DLSSG_Parameter_Backbuffer, real);
  p.set(NVSDK_NGX_DLSSG_Parameter_Depth, e.depth.Get()), p.set(NVSDK_NGX_DLSSG_Parameter_MVecs, e.motion.Get());
  p.set(NVSDK_NGX_DLSSG_Parameter_OutputInterpolated, e.made.Get());
  p.set(NVSDK_NGX_DLSSG_Parameter_MultiFrameCount, c.more), p.set(NVSDK_NGX_DLSSG_Parameter_MultiFrameIndex, index);
  p.set(NVSDK_NGX_DLSSG_Parameter_CameraViewToClip, static_cast<void*>(e.matrices[0])), p.set(NVSDK_NGX_DLSSG_Parameter_ClipToCameraView, static_cast<void*>(e.matrices[1]));
  p.set(NVSDK_NGX_DLSSG_Parameter_ClipToPrevClip, static_cast<void*>(e.matrices[2])), p.set(NVSDK_NGX_DLSSG_Parameter_PrevClipToClip, static_cast<void*>(e.matrices[3]));
  p.set(NVSDK_NGX_DLSSG_Parameter_ClipToLensClip, static_cast<void*>(same));
  p.set(NVSDK_NGX_DLSSG_Parameter_CameraPosX, now.at[0]), p.set(NVSDK_NGX_DLSSG_Parameter_CameraPosY, now.at[1]), p.set(NVSDK_NGX_DLSSG_Parameter_CameraPosZ, now.at[2]);
  p.set(NVSDK_NGX_DLSSG_Parameter_CameraUpX, 0.f), p.set(NVSDK_NGX_DLSSG_Parameter_CameraUpY, 1.f), p.set(NVSDK_NGX_DLSSG_Parameter_CameraUpZ, 0.f);
  p.set(NVSDK_NGX_DLSSG_Parameter_CameraRightX, now.right[0]), p.set(NVSDK_NGX_DLSSG_Parameter_CameraRightY, now.right[1]), p.set(NVSDK_NGX_DLSSG_Parameter_CameraRightZ, now.right[2]);
  p.set(NVSDK_NGX_DLSSG_Parameter_CameraFwdX, now.forward[0]), p.set(NVSDK_NGX_DLSSG_Parameter_CameraFwdY, now.forward[1]), p.set(NVSDK_NGX_DLSSG_Parameter_CameraFwdZ, now.forward[2]);
  p.set(NVSDK_NGX_DLSSG_Parameter_CameraPinholeOffsetX, 0.f), p.set(NVSDK_NGX_DLSSG_Parameter_CameraPinholeOffsetY, 0.f);
  p.set(NVSDK_NGX_DLSSG_Parameter_CameraNear, float(near_plane)), p.set(NVSDK_NGX_DLSSG_Parameter_CameraFar, 1e5f), p.set(NVSDK_NGX_DLSSG_Parameter_CameraFOV, float(2 * atan(1 / tall)));
  p.set(NVSDK_NGX_DLSSG_Parameter_CameraAspectRatio, float(c.squeezed_camera ? double(c.out.w) / c.out.h : view_shape));
  p.set(NVSDK_NGX_DLSSG_Parameter_MvecScaleX, float(c.guides.w * c.scale_x)), p.set(NVSDK_NGX_DLSSG_Parameter_MvecScaleY, float(c.guides.h));
  p.set(NVSDK_NGX_DLSSG_Parameter_JitterOffsetX, 0.f), p.set(NVSDK_NGX_DLSSG_Parameter_JitterOffsetY, 0.f);
  p.set(NVSDK_NGX_DLSSG_Parameter_MvecInvalidValue, 1.17549435e-38f);
  p.set(NVSDK_NGX_DLSSG_Parameter_LinearizedDepth_Scale, 1.f), p.set(NVSDK_NGX_DLSSG_Parameter_LinearizedDepth_NearFarPartition, 600.f);  // as Bifrost and Fanous
  p.set(NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID, frame), p.set(NVSDK_NGX_DLSSG_Parameter_ColorBuffersHDR, 0u);
  p.set(NVSDK_NGX_DLSSG_Parameter_DepthInverted, 1u), p.set(NVSDK_NGX_DLSSG_Parameter_CameraMotionIncluded, 1u), p.set(NVSDK_NGX_DLSSG_Parameter_Reset, frame ? 0u : 1u);
  p.set(NVSDK_NGX_DLSSG_Parameter_MVecsSubrectWidth, c.guides.w), p.set(NVSDK_NGX_DLSSG_Parameter_MVecsSubrectHeight, c.guides.h);
  p.set(NVSDK_NGX_DLSSG_Parameter_DepthSubrectWidth, c.guides.w), p.set(NVSDK_NGX_DLSSG_Parameter_DepthSubrectHeight, c.guides.h);
  p.set(NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectBaseX, base), p.set(NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectBaseX, base);
  p.set(NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectWidth, c.out.w), p.set(NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectHeight, c.out.h);
  p.set(NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectWidth, c.out.w), p.set(NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectHeight, c.out.h);
  if (c.pair) p.set(NVSDK_NGX_DLSSG_Parameter_EvalFlags, UINT(NVSDK_NGX_DLSSG_EvalFlags_UpdateOnlyInsideExtents));
  return ngx<Evaluate>("NVSDK_NGX_D3D12_EvaluateFeature")(list.Get(), e.feature, e.params, nullptr);
}

// ---- Drawing and measuring
void draw(ID3D12PipelineState* state, const Constants& k, std::initializer_list<ID3D12Resource*> to) {
  use(state);
  for (auto* r : to)
    if (r) change(r, read, uav);
  list->SetComputeRoot32BitConstants(0, 32, &k, 0);
  list->SetComputeRootDescriptorTable(1, table(to, true));
  list->Dispatch((k.size[0] + 7) / 8, (k.size[1] + 7) / 8, 1);
  for (auto* r : to)
    if (r) change(r, uav, read);
}
struct Picture {
  Size size;
  std::vector<BYTE> grey;
  std::vector<UINT> rgb;
};
Picture fetch(ID3D12Resource* r, UINT base, Size s) {
  const auto d = r->GetDesc();
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT f;
  UINT64 bytes;
  dev->GetCopyableFootprints(&d, 0, 1, 0, &f, nullptr, nullptr, &bytes);
  auto to = readback(bytes);
  begin();
  change(r, read, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION a{to.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, b{r, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  a.PlacedFootprint = f;
  list->CopyTextureRegion(&a, 0, 0, 0, &b, nullptr);
  change(r, D3D12_RESOURCE_STATE_COPY_SOURCE, read);
  finish();
  Picture p{s, std::vector<BYTE>(size_t(s.w) * s.h), std::vector<UINT>(size_t(s.w) * s.h)};
  const BYTE* from{};
  CHECK(to->Map(0, nullptr, reinterpret_cast<void**>(const_cast<BYTE**>(&from))));
  for (UINT y = 0; y < s.h; ++y) {
    memcpy(&p.rgb[size_t(y) * s.w], from + size_t(y) * f.Footprint.RowPitch + size_t(base) * 4, size_t(s.w) * 4);
    for (UINT x = 0; x < s.w; ++x) {
      const UINT v = p.rgb[size_t(y) * s.w + x];
      p.grey[size_t(y) * s.w + x] = BYTE(((v & 255) * 77 + (v >> 8 & 255) * 150 + (v >> 16 & 255) * 29) >> 8);
    }
  }
  to->Unmap(0, nullptr);
  return p;
}
void save(const Picture& p, const std::string& name) {
  if (FILE* f = fopen((name + ".ppm").c_str(), "wb")) {
    fprintf(f, "P6\n%u %u\n255\n", p.size.w, p.size.h);
    std::vector<BYTE> row(size_t(p.size.w) * 3);
    for (UINT y = 0; y < p.size.h; ++y) {
      for (UINT x = 0; x < p.size.w; ++x)
        for (int c = 0; c < 3; ++c) row[x * 3 + c] = BYTE(p.rgb[size_t(y) * p.size.w + x] >> c * 8);
      fwrite(row.data(), 1, row.size(), f);
    }
    fclose(f);
  }
}
struct Sums {
  double made{}, mixed{}, last{};  // the difference from the truth, 0 to 255: of the generated picture, of its neighbours' average, of the older one
  UINT64 pixels{}, off{};          // off: by more than 32
  std::vector<double> places;      // how far each piece lies beside its place, in pixels of the picture
};
// Pieces of 32 x 32: where in the truth does the generated one fit best? Only where the picture has something to go by.
void compare(Sums& s, const Picture& made, const Picture& truth, const Picture& older, const Picture& newer) {
  const auto [w, h] = made.size;
  for (size_t i = 0; i < made.grey.size(); ++i) {
    const int t = truth.grey[i], d = std::abs(made.grey[i] - t);
    s.made += d, s.off += d > 32, s.mixed += std::abs((older.grey[i] + newer.grey[i] + 1) / 2 - t), s.last += std::abs(older.grey[i] - t);
  }
  s.pixels += made.grey.size();
  constexpr int piece = 32, reach = 24;
  for (UINT y = 40; y + piece + 8 < h; y += std::max(48u, h / 24))
    for (UINT x = reach + 32; x + piece + reach + 32 < w; x += std::max(48u, w / 40)) {
      double cost[2 * reach + 1]{};
      for (int by = -reach; by <= reach; ++by)
        for (int j = 0; j < piece; ++j)
          for (int i = 0; i < piece; ++i) cost[by + reach] += std::abs(made.grey[size_t(y + j) * w + x + i] - truth.grey[size_t(y + j) * w + x + i + by]);
      const int best = int(std::min_element(std::begin(cost), std::end(cost)) - cost);
      const double worst = *std::max_element(std::begin(cost), std::end(cost));
      if (worst < piece * piece * 8 || cost[best] > worst * .6) continue;  // flat, or nothing fits
      double at = best - reach;
      if (best && best < 2 * reach)
        if (const double bend = cost[best - 1] - 2 * cost[best] + cost[best + 1]; bend > 0) at += (cost[best - 1] - cost[best + 1]) / (2 * bend);
      s.places.push_back(std::abs(at));
    }
}

bool run(const Case& given, UINT divide) {
  Case c = given;
  for (UINT* v : {&c.out.w, &c.out.h, &c.guides.w, &c.guides.h}) *v = *v / divide & ~1u;
  const Size whole{c.pair ? c.out.w * 2 : c.out.w, c.out.h};
  Eye eyes[2];
  ComPtr<ID3D12Resource> both[3];
  if (c.pair)
    for (auto& r : both) r = texture(whole, DXGI_FORMAT_R8G8B8A8_UNORM);
  for (int i = 0; i < 2; ++i) {
    auto& e = eyes[i];
    e.motion = texture(c.guides, DXGI_FORMAT_R16G16_FLOAT), e.depth = texture(c.guides, DXGI_FORMAT_R32_FLOAT), e.truth = texture(c.out, DXGI_FORMAT_R8G8B8A8_UNORM);
    for (int j = 0; j < 2; ++j) e.colour[j] = c.pair ? both[j] : texture(whole, DXGI_FORMAT_R8G8B8A8_UNORM);
    e.made = c.pair ? both[2] : texture(whole, DXGI_FORMAT_R8G8B8A8_UNORM);
  }
  printf("%s: %ux%u for each eye, motion and depth %ux%u%s", c.name, c.out.w, c.out.h, c.guides.w, c.guides.h, c.more > 1 ? ", 4x" : "");
  fflush(stdout);
  if (!standin) {
    begin();
    NVSDK_NGX_Result result[2];
    for (int i = 0; i < 2; ++i) result[i] = create(c, eyes[i]);
    finish();
    printf(". Created: %s, %s", aco::ngx::result_str(result[0]), aco::ngx::result_str(result[1]));
    if (NVSDK_NGX_FAILED(result[0]) || NVSDK_NGX_FAILED(result[1])) return printf(". NOT TAKEN\n"), false;
  }
  Sums sums[2];
  double ms = 0;
  UINT timed = 0, first_bad = ~0u;
  NVSDK_NGX_Result bad = NVSDK_NGX_Result_Success;
  UINT64 hz = 1;
  queue->GetTimestampFrequency(&hz);
  for (UINT frame = 0; frame < frames && first_bad == ~0u; ++frame) {
    Constants k[2];
    begin();
    for (int i = 0; i < 2; ++i) {
      auto& e = eyes[i];
      k[i] = {{c.out.w, c.out.h}, {c.pair && i ? c.out.w : 0, 0}, camera(frame, i), camera(frame ? frame - 1. : 0., i), float(near_plane), float(c.shift * (i ? -1 : 1)), 3, c.still};
      draw(draw_state.Get(), k[i], {e.colour[frame % 2].Get(), nullptr, nullptr});
      auto g = k[i];
      g.size[0] = c.guides.w, g.size[1] = c.guides.h, g.base[0] = 0;
      if (!c.guides_too) g.shift = 0;
      draw(guide_state.Get(), g, {nullptr, e.motion.Get(), e.depth.Get()});
    }
    finish();
    for (UINT index = 1; index <= c.more; ++index) {
      begin();
      list->EndQuery(clocks.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
      for (int i = 0; i < 2; ++i) {
        auto& e = eyes[i];
        if (!c.pair || !i) change(e.made.Get(), read, uav);
        auto told = c;
        told.shift *= i ? -1 : 1;
        const auto r = generate(told, e, i, frame, index, k[i].now, k[i].before, e.colour[frame % 2].Get());
        if (NVSDK_NGX_FAILED(r) && first_bad == ~0u) first_bad = frame, bad = r;
        if (!c.pair || i) change(e.made.Get(), uav, read);
      }
      list->EndQuery(clocks.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
      list->ResolveQueryData(clocks.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, clocks_read.Get(), 0);
      finish();
      if (first_bad != ~0u) break;
      if (frame + measured < frames) continue;
      const UINT64* t{};
      CHECK(clocks_read->Map(0, nullptr, reinterpret_cast<void**>(const_cast<UINT64**>(&t))));
      ms += double(t[1] - t[0]) * 1000 / double(hz), ++timed;
      clocks_read->Unmap(0, nullptr);
      for (int i = 0; i < 2; ++i) {
        auto& e = eyes[i];
        auto really = k[i];
        really.base[0] = 0, really.now = camera(frame - 1 + double(index) / (c.more + 1), i);
        begin();
        draw(draw_state.Get(), really, {e.truth.Get(), nullptr, nullptr});
        finish();
        const auto made = fetch(e.made.Get(), k[i].base[0], c.out), truth = fetch(e.truth.Get(), 0, c.out), older = fetch(e.colour[(frame + 1) % 2].Get(), k[i].base[0], c.out),
                   newer = fetch(e.colour[frame % 2].Get(), k[i].base[0], c.out);
        compare(sums[i], made, truth, older, newer);
        if (frame + 1 == frames && index == 1 && !i) save(made, std::string(c.name) + "-made"), save(truth, std::string(c.name) + "-truth");
      }
    }
  }
  if (!standin)
    for (auto& e : eyes) {  // all of it is done on the GPU
      if (e.feature) ngx<NVSDK_NGX_Result (*)(NVSDK_NGX_Handle*)>("NVSDK_NGX_D3D12_ReleaseFeature")(e.feature);
      if (e.params) ngx<NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter*)>("NVSDK_NGX_D3D12_DestroyParameters")(e.params);
    }
  if (first_bad != ~0u) return printf(". Generating failed in frame %u: %s. NOT TAKEN\n", first_bad, aco::ngx::result_str(bad)), false;
  printf(standin ? ".\n" : ". Generated: Success.\n");
  bool right = true;
  for (int i = 0; i < 2; ++i) {
    auto& s = sums[i];
    std::sort(s.places.begin(), s.places.end());
    const auto part = [&](double q) { return s.places.empty() ? 99. : s.places[size_t(q * double(s.places.size() - 1))]; };
    const double n = double(s.pixels);
    // Beside its place: half a pixel for most, or the generator didn't understand the motion. The neighbours' average has both edges.
    const bool fits = part(.5) < .5 && part(.9) < 1.5 && s.made < s.mixed * .7;
    right &= fits;
    printf("  %s eye: differs from the truth by %.2f of 255 (the neighbours' average %.2f, the older picture %.2f), %.2f %% of the pixels by more than 32; %zu pieces lie beside their place by %.2f pixels (middle), %.2f "
           "(nine of ten)\n",
           i ? "right" : "left", s.made / n, s.mixed / n, s.last / n, 100. * double(s.off) / n, s.places.size(), part(.5), part(.9));
  }
  printf("  %.2f ms on the GPU for one generated picture for both eyes. %s\n", ms / timed, right ? "RIGHT" : "WRONG");
  fflush(stdout);
  return right;
}
}  // namespace

int main(int argc, char** argv) {
  const std::string who = argc > 1 ? argv[1] : "";
  if (who != "standin" && who != "dlssg") return puts("dlssg-shape-test.exe standin|dlssg [DIVIDE] [CASE ...]"), 2;
  standin = who == "standin";
  freopen("result.txt", "w", stdout), setvbuf(stdout, nullptr, _IONBF, 0);  // Proton's launcher needn't pass a console on
  const UINT divide = argc > 2 ? UINT(std::max(atoi(argv[2]), 1)) : 1;
  open();
  if (!standin) {
    wchar_t folder[MAX_PATH]{};
    GetCurrentDirectoryW(MAX_PATH, folder);
    using Init = NVSDK_NGX_Result (*)(unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version, const NVSDK_NGX_FeatureCommonInfo*);
    const auto r = ngx<Init>("NVSDK_NGX_D3D12_Init")(0x5348415045ull, folder, dev.Get(), NVSDK_NGX_Version_API, nullptr);
    NVSDK_NGX_Parameter* raw{};
    const auto r2 = ngx<NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter**)>("NVSDK_NGX_D3D12_GetCapabilityParameters")(&raw);
    UINT there = 0, most = 0;
    if (raw) aco::ngx::Params(raw).get(NVSDK_NGX_Parameter_FrameGeneration_Available, &there), aco::ngx::Params(raw).get(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, &most);
    printf("NGX: %s, %s; frame generation %s, at most %u pictures between two\n", aco::ngx::result_str(r), aco::ngx::result_str(r2), there ? "there" : "not there", most);
    if (!there) printf("FAILED: no frame generation here\n"), give_up();
  }
  bool good = true;
  for (const auto& c : cases) {
    if (argc > 3 && std::none_of(argv + 3, argv + argc, [&](const char* a) { return !strcmp(a, c.name); })) continue;
    const bool right = run(c, divide);
    // With the stand-in each outcome is known. With DLSS-G only the first is: the usual shape has to work, or this program is wrong.
    if (standin ? right != c.right : !strcmp(c.name, "full") && !right) printf("FAILED: %s should be %s\n", c.name, standin && !c.right ? "wrong" : "right"), good = false;
    if (!good && !standin) break;
  }
  puts(good ? "DONE" : "FAILED");
  give_up();  // without the drivers' goodbyes; every queue is idle
}

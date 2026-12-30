// Does DLSS 5 run through the driver's NGX core, under Pharos's own application number? docs/DLSS5.md, "Next steps". No game, no window: a picture from
// files (tools/lab/neural-picture), a still one and one that moves sideways, with motion and depth. Run by tools/lab/neural-test.
//   neural-test.exe standin|nvidia 11|12 [preset]       the Direct3D it uses
// `standin`: _nvngx.dll beside this program (neural_ngx_standin.cpp) instead of the driver's. It proves this test, on a software driver.
// Every refusal ends the run with the step and the library's own words. Nothing is tried another way then.
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <vector>

#include "give_up.h"
#include "neural/neural.h"

using Microsoft::WRL::ComPtr;
using aco::ngx::Params;
namespace nr = aco::neural;
inline void check(HRESULT hr, int line, const char* what) {
  if (FAILED(hr)) printf("FAILED 0x%08lx line %d: %s\n", hr, line, what), give_up();
}
#define CHECK(x) check((x), __LINE__, #x)
namespace {
constexpr unsigned long long app_id = 0x41434f444c5353ull;  // Pharos's, as in src/dlss/ngx.cpp
constexpr UINT still_frames = 32, style_frames = 12, moving_frames = 24, step = 4;  // step: pixels of the guides for each frame
bool standin{};
ULONGLONG patience = 180000;  // ms for the GPU: the driver may compile the whole network at the first frame; much less after that
HMODULE core{};
using Bytes = std::vector<unsigned char>;

struct Header {  // of input.bin; then the picture (RGBA8) and the depth (float, reversed)
  char magic[4];
  UINT width, height, guide_width, guide_height;
} in;
Bytes picture, depth;

double now() {
  LARGE_INTEGER t, f;
  QueryPerformanceCounter(&t), QueryPerformanceFrequency(&f);
  return 1000. * double(t.QuadPart) / double(f.QuadPart);
}
const char* why(NVSDK_NGX_Result r) { return r == NVSDK_NGX_Result_Success ? "Success" : aco::ngx::result_str(r); }
void must(NVSDK_NGX_Result r, const char* what) {
  printf("%s: %s (0x%08x)\n", what, why(r), unsigned(r));
  if (NVSDK_NGX_FAILED(r)) printf("REFUSED at: %s\n", what), give_up();
}
template <class F>
F ngx(const std::string& name) {
  auto* p = GetProcAddress(core, name.c_str());
  if (!p) printf("FAILED: the NGX core has no %s\n", name.c_str()), give_up();
  return reinterpret_cast<F>(reinterpret_cast<void*>(p));
}
void NVSDK_CONV log_line(const char* text, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature) {
  std::string s = text ? text : "";
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
  printf("  ngx| %s\n", s.c_str());
}
void load() {
  std::ifstream f("input.bin", std::ios::binary);
  f.read(reinterpret_cast<char*>(&in), sizeof(in));
  if (!f || memcmp(in.magic, "NRIN", 4) || !in.width || in.width > 8192 || !in.height || in.height > 8192 || !in.guide_width || in.guide_width > in.width || !in.guide_height || in.guide_height > in.height)
    printf("FAILED: no good input.bin\n"), give_up();
  picture.resize(size_t(in.width) * in.height * 4), depth.resize(size_t(in.guide_width) * in.guide_height * 4);
  f.read(reinterpret_cast<char*>(picture.data()), std::streamsize(picture.size())), f.read(reinterpret_cast<char*>(depth.data()), std::streamsize(depth.size()));
  if (!f) printf("FAILED: input.bin is too short\n"), give_up();
}
// Everything `by` pixels further to the right, around the edge.
Bytes shifted(const Bytes& from, UINT w, UINT h, UINT by) {
  Bytes to(from.size());
  for (size_t y = 0, row = size_t(w) * 4; y < h; ++y) {
    const size_t cut = size_t(by % w) * 4;
    memcpy(&to[y * row + cut], &from[y * row], row - cut), memcpy(&to[y * row], &from[y * row + row - cut], cut);
  }
  return to;
}
// The motion texture as Origins has it: in parts of the screen, from this frame to the one before.
Bytes motion(float pixels) {
  const auto half = [](float v) -> UINT {  // enough for the small numbers here
    if (v == 0) return 0;
    int e;
    const float m = std::frexp(std::fabs(v), &e);  // m in 0.5 .. 1
    if (e + 14 < 1) return 0;
    return (v < 0 ? 0x8000u : 0u) | ((UINT(e + 14) << 10) + UINT(std::lround((m * 2 - 1) * 1024)));
  };
  Bytes all(size_t(in.guide_width) * in.guide_height * 4);
  const UINT v = half(pixels / float(in.guide_width));
  for (size_t i = 0; i < all.size(); i += 4) memcpy(&all[i], &v, 4);
  return all;
}

// The same steps for both: what differs is how textures are filled, read and timed.
struct Backend {
  virtual ~Backend() = default;
  virtual void start() = 0;
  virtual void upload(int what, const Bytes& bytes) = 0;  // 0 picture, 1 depth, 2 motion
  virtual NVSDK_NGX_Result create(Params& p, NVSDK_NGX_Handle** h) = 0;
  virtual NVSDK_NGX_Result evaluate(Params& p, NVSDK_NGX_Handle* h, bool reset, const nr::Look& look) = 0;  // waits, sets the times
  virtual void clear() = 0;                               // the output, to a colour that no picture has everywhere
  virtual Bytes result() = 0;
  virtual void release(NVSDK_NGX_Handle* h) = 0;
  ComPtr<IDXGIAdapter1> adapter;
  double gpu_ms{}, cpu_ms{}, whole_ms{};
  const char* api{};
};
template <class Resource>
nr::Frame<Resource> frame(const ComPtr<Resource> (&t)[4], bool reset) {
  nr::Frame<Resource> f;
  f.color = t[0].Get(), f.depth = t[1].Get(), f.motion = t[2].Get(), f.output = t[3].Get();
  f.width = in.width, f.height = in.height, f.guide_width = in.guide_width, f.guide_height = in.guide_height;
  f.motion_x = float(in.guide_width), f.motion_y = float(in.guide_height);
  f.depth_inverted = true, f.reset = reset;
  return f;
}
constexpr DXGI_FORMAT formats[4] = {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM};
UINT wide(int what) { return what == 0 || what == 3 ? in.width : in.guide_width; }
UINT tall(int what) { return what == 0 || what == 3 ? in.height : in.guide_height; }
constexpr float mark[4] = {1, 0, 1, 1};

void pick(ComPtr<IDXGIAdapter1>& to) {
  ComPtr<IDXGIFactory1> factory;
  CHECK(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
  ComPtr<IDXGIAdapter1> a;
  for (UINT i = 0; factory->EnumAdapters1(i, a.ReleaseAndGetAddressOf()) == S_OK; ++i) {
    DXGI_ADAPTER_DESC1 d;
    CHECK(a->GetDesc1(&d));
    if (!standin && d.VendorId != 0x10de) continue;
    printf("card: %ls, %04x:%04x, %llu MB\n", d.Description, d.VendorId, d.DeviceId, static_cast<unsigned long long>(d.DedicatedVideoMemory >> 20));
    to = a;
    return;
  }
  printf("FAILED: no NVIDIA card\n"), give_up();
}
unsigned long long used(IDXGIAdapter1* a) {
  ComPtr<IDXGIAdapter3> a3;
  DXGI_QUERY_VIDEO_MEMORY_INFO m{};
  return SUCCEEDED(a->QueryInterface(IID_PPV_ARGS(&a3))) && SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &m)) ? m.CurrentUsage : 0;
}
template <class Device>
void ngx_init(const std::string& api, Device* device) {
  // The library lies beside this program, where the core looks anyway; said again, as our frame generation does.
  wchar_t here[MAX_PATH];
  GetCurrentDirectoryW(MAX_PATH, here);
  const wchar_t* paths[] = {here};
  NVSDK_NGX_FeatureCommonInfo common{};
  common.PathListInfo = {paths, 1};
  common.LoggingInfo.LoggingCallback = log_line, common.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;
  ComPtr<IDXGIAdapter1> adapter;
  pick(adapter);
  NVSDK_NGX_FeatureDiscoveryInfo ask{};
  ask.SDKVersion = NVSDK_NGX_Version_API, ask.FeatureID = nr::feature, ask.ApplicationDataPath = here, ask.FeatureInfo = &common;
  ask.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Application_Id, ask.Identifier.v.ApplicationId = app_id;
  NVSDK_NGX_FeatureRequirement need{};
  const auto r = ngx<NVSDK_NGX_Result(__cdecl*)(IDXGIAdapter*, const NVSDK_NGX_FeatureDiscoveryInfo*, NVSDK_NGX_FeatureRequirement*)>("NVSDK_NGX_" + api + "_GetFeatureRequirements")(adapter.Get(), &ask, &need);
  printf("what it needs: %s (0x%08x); supported=0x%x (0 = yes), architecture 0x%x\n", why(r), unsigned(r), unsigned(need.FeatureSupported), need.MinHWArchitecture);
  if (NVSDK_NGX_SUCCEED(r) && need.FeatureSupported & NVSDK_NGX_FeatureSupportResult_AdapterUnsupported) printf("REFUSED at: the card\n"), give_up();
  const double t = now();
  const auto made = ngx<NVSDK_NGX_Result(__cdecl*)(unsigned long long, const wchar_t*, Device*, NVSDK_NGX_Version, const NVSDK_NGX_FeatureCommonInfo*)>("NVSDK_NGX_" + api + "_Init")(app_id, here, device, NVSDK_NGX_Version_API, &common);
  printf("NGX start: %.0f ms\n", now() - t);
  must(made, "NGX start");
}

struct D3D11 : Backend {
  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> ctx;
  ComPtr<ID3D11Texture2D> t[4];
  ComPtr<ID3D11UnorderedAccessView> out;
  ComPtr<ID3D11Query> clocks[2], span, done;
  void start() override {
    api = "D3D11";
    pick(adapter);
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    CHECK(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx));
    for (int i = 0; i < 4; ++i) {
      D3D11_TEXTURE2D_DESC d{};
      d.Width = wide(i), d.Height = tall(i), d.MipLevels = d.ArraySize = 1, d.Format = formats[i], d.SampleDesc.Count = 1;
      d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
      CHECK(dev->CreateTexture2D(&d, nullptr, &t[i]));
    }
    CHECK(dev->CreateUnorderedAccessView(t[3].Get(), nullptr, &out));
    const D3D11_QUERY_DESC stamp{D3D11_QUERY_TIMESTAMP, 0}, all{D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, event{D3D11_QUERY_EVENT, 0};
    for (auto& q : clocks) CHECK(dev->CreateQuery(&stamp, &q));
    CHECK(dev->CreateQuery(&all, &span)), CHECK(dev->CreateQuery(&event, &done));
    ngx_init(api, dev.Get());
  }
  void wait() {
    ctx->End(done.Get()), ctx->Flush();
    BOOL yes{};
    for (const auto end = GetTickCount64() + patience; ctx->GetData(done.Get(), &yes, sizeof(yes), 0) != S_OK; Sleep(0))
      if (GetTickCount64() > end) printf("FAILED: the GPU doesn't finish\n"), give_up();
    CHECK(dev->GetDeviceRemovedReason());
  }
  void upload(int what, const Bytes& b) override { ctx->UpdateSubresource(t[what].Get(), 0, nullptr, b.data(), wide(what) * 4, 0); }
  NVSDK_NGX_Result create(Params& p, NVSDK_NGX_Handle** h) override {
    const auto r = ngx<NVSDK_NGX_Result(__cdecl*)(ID3D11DeviceContext*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**)>("NVSDK_NGX_D3D11_CreateFeature")(ctx.Get(), nr::feature, p.get(), h);
    wait();
    return r;
  }
  NVSDK_NGX_Result evaluate(Params& p, NVSDK_NGX_Handle* h, bool reset, const nr::Look& look) override {
    static const auto run = ngx<NVSDK_NGX_Result(__cdecl*)(ID3D11DeviceContext*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, void*)>("NVSDK_NGX_D3D11_EvaluateFeature");
    auto f = frame<ID3D11Resource>({t[0], t[1], t[2], t[3]}, reset);
    nr::set_frame(p, f, look);
    wait();
    const double a = now();
    ctx->Begin(span.Get()), ctx->End(clocks[0].Get());
    const auto r = run(ctx.Get(), h, p.get(), nullptr);
    ctx->End(clocks[1].Get()), ctx->End(span.Get());
    cpu_ms = now() - a;
    wait();
    whole_ms = now() - a;
    UINT64 at[2]{};
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT s{};
    while (ctx->GetData(span.Get(), &s, sizeof(s), 0) == S_FALSE || ctx->GetData(clocks[0].Get(), &at[0], 8, 0) == S_FALSE || ctx->GetData(clocks[1].Get(), &at[1], 8, 0) == S_FALSE) Sleep(0);
    gpu_ms = s.Frequency && !s.Disjoint ? 1000. * double(at[1] - at[0]) / double(s.Frequency) : -1;
    return r;
  }
  void clear() override { ctx->ClearUnorderedAccessViewFloat(out.Get(), mark); }
  Bytes result() override {
    D3D11_TEXTURE2D_DESC d;
    t[3]->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING, d.BindFlags = 0, d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> copy;
    CHECK(dev->CreateTexture2D(&d, nullptr, &copy));
    ctx->CopyResource(copy.Get(), t[3].Get());
    D3D11_MAPPED_SUBRESOURCE m;
    CHECK(ctx->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &m));
    Bytes all(picture.size());
    for (size_t y = 0; y < in.height; ++y) memcpy(&all[y * in.width * 4], static_cast<char*>(m.pData) + y * m.RowPitch, size_t(in.width) * 4);
    ctx->Unmap(copy.Get(), 0);
    return all;
  }
  void release(NVSDK_NGX_Handle* h) override {
    wait();
    must(ngx<NVSDK_NGX_Result(__cdecl*)(NVSDK_NGX_Handle*)>("NVSDK_NGX_D3D11_ReleaseFeature")(h), "release");
    wait();
  }
};

struct D3D12 : Backend {
  static constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  ComPtr<ID3D12Device> dev;
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> fence;
  UINT64 value{}, frequency{};
  ComPtr<ID3D12Resource> t[4], copy, stamps;  // copy: for all ways up and down
  ComPtr<ID3D12QueryHeap> clocks;
  ComPtr<ID3D12DescriptorHeap> seen, unseen;
  D3D12_RESOURCE_STATES resting(int i) { return i == 3 ? write : read; }
  ComPtr<ID3D12Resource> buffer(UINT64 bytes, D3D12_HEAP_TYPE type) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, d.Width = bytes, d.Height = d.DepthOrArraySize = d.MipLevels = 1, d.SampleDesc.Count = 1, d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const D3D12_HEAP_PROPERTIES where{type};
    ComPtr<ID3D12Resource> r;
    CHECK(dev->CreateCommittedResource(&where, D3D12_HEAP_FLAG_NONE, &d, type == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&r)));
    return r;
  }
  void start() override {
    api = "D3D12";
    pick(adapter);
    CHECK(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)));
    const D3D12_COMMAND_QUEUE_DESC q{D3D12_COMMAND_LIST_TYPE_DIRECT};
    CHECK(dev->CreateCommandQueue(&q, IID_PPV_ARGS(&queue))), CHECK(queue->GetTimestampFrequency(&frequency));
    CHECK(dev->CreateCommandAllocator(q.Type, IID_PPV_ARGS(&allocator)));
    CHECK(dev->CreateCommandList(0, q.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list))), CHECK(list->Close());
    CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    for (int i = 0; i < 4; ++i) {
      D3D12_RESOURCE_DESC d{};
      d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, d.Width = wide(i), d.Height = tall(i), d.DepthOrArraySize = d.MipLevels = 1, d.Format = formats[i], d.SampleDesc.Count = 1;
      d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
      const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_DEFAULT};
      CHECK(dev->CreateCommittedResource(&where, D3D12_HEAP_FLAG_NONE, &d, resting(i), nullptr, IID_PPV_ARGS(&t[i])));
    }
    const D3D12_QUERY_HEAP_DESC h{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0};
    CHECK(dev->CreateQueryHeap(&h, IID_PPV_ARGS(&clocks)));
    stamps = buffer(16, D3D12_HEAP_TYPE_READBACK);
    D3D12_DESCRIPTOR_HEAP_DESC v{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    CHECK(dev->CreateDescriptorHeap(&v, IID_PPV_ARGS(&seen)));
    v.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    CHECK(dev->CreateDescriptorHeap(&v, IID_PPV_ARGS(&unseen)));
    for (auto* x : {seen.Get(), unseen.Get()}) dev->CreateUnorderedAccessView(t[3].Get(), nullptr, nullptr, x->GetCPUDescriptorHandleForHeapStart());
    ngx_init(api, dev.Get());
  }
  void begin() { CHECK(allocator->Reset()), CHECK(list->Reset(allocator.Get(), nullptr)); }
  void finish() {
    CHECK(list->Close());
    ID3D12CommandList* one[] = {list.Get()};
    queue->ExecuteCommandLists(1, one);
    CHECK(queue->Signal(fence.Get(), ++value));
    for (const auto end = GetTickCount64() + patience; fence->GetCompletedValue() < value; Sleep(0))
      if (GetTickCount64() > end) printf("FAILED: the GPU doesn't finish\n"), give_up();
    CHECK(dev->GetDeviceRemovedReason());
  }
  void change(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER x{};
    x.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
    list->ResourceBarrier(1, &x);
  }
  static UINT pitch(int what) { return (wide(what) * 4 + 255) & ~255u; }
  static D3D12_TEXTURE_COPY_LOCATION rows(ID3D12Resource* b, int what) {
    D3D12_TEXTURE_COPY_LOCATION l{};
    l.pResource = b, l.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, l.PlacedFootprint.Footprint = {formats[what], wide(what), tall(what), 1, pitch(what)};
    return l;
  }
  static D3D12_TEXTURE_COPY_LOCATION texture(ID3D12Resource* r) {
    D3D12_TEXTURE_COPY_LOCATION l{};
    l.pResource = r, l.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    return l;
  }
  void upload(int what, const Bytes& b) override {
    copy = buffer(UINT64(pitch(what)) * tall(what), D3D12_HEAP_TYPE_UPLOAD);
    char* m;
    CHECK(copy->Map(0, nullptr, reinterpret_cast<void**>(&m)));
    for (size_t y = 0, row = size_t(wide(what)) * 4; y < tall(what); ++y) memcpy(m + y * pitch(what), &b[y * row], row);
    copy->Unmap(0, nullptr);
    begin();
    change(t[what].Get(), resting(what), D3D12_RESOURCE_STATE_COPY_DEST);
    const auto to = texture(t[what].Get()), from = rows(copy.Get(), what);
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    change(t[what].Get(), D3D12_RESOURCE_STATE_COPY_DEST, resting(what));
    finish();
  }
  NVSDK_NGX_Result create(Params& p, NVSDK_NGX_Handle** h) override {
    begin();
    const auto r = ngx<NVSDK_NGX_Result(__cdecl*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**)>("NVSDK_NGX_D3D12_CreateFeature")(list.Get(), nr::feature, p.get(), h);
    if (NVSDK_NGX_SUCCEED(r)) finish();
    return r;
  }
  NVSDK_NGX_Result evaluate(Params& p, NVSDK_NGX_Handle* h, bool reset, const nr::Look& look) override {
    static const auto run = ngx<NVSDK_NGX_Result(__cdecl*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, void*)>("NVSDK_NGX_D3D12_EvaluateFeature");
    auto f = frame<ID3D12Resource>(t, reset);
    nr::set_frame(p, f, look);
    begin();
    const double a = now();
    list->EndQuery(clocks.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
    const auto r = run(list.Get(), h, p.get(), nullptr);
    if (NVSDK_NGX_FAILED(r)) return r;  // its commands may be incomplete: they aren't submitted
    list->EndQuery(clocks.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
    list->ResolveQueryData(clocks.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, stamps.Get(), 0);
    cpu_ms = now() - a;
    finish();
    whole_ms = now() - a;
    UINT64* at;
    CHECK(stamps->Map(0, nullptr, reinterpret_cast<void**>(&at)));
    gpu_ms = 1000. * double(at[1] - at[0]) / double(frequency);
    stamps->Unmap(0, nullptr);
    return r;
  }
  void clear() override {
    begin();
    ID3D12DescriptorHeap* heaps[] = {seen.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->ClearUnorderedAccessViewFloat(seen->GetGPUDescriptorHandleForHeapStart(), unseen->GetCPUDescriptorHandleForHeapStart(), t[3].Get(), mark, 0, nullptr);
    finish();
  }
  Bytes result() override {
    copy = buffer(UINT64(pitch(3)) * in.height, D3D12_HEAP_TYPE_READBACK);
    begin();
    change(t[3].Get(), write, D3D12_RESOURCE_STATE_COPY_SOURCE);
    const auto to = rows(copy.Get(), 3), from = texture(t[3].Get());
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    change(t[3].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, write);
    finish();
    const char* m;
    CHECK(copy->Map(0, nullptr, const_cast<void**>(reinterpret_cast<const void**>(&m))));
    Bytes all(picture.size());
    for (size_t y = 0, row = size_t(in.width) * 4; y < in.height; ++y) memcpy(&all[y * row], m + y * pitch(3), row);
    copy->Unmap(0, nullptr);
    return all;
  }
  void release(NVSDK_NGX_Handle* h) override { must(ngx<NVSDK_NGX_Result(__cdecl*)(NVSDK_NGX_Handle*)>("NVSDK_NGX_D3D12_ReleaseFeature")(h), "release"); }
};

// Prints what came out and keeps it. A picture that nobody wrote, or that is the one that went in, isn't a success.
bool judge(const char* name, const Bytes& before, const Bytes& after) {
  size_t untouched = 0, changed = 0;
  double sum = 0;
  for (size_t i = 0; i < after.size(); i += 4) {
    untouched += after[i] == 255 && after[i + 1] == 0 && after[i + 2] == 255;
    int most = 0;
    for (int c = 0; c < 3; ++c) { const int d = std::abs(int(after[i + c]) - int(before[i + c])); sum += d, most = std::max(most, d); }
    changed += most > 2;
  }
  const double n = double(after.size() / 4);
  printf("picture %s: mean change %.2f of 255, %.1f %% of the pixels changed, %.2f %% not written\n", name, sum / n / 3, 100. * double(changed) / n, 100. * double(untouched) / n);
  std::ofstream(std::string(name) + ".rgba", std::ios::binary).write(reinterpret_cast<const char*>(after.data()), std::streamsize(after.size()));
  return double(untouched) < .01 * n && changed;
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) return printf("FAILED: standin|nvidia 11|12 [preset]\n"), 2;
  freopen("result.txt", "w", stdout);
  setvbuf(stdout, nullptr, _IONBF, 0);
  standin = !strcmp(argv[1], "standin");
  nr::Look look;
  if (argc > 3) look.preset = atoi(argv[3]);
  load();
  printf("DLSS 5 test: %s, Direct3D %s, picture %ux%u, depth and motion %ux%u, preset %d\n", argv[1], argv[2], in.width, in.height, in.guide_width, in.guide_height, look.preset);
  wchar_t path[MAX_PATH]{};
  if (standin) {
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    *(wcsrchr(path, L'\\') + 1) = 0;
    core = LoadLibraryW((std::wstring(path) + L"_nvngx.dll").c_str());
  } else {
    core = aco::ngx::core_module();
  }
  if (!core) printf("FAILED: no NGX core\n"), give_up();
  // The stand-in is for our own code only: it never meets NVIDIA's library. And NVIDIA's library is only called by the driver's own core.
  const bool library = GetFileAttributesW(L"nvngx_dlssnr.dll") != INVALID_FILE_ATTRIBUTES, ours = GetProcAddress(core, "neural_standin") != nullptr;
  if (ours != standin || library == standin) printf("FAILED: %s\n", standin ? "NVIDIA's library is here, or the core isn't the stand-in" : "no library, or the core isn't the driver's"), give_up();
  GetModuleFileNameW(core, path, MAX_PATH);
  printf("NGX core: %ls\n", path);
  D3D11 on11;
  D3D12 on12;
  Backend& b = strcmp(argv[2], "12") ? static_cast<Backend&>(on11) : on12;
  b.start();

  NVSDK_NGX_Parameter* raw{};
  must(ngx<NVSDK_NGX_Result(__cdecl*)(NVSDK_NGX_Parameter**)>(std::string("NVSDK_NGX_") + b.api + "_GetCapabilityParameters")(&raw), "capability parameters");
  Params p(raw);
  int available = -1, old_driver = -1, first = 0;
  unsigned major = 0, minor = 0;
  p.get("DLSSNR.Available", &available), p.get("DLSSNR.NeedsUpdatedDriver", &old_driver), p.get("DLSSNR.FeatureInitResult", &first);
  p.get("DLSSNR.MinDriverVersionMajor", &major), p.get("DLSSNR.MinDriverVersionMinor", &minor);
  printf("DLSS 5: available=%d, needs a newer driver=%d (from %u.%u), its first answer %s (0x%08x)\n", available, old_driver, major, minor, why(NVSDK_NGX_Result(first)), unsigned(first));
  if (available == 0) printf("REFUSED at: available\n"), give_up();

  const auto before = used(b.adapter.Get());
  nr::set_create(p, in.width, in.height, look);
  NVSDK_NGX_Handle* handle{};
  const double t = now();
  const auto made = b.create(p, &handle);
  printf("create: %.0f ms\n", now() - t);
  must(made, "create");
  if (!handle) printf("FAILED: no feature\n"), give_up();

  b.upload(0, picture), b.upload(1, depth), b.upload(2, motion(0)), b.clear();
  std::vector<double> gpu, cpu, whole;
  bool good = true;
  const auto run = [&](const char* name, UINT frames, const nr::Look& l, const std::function<void(UINT)>& prepare) {
    gpu.clear(), cpu.clear(), whole.clear();
    for (UINT i = 0; i < frames; ++i) {
      prepare(i);
      const auto r = b.evaluate(p, handle, i == 0, l);
      if (NVSDK_NGX_FAILED(r)) printf("%s, frame %u\n", name, i), must(r, "evaluate");
      if (i >= std::min(frames / 3, 8u)) gpu.push_back(b.gpu_ms), cpu.push_back(b.cpu_ms), whole.push_back(b.whole_ms);
      if (!i && !strcmp(name, "still")) printf("the first frame: %.2f ms in all\n", b.whole_ms), good &= judge("still-first", picture, b.result()), patience = 15000;
    }
    const auto middle = [](std::vector<double>& v) { std::sort(v.begin(), v.end()); return v[v.size() / 2]; };
    const double on_gpu = middle(gpu);  // sorts
    printf("time %s: GPU %.2f ms (middle of %zu; most %.2f), the call %.2f ms, with waiting %.2f ms\n", name, on_gpu, gpu.size(), gpu.back(), middle(cpu), middle(whole));
  };
  run("still", still_frames, look, [](UINT) {});
  good &= judge("still", picture, b.result());
  printf("memory: the library says %.0f MB; this program's use grew by %.0f MB\n", double(nr::memory(p)) / 1048576, double(used(b.adapter.Get()) - before) / 1048576);
  for (unsigned style = 1; style < 3; ++style) {
    auto l = look;
    l.style = style;
    const std::string name = "style-" + std::to_string(style);
    b.clear();
    run(name.c_str(), style_frames, l, [](UINT) {});
    good &= judge(name.c_str(), picture, b.result());
  }
  // Sideways, with the motion that belongs to it: from here back to where it was.
  Bytes moved = picture;
  b.upload(2, motion(-float(step))), b.clear();
  run("moving", moving_frames, look, [&](UINT i) {
    moved = shifted(picture, in.width, in.height, UINT(std::lround(double(i * step) * in.width / in.guide_width)));
    b.upload(0, moved), b.upload(1, shifted(depth, in.guide_width, in.guide_height, i * step));
  });
  good &= judge("moving", moved, b.result());
  b.release(handle);
  puts(good ? "DONE" : "FAILED: a picture wasn't written or didn't change");
  fflush(stdout);
  TerminateProcess(GetCurrentProcess(), good ? 0 : 1);  // all queues are done; no goodbyes of DLLs
}

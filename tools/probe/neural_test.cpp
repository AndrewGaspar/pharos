// Does DLSS 5 run through the driver's NGX core, under Pharos's own application number? docs/DLSS5.md, "Next steps". No game, no window: a picture from
// files (tools/lab/neural-picture), a still one and one that moves sideways, with motion and depth. Run by tools/lab/neural-test.
//   neural-test.exe standin|nvidia 11|12 [preset]       the Direct3D it uses
//   neural-test.exe standin|nvidia bridge [preset]      Direct3D 12 for a picture of Direct3D 11, as in Pharos (src/neural/bridge.h), with the time of each way
//   neural-test.exe standin|nvidia input [preset]       Direct3D 12: is it what we feed it that shifts the colours? One picture, fed in several ways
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
#include "core/log.h"
#include "neural/bridge.h"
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
DXGI_FORMAT formats[4] = {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM};
UINT pixel(int what) { return formats[what] == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4; }  // bytes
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
    const D3D12_QUERY_HEAP_DESC h{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0};
    CHECK(dev->CreateQueryHeap(&h, IID_PPV_ARGS(&clocks)));
    stamps = buffer(16, D3D12_HEAP_TYPE_READBACK);
    D3D12_DESCRIPTOR_HEAP_DESC v{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    CHECK(dev->CreateDescriptorHeap(&v, IID_PPV_ARGS(&seen)));
    v.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    CHECK(dev->CreateDescriptorHeap(&v, IID_PPV_ARGS(&unseen)));
    textures();
    ngx_init(api, dev.Get());
  }
  void textures() {  // as `formats` says now; nothing may be running
    for (int i = 0; i < 4; ++i) {
      D3D12_RESOURCE_DESC d{};
      d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, d.Width = wide(i), d.Height = tall(i), d.DepthOrArraySize = d.MipLevels = 1, d.Format = formats[i], d.SampleDesc.Count = 1;
      d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
      const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_DEFAULT};
      t[i].Reset();
      CHECK(dev->CreateCommittedResource(&where, D3D12_HEAP_FLAG_NONE, &d, resting(i), nullptr, IID_PPV_ARGS(&t[i])));
    }
    for (auto* x : {seen.Get(), unseen.Get()}) dev->CreateUnorderedAccessView(t[3].Get(), nullptr, nullptr, x->GetCPUDescriptorHandleForHeapStart());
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
  static UINT pitch(int what) { return (wide(what) * pixel(what) + 255) & ~255u; }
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
    for (size_t y = 0, row = size_t(wide(what)) * pixel(what); y < tall(what); ++y) memcpy(m + y * pitch(what), &b[y * row], row);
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
    Bytes all(size_t(in.width) * in.height * pixel(3));
    for (size_t y = 0, row = size_t(in.width) * pixel(3); y < in.height; ++y) memcpy(&all[y * row], m + y * pitch(3), row);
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

// ---- `bridge`: the picture is Direct3D 11's, the network runs on Direct3D 12. ----
int over_the_bridge(const nr::Look& look, bool fences) {
  D3D11 game;
  game.start();  // with NGX on Direct3D 11 as well, as in the game
  ComPtr<ID3D12Device> d12;
  CHECK(D3D12CreateDevice(game.adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12)));
  ngx_init("D3D12", d12.Get());
  auto* bridge = new nr::Bridge;  // its thread goes on until the process ends
  const char* const replaced = "NOTE: THE FENCES ARE REPLACED by waiting on the processor: this run says nothing about the real bridge's fences or its times";
  if (!fences) bridge->replace_fences(), puts(replaced);
  // The game's depth has a type that isn't fixed, as Origins' has.
  ComPtr<ID3D11Texture2D> depth11;
  D3D11_TEXTURE2D_DESC d;
  game.t[1]->GetDesc(&d);
  d.Format = DXGI_FORMAT_R32_TYPELESS, d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL;
  CHECK(game.dev->CreateTexture2D(&d, nullptr, &depth11));
  game.upload(1, depth), game.ctx->CopyResource(depth11.Get(), game.t[1].Get());
  const auto refused = [&](const Bytes& before) {
    printf("REFUSED at: %s: %s (0x%08x)\n", bridge->refused(), why(bridge->why()), unsigned(bridge->why()));
    if (before.empty()) give_up();
    // The game goes on with its own picture.
    game.ctx->CopyResource(game.t[3].Get(), game.t[0].Get());
    puts(game.result() == before ? "the picture is as it was" : "FAILED: the picture isn't as it was");
    give_up();
  };
  if (!bridge->start(game.dev.Get(), d12.Get(), core)) refused(Bytes());
  const auto run = [&](const Bytes& p, bool reset, int eye, float pixels, nr::Feed feed = {}) {
    game.upload(0, p);
    static float was = -1;
    if (was != pixels) game.upload(2, motion(pixels)), was = pixels;
    nr::Frame11 f;
    f.picture = game.t[0].Get(), f.depth = depth11.Get(), f.motion = game.t[2].Get(), f.guide_width = in.guide_width, f.guide_height = in.guide_height;
    f.motion_x = float(in.guide_width), f.motion_y = float(in.guide_height), f.depth_inverted = true, f.reset = reset, f.eye = eye, f.feed = feed;
    if (!bridge->run(game.ctx.Get(), f, look)) refused(p);
    game.ctx->CopyResource(game.t[3].Get(), game.t[0].Get());
  };
  // The stand-in's picture is known to the last bit: the upper left quarter twice. A picture of the frame before would show.
  const auto wrong = [&](const Bytes& p, const Bytes& got, int off = 0) {
    size_t bad = 0;
    for (UINT y = 0; y < in.height; ++y)
      for (UINT x = 0; x < in.width; ++x) {
        const bool twice = x >= in.width / 2 && y >= in.height / 2 && x < in.width / 2 * 2 && y < in.height / 2 * 2;
        const size_t from = (size_t(twice ? y - in.height / 2 : y) * in.width + (twice ? x - in.width / 2 : x)) * 4;
        int most = 0;
        for (size_t c = 0; c < 4; ++c) most = std::max(most, std::abs(int(p[from + c]) - int(got[(size_t(y) * in.width + x) * 4 + c])));
        bad += most > off;
      }
    return bad;
  };
  bool good = true;
  const auto say = [&](const char* name) {
    game.wait();
    const auto t = bridge->times();
    printf("time %s: DLSS 5 %.2f ms; copies there %.3f, way there %.3f, way back %.3f, copy back %.3f; the call on the processor %.2f ms (%u frames, the ways from %u)\n", name, t.network, t.copy_in, t.there,
           t.back, t.copy_out, t.cpu, t.frames, t.comparable);
  };
  // Each frame is looked at: every one must be this frame's, none an older one.
  Bytes p = picture;
  for (UINT i = 0; i < moving_frames; ++i) {
    p = shifted(picture, in.width, in.height, UINT(std::lround(double(i * step) * in.width / in.guide_width)));
    run(p, i == 0, 0, i ? -float(step) : 0);
    const Bytes got = game.result();
    if (const size_t bad = standin ? wrong(p, got) : 0) printf("FAILED: frame %u: %zu pixels are wrong\n", i, bad), give_up();
    if (i + 1 == moving_frames) good &= judge("moving", p, got);
  }
  (void)bridge->times();
  // Without a look in between: the times. The whole of it too, against the same frames without the bridge: Direct3D 11 may move a copy past a time stamp.
  const auto whole = [&](auto&& frame) {
    game.wait();
    const double t = now();
    for (UINT i = 0; i < 64; ++i) frame(i);
    game.wait();
    return (now() - t) / 64;
  };
  const double without = whole([&](UINT) { game.upload(0, picture), game.ctx->CopyResource(game.t[3].Get(), game.t[0].Get()); });
  const double with = whole([&](UINT i) { run(picture, i == 0, 0, 0); });
  printf("time of a whole frame: %.2f ms with the bridge, %.2f without\n", with, without);
  say("one picture");
  good &= judge("still", picture, game.result());
  printf("memory: the library says %.0f MB\n", double(bridge->memory()) / 1048576);
  for (UINT i = 0; i < 32; ++i) run(picture, i == 0, 0, 0), run(p, i == 0, 1, 0);
  say("two eyes");
  if (standin) {
    const auto seen = reinterpret_cast<void(__cdecl*)(unsigned, unsigned*, unsigned*)>(reinterpret_cast<void*>(GetProcAddress(core, "neural_standin_seen")));
    unsigned frames[2]{}, resets[2]{};
    for (int k = 0; k < 2; ++k) seen(unsigned(k + 1), &frames[k], &resets[k]);
    printf("eyes: %u frames with %u resets, %u with %u\n", frames[0], resets[0], frames[1], resets[1]);
    if (frames[0] != moving_frames + 64 + 32 || resets[0] != 3 || frames[1] != 32 || resets[1] != 1 || wrong(p, game.result())) printf("FAILED: the eyes don't have a history each\n"), good = false;
  }
  // The other ways to hand it over: the picture must come through them unhurt.
  for (const auto as : {nr::Feed::code, nr::Feed::light}) {
    const char* name = as == nr::Feed::code ? "floats" : "linear";
    for (UINT i = 0; i < 6; ++i) {
      p = shifted(picture, in.width, in.height, i * 8);
      run(p, i == 0, 0, 0, {as, true, true});
      if (const size_t bad = standin ? wrong(p, game.result(), as == nr::Feed::light) : 0) printf("FAILED: %s, frame %u: %zu pixels are wrong\n", name, i, bad), give_up();
    }
    (void)bridge->times();
    for (UINT i = 0; i < 48; ++i) run(picture, i == 0, 0, 0, {as, true, true});
    say(name);
    good &= judge(name, picture, game.result());
  }
  if (standin) {
    const auto seen = reinterpret_cast<void(__cdecl*)(unsigned, unsigned*, unsigned*)>(reinterpret_cast<void*>(GetProcAddress(core, "neural_standin_seen")));
    unsigned a[2], b[2];
    seen(1, &a[0], &a[1]);
    for (UINT i = 0; i < 5; ++i) run(picture, false, 0, 0, {nr::Feed::bytes, false, false});
    seen(1, &b[0], &b[1]);
    if (b[0] - a[0] != 5 || b[1] - a[1] != 5 || wrong(picture, game.result())) printf("FAILED: without history and depth\n"), good = false;
  }
  if (!fences) puts(replaced);
  puts(good ? "DONE" : "FAILED: a picture wasn't written or didn't change");
  return good ? 0 : 1;
}

// ---- `input`: the same picture, fed in several ways, each with a feature of its own. ----
float bright(float v) { return v <= .04045f ? v / 12.92f : std::pow((v + .055f) / 1.055f, 2.4f); }      // sRGB code to light
float code(float v) { return v <= .0031308f ? v * 12.92f : 1.055f * std::pow(v, 1 / 2.4f) - .055f; }  // and back
unsigned short to_half(float v) {
  if (!(v > 0)) return 0;
  int e;
  const float m = std::frexp(std::min(v, 65504.f), &e);
  if (e + 14 < 1) return static_cast<unsigned short>(std::lround(std::ldexp(v, 24)));
  return static_cast<unsigned short>((UINT(e + 14) << 10) + UINT(std::lround((m * 2 - 1) * 1024)));
}
float from_half(unsigned short h) {
  const int e = h >> 10 & 31, m = h & 1023;
  const float v = e ? std::ldexp(1 + float(m) / 1024, e - 15) : std::ldexp(float(m), -24);
  return h & 0x8000 ? -v : v;
}
int what_we_feed(D3D12& b, Params& p, const nr::Look& usual) {
  struct Case {
    const char* name;
    bool floats, light, every_reset, no_depth;
    float exposure;
    nr::Look look;
  };
  auto off = usual, no_tone = usual, no_structure = usual;
  off.intensity = 0, no_tone.tone = 0, no_structure.structure = 0;
  const Case cases[] = {
      {"usual", false, false, false, false, 1, usual},           // as the switch does it: finished SDR picture, 8 bits, sRGB code
      {"again", false, false, false, false, 1, usual},           // does the same thing come out twice?
      {"reset-always", false, false, true, false, 1, usual},     // without history nothing can drift
      {"floats", true, false, false, false, 1, usual},           // sRGB code in 16-bit floats, as RTX Remix
      {"linear", true, true, false, false, 1, usual},            // light instead of code: what we would see if the encoding were wrong
      {"half-exposure", false, false, false, false, .5f, usual},  // half the light: does it pull towards a brightness of its own?
      {"all-far", false, false, false, true, 1, usual},          // depth 0 everywhere: is it our made-up depth?
      {"intensity-0", false, false, false, false, 1, off},       // must give back what went in, or we misunderstand range or format
      {"tone-0", false, false, false, false, 1, no_tone},
      {"structure-0", false, false, false, false, 1, no_structure},
  };
  constexpr UINT frames = 120;
  bool good = true;
  std::ofstream curve("curve.csv");
  curve << "case,frame,r,g,b\n";
  for (const auto& c : cases) {
    formats[0] = formats[3] = c.floats ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
    b.textures();
    Bytes before = picture;
    if (c.exposure != 1)
      for (size_t i = 0; i < before.size(); ++i) if (i % 4 != 3) before[i] = static_cast<unsigned char>(std::lround(255 * code(c.exposure * bright(float(before[i]) / 255))));
    Bytes fed = before;
    if (c.floats) {
      unsigned short table[256], one = to_half(1);
      for (int i = 0; i < 256; ++i) table[i] = to_half(c.light ? bright(float(i) / 255) : float(i) / 255);
      fed.resize(before.size() * 2);
      for (size_t i = 0; i < before.size(); ++i) memcpy(&fed[i * 2], i % 4 == 3 ? &one : &table[before[i]], 2);
    }
    b.upload(0, fed), b.upload(1, c.no_depth ? Bytes(depth.size()) : depth), b.upload(2, motion(0)), b.clear();
    nr::set_create(p, in.width, in.height, c.look);
    NVSDK_NGX_Handle* h{};
    const auto made = b.create(p, &h);
    if (NVSDK_NGX_FAILED(made) || !h) printf("%s\n", c.name), must(made, "create"), give_up();
    const auto back = [&](const Bytes& raw) {  // to 8-bit code again
      if (!c.floats) return raw;
      Bytes all(raw.size() / 2);
      for (size_t i = 0; i < all.size(); ++i) {
        unsigned short v;
        memcpy(&v, &raw[i * 2], 2);
        const float f = std::clamp(from_half(v), 0.f, 1.f);
        all[i] = static_cast<unsigned char>(std::lround(255 * (c.light ? code(f) : f)));
      }
      return all;
    };
    const auto mean = [&](const Bytes& all, double (&m)[3]) {
      size_t n = 0;
      m[0] = m[1] = m[2] = 0;
      for (UINT y = 0; y < in.height; y += 4) for (UINT x = 0; x < in.width; x += 4, ++n) for (int k = 0; k < 3; ++k) m[k] += all[(size_t(y) * in.width + x) * 4 + size_t(k)];
      for (double& v : m) v /= double(n);
    };
    double was[3], now3[3];
    mean(before, was);
    printf("feed %s: goes in with %.1f %.1f %.1f; change at frame", c.name, was[0], was[1], was[2]);
    Bytes last;
    for (UINT i = 0; i < frames; ++i) {
      const auto r = b.evaluate(p, h, c.every_reset || i == 0, c.look);
      if (NVSDK_NGX_FAILED(r)) printf("\n%s, frame %u\n", c.name, i), must(r, "evaluate");
      const Bytes raw = b.result();
      last = c.floats && i + 1 < frames && i % 8 ? Bytes() : back(raw);  // the conversion is slow
      if (last.empty()) continue;
      mean(last, now3);
      curve << c.name << ',' << i << ',' << now3[0] - was[0] << ',' << now3[1] - was[1] << ',' << now3[2] - was[2] << '\n';
      if (i == 0 || i == 8 || i == 32 || i + 1 == frames) printf(" %u: %+.1f %+.1f %+.1f;", i, now3[0] - was[0], now3[1] - was[1], now3[2] - was[2]);
    }
    puts("");
    patience = 15000;
    const bool changed = judge(c.name, before, last);
    good &= changed || !c.look.intensity;
    b.release(h);
  }
  puts(good ? "DONE" : "FAILED: a picture wasn't written or didn't change");
  return good ? 0 : 1;
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) return printf("FAILED: standin|nvidia 11|12 [preset]\n"), 2;
  freopen("result.txt", "w", stdout);
  aco::log_init(L"bridge.log");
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
  const bool feed = !strcmp(argv[2], "input");
  const bool nofence = !strcmp(argv[2], "bridge-nofence");  // the stand-in only: see Bridge::replace_fences
  if (nofence && !standin) printf("FAILED: the fences are only replaced with the stand-in\n"), give_up();
  if (nofence || !strcmp(argv[2], "bridge")) {
    const int code = over_the_bridge(look, !nofence);
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), UINT(code));
  }
  D3D11 on11;
  D3D12 on12;
  Backend& b = !feed && strcmp(argv[2], "12") ? static_cast<Backend&>(on11) : on12;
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
  if (feed) {
    const int code = what_we_feed(on12, p, look);
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), UINT(code));
  }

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

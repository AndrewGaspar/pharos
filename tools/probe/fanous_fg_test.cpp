// Checks Fanous's frame generation without a game (tools/lab/fanous-fg-test): a scene of coloured boards that the camera
// passes sideways, upscaled by real DLSS calls and finished by an interface pass, as Mirage does it. The mod recognises
// its two passes by the signatures this program writes into shaders.tsv. Everything the swapchain is given is kept, so
// that a script can measure where the boards are in rendered and generated pictures.
//   fanous-fg-test.exe FRAMES KEEP [flat|walk|switch|resize|upscale|hdr|hdrswitch|hdrwrong|icons|count|auto]   KEEP: how many of the last presents are written as p<number>.ppm, 0: only timed
//   hdr: an HDR10 swapchain, the scene in PQ as Mirage has it. hdrswitch: between SDR and HDR every 90 frames. hdrwrong: hdr with a
//   maximum luminance that the interface pass doesn't use, to see that the checker notices a wrong copy without the interface.
//   icons: three magenta icons in the interface, each an indirect draw whose arguments a compute pass writes from lists in upload memory,
//   as Mirage's are. For [debug] icons=1 (src/ports/fanous_lab.cpp).
//   count: the multiplier changes every 5 s while frames are shown, then generation goes off and on again.  auto: [fg] count=auto, and the
//   program's own work per frame changes every 12 s. Both write phases.tsv for tools/lab/fanous-fg-pace and end by themselves.
//   upscale: 960x540 with a jittered camera to 1280x720, as a game with DLSS Quality.
//   resize: the swapchain is resized every 60 frames and released at the end.  flat: every 40th frame is drawn without DLSS's scene, like a menu. switch: frame generation goes off and on by its ini
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <nvsdk_ngx_defs.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>

#include "anvil12_scene.h"
#include "dlss/ngx.h"
#include "give_up.h"

using Microsoft::WRL::ComPtr;
#define CHECK(x)                                                                                             \
  do {                                                                                                       \
    const HRESULT hr_ = (x);                                                                                 \
    if (FAILED(hr_)) printf("FAILED 0x%08lx line %d: %s\n", hr_, __LINE__, #x), fflush(stdout), give_up();    \
  } while (0)
namespace {
#ifndef STAND_IN_WIDTH  // the target fanous-fg-test-4k has 3840 and 2160
#define STAND_IN_WIDTH 1280
#define STAND_IN_HEIGHT 720
#endif
constexpr UINT W = STAND_IN_WIDTH, H = STAND_IN_HEIGHT, in_flight = 2;
UINT RW = W, RH = H;  // what the scene is rendered at
ComPtr<ID3D12Device> dev;
ComPtr<ID3D12CommandQueue> queue;
ComPtr<IDXGISwapChain3> chain;
double now_ms() {
  static LARGE_INTEGER f = [] { LARGE_INTEGER v; QueryPerformanceFrequency(&v); return v; }();
  LARGE_INTEGER t; QueryPerformanceCounter(&t);
  return 1000. * double(t.QuadPart) / double(f.QuadPart);
}
void change(ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
  D3D12_RESOURCE_BARRIER x{};
  x.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
  l->ResourceBarrier(1, &x);
}

// ---- What really reaches the swapchain: DXVK's own functions, looked up before the mod hooks them ---------------------
using Present = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT);
using GetBuffer = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, REFIID, void**);
using Index = UINT(WINAPI*)(IDXGISwapChain3*);
Present real_present;
GetBuffer real_buffer;
Index real_index;
// Modes count and auto: what holds for a while. `expect` is the multiplier that has to come out, 1: no generation.
struct Phase { const char* name; const char* count; const char* enabled; double work_ms; int expect; };
constexpr Phase count_phases[]{{"2x", "2", "1", 0, 2}, {"3x", "3", "1", 0, 3}, {"4x", "4", "1", 0, 4}, {"back to 2x", "2", "1", 0, 2},
                               {"4x again", "4", "1", 0, 4}, {"off", "4", "0", 6, 1}, {"on again", "4", "1", 0, 4}};
// For 240 pictures a second: 120, 80 or 60 rendered ones. The work allows about 330, 70, 105 and 330.
constexpr Phase auto_phases[]{{"light", "auto", "1", 3, 2}, {"heavy", "auto", "1", 14, 4}, {"middling", "auto", "1", 9.3, 3}, {"light again", "auto", "1", 3, 2}};
struct Shown { double at; std::vector<BYTE> pixels; UINT w, h; };
std::vector<Shown> shown;
std::atomic<int> keep_from{INT_MAX};
struct Reader {
  ComPtr<ID3D12Device> dev;
  ComPtr<ID3D12CommandQueue> q;
  ComPtr<ID3D12CommandAllocator> a;
  ComPtr<ID3D12GraphicsCommandList> l;
  ComPtr<ID3D12Resource> back;
  ComPtr<ID3D12Fence> fence;
  UINT64 value{};
} reader;
// Every queue of the device, the mod's too: a picture is read when all they were given is done.
using CreateQueue = HRESULT(WINAPI*)(ID3D12Device*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
CreateQueue real_create_queue;
std::mutex queue_lock;
std::vector<ComPtr<ID3D12CommandQueue>> queues;
HRESULT WINAPI create_queue(ID3D12Device* d, const D3D12_COMMAND_QUEUE_DESC* desc, REFIID iid, void** out) {
  const auto hr = real_create_queue(d, desc, iid, out);
  ComPtr<ID3D12CommandQueue> q;
  if (SUCCEEDED(hr) && out && *out && SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&q)))) {
    std::lock_guard guard(queue_lock);
    queues.push_back(q);
  }
  return hr;
}
void finish_queues() {
  std::lock_guard guard(queue_lock);
  for (auto& q : queues) {
    ComPtr<ID3D12Device> d;
    ComPtr<ID3D12Fence> f;
    CHECK(q->GetDevice(IID_PPV_ARGS(&d)));
    CHECK(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)));
    CHECK(q->Signal(f.Get(), 1));
    CHECK(f->SetEventOnCompletion(1, nullptr));
  }
}
// HDR10 as the SDR picture it was made from: 400 nits are white.
BYTE sdr_of(UINT ten) {
  static const std::vector<BYTE> table = [] {
    std::vector<BYTE> t(1024);
    for (int i = 0; i < 1024; ++i) {
      const double e = pow(i / 1023., 32. / 2523), n = pow(std::max(e - 3424. / 4096, 0.) / (2413. / 128 - 2392. / 128 * e), 16384. / 2610);
      t[i] = BYTE(std::min(255., 255 * pow(n * 10000 / 400, 1 / 2.2) + .5));
    }
    return t;
  }();
  return table[ten & 1023];
}
HRESULT WINAPI spy(IDXGISwapChain* sc, UINT interval, UINT flags) {
  Shown s{now_ms(), {}, 0, 0};
  if (int(shown.size()) >= keep_from) {
    finish_queues();
    ComPtr<IDXGISwapChain3> sc3;
    ComPtr<ID3D12Resource> bb;
    CHECK(sc->QueryInterface(IID_PPV_ARGS(&sc3)));
    CHECK(real_buffer(sc, real_index(sc3.Get()), IID_PPV_ARGS(&bb)));
    auto d = bb->GetDesc();
    const UINT pitch = (UINT(d.Width) * 4 + 255) & ~255u;
    auto& r = reader;
    if (!r.back) {
      D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
      D3D12_RESOURCE_DESC b{};
      b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, b.Width = UINT64(pitch) * d.Height, b.Height = b.DepthOrArraySize = b.MipLevels = 1;
      b.SampleDesc.Count = 1, b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
      CHECK(r.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&r.back)));
    }
    CHECK(r.a->Reset());
    CHECK(r.l->Reset(r.a.Get(), nullptr));
    change(r.l.Get(), bb.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION from{bb.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, to{r.back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    to.PlacedFootprint = {0, {d.Format, UINT(d.Width), d.Height, 1, pitch}};
    r.l->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    change(r.l.Get(), bb.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    CHECK(r.l->Close());
    ID3D12CommandList* one[]{r.l.Get()};
    r.q->ExecuteCommandLists(1, one);
    CHECK(r.q->Signal(r.fence.Get(), ++r.value));
    CHECK(r.fence->SetEventOnCompletion(r.value, nullptr));
    BYTE* p{};
    CHECK(r.back->Map(0, nullptr, reinterpret_cast<void**>(&p)));
    s.w = UINT(d.Width), s.h = d.Height;
    s.pixels.resize(size_t(s.w) * s.h * 3);
    for (UINT y = 0; y < s.h; ++y)
      for (UINT x = 0; x < s.w; ++x) {
        auto* to = &s.pixels[3 * (size_t(y) * s.w + x)];
        memcpy(to, p + size_t(y) * pitch + 4 * x, 3);
        if (d.Format != DXGI_FORMAT_R10G10B10A2_UNORM) continue;
        UINT v;
        memcpy(&v, p + size_t(y) * pitch + 4 * x, 4);
        for (int c = 0; c < 3; ++c) to[c] = sdr_of(v >> (10 * c));
      }
    r.back->Unmap(0, nullptr);
  }
  shown.push_back(std::move(s));
  return real_present(sc, interval, flags);
}
HWND window(const wchar_t* title) {
  static const ATOM once = [] {
    WNDCLASSW c{};
    c.lpfnWndProc = DefWindowProcW, c.hInstance = GetModuleHandleW(nullptr), c.lpszClassName = L"fanous-fg-test";
    return RegisterClassW(&c);
  }();
  (void)once;
  return CreateWindowW(L"fanous-fg-test", title, WS_POPUP | WS_VISIBLE, 0, 0, W, H, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
}
template <class Device>
ComPtr<IDXGISwapChain3> swapchain(IDXGIFactory2* factory, Device* q, HWND hwnd, DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM) {
  DXGI_SWAP_CHAIN_DESC1 d{};
  d.Width = W, d.Height = H, d.Format = format, d.SampleDesc.Count = 1;
  d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, d.BufferCount = 3, d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  ComPtr<IDXGISwapChain1> one;
  CHECK(factory->CreateSwapChainForHwnd(q, hwnd, &d, nullptr, nullptr, &one));
  ComPtr<IDXGISwapChain3> three;
  CHECK(one.As(&three));
  return three;
}
void watch_swapchain() {
  wchar_t path[MAX_PATH]{};
  GetSystemDirectoryW(path, MAX_PATH);
  const auto d3d12 = LoadLibraryW((std::wstring(path) + L"\\d3d12.dll").c_str());
  const auto make = reinterpret_cast<decltype(&D3D12CreateDevice)>(GetProcAddress(d3d12, "D3D12CreateDevice"));
  const auto factory_fn = reinterpret_cast<decltype(&CreateDXGIFactory1)>(GetProcAddress(LoadLibraryW(L"dxgi.dll"), "CreateDXGIFactory1"));
  ComPtr<IDXGIFactory2> factory;
  CHECK(factory_fn(IID_PPV_ARGS(&factory)));
  ComPtr<IDXGIAdapter> adapter;
  CHECK(factory->EnumAdapters(0, &adapter));
  CHECK(make(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&reader.dev)));
  D3D12_COMMAND_QUEUE_DESC qd{};
  CHECK(reader.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&reader.q)));
  CHECK(reader.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&reader.a)));
  CHECK(reader.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, reader.a.Get(), nullptr, IID_PPV_ARGS(&reader.l)));
  CHECK(reader.l->Close());
  CHECK(reader.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&reader.fence)));
  const HWND hwnd = window(L"first");
  {
    void** table = *reinterpret_cast<void***>(reader.dev.Get());
    real_create_queue = reinterpret_cast<CreateQueue>(table[8]);
    DWORD old;
    VirtualProtect(&table[8], 8, PAGE_READWRITE, &old);
    table[8] = reinterpret_cast<void*>(&create_queue);
    VirtualProtect(&table[8], 8, old, &old);
  }
  {
    auto sc = swapchain(factory.Get(), reader.q.Get(), hwnd);
    void** table = *reinterpret_cast<void***>(sc.Get());
    real_present = reinterpret_cast<Present>(table[8]);
    real_buffer = reinterpret_cast<GetBuffer>(table[9]);
    real_index = reinterpret_cast<Index>(table[36]);
    DWORD old;
    VirtualProtect(&table[8], 8, PAGE_READWRITE, &old);
    table[8] = reinterpret_cast<void*>(&spy);
    VirtualProtect(&table[8], 8, old, &old);
  }
  DestroyWindow(hwnd);
}

// ---- The scene --------------------------------------------------------------------------------------------------------
const char hlsl[] = R"(
cbuffer Camera : register(b0, space1) { float4 camera[160]; }
Texture2D<float4> uiImage : register(t0, space4);
Texture2D<float4> scenePicture : register(t1, space4);
cbuffer Display : register(b0, space4) { float4 adjustment; float4 moving; }
SamplerState linearClamp : register(s2, space98);
struct Coord { float4 position : SV_Position; float2 uv : TEXCOORD0; };
Coord vs(uint id : SV_VertexID) {
  Coord o; o.uv = float2((id << 1) & 2, id & 2); o.position = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1); return o;
}
float noise(float2 p) {
  float2 i = floor(p), f = frac(p); f = f * f * (3 - 2 * f);
  float4 h = frac(sin(float4(dot(i, float2(127.1, 311.7)), dot(i + float2(1, 0), float2(127.1, 311.7)),
                             dot(i + float2(0, 1), float2(127.1, 311.7)), dot(i + 1, float2(127.1, 311.7)))) * 43758.5);
  return lerp(lerp(h.x, h.y, f.x), lerp(h.z, h.w, f.x), f.y);
}
static const float m1 = 2610. / 16384., m2 = 2523. / 32., c1 = 3424. / 4096., c2 = 2413. / 128., c3 = 2392. / 128.;
float3 pq(float3 nits) { float3 n = pow(saturate(nits / 10000), m1); return pow((c1 + c2 * n) / (1 + c3 * n), m2); }
float3 light(float3 v) { float3 e = pow(saturate(v), 1 / m2); return pow(max(e - c1, 0) / (c2 - c3 * e), 1 / m1) * 10000; }
struct Outputs { float4 color : SV_Target0; float2 motion : SV_Target1; float depth : SV_Target2; };
Outputs scene(Coord v) {
  float4 clip = float4(v.uv * float2(2, -2) + float2(-1, 1), .01, 1);
  float4 view = float4(dot(clip, camera[69]), dot(clip, camera[70]), dot(clip, camera[71]), dot(clip, camera[72]));
  float3 ray = view.xyz / view.w;
  float3 eye = float3(camera[6].w, camera[7].w, camera[8].w);
  float3 dir = float3(dot(ray, camera[6].xyz), dot(ray, camera[7].xyz), dot(ray, camera[8].xyz));
  float t = (-40 - eye.y) / dir.y;
  float3 hit = eye + t * dir, before = hit;
  float n = .5 * noise(hit.xz * 2) + .5 * noise(hit.xz * 7);
  float3 color = float3(.25, .3, .35) + .25 * n;
  float ground = dir.z < 0 ? -eye.z / dir.z : 1e9;
  if (ground > 0 && ground < t) {
    t = ground; hit = before = eye + t * dir;
    n = .5 * noise(hit.xy * 3) + .5 * noise(hit.xy * 11);
    color = float3(.3, .27, .2) + .25 * n;
  }
  // Boards every 4 m: red at 6 m, green at 14 m, and one blue one at 9 m that moves by itself.
  for (int i = 0; i < 2; i++) {
    float d = i ? -14 : -6, s = (d - eye.y) / dir.y;
    float3 p = eye + s * dir;
    float x = p.x - 4 * round(p.x / 4);
    if (s < t && abs(x) < .35 && p.z > 0 && p.z < (i ? 2.6 : 1.4)) {
      t = s; hit = before = p;
      color = (i ? float3(.05, .8, .05) : float3(.8, .05, .05)) * (.8 + .2 * noise(p.xz * 20));
    }
  }
  {
    float s = (-9 - eye.y) / dir.y;
    float3 p = eye + s * dir;
    if (s < t && abs(p.x - moving.x) < .3 && p.z > 1.7 && p.z < 2.5) {
      t = s; hit = p; before = p - float3(moving.y, 0, 0);
      color = float3(.05, .05, .8) * (.8 + .2 * noise((p.xz - float2(moving.x, 0)) * 20));
    }
  }
  float4 h = float4(before, 1);
  float3 prev = float3(dot(h, camera[38]), dot(h, camera[39]), dot(h, camera[41]));
  Outputs o;
  o.color = float4(adjustment.z > 0 ? pq(400 * pow(color, 2.2)) : color, 1);
  o.motion = (prev.xy / prev.z * float2(.5, -.5) + .5 - v.uv) * moving.zw;
  h = float4(hit, 1);
  o.depth = dot(h, camera[32]) / dot(h, camera[33]);
  return o;
}
RWByteAddressBuffer sink : register(u0, space5);
[numthreads(16, 16, 1)] void inputs(uint3 id : SV_DispatchThreadID) { if (camera[0].x == 12345) sink.Store(0, id.x); }
// The pass that writes the arguments of the interface's draws, one object each, with the reads of Mirage's
// FillBatchInstanceBufferClusteredIndexedNoCulling.
cbuffer Pass : register(b0, space2) { uint4 pass_rows[32]; }
StructuredBuffer<float4> records : register(t0, space2);
cbuffer Count : register(b0, space3) { uint4 count_rows[1]; }
struct Batch { uint start, unused, first; };
StructuredBuffer<Batch> batches : register(t0, space3);
StructuredBuffer<uint> elements : register(t1, space3);
RWBuffer<uint> arguments : register(u0, space3);
[numthreads(64, 1, 1)] void fill_arguments(uint3 id : SV_DispatchThreadID) {
  if (id.x >= count_rows[0].x) return;
  Batch b = batches[elements[id.x] >> 16];
  uint at = 5 * id.x;
  arguments[at] = 6; arguments[at + 1] = 1; arguments[at + 2] = 0; arguments[at + 3] = 0; arguments[at + 4] = b.start + id.x - b.first;
}
struct Icon { float4 position : SV_Position; };
Icon icon_vs(uint corner : SV_VertexID, uint object : OBJECT) {
  uint record = pass_rows[19].y + 2 * object;
  float4 centre = float4(records[asuint(records[record].w)].xyz, 1);
  float4 clip = float4(dot(centre, camera[30]), dot(centre, camera[31]), dot(centre, camera[32]), dot(centre, camera[33]));
  Icon o;
  o.position = float4(clip.xy / clip.w + (float2(corner & 1, corner >> 1) * 2 - 1) * float2(12 / 640., 12 / 360.), 0, 1);
  return o;
}
float4 icon_ps(Icon i) : SV_Target { return float4(1, 0, 1, 1); }
float4 compose(Coord v) : SV_Target {
  float4 color = scenePicture.SampleLevel(linearClamp, v.uv, 0);
  if (adjustment.z < 0) { float4 over = uiImage.SampleLevel(linearClamp, v.uv, 0); color = lerp(color, over, over.a); }
  // The interface: yellow bars that stand still in both eyes.
  int2 p = int2(v.position.xy);
  if (p.y >= 60 && p.y < 100 && p.x >= 440 && p.x < 840 && (p.x / 10) % 2 == 0) color = float4(1, 1, 0, 1);
  color.rgb = pow(abs((color.rgb - .5) * adjustment.y + .5), adjustment.x);
  return color;
}
// Mirage's in HDR: the scene is rolled off from 90 % of the maximum luminance, the interface isn't.
float4 compose_hdr(Coord v) : SV_Target {
  float most = min(adjustment.w, 200);
  float3 nits = light(scenePicture.SampleLevel(linearClamp, v.uv, 0).rgb);
  nits = nits < .9 * most ? nits : most - .1 * most * exp((.9 * most - nits) / (.1 * most));
  int2 p = int2(v.position.xy);
  if (p.y >= 60 && p.y < 100 && p.x >= 440 && p.x < 840 && (p.x / 10) % 2 == 0) nits = float3(400, 400, 0);
  return float4(pq(nits), 1);
})";
ComPtr<ID3DBlob> compile(const char* entry, const char* profile) {
  ComPtr<ID3DBlob> out, errors;
  if (FAILED(D3DCompile(hlsl, sizeof(hlsl) - 1, "scene", nullptr, nullptr, entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &out, &errors)))
    printf("FAILED: %s: %s\n", entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?"), fflush(stdout), give_up();
  return out;
}
std::string signature_of(ID3DBlob* code) {
  std::string s;
  for (int i = 0; i < 16; ++i) {
    char two[3];
    snprintf(two, 3, "%02x", static_cast<const BYTE*>(code->GetBufferPointer())[4 + i]);
    s += two;
  }
  return s;
}
ComPtr<ID3D12Resource> texture(DXGI_FORMAT f, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state, UINT w, UINT h) {
  D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, d.Width = w, d.Height = h, d.DepthOrArraySize = d.MipLevels = 1;
  d.Format = f, d.SampleDesc.Count = 1, d.Flags = flags;
  ComPtr<ID3D12Resource> r;
  CHECK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)));
  return r;
}
ComPtr<ID3D12Resource> bytes(D3D12_HEAP_TYPE type, UINT64 n, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
  D3D12_HEAP_PROPERTIES hp{type};
  D3D12_RESOURCE_DESC b{};
  b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, b.Width = n, b.Height = b.DepthOrArraySize = b.MipLevels = 1;
  b.SampleDesc.Count = 1, b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, b.Flags = flags;
  ComPtr<ID3D12Resource> r;
  CHECK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &b, state, nullptr, IID_PPV_ARGS(&r)));
  return r;
}
// Mirage's 2560-byte camera block, the rows the mod uses.
// The previous matrix holds this frame's jitter, as the game's own does.
void fill(float (*c)[4], const Camera& now, const Camera& before, double jx, double jy) {
  memset(c, 0, 2560);
  const auto put = [&](int row, const M& m) {
    for (int i = 0; i < 16; ++i) c[row + i / 4][i % 4] = float(m.m[i / 4][i % 4]);
  };
  const M p = lens(fx, fy, jx, jy);
  for (int i = 0; i < 3; ++i) c[2][i] = float(now.eye[i]), c[3][i] = float(before.eye[i]);
  put(6, now.to_world()), put(10, before.to_world()), put(18, now.to_view()), put(22, now.rotation().turned());
  put(26, p), put(30, p * now.to_view()), put(34, p * now.rotation().turned()), put(38, p * before.to_view());
  put(42, p * before.rotation().turned()), put(46, before.to_world() * unlens(fx, fy, jx, jy)), put(58, p * now.to_view());
  put(69, unlens(fx, fy, jx, jy)), put(73, now.to_world() * unlens(fx, fy, jx, jy)), put(77, now.rotation() * unlens(fx, fy, jx, jy));
}
template <class Fn>
Fn ngx_export(const char* name) {
  const auto fn = reinterpret_cast<Fn>(GetProcAddress(aco::ngx::core_module(), name));
  if (!fn) printf("FAILED: no %s\n", name), fflush(stdout), give_up();
  return fn;
}
void ini(const char* section, const char* key, const char* value) {
  char path[MAX_PATH]{};
  GetFullPathNameA("fanous.ini", MAX_PATH, path, nullptr);
  WritePrivateProfileStringA(section, key, value, path);
}
}  // namespace

int main(int argc, char** argv) {
  const int frames = argc > 1 ? atoi(argv[1]) : 200, keep = argc > 2 ? atoi(argv[2]) : 0;
  const std::string mode = argc > 3 ? argv[3] : "walk";
  if (mode == "upscale") RW = W * 3 / 4, RH = H * 3 / 4;
  const bool hdr_mode = mode.starts_with("hdr");
  bool hdr = hdr_mode;
  freopen("result.txt", "w", stdout);  // Proton doesn't pass the output on
  setvbuf(stdout, nullptr, _IONBF, 0);
  const auto vs = compile("vs", "vs_5_1"), scene_ps = compile("scene", "ps_5_1"), cs = compile("inputs", "cs_5_1"), ui = compile("compose", "ps_5_1"), ui_hdr = compile("compose_hdr", "ps_5_1");
  {
    std::ofstream list("shaders.tsv", std::ios::binary);
    list << signature_of(cs.Get()) << "\tCS/upscaleutils.hlsl/CS_GeneralUpscalePreprocess\tGeneralUpscalePreprocessMotion, CS_GeneralUpscalePreprocess\n"
         << signature_of(ui.Get()) << "\tPS/uicompositing.hlsl/PS_ShadePixel\tCompositeTextureInvSrcAlpha, PS_ShadePixel\n"
         << signature_of(ui_hdr.Get()) << "\tPS/uicompositing.hlsl/PS_ShadePixel\tCompositeTextureInvSrcAlphaHDR, PS_ShadePixel\n";
  }
  const bool icons = mode == "icons";
  const auto fill_cs = compile("fill_arguments", "cs_5_1"), icon_vs = compile("icon_vs", "vs_5_1"), icon_ps = compile("icon_ps", "ps_5_1");
  if (icons)
    std::ofstream("shaders.tsv", std::ios::binary | std::ios::app)
        << signature_of(fill_cs.Get()) << "\tCS/instanceculling.hlsl/CS_Main\tFillBatchInstanceBufferClusteredIndexedNoCulling, CS_Main\n";
  watch_swapchain();
  wchar_t own[MAX_PATH]{};
  GetFullPathNameW(L"d3d12.dll", MAX_PATH, own, nullptr);
  const auto mod = LoadLibraryW(own);
  const auto make = mod ? reinterpret_cast<decltype(&D3D12CreateDevice)>(GetProcAddress(mod, "D3D12CreateDevice")) : nullptr;
  if (!make) printf("FAILED: no mod\n"), give_up();
  const auto factory_fn = reinterpret_cast<decltype(&CreateDXGIFactory1)>(GetProcAddress(GetModuleHandleW(L"dxgi.dll"), "CreateDXGIFactory1"));
  ComPtr<IDXGIFactory2> factory;
  ComPtr<IDXGIAdapter> adapter;
  CHECK(factory_fn(IID_PPV_ARGS(&factory)));
  CHECK(factory->EnumAdapters(0, &adapter));
  CHECK(make(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)));
  D3D12_COMMAND_QUEUE_DESC qd{};
  CHECK(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));

  using Init = NVSDK_NGX_Result (*)(unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version, const NVSDK_NGX_FeatureCommonInfo*);
  using Caps = NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter**);
  using CreateFeature = NVSDK_NGX_Result (*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
  using Evaluate = NVSDK_NGX_Result (*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, void*);
  wchar_t folder[MAX_PATH]{};
  GetCurrentDirectoryW(MAX_PATH, folder);
  auto r = ngx_export<Init>("NVSDK_NGX_D3D12_Init")(0x46414e4f5553ull, folder, dev.Get(), NVSDK_NGX_Version_API, nullptr);
  printf("ngx %s\n", aco::ngx::result_str(r));
  NVSDK_NGX_Parameter* raw{};
  r = ngx_export<Caps>("NVSDK_NGX_D3D12_GetCapabilityParameters")(&raw);
  if (NVSDK_NGX_FAILED(r) || !raw) printf("FAILED: capabilities %s\n", aco::ngx::result_str(r)), fflush(stdout), give_up();

  // As the game: every descriptor through the device's own calls, one table per space.
  D3D12_DESCRIPTOR_RANGE camera_range{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 1, 0};
  D3D12_DESCRIPTOR_RANGE ui_ranges[2]{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 4, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 4, 2}};
  D3D12_DESCRIPTOR_RANGE sink_range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 5, 0};
  D3D12_ROOT_PARAMETER params[3]{};
  for (auto& p : params) p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  params[0].DescriptorTable = {1, &camera_range}, params[1].DescriptorTable = {2, ui_ranges}, params[2].DescriptorTable = {1, &sink_range};
  D3D12_STATIC_SAMPLER_DESC sampler{};
  sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT, sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  sampler.MaxLOD = D3D12_FLOAT32_MAX, sampler.ShaderRegister = 2, sampler.RegisterSpace = 98, sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
  sampler.MaxAnisotropy = 1;
  D3D12_ROOT_SIGNATURE_DESC rd{3, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ComPtr<ID3DBlob> blob;
  const auto encode = reinterpret_cast<decltype(&D3D12SerializeRootSignature)>(GetProcAddress(mod, "D3D12SerializeRootSignature"));
  CHECK(encode(&rd, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, nullptr));
  ComPtr<ID3D12RootSignature> root;
  CHECK(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
  ComPtr<ID3D12PipelineState> draw_scene, prepare, compose, compose_hdr;
  D3D12_GRAPHICS_PIPELINE_STATE_DESC gd{};
  gd.pRootSignature = root.Get(), gd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()}, gd.PS = {scene_ps->GetBufferPointer(), scene_ps->GetBufferSize()};
  gd.SampleDesc.Count = 1, gd.SampleMask = ~0u, gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID, gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  for (auto& t : gd.BlendState.RenderTarget) t.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE, gd.NumRenderTargets = 3;
  constexpr auto sdr_format = DXGI_FORMAT_R8G8B8A8_UNORM, hdr_format = DXGI_FORMAT_R10G10B10A2_UNORM;
  gd.RTVFormats[0] = hdr_mode ? hdr_format : sdr_format, gd.RTVFormats[1] = DXGI_FORMAT_R16G16_FLOAT, gd.RTVFormats[2] = DXGI_FORMAT_R32_FLOAT;
  CHECK(dev->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&draw_scene)));
  gd.PS = {ui->GetBufferPointer(), ui->GetBufferSize()}, gd.NumRenderTargets = 1, gd.RTVFormats[1] = gd.RTVFormats[2] = DXGI_FORMAT_UNKNOWN;
  gd.RTVFormats[0] = sdr_format;
  CHECK(dev->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&compose)));
  gd.PS = {ui_hdr->GetBufferPointer(), ui_hdr->GetBufferSize()}, gd.RTVFormats[0] = hdr_format;
  CHECK(dev->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&compose_hdr)));
  D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
  cd.pRootSignature = root.Get(), cd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
  CHECK(dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&prepare)));

  constexpr auto readable = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
  auto color = texture(hdr_mode ? hdr_format : sdr_format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, readable, RW, RH);
  auto motion = texture(DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, readable, RW, RH);
  auto depth = texture(DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, readable, RW, RH);
  auto upscaled = texture(hdr_mode ? hdr_format : sdr_format, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, W, H);
  auto sink = bytes(D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
  D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE}, td{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 16};
  ComPtr<ID3D12DescriptorHeap> heap, targets;
  CHECK(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)));
  CHECK(dev->CreateDescriptorHeap(&td, IID_PPV_ARGS(&targets)));
  const UINT step = dev->GetDescriptorHandleIncrementSize(hd.Type), target_step = dev->GetDescriptorHandleIncrementSize(td.Type);
  const auto cpu = [&](UINT i) { return D3D12_CPU_DESCRIPTOR_HANDLE{heap->GetCPUDescriptorHandleForHeapStart().ptr + i * step}; };
  const auto gpu = [&](UINT i) { return D3D12_GPU_DESCRIPTOR_HANDLE{heap->GetGPUDescriptorHandleForHeapStart().ptr + i * step}; };
  const auto target = [&](UINT i) { return D3D12_CPU_DESCRIPTOR_HANDLE{targets->GetCPUDescriptorHandleForHeapStart().ptr + i * target_step}; };
  dev->CreateRenderTargetView(color.Get(), nullptr, target(0));
  dev->CreateRenderTargetView(motion.Get(), nullptr, target(1));
  dev->CreateRenderTargetView(depth.Get(), nullptr, target(2));

  const HWND hwnd = window(L"scene");
  chain = swapchain(factory.Get(), queue.Get(), hwnd, hdr ? hdr_format : sdr_format);
  const auto announce = [&] {
    const auto space = hdr ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    UINT can{};
    CHECK(chain->CheckColorSpaceSupport(space, &can));
    printf("colour space %d: support %u, set 0x%08lx\n", int(space), can, chain->SetColorSpace1(space));
  };
  if (hdr) announce();
  ComPtr<ID3D12Resource> buffers[3];
  const auto open_buffers = [&] {
    for (UINT i = 0; i < 3; ++i) {
      CHECK(chain->GetBuffer(i, IID_PPV_ARGS(&buffers[i])));
      const auto d = buffers[i]->GetDesc();
      if (d.Width != W || d.Height != H) printf("FAILED: the game's buffer is %llux%u\n", d.Width, d.Height), give_up();
      dev->CreateRenderTargetView(buffers[i].Get(), nullptr, target(3 + i));
    }
  };
  open_buffers();
  struct Slot {
    ComPtr<ID3D12CommandAllocator> allocator[2];
    ComPtr<ID3D12GraphicsCommandList> list[2];  // the scene and DLSS, then the interface: separate lists, as Mirage has them
    ComPtr<ID3D12Resource> constants;
    BYTE* mapped{};
    UINT64 done{};
  } slots[in_flight];
  for (UINT i = 0; i < in_flight; ++i) {
    auto& s = slots[i];
    for (int k = 0; k < 2; ++k) {
      CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator[k])));
      CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.allocator[k].Get(), nullptr, IID_PPV_ARGS(&s.list[k])));
      CHECK(s.list[k]->Close());
    }
    s.constants = bytes(D3D12_HEAP_TYPE_UPLOAD, 4096, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
    CHECK(s.constants->Map(0, nullptr, reinterpret_cast<void**>(&s.mapped)));
    const UINT base = 8 * i;
    D3D12_CONSTANT_BUFFER_VIEW_DESC cb{s.constants->GetGPUVirtualAddress(), 2560};
    dev->CreateConstantBufferView(&cb, cpu(base));
    dev->CreateShaderResourceView(color.Get(), nullptr, cpu(base + 1));
    dev->CreateShaderResourceView(upscaled.Get(), nullptr, cpu(base + 2));
    cb = {s.constants->GetGPUVirtualAddress() + 2560, 256};
    dev->CreateConstantBufferView(&cb, cpu(base + 3));
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format = DXGI_FORMAT_R32_TYPELESS, ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER, ud.Buffer.NumElements = 64, ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    dev->CreateUnorderedAccessView(sink.Get(), nullptr, &ud, cpu(base + 4));
  }
  // The interface's own image and its three icons at known places in the world, at 6, 9 and 14 m.
  ComPtr<ID3D12Resource> layer, lists, icon_arguments;
  ComPtr<ID3D12RootSignature> icon_root;
  ComPtr<ID3D12PipelineState> fill_state, icon_state;
  ComPtr<ID3D12CommandSignature> indirect;
  if (icons) {
    layer = texture(sdr_format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, W, H);
    dev->CreateRenderTargetView(layer.Get(), nullptr, target(10));
    for (UINT i = 0; i < in_flight; ++i) dev->CreateShaderResourceView(layer.Get(), nullptr, cpu(8 * i + 1));
    icon_arguments = bytes(D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    lists = bytes(D3D12_HEAP_TYPE_UPLOAD, 8192, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
    BYTE* at{};
    CHECK(lists->Map(0, nullptr, reinterpret_cast<void**>(&at)));
    memset(at, 0, 8192);
    const auto word = [&](UINT where, UINT v) { memcpy(at + where, &v, 4); };
    const auto place = [&](UINT where, float a, float b, float c, UINT d) { const float v[3]{a, b, c}; memcpy(at + where, v, 12); word(where + 12, d); };
    // 0: the pass's constants, 512: the count, 768: batches, 1024: elements, 1280: which object an instance is, 1536: indices, 4096: records.
    word(19 * 16 + 4, 8);          // records begin at row 8
    word(512, 3);
    word(768, 5), word(768 + 8, 0);              // the first batch: objects 5 and 6
    word(768 + 12, 20), word(768 + 12 + 8, 2);   // the second one: object 20
    word(1024 + 8, 1 << 16);
    for (UINT i = 0; i < 32; ++i) word(1280 + 4 * i, i);
    const UINT16 corners[6]{0, 1, 2, 2, 1, 3};
    memcpy(at + 1536, corners, sizeof(corners));
    const UINT objects[3]{5, 6, 20};
    const float places[3][3]{{frames * .06f - .8f, -6, 2.1f}, {frames * .06f + .9f, -9, 1.2f}, {frames * .06f - .3f, -14, 3.6f}};
    for (UINT i = 0; i < 3; ++i) {
      word(4096 + 16 * (8 + 2 * objects[i]) + 12, 100 + 2 * i);
      // Its world matrix, half a metre beside the bounds' centre so that the log can't mix them up. Only the log reads it.
      word(4096 + 16 * (8 + 2 * objects[i]) + 4, 110 + 3 * i);
      for (UINT k = 0; k < 3; ++k) {
        const float turned[4]{k == 0 ? 1.f : 0.f, k == 1 ? 1.f : 0.f, k == 2 ? 1.f : 0.f, places[i][k] + (k == 0 ? .5f : 0.f)};
        memcpy(at + 4096 + 16 * (110 + 3 * i + k), turned, 16);
      }
      place(4096 + 16 * (100 + 2 * i), places[i][0], places[i][1], places[i][2], 0x3c00);  // radius 1 as a half
      place(4096 + 16 * (101 + 2 * i), .5f, .25f, .125f, 0);
      printf("icon %u object %u at %.3f %.3f %.3f\n", i, objects[i], places[i][0], places[i][1], places[i][2]);
    }
    const auto va = lists->GetGPUVirtualAddress();
    const auto constants = [&](UINT where, UINT size, UINT slot) { const D3D12_CONSTANT_BUFFER_VIEW_DESC c{va + where, size}; dev->CreateConstantBufferView(&c, cpu(slot)); };
    const auto view = [&](UINT where, UINT stride, UINT n, UINT slot) {
      D3D12_SHADER_RESOURCE_VIEW_DESC d{};
      d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER, d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      d.Buffer = {where / stride, n, stride, D3D12_BUFFER_SRV_FLAG_NONE};
      dev->CreateShaderResourceView(lists.Get(), &d, cpu(slot));
    };
    constants(0, 512, 40), view(4096, 16, 256, 41);
    constants(512, 256, 42), view(768, 12, 2, 43), view(1024, 4, 16, 44);
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format = DXGI_FORMAT_R32_UINT, ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER, ud.Buffer.NumElements = 64;
    dev->CreateUnorderedAccessView(icon_arguments.Get(), nullptr, &ud, cpu(45));
    D3D12_DESCRIPTOR_RANGE two[2]{{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 2, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 2, 1}};
    D3D12_DESCRIPTOR_RANGE three[3]{{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 3, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 3, 1}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 3, 3}};
    D3D12_ROOT_PARAMETER ip[3]{};
    for (auto& q : ip) q.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    ip[0].DescriptorTable = {1, &camera_range}, ip[1].DescriptorTable = {2, two}, ip[2].DescriptorTable = {3, three};
    const D3D12_ROOT_SIGNATURE_DESC ird{3, ip, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    CHECK(encode(&ird, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, nullptr));
    CHECK(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&icon_root)));
    cd.pRootSignature = icon_root.Get(), cd.CS = {fill_cs->GetBufferPointer(), fill_cs->GetBufferSize()};
    CHECK(dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&fill_state)));
    const D3D12_INPUT_ELEMENT_DESC object{"OBJECT", 0, DXGI_FORMAT_R32_UINT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1};
    gd.pRootSignature = icon_root.Get(), gd.VS = {icon_vs->GetBufferPointer(), icon_vs->GetBufferSize()}, gd.PS = {icon_ps->GetBufferPointer(), icon_ps->GetBufferSize()};
    gd.InputLayout = {&object, 1}, gd.RTVFormats[0] = sdr_format;
    CHECK(dev->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&icon_state)));
    const D3D12_INDIRECT_ARGUMENT_DESC argument{D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED};
    const D3D12_COMMAND_SIGNATURE_DESC sd{sizeof(D3D12_DRAW_INDEXED_ARGUMENTS), 1, &argument, 0};
    CHECK(dev->CreateCommandSignature(&sd, nullptr, IID_PPV_ARGS(&indirect)));
  }
  ComPtr<ID3D12Fence> fence;
  UINT64 value{};
  CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));

  NVSDK_NGX_Handle* dlss{};
  const auto evaluate = ngx_export<Evaluate>("NVSDK_NGX_D3D12_EvaluateFeature");
  double x = 0, last_x = 0, blue = 1, last_blue = 1;
  std::ofstream truth("truth.tsv");
  const bool by_time = mode == "count" || mode == "auto";
  const Phase* phases = mode == "auto" ? auto_phases : count_phases;
  const int phase_count = mode == "auto" ? int(std::size(auto_phases)) : int(std::size(count_phases));
  int phase = -1;
  double phase_end = 0;
  std::vector<double> game_frames;
  std::ofstream phase_list;
  if (by_time) phase_list.open("phases.tsv"), phase_list.precision(12);
  for (int n = 0; n < frames; ++n) {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
    if (by_time) {
      if (now_ms() >= phase_end) {
        if (++phase == phase_count) break;
        ini("fg", "count", phases[phase].count), ini("fg", "enabled", phases[phase].enabled);
        const double begin = now_ms();
        phase_end = begin + (mode == "auto" ? 12000 : 5000);
        phase_list << phases[phase].name << '\t' << phases[phase].expect << '\t' << begin << '\t' << phase_end << '\n';
      }
      for (const double end = now_ms() + phases[phase].work_ms; now_ms() < end;) YieldProcessor();
      game_frames.push_back(now_ms());
    }
    if (keep && n == frames - keep / 2) keep_from = int(shown.size());
    if (mode == "switch" && n == frames / 3) ini("fg", "enabled", "0");
    if (mode == "switch" && n == 2 * frames / 3) ini("fg", "enabled", "1");
    if (mode == "resize" && n % 60 == 59) {  // what a game does when a display setting changes
      CHECK(fence->SetEventOnCompletion(value, nullptr));
      for (auto& b : buffers) b.Reset();
      CHECK(chain->ResizeBuffers(3, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 0));
      open_buffers();
    }
    if (mode == "hdrswitch" && n % 90 == 89) {  // as the game when HDR is switched in its menu
      CHECK(fence->SetEventOnCompletion(value, nullptr));
      for (auto& b : buffers) b.Reset();
      hdr = !hdr;
      CHECK(chain->ResizeBuffers(3, W, H, hdr ? hdr_format : sdr_format, 0));
      announce();
      open_buffers();
    }
    if (mode == "switch") Sleep(12);  // a game of its own speed, so that the ini is read again in between
    const bool flat = mode == "flat" && n % 40 == 39;
    auto& s = slots[n % in_flight];
    if (fence->GetCompletedValue() < s.done) CHECK(fence->SetEventOnCompletion(s.done, nullptr));
    last_x = x, last_blue = blue;
    x += .06, blue += .02;
    const auto halton = [](int i, int b) { double f = 1, v = 0; for (; i; i /= b) f /= b, v += f * (i % b); return v - .5; };
    const double jitter[2]{mode == "upscale" ? halton(n % 16 + 1, 2) : 0, mode == "upscale" ? halton(n % 16 + 1, 3) : 0};
    const Camera now{0, 0, {x, 0, 1.6}}, before{0, 0, {last_x, 0, 1.6}};
    // The boards in reach follow the camera, so that one of each colour is always in the picture.
    fill(reinterpret_cast<float (*)[4]>(s.mapped), now, before, 2 * jitter[0] / RW, -2 * jitter[1] / RH);
    // The blue one is set back into view now and then.
    if (blue - x < -2) blue = last_blue = x + 2;
    const float shown_values[8]{1, 1, icons ? -1.f : hdr ? 1.f : 0.f, mode == "hdrwrong" ? 10000.f : 200.f, float(blue), float(blue - last_blue), float(RW), float(RH)};
    memcpy(s.mapped + 2560, shown_values, sizeof(shown_values));
    truth << n << '\t' << x << '\t' << blue << '\n';
    for (int k = 0; k < 2; ++k) {
      CHECK(s.allocator[k]->Reset());
      CHECK(s.list[k]->Reset(s.allocator[k].Get(), nullptr));
    }
    auto* l = s.list[0].Get();
    const UINT base = 8 * (n % in_flight);
    const auto bind = [&](UINT width, UINT height) {
      auto* h = heap.Get();
      l->SetDescriptorHeaps(1, &h);
      l->SetGraphicsRootSignature(root.Get());
      l->SetGraphicsRootDescriptorTable(0, gpu(base));
      l->SetGraphicsRootDescriptorTable(1, gpu(base + 1));
      D3D12_VIEWPORT vp{0, 0, float(width), float(height), 0, 1};
      D3D12_RECT rect{0, 0, LONG(width), LONG(height)};
      l->RSSetViewports(1, &vp);
      l->RSSetScissorRects(1, &rect);
      l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    };
    if (!flat) {
      bind(RW, RH);
      for (auto* t : {color.Get(), motion.Get(), depth.Get()}) change(l, t, readable, D3D12_RESOURCE_STATE_RENDER_TARGET);
      const auto first = target(0);
      l->OMSetRenderTargets(3, &first, TRUE, nullptr);
      l->SetPipelineState(draw_scene.Get());
      l->DrawInstanced(3, 1, 0, 0);
      for (auto* t : {color.Get(), motion.Get(), depth.Get()}) change(l, t, D3D12_RESOURCE_STATE_RENDER_TARGET, readable);
      l->SetComputeRootSignature(root.Get());
      l->SetComputeRootDescriptorTable(0, gpu(base));
      l->SetComputeRootDescriptorTable(2, gpu(base + 4));
      l->SetPipelineState(prepare.Get());
      l->Dispatch((RW + 15) / 16, (RH + 15) / 16, 1);
      aco::ngx::Params p(raw);
      p.set(NVSDK_NGX_Parameter_Width, RW), p.set(NVSDK_NGX_Parameter_Height, RH);
      p.set(NVSDK_NGX_Parameter_OutWidth, W), p.set(NVSDK_NGX_Parameter_OutHeight, H);
      if (!dlss) {
        p.set(NVSDK_NGX_Parameter_CreationNodeMask, 1u), p.set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
        p.set(NVSDK_NGX_Parameter_PerfQualityValue, int(RW == W ? NVSDK_NGX_PerfQuality_Value_DLAA : NVSDK_NGX_PerfQuality_Value_MaxQuality));
        p.set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, int(NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_DepthInverted));
        r = ngx_export<CreateFeature>("NVSDK_NGX_D3D12_CreateFeature")(l, NVSDK_NGX_Feature_SuperSampling, raw, &dlss);
        printf("dlss %s\n", aco::ngx::result_str(r));
        if (NVSDK_NGX_FAILED(r)) printf("FAILED: no DLSS\n"), fflush(stdout), give_up();
      }
      p.set(NVSDK_NGX_Parameter_Color, color.Get()), p.set(NVSDK_NGX_Parameter_Output, upscaled.Get());
      p.set(NVSDK_NGX_Parameter_Depth, depth.Get()), p.set(NVSDK_NGX_Parameter_MotionVectors, motion.Get());
      p.set(NVSDK_NGX_Parameter_MV_Scale_X, 1.f), p.set(NVSDK_NGX_Parameter_MV_Scale_Y, 1.f);
      p.set(NVSDK_NGX_Parameter_Jitter_Offset_X, float(jitter[0])), p.set(NVSDK_NGX_Parameter_Jitter_Offset_Y, float(jitter[1]));
      p.set(NVSDK_NGX_Parameter_Reset, n == 0 ? 1 : 0);
      p.set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, RW), p.set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, RH);
      r = evaluate(l, dlss, raw, nullptr);
      if (NVSDK_NGX_FAILED(r)) printf("FAILED: evaluate %s\n", aco::ngx::result_str(r)), fflush(stdout), give_up();
    }
    CHECK(l->Close());
    l = s.list[1].Get();
    const UINT index = chain->GetCurrentBackBufferIndex();
    change(l, upscaled.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    change(l, color.Get(), readable, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    change(l, buffers[index].Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (icons) {
      auto* h = heap.Get();
      l->SetDescriptorHeaps(1, &h);
      l->SetComputeRootSignature(icon_root.Get());
      l->SetComputeRootDescriptorTable(0, gpu(base));
      l->SetComputeRootDescriptorTable(1, gpu(40));
      l->SetComputeRootDescriptorTable(2, gpu(42));
      l->SetPipelineState(fill_state.Get());
      change(l, icon_arguments.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      l->Dispatch(1, 1, 1);
      change(l, icon_arguments.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
      change(l, layer.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
      const auto to = target(10);
      const float clear[4]{};
      l->ClearRenderTargetView(to, clear, 0, nullptr);
      l->OMSetRenderTargets(1, &to, FALSE, nullptr);
      l->SetGraphicsRootSignature(icon_root.Get());
      l->SetGraphicsRootDescriptorTable(0, gpu(base));
      l->SetGraphicsRootDescriptorTable(1, gpu(40));
      const D3D12_VIEWPORT vp{0, 0, float(W), float(H), 0, 1};
      const D3D12_RECT rect{0, 0, LONG(W), LONG(H)};
      l->RSSetViewports(1, &vp);
      l->RSSetScissorRects(1, &rect);
      l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      const D3D12_VERTEX_BUFFER_VIEW vb{lists->GetGPUVirtualAddress() + 1280, 128, 4};
      const D3D12_INDEX_BUFFER_VIEW ib{lists->GetGPUVirtualAddress() + 1536, 12, DXGI_FORMAT_R16_UINT};
      l->IASetVertexBuffers(0, 1, &vb);
      l->IASetIndexBuffer(&ib);
      l->SetPipelineState(icon_state.Get());
      for (UINT i = 0; i < 3; ++i) l->ExecuteIndirect(indirect.Get(), 1, icon_arguments.Get(), 20 * i, nullptr, 0);
      change(l, layer.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      change(l, icon_arguments.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COMMON);
    }
    bind(W, H);
    const auto out = target(3 + index);
    l->OMSetRenderTargets(1, &out, FALSE, nullptr);
    l->SetPipelineState(hdr ? compose_hdr.Get() : compose.Get());
    l->DrawInstanced(3, 1, 0, 0);
    change(l, buffers[index].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    change(l, color.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, readable);
    change(l, upscaled.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    CHECK(l->Close());
    ID3D12CommandList* both[]{s.list[0].Get(), l};
    queue->ExecuteCommandLists(2, both);
    CHECK(chain->Present(0, 0));
    CHECK(queue->Signal(fence.Get(), ++value));
    s.done = value;
  }
  Sleep(500);
  const auto count = shown.size();
  if (by_time) {
    phase_list.close();
    std::ofstream list("frames.tsv");
    list.precision(12);
    for (const double at : game_frames) list << at << '\n';
  }
  std::ofstream times("presents.tsv");
  times.precision(12);
  for (size_t i = 0; i < count; ++i) {
    times << i << '\t' << shown[i].at << '\t' << (shown[i].pixels.empty() ? 0 : 1) << '\n';
    if (shown[i].pixels.empty()) continue;
    std::ofstream f("p" + std::to_string(i) + ".ppm", std::ios::binary);
    f << "P6\n" << shown[i].w << ' ' << shown[i].h << "\n255\n";
    f.write(reinterpret_cast<const char*>(shown[i].pixels.data()), std::streamsize(shown[i].pixels.size()));
  }
  times.close(), truth.close();
  if (mode == "resize") {  // and close as a game does: the present thread has to end without a frame lost or a hang
    CHECK(fence->SetEventOnCompletion(value, nullptr));
    for (auto& b : buffers) b.Reset();
    const ULONG left = chain.Reset();
    printf("swapchain released, %lu references left\n", left);
  }
  printf("queues %zu\n", queues.size());
  printf("frames %d presents %zu\nDONE\n", frames, count);
  fflush(stdout);
  _exit(0);
}

// Checks the shared base for a second eye without a game (docs/STEREO_PLAN.md, milestones 1 to 3; tools/lab/eyes-test).
//   anvil12-eyes-test picture FRAMES STAND FILE   draws a scene that leans on everything the base has to copy. STAND: how far to
//                                                 the right the camera really stands. FILE gets every 20th picture, of the
//                                                 right eye if there is one
//   anvil12-eyes-test load THREADS FRAMES         records as many calls of each kind as Resynced's captured frame, and times it
// After it is used, everything is overwritten in the same frame, as an engine does that reuses its memory: an eye that reads
// the other one's version sees the wrong thing even if both stand in the same place.
#include <d3d12.h>
#include <dxgi1_4.h>
#include <nvsdk_ngx_defs.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "anvil12_eyes_below.h"
#include "anvil12_eyes_shown.h"
#include "anvil12_scene.h"
#include "dlss/ngx.h"
#include "give_up.h"

using Microsoft::WRL::ComPtr;
namespace {
#define CHECK(x)                                                                                         \
  do {                                                                                                   \
    const HRESULT hr_ = (x);                                                                             \
    if (FAILED(hr_)) printf("FAILED 0x%08lx line %d: %s\n", hr_, __LINE__, #x), give_up();               \
  } while (0)
constexpr UINT W = 640, H = 360, in_flight = 2, workers = 8, table = 16, tables = 8192, object_count = 64;
constexpr UINT tables_each = 48;  // for each frame on its way: more than the enum `kinds` in Picture has
using L = ID3D12GraphicsCommandList;

ComPtr<ID3D12Device5> dev;
ComPtr<ID3D12CommandQueue> queue, other_queue, carrier;
ComPtr<IDXGISwapChain3> chain;
ComPtr<ID3D12RootSignature> root;
ComPtr<ID3D12DescriptorHeap> visible, staging, rtvs, dsvs;
UINT step;

D3D12_RESOURCE_DESC buffer(UINT64 size, bool write = false) {
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, d.Width = size, d.Height = d.DepthOrArraySize = d.MipLevels = 1;
  d.SampleDesc.Count = 1, d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  if (write) d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  return d;
}
D3D12_RESOURCE_DESC texture(UINT w, UINT h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS flags) {
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, d.Width = w, d.Height = h, d.DepthOrArraySize = d.MipLevels = 1;
  d.Format = f, d.SampleDesc.Count = 1, d.Flags = flags;
  return d;
}
ComPtr<ID3D12Resource> committed(D3D12_HEAP_TYPE type, const D3D12_RESOURCE_DESC& d, D3D12_RESOURCE_STATES state) {
  D3D12_HEAP_PROPERTIES hp{type};
  // Resynced's memory for uploads is of the custom kind, in the card's own memory: there the CPU reads across the bus. Where the two are one
  // there is no such pool, and times taken there say nothing about it.
  static const D3D12_MEMORY_POOL pool = [] {
    D3D12_FEATURE_DATA_ARCHITECTURE a{};
    dev->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &a, sizeof(a));
    printf("constants in %s memory\n", a.UMA ? "the system's" : "the card's own");
    return a.UMA ? D3D12_MEMORY_POOL_L0 : D3D12_MEMORY_POOL_L1;
  }();
  if (type == D3D12_HEAP_TYPE_UPLOAD) hp = {D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE, pool};
  ComPtr<ID3D12Resource> r;
  CHECK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)));
  return r;
}
template <class T>
T* map(ID3D12Resource* r) {
  void* p{};
  CHECK(r->Map(0, nullptr, &p));
  return static_cast<T*>(p);
}
HMODULE own_dll() {  // the one beside the program: the system's has the same name
  wchar_t base[MAX_PATH]{};
  GetModuleFileNameW(nullptr, base, MAX_PATH);
  wcscpy(wcsrchr(base, L'\\') + 1, L"d3d12.dll");
  return GetModuleHandleW(base);
}
void change(L* list, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
  D3D12_RESOURCE_BARRIER x{};
  x.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
  list->ResourceBarrier(1, &x);
}
void done_writing(L* list, ID3D12Resource* r = nullptr) {
  D3D12_RESOURCE_BARRIER x{D3D12_RESOURCE_BARRIER_TYPE_UAV};
  x.UAV.pResource = r;
  list->ResourceBarrier(1, &x);
}
void alias(L* list, ID3D12Resource* a, ID3D12Resource* b) {
  D3D12_RESOURCE_BARRIER x{D3D12_RESOURCE_BARRIER_TYPE_ALIASING};
  x.Aliasing = {a, b};
  list->ResourceBarrier(1, &x);
}
struct Fence {
  ComPtr<ID3D12Fence> fence;
  UINT64 value{};
  void wait() {
    if (fence->GetCompletedValue() >= value) return;
    HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CHECK(fence->SetEventOnCompletion(value, e));
    if (WaitForSingleObject(e, 20000) != WAIT_OBJECT_0) printf("FAILED: the GPU did not finish\n"), give_up();
    CloseHandle(e);
  }
};
std::string code(const char* name) {
  std::ifstream f(std::string(name) + ".dxil", std::ios::binary);
  std::string s{std::istreambuf_iterator<char>(f), {}};
  if (s.empty()) printf("FAILED: no %s.dxil\n", name), give_up();
  return s;
}
ComPtr<ID3D12PipelineState> compute(const char* name) {
  const auto cs = code(name);
  D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
  d.pRootSignature = root.Get(), d.CS = {cs.data(), cs.size()};
  ComPtr<ID3D12PipelineState> p;
  CHECK(dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&p)));
  return p;
}
ComPtr<ID3D12PipelineState> from_library(const char* name) {  // as the game gets them after the first start
  static ComPtr<ID3D12PipelineLibrary> library;
  ComPtr<ID3D12Device1> newer;
  CHECK(dev.As(&newer));
  if (!library) CHECK(newer->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&library)));
  CHECK(library->StorePipeline(L"a", compute(name).Get()));
  const auto cs = code(name);
  D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
  d.pRootSignature = root.Get(), d.CS = {cs.data(), cs.size()};
  ComPtr<ID3D12PipelineState> p;
  CHECK(library->LoadComputePipeline(L"a", &d, IID_PPV_ARGS(&p)));
  return p;
}
D3D12_DEPTH_STENCIL_DESC depth_test(bool on) {
  D3D12_DEPTH_STENCIL_DESC d{};
  d.DepthEnable = on, d.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL, d.DepthFunc = D3D12_COMPARISON_FUNC_GREATER;
  return d;
}
D3D12_RASTERIZER_DESC solid() {
  D3D12_RASTERIZER_DESC d{};
  d.FillMode = D3D12_FILL_MODE_SOLID, d.CullMode = D3D12_CULL_MODE_NONE, d.DepthClipEnable = TRUE;
  return d;
}
D3D12_BLEND_DESC opaque() {
  D3D12_BLEND_DESC d{};
  d.RenderTarget[0].RenderTargetWriteMask = 15;
  return d;
}
constexpr DXGI_FORMAT gbuffer_formats[5] = {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R11G11B10_FLOAT};
ComPtr<ID3D12PipelineState> graphics(const char* vertex, const char* pixel, bool depth, bool five = false) {
  const auto vs = code(vertex), ps = code(pixel);
  D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
  d.pRootSignature = root.Get(), d.VS = {vs.data(), vs.size()}, d.PS = {ps.data(), ps.size()};
  d.BlendState = opaque(), d.SampleMask = ~0u, d.RasterizerState = solid(), d.DepthStencilState = depth_test(depth);
  d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE, d.NumRenderTargets = 1;
  d.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM, d.DSVFormat = DXGI_FORMAT_D32_FLOAT, d.SampleDesc.Count = 1;
  if (five) {
    d.NumRenderTargets = 5, d.DSVFormat = DXGI_FORMAT_UNKNOWN;
    std::copy_n(gbuffer_formats, 5, d.RTVFormats);
  }
  ComPtr<ID3D12PipelineState> p;
  CHECK(dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&p)));
  return p;
}
ComPtr<ID3D12DescriptorHeap> descriptors(D3D12_DESCRIPTOR_HEAP_TYPE type, UINT n, bool shown);
// EYES_INTERFACE=1: see element_corner() in the shaders. The vertices lie in memory of the card and are copied there once, and again in frame 100 with other places.
// =2: the element's number comes from a second buffer, once for each instance, as in the game. It isn't the instance's own number.
struct Interface {
  ComPtr<ID3D12RootSignature> root;
  ComPtr<ID3D12PipelineState> state;
  ComPtr<ID3D12CommandSignature> indirect;
  ComPtr<ID3D12DescriptorHeap> heap;
  ComPtr<ID3D12Resource> upload, vertices, indices, instances, picture;
  BYTE* mapped{};
  UINT step{};
  const bool each = atoi(getenv("EYES_INTERFACE") ? getenv("EYES_INTERFACE") : "0") == 2;
  static constexpr UINT later = 256, order = 512, numbers = 768, first = 2, list = 1024, arguments = 1536, blocks = 4096;
  void make() {
    const D3D12_DESCRIPTOR_RANGE r[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 3, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 3, 1}, {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 30, 2}};
    D3D12_ROOT_PARAMETER p{};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, p.DescriptorTable = {3, r};
    const D3D12_ROOT_SIGNATURE_DESC rd{1, &p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    ComPtr<ID3DBlob> blob;
    CHECK(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
    CHECK(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
    const D3D12_INPUT_ELEMENT_DESC e[] = {{"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                                          {"TEXCOORD", 1, DXGI_FORMAT_R32_UINT, UINT(each), D3D12_APPEND_ALIGNED_ELEMENT, each ? D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA : D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, UINT(each)}};
    const auto vs = code("element_corner"), ps = code("element_pixel");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root.Get(), d.VS = {vs.data(), vs.size()}, d.PS = {ps.data(), ps.size()}, d.InputLayout = {e, 2};
    d.BlendState = opaque(), d.SampleMask = ~0u, d.RasterizerState = solid(), d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1, d.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM, d.SampleDesc.Count = 1;
    CHECK(dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&state)));
    D3D12_INDIRECT_ARGUMENT_DESC a{};
    a.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
    const D3D12_COMMAND_SIGNATURE_DESC sd{20, 1, &a, 0};
    CHECK(dev->CreateCommandSignature(&sd, nullptr, IID_PPV_ARGS(&indirect)));
    upload = committed(D3D12_HEAP_TYPE_UPLOAD, buffer(8192), D3D12_RESOURCE_STATE_GENERIC_READ);
    CHECK(upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped)));
    auto hidden = buffer(256);
    hidden.Flags = D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
    vertices = committed(D3D12_HEAP_TYPE_DEFAULT, hidden, D3D12_RESOURCE_STATE_COMMON), indices = committed(D3D12_HEAP_TYPE_DEFAULT, hidden, D3D12_RESOURCE_STATE_COMMON);
    if (each) instances = committed(D3D12_HEAP_TYPE_DEFAULT, hidden, D3D12_RESOURCE_STATE_COMMON);
    picture = committed(D3D12_HEAP_TYPE_DEFAULT, texture(16, 8, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    struct Vertex {
      float x, y;
      UINT element;
      float other;
    };
    for (UINT i = 0; i < 16; ++i) reinterpret_cast<Vertex*>(mapped + i / 8 * later)[i % 8] = {float(i & 1) + (i / 8) * .5f, float(i >> 1 & 1), i / 4 % 2, 7};
    const UINT16 order_of[] = {0, 1, 2, 2, 1, 3};
    memcpy(mapped + order, order_of, sizeof(order_of));
    auto* rows = reinterpret_cast<int*>(mapped + list);  // one mask, then two elements, of five rows each
    memset(rows, 0, 15 * 16), rows[16] = 2;
    for (int i = 0; i < 2; ++i) {
      int* one = rows + 20 + i * 20;
      one[0] = one[1] = 3, one[4] = i ? -1 : int(0xffffff00), one[5] = -1, one[8] = i ? 60 : -70, one[9] = 70;
    }
    const UINT number_of[] = {9, 9, 0, 1};
    memcpy(mapped + numbers, number_of, sizeof(number_of));
    const UINT draw[5] = {6, 1, 0, 0, each ? first : 0};
    memcpy(mapped + arguments, draw, sizeof(draw));
    heap = descriptors(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16 * 6, true), step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (UINT i = 0; i < 16; ++i) {
      const auto at = [&](UINT k) { return D3D12_CPU_DESCRIPTOR_HANDLE{heap->GetCPUDescriptorHandleForHeapStart().ptr + (i * 6 + k) * step}; };
      const D3D12_CONSTANT_BUFFER_VIEW_DESC c{upload->GetGPUVirtualAddress() + blocks + i * 256, 256};
      dev->CreateConstantBufferView(&c, at(0));
      D3D12_SHADER_RESOURCE_VIEW_DESC v{};
      v.ViewDimension = D3D12_SRV_DIMENSION_BUFFER, v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      v.Buffer.FirstElement = list / 16, v.Buffer.NumElements = 15, v.Buffer.StructureByteStride = 16;
      dev->CreateShaderResourceView(upload.Get(), &v, at(1));
      for (UINT k = 2; k < 6; ++k) dev->CreateShaderResourceView(picture.Get(), nullptr, at(k));
    }
  }
  void draw(ID3D12GraphicsCommandList* l, UINT frame) {
    float block[37]{};
    const int rows[2] = {0, 5};
    block[0] = float(frame), memcpy(block + 32, rows, 8);
    memcpy(mapped + blocks + frame % 16 * 256, block, sizeof(block));
    if (frame == 0 || frame == 100) l->CopyBufferRegion(vertices.Get(), 0, upload.Get(), frame ? later : 0, 128), change(l, vertices.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    if (frame == 0 && each) l->CopyBufferRegion(instances.Get(), 0, upload.Get(), numbers, 16), change(l, instances.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    if (frame == 0) l->CopyBufferRegion(indices.Get(), 0, upload.Get(), order, 12), change(l, indices.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDEX_BUFFER);
    ID3D12DescriptorHeap* h[] = {heap.Get()};
    l->SetDescriptorHeaps(1, h), l->SetGraphicsRootSignature(root.Get()), l->SetPipelineState(state.Get());
    l->SetGraphicsRootDescriptorTable(0, {heap->GetGPUDescriptorHandleForHeapStart().ptr + frame % 16 * 6 * step});
    const D3D12_VERTEX_BUFFER_VIEW v{vertices->GetGPUVirtualAddress(), 128, 16};
    const D3D12_INDEX_BUFFER_VIEW x{indices->GetGPUVirtualAddress(), 12, DXGI_FORMAT_R16_UINT};
    const D3D12_VIEWPORT whole{0, 0, W, H, 0, 1};
    if (each) {
      const D3D12_VERTEX_BUFFER_VIEW n{instances->GetGPUVirtualAddress(), 16, 4};
      l->IASetVertexBuffers(1, 1, &n);
    }
    l->IASetVertexBuffers(0, 1, &v), l->IASetIndexBuffer(&x), l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST), l->RSSetViewports(1, &whole);
    l->ExecuteIndirect(indirect.Get(), 1, upload.Get(), arguments, nullptr, 0);
    l->DrawIndexedInstanced(6, 1, 0, 4, each ? first + 1 : 0);
  }
};
// EYES_MAP=1: an interface as Resynced has it, drawn after DLSS over the finished picture, and a depth that goes with it. What is there changes with the frame, see now(). map.txt says for
// each frame how many pixels each element lies to the right of where the program has put it, in the left eye and in the right one: "3:3"; with a comma its two edges say different things,
// "-": it isn't seen. tools/lab/eyes-map judges that.
// 2: its calls go to the card in two submissions. 3: its indirect draws lie 24 bytes apart. 4: the ring has no coordinates, so nobody can know this map.
// 5: from frame 82 to 99 the frame's calls are recorded before the present of the frame before, so that 3D can go off between recording and submitting.
struct MappedElement {
  float x0, y0, x1, y1;
  int solid;      // its corners' alpha
  float cut = 0;  // nothing of it is drawn from there on to the right; -1: nothing at all
};
struct Mapped {
  using Element = MappedElement;
  using Call = std::vector<Element>;
  enum Kind { world, map, spyglass, tab, loading, view };  // view: play, looking at something far away
  static constexpr const char* names[] = {"world", "map", "spyglass", "tab", "loading", "view"};
  static constexpr UINT slots = 4, most = 8, part = 4096, slot_size = part * most;  // of each call: arguments, block, vertices from 1024, indices from 3584
  static constexpr UINT spare = 65536;  // the software driver doesn't begin buffers at 64 KB, so another one may lie in this one's last 64: then the base finds only that one there
  static constexpr Element mark{400, 300, 420, 303, 255};  // drawn without an indirect call after the last one, with whatever viewport is there then
  const int mode = getenv("EYES_MAP") ? atoi(getenv("EYES_MAP")) : 0;
  const UINT stride = mode == 3 ? 24 : 20;
  ComPtr<ID3D12RootSignature> root;
  ComPtr<ID3D12PipelineState> state;
  ComPtr<ID3D12CommandSignature> indirect;
  ComPtr<ID3D12DescriptorHeap> heap;
  ComPtr<ID3D12Resource> upload, numbers, vertices[most], indices[most];
  BYTE* mapped{};
  UINT step{};
  FILE* out{};
  static Kind now(UINT frame) { return frame < 40 ? world : frame < 100 ? map : frame < 110 ? world : frame < 120 ? loading : frame < 130 ? spyglass : frame < 140 ? view : frame < 160 ? tab : map; }
  static double metres(UINT frame) {  // everywhere; 0: nothing is there
    const Kind k = now(frame);
    return k == world ? 5 : k == loading ? 0 : 6000;
  }
  bool ahead(UINT frame) const { return mode == 5 && frame >= 82 && frame < 100; }
  // The map moves from frame 60 to 79, so its vertices are copied anew in each of those.
  static bool changes(UINT frame) { return !frame || now(frame) != now(frame - 1) || (frame > 60 && frame < 80); }
  std::vector<Call> calls(UINT frame) const {
    constexpr Element whole{0, 0, W, H, 229}, clear{0, 0, W, H, 255, -1};
    const float by = frame > 60 && frame < 100 ? float(std::min(frame, 79u) - 60) : 0;
    Call ring{{300, 160, 340, 200, 204}, {306, 201, 334, 209, 204}};
    if (mode == 4) ring.pop_back();
    const Call bar{{-96, 304, 736, 356, 229}, {30, 330, 60, 340, 255}}, menu{whole, {500, 20, 560, 40, 255}, {80, 60, 200, 72, 255}};
    switch (now(frame)) {
      case map: case loading:
        return {{whole, clear, {560, 160, 570, 172, 51}, {10, 200, 20, 220, 25},                                                                                 // background and ornaments
                 {60 + by, 100, 76 + by, 116, 255}, {-30 + by, 120, 20 + by, 136, 255}, {200 + by, 60, 260 + by, 76, 255, 230 + by}, {624, 240, 640, 256, 128}},  // icons, one cut in half
                ring, {{590, 50, 630, 66, 51}, {596, 54, 624, 62, 255}},
                {clear, {600, 255, 620, 262, 255}, {344, 152, 500, 204, 255}, {350, 164, 490, 166, 255}, {352, 190, 372, 200, 38}, {600, 270, 620, 280, 255}},  // the info box between parts of the menu
                bar};
      case spyglass: return {{whole, {100, 100, 120, 110, 255}}, {{270, 130, 370, 230, 255}}, {{300, 160, 340, 200, 128}, {420, 176, 460, 184, 255}}, bar};
      case tab: return {menu, bar, {{40, 100, 80, 140, 255}, {40, 141, 80, 149, 255}}};
      default: return {{{160, 10, 480, 20, 255}, {318, 8, 322, 22, 255}}, {{300, 160, 340, 200, 255}, {306, 201, 334, 209, 255}}, {{100, 80, 116, 96, 255}}};
    }
  }
  static UINT colour(size_t call, size_t element) { return UINT(40 + call * 25) | UINT(250 - element * 20) << 8 | UINT(60 + (call * 8 + element) * 3) << 16; }
  void make() {
    const D3D12_DESCRIPTOR_RANGE r{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 3, 0};
    D3D12_ROOT_PARAMETER p{};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, p.DescriptorTable = {1, &r};
    const D3D12_ROOT_SIGNATURE_DESC rd{1, &p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    ComPtr<ID3DBlob> blob;
    CHECK(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
    CHECK(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
    const D3D12_INPUT_ELEMENT_DESC e[] = {{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                                          {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                                          {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                                          {"TEXCOORD", 1, DXGI_FORMAT_R32_UINT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1}};
    const auto vs = code("mapped_corner"), ps = code("mapped_pixel");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root.Get(), d.VS = {vs.data(), vs.size()}, d.PS = {ps.data(), ps.size()}, d.InputLayout = {e, 4};
    d.BlendState = opaque(), d.SampleMask = ~0u, d.RasterizerState = solid(), d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1, d.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM, d.SampleDesc.Count = 1;
    CHECK(dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&state)));
    D3D12_INDIRECT_ARGUMENT_DESC a{};
    a.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
    const D3D12_COMMAND_SIGNATURE_DESC sd{stride, 1, &a, 0};
    CHECK(dev->CreateCommandSignature(&sd, nullptr, IID_PPV_ARGS(&indirect)));
    upload = committed(D3D12_HEAP_TYPE_UPLOAD, buffer(slot_size * slots + spare), D3D12_RESOURCE_STATE_GENERIC_READ), numbers = committed(D3D12_HEAP_TYPE_UPLOAD, buffer(256), D3D12_RESOURCE_STATE_GENERIC_READ);
    mapped = ::map<BYTE>(upload.Get());
    for (UINT i = 0, *n = ::map<UINT>(numbers.Get()); i < 64; ++i) n[i] = i;
    auto hidden = buffer(part + spare);
    hidden.Flags = D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
    heap = descriptors(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, slots * most, true), step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (UINT i = 0; i < most; ++i) vertices[i] = committed(D3D12_HEAP_TYPE_DEFAULT, hidden, D3D12_RESOURCE_STATE_COMMON), indices[i] = committed(D3D12_HEAP_TYPE_DEFAULT, hidden, D3D12_RESOURCE_STATE_COMMON);
    for (UINT i = 0; i < slots * most; ++i) {
      const D3D12_CONSTANT_BUFFER_VIEW_DESC c{upload->GetGPUVirtualAddress() + i * part + 256, 256};
      dev->CreateConstantBufferView(&c, {heap->GetCPUDescriptorHandleForHeapStart().ptr + i * step});
    }
    out = fopen("map.txt", "w");
  }
  // Those calls of the frame, into the target that is bound.
  void draw(ID3D12GraphicsCommandList* l, UINT frame, UINT from = 0, UINT to = ~0u) const {
    const auto all = calls(frame);
    ID3D12DescriptorHeap* h[] = {heap.Get()};
    l->SetDescriptorHeaps(1, h), l->SetGraphicsRootSignature(root.Get()), l->SetPipelineState(state.Get()), l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const D3D12_VIEWPORT view{0, 0, W, H, 0, 1};
    const D3D12_RECT rect{0, 0, W, H};
    l->RSSetViewports(1, &view), l->RSSetScissorRects(1, &rect);
    to = std::min(to, UINT(all.size()));
    for (UINT i = from; i < to; ++i) {
      const UINT64 at = frame % slots * slot_size + i * part;
      if (changes(frame)) {
        l->CopyBufferRegion(vertices[i].Get(), 0, upload.Get(), at + 1024, 2560), l->CopyBufferRegion(indices[i].Get(), 0, upload.Get(), at + 3584, 512);
        change(l, vertices[i].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER), change(l, indices[i].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDEX_BUFFER);
      }
      const D3D12_VERTEX_BUFFER_VIEW v[] = {{vertices[i]->GetGPUVirtualAddress(), 2560, 24}, {numbers->GetGPUVirtualAddress(), 256, 4}};
      const D3D12_INDEX_BUFFER_VIEW x{indices[i]->GetGPUVirtualAddress(), 512, DXGI_FORMAT_R16_UINT};
      l->IASetVertexBuffers(0, 2, v), l->IASetIndexBuffer(&x);
      l->SetGraphicsRootDescriptorTable(0, {heap->GetGPUDescriptorHandleForHeapStart().ptr + (frame % slots * most + i) * step});
      l->ExecuteIndirect(indirect.Get(), UINT(all[i].size()), upload.Get(), at, nullptr, 0);
      if (i + 1 == all.size()) l->DrawIndexedInstanced(6, 1, UINT(all[i].size()) * 6, 0, 0);
    }
  }
  // The game writes what its lists read after it has recorded them, so here too: until fill() the memory holds what an older frame had there.
  void fill(UINT frame) const {
    const auto all = calls(frame);
    for (UINT i = 0; i < all.size(); ++i) {
      auto* at = mapped + frame % slots * slot_size + i * part;
      const float block[37] = {2.f / W, 0, 0, 0, 0, -2.f / H, 0, 0, 0, 0, 1, 0, -1, 1, .5f, 1};
      memset(at, 0, 1024), memcpy(at + 256, block, sizeof(block));
      for (UINT k = 0; k <= all[i].size(); ++k) {
        const bool last = k == all[i].size();
        const auto& e = last ? mark : all[i][k];
        const UINT draw[5] = {6, 1, k * 6, 0, k};
        if (!last) memcpy(at + k * stride, draw, sizeof(draw));
        for (UINT c = 0; c < 4; ++c) {
          const float place[3] = {c & 1 ? e.x1 : e.x0, c & 2 ? e.y1 : e.y0, 0}, uv[2] = {e.cut < 0 ? -1.f : e.cut > 0 ? 2.f : 0, e.cut};
          const UINT is = (last ? 0x0a14ff : colour(i, k)) | UINT(e.solid) << 24;
          auto* to = at + 1024 + (k * 4 + c) * 24;
          memcpy(to, place, 12), memcpy(to + 12, &is, 4), memcpy(to + 16, uv, 8);
        }
        constexpr UINT16 order[] = {0, 1, 2, 2, 1, 3};
        for (UINT c = 0; c < 6; ++c) reinterpret_cast<UINT16*>(at + 3584)[k * 6 + c] = UINT16(k * 4 + order[c]);
      }
    }
  }
  void look(UINT frame, const BYTE* left, const BYTE* right, UINT pitch) const {  // when the card has finished it
    fprintf(out, "%u %s", frame, names[now(frame)]);
    const auto see = [&](const Element& e, UINT its) {
      for (const auto* eye : {left, right}) {
        if (!eye) continue;
        const auto* row = reinterpret_cast<const UINT*>(eye + UINT(e.y0 + 1) * pitch);  // its second row: what lies on it begins further down
        int from = -1, to = -1;
        for (UINT x = 0; x < W; ++x)
          if ((row[x] & 0xffffff) == its) from = from < 0 ? int(x) : from, to = int(x) + 1;
        fprintf(out, eye == left ? " " : ":");
        // The picture's edges cut an element, and so do the moved viewport's: then only its other edge says something.
        const int a = from - int(e.x0), b = to - int(e.cut > 0 ? e.cut : e.x1);
        if (from < 0) fprintf(out, "-");
        else if (e.x0 < 0 || !from) fprintf(out, "%d", b);
        else if (e.x1 >= W || to == int(W) || a == b) fprintf(out, "%d", a);
        else fprintf(out, "%d,%d", a, b);
      }
    };
    const auto all = calls(frame);
    for (UINT i = 0; i < all.size(); ++i) {
      fprintf(out, " |");
      for (UINT k = 0; k < all[i].size(); ++k)
        if (const auto& e = all[i][k]; e.cut >= 0 && (e.x0 > 0 || e.x1 < W)) see(e, colour(i, k));
    }
    fprintf(out, " |"), see(mark, 0x0a14ff);
    fprintf(out, "\n"), fflush(out);
  }
};
template <class T, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type>
struct alignas(void*) Sub {
  D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
  T value{};
};
ComPtr<ID3D12PipelineState> meshes() {
  const auto ms = code("mesh"), ps = code("plain");
  struct {
    Sub<ID3D12RootSignature*, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE> root;
    Sub<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS> ms;
    Sub<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS> ps;
    Sub<D3D12_RASTERIZER_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER> raster;
    Sub<D3D12_BLEND_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND> blend;
    Sub<D3D12_DEPTH_STENCIL_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL> depth;
    Sub<D3D12_RT_FORMAT_ARRAY, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS> formats;
    Sub<DXGI_FORMAT, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT> depth_format;
  } s;
  s.root.value = root.Get(), s.ms.value = {ms.data(), ms.size()}, s.ps.value = {ps.data(), ps.size()};
  s.raster.value = solid(), s.blend.value = opaque(), s.depth.value = depth_test(true);
  s.formats.value.NumRenderTargets = 1, s.formats.value.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  s.depth_format.value = DXGI_FORMAT_D32_FLOAT;
  const D3D12_PIPELINE_STATE_STREAM_DESC d{sizeof(s), &s};
  ComPtr<ID3D12PipelineState> p;
  CHECK(dev->CreatePipelineState(&d, IID_PPV_ARGS(&p)));
  return p;
}
ComPtr<ID3D12DescriptorHeap> descriptors(D3D12_DESCRIPTOR_HEAP_TYPE type, UINT n, bool shown) {
  const D3D12_DESCRIPTOR_HEAP_DESC d{type, n, shown ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
  ComPtr<ID3D12DescriptorHeap> h;
  CHECK(dev->CreateDescriptorHeap(&d, IID_PPV_ARGS(&h)));
  return h;
}
bool has_mesh{};
HWND window;
void make_chain() {
  // EYES_CARRY: as with Streamline's generator there from the start: the window belongs to a queue of its own and has six buffers, and the game draws into
  // others. 1: the game's own thread presents, as NVIDIA's guide says for a generator that is off; 2: one of the generator's.
  if (getenv("EYES_CARRY")) {
    HMODULE streamline = LoadLibraryW(L"sl.interposer.dll"), generator = LoadLibraryW(L"sl.dlss_g.dll");
    void* set{};
    if (!streamline || !generator || reinterpret_cast<int (*)(unsigned, const char*, void**)>(GetProcAddress(streamline, "slGetFeatureFunction"))(1000, "slDLSSGSetOptions", &set) || !set)
      printf("FAILED: no Streamline\n"), give_up();
    carrier.Attach(reinterpret_cast<ID3D12CommandQueue* (*)(ID3D12Device*)>(GetProcAddress(generator, "standin_queue"))(dev.Get()));
  }
  ComPtr<IDXGIFactory2> factory;
  CHECK(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
  DXGI_SWAP_CHAIN_DESC1 sd{};
  sd.Width = W, sd.Height = H, sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM, sd.SampleDesc.Count = 1;
  sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, sd.BufferCount = carrier ? 6 : 3, sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  ComPtr<IDXGISwapChain1> c;
  CHECK(factory->CreateSwapChainForHwnd(carrier ? carrier.Get() : queue.Get(), window, &sd, nullptr, nullptr, &c));
  CHECK(c.As(&chain));
}
// EYES_REUSED=1: the next swapchain's buffers come to lie where textures were that the base knew, and that are gone; new lists and allocators where others
// were. Where a new object comes to lie is the allocator's choice, so it is tried until at least one buffer does.
void make_chain_where_others_were(const std::string& lists) {
  for (int tries = 1; tries <= 40; ++tries) {
    std::vector<ComPtr<ID3D12Resource>> before;
    for (int i = 0; i < 64; ++i) before.push_back(committed(D3D12_HEAP_TYPE_DEFAULT, texture(64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET), D3D12_RESOURCE_STATE_RENDER_TARGET));
    std::vector<void*> freed;
    for (auto& b : before) freed.push_back(b.Get());
    before.clear();
    make_chain();
    DXGI_SWAP_CHAIN_DESC1 d{};
    CHECK(chain->GetDesc1(&d));
    UINT there = 0;
    for (UINT i = 0; i < d.BufferCount; ++i) {
      ComPtr<ID3D12Resource> b;
      CHECK(chain->GetBuffer(i, IID_PPV_ARGS(&b)));
      there += std::find(freed.begin(), freed.end(), b.Get()) != freed.end();
    }
    if (there || tries == 40) {
      printf("%u of the new swapchain's %u buffers%s lie where others were. ", there, d.BufferCount, lists.c_str());
      return;
    }
    chain.Reset();
  }
}
void start(bool many_tables) {  // many_tables: four with constants for each draw, as Resynced's materials have
  if (getenv("EYES_SHOWN")) shown::watch();
  if (getenv("EYES_REBUILD")) below::watch();
  CHECK(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)));
  D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5{};
  D3D12_FEATURE_DATA_D3D12_OPTIONS7 o7{};
  dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof(o5));
  dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &o7, sizeof(o7));
  D3D12_FEATURE_DATA_D3D12_OPTIONS o{};
  dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof(o));
  if (o5.RaytracingTier < D3D12_RAYTRACING_TIER_1_1 || !o.TiledResourcesTier) printf("FAILED: no ray queries or tiles on this card\n"), give_up();
  has_mesh = o7.MeshShaderTier != 0;  // vkd3d-proton hides them on the software driver
  if (!has_mesh) printf("no mesh shaders here: ordinary draws instead. ");
  // EYES_AROUND=1: the game makes its queue in a function that a frame generator's library calls.
  static const auto make = [] {
    const D3D12_COMMAND_QUEUE_DESC d{D3D12_COMMAND_LIST_TYPE_DIRECT};
    CHECK(dev->CreateCommandQueue(&d, IID_PPV_ARGS(&queue)));
  };
  if (getenv("EYES_AROUND")) reinterpret_cast<void (*)(void (*)())>(GetProcAddress(LoadLibraryW(L"amd_fidelityfx_framegeneration_dx12.dll"), "standin_around"))([] { make(); });
  else make();
  const D3D12_COMMAND_QUEUE_DESC qd2{D3D12_COMMAND_LIST_TYPE_COMPUTE};
  CHECK(dev->CreateCommandQueue(&qd2, IID_PPV_ARGS(&other_queue)));
  WNDCLASSW wc{};
  wc.lpfnWndProc = DefWindowProcW, wc.hInstance = GetModuleHandleW(nullptr), wc.lpszClassName = L"eyes-test";
  RegisterClassW(&wc);
  window = CreateWindowW(wc.lpszClassName, L"eyes-test", WS_POPUP, 0, 0, W, H, nullptr, nullptr, wc.hInstance, nullptr);
  // For a stand-in of the compositor (tools/lab/hyprland/display.py), which tells windows apart by their titles.
  if (FILE* f = fopen("xid", "wb")) fprintf(f, "%llu", (unsigned long long)(uintptr_t)GetPropW(window, L"__wine_x11_whole_window")), fclose(f);
  make_chain();

  const D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 1, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 5, 1},
                                           {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 6, 0, 0, 2}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 6, 0, 0, 8}};
  const D3D12_DESCRIPTOR_RANGE others[3][2] = {{{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 2, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 3, 1}},
                                               {{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 4, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 6, 1}},
                                               {{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 7, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 8, 1}}};
  D3D12_ROOT_PARAMETER p[6]{};
  for (int i = 0; i < 3; ++i) p[3 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, p[3 + i].DescriptorTable = {2, others[i]};
  p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, p[0].DescriptorTable = {4, ranges};
  p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, p[1].Constants = {1, 0, 4};
  p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV, p[2].Descriptor = {6, 0};
  const D3D12_ROOT_SIGNATURE_DESC rd{many_tables ? 6u : 3u, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ComPtr<ID3DBlob> blob;
  CHECK(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
  CHECK(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
  visible = descriptors(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, tables * table, true);
  staging = descriptors(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, tables_each * table, false);
  rtvs = descriptors(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 15, false), dsvs = descriptors(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, false);
  step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  // EYES_HEAPS=N: a depth view whose handle lies among those of another heap. With vkd3d-proton that happens by chance, with small heaps beside larger
  // ones; each N tries it with others. No more than 14 large ones: each takes 120 MB on lavapipe whatever its size, and as much for the right eye (measured).
  if (!getenv("EYES_HEAPS")) return;
  const int with = atoi(getenv("EYES_HEAPS"));
  static std::vector<ComPtr<ID3D12DescriptorHeap>> large, small;
  for (int i = 0; i < 14 * 9; ++i) {
    if (i % 9 == 0) large.push_back(descriptors(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64u << (i / 9 * with + with - 1) % 11, false));
    small.push_back(descriptors(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1u << i % (3 + with), false));
    const auto at = small.back()->GetCPUDescriptorHandleForHeapStart().ptr;
    for (const auto& h : large)
      if (at - h->GetCPUDescriptorHandleForHeapStart().ptr < h->GetDesc().NumDescriptors * step) {
        printf("other heap: a depth view's handle lies among its %u handles, found with %d heaps\n", h->GetDesc().NumDescriptors, i + 1);
        dsvs = small.back();
        return;
      }
  }
}
D3D12_CPU_DESCRIPTOR_HANDLE place(ID3D12DescriptorHeap* h, UINT i) { return {h->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * step}; }
D3D12_GPU_DESCRIPTOR_HANDLE shown(UINT t) { return {visible->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(t) * table * step}; }
struct Lists {
  ComPtr<ID3D12CommandAllocator> allocators[in_flight];
  ComPtr<ID3D12GraphicsCommandList6> list;
  void make(D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT) {
    for (auto& a : allocators) CHECK(dev->CreateCommandAllocator(type, IID_PPV_ARGS(&a)));
    CHECK(dev->CreateCommandList(0, type, allocators[0].Get(), nullptr, IID_PPV_ARGS(&list)));
    CHECK(list->Close());
  }
  ID3D12GraphicsCommandList6* open(UINT slot) {
    CHECK(allocators[slot]->Reset());
    CHECK(list->Reset(allocators[slot].Get(), nullptr));
    ID3D12DescriptorHeap* h[] = {visible.Get()};
    list->SetDescriptorHeaps(1, h);
    list->SetComputeRootSignature(root.Get());
    if (list->GetType() == D3D12_COMMAND_LIST_TYPE_COMPUTE) return list.Get();
    list->SetGraphicsRootSignature(root.Get());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    const D3D12_VIEWPORT v{0, 0, W, H, 0, 1};
    const D3D12_RECT r{0, 0, W, H};
    list->RSSetViewports(1, &v), list->RSSetScissorRects(1, &r);
    return list.Get();
  }
};
bool frozen{};  // EYES_FREEZE=1: the camera stands, and every frame writes the same constants to the same place
// EYES_CUT=100:3.6:1: from that frame on the lens is so many times longer; with a third number other than 0 DLSS is told in that frame to begin anew. Three more,
// :120:60:1.2, and from frame 120 on it changes within 60 frames, evenly, to 1.2 times.
struct Cut {
  UINT frame = ~0u;
  double zoom = 1;
  int told = 0;
  unsigned glides = ~0u, within = 1;
  double to = 1;
  Cut() {
    if (const char* s = getenv("EYES_CUT")) sscanf(s, "%u:%lf:%d:%u:%u:%lf", &frame, &zoom, &told, &glides, &within, &to);
  }
  double at(UINT now) const {
    if (now < frame) return 1;
    return now < glides ? zoom : zoom * std::pow(to / zoom, std::min(1., double(now - glides) / within));
  }
};
const Cut& cut() {
  static const Cut one;
  return one;
}
Frame camera_at(UINT frame) {
  const double zoom = cut().at(frame), zoom_before = [&] {
    // EYES_KEPT=1.26: the lens of the frame before is always that one, as with a map that opens over a world that stands still.
    static const double kept = getenv("EYES_KEPT") ? atof(getenv("EYES_KEPT")) : 0;
    return kept ? kept : frame ? cut().at(frame - 1) : zoom;
  }();
  if (frozen) frame = 5;
  // EYES_SWAY=1: it also goes to and fro, by up to 33 mm a frame. EYES_WALK=.02: from frame 40 to 80 it walks sideways, by so much in each frame. Else it only turns.
  static const double sway = getenv("EYES_SWAY") ? .3 : 0, walk = getenv("EYES_WALK") ? atof(getenv("EYES_WALK")) : 0;
  const auto at = [](int n) { return Camera{.06 * std::sin(n * .11), .03 * std::cos(n * .07), {10 + sway * std::sin(n * .11) + walk * std::clamp(n - 40, 0, 40), 20, 3}}; };
  return {at(int(frame)), at(int(frame) - 1), .001 * (frame % 3), -.0007 * (frame % 2), false, zoom, zoom_before};
}

// EYES_SCRIPT="60:stereo=0 120:fg.multiplier=3": what to write to the base's settings in which frame, in [eyes] or the section before the point.
void script(UINT frame) {
  static const std::string all = getenv("EYES_SCRIPT") ? getenv("EYES_SCRIPT") : "";
  for (size_t at = 0; at < all.size();) {
    const auto end = std::min(all.find(' ', at), all.size());
    const auto step = all.substr(at, end - at);
    const auto colon = step.find(':'), equals = step.find('=');
    if (colon != step.npos && equals != step.npos && UINT(atoi(step.c_str())) == frame) {
      char file[MAX_PATH]{};
      GetModuleFileNameA(nullptr, file, MAX_PATH);
      strcpy(strrchr(file, '\\') + 1, getenv("EYES_INI") ? getenv("EYES_INI") : "anvil12-eyes.ini");
      const auto name = step.substr(colon + 1, equals - colon - 1);
      const auto point = name.find('.');
      WritePrivateProfileStringA(point == name.npos ? "eyes" : name.substr(0, point).c_str(), name.substr(point == name.npos ? 0 : point + 1).c_str(), step.substr(equals + 1).c_str(), file);
    }
    at = end + 1;
  }
}

// EYES_FLIP=1: every 16th frame (as often as the base looks) the settings file is replaced as a whole, by turns with one and another distance and groups, while a
// second thread submits all the time: so the first submission of a frame can come while the base reads the file.
void flip(UINT frame) {
  char file[MAX_PATH]{};
  GetModuleFileNameA(nullptr, file, MAX_PATH);
  strcpy(strrchr(file, '\\') + 1, getenv("EYES_INI") ? getenv("EYES_INI") : "anvil12-eyes.ini");
  const std::string next = std::string(file) + ".new";
  FILE* f = fopen(next.c_str(), "wb");
  fprintf(f, "[eyes]\r\nenabled=1\r\nstereo=1\r\nfrom_start=1\r\n%s\r\n", frame / 16 % 2 ? "distance=0.05\r\ngroups=main" : "distance=0.1\r\ngroups=main,own");
  fclose(f);
  MoveFileExA(next.c_str(), file, MOVEFILE_REPLACE_EXISTING);
}

int picture(UINT frames, double stand, const char* file) {
  auto quiet = compute("quiet"), cull = compute("cull"), place_boxes = compute("place_boxes"), shade = from_library("shade"), once = compute("once"), later = compute("later"), paint = compute("paint"), pattern = compute("pattern"), remember = compute("remember");
  auto many = graphics("many", "plain", true), one = graphics("one", "plain", true), show = graphics("full", "show", false);
  auto mesh = has_mesh ? meshes() : nullptr;

  // Two pictures in the same memory, the list of visible objects in a third place of the same heaps.
  const auto small = texture(64, 36, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ComPtr<ID3D12Heap> heap, buffers;
  D3D12_HEAP_DESC hd{1 << 20, {D3D12_HEAP_TYPE_DEFAULT}, 0, D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES};
  CHECK(dev->CreateHeap(&hd, IID_PPV_ARGS(&heap)));
  hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
  CHECK(dev->CreateHeap(&hd, IID_PPV_ARGS(&buffers)));
  ComPtr<ID3D12Resource> image[2], seen, reserved;
  constexpr auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  constexpr auto read = D3D12_RESOURCE_STATES(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  for (auto& i : image) CHECK(dev->CreatePlacedResource(heap.Get(), 65536, &small, uav, nullptr, IID_PPV_ARGS(&i)));
  // Made in the first frame and only read from then on: a texture and half of a buffer. The other half is the other queue's.
  ComPtr<ID3D12Resource> old_image, kept, fed;
  CHECK(dev->CreatePlacedResource(heap.Get(), 131072, &small, uav, nullptr, IID_PPV_ARGS(&old_image)));
  kept = committed(D3D12_HEAP_TYPE_DEFAULT, buffer(1024, true), uav);
  // No shader writes this one: it is read, then filled from `kept` in the same list, for the next frame. As Resynced's R301.
  const auto fed_desc = buffer(256);
  CHECK(dev->CreatePlacedResource(buffers.Get(), 524288, &fed_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&fed)));
  const auto list_desc = buffer(4096, true), history_desc = buffer(65536, true);
  CHECK(dev->CreatePlacedResource(buffers.Get(), 131072, &list_desc, uav, nullptr, IID_PPV_ARGS(&seen)));
  // A buffer in tiles, on memory of its own.
  CHECK(dev->CreateReservedResource(&history_desc, uav, nullptr, IID_PPV_ARGS(&reserved)));
  const D3D12_TILED_RESOURCE_COORDINATE origin{};
  const D3D12_TILE_REGION_SIZE region{1};
  const UINT tile = 4, tile_count = 1;
  queue->UpdateTileMappings(reserved.Get(), 1, &origin, &region, buffers.Get(), 1, nullptr, &tile, &tile_count, D3D12_TILE_MAPPING_FLAG_NONE);

  const auto def = D3D12_HEAP_TYPE_DEFAULT;
  auto args = committed(def, buffer(64, true), uav), predicate = committed(def, buffer(64, true), uav);
  const UINT boxes = getenv("EYES_BOXES") ? UINT(atoi(getenv("EYES_BOXES"))) : 0, things = boxes >= 5 ? 6 : 4, things_size = things * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
  auto boxes_beside = committed(def, buffer(things_size, false), D3D12_RESOURCE_STATE_COPY_DEST);
  auto instances = committed(def, buffer(things_size, true), D3D12_RESOURCE_STATE_COPY_DEST);  // filled by the CPU, as Resynced's
  auto colour = committed(def, texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET), D3D12_RESOURCE_STATE_RENDER_TARGET);
  // EYES_SHOWN=1: with generated frames. DLSS gets motion and depth of the picture's size, and each picture carries its number.
  const bool generated = getenv("EYES_SHOWN");
  auto depth = committed(def, texture(W, H, generated ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL), D3D12_RESOURCE_STATE_DEPTH_WRITE);
  auto upload = committed(D3D12_HEAP_TYPE_UPLOAD, buffer(1 << 20), D3D12_RESOURCE_STATE_GENERIC_READ);
  auto* mapped = map<char>(upload.Get());
  auto counts = committed(D3D12_HEAP_TYPE_READBACK, buffer(4096), D3D12_RESOURCE_STATE_COPY_DEST);
  auto* counted = map<UINT64>(counts.Get());
  const UINT pitch = W * 4;
  ComPtr<ID3D12Resource> back[in_flight];
  unsigned char* pixels[in_flight];
  for (UINT i = 0; i < in_flight; ++i) back[i] = committed(D3D12_HEAP_TYPE_READBACK, buffer(2 * pitch * H), D3D12_RESOURCE_STATE_COPY_DEST), pixels[i] = map<unsigned char>(back[i].Get());

  // Upload memory: constants from 0, objects at 512K, a triangle, zeros.
  struct Object {
    float at[3], size;
  };
  std::vector<Object> objects(object_count);
  srand(7);
  const auto any = [] { return float(rand() % 1000) / 1000; };
  for (auto& o : objects) {
    const float d = 4 + 30 * any();
    o = {{10 + (any() - .5f) * d * 1.6f, 20 - d, 3 + (any() - .5f) * d * .8f}, .3f + any()};
  }
  // 60 hides 61 from the eye at the middle; a step to the right shows 61's edge. 62 is drawn while 61 is seen.
  objects[60] = {{10 - 1, 15, 3}, 2}, objects[61] = {{10 - .27f, 10, 3}, .5f}, objects[62] = {{10 + 1.5f, 17, 4}, .5f};
  objects[63] = {{10 + 1.2f, 16, 2.7f}, .5f};
  memcpy(mapped + 524288, objects.data(), objects.size() * sizeof(Object));
  const float triangle[9] = {-.5f, 0, -.5f, .5f, 0, -.5f, 0, 0, .5f};
  memcpy(mapped + 600000 / 256 * 256, triangle, sizeof(triangle));
  const UINT64 triangle_at = upload->GetGPUVirtualAddress() + 600000 / 256 * 256, zeros = 700416;

  D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
  geometry.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
  geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT, geometry.Triangles.VertexCount = 3, geometry.Triangles.VertexBuffer = {triangle_at, 12};
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bottom{}, top{};
  bottom.Inputs = {D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, 1, D3D12_ELEMENTS_LAYOUT_ARRAY, {}};
  bottom.Inputs.pGeometryDescs = &geometry;
  top.Inputs = {D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, things, D3D12_ELEMENTS_LAYOUT_ARRAY, {}};
  top.Inputs.InstanceDescs = instances->GetGPUVirtualAddress();
  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO need{}, need2{};
  dev->GetRaytracingAccelerationStructurePrebuildInfo(&bottom.Inputs, &need);
  dev->GetRaytracingAccelerationStructurePrebuildInfo(&top.Inputs, &need2);
  constexpr auto structure = D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
  auto low = committed(def, buffer(need.ResultDataMaxSizeInBytes, true), structure), world = committed(def, buffer(need2.ResultDataMaxSizeInBytes, true), structure);
  auto scratch = committed(def, buffer(std::max(need.ScratchDataSizeInBytes, need2.ScratchDataSizeInBytes), true), uav);
  bottom.DestAccelerationStructureData = low->GetGPUVirtualAddress(), top.DestAccelerationStructureData = world->GetGPUVirtualAddress();
  bottom.ScratchAccelerationStructureData = top.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();

  D3D12_INDIRECT_ARGUMENT_DESC ad{};
  ad.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
  const D3D12_COMMAND_SIGNATURE_DESC csd{sizeof(D3D12_DRAW_ARGUMENTS), 1, &ad, 0};
  ComPtr<ID3D12CommandSignature> signature;
  CHECK(dev->CreateCommandSignature(&csd, nullptr, IID_PPV_ARGS(&signature)));
  const D3D12_QUERY_HEAP_DESC qh{D3D12_QUERY_HEAP_TYPE_OCCLUSION, in_flight * 2};
  ComPtr<ID3D12QueryHeap> visibility;
  CHECK(dev->CreateQueryHeap(&qh, IID_PPV_ARGS(&visibility)));

  // Views: written once to a heap of the CPU's, copied into the shader's for every pass.
  enum { cull_table, shade_table, pattern_table, remember_table, draw_table, show_table, show_table2, old_table, show_table3, once_table, lamp_table, precompute_table, light_table, depth_table, simulate_table, simulate_table2, scrap_table, scrap_table2, drop_table, drop_table2, hud_table, solid_table, plain_solid_table, plant_table, planted_table, skin_table, figure_table, stream_table, streamed_table, light_table2, cluster_table, hits_table, boxes_table, expose_table, exposed_table, before_table, kinds };
  static_assert(kinds <= tables_each);
  const auto srv = [&](UINT t, UINT i, ID3D12Resource* r, UINT stride, UINT64 first, UINT n) {
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (!stride) d.Format = DXGI_FORMAT_R8G8B8A8_UNORM, d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D, d.Texture2D.MipLevels = 1;
    else d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER, d.Buffer = {first, n, stride, D3D12_BUFFER_SRV_FLAG_NONE};
    dev->CreateShaderResourceView(r, &d, place(staging.Get(), t * table + 2 + i));
  };
  const auto uavs = [&](UINT t, UINT i, ID3D12Resource* r, UINT stride, UINT n, UINT64 first = 0) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
    if (!n) d.Format = DXGI_FORMAT_R8G8B8A8_UNORM, d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    else d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER, d.Buffer.FirstElement = first, d.Buffer.NumElements = n, d.Buffer.StructureByteStride = stride;
    if (n && !stride) d.Format = DXGI_FORMAT_R32_TYPELESS, d.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    dev->CreateUnorderedAccessView(r, nullptr, &d, place(staging.Get(), t * table + 8 + i));
  };
  for (UINT t = 0; t < kinds; ++t) {
    srv(t, 0, upload.Get(), sizeof(Object), 524288 / sizeof(Object), object_count);
    for (UINT i : {1u, 3u, 4u}) srv(t, i, nullptr, 16, 0, 1);
    srv(t, 2, nullptr, 0, 0, 0);
    D3D12_SHADER_RESOURCE_VIEW_DESC a{};
    a.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE, a.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    a.RaytracingAccelerationStructure.Location = world->GetGPUVirtualAddress();
    dev->CreateShaderResourceView(nullptr, &a, place(staging.Get(), t * table + 7));
    for (UINT i : {0u, 5u}) uavs(t, i, nullptr, 16, 1);
    for (UINT i : {1u, 2u, 3u}) uavs(t, i, nullptr, 0, 1);
    uavs(t, 4, nullptr, 0, 0);
  }
  // What the rays meet, in every frame anew. EYES_BOXES=1: placed around the eye, by the CPU; the rays then start at 0. 2: at places in the world, but written
  // by the card. 3: as 2, by the CPU, but a pass runs between the copy and the build. 4: as 3, but it is a copy from the card's own memory.
  // 5: as 1, 6: at places in the world, by the CPU, both with half of them riding along with the camera, as a ship does, in another order each time, and with
  // two more that nobody can tell apart.
  uavs(boxes_table, 1, instances.Get(), 0, 64);
  uavs(cull_table, 0, seen.Get(), 4, 1024), uavs(cull_table, 1, args.Get(), 0, 16), uavs(cull_table, 2, predicate.Get(), 0, 16);
  srv(shade_table, 1, reserved.Get(), 16, 0, 64), uavs(shade_table, 4, image[0].Get(), 0, 0);
  uavs(pattern_table, 4, image[1].Get(), 0, 0);
  srv(shade_table, 3, fed.Get(), 4, 0, 64), srv(shade_table, 4, kept.Get(), 16, 0, 64), uavs(once_table, 5, kept.Get(), 16, 64), uavs(before_table, 5, kept.Get(), 16, 64);
  uavs(old_table, 4, old_image.Get(), 0, 0), srv(show_table3, 2, old_image.Get(), 0, 0, 0);
  srv(remember_table, 3, seen.Get(), 4, 0, 1024), uavs(remember_table, 5, reserved.Get(), 16, 64);
  srv(show_table, 2, image[0].Get(), 0, 0, 0), srv(show_table2, 2, image[1].Get(), 0, 0, 0);
  const auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart(), dsv = dsvs->GetCPUDescriptorHandleForHeapStart();
  dev->CreateRenderTargetView(colour.Get(), nullptr, rtv);
  const D3D12_DEPTH_STENCIL_VIEW_DESC as_depth{DXGI_FORMAT_D32_FLOAT, D3D12_DSV_DIMENSION_TEXTURE2D};
  dev->CreateDepthStencilView(depth.Get(), generated ? &as_depth : nullptr, dsv);

  // EYES_MORE=1: matrices that carry an object, a compute pass that works places out for later draws, and a G-buffer with motion in it.
  // EYES_PLANT=1: a picture that both eyes share is filled from one that each has.
  const bool more = getenv("EYES_MORE"), plant = getenv("EYES_PLANT");
  auto lamp = graphics("lamp", "plain", false), five = graphics("full", "gbuffer", false, true), precompute = compute("precompute");
  auto places = committed(def, buffer(64, true), uav);
  srv(lamp_table, 1, places.Get(), 16, 0, 4), uavs(precompute_table, 5, places.Get(), 16, 4);
  ComPtr<ID3D12Resource> five_targets[5], shared_picture;
  D3D12_CPU_DESCRIPTOR_HANDLE five_views[5];
  for (UINT i = 0; i < 5; ++i) {
    five_targets[i] = committed(def, texture(64, 36, gbuffer_formats[i], D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET), D3D12_RESOURCE_STATE_RENDER_TARGET);
    five_views[i] = {rtv.ptr + SIZE_T(i + 1) * dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV)};
    dev->CreateRenderTargetView(five_targets[i].Get(), nullptr, five_views[i]);
  }
  // EYES_SOLIDS=1: things in the G-buffer that take no camera from the main block, as Resynced's cannonballs: a block of their own holds camera x place for
  // this frame (rows 9 to 12) and the last one (13 to 16). The second one's place is that of the world, so its block holds the plain camera.
  const bool solids = getenv("EYES_SOLIDS"), has_interface = getenv("EYES_INTERFACE");
  Interface elements;
  if (has_interface) elements.make();
  const bool has_map = getenv("EYES_MAP");  // with EYES_SHOWN and EYES_DLSS
  Mapped on_map;
  if (has_map) on_map.make();
  ComPtr<ID3D12PipelineState> solid_thing;
  ComPtr<ID3D12Resource> solid_targets[4];
  D3D12_CPU_DESCRIPTOR_HANDLE solid_views[5]{rtv};
  if (solids) {
    solid_thing = graphics("solid", "solid_pixel", false, true);
    for (UINT i = 1; i < 5; ++i) {
      solid_targets[i - 1] = committed(def, texture(W, H, gbuffer_formats[i], D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET), D3D12_RESOURCE_STATE_RENDER_TARGET);
      solid_views[i] = {rtv.ptr + SIZE_T(i + 10) * dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV)};
      dev->CreateRenderTargetView(solid_targets[i - 1].Get(), nullptr, solid_views[i]);
    }
  }
  // EYES_WRONG=A-B: what EYES_BOXES and EYES_REBUILD do wrong they do only from frame A until B (0: to the end). EYES_WORLD=N: with EYES_SOLIDS there is a
  // load until frame N, which draws nothing into the G-buffer, or with EYES_FIGURE=1 two things. From then on it is ten. EYES_AGAIN=K: both begin anew every K frames.
  UINT wrong_from = 0, wrong_end = 0;
  if (const char* w = getenv("EYES_WRONG")) sscanf(w, "%u-%u", &wrong_from, &wrong_end);
  const UINT again_every = getenv("EYES_AGAIN") ? UINT(atoi(getenv("EYES_AGAIN"))) : ~0u;
  const auto wrong = [=](UINT n) { return n %= again_every, n >= wrong_from && (!wrong_end || n < wrong_end); };
  const UINT world_from = getenv("EYES_WORLD") ? UINT(atoi(getenv("EYES_WORLD"))) : 0;
  const UINT load_draws = getenv("EYES_FIGURE") ? 2 : 0;
  // EYES_LAMPS=1: lamps whose places and shadow matrices the CPU writes relative to the camera, and copies bring to the GPU, with the sizes and in the
  // order of Resynced's. 2: a second such pair, as with ray tracing, for the lights of what the rays meet, and the block of constants from which a pass works
  // out where they reach. 3: one record holds what is no place.
  const int rebuilds = getenv("EYES_REBUILD") ? atoi(getenv("EYES_REBUILD")) : 0;
  const int lights = getenv("EYES_LAMPS") ? atoi(getenv("EYES_LAMPS")) : 0;
  constexpr UINT lamp_counts[2] = {5, 4}, lamp_size = 96, shadow_size = 744, pair_size = 4352, reaches_size = 16384, squares = 256 * 64;
  const int pairs = lights == 2 ? 2 : lights ? 1 : 0;
  ComPtr<ID3D12PipelineState> cluster, hits;
  ComPtr<ID3D12Resource> reached;
  auto light = graphics("lit", "tinted", false);
  ComPtr<ID3D12Resource> lamp_places[2], lamp_shadows[2];
  for (int i = 0; i < 2; ++i) lamp_places[i] = committed(def, buffer(512 * lamp_size, true), D3D12_RESOURCE_STATE_COPY_DEST), lamp_shadows[i] = committed(def, buffer(512 * shadow_size, true), D3D12_RESOURCE_STATE_COPY_DEST);
  srv(light_table, 1, lamp_places[0].Get(), 16, 0, 512 * lamp_size / 16), srv(light_table, 3, lamp_shadows[0].Get(), 4, 0, 512 * shadow_size / 4);
  if (pairs == 2) {
    cluster = compute("cluster"), hits = compute("hits"), reached = committed(def, buffer(squares * 4, true), uav);
    srv(light_table2, 1, lamp_places[1].Get(), 16, 0, 512 * lamp_size / 16), srv(light_table2, 3, lamp_shadows[1].Get(), 4, 0, 512 * shadow_size / 4);
    uavs(cluster_table, 0, reached.Get(), 4, squares);
    srv(hits_table, 1, lamp_places[1].Get(), 16, 0, 512 * lamp_size / 16), srv(hits_table, 3, reached.Get(), 4, 0, squares), uavs(hits_table, 4, image[1].Get(), 0, 0);
  }
  shared_picture = committed(def, texture(64, 36, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE), D3D12_RESOURCE_STATE_COPY_DEST);
  CHECK(shared_picture->SetName(L"planted picture"));

  // EYES_OWNER=1: two textures in the same memory, the older one written last (frame 20; the newer one in frame 10), from then on only read, and the aliasing
  // barriers name nobody, as Resynced's. The right eye has to get the older one's content.
  const bool owners = getenv("EYES_OWNER");
  ComPtr<ID3D12Heap> targets_heap;
  ComPtr<ID3D12Resource> older, newer_one, unused_map;  // and a square depth map there that nobody uses: the log has to name it
  D3D12_CPU_DESCRIPTOR_HANDLE pair_views[2]{};
  if (owners) {
    const D3D12_HEAP_DESC th{1 << 20, {D3D12_HEAP_TYPE_DEFAULT}, 0, D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES};
    CHECK(dev->CreateHeap(&th, IID_PPV_ARGS(&targets_heap)));
    const auto a = texture(64, 36, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET), b = texture(16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const auto map_desc = texture(64, 64, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    CHECK(dev->CreatePlacedResource(targets_heap.Get(), 0, &map_desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&unused_map)));
    CHECK(dev->CreatePlacedResource(targets_heap.Get(), 0, &a, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&older)));
    CHECK(dev->CreatePlacedResource(targets_heap.Get(), 0, &b, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&newer_one)));
    for (UINT i = 0; i < 2; ++i) {
      pair_views[i] = {rtv.ptr + SIZE_T(6 + i) * dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV)};
      dev->CreateRenderTargetView(i ? newer_one.Get() : older.Get(), nullptr, pair_views[i]);
    }
  }

  // EYES_PLANTS=1: every 20 frames eight clusters of plants are laid out elsewhere. Four frames later the CPU knows their slots, draws them and gives the old
  // ones' slots back.
  const bool plants = getenv("EYES_PLANTS");
  constexpr UINT clusters = 8, plant_slots = 16, relaid = 20, known = 4;
  static_assert(known > in_flight);
  ComPtr<ID3D12PipelineState> plant_start, plant_lay, plant_gone, planted;
  ComPtr<ID3D12Resource> plant_free, plant_result, plant_store, plant_back;
  UINT plant_now[clusters]{}, plant_name = ~0u;  // the slots that are drawn, and the number of their layout
  const UINT* plant_read{};
  if (plants) {
    plant_start = compute("plant_start"), plant_lay = compute("plant"), plant_gone = compute("plant_gone"), planted = graphics("planted", "plain", false);
    plant_free = committed(def, buffer(256, true), uav), plant_result = committed(def, buffer(256, true), uav), plant_store = committed(def, buffer(plant_slots * 4 * 16, true), uav);
    plant_back = committed(D3D12_HEAP_TYPE_READBACK, buffer(256), D3D12_RESOURCE_STATE_COPY_DEST), plant_read = map<UINT>(plant_back.Get());
    uavs(plant_table, 1, plant_free.Get(), 0, 64), uavs(plant_table, 2, plant_result.Get(), 0, 64), uavs(plant_table, 5, plant_store.Get(), 16, plant_slots * 4);
    srv(planted_table, 1, plant_store.Get(), 16, 0, plant_slots * 4);
  }

  // EYES_STREAM=1: every 20 frames four of 16 pieces of geometry are marked as to be unloaded. Four frames later the CPU knows which, and loads them again.
  // As with the particles, the camera that decides is always the left eye's: with STAND this is what one decision for both eyes looks like from beside.
  const bool streams = getenv("EYES_STREAM");
  constexpr UINT stream_pieces = 16;
  ComPtr<ID3D12PipelineState> stream_start, stream_decide, stream_load, stream_show;
  ComPtr<ID3D12Resource> stream_loaded, stream_list, stream_store, stream_back;
  const UINT* stream_read{};
  if (streams) {
    stream_start = compute("stream_start"), stream_decide = compute("stream_decide"), stream_load = compute("stream_load"), stream_show = compute("stream_show");
    if (!planted) planted = graphics("planted", "plain", false);
    stream_loaded = committed(def, buffer(512, true), uav), stream_list = committed(def, buffer(256, true), uav), stream_store = committed(def, buffer(stream_pieces * 4 * 16, true), uav);
    stream_back = committed(D3D12_HEAP_TYPE_READBACK, buffer(256), D3D12_RESOURCE_STATE_COPY_DEST), stream_read = map<UINT>(stream_back.Get());
    uavs(stream_table, 1, stream_loaded.Get(), 0, 128), uavs(stream_table, 2, stream_list.Get(), 0, 64), uavs(stream_table, 5, stream_store.Get(), 16, stream_pieces * 4);
    srv(streamed_table, 1, stream_store.Get(), 16, 0, stream_pieces * 4);
  }

  // EYES_EXPOSURE=1: an automatic exposure that glides from frame to frame, with a cut in frame 90; a field in the picture shows its values. 2: set twice in each
  // frame, in one list, and shown each time. 3: not set in every third frame. 4: its texture has 2x2 texels and two levels, which the base doesn't share. 5: in frame 120 all that
  // it uses is made anew. With STAND the left eye's camera measures, as with the streaming.
  const int exposes = getenv("EYES_EXPOSURE") ? atoi(getenv("EYES_EXPOSURE")) : 0;
  ComPtr<ID3D12PipelineState> expose_measure, expose_last, expose, exposed;
  ComPtr<ID3D12Resource> measured, exposure, exposures, exposure_texel, exposure_back;
  const auto make_exposure = [&] {
    measured = committed(def, buffer(256, true), uav), exposure = committed(def, buffer(32, true), uav), exposures = committed(def, buffer(16, true), uav);
    auto texel = texture(exposes == 4 ? 2 : 1, exposes == 4 ? 2 : 1, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    texel.MipLevels = exposes == 4 ? 2 : 1;
    exposure_texel = committed(def, texel, uav);
    uavs(expose_table, 0, measured.Get(), 4, 64), uavs(expose_table, 1, exposure.Get(), 0, 8), uavs(expose_table, 2, exposures.Get(), 0, 4), srv(exposed_table, 3, exposures.Get(), 4, 0, 4);
    D3D12_UNORDERED_ACCESS_VIEW_DESC u{DXGI_FORMAT_R32_FLOAT, D3D12_UAV_DIMENSION_TEXTURE2D};
    dev->CreateUnorderedAccessView(exposure_texel.Get(), nullptr, &u, place(staging.Get(), expose_table * table + 12));
    D3D12_SHADER_RESOURCE_VIEW_DESC s{DXGI_FORMAT_R32_FLOAT, D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
    s.Texture2D.MipLevels = texel.MipLevels;
    dev->CreateShaderResourceView(exposure_texel.Get(), &s, place(staging.Get(), exposed_table * table + 4));
  };
  if (exposes) {
    expose_measure = compute("expose_measure"), expose_last = compute("expose_last"), expose = compute("expose"), exposed = graphics("full", "exposed", false);
    exposure_back = committed(D3D12_HEAP_TYPE_READBACK, buffer(256), D3D12_RESOURCE_STATE_COPY_DEST);
    make_exposure();
  }

  // EYES_FIGURE=1: from frame 40 on a new buffer holds a figure that was copied there from the skinning's output. 2: it is filled again in every frame, after it
  // was drawn from, so it always shows the frame before.
  const int figures = getenv("EYES_FIGURE") ? atoi(getenv("EYES_FIGURE")) : 0;
  constexpr UINT figure_from = 40;
  ComPtr<ID3D12PipelineState> skin;
  ComPtr<ID3D12Resource> skinned, figure;
  if (figures) {
    skin = compute("skin"), skinned = committed(def, buffer(64, true), uav), uavs(skin_table, 5, skinned.Get(), 16, 4);
    if (!planted) planted = graphics("planted", "plain", false);
  }

  // EYES_PARTICLES=1: two sets of particles, simulated by the lists of two workers at once, with what Resynced's have: tiles, a clear of the counters
  // before, and memory that something else takes over behind them. The camera that simulates is always the left eye's: with STAND this is what one
  // simulation for both eyes looks like from beside. 2: from frame 100 on a view is written anew after the pass that uses it was recorded.
  // 3: the pass that isn't of the simulation stands between its two, reads what the first has written, and the second writes to the same buffers once more.
  // 4: as 3, and the two lists are submitted the other way round than they were begun.
  const int drops_of = getenv("EYES_PARTICLES") ? atoi(getenv("EYES_PARTICLES")) : 0;
  constexpr UINT drop_count = 256, before_them[2] = {0, 32};  // the second set's view doesn't begin where the buffer does
  auto depths = compute("depths"), drop_clear = compute("drop_clear"), drop_update = compute("drop_update"), drop_birth = compute("drop_birth"), drop_light = compute("drop_light");
  auto drop = graphics("drop", "plain", false);
  ComPtr<ID3D12Resource> depth_picture, particles[2], counters[2], scrap[2], lights_of[2];
  if (drops_of) {
    depth_picture = committed(def, small, uav);
    uavs(depth_table, 4, depth_picture.Get(), 0, 0);
    const auto drops_desc = buffer(65536, true), counters_desc = buffer(256, true);
    CHECK(dev->CreateReservedResource(&drops_desc, read, nullptr, IID_PPV_ARGS(&particles[0])));
    const UINT drops_tile = 7;
    queue->UpdateTileMappings(particles[0].Get(), 1, &origin, &region, buffers.Get(), 1, nullptr, &drops_tile, &tile_count, D3D12_TILE_MAPPING_FLAG_NONE);
    particles[1] = committed(def, buffer((drop_count + 32) * 16, true), read);
    for (UINT s = 0; s < 2; ++s) {
      CHECK(dev->CreatePlacedResource(buffers.Get(), 327680 + s * 65536, &counters_desc, uav, nullptr, IID_PPV_ARGS(&counters[s])));
      CHECK(dev->CreatePlacedResource(buffers.Get(), 327680 + s * 65536, &counters_desc, uav, nullptr, IID_PPV_ARGS(&scrap[s])));
      lights_of[s] = committed(def, buffer(drop_count * 4, true), uav);
      srv(simulate_table + s, 2, depth_picture.Get(), 0, 0, 0), uavs(simulate_table + s, 5, particles[s].Get(), 16, drop_count, before_them[s]);
      uavs(simulate_table + s, 1, counters[s].Get(), 0, 64), uavs(simulate_table + s, 0, lights_of[s].Get(), 4, drop_count);
      uavs(scrap_table + s, 1, scrap[s].Get(), 0, 64);
      srv(drop_table + s, 1, particles[s].Get(), 16, before_them[s], drop_count), srv(drop_table + s, 3, lights_of[s].Get(), 4, 0, drop_count);
    }
  }

  // EYES_HUD=1: a HUD in a picture of its own, a compute pass that puts it over the scene, as Resynced's, and four small quads drawn into the window after that.
  // 2: the same passes with nothing in the HUD and no quads. 3: as 1, but neither pass nor HUD nor quads in frames 80 to 109. 4: as 1, and from frame 80 on a
  // view of the pass is written anew after it was recorded. 5: as 1, and the pass runs twice in frames 80 to 109.
  const int hud = getenv("EYES_HUD") ? atoi(getenv("EYES_HUD")) : 0;
  ComPtr<ID3D12Resource> hud_layer, hud_scene, hud_final;
  ComPtr<ID3D12PipelineState> compose, stamp;
  D3D12_CPU_DESCRIPTOR_HANDLE hud_views[3]{};  // of the HUD, the result, and the window's picture
  if (hud) {
    compose = compute("compose"), stamp = compute("stamp");
    const auto plain = [&](D3D12_RESOURCE_FLAGS f, D3D12_RESOURCE_STATES s) { return committed(def, texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, f), s); };
    hud_layer = plain(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET), hud_scene = plain(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);  // as a scene is: without the flag only the left eye's would arrive in it
    hud_final = plain(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, uav);
    for (UINT i = 0; i < 3; ++i) hud_views[i] = {rtv.ptr + SIZE_T(8 + i) * dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV)};
    dev->CreateRenderTargetView(hud_layer.Get(), nullptr, hud_views[0]), dev->CreateRenderTargetView(hud_final.Get(), nullptr, hud_views[1]);
    srv(hud_table, 0, hud_layer.Get(), 0, 0, 0), srv(hud_table, 1, hud_scene.Get(), 0, 0, 0), srv(hud_table, 2, hud_scene.Get(), 0, 0, 0), uavs(hud_table, 0, hud_final.Get(), 0, 0);
  }

  // EYES_DLSS=N: from frame N on the picture goes through "DLSS" (anvil12_ngx_standin.cpp), called as Streamline calls the driver's.
  const bool upscales = getenv("EYES_DLSS");
  const UINT upscales_from = upscales ? UINT(atoi(getenv("EYES_DLSS"))) : 0;
  using Create = NVSDK_NGX_Result (*)(L*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
  using Evaluate = NVSDK_NGX_Result (*)(L*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, void*);
  Create create_dlss{};
  Evaluate evaluate_dlss{};
  aco::ngx::Params dlss_params;
  NVSDK_NGX_Handle* dlss{};
  ComPtr<ID3D12Resource> upscaled;
  // EYES_LEVELS=1: another quality level in frames 100, 130 and 160, as a game changes it: it waits for the GPU, gives the old feature back, and makes a new
  // one with a new texture for the result. The second level's result is smaller than the picture, as with Resynced's own "Performance".
  const bool levels = getenv("EYES_LEVELS");
  const UINT other_kind = getenv("EYES_OTHER") ? UINT(atoi(getenv("EYES_OTHER"))) : ~0u;  // EYES_OTHER=N: from frame N on another upscaler, which the base knows no copy of
  UINT out_w = W, out_h = H;
  if (upscales) {
    HMODULE ngx = LoadLibraryW(L"_nvngx.dll");
    if (!ngx) printf("FAILED: no _nvngx.dll\n"), give_up();
    create_dlss = reinterpret_cast<Create>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_CreateFeature"));
    evaluate_dlss = reinterpret_cast<Evaluate>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_EvaluateFeature"));
    NVSDK_NGX_Parameter* raw{};
    reinterpret_cast<NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter**)>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_AllocateParameters"))(&raw);
    dlss_params = aco::ngx::Params(raw);
    upscaled = committed(def, texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET), uav);
  }

  // Motion that says where it is in the picture, so that a shift shows (anvil12_eyes.hlsl, `between`).
  constexpr UINT number_w = 32, number_h = shown::top, number_pitch = 256, motion_pitch = W * 8;
  ComPtr<ID3D12Resource> motion, motion_data, numbers;
  unsigned char* number_at{};
  if (generated) {
    motion = committed(def, texture(W, H, DXGI_FORMAT_R32G32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS), D3D12_RESOURCE_STATE_COPY_DEST);
    motion_data = committed(D3D12_HEAP_TYPE_UPLOAD, buffer(motion_pitch * H), D3D12_RESOURCE_STATE_GENERIC_READ);
    auto* m = map<float>(motion_data.Get());
    for (UINT i = 0; i < W * H; ++i) m[i * 2] = (float(i % W) + .5f) / W, m[i * 2 + 1] = (float(i / W) + .5f) / H;
    numbers = committed(D3D12_HEAP_TYPE_UPLOAD, buffer(16 * number_pitch * number_h), D3D12_RESOURCE_STATE_GENERIC_READ);
    number_at = map<unsigned char>(numbers.Get());
  }
  // EYES_MENU="20:2 80:4 120:0": from which frame on the game asks Streamline for how many pictures; 0: off. EYES_REFLEX=1: it sets Reflex in each frame.
  // 2: and waits for it. EYES_WORK="0:60 120:0": from which frame on the game works how many milliseconds more on each, after that wait.
  int (*ask_generator)(const void*, const void*){};
  int (*ask_reflex)(const void*){};
  int (*sleep_reflex)(const void*){};
  if (getenv("EYES_MENU") || getenv("EYES_REFLEX")) {
    HMODULE streamline = LoadLibraryW(L"sl.interposer.dll");
    const auto get = streamline ? reinterpret_cast<int (*)(unsigned, const char*, void**)>(GetProcAddress(streamline, "slGetFeatureFunction")) : nullptr;
    if (!get || get(1000, "slDLSSGSetOptions", reinterpret_cast<void**>(&ask_generator)) || get(3, "slReflexSetOptions", reinterpret_cast<void**>(&ask_reflex)) || get(3, "slReflexSleep", reinterpret_cast<void**>(&sleep_reflex))) printf("FAILED: no Streamline\n"), give_up();
  }
  auto work = [&, more = 0u](UINT frame) mutable {
    static const std::string all = std::string(" ") + (getenv("EYES_WORK") ? getenv("EYES_WORK") : "");
    if (const auto at = all.find(" " + std::to_string(frame) + ":"); at != all.npos) more = UINT(atoi(all.c_str() + all.find(':', at) + 1));
    if (more) Sleep(more);
  };
  const auto menu = [&](UINT frame) {
    const std::string all = std::string(" ") + (getenv("EYES_MENU") ? getenv("EYES_MENU") : "");
    if (const auto at = all.find(" " + std::to_string(frame) + ":"); at != all.npos) {
      const UINT n = UINT(atoi(all.c_str() + all.find(':', at) + 1)), mode = n != 0, count = n ? n - 1 : 1;
      const unsigned char id[16]{0xcb, 0xf1, 0xc5, 0xfa, 0xfd, 0x2d, 0x36, 0x4f, 0xa1, 0xe6, 0x3a, 0x9e, 0x86, 0x52, 0x56, 0xc5};
      const UINT64 version = 3;
      alignas(8) unsigned char mine[120]{};
      memcpy(mine + 8, id, 16), memcpy(mine + 24, &version, 8), memcpy(mine + 32, &mode, 4), memcpy(mine + 36, &count, 4);
      ask_generator(nullptr, mine);
    }
    if (getenv("EYES_REFLEX")) {
      const unsigned char id[16]{0x1a, 0xf8, 0x3a, 0xf0, 0x0b, 0x6d, 0x02, 0x49, 0xa6, 0x51, 0xc4, 0x96, 0x5e, 0x21, 0x54, 0x34};
      const UINT64 version = 1;
      const UINT mode = 1, limit = 1000;
      alignas(8) unsigned char mine[48]{};
      memcpy(mine + 8, id, 16), memcpy(mine + 24, &version, 8), memcpy(mine + 32, &mode, 4), memcpy(mine + 36, &limit, 4);
      if (ask_reflex(mine) != 104) printf("FAILED: Reflex's answer is lost\n"), give_up();
      if (atoi(getenv("EYES_REFLEX")) == 2 && sleep_reflex(mine) != 105) printf("FAILED: the answer to Reflex's wait is lost\n"), give_up();
      static const auto got = reinterpret_cast<UINT (*)()>(GetProcAddress(GetModuleHandleW(L"sl.interposer.dll"), "standin_reflex"));
      static UINT last;
      if (const UINT now = got(); std::exchange(last, now) != now) printf("Reflex, frame %u: at least %u us\n", frame, now);
    }
  };
  // What the generator was told of each eye's camera, against where this program's camera stands. EYES_APART, EYES_SCREEN: the distance and the screen's, which have to be the settings' (tools/lab/eyes-test). With two
  // of these (2,1.25) the screen moves on the way, and the matrix to the frame before has to know both.
  struct Told {
    float to_clip[16], from_clip[16], to_before[16], from_before[16], place[3], up[3], right[3], ahead[3], near_plane, far_plane, tall, shape;
    UINT calls, reset;
  };
  // camera_off: the largest difference of any number that is compared, whatever it is: metres for places, halves of the picture's width or height for points in it.
  // It only means something if EYES_APART and EYES_SCREEN say what the run's settings do.
  double camera_off = 0, worst_camera = 0;
  UINT cameras = 0, begun_anew = 0;
  const auto check_cameras = [&](UINT frame) {
    static const auto told_of = reinterpret_cast<BOOL (*)(int, void*)>(GetProcAddress(GetModuleHandleW(L"_nvngx.dll"), "standin_told"));
    static UINT seen_calls[2];
    static double apart = getenv("EYES_APART") ? atof(getenv("EYES_APART")) : 0;
    static const char* wider = getenv("EYES_APART") ? strchr(getenv("EYES_APART"), ',') : nullptr;  // 0.1,0.2: the distance changes on the way, once and for good
    const double screen_at = getenv("EYES_SCREEN") ? atof(getenv("EYES_SCREEN")) : 0;
    const auto f = camera_at(frame);
    const auto part_at = [&](double metres, double zoom = 1) { return metres > 0 ? std::lround(fx * zoom * apart / metres * W / 4) / double(W) : 0; };
    const char* second = getenv("EYES_SCREEN") ? strchr(getenv("EYES_SCREEN"), ',') : nullptr;
    static double parts[2]{-1, -1};
    for (int eye = 0; eye < 2; ++eye) {
      Told t;
      if (!told_of || !told_of(eye, &t) || t.calls == seen_calls[eye]) continue;
      if (const auto off = [&](double x) { const auto there = f.now.beside(x); return std::abs(t.place[0] - there.eye[0]) + std::abs(t.place[1] - there.eye[1]); }; wider && eye && off(atof(wider + 1)) < off(apart))
        apart = atof(std::exchange(wider, nullptr) + 1);
      double part = part_at(screen_at, f.zoom);
      const double told = (eye ? 1 : -1) * t.to_clip[8] / (2 * t.to_clip[11]);
      if (second && std::abs(told - part_at(atof(second + 1))) < std::abs(told - part)) part = part_at(atof(second + 1));
      // DLSS is recorded before this frame's constants are read, so the picture can be shifted by the lens of the frame before.
      if (const double late = part_at(screen_at, f.zoom_before); !second && std::abs(told - late) < std::abs(told - part)) part = late;
      const double part_before = t.reset || parts[eye] < 0 ? part : parts[eye];
      parts[eye] = seen_calls[eye] ? part : told;  // see below
      // In the first frame in 3D the base doesn't know the lens yet: nothing is moved for the screen's distance, neither the picture nor what goes with it.
      if (const bool first = !std::exchange(seen_calls[eye], t.calls); first && part > 0) continue;
      // Presented by another thread, the game may have sent the next frame already. Then the history begins anew, and nothing generated is shown.
      if (carrier && t.reset) {
        begun_anew += !eye;
        continue;
      }
      const auto now = f.now.beside(eye ? apart : 0), before = f.before.beside(eye ? apart : 0);
      const auto seen_by = [&](const Camera& c, const double (&at)[3], double (&out)[4], double part, double zoom) {
        const M all = lens(fx * zoom, fy * zoom, 0, 0) * c.to_view();
        for (int i = 0; i < 4; ++i) out[i] = all.m[i][0] * at[0] + all.m[i][1] * at[1] + all.m[i][2] * at[2] + all.m[i][3];
        out[0] += (eye ? 2 : -2) * part * out[3];
      };
      const auto through = [](const float* m, const double (&at)[4], double (&out)[4]) {
        for (int c = 0; c < 4; ++c) out[c] = at[0] * m[c] + at[1] * m[4 + c] + at[2] * m[8 + c] + at[3] * m[12 + c];
      };
      static constexpr double places[3][3] = {{9, 12, 2.5}, {12, 5, 4}, {10.5, 17, 3.2}};
      for (const auto& at : places) {
        double a[4], b[4], c[4], d[4];
        seen_by(now, at, a, part, f.zoom), seen_by(before, at, b, part_before, t.reset ? f.zoom : f.zoom_before), through(t.to_before, a, c), through(t.from_before, b, d);
        for (int i = 0; i < 2; ++i) camera_off = std::max({camera_off, std::abs(c[i] / c[3] - b[i] / b[3]), std::abs(d[i] / d[3] - a[i] / a[3])});
        double view[4];
        through(t.from_clip, a, view), through(t.to_clip, view, c);
        for (int i = 0; i < 2; ++i) camera_off = std::max(camera_off, std::abs(c[i] / c[3] - a[i] / a[3]));
        const double from[3] = {at[0] - now.eye[0], at[1] - now.eye[1], at[2] - now.eye[2]};  // view space: right, up, and away from the camera or towards it
        const auto along = [&](const float (&v)[3]) { return from[0] * v[0] + from[1] * v[1] + from[2] * v[2]; };
        camera_off = std::max({camera_off, std::abs(view[0] / view[3] - along(t.right)), std::abs(view[1] / view[3] - along(t.up)), std::abs(std::abs(view[2] / view[3]) - along(t.ahead))});
      }
      for (int i = 0; i < 3; ++i) camera_off = std::max(camera_off, std::abs(t.place[i] - now.eye[i]));
      if (static int said = 0; camera_off > 0.0005 && said < 4)
        ++said, printf("frame %u, eye %d: the camera is off by %.5f, at %.4f %.4f %.4f instead of %.4f %.4f %.4f\n", frame, eye, camera_off, t.place[0], t.place[1], t.place[2], now.eye[0], now.eye[1], now.eye[2]);
      camera_off = std::max({camera_off, std::abs(t.near_plane - .1), std::abs(t.shape - fy / fx), std::abs(std::tan(t.tall / 2) * fy * f.zoom - 1)});
      worst_camera = std::max(worst_camera, std::exchange(camera_off, 0));
      ++cameras;
    }
  };
  const UINT pauses = getenv("EYES_PAUSE") ? UINT(atoi(getenv("EYES_PAUSE"))) : ~0u;  // from that frame on there are 30 without DLSS, as in a menu

  Lists first, last, out, worker[workers], async;
  async.make(D3D12_COMMAND_LIST_TYPE_COMPUTE);
  ComPtr<ID3D12Fence> turns;
  CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&turns)));
  first.make(), last.make(), out.make();
  for (auto& w : worker) w.make();
  Lists map_lists[2];
  for (auto& m : map_lists)
    if (has_map) m.make();
  Fence done[in_flight];
  for (auto& f : done) CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f.fence)));
  // `done` is the first queue's alone. The other queue's list of a frame can still be waiting then, with its allocator, its tables
  // and what it writes: nothing of a frame may be reset or released before this too (Xid 109 at the end of a run, 28 December 2026).
  UINT waited = 0;
  const auto settled = [&](UINT frame) {
    done[frame % in_flight].wait();
    Fence theirs{turns, UINT64(frame) * 2 + 2};
    waited += turns->GetCompletedValue() < theirs.value;
    theirs.wait();
  };
  // EYES_LATE=MS holds the other queue back that long after each frame, so that a missing wait shows in every run.
  const int late = getenv("EYES_LATE") ? atoi(getenv("EYES_LATE")) : 0;
  ComPtr<ID3D12Fence> gate;
  CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)));
  std::thread opener;

  using Right = ID3D12Resource*(WINAPI*)(ID3D12Resource*);
  auto* module = own_dll();
  auto right_of = module ? reinterpret_cast<Right>(GetProcAddress(module, "EyesRight")) : nullptr;
  auto on = module ? reinterpret_cast<BOOL(WINAPI*)()>(GetProcAddress(module, "EyesOn")) : nullptr;
  ID3D12Resource* right{};  // while 3D is on
  bool had[in_flight]{};
  FILE* saved = fopen(file, "wb");
  unsigned long long hash = 1469598103934665603ull;
  UINT same = 0, compared = 0, worst = 0, flares = 0, most = 0;
  const auto look = [&](UINT frame) {  // when the GPU has finished it
    const auto* p = pixels[frame % in_flight];
    for (UINT i = 0; i < pitch * H; i += 4) hash = (hash ^ *reinterpret_cast<const UINT*>(p + i)) * 1099511628211ull;
    const auto* q = p + pitch * H;
    const bool both = had[frame % in_flight];
    if (both) {
      UINT n = 0;
      for (UINT i = 0; i < pitch * H; i += 4) n += *reinterpret_cast<const UINT*>(p + i) != *reinterpret_cast<const UINT*>(q + i);
      ++compared, same += !n, worst = std::max(worst, n);
    }
    if (frame % 20 == 19) fwrite(both ? q : p, 1, pitch * H, saved);
    if (has_map) on_map.look(frame, p, both ? q : nullptr, pitch);
  };
  constexpr auto target = D3D12_RESOURCE_STATE_RENDER_TARGET, from = D3D12_RESOURCE_STATE_COPY_SOURCE, to = D3D12_RESOURCE_STATE_COPY_DEST;
  constexpr auto argument = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;  // the same bit as for predication

  // EYES_RESIZE=N: other swapchain buffers in frame N. EYES_NEW=N: two buffers filled from what the GPU writes, first used in
  // frames N and N + 30: the base makes copies of them and starts the right eye again.
  const auto number = [](const char* name) { return getenv(name) ? UINT(atoi(getenv(name))) : 0u; };
  const UINT smaller = number("EYES_SMALLER");
  const UINT resizes = number("EYES_RESIZE"), news = number("EYES_NEW"), drops = number("EYES_DROP");
  // EYES_AHEAD=N: before the present of frame N the game already records a list with a new DLSS, and submits it after that present. With EYES_NEW=N the right
  // eye goes in between, so the list runs for the left one alone. From the next frame on the game uses that DLSS.
  const UINT ahead = number("EYES_AHEAD");
  // EYES_EARLY=1: before each present the game has recorded the next frame's DLSS once already. That list is dropped, and the frame's own is recorded after the present.
  const bool early = getenv("EYES_EARLY");
  Lists sooner;
  if (early) sooner.make();
  ComPtr<ID3D12CommandAllocator> ahead_memory;
  ComPtr<L> ahead_list;
  auto alive = module ? reinterpret_cast<UINT(WINAPI*)()>(GetProcAddress(module, "EyesScratches")) : nullptr;
  UINT resized = 0, kept_pictures = 0;
  std::vector<ComPtr<ID3D12Resource>> fresh;
  ComPtr<ID3D12Fence> barrier;
  CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&barrier)));
  UINT64 barriers = 0;
  std::thread lifter, busy;
  const bool flips = getenv("EYES_FLIP"), holds = getenv("EYES_HOLD");
  // EYES_BEHIND=N: from frame N on, for ten frames (EYES_BEHIND_FOR), the GPU begins with a frame only when the next one is submitted too. EYES_BEHIND_ON=2: only
  // the other queue does, and it alone reads a block of its own. EYES_SETTLED=1: the GPU is done with each frame before the next one.
  // EYES_NEIGHBOUR=1: with EYES_FREEZE, a row that no shader reads changes in the block `own`, as in a neighbour that a view reaches into.
  // EYES_BEFORE=1: a submission comes before all others of the frame and reads a block of its own, where the row holds the last frame's camera. 2: and the last frame's main block.
  // EYES_MIXED=N: a row holds this frame's camera, and in every Nth frame the last one's.
  frozen = getenv("EYES_FREEZE");
  const UINT behind = number("EYES_BEHIND"), behind_for = number("EYES_BEHIND_FOR") ? number("EYES_BEHIND_FOR") : 10;
  const bool apart_queue = number("EYES_BEHIND_ON") == 2, settles = getenv("EYES_SETTLED"), neighbour = getenv("EYES_NEIGHBOUR");
  const UINT mixed = number("EYES_MIXED"), comes_before = number("EYES_BEFORE");
  Lists soonest;
  if (comes_before) soonest.make();
  UINT64 owed = 0;
  std::atomic<bool> stop{};
  // EYES_GENERATE=1: the game asks Streamline for frames at 4x (anvil12_streamline_standin.cpp). What the generator gets is printed.
  if (getenv("EYES_GENERATE")) {
    HMODULE streamline = LoadLibraryW(L"sl.interposer.dll");
    void* set{};
    if (!streamline || reinterpret_cast<int (*)(unsigned, const char*, void**)>(GetProcAddress(streamline, "slGetFeatureFunction"))(1000, "slDLSSGSetOptions", &set) || !set)
      printf("FAILED: no Streamline\n"), give_up();
    for (UINT64 version : {1, 3, 5, 9}) {
      const unsigned char id[16]{0xcb, 0xf1, 0xc5, 0xfa, 0xfd, 0x2d, 0x36, 0x4f, 0xa1, 0xe6, 0x3a, 0x9e, 0x86, 0x52, 0x56, 0xc5};
      alignas(8) unsigned char mine[120], before[120];
      for (int i = 0; i < 120; ++i) mine[i] = BYTE(i);
      memset(mine, 0, 8), memcpy(mine + 8, id, 16), memcpy(mine + 24, &version, 8);
      const UINT on = 1, more = 3;
      memcpy(mine + 32, &on, 4), memcpy(mine + 36, &more, 4), memcpy(before, mine, 120);
      if (reinterpret_cast<int (*)(const void*, const void*)>(set)(nullptr, mine) != 103 || memcmp(mine, before, 120)) printf("FAILED: the call to the generator isn't the game's any more\n"), give_up();
      const auto* got = static_cast<const unsigned char*>(reinterpret_cast<const void* (*)()>(GetProcAddress(streamline, "standin_options"))());
      UINT mode, count;
      memcpy(&mode, got + 32, 4), memcpy(&count, got + 36, 4);
      const size_t size = version == 1 ? 104 : version == 3 ? 112 : 120;
      printf("generator version %u: mode %u, count %u, the rest %s\n", UINT(version), mode, count, memcmp(got + 36, mine + 36, size - 36) || memcmp(got, mine, 24) ? "differs" : "is the same");
    }
  }
  // EYES_STREAMLINE=1: Streamline is there, but the game doesn't ask it for the switch.
  if (getenv("EYES_STREAMLINE") && !LoadLibraryW(L"sl.interposer.dll")) printf("FAILED: no Streamline\n"), give_up();
  // EYES_FSR=N: from frame N to N + 60 a frame generator of AMD's has work on a queue of its own.
  const UINT generates = number("EYES_FSR");
  ComPtr<ID3D12CommandQueue> generator;
  if (generates) {
    HMODULE fsr = LoadLibraryA(getenv("EYES_GENERATOR") ? getenv("EYES_GENERATOR") : "amd_fidelityfx_framegeneration_dx12.dll");
    if (!fsr) printf("FAILED: no frame generator\n"), give_up();
    generator.Attach(reinterpret_cast<ID3D12CommandQueue* (*)(ID3D12Device*)>(GetProcAddress(fsr, "standin_queue"))(dev.Get()));
  }
  const UINT own_at = getenv("EYES_OVERLAP") ? 4864 : 5376;  // a view that begins inside the one before it
  if (flips)
    busy = std::thread([&] {
      ComPtr<ID3D12CommandAllocator> memory;
      ComPtr<ID3D12GraphicsCommandList> empty;
      CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&memory)));
      CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, memory.Get(), nullptr, IID_PPV_ARGS(&empty)));
      CHECK(empty->Close());
      Fence ran;
      CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&ran.fence)));
      while (!stop) {
        ID3D12CommandList* one[]{empty.Get()};
        queue->ExecuteCommandLists(1, one);
        CHECK(queue->Signal(ran.fence.Get(), ++ran.value));
        ran.wait();
      }
    });
  // EYES_PACE=N: a frame takes N milliseconds at least, for what the mod does by the clock.
  const UINT pace = number("EYES_PACE");
  Fence tied;
  std::thread sender;
  UINT longest = 0;
  if (getenv("EYES_TIED")) CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&tied.fence)));
  struct {
    ComPtr<ID3D12Resource> drawn[3];
    ComPtr<ID3D12CommandAllocator> memory[3];
    ComPtr<ID3D12GraphicsCommandList> list;
    Fence ready, ran[3];
    std::thread thread;
  } carry;
  if (carrier) {
    for (int i = 0; i < 3; ++i) {
      carry.drawn[i] = committed(D3D12_HEAP_TYPE_DEFAULT, texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET), D3D12_RESOURCE_STATE_PRESENT);
      CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&carry.memory[i])));
      CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&carry.ran[i].fence)));
    }
    CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, carry.memory[0].Get(), nullptr, IID_PPV_ARGS(&carry.list)));
    CHECK(carry.list->Close());
    CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&carry.ready.fence)));
  }
  for (UINT frame = 0; frame < frames; ++frame) {
    if (pace) {  // from the last frame's begin, so that a slow one isn't made up for: the gaps are measured
      static long long next, hz;
      LARGE_INTEGER t;
      if (!hz) QueryPerformanceFrequency(&t), hz = t.QuadPart;
      while (QueryPerformanceCounter(&t), t.QuadPart < next) Sleep(1);
      next = t.QuadPart + hz * pace / 1000;
    }
    const UINT slot = frame % in_flight;
    if (frame >= in_flight) settled(frame - in_flight);
    if (frame >= in_flight) look(frame - in_flight);
    script(frame);
    menu(frame);
    work(frame);
    if (flips && frame % 16 == 7) flip(frame);
    // The swapchain gets other buffers, at another size and 20 frames later at the first one again. As a game does it: when its own
    // work is done. What the base copies from the pictures comes after that (see `held`), and is the base's to wait for.
    if (resizes && (frame == resizes || frame == resizes + 20)) {
      for (UINT i = 1; i < in_flight; ++i) settled(frame - i);
      CHECK(chain->ResizeBuffers(3, frame == resizes ? W - 64 : W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 0));
      ++resized;
    }
    // EYES_ANEW=N: another swapchain, and with EYES_CARRY another queue of the generator's, as Resynced does it when its generator is switched (captured).
    // EYES_ANEWS=K: K times, twelve frames apart.
    if (const UINT anew = number("EYES_ANEW"); anew && frame >= anew && (frame - anew) % 12 == 0 && (frame - anew) / 12 < std::max(number("EYES_ANEWS"), 1u)) {
      if (carry.thread.joinable()) carry.thread.join();
      for (UINT i = 1; i < in_flight; ++i) settled(frame - i);
      if (carrier)
        for (auto& r : carry.ran) r.wait();
      const auto left_over = chain.Reset();
      printf("another swapchain, %lu references to the old one are left. ", left_over);
      if (getenv("EYES_REUSED")) {  // nothing of these is recorded or runs now
        std::vector<Lists*> all{&first, &last, &out};
        for (auto& w : worker) all.push_back(&w);
        UINT again[2]{}, made[2]{};
        for (int tries = 0; tries < 40 && !(again[0] && again[1]); ++tries) {
          std::vector<void*> were[2];
          std::vector<Lists> more(8);
          for (auto& l : more) l.make();
          const auto release = [&](Lists& l) {
            were[0].push_back(l.list.Get()), l.list.Reset();
            for (auto& a : l.allocators) were[1].push_back(a.Get()), a.Reset();
          };
          for (auto* l : all) release(*l);
          for (auto& l : more) release(l);
          again[0] = again[1] = made[0] = made[1] = 0;
          const auto there = [&](int kind, void* p) { ++made[kind], again[kind] += std::find(were[kind].begin(), were[kind].end(), p) != were[kind].end(); };
          for (auto* l : all) {
            l->make(), there(0, l->list.Get());
            for (auto& a : l->allocators) there(1, a.Get());
          }
        }
        char text[80];
        snprintf(text, sizeof(text), ", %u of %u lists and %u of %u allocators", again[0], made[0], again[1], made[1]);
        make_chain_where_others_were(text);
      } else make_chain();
    }
    if (news && frame >= news && (frame - news) % 30 == 0 && fresh.size() < 2)  // buffers that nobody knew of
      fresh.push_back(committed(def, buffer(256), D3D12_RESOURCE_STATE_COPY_DEST));
    right = on && on() ? right_of(colour.Get()) : nullptr;
    had[slot] = right != nullptr;
    const bool flare = frame >= in_flight && counted[slot * 2];  // what the CPU learns two frames late
    flares += flare;
    if (frame >= in_flight) most = std::max(most, UINT(counted[slot * 2 + 1]));

    // EYES_DROP=N: a list that resolves a query runs, is begun again with another allocator, never sent, and released, and that
    // allocator starts anew, all while the GPU hasn't done the first run. What the base added for it must stay until the first
    // allocator starts anew. (vkd3d-proton keeps such a buffer by itself, so this asks the base what it holds.)
    if (drops && frame == drops && alive && right) {
      ComPtr<ID3D12CommandAllocator> one, two;
      ComPtr<ID3D12GraphicsCommandList> l;
      for (auto** a : {one.GetAddressOf(), two.GetAddressOf()}) CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(a)));
      const UINT before = alive();
      const auto resolve = [&] {
        l->ResolveQueryData(visibility.Get(), D3D12_QUERY_TYPE_OCCLUSION, (slot ^ 1) * 2, 2, counts.Get(), 2048);
        CHECK(l->Close());
      };
      CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, one.Get(), nullptr, IID_PPV_ARGS(&l)));
      resolve();
      CHECK(queue->Wait(barrier.Get(), ++barriers));
      ID3D12CommandList* lists[]{l.Get()};
      queue->ExecuteCommandLists(1, lists);
      CHECK(l->Reset(two.Get(), nullptr));
      resolve();
      l.Reset();
      CHECK(two->Reset());
      const UINT during = alive();
      CHECK(barrier->Signal(barriers));
      Fence ran;
      CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&ran.fence)));
      CHECK(queue->Signal(ran.fence.Get(), ran.value = 1));
      ran.wait();
      CHECK(one->Reset());
      printf("dropped list: %d of its buffers held while it ran, %d after. ", int(during - before), int(alive() - before));
    }

    // Constants. Blocks change place from frame to frame, and what lay there before stays in the rows nobody writes.
    const UINT at = frozen ? 0 : (frame % 16) * 8192;
    const auto block = scene(camera_at(frame), stand);
    memcpy(mapped + at, block.v.data(), scene_size);
    const auto here = camera_at(frame).now, there = here.beside(stand);
    float own[32 * 4]{};
    // Read far behind the rows that move.
    own[121] = (boxes == 1 || boxes == 5) && wrong(frame);  // what the rays meet lies around the eye
    own[120] = frozen ? .5f : float(frame % 5) / 4, reinterpret_cast<float*>(mapped + at)[1200] = frozen ? .5f : float(frame % 3) / 2;
    const UINT loops = frozen ? 40 : 40 + frame % 7;
    own[124] = 1;  // brightness, for `compose`
    memcpy(own, &loops, 4);
    for (int i = 0; i < 3; ++i) own[12 + i] = own[16 + i] = float(here.eye[i]), own[20 + i] = float(there.eye[i]);
    // Rows 8 to 11, which no shader reads: found as a clip-to-world matrix whose far point is the eye, times so much that a step of the
    // camera changes it by more than a coordinate can.
    for (int i = 0; i < 3; ++i) own[40 + i] = float(here.eye[i] * 3e5);
    own[43] = 3e5f;
    if (more) {
      const auto f = camera_at(frame);
      // Made for this eye's place, as an engine does; the fourth row isn't in use, and holds what can't be moved.
      const double map[3][3] = {{1.9, .4, -.3}, {-.2, 1.1, .6}, {.5, -.7, 1.3}};
      for (int r = 0; r < 3; ++r) {
        double w = r ? .3 : .5;
        for (int i = 0; i < 3; ++i) own[88 + r * 4 + i] = float(map[r][i]), w += map[r][i] * (there.eye[i] - objects[3].at[i]);
        own[91 + r * 4] = float(w);
      }
      const UINT nothing[4] = {0xffc00000, 0x7f800000, 7, 0};
      memcpy(own + 100, nothing, 16);
      const M to_clip = lens(fx * f.zoom, fy * f.zoom, f.jx, f.jy) * there.to_view(), object{{{1.1, 0, 0, 12.6}, {0, 1, 0, 14}, {0, 0, .6, 4.1}, {0, 0, 0, 1}}}, all = to_clip * object;
      const auto before = f.before.beside(stand);
      for (int i = 0; i < 16; ++i) own[48 + i] = float(all.m[i / 4][i % 4]), own[64 + i] = float(to_clip.m[i / 4][i % 4]);
      for (int i = 0; i < 3; ++i) own[80 + i] = float(there.eye[i]), own[84 + i] = float(before.eye[i]);
      const UINT whole[4] = {3, 1, 4, 1};  // no matrix: such a row must stay
      memcpy(own + 112, whole, sizeof(whole));
      // Rows 6 to 9: where the frame before saw a place, as Resynced's motion blur asks it. The third row is in no use there and here: it holds a whole number
      // for a coordinate, or what is no number.
      const M was = lens(fx * f.zoom_before, fy * f.zoom_before, 0, 0) * before.to_view();
      for (int i = 0; i < 16; ++i) own[24 + i] = float(was.m[i / 4][i % 4]);
      const UINT odd[2] = {7, 0x7fc00000};
      memcpy(own + (frame % 2 ? 35 : 33), odd + (frame % 2 ? 0 : 1), 4);
    }
    const UINT simulates_at = 851968 + (frame % 16) * 8192;
    if (drops_of || streams || exposes) {
      const auto theirs = scene(camera_at(frame), 0);
      memcpy(mapped + simulates_at, theirs.v.data(), scene_size);
      for (int r = 0; drops_of && r < 3; ++r) memcpy(own + 48 + r * 4, theirs.v.data() + 16 + r * 4, 12), own[60 + r] = float(here.eye[r]);
    }
    if (neighbour) own[127] = float(frame + 1);
    if (mixed && frame % mixed == 0)
      for (int i = 0; i < 3; ++i) own[20 + i] = float(camera_at(frame).before.beside(stand).eye[i]);
    memcpy(mapped + at + own_at, own, sizeof(own));
    if (apart_queue) memcpy(mapped + at + own_at + 2048, own, sizeof(own));
    if (comes_before) {
      const auto last = camera_at(frame).before.beside(stand);
      float theirs[32 * 4]{};
      for (int i = 0; i < 3; ++i) theirs[20 + i] = float(last.eye[i]);
      memcpy(mapped + at + own_at + 2048, theirs, sizeof(theirs));
      if (comes_before == 2) memcpy(mapped + simulates_at, scene(camera_at(frame ? frame - 1 : 0), stand).v.data(), scene_size);
    }
    for (UINT k = 0; solids && k < 2; ++k) {
      const auto f = camera_at(frame);
      const M view = there.to_view(), camera = lens(fx * f.zoom, fy * f.zoom, f.jx, f.jy) * view, last = lens(fx * f.zoom_before, fy * f.zoom_before, f.jx, f.jy) * view, object{{{.9, 0, 0, 11.4}, {0, 1, 0, 13}, {0, 0, .7, 3.6}, {0, 0, 0, 1}}}, all = k ? camera : camera * object, all_last = k ? last : last * object;
      float its[32 * 4]{};
      for (int i = 0; i < 16; ++i) its[36 + i] = float(all.m[i / 4][i % 4]), its[52 + i] = float(all_last.m[i / 4][i % 4]);
      memcpy(mapped + at + own_at + 512 * (k + 1), its, sizeof(its));
    }
    if (figures && frame == figure_from) {
      figure = committed(def, buffer(64), D3D12_RESOURCE_STATE_COPY_DEST);
      srv(figure_table, 1, figure.Get(), 16, 0, 4);
    }
    if (exposes == 5 && frame == 120) {
      for (UINT i = 1; i < in_flight; ++i) settled(frame - i);
      make_exposure();
    }
    const UINT reaches_at = 131072 + (frame % 16) * reaches_size;
    const UINT base = slot * tables_each;
    for (UINT t = 0; t < kinds; ++t) {
      dev->CopyDescriptorsSimple(table - 2, place(visible.Get(), (base + t) * table + 2), place(staging.Get(), t * table + 2), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      const D3D12_CONSTANT_BUFFER_VIEW_DESC a{upload->GetGPUVirtualAddress() + ((t >= depth_table && t < scrap_table) || t == stream_table || t == expose_table || t == before_table ? simulates_at : at), scene_size}, b{upload->GetGPUVirtualAddress() + (t == cluster_table ? reaches_at : at + own_at + ((apart_queue && t == once_table) || t == before_table ? 2048 : 0) + (t == solid_table ? 512 : t == plain_solid_table ? 1024 : 0)), t == cluster_table ? reaches_size : 512};
      dev->CreateConstantBufferView(&a, place(visible.Get(), (base + t) * table));
      dev->CreateConstantBufferView(&b, place(visible.Get(), (base + t) * table + 1));
    }
    const auto dispatch = [&](L* l, ID3D12PipelineState* p, UINT t, UINT x, UINT y) {
      l->SetPipelineState(p), l->SetComputeRootDescriptorTable(0, shown(base + t)), l->Dispatch(x, y, 1);
    };
    const auto cull_now = [&](ID3D12GraphicsCommandList6* l, UINT n) {
      l->SetComputeRoot32BitConstant(1, n, 0);
      dispatch(l, cull.Get(), cull_table, 1, 1);
    };

    const UINT lamps_at = 720896 + (frame % 16) * 8192, shadows_at = lamps_at + 512;
    for (int pair = 0; pair < pairs; ++pair) {
      const auto record = [&](UINT i, UINT size) { return std::vector<float>(size / 4, float(i) + .25f); };
      for (UINT i = 0; i < lamp_counts[pair]; ++i) {
        auto p = record(i, lamp_size), s = record(i, shadow_size);
        const auto& near_it = objects[8 + i].at;
        const double at[3] = {pair ? near_it[0] + .1 : 8.5 + i * .8, pair ? near_it[1] + .1 : 14.5, pair ? near_it[2] - .1 : 2.2 + i * .3};
        for (int k = 0; k < 3; ++k) p[k] = float(at[k] - there.eye[k]);
        const auto relative = [&](float* row, int n) {  // what it makes of a place in the world is the same for every eye
          double w = .1 * n;
          for (int k = 0; k < 3; ++k) row[k] = float(((n * 7 + k * 5 + int(i)) % 11 - 5) * .21), w += row[k] * (there.eye[k] - at[k]);
          return w;
        };
        int n = 0;
        for (int group = 0; group < 7; ++group)
          for (int row = 0; row < 4; ++row, ++n) {
            float* r = &s[(group < 6 ? 12 + group * 20 : 132) + row * 4];
            r[3] = float(relative(r, n));
          }
        for (int plane = 0; plane < 6; ++plane, ++n) {
          float* r = &s[156 + plane * 5];
          r[3] = .5f + .25f * plane;
          r[4] = float((relative(r, n) - .1 * n) * r[3] + .1 * n);
        }
        if (lights == 3 && i == 3) s[141] = NAN;
        memcpy(mapped + lamps_at + pair * pair_size + i * lamp_size, p.data(), lamp_size), memcpy(mapped + shadows_at + pair * pair_size + i * shadow_size, s.data(), shadow_size);
        if (pair) p[3] = .35f, memcpy(mapped + reaches_at + i * 16, p.data(), 16);
      }
      // Behind the lights in use: nothing, what is no number, and lights that are gone.
      const UINT rest[3][4] = {{}, {0x7fc00000, 0x7f800000, 7, 0}, {0x40000000, 0x40400000, 0x40800000, 0x3f800000}};
      for (UINT i = lamp_counts[pair]; pair && i < reaches_size / 16; ++i) memcpy(mapped + reaches_at + i * 16, rest[i % 3], 16);
    }

    // 1: compute.
    auto* l = first.open(slot);
    // EYES_RAYS=N EYES_RAYS_END=M: after the first frame rays are traced only from frame N until M (0: to the end). What they meet is built when it has
    // changed, in every 16th frame, as Resynced doesn't build in each.
    static const UINT rays_from = number("EYES_RAYS"), rays_end = number("EYES_RAYS_END"), rays_every = number("EYES_RAYS_EVERY");
    const UINT turn = rays_every ? frame % rays_every : frame;  // EYES_RAYS_EVERY=K: again in every K frames
    const bool traces = !frame || (turn >= rays_from && (!rays_end || turn < rays_end)), builds = !frame || (traces && (frame % 16 == 0 || boxes || rebuilds == 3));
    if (!frame) {
      l->BuildRaytracingAccelerationStructure(&bottom, 0, nullptr);
      done_writing(l);
      const UINT zero[4]{};
      const auto cpu = place(staging.Get(), remember_table * table + 13);
      (void)zero, (void)cpu;
      change(l, reserved.Get(), uav, to);
      l->CopyBufferRegion(reserved.Get(), 0, upload.Get(), zeros, 4096);
      l->CopyBufferRegion(fed.Get(), 0, upload.Get(), zeros, 256);
      change(l, fed.Get(), to, read);
      change(l, reserved.Get(), to, uav);
    }
    if (!frame) {
      dispatch(l, once.Get(), once_table, 1, 1), dispatch(l, paint.Get(), old_table, 8, 5);
      done_writing(l);
      change(l, old_image.Get(), uav, read);
    }
    for (int i = 0; i < pairs; ++i) {
      l->CopyBufferRegion(lamp_shadows[i].Get(), 0, upload.Get(), shadows_at + i * pair_size, lamp_counts[i] * shadow_size);
      l->CopyBufferRegion(lamp_places[i].Get(), 0, upload.Get(), lamps_at + i * pair_size, lamp_counts[i] * lamp_size);
      change(l, lamp_shadows[i].Get(), to, read), change(l, lamp_places[i].Get(), to, read);
    }
    if (plants) {
      const auto lay = [&](ID3D12PipelineState* p, UINT value) { l->SetComputeRoot32BitConstant(1, value, 0), dispatch(l, p, plant_table, 1, 1), done_writing(l); };
      if (!frame) lay(plant_start.Get(), 0);
      if (frame % relaid == known) {
        for (UINT c = 0; plant_name != ~0u && c < clusters; ++c) lay(plant_gone.Get(), plant_now[c]);
        memcpy(plant_now, plant_read, sizeof(plant_now)), plant_name = frame / relaid;
      }
      if (frame % relaid == 0) {
        lay(plant_lay.Get(), frame / relaid);
        change(l, plant_result.Get(), uav, from), l->CopyBufferRegion(plant_back.Get(), 0, plant_result.Get(), 0, sizeof(plant_now)), change(l, plant_result.Get(), from, uav);
      }
      change(l, plant_store.Get(), uav, read);
    }
    if (streams) {
      const auto pass = [&](ID3D12PipelineState* p, UINT value) { l->SetComputeRoot32BitConstant(1, value, 0), dispatch(l, p, stream_table, 1, 1), done_writing(l); };
      if (!frame) pass(stream_start.Get(), 0);
      for (UINT p = 0; frame > relaid && frame % relaid == known && p < stream_pieces; ++p)
        if (stream_read[p]) pass(stream_load.Get(), p);
      if (frame && frame % relaid == 0) {
        pass(stream_decide.Get(), frame / relaid);
        change(l, stream_list.Get(), uav, from), l->CopyBufferRegion(stream_back.Get(), 0, stream_list.Get(), 0, stream_pieces * 4), change(l, stream_list.Get(), from, uav);
      }
      pass(stream_show.Get(), 0);
      change(l, stream_store.Get(), uav, read);
    }
    if (exposes) {
      dispatch(l, expose_last.Get(), expose_table, 1, 1);
      done_writing(l), change(l, exposures.Get(), uav, read);
      const float light = float((.32 + .2 * std::sin(frame * .13)) * (frame < 90 ? 1 : .25));
      l->SetComputeRoot32BitConstants(1, 1, &light, 0), dispatch(l, expose_measure.Get(), expose_table, 1, 1);
      done_writing(l);
    }
    if (figures) {
      l->SetComputeRoot32BitConstant(1, frame, 0), dispatch(l, skin.Get(), skin_table, 1, 1);
      if (frame == figure_from) {
        change(l, skinned.Get(), uav, from), l->CopyBufferRegion(figure.Get(), 0, skinned.Get(), 0, 64), change(l, skinned.Get(), from, uav);
        change(l, figure.Get(), to, read);
      }
    }
    if (pairs == 2) l->SetComputeRoot32BitConstant(1, lamp_counts[1], 0), dispatch(l, cluster.Get(), cluster_table, 4, 64), change(l, reached.Get(), uav, read);
    if (drops_of) {
      for (UINT s = 0; !frame && s < 2; ++s) {
        change(l, particles[s].Get(), read, to);
        l->CopyBufferRegion(particles[s].Get(), before_them[s] * 16, upload.Get(), zeros, drop_count * 16);
        change(l, particles[s].Get(), to, read);
      }
      dispatch(l, depths.Get(), depth_table, 8, 5);
      change(l, depth_picture.Get(), uav, read);
    }
    cull_now(l, 48);
    done_writing(l);
    if (builds) {
      const UINT things_at = 602112 + (boxes || rebuilds == 3 ? frame : frame / 16) % 16 * 512;
      const auto eye = there.eye;
      for (UINT k = 0; k < things; ++k) {
        const auto& o = objects[k + 8];
        D3D12_RAYTRACING_INSTANCE_DESC thing{{{o.size, 0, 0, o.at[0] + (frozen ? 0 : .1f * float(frame / 16 % 3))}, {0, 1, 0, o.at[1]}, {0, 0, o.size, o.at[2]}}, std::min(k, 4u), 0xff, 0, 0, low->GetGPUVirtualAddress()};
        const auto first = camera_at(0).now;
        const bool rides = boxes >= 5 && k % 2;
        for (int i = 0; i < 3 && (boxes == 1 || boxes >= 5) && wrong(frame); ++i) thing.Transform[i][3] = float(o.at[i] + (rides ? eye[i] - first.eye[i] : 0) - (boxes == 6 ? 0 : eye[i]));
        memcpy(mapped + things_at + (boxes >= 5 ? (k + frame) % things : k) * sizeof(thing), &thing, sizeof(thing));
      }
      l->CopyBufferRegion(instances.Get(), 0, upload.Get(), things_at, things_size);
      if (boxes == 4 && wrong(frame)) {
        change(l, instances.Get(), to, D3D12_RESOURCE_STATE_COPY_SOURCE);
        l->CopyBufferRegion(boxes_beside.Get(), 0, instances.Get(), 0, things_size);
        change(l, instances.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, to), change(l, boxes_beside.Get(), to, D3D12_RESOURCE_STATE_COPY_SOURCE);
        l->CopyBufferRegion(instances.Get(), 0, boxes_beside.Get(), 0, things_size);
        change(l, boxes_beside.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, to);
      } else if ((boxes == 2 || boxes == 3) && wrong(frame)) {
        const UINT64 low_at = low->GetGPUVirtualAddress();
        const UINT c[4] = {boxes, 0, UINT(low_at), UINT(low_at >> 32)};
        change(l, instances.Get(), to, uav);
        l->SetComputeRoot32BitConstants(1, 4, c, 0), dispatch(l, place_boxes.Get(), boxes_table, 1, 1), done_writing(l);
        change(l, instances.Get(), uav, to);
      }
      change(l, instances.Get(), to, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      l->BuildRaytracingAccelerationStructure(&top, 0, nullptr);
      done_writing(l, world.Get());
      change(l, instances.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, to);
    }
    change(l, seen.Get(), uav, read), change(l, args.Get(), uav, argument), change(l, predicate.Get(), uav, argument);
    change(l, reserved.Get(), uav, read);
    const float black[4] = {.05f, .06f, .07f, 1};
    l->ClearRenderTargetView(rtv, black, 0, nullptr);
    l->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0, 0, 0, nullptr);
    CHECK(l->Close());

    // 2: eight threads draw single objects.
    const auto graphics_state = [&](L* g) {
      g->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
      g->SetGraphicsRootDescriptorTable(0, shown(base + draw_table));
      g->SetGraphicsRootShaderResourceView(2, seen->GetGPUVirtualAddress());
    };
    std::vector<std::thread> threads;
    for (UINT w = 0; w < workers; ++w)
      threads.emplace_back([&, w] {
        auto* g = worker[w].open(slot);
        graphics_state(g);
        if (drops_of && w < 2) {
          const auto simulate = [&](ID3D12PipelineState* p, UINT t, UINT x, UINT number, UINT value) {
            const UINT c[2] = {number, value};
            g->SetComputeRoot32BitConstants(1, 2, c, 0);
            dispatch(g, p, t + w, x, 1);
          };
          alias(g, scrap[w].Get(), counters[w].Get());
          change(g, particles[w].Get(), read, uav);
          simulate(drop_clear.Get(), simulate_table, 1, 0, 0), done_writing(g);
          simulate(drop_update.Get(), simulate_table, drop_count / 64, 0, 0), done_writing(g, particles[w].Get());
          const bool between = drops_of >= 3;
          if (between) simulate(drop_light.Get(), simulate_table, drop_count / 64, 0, 0), done_writing(g);
          simulate(drop_birth.Get(), simulate_table, 1, frame + w * 7, 0);
          if (w) change(g, particles[w].Get(), uav, read), change(g, particles[w].Get(), read, uav);  // no other work before the barrier
          else done_writing(g);
          if (!between) simulate(drop_light.Get(), simulate_table, drop_count / 64, 0, 0);
          alias(g, counters[w].Get(), scrap[w].Get());
          simulate(drop_clear.Get(), scrap_table, 1, 0, 9);
          change(g, particles[w].Get(), uav, read), change(g, lights_of[w].Get(), uav, read);
        }
        g->SetPipelineState(one.Get());
        for (UINT i = 48 + w; i < 60; i += workers) g->SetGraphicsRoot32BitConstant(1, i, 0), g->DrawInstanced(4, 1, 0, 0);
        CHECK(g->Close());
      });
    for (auto& t : threads) t.join();

    // 3: everything else.
    l = last.open(slot);
    graphics_state(l);
    l->SetPipelineState(many.Get());
    l->ExecuteIndirect(signature.Get(), 1, args.Get(), 0, nullptr, 0);
    l->SetPipelineState(one.Get());
    l->SetGraphicsRoot32BitConstant(1, 60, 0);
    l->DrawInstanced(4, 1, 0, 0);
    l->BeginQuery(visibility.Get(), D3D12_QUERY_TYPE_OCCLUSION, slot * 2);
    l->SetGraphicsRoot32BitConstant(1, 61, 0);
    l->DrawInstanced(4, 1, 0, 0);
    l->EndQuery(visibility.Get(), D3D12_QUERY_TYPE_OCCLUSION, slot * 2);
    l->BeginQuery(visibility.Get(), D3D12_QUERY_TYPE_OCCLUSION, slot * 2 + 1);
    l->SetGraphicsRoot32BitConstant(1, 62, 0);
    if (flare) l->DrawInstanced(4, 1, 0, 0);
    l->EndQuery(visibility.Get(), D3D12_QUERY_TYPE_OCCLUSION, slot * 2 + 1);
    l->ResolveQueryData(visibility.Get(), D3D12_QUERY_TYPE_OCCLUSION, slot * 2, 2, counts.Get(), slot * 16);
    l->SetPredication(predicate.Get(), 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    l->SetGraphicsRoot32BitConstant(1, 63, 0);
    l->DrawInstanced(4, 1, 0, 0);
    l->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    if (mesh) l->SetPipelineState(mesh.Get());
    l->SetGraphicsRoot32BitConstant(1, 12, 0);
    if (mesh) l->DispatchMesh(3, 1, 1);
    else l->DrawInstanced(4, 3, 0, 0);
    // The two pictures that share memory, each shown before the next one is made.
    alias(l, image[1].Get(), image[0].Get());
    l->DiscardResource(image[0].Get(), nullptr);
    dispatch(l, traces ? shade.Get() : quiet.Get(), shade_table, 8, 5);
    change(l, fed.Get(), read, to);
    l->CopyBufferRegion(fed.Get(), 0, kept.Get(), 512, 256);
    change(l, fed.Get(), to, read);
    for (auto& f : fresh) l->CopyBufferRegion(f.Get(), 0, kept.Get(), 512, 256), change(l, f.Get(), to, read), change(l, f.Get(), read, to);
    const auto put = [&](ID3D12Resource* r, UINT t, float x) {
      change(l, r, uav, read);
      const D3D12_VIEWPORT v{x, H - 90.f, 160, 90, 0, 1};
      l->RSSetViewports(1, &v);
      l->SetPipelineState(show.Get());
      l->SetGraphicsRootDescriptorTable(0, shown(base + t));
      l->DrawInstanced(4, 1, 0, 0);
      change(l, r, read, uav);
    };
    put(image[0].Get(), show_table, 0);
    alias(l, image[0].Get(), image[1].Get());
    l->DiscardResource(image[1].Get(), nullptr);
    dispatch(l, pairs == 2 ? hits.Get() : pattern.Get(), pairs == 2 ? hits_table : pattern_table, 8, 5);
    // EYES_REBUILD=3: in each frame, behind the rays, nothing at all is built in its place: what the next frame needs is built there before its rays.
    // EYES_REBUILD=1: the same is built once more behind the rays, in the same list, and the barrier comes after that. 2: in the submission's next list.
    const auto build_again = [&] {
      change(l, instances.Get(), to, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      auto what = top;
      if (rebuilds == 3) what.Inputs.NumDescs = 0;
      l->BuildRaytracingAccelerationStructure(&what, 0, nullptr);
      done_writing(l, world.Get());
      change(l, instances.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, to);
    };
    const int again = traces && wrong(frame) && frame >= 20 && (frame % 5 == 0 || rebuilds == 3) ? rebuilds : 0;
    if (again == 1 || again == 3) build_again();
    put(image[1].Get(), show_table2, 200);
    if (has_interface) {
      l->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
      elements.draw(l, frame);
      ID3D12DescriptorHeap* h[] = {visible.Get()};
      l->SetDescriptorHeaps(1, h), l->SetGraphicsRootSignature(root.Get()), l->SetComputeRootSignature(root.Get()), l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
      l->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    }
    if (solids) {
      const D3D12_VIEWPORT whole{0, 0, W, H, 0, 1};
      l->OMSetRenderTargets(5, solid_views, FALSE, nullptr);
      l->RSSetViewports(1, &whole);
      l->SetPipelineState(solid_thing.Get());
      const UINT calls = !world_from ? 2 : frame % again_every >= world_from ? 10 : load_draws;
      for (UINT k = 0; k < calls; ++k)
        if (const UINT i = k % 2; true) l->SetGraphicsRootDescriptorTable(0, shown(base + solid_table + i)), l->SetGraphicsRoot32BitConstant(1, i, 0), l->DrawInstanced(4, 1, 0, 0);
      l->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    }
    if (more) {
      dispatch(l, precompute.Get(), precompute_table, 1, 1);
      change(l, places.Get(), uav, read);
      const D3D12_VIEWPORT whole{0, 0, W, H, 0, 1};
      l->RSSetViewports(1, &whole);
      l->SetPipelineState(lamp.Get());
      l->SetGraphicsRootDescriptorTable(0, shown(base + lamp_table));
      for (UINT i = 0; i < 3; ++i) l->SetGraphicsRoot32BitConstant(1, i, 0), l->DrawInstanced(4, 1, 0, 0);
      change(l, places.Get(), read, uav);
      // Drawn into three times, as Resynced does it: something else, the motion, and after its last use something else again.
      auto* motion = five_targets[1].Get();
      const float white[4] = {1, 1, 1, 1};
      const D3D12_VIEWPORT part{0, 0, 64, 36, 0, 1};
      l->OMSetRenderTargets(5, five_views, FALSE, nullptr);
      l->ClearRenderTargetView(five_views[1], white, 0, nullptr);
      change(l, motion, target, read), change(l, motion, read, target);
      l->RSSetViewports(1, &part);
      l->SetPipelineState(five.Get());
      l->DrawInstanced(4, 1, 0, 0);
      change(l, motion, target, read), change(l, motion, read, target);
      l->ClearRenderTargetView(five_views[1], white, 0, nullptr);
      l->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    }
    if (lights) {
      const D3D12_VIEWPORT whole{0, 0, W, H, 0, 1};
      l->RSSetViewports(1, &whole);
      l->SetPipelineState(light.Get());
      for (int i = 0; i < pairs; ++i) {
        l->SetGraphicsRootDescriptorTable(0, shown(base + (i ? light_table2 : light_table)));
        l->DrawInstanced(4, lamp_counts[i], 0, 0);
        change(l, lamp_shadows[i].Get(), read, to), change(l, lamp_places[i].Get(), read, to);
      }
      if (reached) change(l, reached.Get(), read, uav);
    }
    if (plants) {
      const D3D12_VIEWPORT whole{0, 0, W, H, 0, 1};
      l->RSSetViewports(1, &whole);
      l->SetPipelineState(planted.Get());
      l->SetGraphicsRootDescriptorTable(0, shown(base + planted_table));
      for (UINT c = 0; plant_name != ~0u && c < clusters; ++c) {
        const UINT constants[2] = {plant_now[c], plant_name * clusters + c};
        l->SetGraphicsRoot32BitConstants(1, 2, constants, 0), l->DrawInstanced(4, 1 + c % 4, 0, 0);
      }
      change(l, plant_store.Get(), read, uav);
    }
    if (streams) {
      const D3D12_VIEWPORT whole{0, 0, W, H, 0, 1};
      l->RSSetViewports(1, &whole);
      l->SetPipelineState(planted.Get());
      l->SetGraphicsRootDescriptorTable(0, shown(base + streamed_table));
      for (UINT p = 0; p < stream_pieces; ++p) {
        const UINT constants[2] = {p, p};
        l->SetGraphicsRoot32BitConstants(1, 2, constants, 0), l->DrawInstanced(4, 4, 0, 0);
      }
      change(l, stream_store.Get(), read, uav);
    }
    for (int nth = 0; nth < (exposes == 2 ? 2 : exposes ? 1 : 0); ++nth) {
      change(l, exposures.Get(), read, uav);
      if (exposes != 3 || frame % 3 != 1) {
        l->SetComputeRoot32BitConstant(1, frame == 90, 1), dispatch(l, expose.Get(), expose_table, 1, 1);
        // Right behind it, as Resynced does it: a copy of the values for the CPU, and the rest is read.
        change(l, exposure.Get(), uav, from), l->CopyBufferRegion(exposure_back.Get(), 0, exposure.Get(), 0, 32), change(l, exposure.Get(), from, uav);
      }
      change(l, exposure_texel.Get(), uav, read), change(l, exposures.Get(), uav, read);
      const D3D12_VIEWPORT v{568, H - 90.f + float(nth * 24), 64, 20, 0, 1};
      l->RSSetViewports(1, &v);
      l->SetPipelineState(exposed.Get());
      l->SetGraphicsRootDescriptorTable(0, shown(base + exposed_table));
      l->DrawInstanced(4, 1, 0, 0);
      change(l, exposure_texel.Get(), read, uav);
    }
    if (exposes) change(l, exposures.Get(), read, uav);
    if (figure) {
      const D3D12_VIEWPORT whole{0, 0, W, H, 0, 1};
      const UINT constants[2] = {0, 3};
      l->RSSetViewports(1, &whole);
      l->SetPipelineState(planted.Get());
      l->SetGraphicsRootDescriptorTable(0, shown(base + figure_table)), l->SetGraphicsRoot32BitConstants(1, 2, constants, 0);
      l->DrawInstanced(4, 4, 0, 0);
      if (figures == 2) {
        change(l, figure.Get(), read, to), change(l, skinned.Get(), uav, from);
        l->CopyBufferRegion(figure.Get(), 0, skinned.Get(), 0, 64);
        change(l, figure.Get(), to, read), change(l, skinned.Get(), from, uav);
      }
    }
    if (drops_of) {
      const D3D12_VIEWPORT whole{0, 0, W, H, 0, 1};
      l->RSSetViewports(1, &whole);
      l->SetPipelineState(drop.Get());
      for (UINT s = 0; s < 2; ++s) {
        l->SetGraphicsRootDescriptorTable(0, shown(base + drop_table + s)), l->SetGraphicsRoot32BitConstant(1, s * 11, 0);
        l->DrawInstanced(4, drop_count, 0, 0);
        change(l, lights_of[s].Get(), read, uav);
      }
      change(l, depth_picture.Get(), read, uav);
    }
    if (plant) {
      change(l, image[1].Get(), uav, from);
      l->CopyResource(shared_picture.Get(), image[1].Get());
      change(l, image[1].Get(), from, uav);
    }
    {
      const D3D12_VIEWPORT v{400, H - 90.f, 160, 90, 0, 1};
      l->RSSetViewports(1, &v);
      l->SetPipelineState(show.Get());
      l->SetGraphicsRootDescriptorTable(0, shown(base + show_table3));
      l->DrawInstanced(4, 1, 0, 0);
    }
    if (owners && (frame == 10 || frame == 20)) {
      auto* r = frame == 10 ? newer_one.Get() : older.Get();
      const float tint[4] = {frame == 10 ? 1.f : .2f, .8f, .4f, 1};
      alias(l, nullptr, nullptr);
      l->DiscardResource(r, nullptr);
      l->ClearRenderTargetView(pair_views[frame == 10], tint, 0, nullptr);
      if (frame == 20) change(l, r, target, from);
    }
    if (owners && frame > 20) {
      const D3D12_TEXTURE_COPY_LOCATION t{colour.Get()}, f{older.Get()};
      change(l, colour.Get(), target, to);
      l->CopyTextureRegion(&t, 300, 40, 0, &f, nullptr);
      change(l, colour.Get(), to, target);
    }
    const bool anew = (levels && upscales && (frame == 100 || frame == 130 || frame == 160)) || frame == other_kind;
    if (anew) {
      for (UINT back_to = std::min(frame, UINT(in_flight)); back_to; --back_to) settled(frame - back_to);
      if (dlss) reinterpret_cast<NVSDK_NGX_Result (*)(NVSDK_NGX_Handle*)>(GetProcAddress(GetModuleHandleW(L"_nvngx.dll"), "NVSDK_NGX_D3D12_ReleaseFeature"))(std::exchange(dlss, nullptr));
      out_w = frame == 130 ? W * 7 / 10 & ~7u : W, out_h = frame == 130 ? H * 7 / 10 & ~7u : H;
      upscaled = committed(def, texture(out_w, out_h, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET), uav);
    }
    if (generated && !frame) {
      D3D12_TEXTURE_COPY_LOCATION t{motion.Get()}, f{motion_data.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      f.PlacedFootprint = {0, {DXGI_FORMAT_R32G32_FLOAT, W, H, 1, motion_pitch}};
      l->CopyTextureRegion(&t, 0, 0, 0, &f, nullptr);
      change(l, motion.Get(), to, uav);
    }
    if (upscales && frame >= upscales_from && !(frame >= pauses && frame < pauses + 30)) {
      auto& p = dlss_params;
      if (!dlss) {
        p.set(NVSDK_NGX_Parameter_OutWidth, out_w), p.set(NVSDK_NGX_Parameter_OutHeight, out_h), p.set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, generated ? int(1 | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) : 1);
        if (NVSDK_NGX_FAILED(create_dlss(l, frame >= other_kind ? NVSDK_NGX_Feature_RayReconstruction : NVSDK_NGX_Feature_SuperSampling, p.get(), &dlss))) printf("FAILED: no DLSS\n"), give_up();
        p.set(NVSDK_NGX_Parameter_OutWidth, 0u);  // what a feature was made from needn't be there later
      }
      auto* moves = generated ? motion.Get() : image[1].Get();
      change(l, colour.Get(), target, read), change(l, moves, uav, read);
      if (generated) {
        // EYES_NEAR=1.08,0.2: something that many metres away, over that part of the picture's width, and nothing else. It is in the depth alone: this scene's own is made up.
        if (static const char* s = getenv("EYES_NEAR"); s) {
          double metres = 1, wide = 1;
          sscanf(s, "%lf,%lf", &metres, &wide);
          const D3D12_RECT r{100, 0, 100 + LONG(W * wide), LONG(H)};
          l->ClearDepthStencilView(place(dsvs.Get(), 0), D3D12_CLEAR_FLAG_DEPTH, 0, 0, 0, nullptr);
          l->ClearDepthStencilView(place(dsvs.Get(), 0), D3D12_CLEAR_FLAG_DEPTH, float(.1 / metres - 1.55e-6), 0, 1, &r);
        }
        if (has_map) {
          const double far_off = Mapped::metres(frame);
          l->ClearDepthStencilView(place(dsvs.Get(), 0), D3D12_CLEAR_FLAG_DEPTH, far_off > 0 ? float(.1 / far_off - 1.55e-6) : 0.f, 0, 0, nullptr);
        }
        change(l, depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, read);
        const auto f = camera_at(frame);
        p.set(NVSDK_NGX_Parameter_Depth, depth.Get()), p.set(NVSDK_NGX_Parameter_MV_Scale_X, float(W)), p.set(NVSDK_NGX_Parameter_MV_Scale_Y, float(H));
        p.set(NVSDK_NGX_Parameter_Jitter_Offset_X, float(f.jx * W / 2)), p.set(NVSDK_NGX_Parameter_Jitter_Offset_Y, float(f.jy * H / 2));
        const UINT less = smaller && frame >= smaller ? 64 : 0;  // EYES_SMALLER=N: from frame N on DLSS gets a smaller picture
        p.set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, W - less), p.set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, H - less / 2);
      }
      p.set(NVSDK_NGX_Parameter_Color, colour.Get()), p.set(NVSDK_NGX_Parameter_MotionVectors, moves), p.set(NVSDK_NGX_Parameter_Output, upscaled.Get());
      if (getenv("EYES_NAME_GONE")) {  // the game left a texture's name there that is gone: whoever touches it ends here
        static void* const nothing = VirtualAlloc(nullptr, 65536, MEM_RESERVE, PAGE_NOACCESS);
        p.set(NVSDK_NGX_Parameter_TransparencyMask, static_cast<ID3D12Resource*>(nothing));
      }
      const int fresh_start = frame == upscales_from || anew || (cut().told && frame == cut().frame);
      p.set(NVSDK_NGX_Parameter_Reset, fresh_start);
      if (NVSDK_NGX_FAILED(evaluate_dlss(l, dlss, p.get(), nullptr))) printf("FAILED: DLSS\n"), give_up();
      ID3D12Resource* held{};
      int reset = -1;
      if (!p.get(NVSDK_NGX_Parameter_Output, &held) || held != upscaled.Get() || !p.get(NVSDK_NGX_Parameter_Color, &held) || held != colour.Get() || !p.get(NVSDK_NGX_Parameter_Reset, &reset) ||
          reset != fresh_start)
        printf("FAILED: DLSS's parameters aren't the game's any more\n"), give_up();
      change(l, moves, read, uav);
      if (generated) change(l, depth.Get(), read, D3D12_RESOURCE_STATE_DEPTH_WRITE);
      change(l, colour.Get(), read, to), change(l, upscaled.Get(), uav, from);
      {
        const D3D12_TEXTURE_COPY_LOCATION t{colour.Get()}, f{upscaled.Get()};
        l->CopyTextureRegion(&t, 0, 0, 0, &f, nullptr);
      }
      change(l, colour.Get(), to, target), change(l, upscaled.Get(), from, uav);
      ID3D12DescriptorHeap* h[] = {visible.Get()};
      l->SetDescriptorHeaps(1, h), l->SetComputeRootSignature(root.Get());
    }
    const bool map_apart = has_map && (on_map.mode == 2 || on_map.ahead(frame));
    if (has_map && !map_apart) {
      l->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
      on_map.draw(l, frame);
      ID3D12DescriptorHeap* h[] = {visible.Get()};
      l->SetDescriptorHeaps(1, h), l->SetGraphicsRootSignature(root.Get()), l->SetComputeRootSignature(root.Get()), l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
      l->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    }
    // On a list of its own: after the frame's last one, so the picture lies ready to be copied.
    const auto map_alone = [&](Lists& on, UINT its, UINT first_call, UINT end) {
      auto* a = on.open(its % in_flight);
      change(a, colour.Get(), from, target), a->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
      on_map.draw(a, its, first_call, end);
      change(a, colour.Get(), target, from);
      CHECK(a->Close());
    };
    if (map_apart && on_map.mode == 2) map_alone(map_lists[0], frame, 0, 2), map_alone(map_lists[1], frame, 2, ~0u);
    // What the next frame needs, then other things over all that was used.
    change(l, reserved.Get(), read, uav);
    dispatch(l, remember.Get(), remember_table, 1, 1);
    done_writing(l);
    change(l, seen.Get(), read, uav), change(l, args.Get(), argument, to), change(l, predicate.Get(), argument, to);
    l->CopyBufferRegion(args.Get(), 0, upload.Get(), zeros, 16);
    l->CopyBufferRegion(predicate.Get(), 0, upload.Get(), zeros + 64 + (frame & 1) * 8, 8);
    // Through the state that they are read in, so that an eye that wrongly reads the other's is sure to see this.
    for (auto* r : {args.Get(), predicate.Get()}) change(l, r, to, argument), change(l, r, argument, uav);
    change(l, colour.Get(), target, from);
    ComPtr<ID3D12Resource> screen;
    if (carrier) carry.ran[frame % 3].wait(), screen = carry.drawn[frame % 3];
    else CHECK(chain->GetBuffer(chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&screen)));
    change(l, screen.Get(), D3D12_RESOURCE_STATE_PRESENT, to);
    const auto size = screen->GetDesc();
    const D3D12_TEXTURE_COPY_LOCATION whole{screen.Get()}, picture{colour.Get()};
    const D3D12_BOX box{0, 0, 0, UINT(size.Width), size.Height, 1};
    const bool composes = hud && !(hud == 3 && frame >= 80 && frame < 110);
    const D3D12_TEXTURE_COPY_LOCATION before_hud{hud_scene.Get()};
    if (composes) l->CopyResource(hud_scene.Get(), colour.Get());
    else l->CopyTextureRegion(&whole, 0, 0, 0, &picture, &box);
    if (generated) {  // three numbers with a period of 16 frames, so that what lies between two of them is known; black below
      const UINT64 place_of = UINT64(frame % 16) * number_pitch * number_h;
      const UINT text = (frame % 16) << 4 | (frame + 8) % 16 << 12 | (frame + 4) % 16 << 20;
      for (UINT y = 0; y < number_h; ++y)
        for (UINT x = 0; x < number_w; ++x) reinterpret_cast<UINT*>(number_at + place_of + y * number_pitch)[x] = 0xff000000 | (y < 32 ? text : 0);
      D3D12_TEXTURE_COPY_LOCATION f{numbers.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      f.PlacedFootprint = {place_of, {DXGI_FORMAT_R8G8B8A8_UNORM, number_w, number_h, 1, number_pitch}};
      l->CopyTextureRegion(composes ? &before_hud : &whole, 0, 0, 0, &f, nullptr);
    }
    if (composes) {
      const auto rect = [&](UINT view, std::array<float, 4> colour, LONG x, LONG y, LONG w, LONG h) {
        const D3D12_RECT r{x, y, x + w, y + h};
        l->ClearRenderTargetView(hud_views[view], colour.data(), 1, &r);
      };
      constexpr float nothing[4]{};
      l->ClearRenderTargetView(hud_views[0], nothing, 0, nullptr);
      if (hud != 2) {
        rect(0, {1, 0, 0, 1}, 300 + frame % 8 * 8, 52, 20, 10);
        rect(0, {.25f, .1f, .05f, .5f}, 200, 210, 80, 20), rect(0, {.2f, .2f, .1f, 0}, 320, 210, 80, 20), rect(0, {1, .5f, 0, 1}, 440, 210, 40, 20);
      }
      change(l, hud_layer.Get(), target, read), change(l, hud_scene.Get(), to, read);
      const UINT numbers_of[4]{1, frame % 16 * 16};
      l->SetComputeRoot32BitConstants(1, 4, numbers_of, 0), l->SetGraphicsRootDescriptorTable(0, shown(base + hud_table));
      dispatch(l, compose.Get(), hud_table, W / 8, H / 8), done_writing(l);
      if (hud == 5 && frame >= 80 && frame < 110) l->Dispatch(W / 8, H / 8, 1), done_writing(l);
      l->SetPipelineState(stamp.Get()), l->Dispatch(1, 1, 1);  // nothing is bound again: not here, and not for the draw
      change(l, hud_final.Get(), uav, target);
      const D3D12_VIEWPORT v{616, 60, 16, 16, 0, 1};
      l->OMSetRenderTargets(1, &hud_views[1], FALSE, nullptr), l->RSSetViewports(1, &v), l->SetPipelineState(show.Get()), l->DrawInstanced(4, 1, 0, 0);
      change(l, hud_final.Get(), target, from), change(l, hud_layer.Get(), read, target), change(l, hud_scene.Get(), read, to);
      const D3D12_TEXTURE_COPY_LOCATION f{hud_final.Get()};
      l->CopyTextureRegion(&whole, 0, 0, 0, &f, &box);
      change(l, hud_final.Get(), from, uav);
      if (hud != 2) {
        change(l, screen.Get(), to, target);
        dev->CreateRenderTargetView(screen.Get(), nullptr, hud_views[2]);
        for (LONG i = 0; i < 4; ++i) rect(2, {1, 0, 0, 1}, 420 + 40 * i + frame % 4 * 8, 52, 20, 10);
        change(l, screen.Get(), target, to);
      }
    }
    change(l, screen.Get(), to, D3D12_RESOURCE_STATE_PRESENT);
    CHECK(l->Close());

    // 4: both eyes' pictures to the CPU.
    l = out.open(slot);
    if (again == 2) build_again();
    for (UINT eye = 0; eye < (right ? 2u : 1u); ++eye) {
      D3D12_TEXTURE_COPY_LOCATION t{back[slot].Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, f{eye ? right : colour.Get()};
      t.PlacedFootprint = {UINT64(eye) * pitch * H, {DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, pitch}};
      l->CopyTextureRegion(&t, 0, 0, 0, &f, nullptr);
    }
    change(l, colour.Get(), from, target);
    CHECK(l->Close());

    if (drops_of == 2 && frame >= 100) {
      uavs(simulate_table2, 5, particles[1].Get(), 16, drop_count);
      dev->CopyDescriptorsSimple(1, place(visible.Get(), (base + simulate_table2) * table + 13), place(staging.Get(), simulate_table2 * table + 13), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      uavs(simulate_table2, 5, particles[1].Get(), 16, drop_count, before_them[1]);
    }
    if (hud == 4 && frame >= 80) {
      srv(hud_table, 3, kept.Get(), 16, 0, 32);
      dev->CopyDescriptorsSimple(1, place(visible.Get(), (base + hud_table) * table + 5), place(staging.Get(), hud_table * table + 5), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      srv(hud_table, 3, nullptr, 16, 0, 1);
    }
    if (has_map) on_map.fill(frame);
    ID3D12CommandList* all[workers + 3] = {first.list.Get()};
    for (UINT w = 0; w < workers; ++w) all[w + 1] = worker[w].list.Get();
    if (drops_of == 4) std::swap(all[1], all[2]);
    all[workers + 1] = last.list.Get(), all[workers + 2] = out.list.Get();
    auto* c = async.open(slot);
    if (!comes_before) dispatch(c, later.Get(), once_table, 1, 1);  // else this shader only runs before the main block
    CHECK(c->Close());
    // As in Resynced: a few on their own, many together, then the other queue's, and it goes on when that is done.
    // EYES_HOLD=1: the GPU begins with the frame when all of it is submitted, so every submission is still unread when the next one comes.
    const bool lags = behind && frame >= behind && frame < behind + behind_for;
    if (holds || lags) CHECK((lags && apart_queue ? other_queue : queue)->Wait(barrier.Get(), ++barriers));
    CHECK(queue->Wait(turns.Get(), frame * 2));
    if (comes_before) {
      auto* b = soonest.open(slot);
      dispatch(b, later.Get(), before_table, 1, 1);
      CHECK(b->Close());
      ID3D12CommandList* one[] = {b};
      queue->ExecuteCommandLists(1, one);
    }
    queue->ExecuteCommandLists(1, all);
    if (map_apart) {
      queue->ExecuteCommandLists(workers + 1, all + 1);
      for (int i = 0; i < (on_map.mode == 2 ? 2 : 1); ++i) {
        ID3D12CommandList* one[] = {map_lists[i].list.Get()};
        queue->ExecuteCommandLists(1, one);
      }
      queue->ExecuteCommandLists(1, all + workers + 2);
    } else queue->ExecuteCommandLists(workers + 2, all + 1);
    CHECK(queue->Signal(turns.Get(), frame * 2 + 1));
    CHECK(other_queue->Wait(turns.Get(), frame * 2 + 1));
    if (late) {
      CHECK(other_queue->Wait(gate.Get(), frame + 1));
      if (opener.joinable()) opener.join();
      opener = std::thread([&, frame] { Sleep(late), gate->Signal(frame + 1); });
    }
    ID3D12CommandList* theirs[] = {c};
    other_queue->ExecuteCommandLists(1, theirs);
    CHECK(other_queue->Signal(turns.Get(), frame * 2 + 2));
    if (holds) CHECK(barrier->Signal(barriers));
    if (owed) CHECK(barrier->Signal(owed));
    owed = lags ? barriers : 0;
    // Before a resize the present queue is held back right after the game's own work, so that the base's copies are surely not done.
    const bool held = resizes && (frame + 1 == resizes || frame + 1 == resizes + 20);
    if (held) {
      CHECK(queue->Signal(done[slot].fence.Get(), ++done[slot].value));
      CHECK(queue->Wait(barrier.Get(), ++barriers));
      if (lifter.joinable()) lifter.join();
      lifter = std::thread([&, n = barriers] { Sleep(400), barrier->Signal(n); });
    }
    if (generates && frame >= generates && frame < generates + 60) {
      // EYES_TIED=1: the game's queue waits for what a thread of the generator's sends only while the game presents (captured in Resynced with generation on).
      if (tied.fence) {
        if (sender.joinable()) sender.join();
        CHECK(queue->Wait(tied.fence.Get(), ++tied.value));
        sender = std::thread([&, n = tied.value] {
          Sleep(5);
          generator->ExecuteCommandLists(0, nullptr);
          CHECK(generator->Signal(tied.fence.Get(), n));
        });
      } else generator->ExecuteCommandLists(0, nullptr);
    }
    if (ahead && frame == ahead) {
      CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ahead_memory)));
      CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ahead_memory.Get(), nullptr, IID_PPV_ARGS(&ahead_list)));
      auto* a = ahead_list.Get();
      auto* moves = generated ? motion.Get() : image[1].Get();
      auto& p = dlss_params;
      p.set(NVSDK_NGX_Parameter_OutWidth, out_w);
      if (NVSDK_NGX_FAILED(create_dlss(a, NVSDK_NGX_Feature_SuperSampling, p.get(), &dlss))) printf("FAILED: no DLSS\n"), give_up();  // the old one stays: the GPU may be using it
      p.set(NVSDK_NGX_Parameter_OutWidth, 0u), p.set(NVSDK_NGX_Parameter_Reset, 1);
      change(a, colour.Get(), target, read), change(a, moves, uav, read);
      if (generated) change(a, depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, read);
      if (NVSDK_NGX_FAILED(evaluate_dlss(a, dlss, p.get(), nullptr))) printf("FAILED: DLSS\n"), give_up();
      if (generated) change(a, depth.Get(), read, D3D12_RESOURCE_STATE_DEPTH_WRITE);
      change(a, colour.Get(), read, target), change(a, moves, read, uav);
      CHECK(a->Close());
    }
    if (has_map && on_map.ahead(frame + 1)) settled(frame - 1), map_alone(map_lists[0], frame + 1, 0, ~0u);
    if (early && dlss && frame > upscales_from) {
      auto* a = sooner.open(slot);
      dlss_params.set(NVSDK_NGX_Parameter_Reset, cut().told && frame + 1 == cut().frame);
      if (NVSDK_NGX_FAILED(evaluate_dlss(a, dlss, dlss_params.get(), nullptr))) printf("FAILED: DLSS\n"), give_up();
      CHECK(a->Close());
    }
    const auto presents = GetTickCount64();
    if (carrier) {  // the picture goes into the window's buffer on the other queue
      CHECK(queue->Signal(carry.ready.fence.Get(), ++carry.ready.value));
      static const int how = atoi(getenv("EYES_CARRY"));
      const auto show_it = [&, i = frame % 3, n = carry.ready.value] {
        carry.ran[i].wait();
        CHECK(carry.memory[i]->Reset());
        CHECK(carry.list->Reset(carry.memory[i].Get(), nullptr));
        ComPtr<ID3D12Resource> window;
        CHECK(chain->GetBuffer(chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&window)));
        auto* c = carry.list.Get();
        auto* drawn = carry.drawn[i].Get();
        change(c, drawn, D3D12_RESOURCE_STATE_PRESENT, from), change(c, window.Get(), D3D12_RESOURCE_STATE_PRESENT, to);
        c->CopyResource(window.Get(), drawn);
        change(c, drawn, from, D3D12_RESOURCE_STATE_PRESENT), change(c, window.Get(), to, D3D12_RESOURCE_STATE_PRESENT);
        CHECK(c->Close());
        CHECK(carrier->Wait(carry.ready.fence.Get(), n));
        ID3D12CommandList* one[]{c};
        carrier->ExecuteCommandLists(1, one);
        CHECK(chain->Present(0, 0));
        CHECK(carrier->Signal(carry.ran[i].fence.Get(), ++carry.ran[i].value));
      };
      if (carry.thread.joinable()) {
        carry.thread.join();
        if (generated) check_cameras(frame - 1);
      }
      if (how > 1) carry.thread = std::thread(show_it);
      else show_it();
    } else CHECK(chain->Present(0, 0));
    longest = std::max(longest, UINT(GetTickCount64() - presents));
    if (ahead && frame == ahead) {
      ID3D12CommandList* one[]{ahead_list.Get()};
      queue->ExecuteCommandLists(1, one);
    }
    if (generated && !carry.thread.joinable()) check_cameras(frame);
    // What the base still copies from it must hold: vkd3d-proton's swapchain waits for the queue by itself, others may not. One
    // reference is ours.
    if (held) screen->AddRef(), kept_pictures += screen->Release() > 1;
    if (!held) CHECK(queue->Signal(done[slot].fence.Get(), ++done[slot].value));
    if (settles) done[slot].wait();
  }
  // EYES_QUIT=1: the swapchain goes while pictures are still to be shown, as a game does it. 2: the program ends at once.
  if (generated && number("EYES_QUIT") == 2) fflush(stdout), ExitProcess(0);
  if (carry.thread.joinable()) carry.thread.join();
  if (carrier && generated) printf("the history began %u times. ", begun_anew);
  if (sender.joinable()) sender.join();
  if (tied.fence) printf("the longest present took %u ms\n", longest);
  if (carrier)
    for (auto& r : carry.ran) r.wait();
  for (UINT i = 0; i < in_flight; ++i) settled(frames - in_flight + i), look(frames - in_flight + i);
  if (opener.joinable()) opener.join();
  if (lifter.joinable()) lifter.join();
  stop = true;
  if (busy.joinable()) busy.join();
  if (generated) {
    const auto start = GetTickCount64();
    const auto left_over = chain.Reset();
    if (left_over) printf("FAILED: %lu references to the swapchain are left\n", left_over), give_up();
    printf("eyes generated: the swapchain went in %u ms; %u cameras checked, off by at most %.5f\n", UINT(GetTickCount64() - start), cameras, worst_camera);
    shown::write("shown.txt");
  }
  CHECK(dev->GetDeviceRemovedReason());
  if (resizes) printf("resized %u times, %u pictures held for it. ", resized, kept_pictures);
  if (news) printf("%zu new buffers. ", fresh.size());
  fclose(saved);
  if (rebuilds) below::report();
  printf("left %016llx, %u frames, thing behind the wall seen in %u of them, at most %u pixels counted for the flare\n", hash, frames, flares, most);
  if (late) printf("the other queue was still busy %u times when the first was done\n", waited);
  if (compared) printf("eyes equal in %u of %u frames, at most %u pixels differ\n", same, compared, worst);
  else printf("no right eye\n");
  return 0;
}

// ---------------------------------------------------------------- as many calls as a frame of Resynced
// r5: 95 lists, 11,597 calls. Barriers 4,413, tables 2,761, pipelines 1,156, indirect 658, dispatches 631, draws 127; the rest here is
// constants, targets, viewports, heaps and root signatures. The work itself is nothing: clipped, or a count of 0.
int load(UINT threads, UINT frames) {
  constexpr UINT lists = 95, kinds_of_state = 8;
  ComPtr<ID3D12PipelineState> cs[kinds_of_state], gs[2] = {graphics("one", "plain", true), graphics("full", "show", false)};
  const char* names[] = {"cull", "shade", "pattern", "remember"};
  for (UINT i = 0; i < kinds_of_state; ++i) cs[i] = compute(names[i % 4]);
  const auto def = D3D12_HEAP_TYPE_DEFAULT;
  constexpr auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
  auto upload = committed(D3D12_HEAP_TYPE_UPLOAD, buffer(8 << 20), D3D12_RESOURCE_STATE_GENERIC_READ);
  auto* mapped = map<char>(upload.Get());
  auto colour = committed(def, texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET), D3D12_RESOURCE_STATE_RENDER_TARGET);
  auto depth = committed(def, texture(W, H, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL), D3D12_RESOURCE_STATE_DEPTH_WRITE);
  const auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart(), dsv = dsvs->GetCPUDescriptorHandleForHeapStart();
  dev->CreateRenderTargetView(colour.Get(), nullptr, rtv), dev->CreateDepthStencilView(depth.Get(), nullptr, dsv);
  std::vector<ComPtr<ID3D12Resource>> things;  // each list has its own, as a frame's passes do; and many more exist, as in a game
  for (UINT i = 0; i < lists * 8; ++i) things.push_back(committed(def, buffer(1024, true), uav));
  auto zero = committed(def, buffer(1024), D3D12_RESOURCE_STATE_COMMON);
  D3D12_INDIRECT_ARGUMENT_DESC ad{};
  ad.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
  const D3D12_COMMAND_SIGNATURE_DESC csd{sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &ad, 0};
  ComPtr<ID3D12CommandSignature> signature;
  CHECK(dev->CreateCommandSignature(&csd, nullptr, IID_PPV_ARGS(&signature)));
  // 1,614 blocks of constants, 2.3 MB, as in a captured frame (g-l1): the main camera's, and 1,409 others from 256 bytes to 55 KB. In as many tables.
  constexpr std::pair<UINT, UINT> kinds_of_block[] = {{5376, 205}, {256, 1006}, {512, 247}, {23296, 9}, {23808, 7}, {14592, 5}, {55296, 1}, {6400, 7}, {14848, 3}, {1024, 39}, {1536, 22}, {8448, 3}, {24576, 2},
                                                      {1280, 18}, {17408, 1}, {768, 39}};
  std::vector<std::pair<UINT64, UINT>> layout;  // place and size
  UINT64 end = 0;
  for (const auto& [size, n] : kinds_of_block)
    for (UINT i = 0; i < n; ++i) layout.push_back({end, size}), end += size;
  const UINT blocks = UINT(layout.size());
  const auto block_at = [&](UINT64 i) { return layout[i].first; };
  for (UINT i = 0; i < blocks; ++i) {
    const UINT size = layout[i].second;
    const UINT64 at = block_at(i);
    if (i < 205) memcpy(mapped + at, scene(camera_at(0), 0).v.data(), scene_size);
    const D3D12_CONSTANT_BUFFER_VIEW_DESC c{upload->GetGPUVirtualAddress() + at, size};
    dev->CreateConstantBufferView(&c, place(visible.Get(), i * table));
    // With each a small one: about 1,000 tables are read in a frame, and all blocks are to be among them.
    const UINT64 other = 205 + i * (blocks - 205ull) / blocks;
    const D3D12_CONSTANT_BUFFER_VIEW_DESC d{upload->GetGPUVirtualAddress() + block_at(other), layout[other].second};
    dev->CreateConstantBufferView(&d, place(visible.Get(), i * table + 1));
    for (UINT k = 0; k < 6; ++k) {
      D3D12_SHADER_RESOURCE_VIEW_DESC s{};
      s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, s.ViewDimension = D3D12_SRV_DIMENSION_BUFFER, s.Buffer = {0, 16, 16, D3D12_BUFFER_SRV_FLAG_NONE};
      dev->CreateShaderResourceView(nullptr, &s, place(visible.Get(), i * table + 2 + k));
      D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
      u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER, u.Buffer.NumElements = 16, u.Buffer.StructureByteStride = 16;
      dev->CreateUnorderedAccessView(nullptr, nullptr, &u, place(visible.Get(), i * table + 8 + k));
    }
  }
  std::vector<Lists> all(lists * 2);  // the second half: the test records both lists itself, to know what the driver needs for that
  for (auto& l : all) l.make();
  Fence done[in_flight];
  for (auto& f : done) CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f.fence)));
  LARGE_INTEGER hz;
  QueryPerformanceFrequency(&hz);
  const auto now = [] { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; };
  const auto ms = [&](long long t) { return double(t) * 1000 / double(hz.QuadPart); };
  std::atomic<UINT> calls{};
  const auto record = [&](Lists& on, UINT n, UINT slot) {
    auto* l = on.open(slot);
    UINT c = 9;
    const auto part = [&](UINT total) { return total * (n + 1) / lists - total * n / lists; };
    l->OMSetRenderTargets(1, &rtv, FALSE, &dsv), ++c;
    const D3D12_RECT nothing{};
    l->RSSetScissorRects(1, &nothing), ++c;
    const UINT rounds = 14;
    for (UINT r = 0; r < rounds; ++r) {
      const auto of = [&](UINT total) { const UINT p = part(total); return p * (r + 1) / rounds - p * r / rounds; };
      for (UINT i = 0, k = of(1156); i < k; ++i, ++c) l->SetPipelineState(cs[(i + r) % kinds_of_state].Get());
      for (UINT i = 0, k = of(2761); i < k; ++i, ++c) l->SetComputeRootDescriptorTable(UINT(std::array{0, 3, 4, 5}[(r * 2 + i) % 4]), shown((2761 * n / lists + r * 2 + i) % blocks));
      for (UINT i = 0, k = of(1400); i < k; ++i, ++c) l->SetComputeRoot32BitConstant(1, i, 0);
      for (UINT i = 0, k = of(4413); i < k; ++i, ++c) {
        auto* t = things[n * 8 + i / 2 % 8].Get();
        change(l, t, i & 1 ? read : uav, i & 1 ? uav : read);
        if (i + 1 == k && !(i & 1)) change(l, t, read, uav), ++c;
      }
      for (UINT i = 0, k = of(658); i < k; ++i, ++c) l->ExecuteIndirect(signature.Get(), 1, upload.Get(), 6 << 20, nullptr, 0);
      for (UINT i = 0, k = of(631); i < k; ++i, ++c) l->Dispatch(0, 0, 0);
      if (const UINT k = of(127)) {
        l->SetPipelineState(gs[0].Get()), l->SetGraphicsRootDescriptorTable(0, shown(n)), c += 2;
        l->SetGraphicsRootShaderResourceView(2, things[n * 8]->GetGPUVirtualAddress()), ++c;
        for (UINT i = 0; i < k; ++i, ++c) l->DrawInstanced(4, 1, 0, 0);
      }
    }
    CHECK(l->Close());
    calls += c;
  };
  // What the engine does besides: r11's frame copies 33,764 descriptors one by one, and makes a constant view for each block.
  const UINT copies = 33764, room = blocks * table;
  for (UINT i = 0; i < 16 * table; ++i) {
    D3D12_SHADER_RESOURCE_VIEW_DESC s{};
    s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, s.ViewDimension = D3D12_SRV_DIMENSION_BUFFER, s.Buffer = {0, 16, 16, D3D12_BUFFER_SRV_FLAG_NONE};
    dev->CreateShaderResourceView(nullptr, &s, place(staging.Get(), i));
  }
  const auto describe = [&](UINT n) {
    for (UINT i = 0; i < copies / lists; ++i)
      dev->CopyDescriptorsSimple(1, place(visible.Get(), room + n * 512 + i), place(staging.Get(), (n + i) % (16 * table)), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (UINT i = 0; i < blocks / lists; ++i) {
      const D3D12_CONSTANT_BUFFER_VIEW_DESC c{upload->GetGPUVirtualAddress() + (n * 17 + i) * 768ull, 768};
      dev->CreateConstantBufferView(&c, place(visible.Get(), room + n * 512 + 400 + i));
    }
  };
  // The threads live as long as the run: starting them would cost more than what is measured.
  struct Part {
    std::vector<double> busy, elapsed;
  } part[4];
  // Of all frames, the time that a tenth of them stay under: other programs on the machine only ever add.
  const auto quiet = [](std::vector<double>& v) {
    std::nth_element(v.begin(), v.begin() + v.size() / 10, v.end());
    return v[v.size() / 10];
  };
  std::vector<std::array<long long, 2>> times(threads);
  std::atomic<UINT> next{};
  UINT slot = 0;
  // 0: record. 1: descriptors. 2: record, with second lists switched off in the base. 3: the same, and the test records everything twice.
  // One after the other in every frame, so that whatever else the machine does weighs on all of them. -1: end.
  std::atomic<int> kind{};
  auto* module = own_dll();
  auto stereo = module ? reinterpret_cast<void(WINAPI*)(BOOL)>(GetProcAddress(module, "EyesStereo")) : nullptr;
  std::barrier go(threads), stop(threads);
  const auto work = [&](UINT t) {
    times[t][0] = now();
    for (UINT n; (n = next++) < lists;) 
      if (kind == 1) {
        describe(n);
      } else {
        record(all[n], n, slot);
        if (kind == 3) record(all[lists + n], n, slot);
      }
    times[t][1] = now();
  };
  std::vector<std::thread> others;
  for (UINT t = 1; t < threads; ++t)
    others.emplace_back([&, t] {
      for (;;) {
        go.arrive_and_wait();
        if (kind < 0) return;
        work(t);
        stop.arrive_and_wait();
      }
    });
  std::vector<double> submitting;
  const UINT warm = 20;
  for (UINT frame = 0; frame < frames + warm; ++frame) {
    slot = frame % in_flight;
    done[slot].wait();
    for (int k : {1, 2, 3, 0}) {
      kind = k, next = 0;
      if (stereo) stereo(k < 2);
      if (!k) calls = 0;
      go.arrive_and_wait();
      work(0);
      stop.arrive_and_wait();
      long long first = times[0][0], last = 0, busy = 0;
      for (const auto& t : times) first = std::min(first, t[0]), last = std::max(last, t[1]), busy += t[1] - t[0];
      if (frame >= warm) part[k].busy.push_back(ms(busy)), part[k].elapsed.push_back(ms(last - first));
    }
    // New constants for every frame, as an engine writes them after recording: about 1,060 of the 1,700 that a frame reads change. Not timed.
    const auto now_seen = scene(camera_at(frame), 0);
    for (UINT i = 0; i < blocks; ++i) {
      if (i < 205) memcpy(mapped + block_at(i), now_seen.v.data(), scene_size);
      else if (i % 5 < 3) memcpy(mapped + block_at(i), &frame, sizeof(frame));
    }
    std::vector<ID3D12CommandList*> raw;
    for (UINT i = 0; i < lists; ++i) raw.push_back(all[i].list.Get());
    const auto before = now();
    queue->ExecuteCommandLists(lists, raw.data());
    if (frame >= warm) submitting.push_back(ms(now() - before));
    CHECK(queue->Signal(done[slot].fence.Get(), ++done[slot].value));
    CHECK(chain->Present(0, 0));
  }
  kind = -1, go.arrive_and_wait();
  for (auto& t : others) t.join();
  for (auto& f : done) f.wait();
  CHECK(dev->GetDeviceRemovedReason());
  printf("load threads %u calls %.0f recording %.4f elapsed %.4f submitting %.4f copies %u copying %.4f elapsed %.4f single %.4f elapsed %.4f twice %.4f elapsed %.4f\n", threads, double(calls),
         quiet(part[0].busy), quiet(part[0].elapsed), quiet(submitting), copies / lists * lists + blocks / lists * lists, quiet(part[1].busy),
         quiet(part[1].elapsed), quiet(part[2].busy), quiet(part[2].elapsed), quiet(part[3].busy), quiet(part[3].elapsed));
  return 0;
}
}  // namespace

// EYES_QUIVER=1: Quiver's end of the SDK's pipe (core/quiver_mod.h). What the mod says about the stereo layout goes to quiver.txt.
void quiver() {
  static constexpr wchar_t name[] = L"\\\\.\\pipe\\eyes-test";
  static HANDLE pipe = CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_WAIT, 1, 65536, 65536, 0, nullptr);
  if (pipe == INVALID_HANDLE_VALUE) printf("FAILED: no pipe\n"), give_up();
  SetEnvironmentVariableW(L"QUIVER_MODS_PIPE", name);
  std::thread([] {
    ConnectNamedPipe(pipe, nullptr);
    FILE *out = fopen("quiver.txt", "wb"), *lines = fopen("readouts.txt", "wb");
    const auto read = [](void* to, DWORD n) {
      for (DWORD got = 0; n; n -= got, to = static_cast<char*>(to) + got)
        if (!ReadFile(pipe, to, n, &got, nullptr) || !got) return false;
      return true;
    };
    UINT size = 0;
    for (std::string body; read(&size, 4) && size < 1 << 20;) {
      body.resize(size);
      if (!read(body.data(), size)) break;
      if (body.find("\"t\":\"hello\"") != body.npos) {
        const std::string welcome = R"({"t":"welcome","proto":3,"caps":["options","metrics"],"values":{}})";
        const UINT n = UINT(welcome.size());
        DWORD done;
        WriteFile(pipe, &n, 4, &done, nullptr), WriteFile(pipe, welcome.data(), n, &done, nullptr);
      }
      if (body.find("\"t\":\"metrics\"") != body.npos) {  // every one is accepted
        std::string ids;
        static int given;
        for (size_t at = 0; (at = body.find("{\"id\":\"", at)) != body.npos;) {
          at += 6;
          ids += (ids.empty() ? "" : ",") + body.substr(at, body.find('"', at + 1) + 1 - at) + ":" + std::to_string(given++);
        }
        const std::string answer = R"({"t":"metrics_ok","ids":{)" + ids + "}}";
        fprintf(lines, "%s\n", answer.c_str()), fflush(lines);
        const UINT n = UINT(answer.size());
        DWORD done;
        WriteFile(pipe, &n, 4, &done, nullptr), WriteFile(pipe, answer.data(), n, &done, nullptr);
      }
      if (body.find("for each eye") != body.npos || body.find("keeps it off") != body.npos || body.find("flat: ") != body.npos) fprintf(lines, "%s\n", body.c_str()), fflush(lines);
      if (body.find("\"t\":\"stereo\"") != body.npos || body.find("\"t\":\"hello\"") != body.npos) fprintf(out, "%s\n", body.c_str()), fflush(out);
    }
  }).detach();
}
int main(int argc, char** argv) {
  if (getenv("EYES_QUIVER")) quiver();
  const std::string what = argc > 1 ? argv[1] : "";
  start(what == "load");
  int result = 1;
  if (what == "picture" && argc == 5) result = picture(UINT(atoi(argv[2])), atof(argv[3]), argv[4]);
  else if (what == "load" && argc == 4) result = load(UINT(atoi(argv[2])), UINT(atoi(argv[3])));
  else printf("FAILED: what to do?\n");
  fflush(stdout);
  return result;
}

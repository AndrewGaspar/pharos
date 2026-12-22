#include "ports/anvil11_hdr_hud.h"
#include "ports/anvil11_hdr_hud_views.h"

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <span>

#include "core/log.h"
#include "ports/anvil11_profile.h"
#include "ports/anvil11_sr.h"
#include "ports/anvil11_trace.h"
#include "ports/anvil11_ui_draw.h"

namespace anvil11::hdr::hud {
namespace {
using Microsoft::WRL::ComPtr;

constexpr auto kColor = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr UINT kGaslightCameraBytes = 656, kUnityCameraBytes = 608;
constexpr UINT kClearBoth = D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL;
constexpr GUID kDeferredWrites{0x211755cd, 0xde30, 0x4e4b, {0xbc, 0x5c, 0xc7, 0x82, 0xd9, 0x09, 0x1f, 0x7e}};

struct CandidateWrites {
  uint64_t epoch = 0;
  uintptr_t texture[8]{};
  unsigned count = 0;
  bool complete = false;
};

struct Frame {
  uint64_t id = 0;
  bool invalid = false, color_cleared = false, closed = false, ready = false, depth_conflict = false;
  unsigned depth_clear = 0, draws = 0;
  unsigned incomplete_lists = 0, color_lists = 0, depth_lists = 0, depth_rejections = 0;
  ComPtr<ID3D11Texture2D> observed_depth;
};

struct Declined {
  uint64_t vs = 0, ps = 0;
  unsigned reasons = 0;
  bool operator==(const Declined&) const = default;
};

struct State {
  uint64_t generation = 0, epoch = 0, last_composite = 0;
  UINT rw = 0, rh = 0, ow = 0, oh = 0;
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext1> context;
  ComPtr<ID3D11Texture2D> native_color, native_depth;
  ComPtr<ID3D11RenderTargetView> color;
  ComPtr<ID3D11DepthStencilView> depth;
  ComPtr<ID3D11ShaderResourceView> output;
  ComPtr<ID3D11ComputeShader> camera_program;
  ComPtr<ID3D11Buffer> camera, scales, camera_source;
  ComPtr<ID3D11UnorderedAccessView> camera_words;
  unsigned reported = 0;
  unsigned depth_descriptions = 0;
  unsigned color_descriptions = 0;
  unsigned composite_rejections = 0;
  bool coverage_lost = false;
  std::array<Declined, 16> declined{};
  unsigned declined_count = 0;
  std::array<Declined, 32> unlisted{};
  unsigned unlisted_count = 0;
  Frame frame;
};

std::mutex g_mutex;
std::atomic<ID3D11DeviceContext*> g_immediate{nullptr};
uint64_t g_epoch = 0;
// What the recording threads need, readable without g_mutex: the game records its draws on about nine
// deferred contexts at once, and a lock per draw made them wait for each other. 0: not observing.
std::atomic<uint64_t> g_recording{0};
// Recording threads report their target bindings instead of every draw (about 13,000 a frame).
std::atomic<bool> g_binds{false};
// The game buffer S.camera was copied from, and whether the game may have written it since.
std::atomic<ID3D11Resource*> g_camera_source{nullptr};
std::atomic<bool> g_camera_stale{true};
struct Recording {
  uint64_t epoch = 0;
  UINT rw = 0, rh = 0;
};
constexpr uint64_t pack(uint64_t epoch, UINT rw, UINT rh) { return epoch << 32 | uint64_t(rw) << 16 | rh; }
Recording recording() {
  const uint64_t value = g_recording.load(std::memory_order_acquire);
  return {value >> 32, UINT(value >> 16 & 0xffff), UINT(value & 0xffff)};
}
State S;

enum class Skip { missed_draw, bad_camera, foreign_write, deferred, duplicate, ready, depth_array, color_array };

void report(Skip kind, const char* reason) {
  const unsigned bit = 1u << unsigned(kind);
  if (!(S.reported & bit)) {
    S.reported |= bit;
    ACO_LOG("hdr: HUD mirror %s (frame %llu, generation %llu)", reason,
            static_cast<unsigned long long>(S.frame.id), static_cast<unsigned long long>(S.generation));
  }
}

void reject(Skip kind, const char* reason) {
  S.frame.invalid = true;
  report(kind, reason);
}

ComPtr<ID3D11Texture2D> get_texture(ID3D11Resource* resource) {
  ComPtr<ID3D11Texture2D> texture;
  if (resource) resource->QueryInterface(IID_PPV_ARGS(texture.GetAddressOf()));
  return texture;
}

ComPtr<ID3D11Texture2D> get_texture(ID3D11View* view) {
  ComPtr<ID3D11Resource> resource;
  if (view) view->GetResource(&resource);
  return get_texture(resource.Get());
}

bool native_extent(ID3D11Texture2D* texture, D3D11_TEXTURE2D_DESC& desc, UINT width, UINT height) {
  if (!texture) return false;
  texture->GetDesc(&desc);
  return desc.Width == width && desc.Height == height && desc.ArraySize == 1 && desc.MipLevels == 1 &&
         desc.SampleDesc.Count == 2 && desc.Usage == D3D11_USAGE_DEFAULT;
}

bool native_extent(ID3D11Texture2D* texture, D3D11_TEXTURE2D_DESC& desc) {
  return native_extent(texture, desc, S.rw, S.rh);
}

constexpr DXGI_FORMAT native_depth_format(DXGI_FORMAT resource) {
  if (resource == DXGI_FORMAT_R24G8_TYPELESS) return DXGI_FORMAT_D24_UNORM_S8_UINT;
  if (resource == DXGI_FORMAT_R32G8X24_TYPELESS) return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
  return DXGI_FORMAT_UNKNOWN;
}

constexpr bool native_depth_subresource(const D3D11_TEXTURE2D_DESC& texture, const D3D11_DEPTH_STENCIL_VIEW_DESC& view,
                                        UINT camera_bytes) {
  const auto format = native_depth_format(texture.Format);
  if (format == DXGI_FORMAT_UNKNOWN || view.Format != format || view.Flags) return false;
  if (view.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMS) return true;
  // Syndicate r133 and Unity r98 use array views of the sole multisampled subresource.
  const bool witnessed_array =
      (camera_bytes == kGaslightCameraBytes && texture.Format == DXGI_FORMAT_R24G8_TYPELESS) ||
      (camera_bytes == kUnityCameraBytes && texture.Format == DXGI_FORMAT_R32G8X24_TYPELESS);
  return witnessed_array && texture.SampleDesc.Quality == 0 &&
         view.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY &&
         view.Texture2DMSArray.FirstArraySlice == 0 && view.Texture2DMSArray.ArraySize == 1;
}

bool native_depth_view(ID3D11DepthStencilView* view, ID3D11Texture2D* texture) {
  D3D11_TEXTURE2D_DESC desc{};
  if (!view || !native_extent(texture, desc)) return false;
  D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
  view->GetDesc(&dsv);
  if (!native_depth_subresource(desc, dsv, profile().cam.bytes)) return false;
  if (dsv.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY)
    report(Skip::depth_array, "verified the one-slice native MSAA depth array");
  return true;
}

bool native_color_view(ID3D11RenderTargetView* view, ID3D11Texture2D* texture) {
  if (!view) return false;
  D3D11_RENDER_TARGET_VIEW_DESC desc{};
  view->GetDesc(&desc);
  if (desc.Format == kColor && desc.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMS) return true;
  if (texture) {
    D3D11_TEXTURE2D_DESC resource{};
    texture->GetDesc(&resource);
    if (native_color_array_view(resource, desc, S.rw, S.rh)) {
      report(Skip::color_array, "verified the one-slice native MSAA color array");
      return true;
    }
  }
  if (S.color_descriptions < 4) {
    ++S.color_descriptions;
    const bool array = desc.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY;
    ACO_LOG("hdr: HUD rejected RTV dimension=%u view-format=%u first-slice=%u slices=%u frame=%llu generation=%llu",
            UINT(desc.ViewDimension), UINT(desc.Format), array ? desc.Texture2DMSArray.FirstArraySlice : 0,
            array ? desc.Texture2DMSArray.ArraySize : 0, static_cast<unsigned long long>(S.frame.id),
            static_cast<unsigned long long>(S.generation));
  }
  return false;
}

bool same_owner(ID3D11DeviceContext* context) {
  return context && context == g_immediate.load(std::memory_order_relaxed);
}

bool same_frame(ID3D11DeviceContext* context, uint64_t generation, uint64_t frame) {
  return same_owner(context) && S.generation == generation && S.frame.id == frame;
}

template<class Object>
CandidateWrites writes(Object* object, uint64_t epoch) {
  CandidateWrites w{};
  UINT size = sizeof(w);
  if (!object || FAILED(object->GetPrivateData(kDeferredWrites, &size, &w)) || size != sizeof(w) ||
      w.epoch != epoch || w.count > std::size(w.texture))
    return {epoch};
  return w;
}

void lost_coverage(const char* reason) {
  std::lock_guard lock(g_mutex);
  S.coverage_lost = true;
  reject(Skip::deferred, reason);
}

// On a recording thread, without g_mutex: only the context's own private data changes.
void wrote_on_deferred(ID3D11DeviceContext* context, ID3D11Texture2D* texture) {
  const auto now = recording();
  D3D11_TEXTURE2D_DESC desc{};
  if (!now.epoch || !native_extent(texture, desc, now.rw, now.rh) ||
      (desc.Format != kColor && native_depth_format(desc.Format) == DXGI_FORMAT_UNKNOWN))
    return;
  auto w = writes(context, now.epoch);
  const auto identity = reinterpret_cast<uintptr_t>(texture);
  if (std::find(w.texture, w.texture + w.count, identity) != w.texture + w.count) return;
  if (w.count == std::size(w.texture)) w.complete = false;
  else w.texture[w.count++] = identity;
  if (FAILED(context->SetPrivateData(kDeferredWrites, sizeof(w), &w)))
    lost_coverage("lost the native deferred-write witness");
}

void bound_on_deferred(ID3D11DeviceContext* context) {
  ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
  ComPtr<ID3D11DepthStencilView> depth;
  context->OMGetRenderTargets(UINT(std::size(targets)), targets, &depth);
  for (auto* target : targets) if (target) {
    wrote_on_deferred(context, get_texture(target).Get());
    target->Release();
  }
  wrote_on_deferred(context, get_texture(depth.Get()).Get());
}

// Under g_mutex, on the immediate context.
void unknown_write(ID3D11Texture2D* texture) {
  if (texture && (texture == S.native_color.Get() || texture == S.native_depth.Get()))
    reject(Skip::foreign_write, "declined a native HUD write outside the mirrored passes");
}

bool make_twins(ID3D11Texture2D* color, ID3D11Texture2D* depth) {
  D3D11_TEXTURE2D_DESC cd{}, dd{};
  if (!native_extent(color, cd) || !native_extent(depth, dd) || cd.Format != kColor ||
      native_depth_format(dd.Format) == DXGI_FORMAT_UNKNOWN || cd.SampleDesc.Quality != dd.SampleDesc.Quality)
    return false;
  cd.Width = dd.Width = S.ow;
  cd.Height = dd.Height = S.oh;
  cd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  dd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
  cd.MiscFlags = dd.MiscFlags = 0;
  ComPtr<ID3D11Texture2D> color_twin, depth_twin;
  D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
  dsv.Format = native_depth_format(dd.Format);
  dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
  ComPtr<ID3D11RenderTargetView> rtv;
  ComPtr<ID3D11DepthStencilView> depth_view;
  ComPtr<ID3D11ShaderResourceView> srv;
  if (FAILED(S.device->CreateTexture2D(&cd, nullptr, &color_twin)) ||
      FAILED(S.device->CreateTexture2D(&dd, nullptr, &depth_twin)) ||
      FAILED(S.device->CreateRenderTargetView(color_twin.Get(), nullptr, &rtv)) ||
      FAILED(S.device->CreateDepthStencilView(depth_twin.Get(), &dsv, &depth_view)) ||
      FAILED(S.device->CreateShaderResourceView(color_twin.Get(), nullptr, &srv))) return false;
  S.color = std::move(rtv);
  S.depth = std::move(depth_view);
  S.output = std::move(srv);
  return true;
}

// The archived shader pairs of the retail HUD in the title-specific traces. For these it is known
// whether the pixel shader derives a screen position from the camera's inverse size (b2[32]).
constexpr std::array kUnityDraws{
    ui_draw::Shaders{0xa73304b265666951ULL, 0xb63846e937204cb3ULL},
    ui_draw::Shaders{0xc417666bcf580cf5ULL, 0xa2f98dcb9cf27074ULL},
    ui_draw::Shaders{0xa73304b265666951ULL, 0x5dc6a8965069aa3fULL},
    ui_draw::Shaders{0xe13c7c757db2a972ULL, 0x0465fcf1678e43fdULL},
    ui_draw::Shaders{0x224d4d83e058fdbeULL, 0x0465fcf1678e43fdULL},
    ui_draw::Shaders{0x335b234c773dfd00ULL, 0x225ab6208497c643ULL},
    // Unity r76 cap-001/cap-002. Pixel input v1.xy and b2[35].x only, no screen-position calculation.
    ui_draw::Shaders{0xa73304b265666951ULL, 0x5582c8679e5929a4ULL},
};

void note_unlisted(uint64_t vs, uint64_t ps) {
  const Declined key{vs, ps, 0};
  const auto end = S.unlisted.begin() + S.unlisted_count;
  if (S.unlisted_count == S.unlisted.size() || std::find(S.unlisted.begin(), end, key) != end) return;
  S.unlisted[S.unlisted_count++] = key;
  ACO_LOG("hdr: HUD mirror includes an unlisted draw vs=%016llx ps=%016llx frame=%llu", static_cast<unsigned long long>(vs),
          static_cast<unsigned long long>(ps), static_cast<unsigned long long>(S.frame.id));
}

enum class HudCamera { keep, resize, resize_if_bound };

// False for a draw with class instances, which no title was seen to use.
bool hud_draw(ID3D11DeviceContext* context, HudCamera& camera) {
  ComPtr<ID3D11VertexShader> vertex;
  ComPtr<ID3D11PixelShader> pixel;
  UINT count = 0;
  context->VSGetShader(&vertex, nullptr, &count);
  if (count) return false;
  context->PSGetShader(&pixel, nullptr, &count);
  if (count) return false;
  const auto vs = trace::shader_hash(vertex.Get()), ps = trace::shader_hash(pixel.Get());
  const auto matches = [&](auto pair) { return pair.vs == vs && pair.ps == ps; };
  bool known = false, position = false;
  if (profile().cam.bytes == kUnityCameraBytes) {
    known = std::ranges::any_of(kUnityDraws, matches);
    position = ps == 0x0465fcf1678e43fdULL;
  } else if (profile().cam.bytes == kGaslightCameraBytes) {
    known = std::ranges::any_of(ui_draw::gaslight, matches);
    position = ps == 0x3bd13545c5ad9b9cULL || ps == 0x78dddc394cfc22c3ULL ||
               ps == 0xa6ddc08a0fad4b79ULL || ps == 0x8f54a9fc7a0e7a93ULL;
  } else {
    return false;
  }
  // A pair the traces don't have (maps, menus, prompts) is mirrored too: the output-size camera is
  // right for a shader that computes a screen position and unused by one that doesn't. Declining it
  // would put the whole frame on the scaled render-size HUD.
  camera = !known ? HudCamera::resize_if_bound : position ? HudCamera::resize : HudCamera::keep;
  if (!known) note_unlisted(vs, ps);
  return true;
}

constexpr char kCameraCopy[] = R"(
cbuffer Native : register(b0) { uint4 Rows[HUD_CAMERA_ROWS]; };
cbuffer Scale : register(b1) { float2 XY; };
RWByteAddressBuffer Adjusted : register(u0);
[numthreads(64,1,1)] void copyHudCamera(uint3 i : SV_DispatchThreadID) {
  if (i.x >= HUD_CAMERA_ROWS) return;
  uint4 value = Rows[i.x];
  if (i.x == 32) value.xy = asuint(asfloat(value.xy) * XY);
  Adjusted.Store4(i.x * 16, value);
}
)";

bool camera_program(UINT camera_bytes) {
  if (S.camera_program) return true;
  const HMODULE compiler = GetModuleHandleW(L"d3dcompiler_47.dll");
  const auto compile = compiler ? reinterpret_cast<decltype(&D3DCompile)>(reinterpret_cast<void*>(
      GetProcAddress(compiler, "D3DCompile"))) : nullptr;
  ComPtr<ID3DBlob> code;
  char rows[12]{};
  std::snprintf(rows, sizeof(rows), "%u", camera_bytes / 16);
  const D3D_SHADER_MACRO macros[]{{"HUD_CAMERA_ROWS", rows}, {nullptr, nullptr}};
  if (!compile || FAILED(compile(kCameraCopy, std::strlen(kCameraCopy), nullptr, macros, nullptr,
                                 "copyHudCamera", "cs_5_0", 0, 0, &code, nullptr))) return false;
  D3D11_BUFFER_DESC constants{camera_bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
  D3D11_BUFFER_DESC raw{camera_bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0,
                        D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
  D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
  uav.Format = DXGI_FORMAT_R32_TYPELESS;
  uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
  uav.Buffer.NumElements = camera_bytes / 4;
  uav.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
  const float scale[]{float(S.rw) / S.ow, float(S.rh) / S.oh, 0, 0};
  const D3D11_SUBRESOURCE_DATA init{scale, 0, 0};
  ComPtr<ID3D11Buffer> raw_buffer;
  if (FAILED(S.device->CreateBuffer(&constants, nullptr, S.camera.ReleaseAndGetAddressOf())) ||
      FAILED(S.device->CreateBuffer(&raw, nullptr, &raw_buffer)) ||
      FAILED(S.device->CreateUnorderedAccessView(raw_buffer.Get(), &uav, S.camera_words.ReleaseAndGetAddressOf()))) return false;
  constants.ByteWidth = UINT(sizeof(scale));
  if (FAILED(S.device->CreateBuffer(&constants, &init, S.scales.ReleaseAndGetAddressOf()))) return false;
  return SUCCEEDED(S.device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr,
                                                 S.camera_program.ReleaseAndGetAddressOf()));
}

struct ConstantBinding {
  ComPtr<ID3D11Buffer> buffer;
  UINT first = 0, count = 0;
  bool whole() const {
    if (!buffer || first) return !buffer;
    D3D11_BUFFER_DESC desc{};
    buffer->GetDesc(&desc);
    return count >= desc.ByteWidth / 16;
  }
};

bool mirror_camera(ID3D11DeviceContext1* context, ConstantBinding& original) {
  context->PSGetConstantBuffers1(2, 1, original.buffer.GetAddressOf(), &original.first, &original.count);
  D3D11_BUFFER_DESC desc{};
  if (original.buffer) original.buffer->GetDesc(&desc);
  if (desc.ByteWidth != profile().cam.bytes || !original.whole() || !camera_program(desc.ByteWidth)) return false;
  // One copy serves every draw until the game writes the buffer: a dispatch between draws drains the GPU.
  if (S.camera_source == original.buffer && !g_camera_stale.load(std::memory_order_acquire)) {
    context->PSSetConstantBuffers(2, 1, S.camera.GetAddressOf());
    return true;
  }
  ComPtr<ID3D11ComputeShader> shader;
  ComPtr<ID3D11UnorderedAccessView> uav;
  ConstantBinding cs[2];
  UINT count = 0;
  context->CSGetShader(&shader, nullptr, &count);
  if (count) return false;
  context->CSGetUnorderedAccessViews(0, 1, &uav);
  for (UINT i = 0; i < std::size(cs); ++i)
    context->CSGetConstantBuffers1(i, 1, cs[i].buffer.GetAddressOf(), &cs[i].first, &cs[i].count);
  auto* words = S.camera_words.Get();
  ID3D11Buffer* buffers[]{original.buffer.Get(), S.scales.Get()};
  context->CSSetShader(S.camera_program.Get(), nullptr, 0);
  context->CSSetConstantBuffers(0, UINT(std::size(buffers)), buffers);
  context->CSSetUnorderedAccessViews(0, 1, &words, nullptr);
  context->Dispatch(1, 1, 1);
  context->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr);
  context->CSSetShader(shader.Get(), nullptr, 0);
  for (UINT i = 0; i < std::size(cs); ++i) {
    if (cs[i].whole()) context->CSSetConstantBuffers(i, 1, cs[i].buffer.GetAddressOf());
    else context->CSSetConstantBuffers1(i, 1, cs[i].buffer.GetAddressOf(), &cs[i].first, &cs[i].count);
  }
  ComPtr<ID3D11Resource> raw;
  words->GetResource(&raw);
  context->CopyResource(S.camera.Get(), raw.Get());
  S.camera_source = original.buffer;
  g_camera_source.store(original.buffer.Get(), std::memory_order_release);
  g_camera_stale.store(false, std::memory_order_release);
  context->PSSetConstantBuffers(2, 1, S.camera.GetAddressOf());
  return true;
}

bool safe_draw_state(ID3D11DeviceContext* context) {
  ComPtr<ID3D11Predicate> predicate;
  BOOL value = FALSE;
  context->GetPredication(&predicate, &value);
  if (predicate) return false;
  ComPtr<ID3D11GeometryShader> gs;
  ComPtr<ID3D11HullShader> hs;
  ComPtr<ID3D11DomainShader> ds;
  context->GSGetShader(&gs, nullptr, nullptr);
  context->HSGetShader(&hs, nullptr, nullptr);
  context->DSGetShader(&ds, nullptr, nullptr);
  if (gs || hs || ds) return false;
  ID3D11Buffer* so[D3D11_SO_BUFFER_SLOT_COUNT]{};
  context->SOGetTargets(UINT(std::size(so)), so);
  bool allowed = true;
  for (auto* buffer : so) if (buffer) { buffer->Release(); allowed = false; }
  if (!allowed) return false;
  ID3D11UnorderedAccessView* uav[D3D11_1_UAV_SLOT_COUNT]{};
  const UINT slots = S.device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1 ? D3D11_1_UAV_SLOT_COUNT
                                                                       : D3D11_PS_CS_UAV_REGISTER_COUNT;
  context->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, slots, uav);
  for (auto* view : uav) if (view) { view->Release(); allowed = false; }
  return allowed;
}

// Names each new kind of HUD draw that keeps a frame on the scaled render-size HUD.
void note_declined(ID3D11DeviceContext* context, unsigned reasons) {
  ComPtr<ID3D11VertexShader> vertex;
  ComPtr<ID3D11PixelShader> pixel;
  context->VSGetShader(&vertex, nullptr, nullptr);
  context->PSGetShader(&pixel, nullptr, nullptr);
  const Declined key{trace::shader_hash(vertex.Get()), trace::shader_hash(pixel.Get()), reasons};
  if (S.declined_count == S.declined.size() ||
      std::find(S.declined.begin(), S.declined.begin() + S.declined_count, key) != S.declined.begin() + S.declined_count)
    return;
  S.declined[S.declined_count++] = key;
  ACO_LOG("hdr: HUD draw %u declined reasons=0x%x vs=%016llx ps=%016llx frame=%llu generation=%llu", S.frame.draws, reasons,
          static_cast<unsigned long long>(key.vs), static_cast<unsigned long long>(key.ps),
          static_cast<unsigned long long>(S.frame.id), static_cast<unsigned long long>(S.generation));
}

struct Raster {
  D3D11_VIEWPORT viewport{}, scaled{};
  D3D11_RECT scissor{}, scaled_scissor{};
  bool scissored = false;
};

bool scaled_raster(ID3D11DeviceContext* context, Raster& out) {
  UINT count = 0;
  context->RSGetViewports(&count, nullptr);
  if (count != 1) return false;
  context->RSGetViewports(&count, &out.viewport);
  const auto& v = out.viewport;
  if (!(v.TopLeftX >= 0 && v.TopLeftY >= 0 && v.Width > 0 && v.Height > 0 &&
        v.TopLeftX + v.Width <= S.rw && v.TopLeftY + v.Height <= S.rh &&
        v.MinDepth >= 0 && v.MaxDepth <= 1 && v.MinDepth <= v.MaxDepth)) return false;
  const float sx = float(S.ow) / S.rw, sy = float(S.oh) / S.rh;
  out.scaled = {v.TopLeftX * sx, v.TopLeftY * sy, v.Width * sx, v.Height * sy, v.MinDepth, v.MaxDepth};
  ComPtr<ID3D11RasterizerState> state;
  context->RSGetState(&state);
  D3D11_RASTERIZER_DESC desc{};
  if (state) state->GetDesc(&desc);
  if (!desc.ScissorEnable) return true;
  context->RSGetScissorRects(&count, nullptr);
  if (count != 1) return false;
  context->RSGetScissorRects(&count, &out.scissor);
  const auto& r = out.scissor;
  if (r.left < 0 || r.top < 0 || r.right < r.left || r.bottom < r.top ||
      r.right > LONG(S.rw) || r.bottom > LONG(S.rh)) return false;
  out.scissored = true;
  out.scaled_scissor = {LONG(std::floor(r.left * sx)), LONG(std::floor(r.top * sy)),
                        LONG(std::ceil(r.right * sx)), LONG(std::ceil(r.bottom * sy))};
  return true;
}

bool complete_composite(bool same_color, uint64_t frame) {
  const auto& f = S.frame;
  const unsigned missing = (unsigned(!same_color) << 0) |
      (unsigned(!S.native_depth || S.native_depth != f.observed_depth) << 1) |
      (unsigned(!f.color_cleared) << 2) | (unsigned(f.depth_clear != kClearBoth) << 3) |
      (unsigned(!f.draws) << 4) | (unsigned(!S.output) << 5) |
      (unsigned(S.last_composite + 1 != frame) << 6) | (unsigned(f.invalid) << 7) |
      (unsigned(S.coverage_lost) << 8);
  if (!missing) return true;
  const auto newly_missing = missing & ~S.composite_rejections;
  if (!newly_missing) return false;
  S.composite_rejections |= newly_missing;
  ACO_LOG("hdr: HUD composite waiting frame=%llu generation=%llu reasons=0x%x new=0x%x "
          "color-match=%u depth-expected=%p depth-observed=%p clears=%u/%u mirrored=%u twin=%u prior=%llu invalid=%u coverage-lost=%u",
          static_cast<unsigned long long>(frame), static_cast<unsigned long long>(S.generation), missing, newly_missing,
          unsigned(same_color), static_cast<void*>(S.native_depth.Get()), static_cast<void*>(f.observed_depth.Get()),
          unsigned(f.color_cleared), f.depth_clear, f.draws, unsigned(bool(S.output)),
          static_cast<unsigned long long>(S.last_composite), unsigned(f.invalid), unsigned(S.coverage_lost));
  return false;
}

}  // namespace

bool observing() { return g_immediate.load(std::memory_order_acquire) != nullptr; }

void begin_frame(ID3D11DeviceContext* context, uint64_t generation, uint64_t frame,
                 unsigned rw, unsigned rh, unsigned ow, unsigned oh) {
  if (!context || !generation || !frame || !rw || !rh || rw >= ow || rh >= oh ||
      ow > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || oh > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
    end_owner(context);
    return;
  }
  std::lock_guard lock(g_mutex);
  if (same_frame(context, generation, frame) && S.rw == rw && S.rh == rh && S.ow == ow && S.oh == oh) return;
  if (!same_owner(context) || S.generation != generation || S.rw != rw || S.rh != rh ||
      S.ow != ow || S.oh != oh || frame != S.frame.id + 1) {
    g_immediate.store(nullptr);
    g_recording.store(0);
    S = {};
    if (context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || FAILED(context->QueryInterface(IID_PPV_ARGS(&S.context))))
      return;
    context->GetDevice(&S.device);
    S.generation = generation;
    S.epoch = ++g_epoch;
    S.rw = rw; S.rh = rh; S.ow = ow; S.oh = oh;
    g_recording.store(pack(S.epoch, rw, rh), std::memory_order_release);
    g_immediate.store(context, std::memory_order_release);
  } else {
    S.frame = {};
  }
  S.frame.id = frame;
  g_camera_stale.store(true, std::memory_order_release);
}

void end_owner(ID3D11DeviceContext* context) {
  std::lock_guard lock(g_mutex);
  if (context && !same_owner(context)) return;
  g_immediate.store(nullptr, std::memory_order_release);
  g_recording.store(0, std::memory_order_release);
  S = {};
}

ID3D11ShaderResourceView* learn_composite(ID3D11DeviceContext* context, ID3D11ShaderResourceView* native,
                                         uint64_t generation, uint64_t frame) {
  std::lock_guard lock(g_mutex);
  if (!same_frame(context, generation, frame)) return nullptr;
  auto& f = S.frame;
  if (f.closed) {
    reject(Skip::duplicate, "declined a repeated native composite");
    return nullptr;
  }
  f.closed = true;
  auto color = get_texture(native);
  D3D11_TEXTURE2D_DESC texture{};
  D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
  if (native) native->GetDesc(&srv);
  if (!native_extent(color.Get(), texture) || texture.Format != kColor || srv.Format != kColor ||
      srv.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2DMS) return nullptr;
  const bool same_color = S.native_color == color;
  f.ready = complete_composite(same_color, frame);
  if (!same_color) {
    S.native_color = std::move(color);
    S.native_depth.Reset();
    S.color.Reset();
    S.depth.Reset();
    S.output.Reset();
  }
  if (same_color && !f.depth_conflict && f.observed_depth && (!S.output || S.native_depth != f.observed_depth)) {
    S.native_depth = f.observed_depth;
    S.color.Reset();
    S.depth.Reset();
    S.output.Reset();
    make_twins(S.native_color.Get(), S.native_depth.Get());
  }
  S.last_composite = frame;
  if (!f.ready && !(frame % 120))
    ACO_LOG("hdr: HUD frame %llu generation %llu: rejected=%d color-clear=%d depth-clear=%u "
            "mirrored=%u incomplete-lists=%u color-lists=%u depth-lists=%u depth-rejections=%u",
            static_cast<unsigned long long>(frame), static_cast<unsigned long long>(generation), f.invalid,
            f.color_cleared, f.depth_clear, f.draws, f.incomplete_lists, f.color_lists, f.depth_lists, f.depth_rejections);
  if (!f.ready) return nullptr;
  report(Skip::ready, "verified at the signed native composite");
  S.output->AddRef();
  return S.output.Get();
}

bool still_ready(ID3D11DeviceContext* context, uint64_t generation, uint64_t frame) {
  std::lock_guard lock(g_mutex);
  return same_frame(context, generation, frame) && S.frame.ready && !S.frame.invalid && !S.coverage_lost;
}

void buffer_written(ID3D11Resource* resource) {
  if (!resource || resource == g_camera_source.load(std::memory_order_acquire))
    g_camera_stale.store(true, std::memory_order_release);
}

void watch_binds() { g_binds.store(true, std::memory_order_relaxed); }

bool watched_by_binds(ID3D11DeviceContext* context) {
  return g_binds.load(std::memory_order_relaxed) && context != g_immediate.load(std::memory_order_relaxed);
}

// A binding counts as a write: the game binds its HUD targets to draw on them.
void bind_targets(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView* const* targets,
                  ID3D11DepthStencilView* depth) {
  if (!observing() || same_owner(context)) return;
  for (UINT i = 0; targets && i < std::min<UINT>(count, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT); ++i)
    if (targets[i]) wrote_on_deferred(context, get_texture(targets[i]).Get());
  if (depth) wrote_on_deferred(context, get_texture(depth).Get());
}

void before_draw(ID3D11DeviceContext* context, DrawAgain again, void* args) {
  if (!observing()) return;
  if (!same_owner(context)) return bound_on_deferred(context);
  std::lock_guard lock(g_mutex);
  if (!same_owner(context)) return;
  ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
  ComPtr<ID3D11DepthStencilView> native_dsv;
  context->OMGetRenderTargets(UINT(std::size(targets)), targets, &native_dsv);
  const auto depth_texture = get_texture(native_dsv.Get());
  ComPtr<ID3D11RenderTargetView> first;
  first.Attach(targets[0]);
  const auto color_texture = get_texture(first.Get());
  bool additional = false;
  for (UINT i = 1; i < std::size(targets); ++i) if (targets[i]) {
    const auto other = get_texture(targets[i]);
    unknown_write(other.Get());
    targets[i]->Release();
    additional = true;
  }
  if (!S.native_color || color_texture != S.native_color) {
    unknown_write(color_texture.Get());
    unknown_write(depth_texture.Get());
    return;
  }
  auto& f = S.frame;
  if (!native_depth_view(native_dsv.Get(), depth_texture.Get())) {
    ++f.depth_rejections;
    if (S.depth_descriptions < 4) {
      D3D11_DEPTH_STENCIL_VIEW_DESC view{};
      D3D11_TEXTURE2D_DESC texture{};
      if (native_dsv) native_dsv->GetDesc(&view);
      if (depth_texture) depth_texture->GetDesc(&texture);
      const auto slice = view.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY ? view.Texture2DMSArray.FirstArraySlice : 0;
      const auto count = view.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY ? view.Texture2DMSArray.ArraySize : 0;
      ACO_LOG("hdr: HUD rejected DSV bound=%d dimension=%u flags=0x%x view-format=%u first-slice=%u slices=%u "
              "texture=%ux%u format=%u arrays=%u mips=%u samples=%u quality=%u usage=%u",
              bool(native_dsv), UINT(view.ViewDimension), view.Flags, UINT(view.Format), slice, count, texture.Width,
              texture.Height, UINT(texture.Format), texture.ArraySize, texture.MipLevels, texture.SampleDesc.Count,
              texture.SampleDesc.Quality, UINT(texture.Usage));
      ++S.depth_descriptions;
    }
    reject(Skip::missed_draw, "declined an unexpected native depth view");
    return;
  }
  if (f.observed_depth && depth_texture != f.observed_depth) f.depth_conflict = true;
  else f.observed_depth = depth_texture;
  HudCamera resize = HudCamera::keep;
  Raster raster;
  if (!S.output) {
    f.invalid = true;  // The first identities still need their native composite and complete clears.
    return;
  }
  if (f.invalid) return;
  const unsigned declined =
      unsigned(f.closed) << 0 | unsigned(f.depth_conflict) << 1 | unsigned(S.coverage_lost) << 2 | unsigned(!again) << 3 |
      unsigned(additional) << 4 | unsigned(depth_texture != S.native_depth) << 5 | unsigned(!f.color_cleared) << 6 |
      unsigned(f.depth_clear != kClearBoth) << 7 |
      unsigned(!native_color_view(first.Get(), color_texture.Get())) << 8 |
      unsigned(!hud_draw(context, resize)) << 9 | unsigned(!safe_draw_state(context)) << 10 |
      unsigned(!scaled_raster(context, raster)) << 11;
  if (declined) {
    note_declined(context, declined);
    reject(Skip::missed_draw, "declined an unqualified native UI draw or missing clear");
    return;
  }
  sr::InternalScope internal;
  ConstantBinding camera;
  if (resize != HudCamera::keep && !mirror_camera(S.context.Get(), camera)) {
    camera.buffer.Reset();
    if (resize == HudCamera::resize) {
      reject(Skip::bad_camera, "declined the native UI camera binding");
      return;
    }
  }
  context->OMSetRenderTargets(1, S.color.GetAddressOf(), S.depth.Get());
  context->RSSetViewports(1, &raster.scaled);
  if (raster.scissored) context->RSSetScissorRects(1, &raster.scaled_scissor);
  again(args);
  context->OMSetRenderTargets(1, first.GetAddressOf(), native_dsv.Get());
  context->RSSetViewports(1, &raster.viewport);
  if (raster.scissored) context->RSSetScissorRects(1, &raster.scissor);
  if (camera.buffer) context->PSSetConstantBuffers(2, 1, camera.buffer.GetAddressOf());
  ++f.draws;
}

void clear_color(ID3D11DeviceContext* context, ID3D11RenderTargetView* view, const float* color) {
  if (!observing()) return;
  const auto texture = get_texture(view);
  if (!same_owner(context)) return wrote_on_deferred(context, texture.Get());
  std::lock_guard lock(g_mutex);
  if (!same_owner(context)) return;
  if (!texture || texture != S.native_color) return;
  if (S.frame.closed || S.frame.draws || !native_color_view(view, texture.Get()) || !color ||
      !std::ranges::all_of(std::span(color, 4), [](float x) { return std::isfinite(x); })) {
    S.frame.invalid = true;
    return;
  }
  if (!S.color) return;
  sr::InternalScope internal;
  context->ClearRenderTargetView(S.color.Get(), color);
  S.frame.color_cleared = true;
}

void clear_depth(ID3D11DeviceContext* context, ID3D11DepthStencilView* view, UINT flags, float depth, UINT8 stencil) {
  if (!observing()) return;
  const auto texture = get_texture(view);
  if (!same_owner(context)) return wrote_on_deferred(context, texture.Get());
  std::lock_guard lock(g_mutex);
  if (!same_owner(context)) return;
  if (!texture || texture != S.native_depth) return;
  if (S.frame.closed || !native_depth_view(view, texture.Get()) || !flags || (flags & ~kClearBoth) ||
      ((flags & D3D11_CLEAR_DEPTH) && !std::isfinite(depth))) {
    S.frame.invalid = true;
    return;
  }
  if (!S.depth) return;
  sr::InternalScope internal;
  context->ClearDepthStencilView(S.depth.Get(), flags, depth, stencil);
  S.frame.depth_clear |= flags;
}

void foreign_write(ID3D11DeviceContext* context, ID3D11Resource* resource) {
  if (!observing() || !resource) return;
  const auto texture = get_texture(resource);
  if (!same_owner(context)) return wrote_on_deferred(context, texture.Get());
  std::lock_guard lock(g_mutex);
  if (same_owner(context)) unknown_write(texture.Get());
}

void foreign_write(ID3D11DeviceContext* context, ID3D11View* view) {
  if (!observing() || !view) return;
  const auto texture = get_texture(view);
  if (!same_owner(context)) return wrote_on_deferred(context, texture.Get());
  std::lock_guard lock(g_mutex);
  if (same_owner(context)) unknown_write(texture.Get());
}

void finish_deferred(ID3D11DeviceContext* context, ID3D11CommandList* list) {
  const auto now = recording();
  if (!now.epoch) return;
  const auto prior = writes(context, now.epoch);
  if (list) list->SetPrivateData(kDeferredWrites, sizeof(prior), &prior);
  CandidateWrites next{now.epoch};
  next.complete = list != nullptr;
  if (FAILED(context->SetPrivateData(kDeferredWrites, sizeof(next), &next)))
    lost_coverage("lost the native deferred-write boundary");
  else if (watched_by_binds(context))
    bound_on_deferred(context);  // bindings the context keeps (RestoreDeferredContextState)
}

void execute_deferred(ID3D11DeviceContext* context, ID3D11CommandList* list) {
  if (!same_owner(context)) return;
  std::lock_guard lock(g_mutex);
  if (!same_owner(context) || !S.native_color) return;
  const auto w = writes(list, S.epoch);
  const auto color = reinterpret_cast<uintptr_t>(S.native_color.Get());
  const auto depth = reinterpret_cast<uintptr_t>(S.native_depth.Get());
  const auto contains = [&](uintptr_t value) {
    return value && std::find(w.texture, w.texture + w.count, value) != w.texture + w.count;
  };
  const bool color_write = contains(color), depth_write = contains(depth);
  S.frame.incomplete_lists += !w.complete;
  S.frame.color_lists += color_write;
  S.frame.depth_lists += depth_write;
  if (!w.complete || color_write || depth_write)
    reject(Skip::deferred, "declined an incomplete or HUD-writing deferred command list");
}

}  // namespace anvil11::hdr::hud

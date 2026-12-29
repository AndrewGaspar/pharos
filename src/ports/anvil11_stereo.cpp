#include "ports/anvil11_stereo.h"

#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "core/hook.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/vtidx.h"
#include "dlss/kernels.h"
#include "ports/anvil11_config.h"
#include "ports/anvil11_fg.h"
#include "ports/anvil11_hdr_native_eyes.h"
#include "ports/anvil11_hdr_runtime.h"
#include "ports/anvil11_profile.h"
#include "ports/anvil11_stereo_camera.h"
#include "ports/anvil11_stereo_display.h"
#include "ports/anvil11_stereo_lifetime.h"
#include "ports/anvil11_sr.h"
#include "ports/anvil11_trace.h"
#include "ports/anvil11_ui_draw.h"
#include "ports/gaslight_stereo_shadow.h"
#include "stereo/record.h"

namespace anvil11::stereo {
using Microsoft::WRL::ComPtr;
// D3D11.1 window lengths are aligned to 16 constant registers. Leave the extra bytes zero.
using Constants = std::array<float, 48 * 4>;
struct HudDraw {
  struct Slot {
    ComPtr<ID3D11Buffer> original;
    Constants native{};
    UINT first = 0, count = 0;
  };
  std::array<Slot, 2> slots;
};

namespace {

using stereo_camera::Camera;
using gaslight_stereo::ShadowResolve;
struct Binding {
  ComPtr<ID3D11Buffer> copy;
  std::weak_ptr<const char> source;
  ID3D11Resource* source_key = nullptr;  // Used only with the lifetime token to find a CPU shadow.
  Constants native, left, right;
  uint64_t generation = 0;
  float projection_zoom = 0.0f;
  bool projected = false, untracked = false;
};
using Bindings = std::vector<std::shared_ptr<Binding>>;

struct Shadow {
  std::weak_ptr<const char> context, resource;
  Camera camera{};
  const void* mapping = nullptr;
  float projection_zoom = 0.0f;
  bool valid = false;
  bool uploaded_flat = false;
  std::shared_ptr<Binding> binding;
};
using Slots = std::array<std::shared_ptr<Binding>, 3>;
struct Deferred {
  std::weak_ptr<const char> identity;
  Bindings bindings;
  unsigned passes = 0;
  std::shared_ptr<Binding> depth_camera;
  bool depth_observed = false;
};

// Bound concurrent metadata rather than the total number of lists ever submitted.
constexpr size_t kMaxCameraCopies = 4096, kMaxCameraShadows = 4096, kMaxDeferredContexts = 256;
constexpr size_t kMaxListEntries = 16384;
constexpr size_t kMaxShadowUploads = 256, kMaxShadowDraws = 256;
std::atomic<size_t> g_list_entries{0};
struct List {
  Bindings bindings;
  std::shared_ptr<Binding> depth_camera;
  unsigned passes = 0;
  size_t entries = 0;
  ~List() { g_list_entries.fetch_sub(entries, std::memory_order_relaxed); }
};

constexpr GUID kListKey{0xf34f6e87, 0xdeed, 0x4cb3, {0xbd, 0x79, 0x55, 0xe9, 0xf7, 0x81, 0xa2, 0x4f}};
constexpr GUID kContextKey{0x03bb1b62, 0xdf25, 0x4aa0, {0x87, 0xcf, 0xa9, 0xf6, 0xa0, 0xa1, 0xa9, 0xa9}};
constexpr GUID kResourceKey{0x360e4348, 0x1a9c, 0x42e1, {0xb6, 0x8c, 0xa2, 0x41, 0xdd, 0x37, 0x55, 0xf4}};

ID3D11DeviceContext* g_immediate = nullptr;
ComPtr<ID3D11Device> g_device;
ComPtr<ID3D11DeviceContext1> g_immediate1;
ComPtr<ID3DDeviceContextState> g_scratch;
std::atomic<bool> g_active = false;
std::atomic<bool> g_tracking_failed = false;
std::atomic<bool> g_projection_mismatch = false;
std::mutex g_mutex;
std::map<std::pair<ID3D11DeviceContext*, ID3D11Resource*>, Shadow> g_shadows;
std::map<ID3D11DeviceContext*, Deferred> g_deferred;
lifetime::CameraCopies<Binding> g_copies;
Bindings g_immediate_bindings, g_unpublished;
Slots g_immediate_initial;
struct HudCamera {
  ComPtr<ID3D11Buffer> buffer;
  Constants contents{};
  bool uploaded = false;
};
std::array<HudCamera, 2> g_hud_cameras;
uint64_t g_generation = 1;
uint64_t g_camera_copies_created = 0;
unsigned g_width = 0, g_height = 0, g_warm = 0, g_number = 0, g_attempt = 0;
unsigned g_display_width = 0, g_display_height = 0;
bool g_reconstruct = false;  // this lab request must deliver both DLSS evaluations
std::atomic<bool> g_hdr_native = false;
unsigned g_last_lists = 0, g_executed = 0, g_scene_passes = 0;
constexpr unsigned kScenePasses = (1u << kLinearDepth) | (1u << kTonemap) | (1u << kGrade);
float g_half_separation = 0.032f, g_convergence = 4;
float g_projection_zoom = 1.0f;
bool g_requested = false, g_tapping = false, g_fix_shadow = false;
struct ShadowUpload {
  std::weak_ptr<const char> resource;
  const void* mapping = nullptr;
  ShadowResolve values{};
  bool valid = false;
};
struct ShadowDraw {
  std::weak_ptr<const char> resource;
  ShadowResolve native{};
};
struct ShadowCamera {
  Camera native{};
  float jitter_x = 0, jitter_y = 0;
  bool valid = false;
};
std::map<ID3D11Resource*, ShadowUpload> g_shadow_uploads;
std::vector<ShadowDraw> g_shadow_draws;
ComPtr<ID3D11Buffer> g_shadow_buffer, g_shadow_restore;
std::array<ShadowCamera, 2> g_shadow_camera;
unsigned g_shadow_index = 0;
std::array<unsigned, 2> g_shadow_fixed{};
unsigned g_pack_remaining = 0;
std::atomic<unsigned> g_packed{0};
std::atomic<bool> g_continuous{false};
unsigned g_retry_after = 0;
std::string g_status = R"({"state":"idle"})";
enum class Snapshot { idle, pending, saved, failed };
std::atomic<Snapshot> g_snapshot{Snapshot::idle};
std::string g_snapshot_receipt;

// Gaslight shader/RT pairs observed in the native 1280x720 AA-off trace. These copies run only
// for a single diagnostic pair, with no intervention in the game's draws or target bindings.
struct Tap {
  uint64_t hash;
  const wchar_t* label;
  DXGI_FORMAT format;
  unsigned bytes_per_pixel;
  ComPtr<ID3D11Texture2D> staging;
  std::array<bool, 2> saved{};
};
std::array g_taps{
    Tap{0x1627a5c81a2e6ff4ULL, L"shadow", DXGI_FORMAT_R32_FLOAT, 4, {}, {}},
    Tap{0xab4e2b6e3a157aa7ULL, L"first-light", DXGI_FORMAT_R16G16B16A16_FLOAT, 8, {}, {}},
    Tap{0x110547350a08a31dULL, L"lighting", DXGI_FORMAT_R16G16B16A16_FLOAT, 8, {}, {}},
    Tap{0x22a50c9121b2b7ddULL, L"fog", DXGI_FORMAT_R16G16B16A16_FLOAT, 8, {}, {}},
    Tap{0x24ba79c3ea437f5bULL, L"tonemap", DXGI_FORMAT_R8G8B8A8_UNORM, 4, {}, {}},
    Tap{0xaef3629947b07c15ULL, L"grade", DXGI_FORMAT_R8G8B8A8_UNORM, 4, {}, {}},
};

void reset_shadow_frame() {
  g_shadow_fixed = {};
  g_shadow_draws.clear();
  g_shadow_index = 0;
  g_shadow_camera = {};
}

bool is_shadow_buffer(ID3D11DeviceContext* context, ID3D11Resource* resource) {
  if (context != g_immediate || !g_active || !g_fix_shadow || sr::t_internal || aco::g_rec_replaying || !resource)
    return false;
  D3D11_RESOURCE_DIMENSION kind;
  resource->GetType(&kind);
  if (kind != D3D11_RESOURCE_DIMENSION_BUFFER) return false;
  D3D11_BUFFER_DESC desc{};
  static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
  return desc.ByteWidth == sizeof(ShadowResolve) && (desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER);
}

void prune_shadow_uploads() {
  std::erase_if(g_shadow_uploads, [](const auto& item) { return item.second.resource.expired(); });
}

ShadowUpload* shadow_upload(ID3D11Resource* resource, bool create) {
  if (auto it = g_shadow_uploads.find(resource); it != g_shadow_uploads.end()) {
    if (!it->second.resource.expired()) return &it->second;
    g_shadow_uploads.erase(it);
  }
  if (!create) return nullptr;
  if (g_shadow_uploads.size() >= kMaxShadowUploads) prune_shadow_uploads();
  if (g_shadow_uploads.size() >= kMaxShadowUploads) return nullptr;
  const auto id = lifetime::identify(resource, kResourceKey);
  if (!id) return nullptr;
  auto& upload = g_shadow_uploads[resource];
  upload.resource = id;
  return &upload;
}

void fix_shadow_draw() {
  ComPtr<ID3D11VertexShader> shader;
  g_immediate->VSGetShader(&shader, nullptr, nullptr);
  if (trace::shader_hash(shader.Get()) != 0x5a7e36b70c9a5650ULL) return;
  ComPtr<ID3D11Buffer> native;
  UINT first = 0, count = 0;
  g_immediate1->PSGetConstantBuffers1(0, 1, &native, &first, &count);
  const unsigned eye = aco::g_rec_replaying != 0;
  const std::lock_guard lk(g_mutex);
  if (!eye) {
    if (g_shadow_draws.size() >= kMaxShadowDraws) return;
    g_shadow_draws.emplace_back();
    const auto* upload = shadow_upload(native.Get(), false);
    if (!first && count >= sizeof(ShadowResolve) / 16 && upload && upload->valid)
      g_shadow_draws.back() = {upload->resource, upload->values};
  }
  const unsigned index = eye ? g_shadow_index++ : unsigned(g_shadow_draws.size() - 1);
  const auto& depth = g_shadow_camera[eye];
  if (!depth.valid || index >= g_shadow_draws.size() || !native || first ||
      count < sizeof(ShadowResolve) / 16) return;
  const auto& draw = g_shadow_draws[index];
  const auto source = draw.resource.lock();
  const auto note = lifetime::find<lifetime::Identity>(native.Get(), kResourceKey);
  if (!source || !note || note->value != source) return;
  auto corrected = draw.native;
  const float offset = eye ? g_half_separation : -g_half_separation;
  if (!gaslight_stereo::reproject_shadow(corrected, depth.native, offset, g_convergence, depth.jitter_x, depth.jitter_y))
    return;
  if (!g_shadow_buffer) {
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = sizeof(ShadowResolve);
    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(g_device->CreateBuffer(&desc, nullptr, &g_shadow_buffer))) return;
  }
  sr::InternalScope internal;
  g_immediate->UpdateSubresource(g_shadow_buffer.Get(), 0, nullptr, corrected.data(), 0, 0);
  g_immediate->PSSetConstantBuffers(0, 1, g_shadow_buffer.GetAddressOf());
  g_shadow_restore = std::move(native);
  ++g_shadow_fixed[eye];
}

void tap_target(Tap& tap) {
  ComPtr<ID3D11RenderTargetView> view;
  g_immediate->OMGetRenderTargets(1, &view, nullptr);
  if (!view) return;
  D3D11_RENDER_TARGET_VIEW_DESC view_desc{};
  view->GetDesc(&view_desc);
  if (view_desc.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || view_desc.Format != tap.format ||
      view_desc.Texture2D.MipSlice)
    return;
  ComPtr<ID3D11Resource> target;
  ComPtr<ID3D11Texture2D> texture;
  view->GetResource(&target);
  if (FAILED(target.As(&texture))) return;
  D3D11_TEXTURE2D_DESC desc{};
  texture->GetDesc(&desc);
  if (desc.Format != tap.format || desc.Width != g_width || desc.Height != g_height ||
      desc.SampleDesc.Count != 1 || desc.ArraySize != 1 || desc.MipLevels != 1)
    return;
  if (!tap.staging) {
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    if (FAILED(g_device->CreateTexture2D(&desc, nullptr, &tap.staging))) return;
  }
  g_immediate->CopyResource(tap.staging.Get(), texture.Get());
  tap.saved[aco::g_rec_replaying != 0] = true;
}

unsigned save_taps(const std::wstring& stem, unsigned eye) {
  unsigned files = 0;
  for (auto& tap : g_taps) {
    if (!tap.saved[eye] || !tap.staging) continue;
    auto path = stem + (eye ? L"-right-" : L"-left-") + tap.label + L".raw";
    FILE* out = _wfopen(path.c_str(), L"wb");
    if (!out) continue;
    D3D11_MAPPED_SUBRESOURCE mapped{};
    bool written = SUCCEEDED(g_immediate->Map(tap.staging.Get(), 0, D3D11_MAP_READ, 0, &mapped));
    if (written) {
      const size_t row_bytes = size_t(g_width) * tap.bytes_per_pixel;
      const auto* row = static_cast<const uint8_t*>(mapped.pData);
      for (unsigned y = 0; y < g_height && written; ++y, row += mapped.RowPitch)
        written = fwrite(row, row_bytes, 1, out) == 1;
      g_immediate->Unmap(tap.staging.Get(), 0);
    }
    files += fclose(out) == 0 && written;
  }
  return files;
}

void reset_taps() {
  for (auto& tap : g_taps) {
    tap.staging.Reset();
    tap.saved = {};
  }
}

// A full-screen copy of two native-sized eye textures into the existing display-sized back buffer.
// Each output pixel is the average of two adjacent source pixels in the chosen eye.
constexpr char kPackVertex[] = R"(
float4 main(uint vertex : SV_VertexID) : SV_Position {
  return float4(vertex == 2 ? 3 : -1, vertex == 1 ? 3 : -1, 0, 1);
}
)";
constexpr char kPackPixel[] = R"(
Texture2D<float4> leftEye : register(t0);
Texture2D<float4> rightEye : register(t1);
float4 main(float4 pos : SV_Position) : SV_Target {
  uint w, h;
  leftEye.GetDimensions(w, h);
  uint2 p = uint2(pos.xy);
  bool right = p.x >= w / 2;
  p.x = (p.x % (w / 2)) * 2;
  int3 a = int3(p, 0), b = a + int3(1, 0, 0);
  return right ? 0.5 * (rightEye.Load(a) + rightEye.Load(b))
               : 0.5 * (leftEye.Load(a) + leftEye.Load(b));
}
)";
ComPtr<ID3D11VertexShader> g_pack_vertex;
ComPtr<ID3D11PixelShader> g_pack_pixel;
ComPtr<ID3D11RasterizerState> g_pack_rasterizer;

bool init_pack() {
  if (g_pack_vertex && g_pack_pixel && g_pack_rasterizer) return true;
  D3D11_RASTERIZER_DESC rasterizer{};
  rasterizer.FillMode = D3D11_FILL_SOLID;
  rasterizer.CullMode = D3D11_CULL_NONE;
  rasterizer.DepthClipEnable = TRUE;
  ComPtr<ID3DBlob> vs, ps;
  vs.Attach(aco::kernels::compile_code(kPackVertex, sizeof(kPackVertex) - 1, "anvil11_sbs_vs.hlsl", "vs_5_0"));
  ps.Attach(aco::kernels::compile_code(kPackPixel, sizeof(kPackPixel) - 1, "anvil11_sbs_ps.hlsl", "ps_5_0"));
  return vs && ps &&
         SUCCEEDED(g_device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &g_pack_vertex)) &&
         SUCCEEDED(g_device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &g_pack_pixel)) &&
         SUCCEEDED(g_device->CreateRasterizerState(&rasterizer, &g_pack_rasterizer));
}

bool qualified(ID3D11Resource* resource) {
  if (!g_active || sr::t_internal || aco::g_rec_replaying || !resource) return false;
  D3D11_RESOURCE_DIMENSION type;
  resource->GetType(&type);
  if (type != D3D11_RESOURCE_DIMENSION_BUFFER) return false;
  D3D11_BUFFER_DESC desc{};
  static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
  return desc.ByteWidth == profile().cam.bytes && (desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER);
}

void prune_camera_records() {
  std::erase_if(g_shadows, [](const auto& item) {
    return item.second.context.expired() || item.second.resource.expired();
  });
  std::erase_if(g_deferred, [](const auto& item) { return item.second.identity.expired(); });
  g_copies.prune();
  prune_shadow_uploads();
}

Shadow* camera_shadow(ID3D11DeviceContext* context, ID3D11Resource* resource, bool create) {
  const auto key = std::pair{context, resource};
  if (auto it = g_shadows.find(key); it != g_shadows.end()) {
    if (!it->second.context.expired() && !it->second.resource.expired()) return &it->second;
    g_shadows.erase(it);
  }
  if (!create) return nullptr;
  if (g_shadows.size() >= kMaxCameraShadows) prune_camera_records();
  if (g_shadows.size() >= kMaxCameraShadows) {
    g_tracking_failed = true;
    return nullptr;
  }
  const auto context_id = lifetime::identify(context, kContextKey);
  const auto resource_id = lifetime::identify(resource, kResourceKey);
  if (!context_id || !resource_id) {
    g_tracking_failed = true;
    return nullptr;
  }
  auto& shadow = g_shadows[key];
  shadow.context = context_id;
  shadow.resource = resource_id;
  return &shadow;
}

Deferred* deferred_state(ID3D11DeviceContext* context, bool create) {
  if (auto it = g_deferred.find(context); it != g_deferred.end()) {
    if (!it->second.identity.expired()) return &it->second;
    g_deferred.erase(it);
  }
  if (!create) return nullptr;
  if (g_deferred.size() >= kMaxDeferredContexts) prune_camera_records();
  if (g_deferred.size() >= kMaxDeferredContexts) {
    g_tracking_failed = true;
    return nullptr;
  }
  const auto id = lifetime::identify(context, kContextKey);
  if (!id) {
    g_tracking_failed = true;
    return nullptr;
  }
  auto& state = g_deferred[context];
  state.identity = id;
  return &state;
}

bool project(Binding& binding) {
  if (binding.untracked) return false;
  if (binding.generation == g_generation) return binding.projected;
  binding.generation = g_generation;
  const unsigned bytes = profile().cam.bytes;
  Camera left{};
  std::memcpy(left.data(), binding.native.data(), bytes);
  auto right = left;
  binding.projected = false;
  if (!stereo_camera::reproject(left, bytes, g_width, g_height, -g_half_separation, g_convergence) ||
      !stereo_camera::reproject(right, bytes, g_width, g_height, g_half_separation, g_convergence))
    return false;
  // Both uploads are observed after SR's mono Vert+ transform. Apply the eye offset to these
  // exact widened matrices, without reapplying the scale. Reject a list from a different view.
  if (binding.projection_zoom != g_projection_zoom &&
      (g_projection_zoom != 1.0f || binding.projection_zoom != 0.0f)) {
    g_projection_mismatch = true;
    return false;
  }
  binding.left = binding.native;
  binding.right = binding.native;
  std::memcpy(binding.left.data(), left.data(), bytes);
  std::memcpy(binding.right.data(), right.data(), bytes);
  binding.projected = true;
  return true;
}

bool stage_camera(ID3D11Resource* source, Shadow& shadow) {
  if (stereo_camera::flat_camera(shadow.camera, profile().cam.bytes)) return false;
  if (!g_copies.has_room(kMaxCameraCopies)) {
    g_tracking_failed = true;
    return false;
  }
  auto binding = std::make_shared<Binding>();
  binding->source = shadow.resource;
  binding->source_key = source;
  binding->projection_zoom = shadow.projection_zoom;
  binding->native = {};
  std::memcpy(binding->native.data(), shadow.camera.data(), profile().cam.bytes);
  if (!project(*binding)) return false;
  D3D11_BUFFER_DESC desc{};
  desc.ByteWidth = sizeof(Constants);
  desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  const D3D11_SUBRESOURCE_DATA initial{binding->native.data(), 0, 0};
  if (FAILED(g_device->CreateBuffer(&desc, &initial, &binding->copy))) {
    g_tracking_failed = true;
    return false;
  }
  g_copies.insert(binding->copy.Get(), binding);
  ++g_camera_copies_created;
  shadow.binding = std::move(binding);
  return true;
}

void native(const Binding& binding) {
  g_immediate->UpdateSubresource(binding.copy.Get(), 0, nullptr, binding.native.data(), 0, 0);
}

bool upload_binding(Binding& binding, bool right, bool reconstruct, ID3D11CommandList* depth_list = nullptr,
                    bool supplies_depth = false, bool exact_depth = false) {
  if (!project(binding)) {
    native(binding);
    return false;
  }
  const auto& projected = right ? binding.right : binding.left;
  auto constants = projected;
  const bool qualified = !reconstruct || sr::eye_camera(unsigned(right), constants.data(), profile().cam.bytes,
                                                         supplies_depth, depth_list);
  if (!reconstruct && supplies_depth && exact_depth && sr::native_fg_stereo())
    sr::eye_camera(unsigned(right), constants.data(), profile().cam.bytes, true, depth_list);
  if (g_fix_shadow && supplies_depth && qualified) {
    auto& depth = g_shadow_camera[unsigned(right)];
    std::memcpy(depth.native.data(), binding.native.data(), sizeof(Camera));
    const unsigned row = profile().cam.proj * 4;
    // Reprojection already applied the eye shift. P's clip-W row has a Z coefficient of -1,
    // so the difference in each projected Z coefficient measures only the submitted SR jitter.
    depth.jitter_x = projected[row + 2] - constants[row + 2];
    depth.jitter_y = projected[row + 6] - constants[row + 6];
    depth.valid = true;
  }
  g_immediate->UpdateSubresource(binding.copy.Get(), 0, nullptr, constants.data(), 0, 0);
  return qualified || !supplies_depth;
}

bool upload(const Bindings& bindings, bool right, bool reconstruct, ID3D11CommandList* depth_list = nullptr,
            const Binding* depth_camera = nullptr, bool exact_depth = false) {
  sr::InternalScope internal;
  bool projected = false;
  for (const auto& binding : bindings) {
    const bool supplies_depth = binding.get() == depth_camera;
    projected |= upload_binding(*binding, right, reconstruct, supplies_depth ? depth_list : nullptr, supplies_depth,
                                exact_depth);
  }
  return projected;
}

void restore_unpublished() {
  if (g_unpublished.empty()) return;
  sr::InternalScope internal;
  for (auto& binding : g_unpublished) native(*binding);
  g_unpublished.clear();
}

Slots bound_slots(ID3D11DeviceContext* context) {
  Slots slots{};
  if (g_copies.empty()) return slots;
  using Getter = void (ID3D11DeviceContext::*)(UINT, UINT, ID3D11Buffer**);
  static const Getter getters[]{&ID3D11DeviceContext::VSGetConstantBuffers,
                                &ID3D11DeviceContext::PSGetConstantBuffers,
                                &ID3D11DeviceContext::CSGetConstantBuffers};
  for (unsigned i = 0; i < slots.size(); ++i) {
    ComPtr<ID3D11Buffer> buffer;
    (context->*getters[i])(2, 1, buffer.GetAddressOf());
    slots[i] = g_copies.find(buffer.Get());
  }
  return slots;
}

// The recorder starts from a clean D3D state; retain only the camera slots inherited by this frame.
void seed_immediate_replay() {
  sr::InternalScope internal;
  using Setter = void (ID3D11DeviceContext1::*)(UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*);
  static const Setter setters[]{&ID3D11DeviceContext1::VSSetConstantBuffers1,
                                &ID3D11DeviceContext1::PSSetConstantBuffers1,
                                &ID3D11DeviceContext1::CSSetConstantBuffers1};
  for (unsigned i = 0; i < g_immediate_initial.size(); ++i) {
    const auto& binding = g_immediate_initial[i];
    if (!binding) continue;
    if (std::find(g_immediate_bindings.begin(), g_immediate_bindings.end(), binding) == g_immediate_bindings.end() &&
        std::find(g_immediate_initial.begin(), g_immediate_initial.begin() + i, binding) == g_immediate_initial.begin() + i)
      upload_binding(*binding, true, g_reconstruct);
    ID3D11Buffer* buffer = binding->copy.Get();
    const UINT first = 0, count = sizeof(Constants) / 16;
    (g_immediate1.Get()->*setters[i])(2, 1, &buffer, &first, &count);
  }
}

// Native command lists already being built can outlive the capture. Their redirected buffers
// receive the original bytes before the lab mode releases its references.
void stop(const std::string& result) {
  // SR holds its state lock when it restores the immediate UI camera.
  if (g_reconstruct) sr::set_stereo_active(false);
  sr::set_native_fg_stereo(false);
  const std::lock_guard lk(g_mutex);
  g_active = false;
  g_hdr_native = false;
  if (g_continuous && g_snapshot.load() == Snapshot::pending) {
    g_snapshot_receipt = result;
    g_snapshot.store(Snapshot::failed);
  }
  g_continuous = false;
  reset_taps();
  sr::InternalScope internal;
  reset_shadow_frame();
  g_shadow_uploads.clear();
  if (g_shadow_restore) {
    g_immediate->PSSetConstantBuffers(0, 1, g_shadow_restore.GetAddressOf());
    g_shadow_restore.Reset();
  }
  g_shadow_buffer.Reset();
  g_copies.for_each_live(native);
  g_shadows.clear();
  g_deferred.clear();
  g_unpublished.clear();
  g_immediate_bindings.clear();
  g_immediate_initial = {};
  g_hud_cameras = {};
  ++g_generation;
  g_tracking_failed = false;
  g_projection_mismatch = false;
  prune_camera_records();
  g_status = result;
  ACO_LOG("stereo: %s", g_status.c_str());
}

// Cache only private eye surfaces. DXGI must be able to resize as soon as this Present returns.
struct EyeSurfaces {
  ComPtr<ID3D11Texture2D> left, right, readback;
  ComPtr<ID3D11ShaderResourceView> left_view, right_view;
  UINT width = 0, height = 0;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;

  bool ensure(const D3D11_TEXTURE2D_DESC& desc, bool pack, bool read) {
    if (width != desc.Width || height != desc.Height || format != desc.Format) {
      *this = {};
      width = desc.Width;
      height = desc.Height;
      format = desc.Format;
    }
    auto copy = desc;
    copy.Usage = D3D11_USAGE_DEFAULT;
    copy.CPUAccessFlags = copy.MiscFlags = 0;
    copy.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (!left && FAILED(g_device->CreateTexture2D(&copy, nullptr, &left))) return false;
    if (pack) {
      if (!right && FAILED(g_device->CreateTexture2D(&copy, nullptr, &right))) return false;
      if (!left_view && FAILED(g_device->CreateShaderResourceView(left.Get(), nullptr, &left_view))) return false;
      if (!right_view && FAILED(g_device->CreateShaderResourceView(right.Get(), nullptr, &right_view))) return false;
    }
    if (!read || readback) return true;
    copy.Usage = D3D11_USAGE_STAGING;
    copy.BindFlags = 0;
    copy.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    return SUCCEEDED(g_device->CreateTexture2D(&copy, nullptr, &readback));
  }
} g_eye_surfaces;

struct PresentedEyes {
  IDXGISwapChain* chain = nullptr;
  ComPtr<ID3D11Texture2D> left, right;
  D3D11_TEXTURE2D_DESC target{};
  stereo_display::Layout layout = stereo_display::Layout::mono;
  bool swapped = false;
};
thread_local PresentedEyes g_presented_eyes;

struct Frame {
  ComPtr<ID3D11Texture2D> source, output;
  ComPtr<ID3D11RenderTargetView> target;
  stereo_display::Layout layout = stereo_display::Layout::hsbs;
  D3D11_TEXTURE2D_DESC output_desc{};
  D3D11_TEXTURE2D_DESC desc{};
  bool open(IDXGISwapChain* chain, bool pack, bool read) {
    output = sr::present_target(chain);
    if (!output) return false;
    if (sr::full_stream_target(chain, source.GetAddressOf())) {
      if (pack && !sr::full_stream_visible(chain)) return false;
      layout = stereo_display::Layout::sbs;
    } else {
      source = output;
    }
    source->GetDesc(&desc);
    output->GetDesc(&output_desc);
    if (output_desc.Width != desc.Width * (layout == stereo_display::Layout::sbs ? 2u : 1u) ||
        output_desc.Height != desc.Height || output_desc.Format != desc.Format) return false;
    if (desc.SampleDesc.Count != 1 || desc.ArraySize != 1 || desc.MipLevels != 1 ||
        desc.Width < 256 || desc.Width > 7680 || desc.Height < 144 || desc.Height > 4320 ||
        (desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM && desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM))
      return false;
    if (pack && layout == stereo_display::Layout::hsbs &&
        ((desc.Width & 1) || !init_pack() || FAILED(g_device->CreateRenderTargetView(output.Get(), nullptr, &target))))
      return false;
    return g_eye_surfaces.ensure(desc, pack, read);
  }
  void pack(ID3D11ShaderResourceView* left, ID3D11ShaderResourceView* right, bool swapped) const {
    sr::InternalScope internal;
    if (layout == stereo_display::Layout::sbs) {
      ComPtr<ID3D11Resource> l, r;
      left->GetResource(&l);
      right->GetResource(&r);
      copy_full_pair(g_immediate, output.Get(), output_desc.Width / 2, l.Get(), r.Get(), swapped);
      return;
    }
    if (swapped) std::swap(left, right);
    g_immediate->ClearState();
    g_immediate->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
    D3D11_VIEWPORT viewport{0, 0, float(desc.Width), float(desc.Height), 0, 1};
    g_immediate->RSSetViewports(1, &viewport);
    g_immediate->RSSetState(g_pack_rasterizer.Get());
    g_immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_immediate->VSSetShader(g_pack_vertex.Get(), nullptr, 0);
    g_immediate->PSSetShader(g_pack_pixel.Get(), nullptr, 0);
    ID3D11ShaderResourceView* eyes[] = {left, right};
    g_immediate->PSSetShaderResources(0, 2, eyes);
    g_immediate->Draw(3, 0);
    g_immediate->ClearState();
  }
  std::vector<uint8_t> pixels(ID3D11Texture2D* texture) const {
    D3D11_TEXTURE2D_DESC read{};
    texture->GetDesc(&read);
    ComPtr<ID3D11Texture2D> staging = g_eye_surfaces.readback;
    if (read.Width != desc.Width) {
      read.Usage = D3D11_USAGE_STAGING;
      read.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      read.BindFlags = read.MiscFlags = 0;
      staging.Reset();
      if (FAILED(g_device->CreateTexture2D(&read, nullptr, &staging))) return {};
    }
    const size_t row = size_t(read.Width) * 4;
    std::vector<uint8_t> pixels(row * read.Height);
    g_immediate->CopyResource(staging.Get(), texture);
    D3D11_MAPPED_SUBRESOURCE map{};
    if (FAILED(g_immediate->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map))) return {};
    for (UINT y = 0; y < read.Height; ++y)
      memcpy(pixels.data() + y * row, static_cast<const uint8_t*>(map.pData) + size_t(y) * map.RowPitch, row);
    g_immediate->Unmap(staging.Get(), 0);
    return pixels;
  }
  bool save(const std::wstring& path, std::vector<uint8_t>& pixels) const {
    if (pixels.empty()) return false;
    if (desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM)
      for (size_t i = 0; i < pixels.size(); i += 4) std::swap(pixels[i], pixels[i + 2]);
    FILE* out = _wfopen(path.c_str(), L"wb");
    if (!out) return false;
    BITMAPFILEHEADER header{};
    header.bfType = 0x4d42;
    header.bfOffBits = sizeof(header) + sizeof(BITMAPINFOHEADER);
    header.bfSize = header.bfOffBits + DWORD(pixels.size());
    BITMAPINFOHEADER info{};
    info.biSize = sizeof(info);
    info.biWidth = LONG(pixels.size() / (size_t(desc.Height) * 4));
    info.biHeight = -LONG(desc.Height);
    info.biPlanes = 1;
    info.biBitCount = 32;
    info.biCompression = BI_RGB;
    const bool written = fwrite(&header, sizeof(header), 1, out) == 1 &&
                         fwrite(&info, sizeof(info), 1, out) == 1 &&
                         fwrite(pixels.data(), 1, pixels.size(), out) == pixels.size();
    return fclose(out) == 0 && written;
  }
};

// DXVK's SwapDeviceContextState doesn't take the context's multithread lock (its other methods do), and the
// present thread copies on this context. Held for the call alone: the right eye's frame in between takes
// milliseconds, and the present thread's copies don't depend on what is bound.
struct SwapLock {
  ComPtr<ID3D10Multithread> threads;
  SwapLock() {
    if (SUCCEEDED(g_immediate->QueryInterface(IID_PPV_ARGS(&threads)))) threads->Enter();
  }
  ~SwapLock() {
    if (threads) threads->Leave();
  }
  SwapLock(const SwapLock&) = delete;
  SwapLock& operator=(const SwapLock&) = delete;
};

// Keep the frame's final immediate bindings and restore them before returning to the game.
class ReplayState {
 public:
  ReplayState() {
    sr::InternalScope internal;
    const SwapLock lock;
    g_immediate1->SwapDeviceContextState(g_scratch.Get(), &native_);
  }
  ~ReplayState() { restore(); }
  bool valid() const { return bool(native_); }
  void restore() {
    if (!native_) return;
    sr::InternalScope internal;
    const SwapLock lock;
    g_immediate1->SwapDeviceContextState(native_.Get(), nullptr);
    native_.Reset();
  }
 private:
  ComPtr<ID3DDeviceContextState> native_;
};

void prepare_right_replay() {
  g_last_lists = 0;
  g_executed = 0;
  g_scene_passes = 0;
  const std::lock_guard lk(g_mutex);
  upload(g_immediate_bindings, true, g_reconstruct);
  seed_immediate_replay();
}

bool complete_native_scene() {
  return !g_tracking_failed && !g_projection_mismatch && g_executed >= 5 &&
         (g_scene_passes & kScenePasses) == kScenePasses && (!g_half_separation || g_last_lists);
}

std::string capture_hdr_native(IDXGISwapChain* chain, const aco::RecFrame* recording, bool& image_ready) {
  struct RightReplay {
    const aco::RecFrame* recording;
    bool native_left;
  } capture{recording, complete_native_scene()};
  const auto replay = [](void* opaque) {
    const auto& capture = *static_cast<RightReplay*>(opaque);
    if (!capture.native_left) return false;
    ReplayState state;
    if (!state.valid()) return false;
    sr::EyeScope eye(1);
    prepare_right_replay();
    sr::InternalScope internal;
    aco::rec_replay(capture.recording, g_immediate);
    return complete_native_scene();
  };
  hdr::NativeEyePair pair;
  if (!hdr::replay_native_eyes(chain, aco::rec_frame_serial(recording), replay, &capture, pair))
    return R"({"state":"failed","reason":"native HDR replay lacked a current signed graph or camera witness"})";
  if (g_continuous) {
    if (!hdr::pack_native_eyes(chain, pair, config().swap_eyes))
      return R"({"state":"failed","reason":"native HDR carrier or paired eye receipt changed"})";
    image_ready = true;
    return pair.content == hdr::StereoContent::world ? R"({"state":"packed","hdr":"world"})"
                                                    : R"({"state":"packed","hdr":"movie_paper_white"})";
  }
  if (!hdr::dump_native_eyes(chain, pair))
    return R"({"state":"failed","reason":"private HDR eye readback failed"})";
  const bool world = pair.content == hdr::StereoContent::world;
  return "{\"state\":\"saved\",\"carrier\":\"mono\",\"private_eyes\":" + std::to_string(world ? 2 : 1) +
         ",\"path\":\"" + (world ? "world" : "movie_paper_white") +
         "\",\"generation\":" + std::to_string(pair.stamp.carrier.generation) +
         ",\"frame\":" + std::to_string(pair.stamp.carrier.frame) +
         ",\"render_serial\":" + std::to_string(pair.stamp.render_serial) +
         ",\"camera_lists\":" + std::to_string(world ? g_last_lists : 0) + "}";
}

std::string capture(IDXGISwapChain* chain, const aco::RecFrame* recording, bool& image_ready) {
  if (g_hdr_native) return capture_hdr_native(chain, recording, image_ready);
  if (g_tracking_failed)
    return R"({"state":"failed","reason":"unable to track camera resource lifetime"})";
  if (g_projection_mismatch)
    return R"({"state":"failed","reason":"recorded world camera uses a different display projection"})";
  Frame frame;
  const bool pack = g_continuous || g_pack_remaining > 0;
  const bool snapshot = g_continuous && g_snapshot.load() == Snapshot::pending;
  if (!frame.open(chain, pack, snapshot || (!g_continuous && (!pack || g_pack_remaining == 1))) ||
      frame.desc.Width != g_display_width || frame.desc.Height != g_display_height)
    return R"({"state":"failed","reason":"back buffer changed"})";
  if (g_executed < 5 || (g_scene_passes & kScenePasses) != kScenePasses)
    return R"({"state":"failed","reason":"no complete recorded world frame"})";
  if ((g_half_separation || g_reconstruct) && !g_last_lists)
    return R"({"state":"failed","reason":"no qualified deferred camera bindings"})";
  bool left_dlss = false;
  ComPtr<ID3D11Texture2D> left_color;
  if (g_reconstruct) {
    sr::EyeScope eye(0);
    if (!sr::finish_eye(chain, left_color.GetAddressOf()))
      return R"({"state":"failed","reason":"left eye output was not completed")" +
             std::string(",\"sr_receipt\":") + sr::stereo_receipt_json() + "}";
    image_ready = true;
    left_dlss = true;
  } else {
    left_color = frame.source;
  }
  g_immediate->CopyResource(g_eye_surfaces.left.Get(), left_color.Get());
  auto left = pack ? std::vector<uint8_t>{} : frame.pixels(left_color.Get());
  const auto stem = pack ? std::wstring{} : aco::out_dir() + L"\\stereo-" + std::to_wstring(g_number + 1);
  unsigned taps = g_tapping ? save_taps(stem, 0) : 0;
  ReplayState state;
  bool right_dlss = false;
  ComPtr<ID3D11Texture2D> right_color;
  {
    sr::EyeScope eye(1);
    prepare_right_replay();
    if (g_reconstruct) {
      aco::rec_replay(recording, g_immediate);
      right_dlss = sr::finish_eye(chain, right_color.GetAddressOf());
    } else {
      sr::InternalScope internal;
      aco::rec_replay(recording, g_immediate);
      right_color = frame.source;
    }
  }
  const auto dlss = [&] { return ",\"dlss_eyes\":[" + std::string(left_dlss ? "true" : "false") + "," +
                           (right_dlss ? "true" : "false") + "]" +
                           (g_reconstruct ? ",\"sr_receipt\":" + sr::stereo_receipt_json() : ""); };
  if (g_projection_mismatch) {
    state.restore();
    g_immediate->CopyResource(frame.source.Get(), g_eye_surfaces.left.Get());
    return R"({"state":"failed","reason":"replayed world camera uses a different display projection"})";
  }
  if (g_reconstruct && !right_dlss) {
    state.restore();
    g_immediate->CopyResource(frame.source.Get(), g_eye_surfaces.left.Get());
    return R"({"state":"failed","reason":"right eye output was not completed")" + dlss() + "}";
  }
  if (g_reconstruct && !sr::stereo_frame_placement_matches()) {
    state.restore();
    g_immediate->CopyResource(frame.source.Get(), g_eye_surfaces.left.Get());
    return R"({"state":"failed","reason":"eyes were placed in different screen areas")" + dlss() + "}";
  }
  const bool got_world = g_executed >= 5 && (g_scene_passes & kScenePasses) == kScenePasses;
  const bool got_camera = (!g_half_separation && !g_reconstruct) || g_last_lists != 0;
  if (pack && got_world && got_camera) {
    g_immediate->CopyResource(g_eye_surfaces.right.Get(), right_color.Get());
    const bool swapped = config().swap_eyes;
    frame.pack(g_eye_surfaces.left_view.Get(), g_eye_surfaces.right_view.Get(), swapped);
    if (FAILED(g_device->GetDeviceRemovedReason()))
      return R"({"state":"failed","reason":"device removed during packing"})";
    g_presented_eyes = {chain, g_eye_surfaces.left, g_eye_surfaces.right, frame.output_desc, frame.layout, swapped};
    stereo_display::packed(chain, frame.layout, g_eye_surfaces.left.Get(), g_eye_surfaces.right.Get(), frame.output.Get());
    image_ready = true;
    ++g_packed;
    if (g_continuous && !snapshot) return R"({"state":"packed"})";
    if (!g_continuous) --g_pack_remaining;
    bool saved = false;
    if (snapshot || !g_pack_remaining) {
      const auto stem = aco::out_dir() + L"\\stereo-packed";
      auto native_left = frame.pixels(g_eye_surfaces.left.Get());
      auto native_right = frame.pixels(g_eye_surfaces.right.Get());
      auto output = frame.pixels(frame.output.Get());
      saved = frame.save(stem + L"-left.bmp", native_left) && frame.save(stem + L"-right.bmp", native_right) &&
              frame.save(stem + L".bmp", output);
    }
    auto receipt = "{\"state\":\"packed\",\"frames\":" + std::to_string(g_packed) +
           ",\"layout\":\"" + (frame.layout == stereo_display::Layout::sbs ? "sbs" : "hsbs") +
           "\",\"swapped\":" + (swapped ? "true" : "false") +
           ",\"remaining\":" + std::to_string(g_pack_remaining) + ",\"camera_lists\":" +
           std::to_string(g_last_lists) + ",\"shadow_fixed_left\":" + std::to_string(g_shadow_fixed[0]) +
           ",\"shadow_fixed_right\":" + std::to_string(g_shadow_fixed[1]) + ",\"saved\":" + (saved ? "true" : "false") +
           ",\"render\":[" + std::to_string(g_width) + "," + std::to_string(g_height) + "]" +
           ",\"projection_zoom\":" + std::to_string(g_projection_zoom) +
           ",\"display\":[" + std::to_string(g_display_width) + "," + std::to_string(g_display_height) + "]" + dlss() + "}";
    if (snapshot) {
      const std::lock_guard lk(g_mutex);
      g_snapshot_receipt = receipt;
      g_snapshot.store(saved ? Snapshot::saved : Snapshot::failed);
    }
    return receipt;
  }
  if (pack) {
    state.restore();
    g_immediate->CopyResource(frame.source.Get(), g_eye_surfaces.left.Get());
    return R"({"state":"failed","reason":"unable to replay world and camera"})";
  }
  auto right = frame.pixels(right_color.Get());
  if (g_tapping) taps += save_taps(stem, 1);
  state.restore();
  g_immediate->CopyResource(frame.source.Get(), g_eye_surfaces.left.Get());
  if (left.empty() || right.size() != left.size())
    return R"({"state":"failed","reason":"readback"})";
  if (!got_world)
    return R"({"state":"failed","reason":"world frame did not replay"})";
  if (!got_camera)
    return R"({"state":"failed","reason":"no deferred stereo camera on replay"})";

  unsigned changed = 0, maximum = 0;
  double sum = 0;
  for (size_t i = 0; i < left.size(); i += 4) {
    unsigned pixel = 0;
    for (size_t c = 0; c < 3; ++c) {
      const unsigned delta = unsigned(std::abs(int(left[i + c]) - int(right[i + c])));
      pixel = std::max(pixel, delta);
      sum += delta;
    }
    changed += pixel != 0;
    maximum = std::max(maximum, pixel);
  }
  ++g_number;
  if (!frame.save(stem + L"-left.bmp", left) || !frame.save(stem + L"-right.bmp", right))
    return R"({"state":"failed","reason":"write"})";
  return "{\"state\":\"captured\",\"capture\":" + std::to_string(g_number) +
         ",\"width\":" + std::to_string(frame.desc.Width) + ",\"height\":" + std::to_string(frame.desc.Height) +
         ",\"render\":[" + std::to_string(g_width) + "," + std::to_string(g_height) + "]" +
         ",\"projection_zoom\":" + std::to_string(g_projection_zoom) +
         ",\"stage_files\":" + std::to_string(taps) + ",\"shadow_candidates\":" + std::to_string(g_shadow_draws.size()) +
         ",\"shadow_fixed_left\":" + std::to_string(g_shadow_fixed[0]) +
         ",\"shadow_fixed_right\":" + std::to_string(g_shadow_fixed[1]) + ",\"commands\":" + std::to_string(aco::rec_frame_size(recording)) +
         ",\"camera_lists\":" + std::to_string(g_last_lists) + ",\"changed_pixels\":" + std::to_string(changed) +
         ",\"max_rgb_delta\":" + std::to_string(maximum) + ",\"mean_rgb_delta\":" + std::to_string(sum / (left.size() * 0.75)) + dlss() + "}";
}

std::string command(const std::vector<std::string>& args, bool& ok) {
  const std::lock_guard lk(g_mutex);
  if (args.size() == 1 && args[0] == "resources") {
    prune_camera_records();
    return "{\"generation\":" + std::to_string(g_generation) +
           ",\"camera_copies_created\":" + std::to_string(g_camera_copies_created) +
           ",\"live_camera_copies\":" + std::to_string(g_copies.size()) +
           ",\"live_list_entries\":" + std::to_string(g_list_entries.load(std::memory_order_relaxed)) +
           ",\"camera_sources\":" + std::to_string(g_shadows.size()) +
           ",\"deferred_contexts\":" + std::to_string(g_deferred.size()) + "}";
  }
  if (args.empty()) {
    if (g_continuous && g_packed.load())
      return "{\"state\":\"presenting\",\"frames\":" + std::to_string(g_packed.load()) + "}";
    return g_status;
  }
  if (args[0] == "snapshot" && (args.size() == 1 || (args.size() == 2 && args[1] == "status"))) {
    if (args.size() == 1) g_snapshot.store(Snapshot::pending);
    switch (g_snapshot.load()) {
      case Snapshot::pending: return R"({"state":"pending"})";
      case Snapshot::saved: return "{\"state\":\"saved\",\"receipt\":" + g_snapshot_receipt + "}";
      case Snapshot::failed: return "{\"state\":\"failed\",\"receipt\":" + g_snapshot_receipt + "}";
      default: return R"({"state":"idle"})";
    }
  }
  const bool gaslight = profile().cam.bytes == sizeof(Camera);
  const bool shadow_control = gaslight && args.size() == 2 &&
                              (args[0] == "dlss-shadow" || args[0] == "dlss-shadow-off");
  const bool reconstruct = shadow_control || ((args.size() == 2 || args.size() == 3) && args[0] == "dlss");
  const bool pack = args.size() == 3 && (args[0] == "show" || reconstruct);
  const bool fix_native_shadow = args.size() == 2 && args[0] == "trace-shadow" && gaslight;
  const bool tapping = shadow_control || fix_native_shadow || (args.size() == 2 && args[0] == "trace" && gaslight);
  const bool hdr_native = args.size() == 2 && args[0] == "hdr-native";
  if (hdr_native && !hdr::native_eyes_configured())
    return aco::lab_error(ok, "native HDR eye capture requires the mono HDR and native_eyes_probe lab options");
  if (!pack && !tapping && !reconstruct && !hdr_native && (args.size() != 2 || args[0] != "capture"))
    return aco::lab_error(ok, "usage: stereo capture SEPARATION_MM | stereo show SEPARATION_MM FRAMES | "
                         "stereo trace SEPARATION_MM | stereo trace-shadow SEPARATION_MM (Gaslight) | "
                         "stereo dlss SEPARATION_MM [FRAMES] | stereo dlss-shadow SEPARATION_MM | "
                         "stereo dlss-shadow-off SEPARATION_MM (Gaslight) | stereo resources | stereo snapshot [status] | "
                         "stereo hdr-native SEPARATION_MM");
  char* end = nullptr;
  const float separation = std::strtof(args[1].c_str(), &end);
  if (end == args[1].c_str() || *end || !std::isfinite(separation) || separation < 0 || separation > 100)
    return aco::lab_error(ok, "expected a separation from 0 to 100 mm");
  unsigned frames = 0;
  if (pack) {
    const long count = std::strtol(args[2].c_str(), &end, 10);
    if (end == args[2].c_str() || *end || count < 1 || count > 60 || (!reconstruct && separation == 0))
      return aco::lab_error(ok, "expected nonzero separation and 1 to 60 frames");
    frames = unsigned(count);
  }
  if (g_active || g_requested || g_continuous) return aco::lab_error(ok, "stereo capture already active");
  g_half_separation = separation / 2000;
  g_reconstruct = reconstruct;
  g_hdr_native = hdr_native;
  if (hdr_native) g_convergence = config().convergence_m;
  g_tapping = tapping;
  g_fix_shadow = gaslight && (fix_native_shadow || pack || (reconstruct && args[0] != "dlss-shadow-off"));
  g_pack_remaining = frames;
  g_packed = 0;
  g_requested = true;
  return g_status = R"({"state":"armed"})";
}

bool qualified_frame(IDXGISwapChain* chain, sr::StereoExtent* size) {
  const auto* game = profile().game;
  if (!game || !game->native_aa_off || !game->native_aa_off()) return false;
  if (g_hdr_native) {
    hdr::Extent eye;
    if (!sr::stereo_native_frame() || !hdr::native_eye_extent(chain, eye)) return false;
    *size = {eye.width, eye.height, eye.width, eye.height, sr::stereo_projection_zoom()};
    return true;
  }
  if (g_reconstruct) return sr::stereo_extent(chain, size);
  DXGI_SWAP_CHAIN_DESC desc{};
  if (!sr::stereo_native_frame() || FAILED(chain->GetDesc(&desc))) return false;
  const auto w = desc.BufferDesc.Width, h = desc.BufferDesc.Height;
  *size = {w, h, w, h, sr::stereo_projection_zoom()};
  return w && h;
}

bool gaslight_ui_draw(ID3D11DeviceContext* context) {
  ComPtr<ID3D11VertexShader> vs;
  ComPtr<ID3D11PixelShader> ps;
  context->VSGetShader(vs.GetAddressOf(), nullptr, nullptr);
  context->PSGetShader(ps.GetAddressOf(), nullptr, nullptr);
  const auto vs_hash = trace::shader_hash(vs.Get()), ps_hash = trace::shader_hash(ps.Get());
  if (!std::ranges::any_of(ui_draw::gaslight, [&](auto pair) { return pair.vs == vs_hash && pair.ps == ps_hash; }))
    return false;
  ComPtr<ID3D11RenderTargetView> target;
  ComPtr<ID3D11DepthStencilView> depth;
  context->OMGetRenderTargets(1, target.GetAddressOf(), depth.GetAddressOf());
  if (!target || !depth) return false;
  D3D11_RENDER_TARGET_VIEW_DESC rt{};
  D3D11_DEPTH_STENCIL_VIEW_DESC ds{};
  target->GetDesc(&rt);
  depth->GetDesc(&ds);
  if (rt.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2DMS || rt.Format != DXGI_FORMAT_R8G8B8A8_UNORM ||
      ds.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2DMS || ds.Format != DXGI_FORMAT_D24_UNORM_S8_UINT)
    return false;
  ComPtr<ID3D11Resource> resource;
  ComPtr<ID3D11Texture2D> texture;
  target->GetResource(resource.GetAddressOf());
  if (FAILED(resource.As(&texture))) return false;
  D3D11_TEXTURE2D_DESC desc{};
  texture->GetDesc(&desc);
  return desc.SampleDesc.Count == 2;
}

constexpr std::array hud_getters{&ID3D11DeviceContext1::VSGetConstantBuffers1,
                                 &ID3D11DeviceContext1::PSGetConstantBuffers1};
constexpr std::array hud_setters{&ID3D11DeviceContext1::VSSetConstantBuffers1,
                                 &ID3D11DeviceContext1::PSSetConstantBuffers1};

void bind_hud(const HudDraw& draw, bool native_view) {
  sr::InternalScope internal;
  for (size_t i = 0; i < draw.slots.size(); ++i) {
    const auto& slot = draw.slots[i];
    if (!slot.original) continue;
    ID3D11Buffer* buffer = slot.original.Get();
    if (native_view) {
      auto& hud = g_hud_cameras[i];
      if (!hud.uploaded || std::memcmp(hud.contents.data(), slot.native.data(), sizeof(Constants)) != 0) {
        g_immediate->UpdateSubresource(hud.buffer.Get(), 0, nullptr, slot.native.data(), 0, 0);
        hud.contents = slot.native;
        hud.uploaded = true;
      }
      buffer = hud.buffer.Get();
    }
    (g_immediate1.Get()->*hud_setters[i])(2, 1, &buffer, &slot.first, &slot.count);
  }
  if (native_view) {
    static std::array<bool, 2> logged{};
    const unsigned eye = aco::g_rec_replaying != 0;
    if (!std::exchange(logged[eye], true))
      ACO_LOG("stereo: restored Gaslight HUD camera for eye %u", eye);
  }
}

}  // namespace

std::shared_ptr<HudDraw> begin_hud_draw(ID3D11DeviceContext* context, bool record) {
  if (!g_active || context != g_immediate || aco::g_rec_replaying || sr::t_internal ||
      profile().cam.bytes != sizeof(Camera) || !gaslight_ui_draw(context))
    return {};
  const std::lock_guard lk(g_mutex);
  if (!g_active) return {};
  HudDraw draw;
  bool changed = false;
  for (size_t i = 0; i < draw.slots.size(); ++i) {
    ComPtr<ID3D11Buffer> original;
    auto& slot = draw.slots[i];
    (g_immediate1.Get()->*hud_getters[i])(2, 1, original.GetAddressOf(), &slot.first, &slot.count);
    if (slot.first || slot.count != sizeof(Constants) / 16) continue;
    const auto binding = g_copies.find(original.Get());
    if (!binding || binding->untracked) continue;
    const auto identity = binding->source.lock();
    const auto* shadow = identity ? camera_shadow(context, binding->source_key, false) : nullptr;
    if (!shadow || !shadow->valid || shadow->resource.lock() != identity) continue;
    auto& hud = g_hud_cameras[i];
    if (!hud.buffer) {
      D3D11_BUFFER_DESC desc{};
      desc.ByteWidth = sizeof(Constants);
      desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
      if (FAILED(g_device->CreateBuffer(&desc, nullptr, hud.buffer.GetAddressOf()))) continue;
    }
    // The game's native buffer may have been overwritten since its last SetConstantBuffers.
    // Keep those exact bytes at this draw, including exposure, for both eyes.
    std::memcpy(slot.native.data(), shadow->camera.data(), sizeof(Camera));
    slot.original = std::move(original);
    changed = true;
  }
  if (!changed) return {};
  auto saved = std::make_shared<HudDraw>(std::move(draw));
  bind_hud(*saved, true);
  if (record) aco::rec_push([saved](ID3D11DeviceContext*) { bind_hud(*saved, true); });
  return saved;
}

void end_hud_draw(const std::shared_ptr<HudDraw>& draw, bool record) {
  if (!draw) return;
  bind_hud(*draw, false);
  if (record) aco::rec_push([draw](ID3D11DeviceContext*) { bind_hud(*draw, false); });
}

bool unjitter_ui_camera(bool right_eye) {
  const std::lock_guard lk(g_mutex);
  if (!g_active || !g_reconstruct) return false;
  // Preserve the eye projection for world markers while keeping the HUD clear of the
  // temporal offset that the world uses for reconstruction.
  bool changed = upload(g_immediate_bindings, right_eye, false);
  sr::InternalScope internal;
  for (const auto& binding : bound_slots(g_immediate))
    if (binding && std::find(g_immediate_bindings.begin(), g_immediate_bindings.end(), binding) ==
                       g_immediate_bindings.end())
      changed |= upload_binding(*binding, right_eye, false);
  return changed;
}

bool observe_depth_camera(ID3D11DeviceContext* context) {
  if (!g_active || (!g_reconstruct && !sr::native_fg_stereo())) return false;
  // The traced Unity immediate draw and Syndicate deferred draw both use this VS and read
  // the same full b2 in VS and PS. Match the private copy actually bound at that draw.
  ComPtr<ID3D11VertexShader> shader;
  context->VSGetShader(&shader, nullptr, nullptr);
  if (trace::shader_hash(shader.Get()) != 0x1a75d1a62893c86eULL) return false;

  ComPtr<ID3D11DeviceContext1> context1;
  if (FAILED(context->QueryInterface(IID_PPV_ARGS(context1.GetAddressOf())))) return false;
  ComPtr<ID3D11Buffer> vs, ps;
  UINT vs_first = 0, ps_first = 0, vs_size = 0, ps_size = 0;
  context1->VSGetConstantBuffers1(2, 1, vs.GetAddressOf(), &vs_first, &vs_size);
  context1->PSGetConstantBuffers1(2, 1, ps.GetAddressOf(), &ps_first, &ps_size);

  const std::lock_guard lk(g_mutex);
  if (!g_active) return false;
  std::shared_ptr<Binding> binding;
  if (vs && vs == ps && !vs_first && !ps_first && vs_size >= profile().cam.bytes / 16 &&
      ps_size >= profile().cam.bytes / 16)
    binding = g_copies.find(vs.Get());
  if (context != g_immediate) {
    auto* state = deferred_state(context, true);
    if (!state) return false;
    if (!state->depth_observed) {
      state->depth_camera = binding;
      state->depth_observed = true;
    } else if (state->depth_camera != binding) {
      state->depth_camera.reset();
    }
    if (binding && std::find(state->bindings.begin(), state->bindings.end(), binding) == state->bindings.end())
      state->bindings.push_back(std::move(binding));
    return bool(state->depth_camera);
  }
  if (!binding) return false;
  const bool right = aco::g_rec_replaying != 0;
  if (!g_reconstruct) {
    if (!project(*binding)) return false;
    auto camera = right ? binding->right : binding->left;
    return sr::eye_camera(unsigned(right), camera.data(), profile().cam.bytes, true);
  }
  sr::InternalScope internal;
  return upload_binding(*binding, right, true, nullptr, true);
}

void install(ID3D11DeviceContext* immediate) {
  if (g_immediate) return;
  g_immediate = immediate;
  immediate->GetDevice(&g_device);
  ComPtr<ID3D11Device1> device;
  if (FAILED(g_device.As(&device)) || FAILED(immediate->QueryInterface(IID_PPV_ARGS(g_immediate1.GetAddressOf()))))
    return;
  const auto level = g_device->GetFeatureLevel();
  if (FAILED(device->CreateDeviceContextState(0, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1),
                                             nullptr, &g_scratch)))
    return;
  aco::rec_install(immediate);
  if (aco::lab_active()) aco::lab_verb("stereo", command);
}

void mapped(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, D3D11_MAP mode, const void* data) {
  if (subresource || mode == D3D11_MAP_READ) return;
  const bool full = mode == D3D11_MAP_WRITE_DISCARD && data;
  if (is_shadow_buffer(context, resource)) {
    const std::lock_guard lk(g_mutex);
    if (auto* upload = g_active ? shadow_upload(resource, full) : nullptr) {
      upload->mapping = full ? data : nullptr;
      upload->valid = false;
    }
    return;
  }
  if (!qualified(resource)) return;
  const std::lock_guard lk(g_mutex);
  if (!g_active) return;
  auto* shadow = camera_shadow(context, resource, full);
  if (!shadow) return;
  shadow->mapping = full ? data : nullptr;
  shadow->valid = false;
  shadow->uploaded_flat = false;
  shadow->binding.reset();
}

void unmapped(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, float zoom) {
  if (subresource) return;
  if (is_shadow_buffer(context, resource)) {
    const std::lock_guard lk(g_mutex);
    auto* upload = shadow_upload(resource, false);
    if (!upload || !upload->mapping) return;
    std::memcpy(upload->values.data(), upload->mapping, sizeof(ShadowResolve));
    upload->mapping = nullptr;
    upload->valid = true;
    return;
  }
  if (!qualified(resource)) return;
  const std::lock_guard lk(g_mutex);
  auto* shadow = camera_shadow(context, resource, false);
  if (!shadow || !shadow->mapping) return;
  std::memcpy(shadow->camera.data(), shadow->mapping, profile().cam.bytes);
  shadow->mapping = nullptr;
  shadow->projection_zoom = zoom;
  shadow->valid = true;
  shadow->uploaded_flat = context == g_immediate && stereo_camera::flat_camera(shadow->camera, profile().cam.bytes);
}

void updated(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, const D3D11_BOX* box,
             const void* data, float zoom) {
  if (subresource) return;
  const bool full = !box && data;
  if (is_shadow_buffer(context, resource)) {
    const std::lock_guard lk(g_mutex);
    if (auto* upload = g_active ? shadow_upload(resource, full) : nullptr) {
      upload->mapping = nullptr;
      upload->valid = full;
      if (full) std::memcpy(upload->values.data(), data, sizeof(ShadowResolve));
    }
    return;
  }
  if (!qualified(resource)) return;
  const std::lock_guard lk(g_mutex);
  if (!g_active) return;
  auto* shadow = camera_shadow(context, resource, full);
  if (!shadow) return;
  shadow->mapping = nullptr;
  shadow->projection_zoom = zoom;
  shadow->valid = full;
  shadow->binding.reset();
  if (shadow->valid) std::memcpy(shadow->camera.data(), data, profile().cam.bytes);
  shadow->uploaded_flat = shadow->valid && context == g_immediate &&
                          stereo_camera::flat_camera(shadow->camera, profile().cam.bytes);
}

void camera_uploaded(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource) {
  if (subresource || context != g_immediate || !qualified(resource)) return;
  lifetime::Identity source;
  {
    const std::lock_guard lk(g_mutex);
    auto* shadow = camera_shadow(context, resource, false);
    if (!shadow || !std::exchange(shadow->uploaded_flat, false)) return;
    source = shadow->resource.lock();
  }
  if (!source) return;

  // WRITE_DISCARD leaves the game's resource bound. Restore it in stages where our private
  // world camera for that exact resource would hide the upload of the HUD's or the minimap's.
  constexpr std::array getters{&ID3D11DeviceContext::VSGetConstantBuffers, &ID3D11DeviceContext::PSGetConstantBuffers,
                               &ID3D11DeviceContext::CSGetConstantBuffers};
  constexpr std::array setters{&ID3D11DeviceContext::VSSetConstantBuffers, &ID3D11DeviceContext::PSSetConstantBuffers,
                               &ID3D11DeviceContext::CSSetConstantBuffers};
  const ComPtr<ID3D11Buffer> native(static_cast<ID3D11Buffer*>(resource));
  unsigned restored = 0;
  for (size_t i = 0; i < getters.size(); ++i) {
    ComPtr<ID3D11Buffer> current;
    (context->*getters[i])(2, 1, current.GetAddressOf());
    {
      const std::lock_guard lk(g_mutex);
      const auto binding = g_copies.find(current.Get());
      if (!binding || binding->source.lock() != source) continue;
    }
    const auto set = setters[i];
    sr::InternalScope internal;
    auto* buffer = native.Get();
    (context->*set)(2, 1, &buffer);
    if (aco::g_rec_on.load(std::memory_order_relaxed)) {
      aco::rec_push([native, set](ID3D11DeviceContext* replay) {
        auto* buffer = native.Get();
        (replay->*set)(2, 1, &buffer);
      });
    }
    ++restored;
  }
  if (restored) {
    static std::atomic<unsigned> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 4)
      ACO_LOG("stereo: restored native HUD or map camera in %u stage(s)", restored);
  }
}

unsigned filter_camera(ID3D11DeviceContext* context, bool scene_stage, UINT start, UINT count,
                       ID3D11Buffer* const* buffers, const UINT* first, const UINT* lengths,
                       ID3D11Buffer** output, UINT* offsets, UINT* sizes, std::shared_ptr<void>& pin) {
  if (!g_active || sr::t_internal || aco::g_rec_replaying || (!g_half_separation && !g_reconstruct) || !scene_stage || !buffers ||
      start > 2 || count <= 2 - start)
    return 0;
  const UINT i = 2 - start;
  if ((first && first[i]) || (lengths && lengths[i] < profile().cam.bytes / 16)) return 0;
  const std::lock_guard lk(g_mutex);
  if (!g_active) return 0;
  auto* shadow = camera_shadow(context, buffers[i], false);
  if (!shadow || !shadow->valid) return 0;
  if ((!shadow->binding || shadow->binding->untracked) && !stage_camera(buffers[i], *shadow)) return 0;
  const bool immediate = context == g_immediate;
  auto* state = immediate ? nullptr : deferred_state(context, true);
  if (!immediate && !state) return 0;
  auto& bindings = immediate ? g_immediate_bindings : state->bindings;
  if (std::find(bindings.begin(), bindings.end(), shadow->binding) == bindings.end()) {
    bindings.push_back(shadow->binding);
    if (immediate) {
      sr::InternalScope internal;
      upload_binding(*shadow->binding, false, g_reconstruct && !sr::stereo_ui_phase());
    }
  }
  pin = shadow->binding;  // Stop may release tracking while the intercepted setter is still running.
  output[i] = shadow->binding->copy.Get();
  offsets[i] = 0;
  sizes[i] = sizeof(Constants) / 16;
  return 1u << i;
}

void finish_list(ID3D11DeviceContext* context, ID3D11CommandList* list) {
  if (!g_active || !list) return;
  const std::lock_guard lk(g_mutex);
  if (!g_active) return;
  auto* state = deferred_state(context, false);
  if (!state) return;
  auto carried = bound_slots(context);
  if (!state->bindings.empty() || state->passes) {
    const auto entries = state->bindings.size() + 1;
    auto note = g_list_entries.load(std::memory_order_relaxed) + entries <= kMaxListEntries
        ? lifetime::attach<List>(list, kListKey) : nullptr;
    if (note) {
      g_list_entries.fetch_add(entries, std::memory_order_relaxed);
      note->value.entries = entries;
      note->value.bindings = std::move(state->bindings);
      note->value.passes = state->passes;
      note->value.depth_camera = std::move(state->depth_camera);
    } else {
      // Untagged lists may live indefinitely. Restore their buffers and exclude those copies
      // from future eye updates, even if a different list shares one of them.
      for (auto& binding : state->bindings) {
        if (!binding->untracked) g_unpublished.push_back(binding);
        binding->untracked = true;
      }
      g_tracking_failed = true;
    }
  }
  state->bindings.clear();
  state->passes = 0;
  state->depth_camera.reset();
  state->depth_observed = false;
  for (auto& binding : carried)
    if (binding && std::find(state->bindings.begin(), state->bindings.end(), binding) == state->bindings.end())
      state->bindings.push_back(std::move(binding));
}

void before_list(ID3D11DeviceContext* context, ID3D11CommandList* list) {
  // Native readback uses the original scope for the replay. SR reconstruction leaves those
  // hooks live, but none of its private commands may count as another game list.
  if (!g_active || context != g_immediate || (sr::t_internal && g_reconstruct)) return;
  ++g_executed;
  const std::lock_guard lk(g_mutex);
  if (!g_active) return;
  restore_unpublished();
  auto note = lifetime::find<List>(list, kListKey);
  if (!note) return;
  const auto& record = note->value;
  g_scene_passes |= record.passes;
  const bool right = aco::g_rec_replaying != 0;
  const Binding* depth = record.depth_camera.get();
  if (g_fix_shadow && (record.passes & (1u << kLinearDepth))) {
    g_shadow_camera[unsigned(right)].valid = false;
    // Native stereo's known depth list has exactly one camera. SR requires the exact b2
    // observed on the depth draw, including when its command list contains other cameras.
    if (!g_reconstruct && !depth && record.bindings.size() == 1) depth = record.bindings.front().get();
  }
  if (!record.bindings.empty()) {
    if (upload(record.bindings, right, g_reconstruct, list, depth, depth && depth == record.depth_camera.get()))
      ++g_last_lists;
  }
}

void drawn(ID3D11DeviceContext* context) {
  if (!g_active || (sr::t_internal && g_reconstruct)) return;
  ComPtr<ID3D11PixelShader> shader;
  context->PSGetShader(&shader, nullptr, nullptr);
  const auto hash = trace::shader_hash(shader.Get());
  if (!hash) return;
  if (context == g_immediate && g_fix_shadow && !g_warm && g_half_separation && hash == 0x1627a5c81a2e6ff4ULL)
    fix_shadow_draw();
  const auto& title = profile();
  for (size_t i = 0; i < title.npasses; ++i) {
    if (title.passes[i].hash != hash) continue;
    const unsigned flag = 1u << title.passes[i].role;
    if (context == g_immediate) {
      g_scene_passes |= flag;
      if (g_fix_shadow && title.passes[i].role == kLinearDepth)
        g_shadow_camera[unsigned(aco::g_rec_replaying != 0)].valid = false;
    } else {
      const std::lock_guard lk(g_mutex);
      if (g_active)
        if (auto* state = deferred_state(context, true)) state->passes |= flag;
    }
    break;
  }
}

void after_draw(ID3D11DeviceContext* context) {
  if (context != g_immediate || !g_active || g_warm) return;
  if (g_shadow_restore) {
    g_immediate->PSSetConstantBuffers(0, 1, g_shadow_restore.GetAddressOf());
    g_shadow_restore.Reset();
  }
  if (!g_tapping) return;
  ComPtr<ID3D11PixelShader> shader;
  context->PSGetShader(&shader, nullptr, nullptr);
  const auto hash = trace::shader_hash(shader.Get());
  for (auto& tap : g_taps)
    if (tap.hash == hash) {
      tap_target(tap);
      return;
    }
}

bool packed_pair(IDXGISwapChain* chain) { return chain && chain == g_presented_eyes.chain; }

void end_present() {
  g_presented_eyes = {};
  end_frame();
}

bool fg_colors(IDXGISwapChain* chain, ID3D11Texture2D** left, ID3D11Texture2D** right, bool* wide, bool* swapped) {
  if (!left || !right || left == right) return false;
  *left = *right = nullptr;
  if (!chain || chain != g_presented_eyes.chain) return false;
  g_presented_eyes.left.CopyTo(left);
  g_presented_eyes.right.CopyTo(right);
  if (wide) *wide = g_presented_eyes.layout == stereo_display::Layout::sbs;
  if (swapped) *swapped = g_presented_eyes.swapped;
  return true;
}

bool compose_generated(ID3D11Texture2D* target, ID3D11Texture2D* left, ID3D11Texture2D* right) {
  if (!g_presented_eyes.chain || !target || !left || !right || left == right || left == target || right == target)
    return false;
  // Generated eyes use the layout and physical extent of this same real Present.
  const auto& packed = g_presented_eyes.target;
  for (auto* texture : {target, left, right}) {
    ComPtr<ID3D11Device> owner;
    texture->GetDevice(&owner);
    D3D11_TEXTURE2D_DESC d{};
    texture->GetDesc(&d);
    const bool full_eye = texture != target && g_presented_eyes.layout == stereo_display::Layout::sbs;
    if (owner.Get() != g_device.Get() || d.Width != (full_eye ? packed.Width / 2 : packed.Width) || d.Height != packed.Height ||
        d.Format != packed.Format || d.SampleDesc.Count != 1 || d.ArraySize != 1 || d.MipLevels != 1)
      return false;
  }
  if (g_presented_eyes.layout == stereo_display::Layout::sbs) {
    sr::InternalScope internal;
    copy_full_pair(g_immediate, target, packed.Width / 2, left, right, g_presented_eyes.swapped);
    return SUCCEEDED(g_device->GetDeviceRemovedReason());
  }
  Frame frame;
  frame.desc = frame.output_desc = packed;
  frame.layout = g_presented_eyes.layout;
  frame.output = target;
  ComPtr<ID3D11ShaderResourceView> lview, rview;
  if (FAILED(g_device->CreateShaderResourceView(left, nullptr, &lview)) ||
      FAILED(g_device->CreateShaderResourceView(right, nullptr, &rview)) ||
      (frame.layout == stereo_display::Layout::hsbs && FAILED(g_device->CreateRenderTargetView(target, nullptr, &frame.target))))
    return false;
  ReplayState state;
  frame.pack(lview.Get(), rview.Get(), g_presented_eyes.swapped);
  return SUCCEEDED(g_device->GetDeviceRemovedReason());
}

void end_frame() {
  const std::lock_guard lk(g_mutex);
  if (g_active) {
    restore_unpublished();
    g_immediate_initial = bound_slots(g_immediate);
    sr::InternalScope internal;
    for (unsigned i = 0; i < g_immediate_initial.size(); ++i) {
      const auto& binding = g_immediate_initial[i];
      if (!binding || std::find(g_immediate_initial.begin(), g_immediate_initial.begin() + i, binding) !=
                          g_immediate_initial.begin() + i)
        continue;
      upload_binding(*binding, false, g_reconstruct);
    }
    g_immediate_bindings.clear();
  }
  prune_camera_records();
}

static void cancel_recording(const char* result) {
  end_present();
  g_eye_surfaces = {};
  if (!g_active) return;
  aco::rec_free(aco::rec_stop(false));
  stop(result);
}

void resize() {
  cancel_recording(R"({"state":"failed","reason":"rendering mode changed during capture"})");
}

void invalidate_native_eyes() {
  if (!g_hdr_native) return;
  if (g_active) {
    cancel_recording(R"({"state":"failed","reason":"native HDR eye capture invalidated by output change"})");
  } else {
    const std::lock_guard lk(g_mutex);
    g_requested = false;
    g_hdr_native = false;
    g_status = R"({"state":"failed","reason":"native HDR eye capture invalidated by output change"})";
  }
}

bool wants_packed_output(IDXGISwapChain* chain) {
  if (!g_scratch) return false;
  // The requested layout is tied to this window and can change when the glasses or stream move.
  const auto requested = stereo_display::requested(chain);
  const bool wide = sr::full_stream_target(chain);
  return wide ? requested == stereo_display::Layout::sbs && sr::full_stream_visible(chain)
              : requested == stereo_display::Layout::hsbs;
}

bool present(IDXGISwapChain* chain, bool wants_packed, bool hdr_carrier) {
  if (!g_scratch) return false;
  if (hdr_carrier != g_hdr_native && !(hdr_carrier && wants_packed)) {
    if (!g_hdr_native) return false;
    if (g_active) {
      cancel_recording(R"({"state":"failed","reason":"no native HDR carrier"})");
    } else {
      const std::lock_guard lk(g_mutex);
      g_requested = false;
      g_hdr_native = false;
      g_status = R"({"state":"failed","reason":"no native HDR carrier"})";
    }
    return false;
  }
  if (g_continuous && (!wants_packed || g_half_separation != config().eye_offset_m ||
                       g_convergence != config().convergence_m)) {
    cancel_recording(wants_packed ? R"({"state":"waiting","reason":"camera settings changed"})"
                                  : R"({"state":"idle"})");
    g_retry_after = 0;
  }
  bool arm = false;
  {
    const std::lock_guard lk(g_mutex);
    arm = g_requested;
    if (!arm && !g_active && wants_packed) {
      if (g_retry_after) {
        --g_retry_after;
        return false;
      }
      arm = true;
      g_continuous = true;
      g_hdr_native = hdr_carrier;
      g_reconstruct = !hdr_carrier && !sr::stereo_native_frame();
      g_half_separation = config().eye_offset_m;
      g_convergence = config().convergence_m;
      g_tapping = false;
      g_fix_shadow = profile().cam.bytes == sizeof(Camera);
      g_pack_remaining = g_packed = 0;
    }
  }
  if (!arm && !g_active) return false;
  sr::StereoExtent size{};
  if (!qualified_frame(chain, &size)) {
    if (g_continuous) {
      g_retry_after = 15;
      if (g_active) cancel_recording(R"({"state":"waiting","reason":"no qualified scene"})");
      else g_continuous = false;
      return false;
    }
    if (!arm) {
      resize();
    } else {
      const std::lock_guard lk(g_mutex);
      g_requested = false;
      g_status = g_reconstruct
          ? R"({"state":"failed","reason":"DLSS not ready, scene does not cover frame, or native AA on"})"
          : g_hdr_native
          ? R"({"state":"failed","reason":"native HDR eye probe requires a qualified mono 1080p carrier and native AA off"})"
          : R"({"state":"failed","reason":"disable DLSS and native antialiasing before capture"})";
      g_hdr_native = false;
    }
    return false;
  }
  sr::set_native_fg_stereo(!g_reconstruct && fg::capture_enabled());
  if (arm) {
    g_width = size.render_width;
    g_height = size.render_height;
    g_display_width = size.display_width;
    g_display_height = size.display_height;
    g_projection_zoom = size.projection_zoom;
    g_warm = 5;
    g_attempt = 0;
    g_last_lists = 0;
    g_executed = 0;
    g_scene_passes = 0;
    if (g_reconstruct) sr::set_stereo_active(true);
    const std::lock_guard lk(g_mutex);
    g_active = true;
    g_requested = false;
    return false;
  }
  if (size.render_width != g_width || size.render_height != g_height ||
      size.display_width != g_display_width || size.display_height != g_display_height ||
      size.projection_zoom != g_projection_zoom) {
    resize();
    return false;
  }
  if (g_warm) {
    if (!--g_warm) {
      // The warm-up qualifies native bindings. Start the first measured pair with the same
      // empty history in each eye, even though native left frames ran during warm-up.
      if (g_reconstruct) sr::reset_stereo_history();
      g_last_lists = 0;
      g_executed = 0;
      g_scene_passes = 0;
      reset_shadow_frame();
      aco::rec_start();
    }
    return false;
  }
  std::unique_ptr<aco::RecFrame, decltype(&aco::rec_free)> recording(aco::rec_stop(false), aco::rec_free);
  const char* why = nullptr;
  if (!aco::rec_frame_ok(recording.get(), &why) && ++g_attempt < 5) {
    g_last_lists = 0;
    g_executed = 0;
    g_scene_passes = 0;
    reset_taps();
    reset_shadow_frame();
    aco::rec_start();
    return false;
  }
  bool image_ready = false;
  const auto result = why ? "{\"state\":\"failed\",\"reason\":" + aco::json_str(why) + "}"
                          : capture(chain, recording.get(), image_ready);
  if (!why && (g_continuous || g_pack_remaining) && result.starts_with(R"({"state":"packed")")) {
    reset_shadow_frame();
    g_last_lists = 0;
    g_executed = 0;
    g_scene_passes = 0;
    aco::rec_start();
    const std::lock_guard lk(g_mutex);
    g_status = result;
    return image_ready;
  }
  if (g_continuous) g_retry_after = 15;
  stop(result);
  g_eye_surfaces = {};
  return image_ready;
}

}  // namespace anvil11::stereo

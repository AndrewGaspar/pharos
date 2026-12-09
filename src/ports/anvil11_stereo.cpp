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
#include "ports/anvil11_profile.h"
#include "ports/anvil11_stereo_camera.h"
#include "ports/anvil11_stereo_display.h"
#include "ports/anvil11_sr.h"
#include "ports/anvil11_trace.h"
#include "ports/gaslight_stereo_shadow.h"
#include "stereo/record.h"

namespace anvil11::stereo {
namespace {

using stereo_camera::Camera;
using gaslight_stereo::ShadowResolve;
using Microsoft::WRL::ComPtr;

// D3D11.1 window lengths are aligned to 16 constant registers. Leave the extra bytes zero.
using Constants = std::array<float, 48 * 4>;
struct Binding {
  ComPtr<ID3D11Buffer> copy;
  Constants native, left, right;
};
using Bindings = std::vector<std::shared_ptr<Binding>>;

struct Shadow {
  ComPtr<ID3D11Resource> owner;
  Camera camera{};
  const void* mapping = nullptr;
  bool valid = false;
  std::shared_ptr<Binding> binding;
};
struct List {
  ComPtr<ID3D11CommandList> owner;
  Bindings bindings;
  unsigned passes = 0;
};

ID3D11DeviceContext* g_immediate = nullptr;
ComPtr<ID3D11Device> g_device;
ComPtr<ID3D11DeviceContext1> g_immediate1;
ComPtr<ID3DDeviceContextState> g_scratch;
std::atomic<bool> g_active = false;
std::mutex g_mutex;
std::map<std::pair<ID3D11DeviceContext*, ID3D11Resource*>, Shadow> g_shadows;
std::map<ID3D11DeviceContext*, Bindings> g_deferred;
std::map<ID3D11DeviceContext*, unsigned> g_deferred_passes;
std::map<ID3D11CommandList*, List> g_lists;
Bindings g_all, g_immediate_bindings;
unsigned g_width = 0, g_height = 0, g_warm = 0, g_number = 0, g_attempt = 0;
unsigned g_display_width = 0, g_display_height = 0;
bool g_reconstruct = false;  // this lab request must deliver both DLSS evaluations
unsigned g_last_lists = 0, g_executed = 0, g_scene_passes = 0;
constexpr unsigned kScenePasses = (1u << kLinearDepth) | (1u << kTonemap) | (1u << kGrade);
float g_half_separation = 0.032f, g_convergence = 4;
bool g_requested = false, g_tapping = false, g_fix_shadow = false;
struct ShadowUpload {
  ComPtr<ID3D11Resource> owner;
  const void* mapping = nullptr;
  ShadowResolve values{};
  bool valid = false;
};
struct ShadowDraw {
  std::array<ShadowResolve, 2> eye;
  bool valid = false;
};
std::map<ID3D11Resource*, ShadowUpload> g_shadow_uploads;
std::vector<ShadowDraw> g_shadow_draws;
ComPtr<ID3D11Buffer> g_shadow_buffer, g_shadow_restore;
Camera g_depth_camera{};
bool g_depth_camera_valid = false;
unsigned g_shadow_index = 0;
std::array<unsigned, 2> g_shadow_fixed{};
unsigned g_pack_remaining = 0;
std::atomic<unsigned> g_packed{0};
std::atomic<bool> g_continuous{false};
unsigned g_retry_after = 0;
std::string g_status = R"({"state":"idle"})";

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
  g_depth_camera_valid = false;
}

bool is_shadow_buffer(ID3D11DeviceContext* context, ID3D11Resource* resource) {
  if (context != g_immediate || !g_active || !g_fix_shadow || aco::g_rec_replaying || !resource) return false;
  D3D11_RESOURCE_DIMENSION kind;
  resource->GetType(&kind);
  if (kind != D3D11_RESOURCE_DIMENSION_BUFFER) return false;
  D3D11_BUFFER_DESC desc{};
  static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
  return desc.ByteWidth == sizeof(ShadowResolve) && (desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER);
}

void fix_shadow_draw() {
  ComPtr<ID3D11VertexShader> shader;
  g_immediate->VSGetShader(&shader, nullptr, nullptr);
  if (trace::shader_hash(shader.Get()) != 0x5a7e36b70c9a5650ULL) return;
  ComPtr<ID3D11Buffer> native;
  UINT first = 0, count = 0;
  g_immediate1->PSGetConstantBuffers1(0, 1, &native, &first, &count);
  const unsigned eye = aco::g_rec_replaying != 0;
  if (!eye) {
    g_shadow_draws.emplace_back();
    auto& draw = g_shadow_draws.back();
    const auto upload = g_shadow_uploads.find(native.Get());
    if (first || count < sizeof(ShadowResolve) / 16 || !g_depth_camera_valid ||
        upload == g_shadow_uploads.end() || !upload->second.valid)
      return;
    draw.eye = {upload->second.values, upload->second.values};
    draw.valid = gaslight_stereo::reproject_shadow(draw.eye[0], g_depth_camera, -g_half_separation, g_convergence) &&
                 gaslight_stereo::reproject_shadow(draw.eye[1], g_depth_camera, g_half_separation, g_convergence);
  }
  const unsigned index = eye ? g_shadow_index++ : unsigned(g_shadow_draws.size() - 1);
  if (index >= g_shadow_draws.size() || !g_shadow_draws[index].valid || !native || first ||
      count < sizeof(ShadowResolve) / 16) return;
  if (!g_shadow_buffer) {
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = sizeof(ShadowResolve);
    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(g_device->CreateBuffer(&desc, nullptr, &g_shadow_buffer))) return;
  }
  g_immediate->UpdateSubresource(g_shadow_buffer.Get(), 0, nullptr,
                                 g_shadow_draws[index].eye[eye].data(), 0, 0);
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

bool stage_camera(Shadow& shadow) {
  auto left = shadow.camera, right = shadow.camera;
  const unsigned bytes = profile().cam.bytes;
  if (!stereo_camera::reproject(left, bytes, g_width, g_height, -g_half_separation, g_convergence) ||
      !stereo_camera::reproject(right, bytes, g_width, g_height, g_half_separation, g_convergence))
    return false;
  D3D11_BUFFER_DESC desc{};
  desc.ByteWidth = sizeof(Constants);
  desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  auto binding = std::make_shared<Binding>();
  binding->native = {};
  binding->left = {};
  binding->right = {};
  std::memcpy(binding->native.data(), &shadow.camera, bytes);
  std::memcpy(binding->left.data(), &left, bytes);
  std::memcpy(binding->right.data(), &right, bytes);
  const D3D11_SUBRESOURCE_DATA initial{binding->left.data(), 0, 0};
  if (FAILED(g_device->CreateBuffer(&desc, &initial, &binding->copy))) return false;
  g_all.push_back(binding);
  shadow.binding = binding;
  return true;
}

void upload(const Bindings& bindings, bool right, ID3D11CommandList* depth_list = nullptr) {
  sr::InternalScope internal;
  for (const auto& binding : bindings) {
    auto constants = right ? binding->right : binding->left;
    if (g_reconstruct) sr::eye_camera(unsigned(right), constants.data(), profile().cam.bytes, depth_list != nullptr, depth_list);
    g_immediate->UpdateSubresource(binding->copy.Get(), 0, nullptr, constants.data(), 0, 0);
  }
}

// Native command lists already being built can outlive the capture. Their redirected buffers
// receive the original bytes before the lab mode releases its references.
void stop(const std::string& result) {
  const std::lock_guard lk(g_mutex);
  g_active = false;
  g_continuous = false;
  if (g_reconstruct) sr::set_stereo_active(false);
  reset_taps();
  sr::InternalScope internal;
  reset_shadow_frame();
  g_shadow_uploads.clear();
  g_shadow_buffer.Reset();
  for (const auto& binding : g_all)
    g_immediate->UpdateSubresource(binding->copy.Get(), 0, nullptr, binding->native.data(), 0, 0);
  g_shadows.clear();
  g_deferred.clear();
  g_deferred_passes.clear();
  g_lists.clear();
  g_all.clear();
  g_immediate_bindings.clear();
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
};
thread_local PresentedEyes g_presented_eyes;
enum class Snapshot { idle, pending, saved, failed };
std::atomic<Snapshot> g_snapshot{Snapshot::idle};

struct Frame {
  ComPtr<ID3D11Texture2D> source, output;
  ComPtr<ID3D11RenderTargetView> target;
  stereo_display::Layout layout = stereo_display::Layout::hsbs;
  D3D11_TEXTURE2D_DESC output_desc{};
  D3D11_TEXTURE2D_DESC desc{};
  bool open(IDXGISwapChain* chain, bool pack, bool read) {
    using GetBuffer = HRESULT STDMETHODCALLTYPE(IDXGISwapChain*, UINT, REFIID, void**);
    if (FAILED(aco::orig<GetBuffer>(chain, aco::vt::SwapChain_GetBuffer)(chain, 0, IID_PPV_ARGS(output.GetAddressOf()))))
      return false;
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
  void pack(ID3D11ShaderResourceView* left, ID3D11ShaderResourceView* right) const {
    sr::InternalScope internal;
    if (layout == stereo_display::Layout::sbs) {
      ComPtr<ID3D11Resource> l, r;
      left->GetResource(&l);
      right->GetResource(&r);
      g_immediate->CopySubresourceRegion(output.Get(), 0, 0, 0, 0, l.Get(), 0, nullptr);
      g_immediate->CopySubresourceRegion(output.Get(), 0, output_desc.Width / 2, 0, 0, r.Get(), 0, nullptr);
      return;
    }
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

// Keep the frame's final immediate bindings and restore them before returning to the game.
class ReplayState {
 public:
  ReplayState() {
    sr::InternalScope internal;
    g_immediate1->SwapDeviceContextState(g_scratch.Get(), &native_);
  }
  ~ReplayState() {
    sr::InternalScope internal;
    g_immediate1->SwapDeviceContextState(native_.Get(), nullptr);
  }
 private:
  ComPtr<ID3DDeviceContextState> native_;
};

std::string capture(IDXGISwapChain* chain, const aco::RecFrame* recording, bool& image_ready) {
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
  if (g_reconstruct) {
    sr::EyeScope eye(0);
    if (!sr::finish_eye(chain)) return R"({"state":"failed","reason":"left physical back buffer was not completed"})";
    image_ready = true;
    left_dlss = sr::stereo_eye_evaluated(0);
  }
  ReplayState state;
  g_immediate->CopyResource(g_eye_surfaces.left.Get(), frame.source.Get());
  auto left = pack ? std::vector<uint8_t>{} : frame.pixels(frame.source.Get());
  const auto stem = pack ? std::wstring{} : aco::out_dir() + L"\\stereo-" + std::to_wstring(g_number + 1);
  unsigned taps = g_tapping ? save_taps(stem, 0) : 0;
  g_last_lists = 0;
  g_executed = 0;
  g_scene_passes = 0;
  bool right_dlss = false;
  {
    sr::EyeScope eye(1);
    {
      const std::lock_guard lk(g_mutex);
      upload(g_immediate_bindings, true);
    }
    if (g_reconstruct) {
      aco::rec_replay(recording, g_immediate);
      right_dlss = sr::finish_eye(chain) && sr::stereo_eye_evaluated(1);
    } else {
      sr::InternalScope internal;
      aco::rec_replay(recording, g_immediate);
    }
  }
  const auto dlss = [&] { return ",\"dlss_eyes\":[" + std::string(left_dlss ? "true" : "false") + "," +
                           (right_dlss ? "true" : "false") + "]" +
                           (g_reconstruct ? ",\"sr_receipt\":" + sr::stereo_receipt_json() : ""); };
  if (g_reconstruct && (!left_dlss || !right_dlss)) {
    g_immediate->CopyResource(frame.source.Get(), g_eye_surfaces.left.Get());
    return R"({"state":"failed","reason":"missing per-eye DLSS evaluation")" + dlss() + "}";
  }
  const bool got_world = g_executed >= 5 && (g_scene_passes & kScenePasses) == kScenePasses;
  const bool got_camera = (!g_half_separation && !g_reconstruct) || g_last_lists != 0;
  if (pack && got_world && got_camera) {
    g_immediate->CopyResource(g_eye_surfaces.right.Get(), frame.source.Get());
    frame.pack(g_eye_surfaces.left_view.Get(), g_eye_surfaces.right_view.Get());
    if (FAILED(g_device->GetDeviceRemovedReason()))
      return R"({"state":"failed","reason":"device removed during packing"})";
    g_presented_eyes = {chain, g_eye_surfaces.left, g_eye_surfaces.right, frame.output_desc, frame.layout};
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
      if (snapshot) g_snapshot.store(saved ? Snapshot::saved : Snapshot::failed);
    }
    return "{\"state\":\"packed\",\"frames\":" + std::to_string(g_packed) +
           ",\"remaining\":" + std::to_string(g_pack_remaining) + ",\"camera_lists\":" +
           std::to_string(g_last_lists) + ",\"shadow_fixed_left\":" + std::to_string(g_shadow_fixed[0]) +
           ",\"shadow_fixed_right\":" + std::to_string(g_shadow_fixed[1]) + ",\"saved\":" + (saved ? "true" : "false") +
           ",\"render\":[" + std::to_string(g_width) + "," + std::to_string(g_height) + "]" +
           ",\"display\":[" + std::to_string(g_display_width) + "," + std::to_string(g_display_height) + "]" + dlss() + "}";
  }
  if (pack) {
    g_immediate->CopyResource(frame.source.Get(), g_eye_surfaces.left.Get());
    return R"({"state":"failed","reason":"unable to replay world and camera"})";
  }
  auto right = frame.pixels(frame.source.Get());
  if (g_tapping) taps += save_taps(stem, 1);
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
         ",\"stage_files\":" + std::to_string(taps) + ",\"shadow_candidates\":" + std::to_string(g_shadow_draws.size()) +
         ",\"shadow_fixed_left\":" + std::to_string(g_shadow_fixed[0]) +
         ",\"shadow_fixed_right\":" + std::to_string(g_shadow_fixed[1]) + ",\"commands\":" + std::to_string(aco::rec_frame_size(recording)) +
         ",\"camera_lists\":" + std::to_string(g_last_lists) + ",\"changed_pixels\":" + std::to_string(changed) +
         ",\"max_rgb_delta\":" + std::to_string(maximum) + ",\"mean_rgb_delta\":" + std::to_string(sum / (left.size() * 0.75)) + dlss() + "}";
}

std::string command(const std::vector<std::string>& args, bool& ok) {
  const std::lock_guard lk(g_mutex);
  if (args.empty()) {
    if (g_continuous && g_packed.load())
      return "{\"state\":\"presenting\",\"frames\":" + std::to_string(g_packed.load()) + "}";
    return g_status;
  }
  if (args[0] == "snapshot" && (args.size() == 1 || (args.size() == 2 && args[1] == "status"))) {
    if (args.size() == 1) g_snapshot.store(Snapshot::pending);
    switch (g_snapshot.load()) {
      case Snapshot::pending: return R"({"state":"pending"})";
      case Snapshot::saved: return R"({"state":"saved"})";
      case Snapshot::failed: return R"({"state":"failed"})";
      default: return R"({"state":"idle"})";
    }
  }
  const bool reconstruct = (args.size() == 2 || args.size() == 3) && args[0] == "dlss";
  const bool pack = args.size() == 3 && (args[0] == "show" || reconstruct);
  const bool fix_shadow = args.size() == 2 && args[0] == "trace-shadow" && profile().cam.bytes == 656;
  const bool tapping = fix_shadow || (args.size() == 2 && args[0] == "trace" && profile().cam.bytes == 656);
  if (!pack && !tapping && !reconstruct && (args.size() != 2 || args[0] != "capture"))
    return aco::lab_error(ok, "usage: stereo capture SEPARATION_MM | stereo show SEPARATION_MM FRAMES | "
                         "stereo trace SEPARATION_MM | stereo trace-shadow SEPARATION_MM (Gaslight) | "
                         "stereo dlss SEPARATION_MM [FRAMES]");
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
  g_tapping = tapping;
  g_fix_shadow = fix_shadow || (pack && !reconstruct && profile().cam.bytes == sizeof(Camera));
  g_pack_remaining = frames;
  g_packed = 0;
  g_requested = true;
  return g_status = R"({"state":"armed"})";
}

bool qualified_frame(IDXGISwapChain* chain, sr::StereoExtent* size) {
  const auto* game = profile().game;
  if (!game || !game->native_aa_off || !game->native_aa_off()) return false;
  if (g_reconstruct) return sr::stereo_extent(chain, size);
  DXGI_SWAP_CHAIN_DESC desc{};
  if (!sr::stereo_native_frame() || FAILED(chain->GetDesc(&desc))) return false;
  const auto w = desc.BufferDesc.Width, h = desc.BufferDesc.Height;
  *size = {w, h, w, h};
  return w && h;
}

}  // namespace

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
  if (subresource || mode != D3D11_MAP_WRITE_DISCARD) return;
  if (is_shadow_buffer(context, resource)) {
    auto& shadow = g_shadow_uploads[resource];
    shadow.owner = resource;
    shadow.mapping = data;
    shadow.valid = false;
    return;
  }
  if (!qualified(resource)) return;
  const std::lock_guard lk(g_mutex);
  if (!g_active) return;
  auto& shadow = g_shadows[{context, resource}];
  shadow.owner = resource;
  shadow.mapping = data;
  shadow.valid = false;
  shadow.binding.reset();
}

void unmapped(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource) {
  if (subresource) return;
  if (is_shadow_buffer(context, resource)) {
    auto found = g_shadow_uploads.find(resource);
    if (found == g_shadow_uploads.end() || !found->second.mapping) return;
    auto& shadow = found->second;
    memcpy(shadow.values.data(), shadow.mapping, sizeof(ShadowResolve));
    shadow.mapping = nullptr;
    shadow.valid = true;
    return;
  }
  if (!qualified(resource)) return;
  const std::lock_guard lk(g_mutex);
  auto found = g_shadows.find({context, resource});
  if (found == g_shadows.end() || !found->second.mapping) return;
  auto& shadow = found->second;
  memcpy(&shadow.camera, shadow.mapping, profile().cam.bytes);
  shadow.mapping = nullptr;
  shadow.valid = true;
}

void updated(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, const D3D11_BOX* box,
             const void* data) {
  if (subresource) return;
  if (is_shadow_buffer(context, resource)) {
    auto& shadow = g_shadow_uploads[resource];
    shadow.owner = resource;
    shadow.mapping = nullptr;
    shadow.valid = !box && data;
    if (shadow.valid) memcpy(shadow.values.data(), data, sizeof(ShadowResolve));
    return;
  }
  if (!qualified(resource)) return;
  const std::lock_guard lk(g_mutex);
  if (!g_active) return;
  auto& shadow = g_shadows[{context, resource}];
  shadow.owner = resource;
  shadow.mapping = nullptr;
  shadow.valid = !box && data;
  shadow.binding.reset();
  if (shadow.valid) memcpy(&shadow.camera, data, profile().cam.bytes);
}

unsigned filter_camera(ID3D11DeviceContext* context, bool scene_stage, UINT start, UINT count,
                       ID3D11Buffer* const* buffers, const UINT* first, const UINT* lengths,
                       ID3D11Buffer** output, UINT* offsets, UINT* sizes) {
  if (!g_active || sr::t_internal || aco::g_rec_replaying || (!g_half_separation && !g_reconstruct) || !scene_stage || !buffers ||
      start > 2 || count <= 2 - start)
    return 0;
  const UINT i = 2 - start;
  if ((first && first[i]) || (lengths && lengths[i] < profile().cam.bytes / 16)) return 0;
  const std::lock_guard lk(g_mutex);
  if (!g_active) return 0;
  auto found = g_shadows.find({context, buffers[i]});
  if (found == g_shadows.end() || !found->second.valid) return 0;
  auto& shadow = found->second;
  if (!shadow.binding && (g_all.size() >= 4096 || !stage_camera(shadow))) return 0;
  auto& bindings = context == g_immediate ? g_immediate_bindings : g_deferred[context];
  if (std::find(bindings.begin(), bindings.end(), shadow.binding) == bindings.end()) {
    bindings.push_back(shadow.binding);
    if (g_reconstruct && context == g_immediate) upload({shadow.binding}, false);
  }
  output[i] = shadow.binding->copy.Get();
  offsets[i] = 0;
  sizes[i] = sizeof(Constants) / 16;
  return 1u << i;
}

void finish_list(ID3D11DeviceContext* context, ID3D11CommandList* list) {
  if (!g_active) return;
  const std::lock_guard lk(g_mutex);
  auto found = g_deferred.find(context);
  auto passes = g_deferred_passes.find(context);
  if (list && (found != g_deferred.end() || passes != g_deferred_passes.end()))
    g_lists[list] = {list, found != g_deferred.end() ? std::move(found->second) : Bindings{},
                    passes != g_deferred_passes.end() ? passes->second : 0};
  if (found != g_deferred.end()) g_deferred.erase(found);
  if (passes != g_deferred_passes.end()) g_deferred_passes.erase(passes);
}

void before_list(ID3D11DeviceContext* context, ID3D11CommandList* list) {
  // Native readback uses the original scope for the replay. SR reconstruction leaves those
  // hooks live, but none of its private commands may count as another game list.
  if (!g_active || context != g_immediate || (sr::t_internal && g_reconstruct)) return;
  ++g_executed;
  const std::lock_guard lk(g_mutex);
  auto found = g_lists.find(list);
  if (found == g_lists.end()) return;
  g_scene_passes |= found->second.passes;
  if (g_fix_shadow && !aco::g_rec_replaying && (found->second.passes & (1u << kLinearDepth))) {
    g_depth_camera_valid = found->second.bindings.size() == 1;
    if (g_depth_camera_valid)
      memcpy(g_depth_camera.data(), found->second.bindings.front()->native.data(), sizeof(Camera));
  }
  if (!found->second.bindings.empty()) {
    const auto depth_list = found->second.passes & (1u << kLinearDepth) ? list : nullptr;
    upload(found->second.bindings, aco::g_rec_replaying != 0, depth_list);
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
    if (context == g_immediate) g_scene_passes |= flag;
    else {
      const std::lock_guard lk(g_mutex);
      if (g_active) g_deferred_passes[context] |= flag;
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

void end_present() { g_presented_eyes = {}; }

bool fg_colors(IDXGISwapChain* chain, ID3D11Texture2D** left, ID3D11Texture2D** right) {
  if (!left || !right || left == right) return false;
  *left = *right = nullptr;
  if (!chain || chain != g_presented_eyes.chain) return false;
  g_presented_eyes.left.CopyTo(left);
  g_presented_eyes.right.CopyTo(right);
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
    g_immediate->CopySubresourceRegion(target, 0, 0, 0, 0, left, 0, nullptr);
    g_immediate->CopySubresourceRegion(target, 0, packed.Width / 2, 0, 0, right, 0, nullptr);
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
  frame.pack(lview.Get(), rview.Get());
  return SUCCEEDED(g_device->GetDeviceRemovedReason());
}

void resize() {
  end_present();
  g_eye_surfaces = {};
  if (!g_active) return;
  aco::rec_free(aco::rec_stop(false));
  stop(R"({"state":"failed","reason":"rendering mode changed during capture"})");
}

bool present(IDXGISwapChain* chain) {
  if (!g_scratch) return false;
  // The requested layout is tied to this window and can change when the glasses or stream move.
  const auto requested = stereo_display::requested(chain);
  const bool wide = sr::full_stream_target(chain);
  const bool wants_packed = wide ? requested == stereo_display::Layout::sbs && sr::full_stream_visible(chain)
                                 : requested == stereo_display::Layout::hsbs;
  if (g_continuous && (!wants_packed || g_half_separation != config().eye_offset_m ||
                       g_convergence != config().convergence_m)) {
    resize();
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
      g_reconstruct = !sr::stereo_native_frame();
      g_half_separation = config().eye_offset_m;
      g_convergence = config().convergence_m;
      g_tapping = false;
      g_fix_shadow = !g_reconstruct && profile().cam.bytes == sizeof(Camera);
      g_pack_remaining = g_packed = 0;
    }
  }
  if (!arm && !g_active) return false;
  sr::StereoExtent size{};
  if (!qualified_frame(chain, &size)) {
    if (g_continuous) {
      g_retry_after = 15;
      if (g_active) resize();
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
          : R"({"state":"failed","reason":"disable DLSS and native antialiasing before capture"})";
    }
    return false;
  }
  if (arm) {
    g_width = size.render_width;
    g_height = size.render_height;
    g_display_width = size.display_width;
    g_display_height = size.display_height;
    g_warm = 5;
    g_attempt = 0;
    g_last_lists = 0;
    g_executed = 0;
    g_scene_passes = 0;
    const std::lock_guard lk(g_mutex);
    if (g_reconstruct) sr::set_stereo_active(true);
    g_active = true;
    g_requested = false;
    return false;
  }
  if (size.render_width != g_width || size.render_height != g_height ||
      size.display_width != g_display_width || size.display_height != g_display_height) {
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

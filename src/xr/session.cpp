// The OpenXR side of the window view (docs/OPENXR.md).
//
// Why a device of its own: Proton's bridge holds DXVK's submission queue for the whole of xrEndFrame, and that is
// where DisplayXR waits for the display (about 1 s a frame on a hidden workspace). On the game's device that would
// stop the game's GPU work, from whatever thread it is called.
#include "xr/session.h"

#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "core/hook.h"
#include "core/log.h"
#include "core/vtidx.h"
#include "xr/eye_page.h"
#include "xr/eye_source.h"
#include "xr/runtime.h"

namespace aco {
HMODULE d3d11_system_module();
}

namespace aco::xr {
namespace {
using Microsoft::WRL::ComPtr;

// ---- the picture, from the game's thread to ours ---------------------------------------------------

constexpr int kSlots = 3;
struct Pictures {
  D3D11_TEXTURE2D_DESC desc{};
  struct Slot {
    ComPtr<ID3D11Texture2D> game, ours;
    HANDLE handle = nullptr;
    uint64_t ready = 0;  // `drawn` value of the game's copy
    uint64_t read = 0;   // `taken` value of our last copy from it
  } slot[kSlots];
  ComPtr<ID3D11Fence> drawn, drawn_ours, taken;
  HANDLE drawn_handle = nullptr;
  uint64_t frames = 0;
  int latest = -1, reading = -1;  // under g_lock
  ~Pictures() {
    for (auto& s : slot)
      if (s.handle) CloseHandle(s.handle);
    if (drawn_handle) CloseHandle(drawn_handle);
  }
};

struct Located {
  head::Eyes eyes;
  float width = 0;  // of the picture on the display, metres
  double at = -1;
};

enum class Phase { off, starting, running, failed };
std::mutex g_lock;
std::shared_ptr<Pictures> g_pictures;  // the newest set; the worker opens a new one when it changes
Located g_eyes;
std::string g_why;
std::atomic<Phase> g_phase{Phase::off};
std::atomic<uint32_t> g_run{0};  // the worker of an older number ends
std::atomic<uint64_t> g_shown{0}, g_frames{0}, g_skipped{0}, g_refused{0};
std::atomic<float> g_wait_ms{0}, g_end_ms{0};  // of xrWaitFrame and xrEndFrame, about the last 30 frames
std::atomic<int> g_state{0};

void copy_all(ID3D11DeviceContext* ctx, ID3D11Resource* to, ID3D11Resource* from) {
  // Past our own hooks: the stereo recorder would repeat the copy for the right eye.
  using Copy = void(STDMETHODCALLTYPE)(ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT, UINT, ID3D11Resource*,
                                       UINT, const D3D11_BOX*);
  orig<Copy>(ctx, vt::Context_CopySubresourceRegion)(ctx, to, 0, 0, 0, 0, from, 0, nullptr);
}

std::shared_ptr<Pictures> make_pictures(ID3D11Device* dev, const D3D11_TEXTURE2D_DESC& of) {
  auto p = std::make_shared<Pictures>();
  p->desc = of;
  D3D11_TEXTURE2D_DESC d{};
  d.Width = of.Width;
  d.Height = of.Height;
  d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
  d.Format = of.Format;
  d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  d.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
  ComPtr<ID3D11Device5> dev5;
  HRESULT hr = dev->QueryInterface(IID_PPV_ARGS(&dev5));
  if (SUCCEEDED(hr)) hr = dev5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&p->drawn));
  if (SUCCEEDED(hr)) hr = p->drawn->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &p->drawn_handle);
  for (auto& s : p->slot) {
    ComPtr<IDXGIResource1> r;
    if (SUCCEEDED(hr)) hr = dev->CreateTexture2D(&d, nullptr, &s.game);
    if (SUCCEEDED(hr)) hr = s.game.As(&r);
    if (SUCCEEDED(hr)) hr = r->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &s.handle);
  }
  if (FAILED(hr)) {
    ACO_LOG("openxr: sharing %ux%u pictures (format %d) failed: 0x%08lx", d.Width, d.Height, d.Format, hr);
    return nullptr;
  }
  return p;
}

// ---- the session -----------------------------------------------------------------------------------

struct Session {
  const uint32_t run;
  const ComPtr<ID3D11Device> game;
  char gpu[128] = "";
  Runtime rt;
  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11Device5> dev5;
  ComPtr<ID3D11DeviceContext> ctx;
  ComPtr<ID3D11DeviceContext4> ctx4;
  XrSession session = XR_NULL_HANDLE;
  XrSpace space = XR_NULL_HANDLE;
  XrSwapchain chain = XR_NULL_HANDLE;
  std::vector<XrSwapchainImageD3D11KHR> images;
  DXGI_FORMAT format{};
  bool convert = false, begun = false, over = false, has_picture = false, shown_once = false;
  double bad_since = -1;  // xrEndFrame has failed since
  std::shared_ptr<Pictures> pictures;
  uint64_t shown = 0, taken = 0;
  ComPtr<ID3D11VertexShader> vs;
  ComPtr<ID3D11PixelShader> ps;
  std::string why;

  Session(uint32_t r, ComPtr<ID3D11Device> g) : run(r), game(std::move(g)) {}
  ~Session() {
    if (chain) rt.DestroySwapchain(chain);
    if (space) rt.DestroySpace(space);
    if (session) rt.DestroySession(session);
    rt.close();
  }
  bool wanted() const { return g_run.load(std::memory_order_acquire) == run; }
  bool fail(const std::string& what) {
    why = what;
    return false;
  }
  bool ok(XrResult r, const char* what) {
    if (XR_SUCCEEDED(r)) return true;
    why = std::string(what) + " failed (" + std::to_string(r) + ")";
    return false;
  }

  bool start() {
    if (!rt.open(why)) return false;
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC ad{};
    if (FAILED(game.As(&dxgi)) || FAILED(dxgi->GetAdapter(&adapter)) || FAILED(adapter->GetDesc(&ad)))
      return fail("the game's adapter is unknown");
    WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, gpu, sizeof(gpu) - 1, nullptr, nullptr);
    XrGraphicsRequirementsD3D11KHR needs{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR};
    if (!ok(rt.GetD3D11GraphicsRequirements(rt.instance, rt.system, &needs), "xrGetD3D11GraphicsRequirementsKHR")) return false;
    if (memcmp(&needs.adapterLuid, &ad.AdapterLuid, sizeof(LUID)))
      return fail("the OpenXR runtime runs on another GPU than the game");
    // The system's d3d11 (DXVK), not our proxy: the bridge asks the device for DXVK's interop interface.
    auto create = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(
        reinterpret_cast<void*>(GetProcAddress(d3d11_system_module(), "D3D11CreateDevice")));
    const D3D_FEATURE_LEVEL level = std::max(needs.minFeatureLevel, D3D_FEATURE_LEVEL_11_0);
    if (!create || FAILED(create(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &dev,
                                 nullptr, &ctx)) ||
        FAILED(dev.As(&dev5)) || FAILED(ctx.As(&ctx4)))
      return fail("no D3D11 device for the session");
    XrGraphicsBindingD3D11KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR, nullptr, dev.Get()};
    const XrSessionCreateInfo info{XR_TYPE_SESSION_CREATE_INFO, &binding, 0, rt.system};
    const XrResult made = rt.CreateSession(rt.instance, &info, &session);
    if (XR_FAILED(made)) {
      session = XR_NULL_HANDLE;
      ok(made, "xrCreateSession");
      // DisplayXR puts its picture into the game's X11 window.
      if (made == XR_ERROR_RUNTIME_FAILURE || made == XR_ERROR_INITIALIZATION_FAILED)
        why += ": with DisplayXR the game has to run on Xwayland (PROTON_ENABLE_WAYLAND=0)";
      return false;
    }
    const XrReferenceSpaceCreateInfo local{XR_TYPE_REFERENCE_SPACE_CREATE_INFO, nullptr, XR_REFERENCE_SPACE_TYPE_LOCAL,
                                           {{0, 0, 0, 1}, {0, 0, 0}}};
    return ok(rt.CreateReferenceSpace(session, &local, &space), "xrCreateReferenceSpace");
  }

  // The runtime's swapchain for this size and format of picture.
  bool make_chain(const D3D11_TEXTURE2D_DESC& d) {
    if (chain) {
      rt.DestroySwapchain(chain);
      chain = XR_NULL_HANDLE;
    }
    uint32_t n = 0;
    rt.EnumerateSwapchainFormats(session, 0, &n, nullptr);
    std::vector<int64_t> offered(n);
    rt.EnumerateSwapchainFormats(session, n, &n, offered.data());
    const auto has = [&](DXGI_FORMAT f) { return std::find(offered.begin(), offered.end(), int64_t(f)) != offered.end(); };
    const bool rgba = d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                      d.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS;
    const bool bgra = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                      d.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS;
    // Same bits, named sRGB: a plain copy. Anything else is drawn into an sRGB image.
    convert = !(rgba && has(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)) && !(bgra && has(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB));
    format = bgra && !convert ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
             : has(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    if (!has(format)) return fail("the runtime offers no sRGB image");
    const XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO, nullptr, 0,
                                     XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT,
                                     int64_t(format), 1, d.Width, d.Height, 1, 1, 1};
    if (!ok(rt.CreateSwapchain(session, &info, &chain), "xrCreateSwapchain")) return chain = XR_NULL_HANDLE, false;
    rt.EnumerateSwapchainImages(chain, 0, &n, nullptr);
    images.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR, nullptr, nullptr});
    if (!ok(rt.EnumerateSwapchainImages(chain, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data())),
            "xrEnumerateSwapchainImages"))
      return false;
    if (convert && !make_shaders()) return fail("no shader for this picture format");
    ACO_LOG("openxr: %ux%u pictures, format %d, %u images%s", d.Width, d.Height, d.Format, n, convert ? ", converted" : "");
    return true;
  }

  bool make_shaders() {
    if (vs && ps) return true;
    static const char source[] = R"(
Texture2D<float4> picture : register(t0);
float4 vs(uint i : SV_VertexID) : SV_Position { return float4(i == 1 ? 3 : -1, i == 2 ? -3 : 1, 0, 1); }
float4 ps(float4 p : SV_Position) : SV_Target {
  float3 c = saturate(picture.Load(int3(p.xy, 0)).rgb);  // as displayed; the target encodes it again
  return float4(c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4), 1);
})";
    HMODULE lib = LoadLibraryA("d3dcompiler_47.dll");
    auto compile = lib ? reinterpret_cast<pD3DCompile>(reinterpret_cast<void*>(GetProcAddress(lib, "D3DCompile"))) : nullptr;
    ComPtr<ID3DBlob> v, p;
    return compile && SUCCEEDED(compile(source, sizeof(source) - 1, "openxr", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &v, nullptr)) &&
           SUCCEEDED(compile(source, sizeof(source) - 1, "openxr", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &p, nullptr)) &&
           SUCCEEDED(dev->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &vs)) &&
           SUCCEEDED(dev->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &ps));
  }

  bool open_pictures(const std::shared_ptr<Pictures>& p) {
    HRESULT hr = dev5->OpenSharedFence(p->drawn_handle, IID_PPV_ARGS(&p->drawn_ours));
    for (auto& s : p->slot)
      if (SUCCEEDED(hr)) hr = dev5->OpenSharedResource1(s.handle, IID_PPV_ARGS(&s.ours));
    ComPtr<ID3D11Fence> done;
    if (SUCCEEDED(hr)) hr = dev5->CreateFence(taken, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&done));
    if (FAILED(hr)) return fail("the shared pictures can't be opened");
    {
      std::lock_guard guard(g_lock);
      p->taken = done;
    }
    pictures = p;
    shown = 0;
    has_picture = false;
    return make_chain(p->desc);
  }

  void draw(ID3D11Texture2D* from, ID3D11Texture2D* to, const D3D11_TEXTURE2D_DESC& d) {
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11RenderTargetView> rtv;
    const D3D11_RENDER_TARGET_VIEW_DESC rd{format, D3D11_RTV_DIMENSION_TEXTURE2D, {}};
    if (FAILED(dev->CreateShaderResourceView(from, nullptr, &srv)) || FAILED(dev->CreateRenderTargetView(to, &rd, &rtv))) return;
    const D3D11_VIEWPORT port{0, 0, float(d.Width), float(d.Height), 0, 1};
    ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    ctx->RSSetViewports(1, &port);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs.Get(), nullptr, 0);
    ctx->PSSetShader(ps.Get(), nullptr, 0);
    ctx->PSSetShaderResources(0, 1, srv.GetAddressOf());
    ctx->Draw(3, 0);
    ctx->ClearState();
  }

  // The newest picture into the runtime's next image, if there is a new one.
  bool take_picture() {
    int i;
    uint64_t ready;
    {
      std::lock_guard guard(g_lock);
      i = pictures->latest;
      if (i < 0 || pictures->slot[i].ready == shown) return true;
      ready = pictures->slot[i].ready;
      pictures->reading = i;
    }
    auto& slot = pictures->slot[i];
    uint32_t image = 0;
    const XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
    bool good = ok(rt.AcquireSwapchainImage(chain, nullptr, &image), "xrAcquireSwapchainImage");
    if (good) {
      good = ok(rt.WaitSwapchainImage(chain, &wait), "xrWaitSwapchainImage");
      if (good) {
        ctx4->Wait(pictures->drawn_ours.Get(), ready);
        if (convert) draw(slot.ours.Get(), images[image].texture, pictures->desc);
        else copy_all(ctx.Get(), images[image].texture, slot.ours.Get());
        ctx4->Signal(pictures->taken.Get(), ++taken);
      }
      good &= ok(rt.ReleaseSwapchainImage(chain, nullptr), "xrReleaseSwapchainImage");
    }
    std::lock_guard guard(g_lock);
    slot.read = taken;
    pictures->reading = -1;
    if (!good) return false;
    shown = ready;
    has_picture = true;
    ++g_shown;
    return true;
  }

  void events() {
    XrEventDataBuffer e{XR_TYPE_EVENT_DATA_BUFFER};
    while (rt.PollEvent(rt.instance, &e) == XR_SUCCESS) {
      if (e.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) over = true, why = "the runtime went away";
      if (e.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
        const auto state = reinterpret_cast<const XrEventDataSessionStateChanged*>(&e)->state;
        g_state = state;
        if (state == XR_SESSION_STATE_READY) {
          const XrSessionBeginInfo info{XR_TYPE_SESSION_BEGIN_INFO, nullptr, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO};
          begun = ok(rt.BeginSession(session, &info), "xrBeginSession");
          over |= !begun;
        } else if (state == XR_SESSION_STATE_STOPPING) {
          rt.EndSession(session);
          begun = false;
        } else if (state == XR_SESSION_STATE_EXITING || state == XR_SESSION_STATE_LOSS_PENDING) {
          over = true;
          if (wanted()) why = "the runtime ended the session";
        }
      }
      e = {XR_TYPE_EVENT_DATA_BUFFER};
    }
  }

  static void average(std::atomic<float>& ms, double since) { ms = ms + (float((seconds() - since) * 1000) - ms) / 30; }

  bool frame() {
    XrFrameState state{XR_TYPE_FRAME_STATE};
    const double before = seconds();
    if (!ok(rt.WaitFrame(session, nullptr, &state), "xrWaitFrame") || !ok(rt.BeginFrame(session, nullptr), "xrBeginFrame"))
      return false;
    average(g_wait_ms, before);
    // The picture is a window one unit high at the space's origin: the views are then the eyes from the window's
    // centre in window heights, and the raw result says how high it is and whether a viewer is seen (the view
    // state's flags don't).
    const XrDisplayRigDXR rig{XR_TYPE_DISPLAY_RIG_DXR, nullptr, {{0, 0, 0, 1}, {0, 0, 0}}, 1, 1, 1, 1};
    const XrViewLocateInfo where{XR_TYPE_VIEW_LOCATE_INFO, &rig, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                 state.predictedDisplayTime, space};
    XrViewDisplayRawDXR raw{};
    raw.type = XR_TYPE_VIEW_DISPLAY_RAW_DXR;
    XrViewState flags{XR_TYPE_VIEW_STATE, &raw, 0};
    XrView view[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t count = 0;
    const bool located = XR_SUCCEEDED(rt.LocateViews(session, &where, &flags, 2, &count, view)) && count == 2 &&
                         (flags.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT);
    if (located && (flags.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT)) {
      Located found{{}, raw.canvasSizeMeters.width, seconds()};
      found.eyes.tracking = raw.isTracking;
      const float h = raw.canvasSizeMeters.height;
      const float l[3] = {view[0].pose.position.x * h, view[0].pose.position.y * h, view[0].pose.position.z * h};
      const float r[3] = {view[1].pose.position.x * h, view[1].pose.position.y * h, view[1].pose.position.z * h};
      if (eye_at(l, found.eyes.left) && eye_at(r, found.eyes.right)) {
        std::lock_guard guard(g_lock);
        g_eyes = found;
      }
    }
    const bool show = state.shouldRender && located;
    const bool taken_over = !show || take_picture();
    const bool drawn = show && taken_over && has_picture;
    XrCompositionLayerProjectionView shows[2];
    const int32_t half = int32_t(pictures->desc.Width / 2);
    for (int eye = 0; eye < 2; ++eye) {
      shows[eye] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW, nullptr, view[eye].pose, view[eye].fov, {}};
      shows[eye].subImage.swapchain = chain;
      shows[eye].subImage.imageRect = {{eye * half, 0}, {half, int32_t(pictures->desc.Height)}};
    }
    const XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION, nullptr, 0, space, 2, shows};
    const auto* base = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&layer);
    const XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO, nullptr, state.predictedDisplayTime,
                             XR_ENVIRONMENT_BLEND_MODE_OPAQUE, drawn ? 1u : 0u, drawn ? &base : nullptr};
    ++g_frames;
    const double ending = seconds();
    const XrResult ended = rt.EndFrame(session, &end);
    average(g_end_ms, ending);
    if (ended == XR_ERROR_RUNTIME_FAILURE) {
      // DisplayXR says this for a frame its window had no image for, as on a hidden workspace with
      // DXR_VK_ACQUIRE_TIMEOUT_MS set. The session lives on. One that never showed anything is given up.
      ++g_refused;
      if (bad_since < 0) bad_since = seconds();
      if (!shown_once && seconds() - bad_since > 5) return ok(ended, "xrEndFrame");
      Sleep(10);
      return taken_over;
    }
    bad_since = -1;
    shown_once |= drawn && XR_SUCCEEDED(ended);
    return ok(ended, "xrEndFrame") && taken_over;
  }

  // Until it isn't wanted any more (true) or something fails (false, `why`).
  bool loop() {
    bool asked = false;
    double leave = 0;
    while (!over) {
      events();
      if (!wanted()) {
        if (!asked) {
          asked = true;
          leave = seconds() + 1;
          if (!begun || XR_FAILED(rt.RequestExitSession(session))) return true;
        }
        if (seconds() > leave) return true;
      }
      std::shared_ptr<Pictures> now;
      {
        std::lock_guard guard(g_lock);
        now = g_pictures;
      }
      if (now && now != pictures && !open_pictures(now)) return false;
      if (!begun || !pictures) Sleep(10);
      else if (!frame()) return false;
    }
    return !wanted();
  }
};

void worker(uint32_t run, ComPtr<ID3D11Device> game) {
  static std::mutex one;  // a session that is still ending goes first
  std::lock_guard only(one);
  auto s = std::make_unique<Session>(run, std::move(game));
  if (!s->wanted()) return;
  const bool started = s->start();
  if (started && s->wanted()) {
    ACO_LOG("openxr: session on %s, %s", s->rt.name.c_str(), s->gpu);
    g_phase = Phase::running;
  }
  const bool good = started && s->loop();
  const std::string why = s->why;
  s.reset();
  std::lock_guard guard(g_lock);
  g_eyes = {};
  if (g_run.load() != run) {
    if (started) ACO_LOG("openxr: session ended");
    return;
  }
  if (!good) {
    ACO_LOG("openxr: off: %s", why.c_str());
    g_why = why;
    g_pictures.reset();
    g_phase = Phase::failed;
  }
}
}  // namespace

void session_show(ID3D11Device* dev, ID3D11DeviceContext* imm, ID3D11Texture2D* picture) {
  const Phase phase = g_phase.load(std::memory_order_acquire);
  if (phase == Phase::failed) return;
  D3D11_TEXTURE2D_DESC d;
  picture->GetDesc(&d);
  std::shared_ptr<Pictures> p;
  {
    std::lock_guard guard(g_lock);
    p = g_pictures;
  }
  if (!p || p->desc.Width != d.Width || p->desc.Height != d.Height || p->desc.Format != d.Format) {
    p = d.SampleDesc.Count == 1 ? make_pictures(dev, d) : nullptr;
    if (!p) {
      g_phase = Phase::failed;
      ++g_run;
      return;
    }
    std::lock_guard guard(g_lock);
    g_pictures = p;
  }
  if (phase == Phase::off) {
    g_phase = Phase::starting;
    std::thread(worker, ++g_run, ComPtr<ID3D11Device>(dev)).detach();
  }
  // A slot nobody reads and that isn't the one to show next. None = the display is slower: leave this picture out.
  int free = -1;
  {
    std::lock_guard guard(g_lock);
    const uint64_t done = p->taken ? p->taken->GetCompletedValue() : 0;
    for (int i = 0; i < kSlots && free < 0; ++i)
      if (i != p->latest && i != p->reading && p->slot[i].read <= done) free = i;
  }
  ComPtr<ID3D11DeviceContext4> ctx4;
  if (free < 0 || FAILED(imm->QueryInterface(IID_PPV_ARGS(&ctx4)))) {
    ++g_skipped;
    return;
  }
  copy_all(imm, p->slot[free].game.Get(), picture);
  const uint64_t ready = ++p->frames;
  ctx4->Signal(p->drawn.Get(), ready);
  imm->Flush();
  std::lock_guard guard(g_lock);
  p->slot[free].ready = ready;
  p->latest = free;
}

void session_stop() {
  if (g_phase.exchange(Phase::off) == Phase::off) return;
  ++g_run;
  std::lock_guard guard(g_lock);
  g_pictures.reset();
  g_why.clear();
}

bool session_eyes(const head::Eyes& rest, head::Eyes& out) {
  static std::mutex lock;
  static EyeHold hold;
  static bool seen = false;
  Located last;
  {
    std::lock_guard guard(g_lock);
    last = g_eyes;
  }
  std::lock_guard guard(lock);
  const double now = seconds();
  const bool have = last.at >= 0 && now - last.at < .5;
  seen |= have;
  if (!seen || g_phase.load() != Phase::running) return seen = false, hold = {}, false;
  out = hold.step(have ? &last.eyes : nullptr, rest, now);
  return true;
}

float session_width() {
  std::lock_guard guard(g_lock);
  return g_eyes.width;
}

std::string session_status() {
  static const char* const names[] = {"off", "starting", "running", "failed"};
  std::lock_guard guard(g_lock);
  std::string why;
  for (char c : g_why)
    if (c != '"' && c != '\\' && c >= ' ') why += c;
  char b[600];
  snprintf(b, sizeof(b),
           "{\"session\":\"%s\",\"why\":\"%s\",\"state\":%d,\"frames\":%llu,\"pictures\":%llu,\"left_out\":%llu,\"refused\":%llu,"
           "\"wait_ms\":%.2f,\"end_ms\":%.2f,\"tracking\":%s,\"eyes_mm\":[%.1f,%.1f,%.1f,%.1f,%.1f,%.1f]}",
           names[int(g_phase.load())], why.c_str(), g_state.load(), (unsigned long long)g_frames.load(),
           (unsigned long long)g_shown.load(), (unsigned long long)g_skipped.load(),
           (unsigned long long)g_refused.load(), g_wait_ms.load(), g_end_ms.load(), g_eyes.eyes.tracking ? "true" : "false",
           g_eyes.eyes.left.x * 1000, g_eyes.eyes.left.y * 1000, g_eyes.eyes.left.z * 1000, g_eyes.eyes.right.x * 1000,
           g_eyes.eyes.right.y * 1000, g_eyes.eyes.right.z * 1000);
  return b;
}
}  // namespace aco::xr

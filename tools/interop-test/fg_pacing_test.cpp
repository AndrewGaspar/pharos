// How long does the game's thread wait with Frame Generation, inline and through the present thread, flat and in
// 3D? A stand-in for a D3D11 port: this program does a fixed amount of CPU work per frame, draws a moving bar and
// hands the frame to the ports' own src/fg/fg_d3d12.cpp, which runs the real DLSS-G. src/core/waits.cpp counts.
// Built and run by tools/interop-test/fg_pacing_test.sh.
#include <windows.h>
#include <d3d11_1.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "core/config.h"
#include "core/log.h"
#include "core/waits.h"
#include "dlss/upscaler.h"
#include "fg/fg_d3d12.h"
#include "fsr/fsr.h"
#include "ports/anvil11_hdr_fg_capture.h"
#include "ports/anvil11_sr.h"
#include "reflex/reflex.h"
#include "core/frame_metrics.h"

using namespace aco;
using Microsoft::WRL::ComPtr;

// What the ports provide.
static Config g_cfg;
namespace anvil11::fg {
const aco::Config& settings() { return g_cfg; }
int bootstrap_delay_ms() { return 0; }
}
namespace anvil11::sr {
thread_local bool t_internal = false;
bool nvapi_adapter() { return true; }
UINT selected_adapter_vendor() { return 0x10de; }
}
namespace anvil11::hdr_fg_capture {
std::atomic<bool> active{false}, pq_active{false};
void pq_inputs(uint64_t, uint64_t, unsigned, ID3D11Texture2D*, ID3D11Texture2D*, ID3D11Texture2D*) {}
void pq_generated(uint64_t, unsigned, ID3D11Texture2D*) {}
uint64_t before(IDXGISwapChain*, ID3D11Texture2D*, uint64_t, unsigned, unsigned) { return 0; }
void after(uint64_t, HRESULT) {}
}
namespace aco {
bool lab_active() { return true; }
void frame_metrics_present(FrameKind, int64_t, int64_t, int64_t) {}
namespace fsr {
void fg_start(ID3D11Device*, uint32_t, int) {}
Status fg_status() { return Status::failed; }
const char* fg_error() { return "not in this test"; }
bool fg_dispatch(ID3D11DeviceContext*, const FgFrame&) { return false; }
bool fg_gpu_ms(double*, double*, double*, uint32_t*) { return false; }
void fg_release() {}
}
static std::atomic<uint64_t> g_slept{0};
unsigned long long reflex_wait_us() { return g_slept; }
}

static int64_t now_us() {
  LARGE_INTEGER f, c;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&c);
  return int64_t(double(c.QuadPart) * 1e6 / double(f.QuadPart));
}
static void check(HRESULT hr, const char* what) {
  if (SUCCEEDED(hr)) return;
  printf("%s failed: %#lx\n", what, hr);
  ExitProcess(1);
}
static HRESULT STDMETHODCALLTYPE present(IDXGISwapChain* sc, UINT sync, UINT flags) {
  const waits::Scope timer(waits::Site::present);
  return sc->Present(sync, flags);
}
// The ports' frame limiter (reflex.cpp, cpu_limit).
static void limit(float fps) {
  static int64_t next = 0;
  if (fps < 1) { next = 0; return; }
  const waits::Scope timer(waits::Site::reflex);
  const int64_t interval = int64_t(1e6 / fps), start = now_us();
  if (!next || start - next > interval) next = start;
  for (int64_t left; (left = next - now_us()) > 0;)
    if (left > 1500) Sleep(DWORD((left - 1000) / 1000));
  next += interval;
  g_slept += uint64_t(now_us() - start);
}

struct Eye {
  ComPtr<ID3D11Texture2D> color, hudless, depth, mv;
  ComPtr<ID3D11RenderTargetView> color_view, depth_view, mv_view;
};
static ComPtr<ID3D11Device> g_dev;
static ComPtr<ID3D11DeviceContext> g_imm;
static ComPtr<ID3D11DeviceContext1> g_imm1;
static ComPtr<ID3D11Texture2D> texture(UINT w, UINT h, DXGI_FORMAT f, ComPtr<ID3D11RenderTargetView>* view) {
  D3D11_TEXTURE2D_DESC d{w, h, 1, 1, f, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, 0};
  ComPtr<ID3D11Texture2D> t;
  check(g_dev->CreateTexture2D(&d, nullptr, &t), "texture");
  if (view) check(g_dev->CreateRenderTargetView(t.Get(), nullptr, view->ReleaseAndGetAddressOf()), "view");
  return t;
}
static bool compose(ID3D11Texture2D* dst, ID3D11Texture2D* left, ID3D11Texture2D* right) {
  D3D11_TEXTURE2D_DESC d{};
  left->GetDesc(&d);
  g_imm->CopySubresourceRegion(dst, 0, 0, 0, 0, left, 0, nullptr);
  g_imm->CopySubresourceRegion(dst, 0, d.Width, 0, 0, right, 0, nullptr);
  return true;
}
static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }

// fg_pacing_test <3d 0|1> <fg off|inline|thread> <work ms> <target Hz> <seconds> [multiplier] [trace]
int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  if (argc < 6) return 2;
  const bool stereo = atoi(argv[1]), fg = strcmp(argv[2], "off") != 0, threaded = !strcmp(argv[2], "thread");
  const double work = atof(argv[3]), seconds = atof(argv[5]);
  const bool trace = argc > 7 && !strcmp(argv[7], "trace");
  g_cfg.fg_mode = "d3d12";
  g_cfg.fg_present_thread = threaded;
  g_cfg.fg_toggle_key = "none";
  g_cfg.fg_camera_unjitter = false;
  g_cfg.fg_backend = "dlss";
  g_cfg.fg_count = argc > 6 ? atoi(argv[6]) : 2;
  g_cfg.fg_target_hz = float(atof(argv[4]));
  if (trace) g_cfg.fg_trace_presents = 240, g_cfg.fg_trace_shots = 60;
  log_init(L"fg_pacing_test.log");
  const UINT ew = 1920, h = 1080, w = stereo ? 2 * ew : ew, rw = 1280, rh = 720;
  WNDCLASSW wc{};
  wc.lpfnWndProc = proc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"fg_pacing_test";
  RegisterClassW(&wc);
  const HWND window = CreateWindowExW(0, wc.lpszClassName, wc.lpszClassName, WS_POPUP | WS_VISIBLE, 0, 0, w, h, nullptr, nullptr,
                                      wc.hInstance, nullptr);
  DXGI_SWAP_CHAIN_DESC d{};
  d.BufferDesc = {w, h, {0, 0}, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED, DXGI_MODE_SCALING_UNSPECIFIED};
  d.SampleDesc.Count = 1;
  d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT | DXGI_USAGE_SHADER_INPUT;
  d.BufferCount = 2;
  d.OutputWindow = window;
  d.Windowed = TRUE;
  d.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
  ComPtr<IDXGISwapChain> sc;
  check(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d, &sc,
                                      &g_dev, nullptr, &g_imm), "device");
  check(g_imm.As(&g_imm1), "context 1");
  Eye eye[2];
  for (auto& e : eye) {
    e.color = texture(ew, h, d.BufferDesc.Format, &e.color_view);
    e.hudless = texture(ew, h, d.BufferDesc.Format, nullptr);
    e.depth = texture(rw, rh, DXGI_FORMAT_R32_FLOAT, &e.depth_view);
    e.mv = texture(rw, rh, DXGI_FORMAT_R16G16_FLOAT, &e.mv_view);
  }
  FgCamera cam{};
  cam.valid = true;
  for (int i = 0; i < 3; ++i) cam.view_to_world[i][i] = 1;
  const float near_z = 0.1f, sy = 1.7f, sx = sy * float(h) / float(ew);  // reversed z, no far plane
  cam.clip_to_view[0][0] = 1 / sx, cam.clip_to_view[1][1] = 1 / sy, cam.clip_to_view[2][3] = -1, cam.clip_to_view[3][2] = 1 / near_z;
  cam.prev_view_proj[0][0] = sx, cam.prev_view_proj[1][1] = sy, cam.prev_view_proj[2][3] = near_z, cam.prev_view_proj[3][2] = -1;

  constexpr UINT bar = 96, move = 16;
  const auto draw = [&](Eye& e, UINT x) {
    const float back[] = {.1f, .12f, .15f, 1}, front[] = {.9f, .5f, .1f, 1}, far_z[] = {.001f, 0, 0, 0}, close_z[] = {.02f, 0, 0, 0};
    const float still[] = {0, 0, 0, 0}, moved[] = {-float(move) / float(ew), 0, 0, 0};
    const D3D11_RECT full{LONG(x), 300, LONG(x + bar), 780};
    const D3D11_RECT small{LONG(x * rw / ew), 200, LONG((x + bar) * rw / ew), 520};
    g_imm->ClearRenderTargetView(e.color_view.Get(), back);
    g_imm1->ClearView(e.color_view.Get(), front, &full, 1);
    g_imm->ClearRenderTargetView(e.depth_view.Get(), far_z);
    g_imm1->ClearView(e.depth_view.Get(), close_z, &small, 1);
    g_imm->ClearRenderTargetView(e.mv_view.Get(), still);
    g_imm1->ClearView(e.mv_view.Get(), moved, &small, 1);
    g_imm->CopyResource(e.hudless.Get(), e.color.Get());
  };
  const int64_t start = now_us();
  int64_t counted = 0;
  uint64_t frames = 0, counted_frames = 0;
  while (now_us() - start < int64_t((seconds + 12) * 1e6)) {
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
    for (const int64_t until = now_us() + int64_t(work * 1000); now_us() < until;) YieldProcessor();
    ++frames;
    const UINT x = UINT(frames * move % (ew - bar));
    ComPtr<ID3D11Texture2D> target;
    if (threaded) target.Attach(fg12_ensure_proxy(sc.Get()));
    else check(sc->GetBuffer(0, IID_PPV_ARGS(&target)), "buffer");
    for (unsigned i = 0; i < (stereo ? 2u : 1u); ++i) draw(eye[i], x + i * 8);
    if (stereo) compose(target.Get(), eye[0].color.Get(), eye[1].color.Get());
    else g_imm->CopyResource(target.Get(), eye[0].color.Get());

    // After 12 s everything has started; from then on the figures count.
    const bool counting = now_us() - start > 12000000;
    if (counting && !counted) {
      counted = now_us(), counted_frames = frames;
      if (trace) fclose(_wfopen((out_dir() + L"\\fgtrace-start").c_str(), L"w"));
    }
    waits::frame(counting, !fg12_generating() ? "no generated frames" : threaded ? "present thread" : "inline");
    HRESULT hr = S_OK;
    bool shown = false;
    if (fg) {
      const waits::Scope timer(waits::Site::generate);
      FgStereoInputs pair{};
      for (unsigned i = 0; i < 2; ++i) {
        auto& in = pair.eye[i];
        in.mv = eye[i].mv.Get(), in.depth = eye[i].depth.Get(), in.hudless = eye[i].hudless.Get();
        in.render_w = rw, in.render_h = rh, in.frame = frames, in.cam = cam;
        pair.color[i] = eye[i].color.Get();
      }
      pair.compose = compose;
      if (stereo && threaded) {
        FgPair queued{};
        queued.wanted = true;
        queued.matched = fg12_stereo_matched(pair);
        for (unsigned i = 0; i < 2; ++i) queued.eye[i] = pair.eye[i], queued.color[i] = pair.color[i];
        shown = fg12_present_pair(sc.Get(), 0, 0, present, &hr, frames, queued);
      } else if (stereo) {
        shown = fg12_present_stereo(sc.Get(), 0, 0, present, &hr, frames, pair);
      } else {
        shown = fg12_present(sc.Get(), 0, 0, present, &hr, frames, &pair.eye[0]);
      }
    }
    if (!shown) {
      fg12_flush_proxy(sc.Get());
      hr = present(sc.Get(), 0, 0);
    }
    check(hr, "Present");
    limit(fg ? fg12_auto_cap() : g_cfg.fg_target_hz);
  }
  printf("%s, FG %s, work %.1f ms: %.1f rendered fps\n", stereo ? "3D 3840x1080" : "flat 1920x1080", argv[2], work,
         double(frames - counted_frames) * 1e6 / double(now_us() - counted));
  fflush(nullptr);
  ExitProcess(0);
}

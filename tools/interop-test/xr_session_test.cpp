// A stand-in game for src/xr/session.cpp and src/xr/eye_source.cpp: a D3D11 window whose picture is side by side
// (left eye red, right eye blue, a white bar per eye), handed to session_show before each Present as Pharos does.
// XT_PHAROS=1: the Pharos DLL next to this program does the handing over, by its pharos.ini.
// XT_SCENE=1: points in the space around the screen instead, drawn for the viewer's eyes (xr_monado_test.py).
// Run by xr_session_test.py on DisplayXR with simulated eyes. Also right without any runtime: it just plays on.
// x86_64-w64-mingw32-g++ -std=c++20 -O2 -Isrc -Ithird_party/OpenXR-SDK-1.1.49/include -DNOMINMAX -DWIN32_LEAN_AND_MEAN
//   -D__USE_MINGW_ANSI_STDIO=1 tools/interop-test/xr_session_test.cpp src/xr/{session,runtime,eye_source}.cpp
//   src/core/{hook,vtidx,log,unix_env}.cpp -mwindows -static -ldxguid -luuid -lole32 -ladvapi32 -ld3d11 -o build/xt/xr_session_test.exe
#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "core/log.h"
#include "xr/eye_source.h"
#include "xr/session.h"

using Microsoft::WRL::ComPtr;
using namespace aco;
namespace aco {
HMODULE d3d11_system_module() { return GetModuleHandleA("d3d11.dll"); }
}
static bool g_quit = false;
static LRESULT CALLBACK proc(HWND w, UINT m, WPARAM a, LPARAM b) {
  if (m == WM_KEYDOWN) logf("key %x", unsigned(a));
  if (m == WM_CLOSE) return g_quit = true, 0;
  return DefWindowProcA(w, m, a, b);
}
static int env(const char* name, int fallback) {
  const char* v = getenv(name);
  return v ? atoi(v) : fallback;
}

// XT_WINDOWS, without any OpenXR: every second another device with a window and a swapchain of its own.
static void windows() {
  while (!g_quit) {
    HWND wnd = CreateWindowA("xt", "second", WS_POPUP | WS_VISIBLE, 0, 0, 3840, 2160, nullptr, nullptr, nullptr, nullptr);
    DXGI_SWAP_CHAIN_DESC d{};
    d.BufferCount = 3;
    d.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.OutputWindow = wnd;
    d.SampleDesc.Count = 1;
    d.Windowed = TRUE;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    {
      ComPtr<IDXGISwapChain> sc;
      ComPtr<ID3D11Device> dev;
      ComPtr<ID3D11DeviceContext> imm;
      const HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                                       &d, &sc, &dev, nullptr, &imm);
      logf("a second window: %lx", hr);
      for (const double end = xr::seconds() + .6; sc && xr::seconds() < end; sc->Present(1, 0))
        for (MSG m; PeekMessageA(&m, nullptr, 0, 0, PM_REMOVE);) DispatchMessageA(&m);
    }
    DestroyWindow(wnd);
    Sleep(300);
  }
}

// XT_CONTROL: a file whose words can change while the game runs.
static std::string control() {
  static const char* const path = getenv("XT_CONTROL");
  char b[200] = "";
  if (FILE* f = path ? fopen(path, "r") : nullptr) {
    if (!fgets(b, sizeof(b), f)) b[0] = 0;
    fclose(f);
  }
  return b;
}
static float number(const std::string& in, const char* name, float fallback) {
  const size_t at = in.find(name);
  return at == std::string::npos ? fallback : float(atof(in.c_str() + at + strlen(name)));
}

// Points around the screen, metres from its centre, each a square of its own colour where the line from the eye
// to it crosses the glass. A green frame is on the glass itself.
static const struct { head::Vec3 at; float color[4]; } kPoints[] = {
    {{-.2f, .1f, 0}, {1, 1, 0, 1}}, {{0, -.1f, -1}, {0, 1, 1, 1}}, {{2, 1.5f, -20}, {1, 0, 1, 1}}, {{.1f, .15f, .3f}, {1, 1, 1, 1}}};
static void draw_scene(ID3D11DeviceContext1* ctx, ID3D11RenderTargetView* rtv, UINT w, UINT h, xr::Layout layout, const head::Eyes& eyes, float width) {
  const int panes = layout == xr::Layout::flat ? 1 : 2;
  const float pane = float(w) / panes, high = width * h / (layout == xr::Layout::full ? pane : float(w));
  const float dark[4] = {.1f, .1f, .1f, 1}, green[4] = {0, 1, 0, 1};
  for (int i = 0; i < panes; ++i) {
    const head::Vec3 mid{(eyes.left.x + eyes.right.x) / 2, (eyes.left.y + eyes.right.y) / 2, (eyes.left.z + eyes.right.z) / 2};
    const head::Vec3 e = panes == 1 ? mid : i ? eyes.right : eyes.left;
    const LONG x0 = LONG(i * pane), x1 = LONG((i + 1) * pane);
    const D3D11_RECT all{x0, 0, x1, LONG(h)}, in{x0 + LONG(pane / 50), LONG(h / 50), x1 - LONG(pane / 50), LONG(h - h / 50)};
    ctx->ClearView(rtv, green, &all, 1);
    ctx->ClearView(rtv, dark, &in, 1);
    for (const auto& p : kPoints) {
      const float t = e.z / (e.z - p.at.z), x = e.x + (p.at.x - e.x) * t, y = e.y + (p.at.y - e.y) * t;
      const float px = x0 + (x / width + .5f) * pane, py = (.5f - y / high) * h, rx = pane / 80, ry = h / 45.f;
      const D3D11_RECT dot{std::max(LONG(px - rx), x0), LONG(py - ry), std::min(LONG(px + rx), x1), LONG(py + ry)};
      if (dot.left < dot.right) ctx->ClearView(rtv, p.color, &dot, 1);
    }
  }
}

int main() {
  UINT w = env("XT_W", 3840), h = env("XT_H", 2160);
  const UINT whole_w = w, whole_h = h;
  const auto format = DXGI_FORMAT(env("XT_FORMAT", DXGI_FORMAT_R8G8B8A8_UNORM));
  const double end = env("XT_SECONDS", 600), cap = env("XT_FPS", 90) ? env("XT_FPS", 90) : 1e9, stop_at = env("XT_STOP", 0), again = env("XT_AGAIN", 0);
  const bool cycle = env("XT_CYCLE", 0);  // a new session every second
  log_init(L"xt.log");
  FILE* out = fopen(getenv("XT_LOG"), "w");
  WNDCLASSA c{};
  c.lpfnWndProc = proc;
  c.hInstance = GetModuleHandleA(nullptr);
  c.lpszClassName = "xt";
  RegisterClassA(&c);
  HWND win = CreateWindowA("xt", "Mod sample", WS_POPUP | WS_VISIBLE, 0, 0, w, h, nullptr, nullptr, c.hInstance, nullptr);
  DXGI_SWAP_CHAIN_DESC d{};
  d.BufferDesc.Width = w;
  d.BufferDesc.Height = h;
  d.BufferDesc.Format = format;
  d.SampleDesc.Count = 1;
  d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  d.BufferCount = 2;
  d.OutputWindow = win;
  d.Windowed = TRUE;
  d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  ComPtr<IDXGISwapChain> sc;
  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> imm;
  if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &imm)))
    return fprintf(out, "no device\n"), 1;
  const bool pharos = env("XT_PHAROS", 0), session = env("XT_SESSION", 1), present = env("XT_PRESENT", 1);
  ComPtr<IDXGIDevice> dxgi;
  ComPtr<IDXGIAdapter> adapter;
  DXGI_ADAPTER_DESC ad{};
  if (SUCCEEDED(dev.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter))) adapter->GetDesc(&ad);
  if (pharos) {  // the mark by which Pharos knows the game's own device (core/ctxhooks.cpp)
    const GUID engine = {0x7df65a03, 0x5113, 0x49f5, {0x84, 0x40, 0x31, 0xb4, 0x25, 0x34, 0x58, 0xd6}};
    const BOOL yes = TRUE;
    dev->SetPrivateData(engine, sizeof(yes), &yes);
  }
  ComPtr<IDXGIFactory> factory;
  if (!adapter || FAILED(adapter->GetParent(IID_PPV_ARGS(&factory))) || FAILED(factory->CreateSwapChain(dev.Get(), &d, &sc)))
    return fprintf(out, "no swapchain\n"), 1;
  ComPtr<ID3D11Query> done[2];  // without Present nothing else keeps the GPU at most two frames behind
  const D3D11_QUERY_DESC event{D3D11_QUERY_EVENT, 0};
  for (auto& q : done) dev->CreateQuery(&event, &q);
  unsigned long long count = 0;
  // XT_LOAD: a stand-in for a game's rendering, a pixel shader with this many rounds over half the picture's pixels
  const int load = env("XT_LOAD", 0);
  ComPtr<ID3D11VertexShader> vs;
  ComPtr<ID3D11PixelShader> ps;
  ComPtr<ID3D11Texture2D> scene;
  ComPtr<ID3D11RenderTargetView> scene_rtv;
  if (load) {
    const std::string source = "float4 vs(uint i : SV_VertexID) : SV_Position { return float4(i == 1 ? 3 : -1, i == 2 ? -3 : 1, 0, 1); }"
        "float4 ps(float4 p : SV_Position) : SV_Target { float4 v = p; [loop] for (int i = 0; i < " + std::to_string(load) +
        "; ++i) v = sin(v * 1.7 + v.yzwx); return v; }";
    auto compile = reinterpret_cast<pD3DCompile>(reinterpret_cast<void*>(GetProcAddress(LoadLibraryA("d3dcompiler_47.dll"), "D3DCompile")));
    ComPtr<ID3DBlob> v, p;
    compile(source.data(), source.size(), nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &v, nullptr);
    compile(source.data(), source.size(), nullptr, nullptr, nullptr, "ps", "ps_5_0", 0, 0, &p, nullptr);
    dev->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &ps);
    const CD3D11_TEXTURE2D_DESC sd(DXGI_FORMAT_R16G16B16A16_FLOAT, w / 2, h, 1, 1, D3D11_BIND_RENDER_TARGET);
    dev->CreateTexture2D(&sd, nullptr, &scene);
    dev->CreateRenderTargetView(scene.Get(), nullptr, &scene_rtv);
  }
  ComPtr<ID3D11DeviceContext1> ctx;
  imm.As(&ctx);
  const head::Eyes rest{{-.0315f, 0, .6f}, {.0315f, 0, .6f}, false};
  const double t0 = xr::seconds();
  double last = t0, second = t0, worst = 0, worst_show = 0, presenting = 0;
  int frames = 0;
  const bool drawing = env("XT_SCENE", 0);
  xr::Options allowed;
  allowed.in_process_on_nvidia = true;
  xr::session_options(allowed);
  float recentred = 0;
  if (env("XT_WINDOWS", 0)) std::thread(windows).detach();
  while (!g_quit && last - t0 < end) {
    for (MSG m; PeekMessageA(&m, nullptr, 0, 0, PM_REMOVE);) DispatchMessageA(&m);
    const std::string said = control();
    if (const float part = number(said, "size=", 1); UINT(whole_w * part) != w) {  // the game changes its resolution
      w = UINT(whole_w * part), h = UINT(whole_h * part);
      imm->ClearState();
      if (FAILED(sc->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0))) logf("the picture's size can't be changed");
    }
    ComPtr<ID3D11Texture2D> back;
    ComPtr<ID3D11RenderTargetView> rtv;
    sc->GetBuffer(0, IID_PPV_ARGS(&back));
    dev->CreateRenderTargetView(back.Get(), nullptr, &rtv);
    if (load) {
      const D3D11_VIEWPORT port{0, 0, float(w / 2), float(h), 0, 1};
      imm->OMSetRenderTargets(1, scene_rtv.GetAddressOf(), nullptr);
      imm->RSSetViewports(1, &port);
      imm->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      imm->VSSetShader(vs.Get(), nullptr, 0);
      imm->PSSetShader(ps.Get(), nullptr, 0);
      imm->Draw(3, 0);
      imm->OMSetRenderTargets(0, nullptr, nullptr);
    }
    const auto layout = said.find("flat") != said.npos ? xr::Layout::flat : said.find("full") != said.npos ? xr::Layout::full : xr::Layout::squeezed;
    const bool frozen = said.find("freeze") != said.npos;
    if (getenv("XT_CONTROL")) {
      xr::Options o;
      o.display = decltype(o.display)(number(said, "display=", 0));
      o.width = number(said, "width=", 0), o.distance = number(said, "distance=", 2), o.height = number(said, "height=", 0);
      o.predict = number(said, "predict=", 1), o.projection = said.find("projection") != said.npos;
      o.in_process_on_nvidia = true;
      xr::session_options(o);
      if (const float n = number(said, "recentre=", 0); n != recentred) recentred = n, xr::session_recentre();
    }
    const LONG half = w / 2, bar = half / 4;
    const float eye[2][4] = {{.5f, 0, 0, 1}, {0, 0, .5f, 1}}, white[4] = {1, 1, 1, 1};
    for (LONG i = 0; i < 2; ++i) {
      const D3D11_RECT all{i * half, 0, (i + 1) * half, LONG(h)};
      const LONG x = i * half + bar + i * 40;  // 40 px of disparity
      const D3D11_RECT mark{x, LONG(h) / 4, x + 80, LONG(h) / 2};
      ctx->ClearView(rtv.Get(), eye[i], &all, 1);
      ctx->ClearView(rtv.Get(), white, &mark, 1);
    }
    if (drawing && !frozen) {
      head::Eyes eyes = rest;
      const xr::Screen screen = xr::session_screen();
      xr::session_eyes({{-.0315f, 0, screen.distance}, {.0315f, 0, screen.distance}, false}, eyes);
      draw_scene(ctx.Get(), rtv.Get(), w, h, layout, eyes, screen.width > 0 ? screen.width : 1);
    }
    const double a = xr::seconds();
    const bool off = cycle ? std::fmod(a - t0, 1.) > .7 : stop_at && a - t0 > stop_at && !(again && a - t0 > again);
    if (off) xr::session_stop();
    else if (said.find("blank") != said.npos) xr::session_blank();
    else if (!pharos && session && !frozen) xr::session_show(dev.Get(), imm.Get(), back.Get(), layout);
    worst_show = std::max(worst_show, xr::seconds() - a);
    const double p0 = xr::seconds();
    if (present) sc->Present(0, 0);
    presenting += xr::seconds() - p0;
    imm->End(done[count & 1].Get());
    imm->Flush();
    if (++count > 1)
      while (imm->GetData(done[count & 1].Get(), nullptr, 0, 0) == S_FALSE) SwitchToThread();
    ++frames;
    double now = xr::seconds();
    if (now - last < 1 / cap) Sleep(DWORD((1 / cap - (now - last)) * 1000)), now = xr::seconds();
    if (static bool lost = false; !lost && FAILED(dev->GetDeviceRemovedReason())) {
      lost = true;
      logf("the game's device is lost: %s", xr::session_status().c_str());
    }
    worst = std::max(worst, now - last);
    last = now;
    if (now - second >= .5) {
      head::Eyes s{}, p{};
      const bool by_session = xr::session_eyes(rest, s), by_page = xr::page_eyes(rest, p);
      const auto json = [](bool have, const head::Eyes& e) {
        char b[200];
        snprintf(b, sizeof(b), "[%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%d]", e.left.x, e.left.y, e.left.z, e.right.x, e.right.y, e.right.z, e.tracking);
        return have ? std::string(b) : std::string("null");
      };
      fprintf(out, "{\"t\":%.2f,\"fps\":%.1f,\"worst_ms\":%.1f,\"show_ms\":%.2f,\"eyes\":%s,\"page\":%s,\"present_ms\":%.3f,\"gpu\":\"%ls\",\"lost\":%s,\"width\":%.4f,\"session\":%s}\n",
              now - t0, frames / (now - second), worst * 1000, worst_show * 1000, json(by_session, s).c_str(),
              json(by_page, p).c_str(), presenting / frames * 1000, ad.Description, FAILED(dev->GetDeviceRemovedReason()) ? "true" : "false", xr::session_screen().width, xr::session_status().c_str());
      fflush(out);
      second = now;
      frames = 0;
      worst = worst_show = presenting = 0;
    }
  }
  xr::session_stop();
  Sleep(1500);
  fprintf(out, "{\"end\":true}\n");
  fclose(out);
}

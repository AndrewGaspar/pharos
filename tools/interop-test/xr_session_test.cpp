// A stand-in game for src/xr/session.cpp and src/xr/eye_source.cpp: a D3D11 window whose picture is side by side
// (left eye red, right eye blue, a white bar per eye), handed to session_show before each Present as Pharos does.
// XT_PHAROS=1: the Pharos DLL next to this program does the handing over, by its pharos.ini.
// Run by xr_session_test.py on DisplayXR with simulated eyes. Also right without any runtime: it just plays on.
// x86_64-w64-mingw32-g++ -std=c++20 -O2 -Isrc -Ithird_party/OpenXR-SDK-1.1.49/include -DNOMINMAX -DWIN32_LEAN_AND_MEAN
//   -D__USE_MINGW_ANSI_STDIO=1 tools/interop-test/xr_session_test.cpp src/xr/{session,runtime,eye_source}.cpp
//   src/core/{hook,vtidx,log,unix_env}.cpp -mwindows -static -ldxguid -luuid -lole32 -ladvapi32 -ld3d11 -o build/xt/xr_session_test.exe
#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>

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
  if (m == WM_CLOSE) return g_quit = true, 0;
  return DefWindowProcA(w, m, a, b);
}
static int env(const char* name, int fallback) {
  const char* v = getenv(name);
  return v ? atoi(v) : fallback;
}

int main() {
  const UINT w = env("XT_W", 3840), h = env("XT_H", 2160);
  const auto format = DXGI_FORMAT(env("XT_FORMAT", DXGI_FORMAT_R8G8B8A8_UNORM));
  const double end = env("XT_SECONDS", 600), cap = env("XT_FPS", 90), stop_at = env("XT_STOP", 0), again = env("XT_AGAIN", 0);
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
  if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d,
                                           &sc, &dev, nullptr, &imm)))
    return fprintf(out, "no device\n"), 1;
  const bool pharos = env("XT_PHAROS", 0);
  if (pharos) {  // the mark by which Pharos knows the game's own device (core/ctxhooks.cpp)
    const GUID engine = {0x7df65a03, 0x5113, 0x49f5, {0x84, 0x40, 0x31, 0xb4, 0x25, 0x34, 0x58, 0xd6}};
    const BOOL yes = TRUE;
    dev->SetPrivateData(engine, sizeof(yes), &yes);
  }
  ComPtr<ID3D11DeviceContext1> ctx;
  imm.As(&ctx);
  const head::Eyes rest{{-.0315f, 0, .6f}, {.0315f, 0, .6f}, false};
  const double t0 = xr::seconds();
  double last = t0, second = t0, worst = 0, worst_show = 0;
  int frames = 0;
  while (!g_quit && last - t0 < end) {
    for (MSG m; PeekMessageA(&m, nullptr, 0, 0, PM_REMOVE);) DispatchMessageA(&m);
    ComPtr<ID3D11Texture2D> back;
    ComPtr<ID3D11RenderTargetView> rtv;
    sc->GetBuffer(0, IID_PPV_ARGS(&back));
    dev->CreateRenderTargetView(back.Get(), nullptr, &rtv);
    const LONG half = w / 2, bar = half / 4;
    const float eye[2][4] = {{.5f, 0, 0, 1}, {0, 0, .5f, 1}}, white[4] = {1, 1, 1, 1};
    for (LONG i = 0; i < 2; ++i) {
      const D3D11_RECT all{i * half, 0, (i + 1) * half, LONG(h)};
      const LONG x = i * half + bar + i * 40;  // 40 px of disparity
      const D3D11_RECT mark{x, LONG(h) / 4, x + 80, LONG(h) / 2};
      ctx->ClearView(rtv.Get(), eye[i], &all, 1);
      ctx->ClearView(rtv.Get(), white, &mark, 1);
    }
    const double a = xr::seconds();
    const bool off = stop_at && a - t0 > stop_at && !(again && a - t0 > again);
    if (off) xr::session_stop();
    else if (!pharos) xr::session_show(dev.Get(), imm.Get(), back.Get());
    worst_show = std::max(worst_show, xr::seconds() - a);
    sc->Present(0, 0);
    ++frames;
    double now = xr::seconds();
    if (now - last < 1 / cap) Sleep(DWORD((1 / cap - (now - last)) * 1000)), now = xr::seconds();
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
      fprintf(out, "{\"t\":%.2f,\"fps\":%.1f,\"worst_ms\":%.1f,\"show_ms\":%.2f,\"eyes\":%s,\"page\":%s,\"width\":%.4f,\"session\":%s}\n",
              now - t0, frames / (now - second), worst * 1000, worst_show * 1000, json(by_session, s).c_str(),
              json(by_page, p).c_str(), xr::session_width(), xr::session_status().c_str());
      fflush(out);
      second = now;
      frames = 0;
      worst = worst_show = 0;
    }
  }
  xr::session_stop();
  Sleep(1500);
  fprintf(out, "{\"end\":true}\n");
  fclose(out);
}

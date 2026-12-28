// Does a present queued by a pause stay queued at exactly the display's rate, does every Present then block, and
// does leaving one out clear it (src/fg/queue_drain.h)? Presents with VSync at a fixed rate from one thread, as
// Frame Generation's present thread does; after 6 s it pauses 100 ms and then presents <burst> frames at once.
//   x86_64-w64-mingw32-g++ -std=gnu++20 -O2 -static -Isrc tools/interop-test/present_queue_test.cpp -ld3d11 -ldxgi
//     -ldxguid -luuid -o present_queue_test.exe
//   present_queue_test.exe <presents/s> <burst> <drain 0|1> <seconds> [maximum frame latency]
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "fg/queue_drain.h"

static int64_t now_us() {
  LARGE_INTEGER f, c;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&c);
  return c.QuadPart / f.QuadPart * 1000000 + c.QuadPart % f.QuadPart * 1000000 / f.QuadPart;
}
static void wait_until(double t) {
  for (double left; (left = t - double(now_us())) > 0;) Sleep(left > 1800 ? DWORD((left - 1000) / 1000) : 0);
}

int main(int argc, char** argv) {
  if (argc < 5) return 2;
  freopen("present_queue_test.log", "w", stdout);  // Proton drops the console output
  setvbuf(stdout, nullptr, _IONBF, 0);
  const double step = 1e6 / atof(argv[1]);
  const int burst = atoi(argv[2]), seconds = atoi(argv[4]);
  const bool use_drain = atoi(argv[3]);
  timeBeginPeriod(1);
  WNDCLASSW wc{};
  wc.lpfnWndProc = DefWindowProcW;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"present_queue_test";
  RegisterClassW(&wc);
  HWND window = CreateWindowExW(0, wc.lpszClassName, wc.lpszClassName, WS_POPUP | WS_VISIBLE, 0, 0, 1920, 1080, nullptr,
                                nullptr, wc.hInstance, nullptr);
  DXGI_SWAP_CHAIN_DESC d{};
  d.BufferDesc = {1920, 1080, {0, 0}, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED, DXGI_MODE_SCALING_UNSPECIFIED};
  d.SampleDesc.Count = 1;
  d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  d.BufferCount = 3;
  d.OutputWindow = window;
  d.Windowed = TRUE;
  d.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
  ID3D11Device* dev = nullptr;
  ID3D11DeviceContext* ctx = nullptr;
  IDXGISwapChain* sc = nullptr;
  if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d,
                                           &sc, &dev, nullptr, &ctx))) return puts("no device"), 1;
  IDXGIDevice1* dx = nullptr;
  if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dx)))) dx->SetMaximumFrameLatency(argc > 5 ? atoi(argv[5]) : 2);
  ID3D11Texture2D* bb = nullptr;
  ID3D11RenderTargetView* rtv = nullptr;
  sc->GetBuffer(0, IID_PPV_ARGS(&bb));
  dev->CreateRenderTargetView(bb, nullptr, &rtv);

  aco::QueueDrain drain;
  const int64_t start = now_us();
  double next = double(start);
  int64_t report = start + 1000000, before = INT64_MAX;
  bool paused = false, left_out = false;
  std::vector<int64_t> took;
  int skip = 0;
  for (uint64_t i = 0; now_us() - start < seconds * 1000000ll; ++i) {
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
    if (!paused && now_us() - start > 6000000) {
      paused = true;
      Sleep(100);
      next = double(now_us());
      skip = burst;
    }
    if (skip > 0) --skip;
    else next += step;
    if (left_out) left_out = false, next += step;  // this present is left out; the next keeps its place
    wait_until(next);
    const float c[] = {i % 2 ? .2f : .4f, .3f, .3f, 1};
    ctx->ClearRenderTargetView(rtv, c);
    const int64_t t0 = now_us();
    if (double(t0) > next + 1000) next = double(t0);  // late: go on from here, as the present thread does
    sc->Present(1, 0);
    const int64_t t1 = now_us();
    took.push_back(t1 - t0);
    if (i % 2) {  // a rendered frame: this present and the generated one before it
      if (use_drain && drain.update(t1, std::min(before, t1 - t0))) {
        left_out = true;
        printf("     %5.1f s: one present left out\n", double(t1 - start) / 1e6);
      }
    } else {
      before = t1 - t0;
    }
    if (t1 >= report) {
      std::sort(took.begin(), took.end());
      printf("%2.0f s: %3zu presents, Present %.2f / %.2f / %.2f ms (shortest / median / longest)\n", double(t1 - start) / 1e6,
             took.size(), took[0] / 1e3, took[took.size() / 2] / 1e3, took.back() / 1e3);
      took.clear();
      report += 1000000;
    }
  }
  ExitProcess(0);
}

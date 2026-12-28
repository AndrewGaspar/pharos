// What does NVIDIA's NGX init hold while it runs? Frame Generation starts D3D12 and NGX on a worker thread
// while the game goes on; a cold init takes 6-8 s and has frozen Syndicate (docs/FRAME_GENERATION.md).
// This starts the same calls next to threads that each repeat one thing a game does, and reports the
// longest wait of each before, during and after the init.
//   PROTON_ENABLE_NVAPI=1 __GL_SHADER_DISK_CACHE=0 [GATE=1] proton run ngx_init_probe.exe <dir with nvngx_dlssg.dll> [only these,...]
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <objbase.h>

#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>

#include "core/log.h"
#include "fg/device_gate.h"
#include "fg/startup_watch.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <vector>

static LARGE_INTEGER g_freq;
static double now_ms() {
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  return 1000.0 * double(c.QuadPart) / double(g_freq.QuadPart);
}
static std::atomic<int> g_phase{0};  // 0 before, 1 D3D12 device, 2 NGX init, 3 after
static std::atomic<bool> g_stop{false}, g_ready{false};
static std::atomic<int> g_released{0};
namespace aco { bool lab_active() { return true; } }  // for the watch's thread log

struct Probe {
  const char* name;
  std::function<void()> work;
  std::atomic<double> started{0};
  double worst[4] = {}, first[4] = {};
  unsigned n[4] = {};
};

int wmain(int argc, wchar_t** argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  if (argc < 2) return printf("usage: ngx_init_probe <dir with nvngx_dlssg.dll>\n"), 1;
  const std::wstring only = argc > 2 ? argv[2] : L"";  // names of the probes to run; empty = all
  aco::log_init(L"ngx_init_probe.log");
  QueryPerformanceFrequency(&g_freq);
  WSADATA wsa;
  WSAStartup(0x0202, &wsa);
  // GATE=1: with the mod's own gate (src/fg/device_gate.cpp), as in the ports.
  const bool gated = getenv("GATE") && atoi(getenv("GATE"));
  if (gated) aco::device_gate_hook(GetModuleHandleW(L"dxgi.dll")), aco::device_gate_hook(GetModuleHandleW(L"d3d11.dll"));
  ID3D11Device* dev = nullptr;
  ID3D11DeviceContext* ctx = nullptr;
  HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
  if (FAILED(hr)) return printf("D3D11CreateDevice 0x%08lx\n", hr), 1;
  IDXGIDevice* dxgi = nullptr;
  IDXGIAdapter* adapter = nullptr;
  dev->QueryInterface(IID_PPV_ARGS(&dxgi));
  dxgi->GetAdapter(&adapter);
  DXGI_ADAPTER_DESC ad{};
  adapter->GetDesc(&ad);
  printf("adapter %ls\n", ad.Description);

  Probe probes[] = {
      {"start a thread", [] { std::thread([] {}).join(); }},
      {"load and free a library", [] { if (HMODULE m = LoadLibraryW(L"winhttp.dll")) FreeLibrary(m); }},
      {"module handle by name", [] { GetModuleHandleW(L"kernel32.dll"); }},
      {"heap", [] { void* p = HeapAlloc(GetProcessHeap(), 0, 200000); HeapFree(GetProcessHeap(), 0, p); }},
      {"virtual memory", [] { void* p = VirtualAlloc(nullptr, 1 << 20, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); VirtualFree(p, 0, MEM_RELEASE); }},
      {"name lookup", [] { addrinfo* a = nullptr; if (!getaddrinfo("localhost", "80", nullptr, &a)) freeaddrinfo(a); }},
      {"registry", [] { HKEY k; if (!RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft", 0, KEY_READ, &k)) RegCloseKey(k); }},
      {"COM", [] { if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) CoUninitialize(); }},
      {"D3D11 texture", [&] { D3D11_TEXTURE2D_DESC d{256, 256, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0}; ID3D11Texture2D* t = nullptr; if (SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &t))) t->Release(); }},
      {"D3D11 big texture", [&] { D3D11_TEXTURE2D_DESC d{4096, 4096, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, 0}; ID3D11Texture2D* t = nullptr; if (SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &t))) t->Release(); }},
      {"D3D11 submit and wait", [&] {
         static ID3D11Query* q = nullptr;
         if (!q) { D3D11_QUERY_DESC d{D3D11_QUERY_EVENT, 0}; dev->CreateQuery(&d, &q); }
         ctx->End(q); ctx->Flush();
         BOOL done = FALSE;
         while (ctx->GetData(q, &done, sizeof(done), 0) == S_FALSE) Sleep(0); }},
      {"D3D11 new shader", [&] {  // a new pipeline each time: the driver compiles it at the dispatch
         static int serial = int(GetTickCount());
         const std::string text = "RWBuffer<float> b:register(u0); [numthreads(8,1,1)] void main(uint3 i:SV_DispatchThreadID)"
                                  "{float v=i.x; for(int k=0;k<9;++k) v=sin(v*" + std::to_string(++serial) + ".5)+k; b[i.x]=v;}";
         ID3DBlob* code = nullptr;
         if (FAILED(D3DCompile(text.c_str(), text.size(), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, nullptr))) return;
         ID3D11ComputeShader* shader = nullptr;
         dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader);
         code->Release();
         static ID3D11Query* q = nullptr;
         if (!q) { D3D11_QUERY_DESC d{D3D11_QUERY_EVENT, 0}; dev->CreateQuery(&d, &q); }
         ctx->CSSetShader(shader, nullptr, 0);
         ctx->Dispatch(1, 1, 1);
         ctx->End(q);
         ctx->Flush();
         BOOL done = FALSE;
         while (ctx->GetData(q, &done, sizeof(done), 0) == S_FALSE) Sleep(0);
         shader->Release(); }},
      {"release a device", [&] {  // made beforehand, one released every 10 ms once the init runs
         static std::vector<ID3D11Device*> spare;
         static bool made = false;
         if (!made) {
           made = true;
           for (int i = 0; i < 24; ++i) {
             ID3D11Device* d = nullptr;
             if (SUCCEEDED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d, nullptr, nullptr))) spare.push_back(d);
           }
           g_ready = true;
         }
         if (g_phase == 2 && !spare.empty()) spare.back()->Release(), spare.pop_back(), ++g_released; }},
      {"second D3D11 device", [&] { ID3D11Device* d = nullptr; if (SUCCEEDED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d, nullptr, nullptr))) d->Release(); }},
  };
  std::vector<std::thread> threads;
  for (auto& p : probes) {
    std::wstring wide(p.name, p.name + strlen(p.name));
    if (!only.empty() && only.find(wide) == std::wstring::npos) continue;
    threads.emplace_back([&p] {
      while (!g_stop) {
        const int phase = g_phase;
        const double t0 = now_ms();
        p.started = t0;
        p.work();
        const double ms = now_ms() - t0;
        p.started = 0;
        if (ms > p.worst[phase]) p.worst[phase] = ms;
        ++p.n[phase];
        Sleep(10);
      }
    });
  }
  std::thread([&] {  // stands for the presenting thread
    while (!g_stop) { ctx->Flush(); aco::startup_watch_present(); Sleep(g_phase == 2 && getenv("FREEZE") ? 60000 : 10); }  // FREEZE=1: test the log
  }).detach();
  // One line as soon as something has waited for more than a second.
  std::thread watch([&] {
    while (!g_stop) {
      Sleep(500);
      for (auto& p : probes)
        if (const double s = p.started; s && now_ms() - s > 1000 && int(now_ms() - s) % 5000 < 500)
          printf("  phase %d: '%s' has waited %.1f s\n", int(g_phase), p.name, (now_ms() - s) / 1000);
    }
  });
  Sleep(2000);
  if (only.find(L"release a device") != std::wstring::npos) while (!g_ready) Sleep(50);

  std::atomic<bool> ended{false};
  std::thread([&] {  // an init that takes more than 25 s doesn't end
    for (int i = 0; i < 270 && !ended; ++i) Sleep(100);
    if (ended) return;
    printf("HUNG in phase %d\n", int(g_phase));
    TerminateProcess(GetCurrentProcess(), 3);
  }).detach();
  std::thread([&] {
    std::unique_lock gate(aco::device_gate(), std::defer_lock);
    if (gated) gate.lock();
    aco::startup_watch_begin();
    g_phase = 1;
    double t0 = now_ms();
    SetEnvironmentVariableW(L"VKD3D_CONFIG", L"descriptor_heap");
    ID3D12Device* d12 = nullptr;
    HRESULT r12 = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&d12));
    printf("D3D12CreateDevice 0x%08lx %.0f ms\n", r12, now_ms() - t0);
    if (FAILED(r12)) return;
    g_phase = 2;
    t0 = now_ms();
    HMODULE ngx = LoadLibraryW(L"_nvngx.dll");
    if (!ngx) ngx = LoadLibraryW(L"nvngx.dll");
    using Init = NVSDK_NGX_Result(__cdecl*)(unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version, const NVSDK_NGX_FeatureCommonInfo*);
    auto init = ngx ? reinterpret_cast<Init>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_Init")) : nullptr;
    printf("NGX library %p, %.0f ms\n", static_cast<void*>(ngx), now_ms() - t0);
    if (!init) return;
    const wchar_t* paths[] = {argv[1]};
    NVSDK_NGX_FeatureCommonInfo common{};
    common.PathListInfo.Path = paths;
    common.PathListInfo.Length = 1;
    t0 = now_ms();
    const auto res = init(0x41434f444c5353ull, argv[1], d12, NVSDK_NGX_Version_API, &common);
    printf("NVSDK_NGX_D3D12_Init 0x%08x %.1f s\n", unsigned(res), (now_ms() - t0) / 1000);
  }).join();
  ended = true;
  aco::startup_watch_end();
  g_phase = 3;
  Sleep(1500);
  g_stop = true;
  Sleep(300);
  if (g_released) printf("devices released during the init: %d\n", int(g_released));
  printf("%-26s %10s %10s %10s %10s   (longest wait, ms)\n", "", "before", "D3D12", "NGX init", "after");
  for (auto& p : probes) printf("%-26s %10.1f %10.1f %10.1f %10.1f   n=%u\n", p.name, p.worst[0], p.worst[1], p.worst[2], p.worst[3], p.n[2]);
  fflush(stdout);
  TerminateProcess(GetCurrentProcess(), 0);
}

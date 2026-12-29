// The d3d12.dll of the shared base for a second eye (anvil12_eyes.h), in two builds. The lab's, anvil12-eyes, hooks only in its own test program, and
// in Resynced when that runs in the lab and anvil12-eyes.ini says enabled=1; 3D is off until the ini says stereo=1. The mod's, sternlight, works
// in Resynced everywhere, but only in a start for which 3D is wanted ([stereo] mode). In any other it passes the calls on and touches nothing.
#include <dxgi1_4.h>

#include <filesystem>

#include "core/log.h"
#include "ports/anvil12_eyes_hook.h"

extern "C" IMAGE_DOS_HEADER __ImageBase;
namespace anvil12::eyes {
namespace {
HMODULE system_library(const wchar_t* dll) {
  wchar_t dir[MAX_PATH];
  const UINT n = GetSystemDirectoryW(dir, MAX_PATH);
  if (!n || n >= MAX_PATH) return nullptr;
  auto module = LoadLibraryW((std::wstring(dir) + L"\\" + dll).c_str());
  return module == reinterpret_cast<HMODULE>(&__ImageBase) ? nullptr : module;
}
bool allowed() {  // its test program anywhere; Resynced in the lab, and with the mod everywhere
  wchar_t path[MAX_PATH];
  if (!GetModuleFileNameW(nullptr, path, MAX_PATH)) return false;
  const auto exe = std::filesystem::path(path).filename().wstring();
  if (!_wcsicmp(exe.c_str(), L"anvil12-eyes-test.exe")) return true;
  if (!packaged && !GetEnvironmentVariableW(L"QUIVER_LAB_RUN_DIR", nullptr, 0)) return false;
  return !_wcsicmp(exe.c_str(), L"ACBlackFlag.exe") || !_wcsicmp(exe.c_str(), L"ACBlackFlag_plus.exe");
}
}  // namespace
void* system_export(const char* name) {
  static HMODULE d3d12 = system_library(L"d3d12.dll");
  return d3d12 ? reinterpret_cast<void*>(GetProcAddress(d3d12, name)) : nullptr;
}
namespace {
HRESULT WINAPI make_chain(IDXGIFactory* f, IUnknown* queue, DXGI_SWAP_CHAIN_DESC* d, IDXGISwapChain** out) {
  return generate::chain_made(queue, out, [&](IUnknown* q) { return real<&IDXGIFactory::CreateSwapChain>(f, q, d, out); });
}
HRESULT WINAPI make_chain_for(IDXGIFactory2* f, IUnknown* queue, HWND window, const DXGI_SWAP_CHAIN_DESC1* d, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* full, IDXGIOutput* only, IDXGISwapChain1** out) {
  return generate::chain_made(queue, reinterpret_cast<IDXGISwapChain**>(out), [&](IUnknown* q) { return real<&IDXGIFactory2::CreateSwapChainForHwnd>(f, q, window, d, full, only, out); });
}
}  // namespace
void hook_swapchains() {
  auto dxgi = system_library(L"dxgi.dll");
  auto make = dxgi ? reinterpret_cast<decltype(&CreateDXGIFactory1)>(GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
  ComPtr<IDXGIFactory2> factory;
  if (!make || FAILED(make(IID_PPV_ARGS(&factory)))) return EYES_NOTE("no DXGI factory, so no frames");
  if (g_set.generate) {
    aco::hook_vtable(factory.Get(), slot_of<&IDXGIFactory::CreateSwapChain>(), reinterpret_cast<void*>(make_chain));
    aco::hook_vtable(factory.Get(), slot_of<&IDXGIFactory2::CreateSwapChainForHwnd>(), reinterpret_cast<void*>(make_chain_for));
    return;
  }
  EYES_AFTER(factory.Get(), IDXGIFactory, CreateSwapChain, [](IDXGIFactory*, HRESULT hr, IUnknown* queue, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain** out) {
    if (SUCCEEDED(hr) && out && *out) swapchain_made(*out, queue);
  });
  EYES_AFTER(factory.Get(), IDXGIFactory2, CreateSwapChainForHwnd,
             [](IDXGIFactory2*, HRESULT hr, IUnknown* queue, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*,
                IDXGISwapChain1** out) { if (SUCCEEDED(hr) && out && *out) swapchain_made(*out, queue); });
}
}  // namespace anvil12::eyes

using namespace anvil12::eyes;
extern "C" BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
  if (reason != DLL_PROCESS_ATTACH) return TRUE;
  DisableThreadLibraryCalls(module);
  if (!allowed()) return TRUE;
  aco::log_init(EYES_FILE L".log");
#ifdef PORT_VERSION
  ACO_LOG("Sternlight " PORT_VERSION);
#endif
  read_settings(true);
  if (g_set.on) framegen::follow();
  else ACO_LOG("eyes: 3D isn't wanted in this start: every call is passed on, and nothing of the game is touched");
  return TRUE;
}
extern "C" HRESULT WINAPI probe_D3D12CreateDevice(IUnknown* adapter, D3D_FEATURE_LEVEL level, REFIID iid, void** out) {
  static auto fn = reinterpret_cast<decltype(&D3D12CreateDevice)>(system_export("D3D12CreateDevice"));
  if (!fn) return E_NOINTERFACE;
  const auto hr = fn(adapter, level, iid, out);
  ComPtr<ID3D12Device> device;
  if (g_set.on && SUCCEEDED(hr) && out && *out && SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&device)))) {
    static std::once_flag once;
    std::call_once(once, hook_swapchains);
    hook_device(device.Get());
    dlss::follow();
  }
  return hr;
}
// The right eye's version of a resource, for the test program: nullptr if the eyes share it.
extern "C" ID3D12Resource* WINAPI probe_EyesRight(ID3D12Resource* left) { return g_set.on ? twin_of(left) : nullptr; }
// Second lists on or off, for lists that begin after this. Only if 3D was on at the start.
extern "C" void WINAPI probe_EyesStereo(BOOL on) { g_set.stereo = on && g_set.copies; }
extern "C" BOOL WINAPI probe_EyesOn() { return switched_on(); }
// How many buffers for adding up the counts of the eyes the allocators hold, for the test program.
extern "C" UINT WINAPI probe_EyesScratches() { return scratches(); }
#define FORWARD(name, signature, args)                                               \
  extern "C" HRESULT WINAPI probe_##name signature {                                 \
    static auto fn = reinterpret_cast<decltype(&name)>(system_export(#name));        \
    return fn ? fn args : E_NOINTERFACE;                                             \
  }
FORWARD(D3D12GetInterface, (REFCLSID c, REFIID i, void** o), (c, i, o))
FORWARD(D3D12CreateRootSignatureDeserializer, (const void* p, SIZE_T n, REFIID i, void** o), (p, n, i, o))
FORWARD(D3D12CreateVersionedRootSignatureDeserializer, (const void* p, SIZE_T n, REFIID i, void** o), (p, n, i, o))
FORWARD(D3D12EnableExperimentalFeatures, (UINT n, const IID* i, void* c, UINT* s), (n, i, c, s))
FORWARD(D3D12SerializeRootSignature, (const D3D12_ROOT_SIGNATURE_DESC* d, D3D_ROOT_SIGNATURE_VERSION v, ID3DBlob** b, ID3DBlob** e), (d, v, b, e))
FORWARD(D3D12SerializeVersionedRootSignature, (const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* d, ID3DBlob** b, ID3DBlob** e), (d, b, e))
FORWARD(D3D12GetDebugInterface, (REFIID i, void** o), (i, o))

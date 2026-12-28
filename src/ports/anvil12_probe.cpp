// A passive Direct3D 12 probe for the games on the newer Anvil engine (docs/ANVIL12_PROBE.md): a d3d12.dll that
// forwards everything, and on request logs one frame. Off unless anvil12-probe.ini says [probe]
// enabled=1, and never on outside the Quiver lab. It changes no game file and none of the game's
// code: only the vtables of the D3D12 and DXGI runtimes, and the exports of NVIDIA's interposer.
#include <d3d12.h>
#include <dxgi1_4.h>
#include <winternl.h>

#include <filesystem>
#include <string>

#include "core/log.h"
#include "ports/anvil12_hook.h"
#include "ports/anvil12_out.h"
#include "ports/anvil12_shift.h"
#include "ports/anvil12_streamline.h"

extern "C" IMAGE_DOS_HEADER __ImageBase;
namespace anvil12 {
namespace {
constexpr wchar_t log_name[] = L"anvil12-probe.log";

HMODULE system_library(const wchar_t* dll) {
  wchar_t dir[MAX_PATH];
  const UINT n = GetSystemDirectoryW(dir, MAX_PATH);
  if (!n || n >= MAX_PATH) return nullptr;
  auto module = LoadLibraryW((std::wstring(dir) + L"\\" + dll).c_str());
  return module == reinterpret_cast<HMODULE>(&__ImageBase) ? nullptr : module;
}
template <class Fn>
Fn real(const char* name) {
  static HMODULE d3d12 = system_library(L"d3d12.dll");
  return d3d12 ? reinterpret_cast<Fn>(GetProcAddress(d3d12, name)) : nullptr;
}
bool known_game() {
  wchar_t path[MAX_PATH];
  if (!GetModuleFileNameW(nullptr, path, MAX_PATH)) return false;
  const auto exe = std::filesystem::path(path).filename().wstring();
  for (const auto* name : {L"ACShadows.exe", L"ACShadows_plus.exe", L"ACBlackFlag.exe", L"ACBlackFlag_plus.exe",
                           L"ACMirage.exe", L"ACMirage_plus.exe", L"anvil12-probe-test.exe",
                           L"anvil12-view-test.exe"})
    if (!_wcsicmp(exe.c_str(), name)) return true;
  return false;
}
bool in_lab() {
  return GetEnvironmentVariableW(L"QUIVER_LAB_RUN_DIR", nullptr, 0) || GetEnvironmentVariableW(L"ACO_DLSS_OUT", nullptr, 0);
}
bool g_on{};

// ---------------------------------------------------------------- presents
thread_local unsigned t_present{};
std::string describe(IDXGISwapChain* chain, UINT sync, UINT flags) {
  DXGI_SWAP_CHAIN_DESC d{};
  chain->GetDesc(&d);
  return format("chain%p %ux%u f%u buffers%u sync%u flags0x%x", static_cast<void*>(chain), d.BufferDesc.Width,
                d.BufferDesc.Height, UINT(d.BufferDesc.Format), d.BufferCount, sync, flags);
}
struct Presenting {  // DXVK's Present may go through Present1: one frame
  Presenting(IDXGISwapChain* chain, UINT sync, UINT flags) {
    if (!t_present++ && !(flags & DXGI_PRESENT_TEST)) presented(describe(chain, sync, flags));
  }
  ~Presenting() { --t_present; }
};
HRESULT WINAPI present(IDXGISwapChain* chain, UINT sync, UINT flags) {
  Presenting scope(chain, sync, flags);
  return aco::orig<decltype(present)>(chain, slot_of<&IDXGISwapChain::Present>())(chain, sync, flags);
}
HRESULT WINAPI present1(IDXGISwapChain1* chain, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters) {
  Presenting scope(chain, sync, flags);
  return aco::orig<decltype(present1)>(chain, slot_of<&IDXGISwapChain1::Present1>())(chain, sync, flags, parameters);
}
void observe_swapchain(HRESULT hr, IUnknown* object) {
  ComPtr<IDXGISwapChain1> chain;
  if (FAILED(hr) || !object || FAILED(object->QueryInterface(IID_PPV_ARGS(&chain)))) return;
  aco::hook_vtable(chain.Get(), slot_of<&IDXGISwapChain::Present>(), reinterpret_cast<void*>(present));
  aco::hook_vtable(chain.Get(), slot_of<&IDXGISwapChain1::Present1>(), reinterpret_cast<void*>(present1));
  out::line("swapchain made: %s", describe(chain.Get(), 0, 0).c_str());
}
void hook_factory() {
  // Every DXGI factory of the runtime shares its vtable, so one of our own is enough.
  static bool done = [] {
    auto dxgi = system_library(L"dxgi.dll");
    auto make = dxgi ? reinterpret_cast<decltype(&CreateDXGIFactory1)>(GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
    ComPtr<IDXGIFactory2> factory;
    if (!make || FAILED(make(IID_PPV_ARGS(&factory)))) {
      ACO_LOG("probe: no DXGI factory, so no frames");
      return false;
    }
    ANVIL12_HOOK(factory.Get(), 's', IDXGIFactory, CreateSwapChain,
                 [](IDXGIFactory*, HRESULT hr, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain** out) {
                   observe_swapchain(hr, out ? *out : nullptr);
                 });
    ANVIL12_HOOK(factory.Get(), 's', IDXGIFactory2, CreateSwapChainForHwnd,
                 [](IDXGIFactory2*, HRESULT hr, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*,
                    IDXGISwapChain1** out) { observe_swapchain(hr, out ? *out : nullptr); });
    return true;
  }();
  (void)done;
}

void observe_device(HRESULT hr, void** out, const char* how, UINT level) {
  if (!g_on || FAILED(hr) || !out || !*out) return;
  ComPtr<ID3D12Device> device;
  if (FAILED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&device)))) return;
  hook_device(device.Get());
  hook_factory();
  out::line("device by %s, feature level 0x%x", how, level);
  keep_device(device.Get());
}

// ---------------------------------------------------------------- Streamline
// ntdll's loader notification: its declaration is documented but in no header.
struct LoadedData {
  ULONG flags;
  const UNICODE_STRING *full, *base;
  void* image;
  ULONG size;
};
void CALLBACK loaded(ULONG reason, const LoadedData* data, void*) {
  if (reason != 1 || !data || !data->base) return;
  const std::wstring name(data->base->Buffer, data->base->Length / sizeof(wchar_t));
  if (_wcsicmp(name.c_str(), L"sl.interposer.dll")) return;
  out::line("sl.interposer.dll loading");
  streamline::attach(static_cast<HMODULE>(data->image));
}
void watch_streamline() {
  if (auto here = GetModuleHandleW(L"sl.interposer.dll")) {
    out::line("sl.interposer.dll was loaded before the probe");
    streamline::attach(here);
    return;
  }
  using Register = LONG(NTAPI*)(ULONG, void(CALLBACK*)(ULONG, const LoadedData*, void*), void*, void**);
  auto watch = reinterpret_cast<Register>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrRegisterDllNotification"));
  static void* cookie;
  if (!watch || watch(0, loaded, nullptr, &cookie) < 0) out::line("no loader notification: Streamline is not logged");
}
}  // namespace

int option(const wchar_t* key, int fallback) {
  wchar_t value[32];
  static const auto file = aco::module_dir() + L"\\anvil12-probe.ini";
  if (!GetPrivateProfileStringW(L"probe", key, L"", value, 32, file.c_str())) return fallback;
  if (!_wcsicmp(value, L"on") || !_wcsicmp(value, L"true") || !_wcsicmp(value, L"yes")) return 1;
  return _wtoi(value);
}
}  // namespace anvil12

using namespace anvil12;
extern "C" BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
  if (reason != DLL_PROCESS_ATTACH) return TRUE;
  DisableThreadLibraryCalls(module);
  if (!known_game() || !in_lab()) return TRUE;
  g_on = option(L"enabled", 0) != 0;
  aco::log_init(log_name);
  // Written even when off, to tell "not loaded" from "off".
  ACO_LOG("probe: d3d12.dll loaded, %s", g_on ? "on" : "off: forwarding only");
  if (!g_on) return TRUE;
  begin_output();
  watch_streamline();
#ifdef ANVIL12_VIEW
  shift::attach();
  times::attach();
  steps::attach();
#endif
  return TRUE;
}

extern "C" HRESULT WINAPI probe_D3D12CreateDevice(IUnknown* adapter, D3D_FEATURE_LEVEL level, REFIID iid, void** out) {
  static auto fn = real<decltype(&D3D12CreateDevice)>("D3D12CreateDevice");
  if (!fn) return E_NOINTERFACE;
  const auto hr = fn(adapter, level, iid, out);
  observe_device(hr, out, "D3D12CreateDevice", level);
  return hr;
}
extern "C" HRESULT WINAPI probe_D3D12GetInterface(REFCLSID clsid, REFIID iid, void** out) {
  static auto fn = real<decltype(&D3D12GetInterface)>("D3D12GetInterface");
  if (!fn) return E_NOINTERFACE;
  const auto hr = fn(clsid, iid, out);
  if (g_on) {
    out::line("D3D12GetInterface %08lx: 0x%08lx", clsid.Data1, hr);
    // The Agility SDK can also make devices from a factory object.
    ComPtr<ID3D12DeviceFactory> factory;
    if (SUCCEEDED(hr) && out && *out && SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&factory))))
      ANVIL12_HOOK(factory.Get(), 'd', ID3D12DeviceFactory, CreateDevice,
                   [](ID3D12DeviceFactory*, HRESULT made, IUnknown*, D3D_FEATURE_LEVEL level, REFIID, void** device) {
                     observe_device(made, device, "a device factory", level);
                   });
  }
  return hr;
}
#define FORWARD(name, signature, args)               \
  extern "C" HRESULT WINAPI probe_##name signature { \
    static auto fn = real<decltype(&name)>(#name);   \
    return fn ? fn args : E_NOINTERFACE;             \
  }
FORWARD(D3D12CreateRootSignatureDeserializer, (const void* p, SIZE_T n, REFIID i, void** o), (p, n, i, o))
FORWARD(D3D12CreateVersionedRootSignatureDeserializer, (const void* p, SIZE_T n, REFIID i, void** o), (p, n, i, o))
FORWARD(D3D12EnableExperimentalFeatures, (UINT n, const IID* i, void* c, UINT* s), (n, i, c, s))
FORWARD(D3D12SerializeRootSignature,
        (const D3D12_ROOT_SIGNATURE_DESC* d, D3D_ROOT_SIGNATURE_VERSION v, ID3DBlob** b, ID3DBlob** e), (d, v, b, e))
FORWARD(D3D12SerializeVersionedRootSignature,
        (const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* d, ID3DBlob** b, ID3DBlob** e), (d, b, e))
FORWARD(D3D12GetDebugInterface, (REFIID i, void** o), (i, o))

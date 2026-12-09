// Standalone two-device test for the Gaslight and Lumière proxies. Build this synthetic executable
// and run it in an isolated 60 Hz display/prefix. See docs/GASLIGHT.md for the case names and setup.
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

void check(HRESULT hr, const char* what) {
  if (SUCCEEDED(hr)) return;
  std::printf("fixture failure %s %08lx\n", what, static_cast<unsigned long>(hr));
  std::exit(2);
}

struct Device {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<ID3D11DeviceContext> deferred;
  ComPtr<ID3D11PixelShader> early_shader;
  ComPtr<IDXGIAdapter> adapter;
  ComPtr<IDXGIFactory> factory;
};

Device create_device(const char* name) {
  Device dev;
  const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
  check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION,
                          &dev.device, nullptr, &dev.context), "D3D11CreateDevice");
  ComPtr<IDXGIDevice> dxgi;
  check(dev.device.As(&dxgi), "device DXGI");
  check(dxgi->GetAdapter(&dev.adapter), "GetAdapter");
  check(dev.adapter->GetParent(IID_PPV_ARGS(&dev.factory)), "GetParent factory");
  DXGI_ADAPTER_DESC adapter{};
  check(dev.adapter->GetDesc(&adapter), "GetDesc adapter");
  std::printf("fixture device %s d3d=%p ctx=%p ven=%04x\n", name, static_cast<void*>(dev.device.Get()),
              static_cast<void*>(dev.context.Get()), adapter.VendorId);
  check(dev.device->CreateDeferredContext(0, &dev.deferred), "CreateDeferredContext before any game buffer");
  const HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
  auto compile = compiler ? reinterpret_cast<decltype(&D3DCompile)>(reinterpret_cast<void*>(GetProcAddress(compiler, "D3DCompile"))) : nullptr;
  if (!compile) check(E_FAIL, "Load D3DCompiler");
  constexpr char source[] = "float4 main():SV_Target { return float4(.25, .55, .66, 1); }";
  ComPtr<ID3DBlob> code;
  check(compile(source, sizeof(source)-1, "ownership fixture", nullptr, nullptr, "main", "ps_5_0", 0, 0, &code, nullptr),
        "Compile synthetic pixel shader");
  check(dev.device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &dev.early_shader),
        "CreatePixelShader before any game buffer");
  constexpr GUID shader_hash_tag = {0x6a1c1e44, 0x3f51, 0x4a59, {0x9d, 0x0e, 0x52, 0xa8, 0xf1, 0xc0, 0xb7, 0xd3}};
  unsigned long long hash = 0;
  UINT bytes = sizeof(hash);
  const HRESULT tagged = dev.early_shader->GetPrivateData(shader_hash_tag, &bytes, &hash);
  if (FAILED(tagged)) hash = 0;
  std::printf("fixture early %s deferred=%p shader-hash=%016llx\n", name, static_cast<void*>(dev.deferred.Get()), hash);
  return dev;
}

constexpr UINT verify_window_message = WM_APP + 40;

LRESULT CALLBACK game_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
  return m == verify_window_message ? 1001 : DefWindowProcW(h, m, w, l);
}

LRESULT CALLBACK probe_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
  return m == verify_window_message ? 2002 : DefWindowProcW(h, m, w, l);
}

HWND window(const wchar_t* title, HWND owner, int x, int y, int w, int h, bool show, bool probe) {
  const DWORD style = WS_POPUP | (show ? WS_VISIBLE : 0);
  const auto wnd = CreateWindowExW(0, probe ? L"AnvilProbeFixture" : L"AnvilGameFixture", title, style, x, y, w, h, owner, nullptr,
                                   GetModuleHandleW(nullptr), nullptr);
  if (!wnd) check(HRESULT_FROM_WIN32(GetLastError()), "CreateWindowExW");
  return wnd;
}

struct Chain {
  ComPtr<IDXGISwapChain> chain;
  ComPtr<ID3D11Texture2D> texture;
  ComPtr<ID3D11RenderTargetView> target;
  Device& device;
  HWND hwnd;
  const char* name;
};

Chain create_chain(Device& device, HWND hwnd, UINT w, UINT h, const char* name, bool modern) {
  Chain result{{}, {}, {}, device, hwnd, name};
  if (!modern) {
    DXGI_SWAP_CHAIN_DESC desc{};
    desc.BufferCount = 2;
    desc.BufferDesc.Width = w;
    desc.BufferDesc.Height = h;
    desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.SampleDesc.Count = 1;
    desc.OutputWindow = hwnd;
    desc.Windowed = TRUE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    check(device.factory->CreateSwapChain(device.device.Get(), &desc, &result.chain), "CreateSwapChain");
  } else {
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = w;
    desc.Height = h;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.SampleDesc.Count = 1;
    desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    ComPtr<IDXGIFactory2> factory;
    ComPtr<IDXGISwapChain1> chain;
    check(device.factory.As(&factory), "Factory2");
    check(factory->CreateSwapChainForHwnd(device.device.Get(), hwnd, &desc, nullptr, nullptr, &chain),
          "CreateSwapChainForHwnd");
    check(chain.As(&result.chain), "SwapChain base");
  }
  std::printf("fixture chain %s sc=%p window=%p\n", name, static_cast<void*>(result.chain.Get()), static_cast<void*>(hwnd));
  return result;
}

void modes(const Device& dev, const char* phase) {
  ComPtr<IDXGIOutput> out;
  const HRESULT have = dev.adapter->EnumOutputs(0, &out);
  if (FAILED(have)) {
    std::printf("fixture modes %s unavailable %08lx\n", phase, static_cast<unsigned long>(have));
    return;
  }
  UINT n = 0;
  check(out->GetDisplayModeList(DXGI_FORMAT_R8G8B8A8_UNORM, 0, &n, nullptr), "mode count");
  std::vector<DXGI_MODE_DESC> modes(n);
  check(out->GetDisplayModeList(DXGI_FORMAT_R8G8B8A8_UNORM, 0, &n, modes.data()), "game-facing modes");
  std::printf("fixture modes %s count=%u", phase, n);
  for (unsigned k = 0; k < std::min(n, 7u); ++k) std::printf(" %ux%u", modes[k].Width, modes[k].Height);
  const auto mode = std::max_element(modes.begin(), modes.end(), [](const auto& a, const auto& b) {
    return a.Width * a.Height < b.Width * b.Height;
  });
  if (mode != modes.end()) std::printf(" max=%ux%u", mode->Width, mode->Height);
  std::puts("");
}

bool backbuffer(Chain& link) {
  check(link.chain->GetBuffer(0, IID_PPV_ARGS(&link.texture)), "GetBuffer");
  ComPtr<ID3D11Device> owner;
  link.texture->GetDevice(&owner);
  D3D11_TEXTURE2D_DESC tex{};
  DXGI_SWAP_CHAIN_DESC desc{};
  link.texture->GetDesc(&tex);
  check(link.chain->GetDesc(&desc), "chain GetDesc");
  const bool ok = owner.Get() == link.device.device.Get();
  std::printf("fixture buffer %s owner=%p correct=%d texture=%ux%u reported=%ux%u\n", link.name,
              static_cast<void*>(owner.Get()), ok, tex.Width, tex.Height, desc.BufferDesc.Width, desc.BufferDesc.Height);
  if (ok) check(link.device.device->CreateRenderTargetView(link.texture.Get(), nullptr, &link.target), "RTV on owning device");
  return ok;
}

void pump() {
  MSG message;
  while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }
}

void draw(Chain& link, int count, bool present1) {
  if (!link.target) return;
  const bool main = std::string_view(link.name) == "game" || std::string_view(link.name) == "replacement";
  const float color[4] = {main ? .25f : .85f, main ? .55f : .26f, .66f, 1};
  for (int i=0; i<count; ++i) {
    pump();
    ID3D11RenderTargetView* rtv = link.target.Get();
    link.device.deferred->OMSetRenderTargets(1, &rtv, nullptr);
    link.device.deferred->ClearRenderTargetView(rtv, color);
    ComPtr<ID3D11CommandList> list;
    check(link.device.deferred->FinishCommandList(FALSE, &list), "fixture FinishCommandList");
    link.device.context->ExecuteCommandList(list.Get(), FALSE);
    if (present1) {
      ComPtr<IDXGISwapChain1> chain;
      check(link.chain.As(&chain), "Present1 interface");
      DXGI_PRESENT_PARAMETERS args{};
      check(chain->Present1(0, 0, &args), "Present1");
    } else {
      check(link.chain->Present(0, 0), "Present");
    }
  }
  std::printf("fixture presents %s %d\n", link.name, count);
}

}  // namespace

int main(int argc, char** argv) {
  if (!std::freopen("fixture-results.txt", "wb", stdout)) return 4;
  setvbuf(stdout, nullptr, _IONBF, 0);
  if (argc < 2) return 1;
  const std::string_view scenario(argv[1]);
  const bool first = scenario.starts_with("first");
  const bool standalone = scenario.find("bare") != std::string_view::npos;
  const bool auxiliary = scenario.find("aux") != std::string_view::npos;
  const bool modern = scenario.find("modern") != std::string_view::npos;
  const bool before_present = scenario.find("before-present") != std::string_view::npos;
  const bool shown_probe = auxiliary || scenario.find("visible") != std::string_view::npos;

  WNDCLASSW cls{};
  cls.hInstance = GetModuleHandleW(nullptr);
  cls.lpfnWndProc = game_proc;
  cls.lpszClassName = L"AnvilGameFixture";
  if (!RegisterClassW(&cls)) check(HRESULT_FROM_WIN32(GetLastError()), "RegisterClassW");
  cls.lpfnWndProc = probe_proc;
  cls.lpszClassName = L"AnvilProbeFixture";
  if (!RegisterClassW(&cls)) check(HRESULT_FROM_WIN32(GetLastError()), "RegisterClassW probe");
  const HWND game = window(L"Main viewport", nullptr, 0, 0, 1280, 720, true, false);
  const HWND probe = standalone ? nullptr : window(L"Auxiliary viewport", auxiliary ? game : nullptr, 31, 29, 296, 172, shown_probe, true);

  Device probe_device;
  if (first) {
    probe_device = create_device("probe");
    modes(probe_device, "first-device");
  }
  Device game_device = create_device("game");
  modes(game_device, "before-chain");
  bool all_correct = true;
  if (first && probe) {
    auto idle = create_chain(probe_device, probe, 296, 172, "probe", modern);
    check(idle.chain->Present(0, DXGI_PRESENT_TEST), "probe Present TEST");
    if (auxiliary) {
      all_correct &= backbuffer(idle);
      draw(idle, 4, modern);
    }
  }

  auto game_chain = create_chain(game_device, game, 1280, 720, "game", modern);
  all_correct &= backbuffer(game_chain);
  if (!before_present) draw(game_chain, 7, modern);
  if (!first) probe_device = create_device("probe");
  if (!first && probe) {
    auto idle = create_chain(probe_device, probe, 296, 172, "probe", modern);
    check(idle.chain->Present(0, DXGI_PRESENT_TEST), "late probe TEST");
    all_correct &= backbuffer(idle);
    if (auto* f=std::fopen("capture","wb")) { std::fputs("2\n", f); std::fclose(f); }
    if (!before_present) draw(game_chain, 24, modern);
    draw(idle, 4, modern);
    draw(game_chain, 7, modern);
  }
  modes(game_device, "after-chain");
  const LRESULT game_msg = SendMessageW(game, verify_window_message, 0, 0);
  const LRESULT probe_msg = probe ? SendMessageW(probe, verify_window_message, 0, 0) : 2002;
  std::printf("fixture window routing game=%lld probe=%lld\n", static_cast<long long>(game_msg), static_cast<long long>(probe_msg));
  all_correct &= game_msg == 1001 && probe_msg == 2002;
  if (scenario.find("replace") != std::string_view::npos) {
    game_device.context->ClearState();
    game_device.context->Flush();
    game_chain.target.Reset();
    game_chain.texture.Reset();
    game_chain.chain.Reset();
    auto replacement = create_chain(game_device, game, 1066, 600, "replacement", modern);
    all_correct &= backbuffer(replacement);
    draw(replacement, 7, modern);
  }
  std::printf("fixture complete correct=%d\n", all_correct);
  return all_correct ? 0 : 3;
}

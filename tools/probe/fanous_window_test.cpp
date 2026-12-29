// A stand-in for Mirage that checks the one-eye window (tools/lab/fanous-window-test): a program that makes its picture as large as
// its window, as Origins does. The display is two eyes wide. It prints what the "game" sees and how wide the swapchain really is
// (GetSourceSize, which the mod doesn't touch), and rewrites fanous.ini while it runs.
//   fanous-window-test.exe [grow|growfull] EYE_WINDOW...     one value for each stretch of frames; the first is there from the start
// growfull: as Mirage does it (r39, r40). Its window is one eye wide at first, then the display makes it as large as itself, and the
// program asks for a picture as wide as the whole window, although it was told half. grow: the same with ResizeBuffers(0, 0), "as large as the window".
#include <d3d12.h>
#include <dxgi1_4.h>
#include <windowsx.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

using Microsoft::WRL::ComPtr;
#define CHECK(x) do { if (const HRESULT hr = (x); FAILED(hr)) { printf("FAILED: %s: 0x%08lx\n", #x, hr); fflush(stdout); ExitProcess(1); } } while (0)

namespace {
UINT g_width, g_height;  // that the window told
int g_mouse = -1, g_click = -1;
LRESULT CALLBACK procedure(HWND window, UINT message, WPARAM w, LPARAM l) {
  if (message == WM_SIZE && w != SIZE_MINIMIZED) g_width = LOWORD(l), g_height = HIWORD(l);
  if (message == WM_MOUSEMOVE) g_mouse = GET_X_LPARAM(l);
  if (message == WM_LBUTTONDOWN) g_click = GET_X_LPARAM(l);
  return DefWindowProcW(window, message, w, l);
}
void pump() {
  for (MSG m; PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE);) DispatchMessageW(&m);
}
}  // namespace

int main(int argc, char** argv) {
  wchar_t folder[MAX_PATH]{};
  GetModuleFileNameW(nullptr, folder, MAX_PATH);
  *wcsrchr(folder, L'\\') = 0;
  const std::wstring ini = std::wstring(folder) + L"\\fanous.ini";
  const int screen = GetSystemMetrics(SM_CXSCREEN), height = GetSystemMetrics(SM_CYSCREEN);
  const bool full = argc > 1 && !strcmp(argv[1], "growfull"), grow = full || (argc > 1 && !strcmp(argv[1], "grow"));
  if (grow) --argc, ++argv;
  WNDCLASSW c{};
  c.lpfnWndProc = procedure, c.hInstance = GetModuleHandleW(nullptr), c.lpszClassName = L"fanous-window-test";
  RegisterClassW(&c);
  const HWND window = CreateWindowW(c.lpszClassName, L"Mirage", WS_POPUP | WS_VISIBLE, 0, 0, grow ? screen / 2 : screen, height, nullptr, nullptr, c.hInstance, nullptr);
  for (int i = 0; i < 20; ++i) pump(), Sleep(20);
  const auto d3d12 = LoadLibraryW((std::wstring(folder) + L"\\d3d12.dll").c_str());
  const auto create = reinterpret_cast<decltype(&D3D12CreateDevice)>(GetProcAddress(d3d12, "D3D12CreateDevice"));
  const auto make = reinterpret_cast<decltype(&CreateDXGIFactory1)>(GetProcAddress(LoadLibraryW(L"dxgi.dll"), "CreateDXGIFactory1"));
  ComPtr<IDXGIFactory2> factory;
  ComPtr<IDXGIAdapter1> adapter;
  ComPtr<ID3D12Device> dev;
  CHECK(make(IID_PPV_ARGS(&factory)));
  CHECK(factory->EnumAdapters1(0, &adapter));
  CHECK(create(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)));
  ComPtr<ID3D12CommandQueue> queue;
  D3D12_COMMAND_QUEUE_DESC q{};
  CHECK(dev->CreateCommandQueue(&q, IID_PPV_ARGS(&queue)));
  ComPtr<ID3D12CommandAllocator> memory;
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> fence;
  UINT64 value = 0;
  CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&memory)));
  CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, memory.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());
  CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
  ComPtr<ID3D12DescriptorHeap> heap;
  D3D12_DESCRIPTOR_HEAP_DESC h{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
  CHECK(dev->CreateDescriptorHeap(&h, IID_PPV_ARGS(&heap)));
  RECT r{};
  GetClientRect(window, &r);
  UINT w = r.right, hh = r.bottom;
  DXGI_SWAP_CHAIN_DESC1 d{};
  d.Width = w, d.Height = hh, d.Format = DXGI_FORMAT_R8G8B8A8_UNORM, d.SampleDesc.Count = 1, d.BufferCount = 2;
  d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  ComPtr<IDXGISwapChain1> one;
  ComPtr<IDXGISwapChain3> chain;
  CHECK(factory->CreateSwapChainForHwnd(queue.Get(), window, &d, nullptr, nullptr, &one));
  CHECK(one.As(&chain));
  const auto wait = [&] {
    CHECK(queue->Signal(fence.Get(), ++value));
    while (fence->GetCompletedValue() < value) Sleep(1);
  };
  bool grown = false;
  for (int stretch = 1; stretch < argc; ++stretch) {
    if (stretch > 1) {
      Sleep(1100);  // for the file's time
      WritePrivateProfileStringW(L"stereo", L"eye_window", std::wstring(argv[stretch], argv[stretch] + strlen(argv[stretch])).c_str(), ini.c_str());
    }
    for (int frame = 0; frame < 200; ++frame) {
      pump();
      if (grow && !grown && frame == 20) {
        SetWindowPos(window, nullptr, 0, 0, screen, height, SWP_NOZORDER);
        pump();
      }
      const bool now = grow && !grown && frame >= 20;
      if (now || (g_width && (g_width != w || g_height != hh))) {
        if (g_width) w = g_width, hh = g_height;
        wait();
        CHECK(chain->ResizeBuffers(2, !now ? w : full ? UINT(screen) : 0, !now ? hh : full ? UINT(height) : 0, DXGI_FORMAT_UNKNOWN, 0));
        grown = grown || now;
      }
      ComPtr<ID3D12Resource> buffer;
      CHECK(chain->GetBuffer(chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer)));
      if (buffer->GetDesc().Width != w) {
        printf("FAILED: the game's buffer is %llu wide, not %u\n", (unsigned long long)buffer->GetDesc().Width, w);
        return 1;
      }
      CHECK(memory->Reset());
      CHECK(list->Reset(memory.Get(), nullptr));
      D3D12_RESOURCE_BARRIER b{};
      b.Transition = {buffer.Get(), 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET};
      list->ResourceBarrier(1, &b);
      const auto view = heap->GetCPUDescriptorHandleForHeapStart();
      dev->CreateRenderTargetView(buffer.Get(), nullptr, view);
      const float color[]{.1f, .3f, .6f, 1};
      list->ClearRenderTargetView(view, color, 0, nullptr);
      std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
      list->ResourceBarrier(1, &b);
      CHECK(list->Close());
      ID3D12CommandList* lists[]{list.Get()};
      queue->ExecuteCommandLists(1, lists);
      CHECK(chain->Present(0, 0));
      wait();
      Sleep(5);
    }
    UINT real = 0, real_h = 0;
    CHECK(chain->GetSourceSize(&real, &real_h));
    RECT client{}, outer{};
    GetClientRect(window, &client), GetWindowRect(window, &outer);
    POINT in{LONG(screen * 3 / 4), 10}, out{LONG(screen / 4), 10};
    ScreenToClient(window, &in), ClientToScreen(window, &out);
    SendMessageW(window, WM_MOUSEMOVE, 0, MAKELPARAM(screen * 3 / 4, 10));
    const int moved = g_mouse;
    // A click as the mouse makes it, through Wine's input: where the message says it is, and where the program finds the pointer itself.
    SetForegroundWindow(window);
    SetCursorPos(screen * 3 / 4, 10);
    INPUT click[2]{};
    click[0].type = click[1].type = INPUT_MOUSE;
    click[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN, click[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
    g_click = -1;
    SendInput(2, click, sizeof(INPUT));
    for (int i = 0; i < 10 && g_click < 0; ++i) pump(), Sleep(20);
    POINT at{};
    GetCursorPos(&at), ScreenToClient(window, &at);
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode), mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT, mode.dmPelsWidth = 12345, mode.dmPelsHeight = 7;
    const LONG changed = ChangeDisplaySettingsExW(nullptr, &mode, nullptr, CDS_FULLSCREEN, nullptr);
    printf("eye_window=%s: screen %d, client %ld, window %ld, picture %u, swapchain %u, pointer in %ld out %ld moved %d, click %d found at %ld, mode change %ld\n",
           argv[stretch], GetSystemMetrics(SM_CXSCREEN), client.right, outer.right - outer.left, w, real, in.x, out.x, moved, g_click, at.x, changed);
    fflush(stdout);
  }
  wait();
  puts("DONE");
  fflush(stdout);
  ExitProcess(0);
}

#include "ports/fanous_window.h"

#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <iterator>
#include <mutex>

#include "core/iat.h"
#include "core/log.h"
#include "ports/bifrost_present.h"
#include "ports/bifrost_wide.h"

namespace fanous::window {
namespace {
// As Pharos does it (src/core/display.cpp), where the same engine showed what is needed: the window's sizes and WM_SIZE say
// one eye, mode changes are answered without making them, and the monitor is left alone. The mouse is as in the D3D11 ports
// (anvil11_coordinates.cpp): the pointer crosses the whole display while the game's crosses one eye.
using CallHwndParam = ULONG_PTR(WINAPI*)(HWND, DWORD_PTR, DWORD);
using ChangeDisplay = LONG(WINAPI*)(void*, DEVMODEW*, HWND, DWORD, void*);
CallHwndParam call_original{};
ChangeDisplay change_original{};
std::atomic<bool> g_on{}, g_ready{};
std::atomic<HWND> g_window{};
std::atomic<int> g_lines{};
thread_local bool t_inside{};

// user32 passes these four through one function of win32u, told apart by a code that is Wine's own: learned from a call of each.
enum Call { client_rect, window_rect, to_client, to_screen, calls };
DWORD g_codes[calls]{~0u, ~0u, ~0u, ~0u};
thread_local int t_learning{calls};
thread_local const void* t_witness{};

struct Inside {
  bool before{t_inside};
  Inside() { t_inside = true; }
  ~Inside() { t_inside = before; }
};
bool within(const void* address, HMODULE module) {
  const auto base = reinterpret_cast<uintptr_t>(module), at = reinterpret_cast<uintptr_t>(address);
  if (!base) return false;
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
  return at >= base && at < base + nt->OptionalHeader.SizeOfImage;
}
// Who called user32: the game itself, not DXVK, Wine or this mod, which work for the game but need the real window.
bool from_game() {
  static const HMODULE exe = GetModuleHandleW(nullptr), user = GetModuleHandleW(L"user32.dll");
  void* frames[8];
  const int n = RtlCaptureStackBackTrace(0, 8, frames, nullptr);
  int i = 0;
  while (i < n && !within(frames[i], user)) ++i;
  while (i < n && within(frames[i], user)) ++i;
  return i < n && within(frames[i], exe);
}
// The width of a window that covers its monitor, else 0: only such a one holds both eyes.
LONG covering(HWND window) {
  if (!window || GetAncestor(window, GA_ROOT) != window) return 0;
  DWORD process = 0;
  GetWindowThreadProcessId(window, &process);
  if (process != GetCurrentProcessId()) return 0;
  RECT r{};
  MONITORINFO m{};
  m.cbSize = sizeof(m);
  if (!GetClientRect(window, &r) || !GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY), &m)) return 0;
  return r.right > 1 && r.right == m.rcMonitor.right - m.rcMonitor.left && r.bottom == m.rcMonitor.bottom - m.rcMonitor.top ? r.right : 0;
}
LONG one_eye(LONG x) { return x >= 0 ? x / 2 : (x - 1) / 2; }
bool say() { return g_lines.fetch_add(1, std::memory_order_relaxed) < 24; }

ULONG_PTR WINAPI call_hook(HWND window, DWORD_PTR param, DWORD code) {
  if (t_learning < calls && param) {
    const void* argument = t_learning <= window_rect ? *reinterpret_cast<void* const*>(param) : reinterpret_cast<const void*>(param);
    if (argument == t_witness) g_codes[t_learning] = code, t_learning = calls;
  }
  if (!g_on || !g_ready || t_inside || !param) return call_original(window, param, code);
  const int call = int(std::find(std::begin(g_codes), std::end(g_codes), code) - std::begin(g_codes));
  if (call == calls || !from_game()) return call_original(window, param, code);
  Inside inside;
  const LONG width = covering(window);
  if (!width) return call_original(window, param, code);
  if (call == to_screen) {
    POINT p = *reinterpret_cast<POINT*>(param);
    p.x *= 2;
    const auto result = call_original(window, reinterpret_cast<DWORD_PTR>(&p), code);
    if (result) *reinterpret_cast<POINT*>(param) = p;
    return result;
  }
  RECT* rect = call == to_client ? nullptr : *reinterpret_cast<RECT**>(param);
  const auto result = call_original(window, param, code);
  if (!result) return result;
  if (call == to_client) {
    auto& p = *reinterpret_cast<POINT*>(param);
    p.x = one_eye(p.x);
  } else if (rect && rect->right - rect->left == width) {
    rect->right = rect->left + width / 2;
    if (say()) ACO_LOG("Fanous: %s of the game's window: %ld wide, told as %ld", call == client_rect ? "GetClientRect" : "GetWindowRect", width, width / 2);
  }
  return result;
}
LONG WINAPI change_hook(void* device, DEVMODEW* mode, HWND window, DWORD flags, void* param) {
  if (!g_on || !mode || (flags & CDS_TEST)) return change_original(device, mode, window, flags, param);
  if (say()) ACO_LOG("Fanous: a change of the display's mode to %lux%lu answered without making it", mode->dmPelsWidth, mode->dmPelsHeight);
  return DISP_CHANGE_SUCCESSFUL;
}

constexpr wchar_t kBefore[] = L"Fanous.EyeWindow";
LRESULT CALLBACK procedure(HWND window, UINT message, WPARAM w, LPARAM l) {
  const auto before = reinterpret_cast<WNDPROC>(GetPropW(window, kBefore));
  if (!before) return DefWindowProcW(window, message, w, l);
  if (message == WM_NCDESTROY) {
    HWND mine = window;
    g_window.compare_exchange_strong(mine, nullptr);
    RemovePropW(window, kBefore);
  } else if (g_on && g_ready) {
    // Wheel messages hold positions on the screen, which the game converts itself.
    const bool mouse = (message >= WM_MOUSEFIRST && message <= WM_XBUTTONDBLCLK && message != WM_MOUSEWHEEL) || message == WM_MOUSEHOVER;
    if (mouse || (message == WM_SIZE && w != SIZE_MINIMIZED)) {
      Inside inside;
      const LONG width = covering(window);
      if (width && mouse) {
        l = MAKELPARAM(one_eye(GET_X_LPARAM(l)), GET_Y_LPARAM(l));
      } else if (width && LOWORD(l) == width) {
        if (say()) ACO_LOG("Fanous: WM_SIZE %dx%d, told as %ldx%d", LOWORD(l), HIWORD(l), width / 2, HIWORD(l));
        l = MAKELPARAM(width / 2, HIWORD(l));
      }
    }
  }
  return CallWindowProcW(before, window, message, w, l);
}
void install() {  // once, when the key is 1 for the first time
  static std::once_flag once;
  std::call_once(once, [] {
    const auto user = GetModuleHandleW(L"user32.dll");
    if (!user || !aco::iat_hook(user, "win32u.dll", "NtUserCallHwndParam", reinterpret_cast<void*>(call_hook), reinterpret_cast<void**>(&call_original))) {
      ACO_LOG("Fanous: no one-eye window: Wine's user32 isn't as expected");
      return;
    }
    const HWND desktop = GetDesktopWindow();
    RECT r{};
    POINT p{};
    t_witness = &r;
    t_learning = client_rect, GetClientRect(desktop, &r);
    t_learning = window_rect, GetWindowRect(desktop, &r);
    t_witness = &p;
    t_learning = to_client, ScreenToClient(desktop, &p);
    t_learning = to_screen, ClientToScreen(desktop, &p);
    t_learning = calls, t_witness = nullptr;
    const bool known = std::all_of(std::begin(g_codes), std::end(g_codes),
                                   [](DWORD c) { return c != ~0u && std::count(std::begin(g_codes), std::end(g_codes), c) == 1; });
    const bool modes = aco::iat_hook(user, "win32u.dll", "NtUserChangeDisplaySettings", reinterpret_cast<void*>(change_hook), reinterpret_cast<void**>(&change_original));
    g_ready = known && modes;
    ACO_LOG("Fanous: the one-eye window is %s (codes %lu %lu %lu %lu, display modes %d)", g_ready ? "ready" : "off: Wine's calls weren't recognised",
            g_codes[0], g_codes[1], g_codes[2], g_codes[3], modes);
  });
}
// The game learns its window's size anew, through the procedure above.
void tell(HWND window) {
  if (!GetPropW(window, kBefore)) {
    const auto before = GetWindowLongPtrW(window, GWLP_WNDPROC);
    if (!before || !SetPropW(window, kBefore, reinterpret_cast<HANDLE>(before))) return;
    SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(procedure));
  }
  RECT r{};
  Inside inside;
  if (GetClientRect(window, &r) && r.right > 0) PostMessageW(window, WM_SIZE, SIZE_RESTORED, MAKELPARAM(r.right, r.bottom));
}
}  // namespace

void configure() {
  const bool want = bifrost::option(L"stereo", L"eye_window", 1) != 0 && bifrost::wide::requested();
  if (want == g_on) return;
  if (want) install();
  if (!g_ready) return;
  g_on = want, g_lines = 0;
  ACO_LOG("Fanous: the game's window is now %s", want ? "one eye wide to the game" : "as wide as it is");
  if (const HWND window = g_window) tell(window);
}
void watch(HWND window, UINT asked) {
  g_window = window;
  Inside inside;
  const LONG width = covering(window);
  ACO_LOG("Fanous: the game asked for a picture %u wide; its window is %s, %ld wide (one-eye window %s)%s", asked, width ? "the whole display" : "not the whole display", width, g_on ? "on" : "off",
          !g_on && width && LONG(asked) == width ? ". It follows its window: each eye would be the whole display wide ([stereo] eye_window=1)" : "");
  if (g_on) tell(window);
}
UINT one_eye_picture(HWND window, UINT asked) {
  if (!g_on || !g_ready) return asked;
  Inside inside;
  const LONG width = covering(window);
  if (!width || (asked && LONG(asked) != width)) return asked;
  ACO_LOG("Fanous: the game asked for a picture %u wide (0: as its window) while its window holds both eyes: made %ld wide", asked, width / 2);
  return UINT(width / 2);
}
}  // namespace fanous::window

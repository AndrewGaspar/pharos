// Unity's desktop size (docs/LUMIERE.md, "The render size").
//
// In exclusive fullscreen Unity resizes to the desktop's size, whatever its ACU.ini resolution says,
// and sizes its in-world targets from that mode (live, runs r14-r18). With SR's scaled mode list the
// desktop's size is not among the shown modes: the game first applies the list's first entry, then
// asks for the desktop size directly, and loads the world at it. So while SR renders below the
// display size, ACU.exe's own desktop queries (the screen metrics, the monitor's rectangle, the
// current display mode and GetDeviceCaps) answer the desktop's size scaled by the render scale: the
// game then picks the shown mode that maps back to the real desktop mode. Other callers (DXVK, Wine,
// this proxy) see the real display. Wine's user32 and gdi32 reach win32u through their import
// tables (core/iat.h); GetMonitorInfoW and GetSystemMetrics are NtUserCallTwoParam /
// NtUserCallOneParam with a code that changes between Wine versions, learned at install by calling
// them once (as core/display.cpp does for Aegis).
#include <windows.h>

#include <atomic>

#include "core/iat.h"
#include "core/log.h"
#include "ports/anvil11_sr.h"

namespace lumiere {
namespace {
using CallTwoFn = ULONG_PTR(WINAPI*)(ULONG_PTR, ULONG_PTR, ULONG);
using CallOneFn = ULONG_PTR(WINAPI*)(ULONG_PTR, ULONG);
using EnumSettingsFn = BOOL(WINAPI*)(void*, DWORD, DEVMODEW*, DWORD);
using DeviceCapsFn = INT(WINAPI*)(HDC, INT);
CallTwoFn o_call_two = nullptr;
CallOneFn o_call_one = nullptr;
EnumSettingsFn o_enum_settings = nullptr;
DeviceCapsFn o_device_caps = nullptr;
std::atomic<unsigned> g_code_monitor{~0u}, g_code_metrics{~0u};
thread_local int t_learn = 0;
thread_local ULONG_PTR t_learn_arg = 0;
std::atomic<int> g_logs{0};
std::atomic<LONG> g_real_w{0}, g_real_h{0};  // the monitor's real size (install)
using CallHwndParamFn = ULONG_PTR(WINAPI*)(HWND, DWORD_PTR, DWORD);
CallHwndParamFn o_call_hwnd_param = nullptr;
std::atomic<unsigned> g_code_client{~0u}, g_code_window{~0u};

bool in_module(uintptr_t a, HMODULE m) {
  if (!m) return false;
  auto base = reinterpret_cast<uintptr_t>(m);
  auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
  return a >= base && a < base + nt->OptionalHeader.SizeOfImage;
}

// True when the first caller outside this proxy, user32 and gdi32 is ACU.exe.
bool from_game() {
  static const HMODULE exe = GetModuleHandleW(nullptr);
  static const HMODULE self = [] {
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&from_game), &m);
    return m;
  }();
  static const HMODULE user32 = GetModuleHandleW(L"user32.dll");
  static const HMODULE gdi32 = GetModuleHandleW(L"gdi32.dll");
  void* frames[8];
  const USHORT n = RtlCaptureStackBackTrace(0, 8, frames, nullptr);
  for (USHORT i = 0; i < n; ++i) {
    auto a = reinterpret_cast<uintptr_t>(frames[i]);
    if (in_module(a, self) || in_module(a, user32) || in_module(a, gdi32)) continue;
    return in_module(a, exe);
  }
  return false;
}

// The size ACU.exe is told for a real size (unchanged unless SR shows scaled modes).
void shown(LONG w, LONG h, LONG* sw, LONG* sh) {
  UINT a = UINT(w), b = UINT(h);
  if (w > 0 && h > 0) anvil11::sr::shown_size(UINT(w), UINT(h), &a, &b);
  *sw = LONG(a);
  *sh = LONG(b);
}
bool faking() { return anvil11::sr::scaling_modes(); }
bool log_one() { return g_logs.fetch_add(1) < 48; }

ULONG_PTR WINAPI hk_call_two(ULONG_PTR a, ULONG_PTR b, ULONG code) {
  if (t_learn == 1 && b == t_learn_arg) {
    t_learn = 0;
    g_code_monitor = code;
  }
  ULONG_PTR r = o_call_two(a, b, code);
  if (r && code == g_code_monitor.load() && from_game()) {
    auto* mi = reinterpret_cast<MONITORINFO*>(b);
    if (mi && mi->cbSize >= sizeof(MONITORINFO)) {
      const RECT m = mi->rcMonitor;
      if (faking()) {
        LONG sw, sh;
        shown(m.right - m.left, m.bottom - m.top, &sw, &sh);
        mi->rcMonitor.right = m.left + sw;
        mi->rcMonitor.bottom = m.top + sh;
        mi->rcWork = mi->rcMonitor;
      }
      if (log_one())
        ACO_LOG("desktop: game GetMonitorInfo %ldx%ld -> %ldx%ld", m.right - m.left, m.bottom - m.top,
                mi->rcMonitor.right - mi->rcMonitor.left, mi->rcMonitor.bottom - mi->rcMonitor.top);
    }
  }
  return r;
}

ULONG_PTR WINAPI hk_call_one(ULONG_PTR a, ULONG code) {
  if (t_learn == 2 && a == t_learn_arg) {
    t_learn = 0;
    g_code_metrics = code;
  }
  ULONG_PTR r = o_call_one(a, code);
  if (code == g_code_metrics.load() &&
      (a == SM_CXSCREEN || a == SM_CYSCREEN || a == SM_CXVIRTUALSCREEN || a == SM_CYVIRTUALSCREEN) && from_game()) {
    ULONG_PTR out = r;
    const bool x = a == SM_CXSCREEN || a == SM_CXVIRTUALSCREEN;
    if (faking() && LONG(r) == (x ? g_real_w.load() : g_real_h.load())) {
      LONG sw, sh;
      shown(g_real_w.load(), g_real_h.load(), &sw, &sh);
      out = ULONG_PTR(x ? sw : sh);
    }
    if (log_one()) ACO_LOG("desktop: game GetSystemMetrics(%llu) %llu -> %llu", (unsigned long long)a,
                           (unsigned long long)r, (unsigned long long)out);
    return out;
  }
  return r;
}

BOOL WINAPI hk_enum_settings(void* dev, DWORD index, DEVMODEW* dm, DWORD flags) {
  BOOL r = o_enum_settings(dev, index, dm, flags);
  if (r && dm && (index == ENUM_CURRENT_SETTINGS || index == ENUM_REGISTRY_SETTINGS) && from_game()) {
    const DWORD w = dm->dmPelsWidth, h = dm->dmPelsHeight;
    if (faking()) {
      LONG sw, sh;
      shown(LONG(w), LONG(h), &sw, &sh);
      dm->dmPelsWidth = DWORD(sw);
      dm->dmPelsHeight = DWORD(sh);
    }
    if (log_one())
      ACO_LOG("desktop: game EnumDisplaySettings(%ld) %lux%lu -> %lux%lu", long(index), w, h, dm->dmPelsWidth,
              dm->dmPelsHeight);
  }
  return r;
}

// The game's own GetClientRect / GetWindowRect: a window covering the whole display (fullscreen)
// has the scaled size, as the mode it picked. Wine 11's user32 makes both NtUserCallHwndParam(hwnd,
// &{RECT* rect, UINT dpi}, code).
ULONG_PTR WINAPI hk_call_hwnd_param(HWND w, DWORD_PTR p, DWORD code) {
  if ((t_learn == 3 || t_learn == 4) && p && *reinterpret_cast<ULONG_PTR*>(p) == t_learn_arg) {
    (t_learn == 3 ? g_code_client : g_code_window) = code;
    t_learn = 0;
  }
  ULONG_PTR r = o_call_hwnd_param(w, p, code);
  const bool client = code == g_code_client.load(), window = code == g_code_window.load();
  if (!r || !p || (!client && !window) || !faking()) return r;
  auto* rc = *reinterpret_cast<RECT**>(p);
  if (!rc || rc->right - rc->left != g_real_w.load() || rc->bottom - rc->top != g_real_h.load() || !from_game())
    return r;
  LONG sw, sh;
  shown(g_real_w.load(), g_real_h.load(), &sw, &sh);
  if (log_one())
    ACO_LOG("desktop: game %s %ldx%ld -> %ldx%ld", client ? "GetClientRect" : "GetWindowRect", rc->right - rc->left,
            rc->bottom - rc->top, sw, sh);
  rc->right = rc->left + sw;
  rc->bottom = rc->top + sh;
  return r;
}

INT WINAPI hk_device_caps(HDC dc, INT index) {
  INT r = o_device_caps(dc, index);
  if ((index == HORZRES || index == VERTRES || index == DESKTOPHORZRES || index == DESKTOPVERTRES) && from_game()) {
    INT out = r;
    const bool x = index == HORZRES || index == DESKTOPHORZRES;
    if (faking() && r == (x ? g_real_w.load() : g_real_h.load())) {
      LONG sw, sh;
      shown(g_real_w.load(), g_real_h.load(), &sw, &sh);
      out = INT(x ? sw : sh);
    }
    if (log_one()) ACO_LOG("desktop: game GetDeviceCaps(%d) %d -> %d", index, r, out);
    return out;
  }
  return r;
}
}  // namespace

// profile().install: at the game's first device.
void install_desktop() {
  static bool done = false;
  if (done) return;
  done = true;
  HMODULE u = GetModuleHandleW(L"user32.dll");
  const bool two = aco::iat_hook(u, "win32u.dll", "NtUserCallTwoParam", reinterpret_cast<void*>(hk_call_two),
                                 reinterpret_cast<void**>(&o_call_two));
  const bool one = aco::iat_hook(u, "win32u.dll", "NtUserCallOneParam", reinterpret_cast<void*>(hk_call_one),
                                 reinterpret_cast<void**>(&o_call_one));
  const bool modes = aco::iat_hook(u, "win32u.dll", "NtUserEnumDisplaySettings",
                                   reinterpret_cast<void*>(hk_enum_settings), reinterpret_cast<void**>(&o_enum_settings));
  const bool caps = aco::iat_hook(GetModuleHandleW(L"gdi32.dll"), "win32u.dll", "NtGdiGetDeviceCaps",
                                  reinterpret_cast<void*>(hk_device_caps), reinterpret_cast<void**>(&o_device_caps));
  if (two) {
    MONITORINFO mi{sizeof(mi)};
    t_learn_arg = reinterpret_cast<ULONG_PTR>(&mi);
    t_learn = 1;
    GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
    t_learn = 0;
    g_real_w = mi.rcMonitor.right - mi.rcMonitor.left;
    g_real_h = mi.rcMonitor.bottom - mi.rcMonitor.top;
  }
  if (one) {
    t_learn_arg = SM_CYVIRTUALSCREEN;
    t_learn = 2;
    GetSystemMetrics(SM_CYVIRTUALSCREEN);
    t_learn = 0;
  }
  const bool rects = aco::iat_hook(u, "win32u.dll", "NtUserCallHwndParam", reinterpret_cast<void*>(hk_call_hwnd_param),
                                   reinterpret_cast<void**>(&o_call_hwnd_param));
  if (rects) {
    RECT r{};
    t_learn_arg = reinterpret_cast<ULONG_PTR>(&r);
    t_learn = 3;
    GetClientRect(GetDesktopWindow(), &r);
    t_learn = 4;
    GetWindowRect(GetDesktopWindow(), &r);
    t_learn = 0;
  }
  ACO_LOG("desktop: hooks monitor=%d (code %d) metrics=%d (code %d) modes=%d caps=%d rects=%d (codes %d %d); "
          "monitor %ldx%ld",
          two, int(g_code_monitor.load()), one, int(g_code_metrics.load()), modes, caps, rects,
          int(g_code_client.load()), int(g_code_window.load()), g_real_w.load(), g_real_h.load());
}

// profile().window_message: WM_SIZE and WM_DISPLAYCHANGE at the display's real size carry the
// scaled size, as the game's mode.
void window_message(unsigned msg, intptr_t* l) {
  if ((msg != WM_SIZE && msg != WM_DISPLAYCHANGE) || !faking()) return;
  const LONG w = LOWORD(*l), h = HIWORD(*l);
  if (w != g_real_w.load() || h != g_real_h.load()) return;
  LONG sw, sh;
  shown(w, h, &sw, &sh);
  const LPARAM s = MAKELPARAM(sw, sh);
  if (log_one())
    ACO_LOG("desktop: %s %ldx%ld told as %ux%u", msg == WM_SIZE ? "WM_SIZE" : "WM_DISPLAYCHANGE", w, h, LOWORD(s),
            HIWORD(s));
  *l = s;
}
}  // namespace lumiere

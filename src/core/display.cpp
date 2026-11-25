#include "core/display.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>

#include "core/config.h"
#include "core/iat.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/quiver.h"

// The game's window follows the shape the phone shows (docs/PORTS.md, "Touch: full screen").
//
// Odyssey in borderless mode (WindowMode=3) keeps its window at the monitor's size: when anything
// else resizes it, the game gets WM_SIZE, calls ResizeBuffers at that size, then puts the window
// back over the whole monitor and resizes again (live, rayblaster r12). Quiver's live resize changes
// the display under the game and gamescope resizes its window (WM_SIZE only: under Wine the game's
// window gets no WM_DISPLAYCHANGE, per the Quiver session), so the game follows by itself. Until it
// does (a host without live resize, or a phone whose shape differs from the display), Aegis gives
// the window the viewport's shape, as large as the monitor allows, and holds it there: the window's
// WM_WINDOWPOSCHANGING is rewritten to that size whoever moves it (the game's own snap back, Wine
// syncing the X window), and the game's display mode switches are refused meanwhile. The rest
// (render resolution, UI, DLSS, FG, stereo) follows the swapchain's ResizeBuffers, as for a window
// resized by hand (live r15).

namespace aco {
namespace {
std::atomic<HWND> g_hwnd{};
std::atomic<UINT> g_bw{}, g_bh{};
WNDPROC g_prev_proc = nullptr;

// The size the window is held at (0 = not held), and where.
std::atomic<int> g_tx{}, g_ty{}, g_tw{}, g_th{};
// Lab override (`quiver lab call <i> display target W H`), else from the viewport.
std::atomic<int> g_force_w{}, g_force_h{};
std::atomic<float> g_view_aspect{0};  // video w/h from the latest touch viewport; 0 = no touch client
std::atomic<int> g_rewrites{};
std::atomic<bool> g_dirty{true};

// While the window is held, the game answers a window smaller than the monitor by switching the
// display to the mode nearest the window (332x720 -> 320x240, live r14). Refuse those switches.
using ChangeDisplayFn = LONG(WINAPI*)(void*, DEVMODEW*, HWND, DWORD, void*);
ChangeDisplayFn o_change_display = nullptr;
std::atomic<int> g_refused{};
std::atomic<ULONGLONG> g_settle_until{};  // and for a moment after the window is let go (stale WM_SIZEs)

LONG WINAPI hk_change_display(void* dev, DEVMODEW* mode, HWND hwnd, DWORD flags, void* lp) {
  if ((g_tw.load() > 0 || GetTickCount64() < g_settle_until.load()) && !(flags & CDS_TEST) && mode) {
    if (g_refused.fetch_add(1) < 16)
      ACO_LOG("display: refused a display mode change to %lux%lu while the window is held", mode->dmPelsWidth,
              mode->dmPelsHeight);
    return DISP_CHANGE_BADMODE;
  }
  LONG r = o_change_display(dev, mode, hwnd, flags, lp);
  ACO_LOG("display: mode change to %lux%lu flags=0x%lx -> %ld (thread %lu)", mode ? mode->dmPelsWidth : 0,
          mode ? mode->dmPelsHeight : 0, flags, r, GetCurrentThreadId());
  return r;
}

// Odyssey boxes its whole frame to 16:9 on a display narrower than 16:9 (a 590x1280 display:
// world and menus in a 590x332 band, render 360x640; live r16), but renders a narrow window on a
// 16:9 display at the window's full shape (332x720 on 1280x720: render 222x480, live r15).
// `[touch] portrait=full` (experimental, off by default) shows the game a display of the same
// height at 16:9 while the window is held on a narrow display: the current mode and the mode list's
// entry at that size, the monitor's rectangle, the screen metrics and GetDeviceCaps. Aegis's own
// queries see the real display. Wine's user32 reaches win32u through its import table;
// GetMonitorInfoW and GetSystemMetrics are NtUserCallTwoParam / NtUserCallOneParam with a code
// that changes between Wine versions, so the codes are learned at startup by calling them once.
// Live r19-r20: the game made its window at the shown size but kept the 16:9 band, so something
// else decides the band. Not solved; kept for the next attempt.
thread_local bool t_real = false;
struct RealDisplay {
  bool old = t_real;
  RealDisplay() { t_real = true; }
  ~RealDisplay() { t_real = old; }
};
std::atomic<int> g_fake_w{}, g_fake_h{};  // the display shown to the game; 0 = the real one
std::atomic<int> g_show_w{}, g_show_h{};  // lab override of the shown display
std::atomic<long> g_real_l{}, g_real_t{}, g_real_r{}, g_real_b{};
thread_local int t_learn = 0;
thread_local ULONG_PTR t_learn_arg = 0;  // the argument that identifies the learning call
std::atomic<unsigned> g_code_monitor{~0u}, g_code_metrics{~0u};

using CallTwoFn = ULONG_PTR(WINAPI*)(ULONG_PTR, ULONG_PTR, ULONG);
using CallOneFn = ULONG_PTR(WINAPI*)(ULONG_PTR, ULONG);
using EnumSettingsFn = BOOL(WINAPI*)(void*, DWORD, DEVMODEW*, DWORD);
CallTwoFn o_call_two = nullptr;
CallOneFn o_call_one = nullptr;
EnumSettingsFn o_enum_settings = nullptr;

bool faking() { return !t_real && g_fake_w.load() > 0; }
std::atomic<int> g_diag{0};  // log this many display queries (after a WM_SIZE; lab diagnosis)
bool diag() { return !t_real && g_diag.load() > 0 && g_diag.fetch_sub(1) > 0; }

using DeviceCapsFn = INT(WINAPI*)(HDC, INT);
DeviceCapsFn o_device_caps = nullptr;
INT WINAPI hk_device_caps(HDC dc, INT index) {
  INT r = o_device_caps(dc, index);
  if ((index == HORZRES || index == VERTRES || index == DESKTOPHORZRES || index == DESKTOPVERTRES) && diag())
    ACO_LOG("display: diag GetDeviceCaps(%d) = %d (thread %lu)", index, r, GetCurrentThreadId());
  if (faking()) {
    if (index == HORZRES || index == DESKTOPHORZRES) return g_fake_w.load();
    if (index == VERTRES || index == DESKTOPVERTRES) return g_fake_h.load();
  }
  return r;
}

ULONG_PTR WINAPI hk_call_two(ULONG_PTR a, ULONG_PTR b, ULONG code) {
  if (t_learn == 1 && b == t_learn_arg) {
    t_learn = 0;
    g_code_monitor = code;
  }
  ULONG_PTR r = o_call_two(a, b, code);
  if (diag()) ACO_LOG("display: diag CallTwoParam(code %lu) (thread %lu)", code, GetCurrentThreadId());
  if (r && code == g_code_monitor.load() && faking()) {
    auto* mi = reinterpret_cast<MONITORINFO*>(b);
    if (mi && mi->cbSize >= sizeof(MONITORINFO) && mi->rcMonitor.left == g_real_l.load() &&
        mi->rcMonitor.top == g_real_t.load() && mi->rcMonitor.right == g_real_r.load() &&
        mi->rcMonitor.bottom == g_real_b.load()) {
      mi->rcMonitor.right = mi->rcMonitor.left + g_fake_w.load();
      mi->rcMonitor.bottom = mi->rcMonitor.top + g_fake_h.load();
      mi->rcWork = mi->rcMonitor;
    }
  }
  return r;
}

ULONG_PTR WINAPI hk_call_one(ULONG_PTR a, ULONG code) {
  if (t_learn == 2 && a == t_learn_arg) {
    t_learn = 0;
    g_code_metrics = code;
  }
  if (code == g_code_metrics.load() && diag()) ACO_LOG("display: diag GetSystemMetrics(%llu)", (unsigned long long)a);
  if (code == g_code_metrics.load() && faking()) {
    if (a == SM_CXSCREEN || a == SM_CXVIRTUALSCREEN) return g_fake_w.load();
    if (a == SM_CYSCREEN || a == SM_CYVIRTUALSCREEN) return g_fake_h.load();
  }
  return o_call_one(a, code);
}

BOOL WINAPI hk_enum_settings(void* dev, DWORD index, DEVMODEW* dm, DWORD flags) {
  BOOL r = o_enum_settings(dev, index, dm, flags);
  if (diag()) ACO_LOG("display: diag EnumDisplaySettings(%ld) %lux%lu", long(index), dm ? dm->dmPelsWidth : 0, dm ? dm->dmPelsHeight : 0);
  // The current mode, and the mode list's entry at the display's size (the game looks for it there).
  if (r && dm && faking() &&
      (index == ENUM_CURRENT_SETTINGS || index == ENUM_REGISTRY_SETTINGS ||
       (long(dm->dmPelsWidth) == g_real_r.load() - g_real_l.load() &&
        long(dm->dmPelsHeight) == g_real_b.load() - g_real_t.load()))) {
    dm->dmPelsWidth = g_fake_w.load();
    dm->dmPelsHeight = g_fake_h.load();
  }
  return r;
}

void install_display_hooks() {
  HMODULE u = GetModuleHandleW(L"user32.dll");
  bool two = iat_hook(u, "win32u.dll", "NtUserCallTwoParam", reinterpret_cast<void*>(hk_call_two),
                      reinterpret_cast<void**>(&o_call_two));
  bool one = iat_hook(u, "win32u.dll", "NtUserCallOneParam", reinterpret_cast<void*>(hk_call_one),
                      reinterpret_cast<void**>(&o_call_one));
  bool modes = iat_hook(u, "win32u.dll", "NtUserEnumDisplaySettings", reinterpret_cast<void*>(hk_enum_settings),
                        reinterpret_cast<void**>(&o_enum_settings));
  if (two) {
    MONITORINFO mi{sizeof(mi)};
    HMONITOR mon = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    t_learn_arg = reinterpret_cast<ULONG_PTR>(&mi);
    t_learn = 1;
    GetMonitorInfoW(mon, &mi);
    t_learn = 0;
  }
  if (one) {
    t_learn_arg = SM_CYVIRTUALSCREEN;
    t_learn = 2;
    GetSystemMetrics(SM_CYVIRTUALSCREEN);
    t_learn = 0;
  }
  bool caps = iat_hook(GetModuleHandleW(L"gdi32.dll"), "win32u.dll", "NtGdiGetDeviceCaps",
                      reinterpret_cast<void*>(hk_device_caps), reinterpret_cast<void**>(&o_device_caps));
  ACO_LOG("display: GetDeviceCaps hook %d", caps);
  ACO_LOG("display: hooks monitor=%d (code %d) metrics=%d (code %d) modes=%d", two, int(g_code_monitor.load()), one,
          int(g_code_metrics.load()), modes);
}

RECT monitor_rect(HWND w);
RECT target_rect(HWND w);

LRESULT CALLBACK observe_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_SIZE:
      ACO_LOG("display: WM_SIZE %u %ux%u", unsigned(wp), unsigned(LOWORD(lp)), unsigned(HIWORD(lp)));
      if (lab_active()) g_diag = 60;
      g_dirty = true;
      break;
    case WM_WINDOWPOSCHANGING: {
      auto* p = reinterpret_cast<WINDOWPOS*>(lp);
      int tw = g_tw.load();
      if (tw > 0) {
        // The display changed under the game (Quiver's live resize): hold at the new shape now,
        // not at the one worked out for the old display.
        RECT m = monitor_rect(hwnd);
        if (m.left != g_real_l.load() || m.top != g_real_t.load() || m.right != g_real_r.load() ||
            m.bottom != g_real_b.load()) {
          RECT t = target_rect(hwnd);
          ACO_LOG("display: the display is now %ldx%ld", m.right - m.left, m.bottom - m.top);
          g_tx = t.left;
          g_ty = t.top;
          g_th = t.bottom - t.top;
          g_tw = tw = t.right - t.left;
          g_real_l = m.left;
          g_real_t = m.top;
          g_real_r = m.right;
          g_real_b = m.bottom;
          g_dirty = true;
        }
      }
      if (tw > 0 && !(p->flags & SWP_NOSIZE)) {
        int th = g_th.load(), tx = g_tx.load(), ty = g_ty.load();
        if (p->cx != tw || p->cy != th) {
          if (g_rewrites.fetch_add(1) < 16)
            ACO_LOG("display: changing %d,%d %dx%d flags=0x%x -> %dx%d (thread %lu)", p->x, p->y, p->cx, p->cy,
                    p->flags, tw, th, GetCurrentThreadId());
          p->x = tx;
          p->y = ty;
          p->cx = tw;
          p->cy = th;
          p->flags &= ~SWP_NOMOVE;
        }
      }
      break;
    }
    case WM_DISPLAYCHANGE:
      ACO_LOG("display: WM_DISPLAYCHANGE %ux%u", unsigned(LOWORD(lp)), unsigned(HIWORD(lp)));
      g_dirty = true;
      break;
  }
  return CallWindowProcW(g_prev_proc, hwnd, msg, wp, lp);
}

// The monitor under the window's top-left corner (not MonitorFromWindow: the held window may be
// mostly outside the monitor it started on).
RECT monitor_rect(HWND w) {
  RealDisplay real;
  RECT wr{};
  GetWindowRect(w, &wr);
  MONITORINFO mi{sizeof(mi)};
  if (!GetMonitorInfoW(MonitorFromPoint({wr.left, wr.top}, MONITOR_DEFAULTTOPRIMARY), &mi))
    return {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
  return mi.rcMonitor;
}

// Where the window should be: {0,0,0,0} = leave it to the game.
RECT target_rect(HWND w) {
  RECT m = monitor_rect(w);
  int mw = m.right - m.left, mh = m.bottom - m.top;
  int fw = g_force_w.load(), fh = g_force_h.load();
  if (fw > 0 && fh > 0) return {m.left, m.top, m.left + fw, m.top + fh};
  float a = g_view_aspect.load();
  if (!(a > 0) || mw <= 0 || mh <= 0 || !config().display_follow) return {};
  // The viewport's shape, as large as the monitor holds (the monitor itself once Quiver resizes it).
  int w2 = mw, h2 = int(std::lround(mw / a));
  if (h2 > mh) {
    h2 = mh;
    w2 = int(std::lround(mh * a));
  }
  w2 &= ~1;
  h2 &= ~1;
  if (std::abs(w2 - mw) <= 2 && std::abs(h2 - mh) <= 2) return {m.left, m.top, m.right, m.bottom};
  return {m.left, m.top, m.left + w2, m.top + h2};
}

// A narrow display (portrait) is shown to the game at 16:9 while the window is held, or as soon as
// a touch viewport arrives (the game reads the display before it makes its window).
void update_shown(bool held) {
  HWND w = g_hwnd.load();
  RECT m;
  if (w) {
    m = monitor_rect(w);
  } else {
    RealDisplay real;
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi)) return;
    m = mi.rcMonitor;
  }
  int mw = m.right - m.left, mh = m.bottom - m.top;
  int fw = 0, fh = 0;
  if (held && config().display_portrait == "full" && mw > 0 && mh > 0 && mw * 9 < mh * 16) {
    fh = mh;
    fw = int(std::lround(mh * 16.0 / 9.0)) & ~1;
  }
  if (g_show_w.load() > 0) {  // lab: `display show W H`
    fw = g_show_w.load();
    fh = g_show_h.load();
  }
  g_real_l = m.left;
  g_real_t = m.top;
  g_real_r = m.right;
  g_real_b = m.bottom;
  g_fake_h = fh;
  if (g_fake_w.exchange(fw) != fw) {
    ACO_LOG("display: the game is shown a %dx%d display (real %dx%d)", fw ? fw : mw, fw ? fh : mh, mw, mh);
    if (w) PostMessageW(w, WM_DISPLAYCHANGE, 32, MAKELPARAM(fw ? fw : mw, fw ? fh : mh));
  }
}

void apply() {
  HWND w = g_hwnd.load();
  if (!w) return;
  RECT t = target_rect(w);
  int tw = t.right - t.left, th = t.bottom - t.top;
  int old_w = g_tw.exchange(tw);
  g_tx = t.left;
  g_ty = t.top;
  g_th = th;
  update_shown(tw > 0);
  RECT c{};
  GetClientRect(w, &c);
  if (tw > 0 && (c.right != tw || c.bottom != th)) {
    ACO_LOG("display: window %ldx%ld -> %dx%d", c.right, c.bottom, tw, th);
    // Async: the window's thread may be waiting on this one (the render thread).
    SetWindowPos(w, nullptr, t.left, t.top, tw, th, SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
  } else if (tw == 0 && old_w > 0) {
    RECT m = monitor_rect(w);
    RealDisplay real;
    DEVMODEW cur{}, reg{};
    cur.dmSize = reg.dmSize = sizeof(DEVMODEW);
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &cur) &&
        EnumDisplaySettingsW(nullptr, ENUM_REGISTRY_SETTINGS, &reg) &&
        (cur.dmPelsWidth != reg.dmPelsWidth || cur.dmPelsHeight != reg.dmPelsHeight)) {
      LONG r = ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);
      ACO_LOG("display: mode %lux%lu back to %lux%lu -> %ld", cur.dmPelsWidth, cur.dmPelsHeight, reg.dmPelsWidth,
              reg.dmPelsHeight, r);
      m = monitor_rect(w);
    }
    ACO_LOG("display: released; window back to the monitor %ldx%ld", m.right - m.left, m.bottom - m.top);
    g_settle_until = GetTickCount64() + 2000;
    SetWindowPos(w, nullptr, m.left, m.top, m.right - m.left, m.bottom - m.top,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
  }
}

void on_view(const TouchView& v) {
  float w = v.video[2] > 0 && v.video[3] > 0 ? v.video[2] : v.screen_w;
  float h = v.video[2] > 0 && v.video[3] > 0 ? v.video[3] : v.screen_h;
  g_view_aspect = v.orientation.empty() || !(w > 0) || !(h > 0) ? 0.f : w / h;
  g_dirty = true;
  if (!g_hwnd.load()) update_shown(g_view_aspect.load() > 0 && config().display_follow);
}

std::string info() {
  RealDisplay real;
  HWND w = g_hwnd.load();
  RECT wr{}, cr{};
  GetWindowRect(w, &wr);
  GetClientRect(w, &cr);
  RECT m = monitor_rect(w);
  std::string mons;
  EnumDisplayMonitors(
      nullptr, nullptr,
      [](HMONITOR, HDC, LPRECT r, LPARAM p) -> BOOL {
        char b[64];
        snprintf(b, sizeof(b), "%s[%ld,%ld,%ld,%ld]", reinterpret_cast<std::string*>(p)->empty() ? "" : ",", r->left,
                 r->top, r->right - r->left, r->bottom - r->top);
        *reinterpret_cast<std::string*>(p) += b;
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&mons));
  char buf[768];
  snprintf(buf, sizeof(buf),
           "{\"window\":[%ld,%ld,%ld,%ld],\"client\":[%ld,%ld],\"monitor\":[%ld,%ld,%ld,%ld],\"buffer\":[%u,%u],"
           "\"held\":[%d,%d],\"shown\":[%d,%d],\"viewport_aspect\":%.4f,\"rewrites\":%d,\"screen\":[%d,%d],\"monitors\":[%s]}",
           wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top, cr.right, cr.bottom, m.left, m.top,
           m.right - m.left, m.bottom - m.top, g_bw.load(), g_bh.load(), g_tw.load(), g_th.load(), g_fake_w.load(), g_fake_h.load(),
           g_view_aspect.load(), g_rewrites.load(), GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN),
           mons.c_str());
  return buf;
}
}  // namespace

void display_init() {
  if (config().display_portrait == "full") install_display_hooks();
  if (!iat_hook(GetModuleHandleW(L"user32.dll"), "win32u.dll", "NtUserChangeDisplaySettings",
                reinterpret_cast<void*>(hk_change_display), reinterpret_cast<void**>(&o_change_display)))
    ACO_LOG("display: user32 does not import win32u!NtUserChangeDisplaySettings");
  quiver_touch_on_viewport(on_view);
  lab_verb("display", [](const std::vector<std::string>& a, bool& ok) -> std::string {
    if (!g_hwnd.load()) return lab_error(ok, "no presenting window yet");
    if (a.size() >= 3 && a[0] == "target") {
      g_force_w = atoi(a[1].c_str());
      g_force_h = atoi(a[2].c_str());
      g_dirty = true;
    } else if (a.size() >= 2 && a[0] == "target" && a[1] == "off") {
      g_force_w = 0;
      g_force_h = 0;
      g_dirty = true;
    }
    else if (a.size() >= 3 && a[0] == "show") {
      g_show_w = atoi(a[1].c_str());
      g_show_h = atoi(a[2].c_str());
      g_dirty = true;
    } else if (a.size() >= 2 && a[0] == "show" && a[1] == "off") {
      g_show_w = 0;
      g_show_h = 0;
      g_dirty = true;
    }
    else if (a.size() >= 1 && a[0] == "reset") {
      // Back to the registry's mode (the game may have switched the display while testing).
      LONG r = ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);
      ACO_LOG("display: reset the display mode -> %ld", r);
    }
    if (!a.empty()) wait_presents(30, 5000);
    return info();
  });
}

void display_on_present(IDXGISwapChain* sc) {
  DXGI_SWAP_CHAIN_DESC d{};
  if (FAILED(sc->GetDesc(&d))) return;
  g_bw = d.BufferDesc.Width;
  g_bh = d.BufferDesc.Height;
  if (g_hwnd.load() != d.OutputWindow) {
    g_hwnd = d.OutputWindow;
    g_dirty = true;
    if (!g_prev_proc) {
      g_prev_proc = reinterpret_cast<WNDPROC>(
          SetWindowLongPtrW(d.OutputWindow, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(observe_proc)));
      ACO_LOG("display: window %p (%ux%u)", static_cast<void*>(d.OutputWindow), g_bw.load(), g_bh.load());
    }
  }
  // A display resize from the host shows up as a new monitor size and a WM_SIZE.
  static int n = 0;
  if (g_dirty.exchange(false) || ++n % 10 == 0) apply();
}
}  // namespace aco

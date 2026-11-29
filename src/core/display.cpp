#include "core/display.h"

#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>

#include "core/config.h"
#include "core/d3d11_title.h"
#include "core/hyprland.h"
#include "core/iat.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/quiver.h"
#ifdef AEGIS_ODYSSEY
#include "world/odyssey_key_queue.h"
#endif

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
// syncing the X window), and the game's display mode switches are answered without changing the
// mode. The rest (render resolution, UI, DLSS, FG, stereo) follows the swapchain's ResizeBuffers,
// as for a window resized by hand (live r15).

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
// Virtual size (experiment): WM_SIZE reaches the game with this size instead of the window's.
std::atomic<int> g_virt_w{}, g_virt_h{};

// A side-by-side 3D stream (Quiver's display hint, core/hyprland.h) with stereo on: the display is
// both eyes (3840x1080 for 1920x1080 eyes) and the game's window, which the stream's gamescope
// forces to the display's size, is one eye wide to the game. Without this Origins follows its
// window to 3840x1080 per eye (its ACO.ini says 1920x1080): mode changes to 2560x1080, 1920x1080
// and 3840x1080, ResizeBuffers 3840x1080, a 7680-wide stereo swapchain (live, lab r66). With it:
// the game's own GetClientRect / GetWindowRect of its window and its WM_SIZE say half the width
// while the window covers the whole display, and its mode changes are answered without changing
// the mode; ResizeBuffers 1920x1080, a 3840x1080 swapchain, DXVK's buffer 3840x1080 (r73).
// The monitor itself is not shown one eye wide: with that (portrait=full's hooks) the game put its
// window at 1920x1080 and, even with the window held at 3840, DXVK's surface stayed 1920 wide and
// both eyes were squeezed into the left half (r67-r72).
std::atomic<bool> g_eye_split{false};

// Dialogue in portrait (`[touch] dialog_portrait=letterbox`). Odyssey frames its conversation and
// narration cameras for the window's full height, then draws its 16:9 cinematic band over the
// middle of the frame: on a portrait window the band shows a small piece of the shot, enlarged
// (docs/PORTS.md, "Dialogue in portrait"). While the context is `dialog`, the window is held at
// 16:9 across the phone's width instead, so the shot is framed as in landscape and the phone shows
// it letterboxed. Hysteresis: the context must hold for kDialogIn ms to enter, and be gone for
// kDialogOut ms to leave, so a brief flicker (a camera cut, the resize itself) resizes nothing.
std::atomic<bool> g_dialog_box{};
std::atomic<int> g_dialog_force{-1};  // lab: `display dialog on|off|auto` (-1 = from the context)
constexpr ULONGLONG kDialogIn = 250, kDialogOut = 1500;

// While the window is held, the game answers a window smaller than the monitor by switching the
// display to the mode nearest the window (332x720 -> 320x240, live r14). Those switches must not
// happen. Refusing them (DISP_CHANGE_BADMODE) was dev.8's answer; with a refusal, every change from
// one held size to another (portrait <-> landscape, release, even 590 -> 591) flipped Odyssey to
// windowed mode: it rewrote ACOdyssey.ini WindowMode=3 -> 2 and rendered at 2/3 of the ini's
// resolution from then on (live, rayblaster aegis-markers r23, r30-r33). `g_cds` picks the answer:
// 0 refuse, 1 report success without changing the mode, 2 let it through (lab: `display cds ...`).
using ChangeDisplayFn = LONG(WINAPI*)(void*, DEVMODEW*, HWND, DWORD, void*);
ChangeDisplayFn o_change_display = nullptr;
std::atomic<int> g_refused{};
std::atomic<int> g_cds{1};
std::atomic<int> g_cds_startup{1};  // the same, before the window exists while a touch viewport is up
std::atomic<ULONGLONG> g_settle_until{};  // and for a moment after the window is let go (stale WM_SIZEs)

// Called directly from the game's executable (user32 between), not from Wine, DXVK or this mod: only the
// nearest frames count, since DXVK and this mod run inside the game's own calls (Present).
bool called_by_game() {
  void* frames[3];
  USHORT n = RtlCaptureStackBackTrace(1, 3, frames, nullptr);
  static const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  static const uintptr_t end =
      base + reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew)
                 ->OptionalHeader.SizeOfImage;
  for (USHORT i = 0; i < n; ++i)
    if (reinterpret_cast<uintptr_t>(frames[i]) >= base && reinterpret_cast<uintptr_t>(frames[i]) < end) return true;
  return false;
}

// The game's frames on the stack (RVAs in the exe), for the log.
std::string game_callers() {
  void* frames[24];
  USHORT n = RtlCaptureStackBackTrace(1, 24, frames, nullptr);
  auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
  uintptr_t end = base + nt->OptionalHeader.SizeOfImage;
  std::string s;
  for (USHORT i = 0; i < n && s.size() < 80; ++i) {
    auto a = reinterpret_cast<uintptr_t>(frames[i]);
    if (a < base || a >= end) continue;
    char b[24];
    snprintf(b, sizeof(b), "%s0x%llx", s.empty() ? "" : ",", static_cast<unsigned long long>(a - base));
    s += b;
  }
  return s;
}

LONG WINAPI hk_change_display(void* dev, DEVMODEW* mode, HWND hwnd, DWORD flags, void* lp) {
  bool held = g_tw.load() > 0 || GetTickCount64() < g_settle_until.load();
  bool early = !held && !g_hwnd.load() && g_view_aspect.load() > 0 && config().display_follow;
  const bool split = g_eye_split.load();
  int answer = split ? 1 : held ? g_cds.load() : early ? g_cds_startup.load() : 2;
  if (answer != 2 && !(flags & CDS_TEST) && mode) {
    if (g_refused.fetch_add(1) < 24)
      ACO_LOG("display: %s a display mode change to %lux%lu (fields 0x%lx, flags 0x%lx, %s; game %s)",
              answer == 1 ? "answered success without" : "refused", mode->dmPelsWidth, mode->dmPelsHeight,
              mode->dmFields, flags,
              split ? "side-by-side stream" : held ? "window held" : "before the window, touch viewport up",
              game_callers().c_str());
    return answer == 1 ? DISP_CHANGE_SUCCESSFUL : DISP_CHANGE_BADMODE;
  }
  LONG r = o_change_display(dev, mode, hwnd, flags, lp);
  ACO_LOG("display: mode change to %lux%lu flags=0x%lx -> %ld (thread %lu; game %s)", mode ? mode->dmPelsWidth : 0,
          mode ? mode->dmPelsHeight : 0, flags, r, GetCurrentThreadId(), game_callers().c_str());
  return r;
}

// The game's own ini (Documents\Assassin's Creed Odyssey\ACOdyssey.ini). If the game switches
// itself to windowed while Aegis holds its window (above), the switch is written there and would
// stay for the next launch. The window mode keys are read before the first hold; a change to them
// seen during a hold (or just after a release) is undone in the file, again whenever the game
// writes it later in the session, and at exit. A change made while nothing is held is the
// person's own and is kept.
struct IniMode {
  int window_mode = -1, last_fullscreen = -1;
  bool operator==(const IniMode& o) const { return window_mode == o.window_mode && last_fullscreen == o.last_fullscreen; }
};
std::mutex g_ini_mu;
std::wstring g_ini_path;
bool g_ini_have = false;   // g_ini_saved holds the values from before the first hold
bool g_ini_guard = false;  // a hold changed them: keep the file at g_ini_saved
IniMode g_ini_saved;
FILETIME g_ini_time{};
std::atomic<ULONGLONG> g_ini_window_until{};  // a change seen until then counts as the hold's

bool read_file(const std::wstring& p, std::string& out) {
  FILE* f = _wfopen(p.c_str(), L"rb");
  if (!f) return false;
  char b[4096];
  size_t n;
  out.clear();
  while ((n = fread(b, 1, sizeof(b), f)) > 0) out.append(b, n);
  fclose(f);
  return true;
}

// Visits each `key=value` line of [Graphics]: fn(key, value start, value end) on the text.
template <class Fn>
void each_graphics_key(const std::string& t, Fn fn) {
  bool in = false;
  size_t i = 0;
  while (i < t.size()) {
    size_t e = t.find('\n', i);
    if (e == std::string::npos) e = t.size();
    size_t le = e;
    if (le > i && t[le - 1] == '\r') --le;
    std::string line = t.substr(i, le - i);
    if (!line.empty() && line[0] == '[') {
      in = line.rfind("[Graphics]", 0) == 0;
    } else if (in) {
      size_t eq = line.find('=');
      if (eq != std::string::npos) fn(line.substr(0, eq), i + eq + 1, le);
    }
    i = e + 1;
  }
}

bool parse_ini_mode(const std::string& t, IniMode& m) {
  m = {};
  each_graphics_key(t, [&](const std::string& k, size_t a, size_t b) {
    if (k == "WindowMode") m.window_mode = atoi(t.substr(a, b - a).c_str());
    if (k == "LastUsedFullscreenMode") m.last_fullscreen = atoi(t.substr(a, b - a).c_str());
  });
  return m.window_mode >= 0;
}

bool ini_time(FILETIME& t) {
  WIN32_FILE_ATTRIBUTE_DATA d{};
  if (!GetFileAttributesExW(g_ini_path.c_str(), GetFileExInfoStandard, &d)) return false;
  t = d.ftLastWriteTime;
  return true;
}

// Puts g_ini_saved's values back into the file, leaving every other byte as the game wrote it.
bool restore_ini(const std::string& t) {
  std::string out;
  size_t at = 0;
  each_graphics_key(t, [&](const std::string& k, size_t a, size_t b) {
    int v = k == "WindowMode" ? g_ini_saved.window_mode : k == "LastUsedFullscreenMode" ? g_ini_saved.last_fullscreen : -1;
    if (v < 0) return;
    out += t.substr(at, a - at);
    out += std::to_string(v);
    at = b;
  });
  out += t.substr(at);
  std::wstring tmp = g_ini_path + L".aegis-tmp";
  FILE* f = _wfopen(tmp.c_str(), L"wb");
  if (!f) return false;
  bool ok = fwrite(out.data(), 1, out.size(), f) == out.size();
  ok = fclose(f) == 0 && ok;
  if (!ok || !MoveFileExW(tmp.c_str(), g_ini_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    DeleteFileW(tmp.c_str());
    return false;
  }
  ini_time(g_ini_time);
  return true;
}

void ini_snapshot() {
  std::lock_guard lock(g_ini_mu);
  if (g_ini_have) return;
  if (g_ini_path.empty()) {
    wchar_t* docs = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) {
      g_ini_path = std::wstring(docs) + title::game_ini;
      CoTaskMemFree(docs);
    }
  }
  std::string t;
  if (g_ini_path.empty() || !read_file(g_ini_path, t) || !parse_ini_mode(t, g_ini_saved)) {
    ACO_LOG("display: no window mode in the game's ini (%ls); not guarding it", g_ini_path.c_str());
    g_ini_path.clear();
    g_ini_have = true;
    return;
  }
  ini_time(g_ini_time);
  g_ini_have = true;
  ACO_LOG("display: the game's ini before the hold: WindowMode=%d LastUsedFullscreenMode=%d", g_ini_saved.window_mode,
          g_ini_saved.last_fullscreen);
}

// Called every few presents and at exit (force: read even if the time is unchanged).
void ini_check(bool force, bool exiting = false) {
  // At exit, a thread killed while holding the lock must not hang the game's exit.
  std::unique_lock lock(g_ini_mu, std::defer_lock);
  if (exiting ? !lock.try_lock() : (lock.lock(), false)) return;
  if (!g_ini_have || g_ini_path.empty()) return;
  FILETIME t{};
  if (!ini_time(t)) return;
  if (!force && CompareFileTime(&t, &g_ini_time) == 0) return;
  g_ini_time = t;
  std::string text;
  IniMode now;
  if (!read_file(g_ini_path, text) || !parse_ini_mode(text, now) || now == g_ini_saved) return;
  bool ours = g_tw.load() > 0 || GetTickCount64() < g_ini_window_until.load();
  if (!ours && !g_ini_guard) {
    ACO_LOG("display: the game's ini now has WindowMode=%d LastUsedFullscreenMode=%d with nothing held: kept",
            now.window_mode, now.last_fullscreen);
    g_ini_saved = now;
    return;
  }
  if (!g_ini_guard)
    ACO_LOG("display: the game switched its window mode during the hold (ini WindowMode=%d -> %d, "
            "LastUsedFullscreenMode=%d -> %d); the ini keeps the values from before", g_ini_saved.window_mode,
            now.window_mode, g_ini_saved.last_fullscreen, now.last_fullscreen);
  g_ini_guard = true;
  bool ok = restore_ini(text);
  ACO_LOG("display: restored the game's ini WindowMode=%d LastUsedFullscreenMode=%d: %s", g_ini_saved.window_mode,
          g_ini_saved.last_fullscreen, ok ? "ok" : "FAILED");
}

// Borderless while a phone streams (`[touch] window_mode=borderless`, the default). In windowed
// mode (WindowMode=2) Odyssey renders at its ini's FullscreenWidth x FullscreenHeight times
// PixelDensity whatever its window: on the person's phone (2026-11-28, ini 5100x2868, 0.667) the
// portrait window 1320x2868 got a landscape render of 3402x1912, the portrait view squeezed into
// it: 1.7 times the window's pixels and 3.9 times those of a borderless render (880x1912). DLSS
// can't scale that render down to 1320 wide, so the game's TAA ran instead, and Frame Generation
// stopped with it. Borderless renders at the window's shape (docs/PORTS.md, "Touch").
// The game doesn't read its ini through the GetPrivateProfile* in its import table (hooked there,
// they were never called for WindowMode; aegis-touch2 r35). So when a phone's viewport is up
// before the game has a window, the file says WindowMode=3 until the game's window exists, and
// then gets the person's values back (`g_ini_saved`; the guard above keeps them from then on).
bool g_ini_lent = false;  // the file says 3 for the game's startup; put back at the first window

void ini_lend_borderless() {
#ifdef AEGIS_ODYSSEY
  if (config().display_window_mode != "borderless" || !config().display_follow) return;
  ini_snapshot();  // the person's values, before anything here changes the file
  std::lock_guard lock(g_ini_mu);
  if (g_ini_lent || g_ini_path.empty() || g_ini_saved.window_mode == 3) return;
  std::string t;
  if (!read_file(g_ini_path, t)) return;
  const IniMode person = g_ini_saved;
  g_ini_saved.window_mode = 3;  // restore_ini writes g_ini_saved: here, the lent value
  bool ok = restore_ini(t);
  g_ini_saved = person;
  g_ini_lent = ok;
  ACO_LOG("display: a phone streams: the game's ini says WindowMode=3 (borderless) until its window exists "
          "(the person's %d is put back then): %s", person.window_mode, ok ? "ok" : "FAILED");
#endif
}

void ini_take_back() {
  std::lock_guard lock(g_ini_mu);
  if (!g_ini_lent) return;
  g_ini_lent = false;
  std::string t;
  bool ok = read_file(g_ini_path, t) && restore_ini(t);
  ACO_LOG("display: the game's ini has the person's WindowMode=%d LastUsedFullscreenMode=%d back: %s",
          g_ini_saved.window_mode, g_ini_saved.last_fullscreen, ok ? "ok" : "FAILED");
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

// DXVK's fullscreen present rectangle. Odyssey's borderless mode (WindowMode=3) puts its DXGI swapchain
// in fullscreen, and DXVK's win32 WSI then gives Wine the monitor as the window's present rectangle
// (D3DKMTEscape D3DKMT_ESCAPE_SET_PRESENT_RECT_WINE, on entering fullscreen and on each mode change).
// While a window has one, Wine (win32u) keeps its X window over the whole monitor whatever its Win32
// rectangle, so the Vulkan surface, and DXVK's swapchain images, stay at the monitor's size: the held
// 331x720 back buffer was presented stretched over a 1280x720 swapchain (DXVK "Buffer size: 1280x720",
// X window 1280x720, live aegis-touch2 r46), on the person's phone 1320x2868 over 5100x2868. So while the
// window is held, its present rectangle is emptied at every move of the window (DXVK sets it right
// before moving the window to the monitor, and the game's own SetWindowPos calls recompute the X
// window from it), and the X window follows the Win32 one as in windowed mode.
using KmtEscapeFn = LONG(WINAPI*)(const void*);
struct KmtEscape {  // D3DKMT_ESCAPE
  UINT adapter, device, type, flags;
  void* data;
  UINT size, context;
};
constexpr UINT kEscapeSetPresentRectWine = 0x80000001;
std::atomic<int> g_present_clears{};
std::atomic<bool> g_present_keep{false};  // lab: `display present keep` leaves DXVK's rectangle alone
void clear_present_rect(HWND hwnd) {
  static const auto fn =
      reinterpret_cast<KmtEscapeFn>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"gdi32.dll"), "D3DKMTEscape")));
  if (!fn || g_present_keep.load()) return;
  RECT empty{};
  KmtEscape e{};
  e.type = kEscapeSetPresentRectWine;
  e.data = &empty;
  e.size = sizeof(empty);
  e.context = HandleToUlong(hwnd);
  const LONG r = fn(&e);
  if (g_present_clears.fetch_add(1) == 0) ACO_LOG("display: held: the window's present rectangle emptied -> 0x%lx", r);
}

LRESULT CALLBACK observe_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_SIZE:
      ACO_LOG("display: WM_SIZE %u %ux%u", unsigned(wp), unsigned(LOWORD(lp)), unsigned(HIWORD(lp)));
      if (g_virt_w.load() > 0 && wp != SIZE_MINIMIZED) {
        lp = MAKELPARAM(g_virt_w.load(), g_virt_h.load());
        ACO_LOG("display: WM_SIZE to the game as %dx%d", g_virt_w.load(), g_virt_h.load());
      } else if (g_eye_split.load() && wp != SIZE_MINIMIZED && LOWORD(lp) == g_real_r.load() - g_real_l.load()) {
        lp = MAKELPARAM(LOWORD(lp) / 2, HIWORD(lp));
        ACO_LOG("display: WM_SIZE to the game as %ux%u (one eye)", unsigned(LOWORD(lp)), unsigned(HIWORD(lp)));
      }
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
          g_ini_window_until = GetTickCount64() + 10000;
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
      if (tw > 0) clear_present_rect(hwnd);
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
    case WM_STYLECHANGED:
      if (wp == WPARAM(GWL_STYLE)) {
        auto* st = reinterpret_cast<STYLESTRUCT*>(lp);
        ACO_LOG("display: window style 0x%lx -> 0x%lx%s", st->styleOld, st->styleNew,
                g_tw.load() > 0 ? " (held)" : "");
      }
      break;
    case WM_DISPLAYCHANGE:
      ACO_LOG("display: WM_DISPLAYCHANGE %ux%u", unsigned(LOWORD(lp)), unsigned(HIWORD(lp)));
      g_dirty = true;
      break;
  }
  return CallWindowProcW(g_prev_proc, hwnd, msg, wp, lp);
}

// The game's window as the game sees it: the virtual size while one is set. Odyssey checks its
// window's rectangle every frame on the render thread and reads the client rectangle on its
// workers (a WM_SIZE with a rewritten size alone resized nothing, nor did a client rectangle
// faked from then on; live, aegis-perf r38-r46), not through its import table. Wine 11's
// user32!GetClientRect and GetWindowRect are NtUserCallHwndParam(hwnd, &{RECT* rect, UINT dpi},
// code), reached through user32's import table, which is hooked here. The codes are learned at
// startup by calling both once (Wine 11: 14 and 13).
using CallHwndParamFn = ULONG_PTR(WINAPI*)(HWND, DWORD_PTR, DWORD);
CallHwndParamFn o_call_hwnd_param = nullptr;
std::atomic<unsigned> g_code_client{~0u}, g_code_window{~0u};
std::atomic<int> g_client_fakes{0};
ULONG_PTR WINAPI hk_call_hwnd_param(HWND w, DWORD_PTR p, DWORD code) {
  if ((t_learn == 3 || t_learn == 4) && p && *reinterpret_cast<ULONG_PTR*>(p) == t_learn_arg) {
    (t_learn == 3 ? g_code_client : g_code_window) = code;
    t_learn = 0;
  }
  ULONG_PTR r = o_call_hwnd_param(w, p, code);
  if (r && p && !t_real && w && w == g_hwnd.load() && g_eye_split.load() && g_virt_w.load() <= 0 &&
      (code == g_code_client.load() || code == g_code_window.load())) {
    // Side-by-side stream: the game's window covering the whole display is one eye wide to the game
    // (only to it: Wine and DXVK size the window's surface from the real rectangle).
    auto* rc = *reinterpret_cast<RECT**>(p);
    const long dw = g_real_r.load() - g_real_l.load();
    if (rc && dw > 0 && rc->right - rc->left == dw && called_by_game()) {
      if (g_client_fakes.fetch_add(1) < 6)
        ACO_LOG("display: %s %ldx%ld -> %ldx%ld for the game (one eye; thread %lu, game %s)",
                code == g_code_client.load() ? "GetClientRect" : "GetWindowRect", rc->right - rc->left,
                rc->bottom - rc->top, dw / 2, rc->bottom - rc->top, GetCurrentThreadId(), game_callers().c_str());
      rc->right = rc->left + dw / 2;
    }
    return r;
  }
  if (!r || !p || t_real || !w || w != g_hwnd.load() || g_virt_w.load() <= 0) return r;
  const bool client = code == g_code_client.load(), window = code == g_code_window.load();
  if (!client && !window) return r;
  auto* rc = *reinterpret_cast<RECT**>(p);
  if (!rc) return r;
  if (g_client_fakes.fetch_add(1) < 6)
    ACO_LOG("display: %s %ldx%ld -> %dx%d for the game (thread %lu, game %s)", client ? "GetClientRect" : "GetWindowRect",
            rc->right - rc->left, rc->bottom - rc->top, g_virt_w.load(), g_virt_h.load(), GetCurrentThreadId(),
            game_callers().c_str());
  if (client) rc->left = rc->top = 0;
  rc->right = rc->left + g_virt_w.load();
  rc->bottom = rc->top + g_virt_h.load();
  return r;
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
  // Dialogue in portrait: 16:9 across the same width.
  if (a < 1.f && g_dialog_box.load()) h2 = std::min(h2, int(std::lround(w2 * 9.0 / 16.0)));
  // No rounding to even: a 1179-wide phone held at 1178 showed a dark column; odd widths render
  // and upscale (591 and 601 wide, live r33).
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
  int old_w = g_tw.load(), old_h = g_th.load();
  if (tw != old_w || th != old_h) g_ini_window_until = GetTickCount64() + 10000;
  if (tw > 0 && old_w == 0) ini_snapshot();
  g_tw = tw;
  g_tx = t.left;
  g_ty = t.top;
  g_th = th;
  update_shown(tw > 0);
  RECT c{};
  RealDisplay real_client;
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
  if (!g_hwnd.load() && g_view_aspect.load() > 0) ini_lend_borderless();
}

bool has_word(const std::string& list, const char* word) {
  size_t n = strlen(word);
  for (size_t i = 0; i <= list.size();) {
    size_t e = list.find(',', i);
    if (e == std::string::npos) e = list.size();
    if (e - i == n && list.compare(i, n, word) == 0) return true;
    i = e + 1;
  }
  return false;
}

// Every Present: whether dialogue is up long enough (or gone long enough) to change the hold.
void update_dialog() {
  float a = g_view_aspect.load();
  bool want = false;
  if (config().display_follow && config().display_dialog == "letterbox" && a > 0 && a < 1.f) {
    // Once in, `menu` and `confirm` keep the box: the pause menu over a conversation, and a
    // station's title banner, which reads as `menu` for seconds during narration (live r25).
    // Both are 16:9 screens, so the box suits them too.
    std::string ctx;
    if (quiver_touch_context_said(&ctx))
      want = has_word(ctx, "dialog") ||
             (g_dialog_box.load() && (has_word(ctx, "menu") || has_word(ctx, "confirm")));
  }
  if (g_dialog_force.load() >= 0) want = g_dialog_force.load() == 1;
  static bool last = false;
  static ULONGLONG since = 0;
  ULONGLONG now = GetTickCount64();
  if (want != last) {
    last = want;
    since = now;
  }
  if (want != g_dialog_box.load() && now - since >= (want ? kDialogIn : kDialogOut)) {
    g_dialog_box = want;
    g_dirty = true;
    ACO_LOG("display: dialogue in portrait %s", want ? "-> 16:9 across the width" : "over -> the phone's shape");
  }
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
           "\"held\":[%d,%d],\"dialog\":%d,\"cds\":%d,\"shown\":[%d,%d],\"viewport_aspect\":%.4f,\"rewrites\":%d,\"present_clears\":%d,\"screen\":[%d,%d],\"monitors\":[%s]}",
           wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top, cr.right, cr.bottom, m.left, m.top,
           m.right - m.left, m.bottom - m.top, g_bw.load(), g_bh.load(), g_tw.load(), g_th.load(), int(g_dialog_box.load()), g_cds.load(), g_fake_w.load(), g_fake_h.load(),
           g_view_aspect.load(), g_rewrites.load(), g_present_clears.load(), GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN),
           mons.c_str());
  return buf;
}
}  // namespace

void display_init() {
  g_eye_split = display_hint_sbs() && config().stereo_mode != "off";
  if (config().display_portrait == "full") install_display_hooks();
  if (g_eye_split.load()) {
    update_shown(false);  // the real display's rectangle
    const long dw = g_real_r.load() - g_real_l.load(), dh = g_real_b.load() - g_real_t.load();
    ACO_LOG("display: side-by-side stream: the game's window over the whole %ldx%ld display is %ldx%ld to the game "
            "(one eye); its display mode changes are answered without changing the mode",
            dw, dh, dw / 2, dh);
  }
  if (!iat_hook(GetModuleHandleW(L"user32.dll"), "win32u.dll", "NtUserChangeDisplaySettings",
                reinterpret_cast<void*>(hk_change_display), reinterpret_cast<void**>(&o_change_display)))
    ACO_LOG("display: user32 does not import win32u!NtUserChangeDisplaySettings");
  if (iat_hook(GetModuleHandleW(L"user32.dll"), "win32u.dll", "NtUserCallHwndParam",
               reinterpret_cast<void*>(hk_call_hwnd_param), reinterpret_cast<void**>(&o_call_hwnd_param))) {
    RECT r{};
    t_learn_arg = reinterpret_cast<ULONG_PTR>(&r);
    t_learn = 3;
    GetClientRect(GetDesktopWindow(), &r);
    t_learn = 4;
    GetWindowRect(GetDesktopWindow(), &r);
    t_learn = 0;
  }
  ACO_LOG("display: GetClientRect / GetWindowRect are NtUserCallHwndParam codes %d / %d%s", int(g_code_client.load()),
          int(g_code_window.load()),
          g_code_client.load() == ~0u || g_code_window.load() == ~0u ? " (not found: no virtual window size)" : "");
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
    else if (a.size() >= 3 && a[0] == "virt") {
      display_set_virtual_size(atoi(a[1].c_str()), atoi(a[2].c_str()));
    }
    else if (a.size() >= 2 && a[0] == "present") {
      g_present_keep = a[1] == "keep";
      if (!g_present_keep.load() && g_tw.load() > 0) {
        clear_present_rect(g_hwnd.load());
        SetWindowPos(g_hwnd.load(), nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_ASYNCWINDOWPOS);
      }
    }
    else if (a.size() >= 2 && a[0] == "dialog") {
      g_dialog_force = a[1] == "on" ? 1 : a[1] == "off" ? 0 : -1;
    }
    else if (a.size() >= 2 && (a[0] == "cds" || a[0] == "startup")) {
      int v = a[1] == "refuse" ? 0 : a[1] == "ok" ? 1 : a[1] == "pass" ? 2 : -1;
      if (v < 0) return lab_error(ok, "cds|startup refuse|ok|pass");
      (a[0] == "cds" ? g_cds : g_cds_startup) = v;
      return info();
    } else if (a.size() >= 1 && a[0] == "ini") {
      ini_check(true);
      std::lock_guard lock(g_ini_mu);
      char b[160];
      snprintf(b, sizeof(b), "{\"have\":%d,\"guard\":%d,\"WindowMode\":%d,\"LastUsedFullscreenMode\":%d}", g_ini_have,
               g_ini_guard, g_ini_saved.window_mode, g_ini_saved.last_fullscreen);
      return b;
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

void display_on_window(HWND hwnd) {
  if (!hwnd || g_hwnd.load() == hwnd) return;
  g_hwnd = hwnd;
  g_dirty = true;
  ini_take_back();
  if (!g_prev_proc) {
    g_prev_proc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(observe_proc)));
    ACO_LOG("display: window %p (%ux%u)", static_cast<void*>(hwnd), g_bw.load(), g_bh.load());
  }
}

void display_on_present(IDXGISwapChain* sc) {
  DXGI_SWAP_CHAIN_DESC d{};
  if (FAILED(sc->GetDesc(&d))) return;
  g_bw = d.BufferDesc.Width;
  g_bh = d.BufferDesc.Height;
  display_on_window(d.OutputWindow);
#ifdef AEGIS_ODYSSEY
  if (config().touch_walk_to) odyssey_key_queue::attach(d.OutputWindow);
#endif
  // A display resize from the host shows up as a new monitor size and a WM_SIZE.
  static int n = 0;
  ++n;
  update_dialog();
  if (g_dirty.exchange(false) || n % 10 == 0) apply();
  if (n % 15 == 0) ini_check(false);
}

bool display_real_client(int* w, int* h) {
  HWND hw = g_hwnd.load();
  if (!hw) return false;
  RealDisplay real;
  RECT c{};
  if (!GetClientRect(hw, &c) || c.right <= 0 || c.bottom <= 0) return false;
  *w = c.right;
  *h = c.bottom;
  return true;
}

void display_set_virtual_size(int w, int h) {
  if (g_virt_w.load() == w && g_virt_h.load() == h) return;
  g_virt_w = w;
  g_virt_h = h;
  g_client_fakes = 0;
  // The game resizes its swapchain at a WM_SIZE (its lParam is rewritten while a size is set).
  if (HWND hw = g_hwnd.load()) {
    RECT c{};
    RealDisplay real;
    GetClientRect(hw, &c);
    PostMessageW(hw, WM_SIZE, SIZE_RESTORED, MAKELPARAM(c.right, c.bottom));
  }
}

void display_shutdown() { ini_check(true, true); }
}  // namespace aco

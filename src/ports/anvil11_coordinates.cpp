#include "ports/anvil11_coordinates.h"

#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>

#include "core/hyprland.h"
#include "core/iat.h"
#include "core/log.h"
#include "ports/anvil11_hdr_runtime.h"
#include "ports/anvil11_profile.h"
#include "ports/anvil11_sr.h"

namespace anvil11::coordinates {
namespace {

using CallHwndParam = ULONG_PTR(WINAPI*)(HWND, DWORD_PTR, DWORD);
CallHwndParam original = nullptr;
std::atomic<HWND> game_window{};
std::atomic<bool> game_windowed{true};
constexpr wchar_t kPlannedClient[] = L"anvil11.monitor-client";
std::atomic<int> logs{0};
enum class Call { client_rect, window_rect, screen_to_client, client_to_screen, map_points, none };
thread_local Call learning = Call::none;
thread_local const void* witness = nullptr;
DWORD codes[]{~0u, ~0u, ~0u, ~0u, ~0u};
std::atomic<bool> installed{false};

// Wine 11's MapWindowPoints wrapper passes this Win32u structure. Learn its call code using
// an actual wrapper invocation, just as we do for the point and rectangle wrappers.
struct MapPoints {
  HWND to;
  POINT* points;
  UINT count, dpi;
};

struct Extent {
  LONG width, height;
  bool operator==(const Extent&) const = default;
};
struct Mapping {
  Extent physical{}, logical{};
  LONG second_eye = 0;
  explicit operator bool() const { return physical != logical; }
};
Extent size(const RECT& rect) { return {rect.right - rect.left, rect.bottom - rect.top}; }

bool active() { return sr::installed() && !sr::t_internal; }

bool display_extent(HWND window, Extent extent) {
  UINT dw = 0, dh = 0;
  sr::display_size(&dw, &dh);
  if (extent == Extent{LONG(dw), LONG(dh)}) return true;
  sr::InternalScope internal;
  MONITORINFO monitor{};
  monitor.cbSize = sizeof(monitor);
  return GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY), &monitor) &&
         extent == size(monitor.rcMonitor);
}

Mapping mapping(HWND window, Extent physical) {
  if (physical.width <= 0 || physical.height <= 0) return {};
  if (!game_window) {
    UINT w = UINT(physical.width), h = UINT(physical.height);
    if (planned_client_size(window, &w, &h)) return {physical, {LONG(w), LONG(h)}};
  }
  if (!sr::installed()) return {};
  UINT layout_w = UINT(physical.width), layout_h = UINT(physical.height);
  if (hdr::layout_client(window, &layout_w, &layout_h))
    return {physical, {LONG(layout_w), LONG(layout_h)}};
  if (profile().desktop_mode_scaled) {
    if (!display_extent(window, physical)) return {};
  } else {
    if (window != game_window.load()) return {};
    if (!aco::display_hint_sbs()) {
      RECT client{};
      if (!game_windowed || !borderless_client(window, &client) || size(client) != physical) return {};
    }
  }
  UINT w = 0, h = 0;
  sr::client_size(UINT(physical.width), UINT(physical.height), &w, &h);
  const LONG second_eye = sr::packed_stream_client(UINT(physical.width), UINT(physical.height)) ? physical.width / 2 : 0;
  return {physical, {LONG(w), LONG(h)}, second_eye};
}

Mapping pointer_mapping(HWND window) {
  if (!window || window != game_window.load()) return {};
  RECT r{};
  {
    sr::InternalScope internal;
    if (!GetClientRect(window, &r)) return {};
  }
  return mapping(window, size(r));
}

LONG scale(LONG point, LONG from, LONG to, bool inverse) {
  const auto numerator = int64_t(point) * to;
  const auto integral = numerator / from;
  const auto fraction = numerator % from;
  // Pixel intervals map down by floor. The inverse finds the first physical pixel in that interval.
  const auto pixel = inverse ? integral + (fraction > 0) : integral - (fraction < 0);
  return LONG(std::clamp<int64_t>(pixel, std::numeric_limits<LONG>::min(), std::numeric_limits<LONG>::max()));
}

POINT remap(POINT point, const Mapping& client, bool inverse = false) {
  // The client sends absolute positions into the left half of a packed stream. A host input can
  // also land over the right eye. Both visible copies of a control use the same game position.
  // When a game point becomes a host position, choose the left eye as the client does.
  const Extent eye{client.physical.width - client.second_eye, client.physical.height};
  if (!inverse && client.second_eye && point.x >= client.second_eye) point.x -= client.second_eye;
  const auto from = inverse ? client.logical : eye;
  const auto to = inverse ? eye : client.logical;
  return {scale(point.x, from.width, to.width, inverse), scale(point.y, from.height, to.height, inverse)};
}

bool in_module(uintptr_t address, HMODULE module) {
  if (!module) return false;
  const auto base = reinterpret_cast<uintptr_t>(module);
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
  return address >= base && address < base + nt->OptionalHeader.SizeOfImage;
}

void learn(DWORD_PTR param, DWORD code) {
  if (!param || learning == Call::none) return;
  const auto* argument = reinterpret_cast<const void*>(param);
  if (learning == Call::client_rect || learning == Call::window_rect)
    argument = *reinterpret_cast<void* const*>(param);
  if (learning == Call::map_points) {
    const auto* args = reinterpret_cast<const MapPoints*>(param);
    if (args->to || args->count != 1) return;
    argument = args->points;
  }
  if (argument != witness) return;
  codes[unsigned(learning)] = code;
  learning = Call::none;
}

ULONG_PTR map_points(HWND from, DWORD_PTR param, DWORD code) {
  auto args = *reinterpret_cast<const MapPoints*>(param);
  if (from == args.to || !args.points || !args.count) return original(from, param, code);
  const auto source = pointer_mapping(from), target = pointer_mapping(args.to);
  if (!source && !target) return original(from, param, code);

  auto* output = args.points;
  POINT small[2];
  std::unique_ptr<POINT[]> large;
  if (source) {
    if (args.count > 2) {
      large.reset(new (std::nothrow) POINT[args.count]);
      if (!large) return original(from, param, code);
    }
    args.points = large ? large.get() : small;
    for (UINT i = 0; i < args.count; ++i) args.points[i] = remap(output[i], source, true);
  }

  // A valid mapping can have zero displacement, including screen/fullscreen conversions.
  const DWORD previous_error = GetLastError();
  SetLastError(ERROR_SUCCESS);
  const auto result = original(from, reinterpret_cast<DWORD_PTR>(&args), code);
  if (result || GetLastError() == ERROR_SUCCESS) {
    for (UINT i = 0; i < args.count; ++i) output[i] = target ? remap(args.points[i], target) : args.points[i];
    if (GetLastError() == ERROR_SUCCESS) SetLastError(previous_error);
  }
  return result;
}

ULONG_PTR WINAPI hook(HWND window, DWORD_PTR param, DWORD code) {
  learn(param, code);
  if (!installed || !param || sr::t_internal) return original(window, param, code);
  if (!sr::installed() && code != codes[0] && code != codes[1]) return original(window, param, code);
  const auto found = std::ranges::find(codes, code);
  if (found == std::end(codes) || !from_game()) return original(window, param, code);
  switch (Call(found - codes)) {
    case Call::client_rect:
    case Call::window_rect: {
      const auto result = original(window, param, code);
      auto* rect = *reinterpret_cast<RECT**>(param);
      if (result && rect) {
        const auto client = mapping(window, size(*rect));
        if (client) {
          if (logs.fetch_add(1, std::memory_order_relaxed) < 24)
            ACO_LOG("desktop: game %s %ldx%ld -> %ldx%ld", code == codes[0] ? "GetClientRect" : "GetWindowRect",
                    client.physical.width, client.physical.height, client.logical.width, client.logical.height);
          rect->right = rect->left + client.logical.width;
          rect->bottom = rect->top + client.logical.height;
        }
      }
      return result;
    }
    case Call::screen_to_client: {
      const auto result = original(window, param, code);
      if (result) {
        if (const auto client = pointer_mapping(window)) {
          auto* point = reinterpret_cast<POINT*>(param);
          *point = remap(*point, client);
        }
      }
      return result;
    }
    case Call::client_to_screen:
      if (const auto client = pointer_mapping(window)) {
        auto* point = reinterpret_cast<POINT*>(param);
        POINT physical = remap(*point, client, true);
        const auto result = original(window, reinterpret_cast<DWORD_PTR>(&physical), code);
        if (result) *point = physical;
        return result;
      }
      return original(window, param, code);
    case Call::map_points:
      return map_points(window, param, code);
    default:
      return original(window, param, code);
  }
}

}  // namespace

// Only callers from the executable see the game's logical window. DXVK, Win32 and the mod
// continue to work in the physical client. Used by Unity's other Win32 screen-size hooks too.
bool from_game() {
  static const HMODULE exe = GetModuleHandleW(nullptr);
  static const HMODULE self = [] {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&from_game), &module);
    return module;
  }();
  static const HMODULE user32 = GetModuleHandleW(L"user32.dll");
  static const HMODULE gdi32 = GetModuleHandleW(L"gdi32.dll");
  void* frames[8];
  const USHORT count = RtlCaptureStackBackTrace(0, 8, frames, nullptr);
  for (USHORT i = 0; i < count; ++i) {
    const auto address = reinterpret_cast<uintptr_t>(frames[i]);
    if (in_module(address, self) || in_module(address, user32) || in_module(address, gdi32)) continue;
    return in_module(address, exe);
  }
  return false;
}

void install() {
  if (installed) return;
  if (!aco::iat_hook(GetModuleHandleW(L"user32.dll"), "win32u.dll", "NtUserCallHwndParam", reinterpret_cast<void*>(hook),
                     reinterpret_cast<void**>(&original))) return;
  const HWND desktop = GetDesktopWindow();
  RECT r{};
  witness = &r;
  learning = Call::client_rect;
  GetClientRect(desktop, &r);
  learning = Call::window_rect;
  GetWindowRect(desktop, &r);
  POINT p{};
  witness = &p;
  learning = Call::screen_to_client;
  ScreenToClient(desktop, &p);
  learning = Call::client_to_screen;
  ClientToScreen(desktop, &p);
  learning = Call::map_points;
  MapWindowPoints(desktop, nullptr, &p, 1);
  learning = Call::none;
  witness = nullptr;
  installed = std::ranges::all_of(codes, [](DWORD code) { return code != ~0u && std::ranges::count(codes, code) == 1; });
  ACO_LOG("desktop: coordinate hooks active=%d client=%d window=%d screen->client=%d client->screen=%d map=%d",
          int(installed.load()), int(codes[0]), int(codes[1]), int(codes[2]), int(codes[3]), int(codes[4]));
}

void watch(HWND window) {
  if (window) RemovePropW(window, kPlannedClient);
  game_window.store(window);
}

bool set_windowed(bool windowed) { return game_windowed.exchange(windowed); }

bool monitor_filling_client(HWND window, RECT* client) {
  if (!installed || !window || GetAncestor(window, GA_ROOT) != window || GetWindow(window, GW_OWNER))
    return false;
  sr::InternalScope internal;
  WINDOWINFO info{sizeof(info)};
  if (!GetWindowInfo(window, &info) || !(info.dwStyle & WS_POPUP) ||
      (info.dwStyle & (WS_CHILD | WS_CAPTION | WS_THICKFRAME)))
    return false;
  MONITORINFO monitor{sizeof(monitor)};
  if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONULL), &monitor) ||
      !EqualRect(&info.rcClient, &monitor.rcMonitor))
    return false;
  *client = info.rcClient;
  return true;
}

bool borderless_client(HWND window, RECT* client) {
  return window == game_window.load() && monitor_filling_client(window, client);
}

void plan_monitor_client(HWND window, UINT width, UINT height) {
  if (!width || !height) {
    RemovePropW(window, kPlannedClient);
    return;
  }
  RECT client{};
  if (aco::display_hint_sbs() || width > MAXWORD || height > MAXWORD ||
      !monitor_filling_client(window, &client) || size(client) != Extent{LONG(width), LONG(height)})
    return;
  // Store only dimensions on the HWND. No renderer or subclass is attached by observing a chain.
  const auto packed = static_cast<ULONG_PTR>(MAKELPARAM(width, height));
  SetPropW(window, kPlannedClient, reinterpret_cast<HANDLE>(packed));
}

bool planned_client_size(HWND window, UINT* width, UINT* height) {
  const HWND owner = game_window.load();
  if (!window || (owner && owner != window)) return false;
  const auto packed = reinterpret_cast<ULONG_PTR>(GetPropW(window, kPlannedClient));
  RECT client{};
  if (!packed || LOWORD(packed) != *width || HIWORD(packed) != *height || !IsWindowVisible(window) ||
      !monitor_filling_client(window, &client) || size(client) != Extent{LONG(*width), LONG(*height)})
    return false;
  sr::client_size(*width, *height, width, height);
  return true;
}

void window_message(HWND window, UINT message, LPARAM* param) {
  if (!installed || !active() || window != game_window.load()) return;
  if (message == WM_SIZE) {
    if (const auto client = mapping(window, {LOWORD(*param), HIWORD(*param)})) {
      if (logs.fetch_add(1, std::memory_order_relaxed) < 24)
        ACO_LOG("desktop: WM_SIZE %ldx%ld told as %ldx%ld", client.physical.width, client.physical.height,
                client.logical.width, client.logical.height);
      *param = MAKELPARAM(client.logical.width, client.logical.height);
    }
    return;
  }
  // Wheel and non-client messages use screen coordinates. Raw input retains physical deltas.
  if ((message < WM_MOUSEFIRST || message > WM_XBUTTONDBLCLK || message == WM_MOUSEWHEEL) && message != WM_MOUSEHOVER)
    return;
  if (const auto client = pointer_mapping(window)) {
    const POINT point = remap({GET_X_LPARAM(*param), GET_Y_LPARAM(*param)}, client);
    *param = MAKELPARAM(point.x, point.y);
  }
}

}  // namespace anvil11::coordinates

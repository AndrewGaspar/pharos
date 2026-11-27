#include "world/station.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#include "core/config.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/quiver.h"
#include "core/screen.h"
#include "core/d3d11_title.h"

namespace aco {
namespace {

// ACOdyssey.exe 1.5.6 (static; docs/TOUCH.md, "World stations: the station view").
// DiscoveryModeManager (TypeInfo 0x5333a48, size 0x490, vtable 0x431fd78), its instance at 0x5afd758.
// +0x239 is set by the world-station begin handler (0x25dfae0, a delegate at +0x260: `station +0x77`
// marks a world station; it also clears +0x23e) and cleared by the end handler (0x25dff10, at +0x280,
// which sets +0x23e and +0x23a). DiscoveryModeIsWorldStationPlayingCondition's test (0x26004a0)
// reads it the same way.
constexpr uintptr_t kManager = 0x5afd758, kManagerVt = 0x431fd78;
constexpr size_t kViewFlag = 0x239;
const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));

bool readable(uintptr_t p, size_t n) {
  MEMORY_BASIC_INFORMATION m{};
  if (!p || !VirtualQuery(reinterpret_cast<void*>(p), &m, sizeof(m)) || m.State != MEM_COMMIT ||
      (m.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
    return false;
  return n <= m.RegionSize - (p - reinterpret_cast<uintptr_t>(m.BaseAddress));
}

bool valid_code() {
  struct Signature {
    uintptr_t rva;
    const char* bytes;
    size_t count;
  };
  const Signature signatures[] = {
      // The condition: mov rax, [rip -> 0x5afd758]; cmp byte [rax+0x239], 0.
      {0x26004ad, "\x48\x8b\x05\xa4\xd2\x4f\x03\x80\xb8\x39\x02\x00\x00\x00", 14},
      // Begin: mov byte [rbx+0x23e], 0; mov byte [rbx+0x239], 1.
      {0x25dfb3a, "\xc6\x83\x3e\x02\x00\x00\x00\xc6\x83\x39\x02\x00\x00\x01", 14},
      // End: cmp byte [rcx+0x77], 0; je; mov byte [rbx+0x239], 0.
      {0x25dff2e, "\x80\x79\x77\x00\x74\x09\xc6\x83\x39\x02\x00\x00\x00", 13},
  };
  for (const auto& s : signatures)
    if (!readable(base + s.rva, s.count) || memcmp(reinterpret_cast<const void*>(base + s.rva), s.bytes, s.count)) {
      ACO_LOG("station: off, signature mismatch at +%llx", static_cast<unsigned long long>(s.rva));
      return false;
    }
  return true;
}

int g_code = -1;  // -1 unchecked, 0 mismatch, 1 checked
std::atomic<bool> g_view{false};
std::atomic<int> g_force{-1};  // lab: -1 normal, 0 off (no context word, no closes)
std::atomic<uint64_t> g_flags{0};  // manager bytes +0x238..+0x23f (lab)
std::atomic<ULONGLONG> g_close_at{0};
std::atomic<unsigned> g_closes{0};
std::string g_before;  // this Present's context before the filter (present thread)
std::atomic<bool> g_explore{false};
ULONGLONG g_keys_since = 0;
ULONGLONG g_view_since = 0;

bool movement_keys() {
  const int keys[] = {'W', 'A', 'S', 'D', VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT};
  for (int k : keys)
    if (GetAsyncKeyState(k) & 0x8000) return true;
  return false;
}

// A phone is streaming (its viewport), or the lab: the escapes are for the phone, a desk player
// presses Q.
bool phone_or_lab() {
  if (lab_active()) return true;
  TouchView v;
  return quiver_touch_view(&v) && !v.orientation.empty();
}

std::string context_filter(const std::string& d) {
  g_before = d;
  g_explore.store(d.rfind("explore", 0) == 0);
  if (g_force.load() == 0 || !g_view.load() || d.rfind("explore", 0) != 0) return d;
  return d + ",station";
}

std::string status_json() {
  char b[256];
  const uint64_t f = g_flags.load();
  snprintf(b, sizeof(b),
           "{\"code\":%d,\"view\":%s,\"forced\":\"%s\",\"flags_238\":\"%016llx\",\"closes\":%u,\"context\":%s}", g_code,
           g_view.load() ? "true" : "false", g_force.load() == 0 ? "off" : "auto", static_cast<unsigned long long>(f),
           g_closes.load(), json_str(g_before).c_str());
  return b;
}

}  // namespace

bool station_view() { return g_view.load(); }

bool station_close(const char* why) {
  if (g_code != 1 || g_force.load() == 0 || !g_view.load() || !g_explore.load()) return false;
  const ULONGLONG now = GetTickCount64();
  const ULONGLONG last = g_close_at.load();
  if (last && now - last < 1500) return false;
  g_close_at.store(now);
  g_closes.fetch_add(1);
  ACO_LOG("station: closing the station view (Q) for %s", why);
  // As the Learn More reader's Close: the game samples keys once a frame, so hold Q 90 ms.
  std::thread([] {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = 'Q';
    in.ki.wScan = WORD(MapVirtualKeyW('Q', MAPVK_VK_TO_VSC));
    in.ki.dwFlags = KEYEVENTF_SCANCODE;
    SendInput(1, &in, sizeof(INPUT));
    Sleep(90);
    in.ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP;
    SendInput(1, &in, sizeof(INPUT));
  }).detach();
  return true;
}

void station_init() {
  if (title::origins) return;
  screen_set_context_filter(context_filter);
  if (!lab_active()) return;
  // station: the view flag and the manager's bytes +0x238..+0x23f; station off|auto: the context
  // word and the closes off (A/B); station close: press Q for the view as the phone's tap would.
  lab_verb("station", [](const std::vector<std::string>& a, bool& ok) -> std::string {
    if (!a.empty()) {
      if (a[0] == "off") g_force.store(0);
      else if (a[0] == "auto") g_force.store(-1);
      else if (a[0] == "close") {
        if (!station_close("the lab")) return lab_error(ok, "no station view to close (or a close < 1.5 s ago)");
      } else
        return lab_error(ok, "station [off|auto|close]");
      wait_presents(2, 2000);
    }
    return status_json();
  });
}

void station_on_present() {
  if (title::origins) return;
  if (g_code < 0) g_code = valid_code() ? 1 : 0;
  bool view = false;
  if (g_code == 1) {
    const uintptr_t pp = base + kManager;
    const uintptr_t m = readable(pp, 8) ? *reinterpret_cast<const uintptr_t*>(pp) : 0;
    if (m && readable(m, kViewFlag + 8) && *reinterpret_cast<const uintptr_t*>(m) == base + kManagerVt) {
      g_flags.store(*reinterpret_cast<const uint64_t*>(m + 0x238));
      view = *reinterpret_cast<const uint8_t*>(m + kViewFlag) != 0;
    }
  }
  const ULONGLONG now = GetTickCount64();
  if (view != g_view.load()) {
    g_view.store(view);
    if (view) g_view_since = now;
    ACO_LOG("station: %s", view ? "a world station's view (the game holds the camera and the player until Q)"
                                : "the station view ended");
    if (!view) g_close_at.store(0);
  }
  // The phone's move stick sends W/A/S/D, which the view ignores: held for 0.25 s, it closes the
  // view as Q would (a desk player presses Q; this is for the phone).
  if (view && g_explore.load() && config().touch_walk_to && movement_keys() && phone_or_lab()) {
    if (!g_keys_since) g_keys_since = now;
    else if (now - g_keys_since >= 250 && now - g_view_since >= 500) station_close("the move stick (W/A/S/D)");
  } else {
    g_keys_since = 0;
  }
}

}  // namespace aco

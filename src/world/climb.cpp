#include "world/climb.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

#include "core/d3d11_title.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/screen.h"

namespace aco {
namespace {

// ACOdyssey.exe 1.5.6 (docs/TOUCH.md, "Climbing").
// The player Entity: [[base + 0x59ea880] + 0x8], vtable 0x417ab98 (world/walk_to.cpp). Its components
// are an array at +0x98; the byte at +0x1d2 indexes BhvAssassin (vtable 0x426b5c8; docs/PORTS.md, r47).
// BhvAssassin +0x30 is the player's Human (TypeInfo size 0x6f0, vtable 0x4260010), whose +0x8 and +0x2b0
// hold the Entity. Human's slot 15 (0x209f7a0) calls 0x209f860, which copies +0x8 into +0x2b0 and clears
// the mode at +0x2b8; 0x20a1420 clears it again on release (static). The mode's values are live (r54).
constexpr uintptr_t kPlayerRoot = 0x59ea880, kEntityVt = 0x417ab98;
constexpr uintptr_t kBhvVt = 0x426b5c8, kHumanVt = 0x4260010, kHumanSlot15 = 0x209f7a0;
constexpr size_t kComponents = 0x98, kBhvIndex = 0x1d2, kBhvHuman = 0x30;
constexpr size_t kHumanEntity = 0x8, kHumanEntity2 = 0x2b0, kMode = 0x2b8;
constexpr int kOnGround = 1, kOnWall = 2;
// Off the wall but not on the ground the mode reads 0: a leap or a corner between two holds (0.3-0.5 s),
// a perch on a pole or a beam (as long as she stays; C there hangs her from it, back to 2), a drop until
// she lands (1). So once on a wall `climb` stays through 0 until she is on the ground, or until 0 has
// lasted this long (0 is also a seated idle on the ground, where the climbing keys mean nothing).
constexpr ULONGLONG kLeaveMs = 15000;
const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));

bool readable(uintptr_t p, size_t n) {
  MEMORY_BASIC_INFORMATION m{};
  if (!p || !VirtualQuery(reinterpret_cast<void*>(p), &m, sizeof(m)) || m.State != MEM_COMMIT ||
      (m.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
    return false;
  return n <= m.RegionSize - (p - reinterpret_cast<uintptr_t>(m.BaseAddress));
}
uintptr_t pointer(uintptr_t p) { return readable(p, 8) ? *reinterpret_cast<const uintptr_t*>(p) : 0; }

bool valid_code() {
  struct Signature {
    uintptr_t rva;
    const char* bytes;
    size_t count;
  };
  const Signature signatures[] = {
      // 0x209f860: mov rcx, [rbx+8]; lea rax, [rip -> 0x20a1ab0]; xor edx, edx; mov [rbx+0x2b0], rcx
      {0x209f87d, "\x48\x8b\x4b\x08\x48\x8d\x05\x28\x22\x00\x00\x33\xd2\x48\x89\x8b\xb0\x02\x00\x00", 20},
      // ... mov [rbx+0x2b8], edx (the mode, cleared)
      {0x209f8e2, "\x89\x93\xb8\x02\x00\x00", 6},
  };
  for (const auto& s : signatures)
    if (!readable(base + s.rva, s.count) || memcmp(reinterpret_cast<const void*>(base + s.rva), s.bytes, s.count)) {
      ACO_LOG("climb: off, signature mismatch at +%llx", static_cast<unsigned long long>(s.rva));
      return false;
    }
  // Human's vtable slot 15 is the function above's caller.
  if (pointer(base + kHumanVt + 15 * 8) != base + kHumanSlot15) {
    ACO_LOG("climb: off, Human's vtable doesn't match");
    return false;
  }
  return true;
}

// The player's mode, or -1 when any link of the chain doesn't check out (no player, a menu, a load).
int read_mode(uintptr_t* human_out) {
  const uintptr_t e = pointer(pointer(base + kPlayerRoot) + 8);
  if (!e || pointer(e) != base + kEntityVt || !readable(e + kBhvIndex, 1)) return -1;
  const unsigned i = *reinterpret_cast<const uint8_t*>(e + kBhvIndex);
  const uintptr_t arr = pointer(e + kComponents);
  if (i >= 0x80 || !arr) return -1;
  const uintptr_t bhv = pointer(arr + 8 * i);
  if (!bhv || pointer(bhv) != base + kBhvVt) return -1;
  const uintptr_t h = pointer(bhv + kBhvHuman);
  if (!h || pointer(h) != base + kHumanVt || !readable(h, kMode + 4) || pointer(h + kHumanEntity) != e ||
      pointer(h + kHumanEntity2) != e)
    return -1;
  *human_out = h;
  return *reinterpret_cast<const int32_t*>(h + kMode);
}

int g_code = -1;  // -1 unchecked, 0 mismatch, 1 checked
std::atomic<bool> g_climb{false};
std::atomic<int> g_force{-1};  // lab: -1 auto, 0 off (no word), 1 on (as if on a wall)
std::atomic<int> g_mode{-1};
std::atomic<uintptr_t> g_human{0};
std::atomic<unsigned> g_climbs{0};
ULONGLONG g_wall_at = 0;  // the last Present that read kOnWall

std::string context_filter(const std::string& d) {
  const int f = g_force.load();
  const bool on = f == 1 || (f != 0 && g_climb.load());
  if (!on || d.rfind("explore", 0) != 0) return d;
  return d + ",climb";
}

std::string status_json() {
  char b[320];
  const int f = g_force.load();
  snprintf(b, sizeof(b), "{\"code\":%d,\"mode\":%d,\"climbing\":%s,\"forced\":\"%s\",\"human\":\"%llx\",\"climbs\":%u}",
           g_code, g_mode.load(), g_climb.load() ? "true" : "false", f == 1 ? "on" : f == 0 ? "off" : "auto",
           static_cast<unsigned long long>(g_human.load()), g_climbs.load());
  return b;
}

}  // namespace

bool climbing() { return g_climb.load(); }
int climb_mode() { return g_mode.load(); }  // stays -1 unless the code checked out

void climb_init() {
  if (title::origins) return;
  screen_set_context_filter(context_filter);
  if (!lab_active()) return;
  // climb: the mode and the reading; climb on|off|auto: the context word forced on (as if on a wall),
  // off, or from the game.
  lab_verb("climb", [](const std::vector<std::string>& a, bool& ok) -> std::string {
    if (!a.empty()) {
      if (a[0] == "on" || a[0] == "off" || a[0] == "auto") g_force.store(a[0] == "on" ? 1 : a[0] == "off" ? 0 : -1);
      else return lab_error(ok, "climb [on|off|auto]");
      wait_presents(3, 3000);
    }
    return status_json();
  });
}

void climb_on_present() {
  if (title::origins) return;
  if (g_code < 0) g_code = valid_code() ? 1 : 0;
  if (g_code != 1) return;
  uintptr_t h = 0;
  const int mode = read_mode(&h);
  g_mode.store(mode);
  g_human.store(h);
  const ULONGLONG now = GetTickCount64();
  bool on = g_climb.load();
  if (mode == kOnWall) g_wall_at = now, on = true;
  else if (mode != 0) on = false;  // the ground (1), anything else, or no player (-1)
  else if (on && now - g_wall_at > kLeaveMs) on = false;
  if (on != g_climb.load()) {
    g_climb.store(on);
    if (on) g_climbs.fetch_add(1);
    ACO_LOG("climb: %s (mode %d)", on ? "on a wall" : "off the wall", mode);
  }
}

}  // namespace aco

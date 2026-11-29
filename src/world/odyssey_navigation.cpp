#include "world/odyssey_navigation.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>

#include "core/lab.h"
#include "core/log.h"
#include "world/climb.h"
#include "world/odyssey_path.h"
#include "world/odyssey_key_queue.h"
#include "world/walk_to.h"

namespace aco::odyssey_navigation {
namespace {

// Odyssey 1.5.6. The on-foot checks come from ScriptedNavigationOperator
// at 0x2165bab and 0x218386c. The game thread plans and advances the route.
constexpr uintptr_t kManager = 0x5afd758, kManagerVt = 0x431fd78, kUpdate = 0x2631d70;
constexpr uintptr_t kPlayerRoot = 0x59ea880, kEntityVt = 0x417ab98;
constexpr uintptr_t kActorExcluded = 0x2844a50, kRideable = 0x2846410, kMount = 0x28353b0;
const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));

template <class F> F function(uintptr_t rva) { return reinterpret_cast<F>(base + rva); }

bool readable(uintptr_t p, size_t n) {
  MEMORY_BASIC_INFORMATION m{};
  if (!p || !VirtualQuery(reinterpret_cast<void*>(p), &m, sizeof(m)) || m.State != MEM_COMMIT ||
      (m.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
  return n <= m.RegionSize - (p - reinterpret_cast<uintptr_t>(m.BaseAddress));
}
uintptr_t pointer(uintptr_t p) {
  return readable(p, sizeof(uintptr_t)) ? *reinterpret_cast<const uintptr_t*>(p) : 0;
}

bool valid_code() {
  struct Signature { uintptr_t rva; const char* bytes; size_t count; };
  const Signature signatures[] = {
      {kUpdate, "\x40\x53\x48\x83\xec\x20\x48\x8b\xd9\xe8\x12\x5e\xfd\xff", 14},
      {kActorExcluded, "\x40\x53\x48\x83\xec\x20\x48\x8b\x01\x4c", 10},
      {kRideable, "\xe9\x1b\x35\xfa\xff", 5},
      {kMount, "\x40\x53\x48\x83\xec\x20\x0f\xb6\xda\xe8", 10},
  };
  for (const auto& s : signatures) {
    if (!readable(base + s.rva, s.count) ||
        memcmp(reinterpret_cast<const void*>(base + s.rva), s.bytes, s.count)) {
      ACO_LOG("walk: native navigation disabled, signature mismatch at +%llx", (unsigned long long)s.rva);
      return false;
    }
  }
  return true;
}

struct Request {
  unsigned seq = 0;
  uintptr_t player = 0;
  odyssey_path::Point target{};
  DWORD posted = 0;
  bool parkour = false;
};
std::mutex mailbox;
Request request;
State response = State::cancelled;
std::atomic<bool> active{false}, world_visible{false};
std::atomic<float> yaw{0};
std::atomic<DWORD> view_at{0};

struct PathProbe {
  odyssey_path::Point target;
  std::promise<std::string> result;
};
std::atomic<std::shared_ptr<PathProbe>> path_probe;

// Only the simulation thread uses the copied corners and actor generation.
std::vector<odyssey_path::Point> corners;
size_t corner = 0;
uint32_t generation = 0;
// Parkour links: where the route began (the first corner's predecessor), and progress on a
// climb, checked each second (a second without 0.25 m of it is logged in the lab).
odyssey_path::Point origin{};
size_t link_corner = SIZE_MAX;
DWORD link_window = 0;
float link_best = 0;

uintptr_t player_handle(uintptr_t p) {
  if (!p || pointer(pointer(base + kPlayerRoot) + 8) != p || !readable(p, 0x1b0) ||
      pointer(p) != base + kEntityVt || !pointer(p + 0x18) ||
      (*reinterpret_cast<const uint8_t*>(p + 0xd8) & 7) != 1) return 0;
  const uintptr_t h = pointer(p + 0x1a0);
  if (!readable(h, 24) || pointer(h) != p || (*reinterpret_cast<const int32_t*>(h + 8) >= 0)) return 0;
  return p + 0x1a0;
}

bool on_foot(uintptr_t player) {
  const uintptr_t h = player_handle(player);
  if (!h || function<bool (*)(uintptr_t)>(kActorExcluded)(h) || function<bool (*)(uintptr_t)>(kRideable)(h))
    return false;
  const uintptr_t mount = pointer(function<uintptr_t (*)(uintptr_t, bool)>(kMount)(h, true));
  return readable(mount, 16) && (*reinterpret_cast<const int32_t*>(mount + 8) >= 0 || !pointer(mount));
}

// Called with the mailbox held. stop() clears our requested keys immediately
// and posts their releases on the game's window thread, even in a paused menu.
void finish(State s) {
  odyssey_key_queue::stop();
  response = s;
  active.store(false);
}

bool interrupted() {
  return !world_visible.load() || GetTickCount() - view_at.load() > 350 ||
         odyssey_key_queue::interrupted() || walk_input_interrupts_navigation();
}

odyssey_path::Point position(uintptr_t player) {
  odyssey_path::Point p;
  memcpy(&p, reinterpret_cast<const void*>(player + 0x50), sizeof(p));
  return p;
}

bool near_corner(odyssey_path::Point a, odyssey_path::Point b) {
  return std::hypot(a.x - b.x, a.y - b.y) < 0.65f && std::abs(a.z - b.z) < 0.55f;
}

void tick() {
  Request req;
  bool need_plan;
  {
    std::lock_guard lock(mailbox);
    if (!active.load()) return;
    if (interrupted()) return finish(State::cancelled);
    req = request;
    need_plan = response == State::pending;
  }

  // Planning may span a Present. Release the mutex so input or a newer tap
  // can revoke this sequence, and validate ownership again before any movement.
  const bool valid_player = player_handle(req.player) != 0;
  bool available = valid_player;
  if (need_plan) {
    const char* why = valid_player ? nullptr : "no player handle";
    if (available) {
      available = on_foot(req.player);
      if (!available) why = "not on foot";
    }
    if (available) {
      generation = *reinterpret_cast<const uint32_t*>(req.player + 0x1a8);
      corner = 0;
      origin = position(req.player);
      link_corner = SIZE_MAX;
      const auto status = odyssey_path::plan(origin, req.target, corners, nullptr, req.parkour);
      available = status == odyssey_path::Status::ready && !corners.empty();
      if (!available)
        why = status == odyssey_path::Status::no_route ? "no route"
              : status == odyssey_path::Status::ready  ? "no corners"
                                                       : "navmesh query unavailable";
    }
    // Which check refused it (the person's log, 2026-11-26, had only "engine unavailable").
    if (!available) ACO_LOG("walk: native #%u unavailable: %s", req.seq, why);
  } else if (available) {
    available = *reinterpret_cast<const uint32_t*>(req.player + 0x1a8) == generation;
  }

  std::lock_guard lock(mailbox);
  if (!active.load() || request.seq != req.seq) return;
  if (interrupted()) return finish(State::cancelled);
  if (!available) return finish(need_plan ? State::unavailable : State::cancelled);
  const auto here = position(req.player);
  const auto previous = corner;
  while (corner + 1 < corners.size() && near_corner(here, corners[corner])) ++corner;
  const auto p = corners[corner];
  const bool final_leg = corner + 1 == corners.size();
  if (final_leg && near_corner(here, p)) return finish(State::finished);

  const float distance = std::hypot(p.x - here.x, p.y - here.y);
  // Parkour: a corner above her and almost straight up (the top of a parapet she stands against)
  // gives no direction to push in, and she stood still against the parapet's side (live r62). Steer
  // at the first corner at least 1.5 m away along the route instead: across the obstacle.
  auto aim = p;
  if (req.parkour && p.z > here.z + 0.5f && distance < 1.5f)
    for (size_t i = corner; i < corners.size(); ++i)
      if (aim = corners[i]; std::hypot(aim.x - here.x, aim.y - here.y) >= 1.5f) break;
  const float dx = aim.x - here.x, dy = aim.y - here.y;
  const float heading = yaw.load() * (3.14159265f / 180.f);
  const float fx = std::cos(heading), fy = std::sin(heading);
  const float aimed = std::hypot(dx, dy);
  const float scale = aimed > 0.01f ? 1.f / aimed : 0.f;
  // Parkour: hold the climb key (Left Shift) toward the top of a steep rise.
  // A drop is walked off (Odyssey drops from a ledge by itself).
  unsigned modifiers = 0;
  // Also while she is still well below the corner she heads for: the route's corners can pass a
  // link's top while she is at its foot (live r62: corners 3-6 passed in 0.8 s at the parapet).
  if (req.parkour &&
      (odyssey_path::link(corner ? corners[corner - 1] : origin, p) == odyssey_path::Link::up ||
       p.z > here.z + 0.5f)) {
    modifiers = odyssey_key_queue::kParkourUp;
    const DWORD now = GetTickCount();
    const float left = std::hypot(distance, p.z - here.z);
    if (link_corner != corner) {
      link_corner = corner, link_window = now, link_best = left;
      if (lab_active())
        ACO_LOG("walk: native #%u climbing to corner %zu (%.2f m up)", req.seq, corner + 1, p.z - here.z);
    } else if (now - link_window >= 1000) {
      // Shift+direction is what climbs (live aegis-touch2 r54-r56); Space is Dodge on the keyboard
      // and would roll her away from the face, so a stall is only logged.
      if (link_best - left < 0.25f && lab_active())
        ACO_LOG("walk: native #%u stalled below corner %zu (%.2f m left, mode %d)", req.seq, corner + 1, left,
                climb_mode());
      link_window = now, link_best = left;
    }
  }
  // A +X-facing camera has +Y on its left. Recompute at each simulation
  // update so a drag can turn the camera freely while the route stays fixed.
  float right = (dx * fy - dy * fx) * scale, forward = (dx * fx + dy * fy) * scale;
  // On a wall (climb mode 2), unless the corner is well below her, W climbs and mantles over a
  // ledge (live r55). Steering at the corner's ground position there shimmied her along the face
  // (live r59, corner 18: 1.2-1.9 m below it for 25 s) or left her hanging on a parapet (r62).
  if (req.parkour && climb_mode() == 2 && p.z > here.z - 1.0f)
    right = 0, forward = 1, modifiers = odyssey_key_queue::kParkourUp;
  if (!odyssey_key_queue::set(right, forward, false, modifiers)) {
    ACO_LOG("walk: native #%u unavailable: no keyboard queue (game window or queue not found)", req.seq);
    return finish(State::unavailable);
  }
  response = final_leg ? State::approaching : State::moving;
  if (lab_active() && (need_plan || previous != corner))
    ACO_LOG("walk: native #%u corner %zu/%zu at (%.2f, %.2f, %.2f)", req.seq, corner + 1, corners.size(), p.x, p.y, p.z);
}

std::string trace_path(odyssey_path::Point target) {
  const uintptr_t player = pointer(pointer(base + kPlayerRoot) + 8);
  if (!player_handle(player)) return R"({"status":"no player"})";
  const odyssey_path::Point start = position(player);
  if (std::hypot(target.x - start.x, target.y - start.y, target.z - start.z) > 150.f)
    return R"({"status":"too far"})";
  std::vector<odyssey_path::Point> corners;
  odyssey_path::PlanInfo info;
  const auto result = odyssey_path::plan(start, target, corners, &info);
  const char* status = "ready";
  if (result == odyssey_path::Status::unavailable) status = "unavailable";
  if (result == odyssey_path::Status::no_route) status = "no route";
  char fields[128];
  std::snprintf(fields, sizeof(fields), R"({"status":"%s","queries":%u,"milliseconds":%.3f)",
                status, info.queries, info.milliseconds);
  std::string json = fields;
  if (info.detour) {
    std::snprintf(fields, sizeof(fields), R"(,"via":[%.3f,%.3f,%.3f])", info.via.x, info.via.y, info.via.z);
    json += fields;
  }
  if (result != odyssey_path::Status::ready) return json + '}';
  json += R"(,"corners":[)";
  for (const auto& p : corners) {
    char point[96];
    std::snprintf(point, sizeof(point), "[%.3f,%.3f,%.3f]", p.x, p.y, p.z);
    if (json.back() != '[') json += ',';
    json += point;
  }
  return json + "]}";
}

void update(uintptr_t mgr) {
  function<void (*)(uintptr_t)>(kUpdate)(mgr);
  if (!active.load() && !path_probe.load(std::memory_order_relaxed)) return;
  if (mgr != pointer(base + kManager) || pointer(mgr) != base + kManagerVt) return;
  if (active.load()) tick();
  if (auto probe = path_probe.exchange(nullptr)) probe->result.set_value(trace_path(probe->target));
}

bool install() {
  static const bool code_ok = valid_code();
  if (!code_ok) return false;
  static std::mutex install_mutex;
  std::lock_guard lock(install_mutex);
  auto slot = reinterpret_cast<void* volatile*>(base + kManagerVt + 32 * sizeof(void*));
  if (pointer(pointer(base + kManager)) != base + kManagerVt) return false;
  if (*slot == reinterpret_cast<void*>(&update)) return true;
  if (*slot != reinterpret_cast<void*>(base + kUpdate)) return false;
  DWORD protection;
  if (!VirtualProtect(const_cast<void**>(slot), sizeof(void*), PAGE_READWRITE, &protection)) return false;
  InterlockedCompareExchangePointer(slot, reinterpret_cast<void*>(&update), reinterpret_cast<void*>(base + kUpdate));
  DWORD previous;
  VirtualProtect(const_cast<void**>(slot), sizeof(void*), protection, &previous);
  return *slot == reinterpret_cast<void*>(&update);
}
}  // namespace

bool start(unsigned seq, const float target[3], uintptr_t player, bool parkour) {
  if (!seq || !player || !std::isfinite(target[0]) || !std::isfinite(target[1]) ||
      !std::isfinite(target[2]) || !install()) return false;
  std::lock_guard lock(mailbox);
  if (active.load()) finish(State::cancelled);
  odyssey_key_queue::begin();
  request = {seq, player, {target[0], target[1], target[2]}, GetTickCount(), parkour};
  response = State::pending;
  active.store(true);
  return true;
}

State state(unsigned seq) {
  std::lock_guard lock(mailbox);
  if (request.seq != seq) return State::cancelled;
  if (active.load() && interrupted()) finish(State::cancelled);
  if (response == State::pending && GetTickCount() - request.posted > 1500) finish(State::unavailable);
  return response;
}

void cancel(unsigned seq) {
  std::lock_guard lock(mailbox);
  if (request.seq == seq && active.load()) finish(State::cancelled);
}

void camera(float yaw_degrees, bool can_steer) {
  const bool visible = can_steer && std::isfinite(yaw_degrees);
  if (visible) {
    yaw.store(yaw_degrees);
    view_at.store(GetTickCount());
  }
  world_visible.store(visible);
  if (!visible && active.load()) {
    std::lock_guard lock(mailbox);
    if (active.load()) finish(State::cancelled);
  }
}

void register_lab() {
  if (!lab_active()) return;
  lab_verb("walk_path", [](const std::vector<std::string>& args, bool& ok) {
    if (args.size() != 3) return lab_error(ok, "walk_path <world x> <world y> <world z>");
    float xyz[3];
    for (unsigned i = 0; i < 3; ++i) {
      char* end;
      xyz[i] = std::strtof(args[i].c_str(), &end);
      if (end == args[i].c_str() || *end || !std::isfinite(xyz[i])) return lab_error(ok, "invalid coordinate");
    }
    if (!install()) return lab_error(ok, "Discovery Mode update unavailable");
    auto probe = std::make_shared<PathProbe>();
    probe->target = {xyz[0], xyz[1], xyz[2]};
    auto result = probe->result.get_future();
    std::shared_ptr<PathProbe> empty;
    if (!path_probe.compare_exchange_strong(empty, probe)) return lab_error(ok, "another route query is queued");
    if (result.wait_for(std::chrono::seconds(3)) != std::future_status::ready) {
      path_probe.compare_exchange_strong(probe, nullptr);
      return lab_error(ok, "route query timed out");
    }
    return result.get();
  });
}
}  // namespace aco::odyssey_navigation

#include "world/odyssey_path.h"

#include <windows.h>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>

#include "core/lab.h"
#include "core/log.h"

namespace aco::odyssey_path {
namespace {

using Byte = unsigned char;
using Address = std::uintptr_t;

// Odyssey 1.5.6 retail PE. The RVAs are the native call targets; each is a five-byte
// relative jump. Verify its destination as well as the PE and the live interface vtables.
struct Entry { unsigned rva, destination; };
constexpr Entry kRequestCtor{0x148f920, 0xefc2460}, kWorkCtor{0x148f890, 0xefc2130};
constexpr Entry kSolve{0x14c6f10, 0xf18a390}, kWorkDtor{0x1492120, 0xefd0820};
constexpr Entry kResultCtor{0x1215730, 0xdf70250}, kFinish{0x149dc50, 0xeffa4d0};
constexpr Entry kWorldPoint{0x123f4d0, 0xe063f50}, kVectorDtor{0x11c3af0, 0xde38010};

template<class T> T load(const void* from) {
  T value;
  std::memcpy(&value, from, sizeof(value));
  return value;
}

bool readable(Address address, size_t size) {
  MEMORY_BASIC_INFORMATION mbi{};
  if (!address || !VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) ||
      mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
  const size_t offset = address - reinterpret_cast<Address>(mbi.BaseAddress);
  return size <= mbi.RegionSize - offset;
}

Address word(Address address) {
  return readable(address, sizeof(Address)) ? load<Address>(reinterpret_cast<void*>(address)) : 0;
}

bool supported(Address base) {
  if (!readable(base, sizeof(IMAGE_DOS_HEADER))) return false;
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return false;
  const Address pe = base + static_cast<unsigned>(dos->e_lfanew);
  if (!readable(pe, sizeof(IMAGE_NT_HEADERS64))) return false;
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(pe);
  if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.TimeDateStamp != 0x6198213b ||
      nt->OptionalHeader.SizeOfImage != 0x11bdf000) {
    ACO_LOG("walk: unsupported Odyssey navmesh build (stamp %08lx, size %08lx)",
            nt->FileHeader.TimeDateStamp, nt->OptionalHeader.SizeOfImage);
    return false;
  }
  for (Entry entry : {kRequestCtor, kWorkCtor, kSolve, kWorkDtor, kResultCtor, kFinish,
                      kWorldPoint, kVectorDtor}) {
    const auto* code = reinterpret_cast<const Byte*>(base + entry.rva);
    if (!readable(base + entry.rva, 5) || code[0] != 0xe9 ||
        entry.rva + 5 + load<std::int32_t>(code + 1) != entry.destination) {
      ACO_LOG("walk: Odyssey navmesh entry %x signature mismatch", entry.rva);
      return false;
    }
  }
  return true;
}

template<class Function> Function entry(Address base, Entry e) {
  return reinterpret_cast<Function>(base + e.rva);
}
using Operation = void(*)(void*);

// These objects contain native vectors with inline storage. They must stay aligned and at
// fixed addresses between construction and destruction. The member cleanup order is the one
// in the game's synchronous path consumer at 0x36832f0..0x368334c.
struct Scratch {
  alignas(16) Byte request[0x190]{};
  alignas(16) Byte work[0x260]{};
  alignas(16) Byte result[0x5d80]{};
  Address base;

  explicit Scratch(Address image) : base(image) {
    entry<Operation>(base, kRequestCtor)(request);
    entry<Operation>(base, kWorkCtor)(work);
    entry<Operation>(base, kResultCtor)(result);
  }
  Scratch(const Scratch&) = delete;
  Scratch& operator=(const Scratch&) = delete;
  ~Scratch() {
    auto destroy = entry<Operation>(base, kVectorDtor);
    for (auto offset : {0x540, 0x80, 0}) destroy(result + offset);
    entry<Operation>(base, kWorkDtor)(work);
    for (auto offset : {0x158, 0x108, 0xe0, 0x70, 0}) destroy(request + offset);
  }
};

struct alignas(16) Vec4 { float x, y, z, w; };

bool valid(Point p) {
  return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z) &&
         std::fabs(p.x) <= 1e5f && std::fabs(p.y) <= 1e5f && std::fabs(p.z) <= 1e5f;
}

Status native_query(Point start, Point target, std::vector<Point>& corners) {
  corners.clear();
  if (!valid(start) || !valid(target)) return Status::no_route;
  static const Address base = reinterpret_cast<Address>(GetModuleHandleW(nullptr));
  static bool enabled = supported(base);
  if (!enabled) return Status::unavailable;
  const Address manager = word(base + 0x59ea118);
  const Address service = word(base + 0x59dc3e0);
  const Address mesh = word(base + 0x59dc3c0);
  if (!readable(manager, 0x11) || !word(manager) || !*reinterpret_cast<const Byte*>(manager + 0x10) ||
      !service || !mesh) return Status::unavailable;
  if (word(service) != base + 0x4117d88 || word(mesh) != base + 0x4117368) {
    enabled = false;
    ACO_LOG("walk: Odyssey navmesh interface mismatch, native path queries disabled");
    return Status::unavailable;
  }

  std::unique_ptr<Scratch> s(new(std::nothrow) Scratch(base));
  if (!s) return Status::unavailable;
  // PathfindingTesterComponent::recompute copies the start and end into these two
  // inline query members, removing homogeneous W (0xf229a05..0xf229a50).
  if (load<Byte*>(s->request + 0x10) != s->request + 0x20 ||
      load<Byte*>(s->request + 0x80) != s->request + 0x90) return Status::unavailable;
  const Vec4 from{start.x, start.y, start.z, 0}, to{target.x, target.y, target.z, 0};
  std::memcpy(s->request + 0x20, &from, sizeof(from));
  std::memcpy(s->request + 0x90, &to, sizeof(to));
  using Solve = bool(*)(Address, void*, void*);
  using Finish = bool(*)(void*, void*);
  if (!entry<Solve>(base, kSolve)(manager, s->request, s->work) ||
      !entry<Finish>(base, kFinish)(s->work, s->result)) return Status::no_route;

  // The native consumer at 0x23ab442..0x23ab4ad walks 64-byte records, converting
  // each point to world space. A moving navmesh may store positions in its own frame.
  const auto count = load<size_t>(s->result + 8);
  const auto nodes = load<Address>(s->result + 0x10);
  if (!count || count > 512 || count > load<size_t>(s->result) ||
      !readable(nodes, count * 0x40)) return Status::no_route;
  corners.reserve(count);
  using WorldPoint = Vec4*(*)(Address, Vec4*);
  auto world_point = entry<WorldPoint>(base, kWorldPoint);
  for (size_t i = 0; i < count; ++i) {
    Vec4 v{};
    world_point(nodes + 0x40 * i, &v);
    Point p{v.x, v.y, v.z};
    if (!valid(p)) {
      corners.clear();
      return Status::no_route;
    }
    corners.push_back(p);
  }
  return Status::ready;
}

using Clock = std::chrono::steady_clock;

bool within(Point a, Point b, float xy, float z) {
  return std::hypot(a.x - b.x, a.y - b.y) <= xy && std::fabs(a.z - b.z) <= z;
}

// The native r53 path gained 1.65 m over 0.73 m at a parapet where walking
// stalled. Ordinary stairs in the recorded r50 route have gentler segments.
// Allow a riser or surface-sampling noise before applying the 45-degree check.
bool steep(Point from, Point to) {
  const float change = std::fabs(to.z - from.z);
  return change > 0.5f && change > 0.15f + std::hypot(to.x - from.x, to.y - from.y);
}

size_t steep_segment(Point start, const std::vector<Point>& points) {
  for (size_t i = 0; i < points.size(); ++i) {
    if (steep(start, points[i])) return i;
    start = points[i];
  }
  return points.size();
}

float length(Point from, const std::vector<Point>& points) {
  float metres = 0;
  for (Point p : points) {
    metres += std::hypot(p.x - from.x, p.y - from.y, p.z - from.z);
    from = p;
  }
  return metres;
}

Status walking_route(Point start, Point target, std::vector<Point>& corners, PlanInfo& info,
                     Clock::time_point deadline, bool parkour) {
  auto query = [&](Point a, Point b, std::vector<Point>& leg) {
    ++info.queries;
    return native_query(a, b, leg);
  };
  Status direct = query(start, target, corners);
  if (direct != Status::ready) return direct;
  // Body/icon taps can be above the destination floor. An incomplete route
  // ending far from the requested place must never count as an arrival.
  if (!within(corners.front(), start, 1.25f, 0.85f) || !within(corners.back(), target, 1.25f, 2.2f)) {
    corners.clear();
    return Status::no_route;
  }
  const size_t bad = steep_segment(start, corners);
  if (bad == corners.size()) return Status::ready;
  // Parkour: the direct route, links and all, unless a walking detour turns out about as short
  // (at most 1.2 times plus 1 m: at r53's parapet 1.5 times plus 6 m still took the 6.55 m detour,
  // live aegis-touch2 r61).
  std::vector<Point> links_route;
  if (parkour) links_route = corners;
  auto keep_direct = [&](Status walked) {
    if (!parkour) return walked;
    const float straight = length(start, links_route);
    if (walked == Status::ready && length(start, corners) <= 1.2f * straight + 1.0f) return walked;
    corners = std::move(links_route);
    info.detour = false;
    Point from = start;
    for (Point p : corners) {
      info.links += steep(from, p);
      from = p;
    }
    return Status::ready;
  };

  // Ask the game to go round either end of this link. A candidate never
  // becomes a motor waypoint until BOTH legs have passed the native solver.
  const Point from = bad ? corners[bad - 1] : start;
  const Point to = corners[bad];
  corners.clear();
  float dx = to.x - from.x, dy = to.y - from.y;
  float run = std::hypot(dx, dy);
  if (run < 0.01f) {
    dx = target.x - start.x;
    dy = target.y - start.y;
    run = std::hypot(dx, dy);
    if (run < 0.01f) return Status::no_route;
  }
  dx /= run;
  dy /= run;
  const Point approach{from.x - 0.6f * dx, from.y - 0.6f * dy, from.z};
  std::vector<Point> first, second;
  float best = INFINITY;
  for (const float lateral : {-3.f, 3.f, -6.f, 6.f, -10.f, 10.f}) {
    if (Clock::now() >= deadline) break;
    const Point candidate{approach.x - lateral * dy, approach.y + lateral * dx, from.z};
    const Status first_status = query(start, candidate, first);
    if (first_status == Status::unavailable) { corners.clear(); return keep_direct(first_status); }
    if (first_status != Status::ready || !within(start, first.front(), 1.25f, 0.85f) ||
        !within(candidate, first.back(), 1.0f, 0.75f) || steep_segment(start, first) != first.size())
      continue;

    const Point via = first.back();  // actual mesh location, never the requested seed
    if (Clock::now() >= deadline) break;
    const Status second_status = query(via, target, second);
    if (second_status == Status::unavailable) { corners.clear(); return keep_direct(second_status); }
    if (second_status != Status::ready || !within(via, second.front(), 0.30f, 0.30f) ||
        !within(target, second.back(), 1.25f, 2.2f) || steep_segment(via, second) != second.size() ||
        first.size() + second.size() > 512) continue;
    const float metres = length(start, first) + length(via, second);
    if (metres >= best) continue;
    best = metres;
    info.via = via;
    corners = first;
    corners.insert(corners.end(), second.begin(), second.end());
  }
  info.detour = !corners.empty();
  return keep_direct(info.detour ? Status::ready : Status::no_route);
}
}  // namespace

Link link(Point from, Point to) {
  return !steep(from, to) ? Link::walk : to.z > from.z ? Link::up : Link::down;
}

Status plan(Point start, Point target, std::vector<Point>& corners, PlanInfo* info, bool parkour) {
  const auto began = Clock::now();
  PlanInfo result{};
  // A single native call runs to completion. Stop issuing new calls once the
  // simulation-thread budget expires; at most thirteen fit the candidate set.
  const Status status =
      walking_route(start, target, corners, result, began + std::chrono::milliseconds(12), parkour);
  result.milliseconds = std::chrono::duration<double, std::milli>(Clock::now() - began).count();
  if (info) *info = result;
  if (lab_active() && result.queries > 1) {
    if (result.links)
      ACO_LOG("walk: parkour route, %zu corners with %u steep links, %u queries in %.2f ms", corners.size(),
              result.links, result.queries, result.milliseconds);
    else if (result.detour)
      ACO_LOG("walk: pedestrian detour via %.2f %.2f %.2f, %zu corners, %u queries in %.2f ms",
              result.via.x, result.via.y, result.via.z, corners.size(), result.queries, result.milliseconds);
    else
      ACO_LOG("walk: no pedestrian detour, %u queries in %.2f ms", result.queries, result.milliseconds);
  }
  return status;
}

}  // namespace aco::odyssey_path

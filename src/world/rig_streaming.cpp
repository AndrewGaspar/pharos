#include "world/rig_streaming.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <locale>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/lab.h"

namespace aco {
namespace {
using Address = uintptr_t;
const Address image = reinterpret_cast<Address>(GetModuleHandleW(nullptr));

bool copy(Address p, void* dest, size_t size) {
  SIZE_T read{};
  return p >= 0x10000 && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(p), dest, size, &read) &&
         read == size;
}
template <typename T> bool get(Address p, T& value) { return copy(p, &value, sizeof(value)); }
Address ptr(Address p) { Address value{}; return get(p, value) ? value : 0; }
template <size_t N>
bool signature(Address rva, const unsigned char (&expected)[N]) {
  unsigned char actual[N];
  return copy(image + rva, actual, N) && std::memcmp(actual, expected, N) == 0;
}
bool supported() {
  IMAGE_DOS_HEADER dos{};
  IMAGE_NT_HEADERS64 pe{};
  if (!get(image, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0 ||
      !get(image + dos.e_lfanew, pe) || pe.Signature != IMAGE_NT_SIGNATURE ||
      pe.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 || pe.FileHeader.TimeDateStamp != 0x677d66da ||
      pe.OptionalHeader.SizeOfImage != 0xf390000) return false;
  const unsigned char normal_center[]{0x48,0x8b,0x83,0xe0,0x13,0,0,0x0f,0x10,0xb0,0,2,0,0};
  const unsigned char lod_link[]{0x49,0x87,0x88,0xc8,1,0,0};
  const unsigned char texture_link[]{0x48,0x87,0x8f,0x38,5,0,0};
  const unsigned char terrain_link[]{0x48,0x8b,0x9b,0x20,0x0a,0,0};
  return signature(0x14eadfa, normal_center) && signature(0x1abb985, lod_link) &&
         signature(0x9fb187, texture_link) && signature(0x9ff22c, terrain_link);
}

struct Point { float x, y, z; };
bool valid(Point p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }
double distance(Point a, Point b) {
  return std::hypot(double(a.x) - b.x, double(a.y) - b.y, double(a.z) - b.z);
}
void xyz(std::ostream& out, Point p) { out << '[' << p.x << ',' << p.y << ',' << p.z << ']'; }
void position(std::ostream& out, Address where) {
  Point p;
  if (get(where, p) && valid(p)) xyz(out, p);
  else out << "null";
}
void hex_id(std::ostream& out, Address value) {
  if (value) out << "\"0x" << std::hex << value << std::dec << '"';
  else out << "null";
}

Address manager(Address global, Address vtable) {
  Address p = ptr(image + global);
  return ptr(p) == image + vtable ? p : 0;
}
// The normal game registers one weak entity link plus radius with both the LOD selector and texture manager.
// The optional terrain interest at +a20 is a different resource handle. It has no established entity position.
struct Link { Address object; int32_t flags; uint32_t refs; };
void interest(std::ostream& out, Address mgr, unsigned link_offset, unsigned radius_offset) {
  Address handle;
  Link link{};
  int32_t radius;
  if (!mgr || !get(mgr + link_offset, handle) || (handle && !get(handle, link)) ||
      !get(mgr + radius_offset, radius)) { out << "null"; return; }
  bool bound = link.object && link.flags < 0;
  out << "{\"bound\":" << (bound ? "true" : "false") << ",\"radius_m\":" << radius << ",\"xyz\":";
  position(out, bound ? link.object + 0x50 : 0);
  out << '}';
}

struct Span {
  Address data;
  uint32_t count;
  uint32_t pad;
  bool same(Span other) const { return data == other.data && count == other.count; }
};
bool pointers(Span span, unsigned limit, std::vector<Address>& values) {
  if (span.count > limit) return false;
  values.resize(span.count);
  return values.empty() || copy(span.data, values.data(), values.size() * sizeof(Address));
}

// VisualTerrainComponent rebuilds these request lists in the primary display
// update. The terrain streamer walks the same lists for up to four ticks after
// their stamp. A request is evidence of selection, separate from residency.
bool terrain_requests(std::ostream& out, Address component) {
  const unsigned char stamp[]{0xe8,0x54,0xe7,0xbf,0,0x41,0x89,0x86,0xb4,3,0,0};
  const unsigned char age[]{0xe8,0xde,0xde,0xbf,0,0x2b,0x86,0xb4,3,0,0,0x83,0xf8,5};
  const unsigned char clock[]{0x48,0x8b,5,0x91,0xae,0x62,3,0x8b,0x80,0xf0,1,0,0,0xc3};
  static const bool supported_lists = signature(0xa002c7,stamp) && signature(0xa00b3d,age) &&
                                      signature(0x15fea20,clock);
  if (!supported_lists || ptr(component) != image + 0x35b2cb8) return false;
  // +0x3a8 is a 12-byte packed array; +0x3b4 is the producer's tick.
  struct List { Address data; uint32_t packed_size; uint32_t tick; };
  List start{}, end{};
  uint32_t now{};
  if (!get(component + 0x3a8, start) || !get(ptr(image + 0x4c298b8) + 0x1f0, now)) return false;
  unsigned tiers = start.packed_size >> 17;
  std::array<Address,16> lists{};
  if (tiers > lists.size() || (tiers && !copy(start.data, lists.data(), tiers * sizeof(Address)))) return false;
  std::array<uint32_t,16> sizes{}, again{};
  for (unsigned i = 0; i < tiers; ++i)
    if (!get(lists[i] + 8, sizes[i]) || (sizes[i] >> 17) > (sizes[i] & 0x7fff)) return false;
  for (unsigned i = 0; i < tiers; ++i)
    if (!get(lists[i] + 8, again[i]) || sizes[i] != again[i]) return false;
  if (!get(component + 0x3a8, end) || end.data != start.data || end.packed_size != start.packed_size ||
      end.tick != start.tick) return false;
  out << "{\"stamp\":" << start.tick << ",\"sample_tick\":" << now << ",\"counts_by_level\":[";
  for (unsigned i = 0; i < tiers; ++i) out << (i ? "," : "") << (sizes[i] >> 17);
  out << "]}";
  return true;
}
template <typename T, size_t N> T field(const std::array<unsigned char,N>& bytes, size_t offset) {
  T v;
  std::memcpy(&v, bytes.data() + offset, sizeof(v));
  return v;
}
bool meta_type(Address meta) {
  const Address table = ptr(meta), original = image + 0x377e7e8;
  if (!table) return false;
  if (table == original) return true;
  // npc_units may replace just slot 47; identify the otherwise intact table including its RTTI pointer.
  std::array<Address, 90> actual{}, stock{};
  if (!get(table - 8, actual) || !get(original - 8, stock)) return false;
  actual[48] = stock[48];
  return actual == stock;
}
enum class Kind { human, small_boat, big_boat, water_vehicle, other };
Kind kind(Address table) {
  switch (table - image) {
    case 0x377eab8: return Kind::human;
    case 0x3786208: return Kind::small_boat;
    case 0x377dc70: return Kind::big_boat;
    case 0x377d698: return Kind::water_vehicle;
    default: return Kind::other;
  }
}
constexpr const char* kinds[]{"human","small_water_vehicle","big_water_vehicle","water_vehicle"};
enum class UnitState { dormant, activated, pending, spawned };
constexpr const char* names[]{"dormant","activated","pending","spawned"};
struct Unit {
  double range; Point pos; Address unit, record, spawner_data, archetype;
  Kind kind; UnitState state; bool dead;
};
struct Population {
  unsigned positions{};
  unsigned nearby[4]{};
  std::vector<Unit> nearest[2]; // Keep spawned witnesses even when dormant templates lie closer.
};
struct Scan {
  Population humans, boats;
  unsigned spawners{}, failures{}, reads{};
  bool headers_unchanged{true}, truncated{};
};
void keep(Population& pop, Unit u) {
  auto& nearest = pop.nearest[u.state == UnitState::spawned ? 1 : 0];
  auto at = std::lower_bound(nearest.begin(), nearest.end(), u.range,
                             [](const Unit& a, double range) { return a.range < range; });
  if (at == nearest.end() && nearest.size() >= 8) return;
  nearest.insert(at, u);
  if (nearest.size() > 8) nearest.pop_back();
}

bool census(Address meta, Point target, double radius, Scan& scan) {
  Span objectives{}, records{};
  if (!meta_type(meta) || !get(meta + 0x3b8, objectives) || !get(meta + 0x48, records)) return false;
  Span active = records;
  active.count >>= 17;
  std::vector<Address> all, active_records, units;
  if (!pointers(objectives, 128000, all) || !pointers(active, 32767, active_records)) return false;
  // spawnbands.py verified the join and state field against the engine's spawned count.
  std::unordered_map<Address, UnitState> states;
  for (Address rec : active_records) {
    std::array<unsigned char,0x38> bytes;
    if (!rec) continue;
    if (!get(rec, bytes)) { ++scan.failures; continue; }
    if (field<Address>(bytes,0) != image + 0x363be88) continue;
    uint32_t v = field<uint32_t>(bytes,0x34);
    if (v <= 1) states.emplace(rec, v ? UnitState::pending : UnitState::spawned);
  }
  // Human and water-vehicle constructors share 0x1d5cfa0, which sets +10, +38 and +1b8.
  // Alexandria's plain spawners include small water vehicles (ENGINE_NOTES.md, "Unit classes").
  std::unordered_set<Address> seen_boats;
  std::vector<Address> boat_objectives;
  auto observe = [&](Address unit, Address spawner_link) {
    if (!unit) return;
    std::array<unsigned char,0x1c0> bytes;
    if (!get(unit,bytes)) { ++scan.failures; return; }
    Kind type = kind(field<Address>(bytes,0));
    if (type == Kind::other) return;
    if (type != Kind::human && !seen_boats.insert(unit).second) return;
    Point p = field<Point>(bytes,0x10);
    if (!valid(p)) { ++scan.failures; return; }
    Population& pop = type == Kind::human ? scan.humans : scan.boats;
    ++pop.positions;
    double range = distance(target, p);
    if (range > radius) return;
    Address rec = field<Address>(bytes,0x1b8);
    auto it = states.find(rec);
    UnitState state = it != states.end() ? it->second : (rec ? UnitState::activated : UnitState::dormant);
    ++pop.nearby[static_cast<size_t>(state)];
    keep(pop, {range,p,unit,rec,spawner_link,field<Address>(bytes,0x38),type,state,(bytes[0x5a] & 2) != 0});
  };
  for (Address spawner : all) {
    if (!spawner) continue;
    Address vt;
    if (!get(spawner, vt)) { ++scan.failures; continue; }
    if (vt != image + 0x377d218) {
      Kind type = kind(vt);
      if (type != Kind::human && type != Kind::other) boat_objectives.push_back(spawner);
      continue;
    }
    ++scan.spawners;
    Span children{};
    if (!get(spawner + 0xa0, children)) { ++scan.failures; continue; }
    Span initial_children = children;
    children.count >>= 17;
    if (children.count > 200000 - scan.reads) { scan.truncated = true; break; }
    scan.reads += children.count;
    if (!pointers(children, 32767, units)) { ++scan.failures; continue; }
    Address spawner_link = ptr(spawner + 0x60);
    for (Address unit : units) observe(unit,spawner_link);
    Span final_children{};
    scan.headers_unchanged &= get(spawner + 0xa0, final_children) && initial_children.same(final_children);
  }
  for (Address boat : boat_objectives) if (!seen_boats.contains(boat)) observe(boat,0);
  Span end_objectives{}, end_records{};
  scan.headers_unchanged &= get(meta + 0x3b8, end_objectives) && get(meta + 0x48, end_records) &&
                   objectives.same(end_objectives) && records.same(end_records);
  return true;
}
void witnesses(std::ostream& out, const std::vector<Unit>& units) {
  out << '[';
  for (size_t i = 0; i < units.size(); ++i) {
    const Unit& u = units[i];
    if (i) out << ',';
    out << "{\"class\":\"" << kinds[static_cast<size_t>(u.kind)] << "\",\"xyz\":"; xyz(out, u.pos);
    out << ",\"range_m\":" << u.range << ",\"state\":\"" << names[static_cast<size_t>(u.state)]
        << '"';
    if (u.kind == Kind::human) out << ",\"dead\":" << (u.dead ? "true" : "false");
    out << ",\"unit\":"; hex_id(out, u.unit);
    out << ",\"spawn_record\":"; hex_id(out, u.record);
    out << ",\"spawner_data_id\":"; hex_id(out, ptr(u.spawner_data + 0x10));
    out << ",\"archetype_data_id\":"; hex_id(out, ptr(u.archetype + 0x10));
    out << '}';
  }
  out << ']';
}

Address world_root() { return ptr(ptr(image + 0x4c27f18) + 0xc0); }
std::string sample(const std::vector<std::string>& args, bool& ok) {
  if (args.size() != 3 && args.size() != 4) return lab_error(ok, "rig_streaming X Y Z [radius_m]");
  float input[]{0,0,0,25};
  for (size_t i = 0; i < args.size(); ++i) {
    const auto& s = args[i];
    auto r = std::from_chars(s.data(), s.data() + s.size(), input[i]);
    if (r.ec != std::errc{} || r.ptr != s.data()+s.size() || !std::isfinite(input[i]))
      return lab_error(ok, "expected finite world coordinates and radius in meters");
  }
  if (input[3] <= 0 || input[3] > 2000) return lab_error(ok, "radius_m must be in (0, 2000]");
  static const bool known = supported();
  if (!known) return lab_error(ok, "Origins 1.62 image or verified streaming layout unavailable");
  auto first = present_count();
  Address world = world_root(), meta = ptr(world + 0x1688);
  if (!world) return lab_error(ok, "no active world");
  Point target{input[0],input[1],input[2]};
  std::ostringstream out;
  out.imbue(std::locale::classic());
  out << std::setprecision(9) << "{\"query_xyz\":"; xyz(out, target);
  out << ",\"radius_m\":" << input[3] << ",\"player_xyz\":";
  Address player = ptr(ptr(image + 0x4c23c40));
  position(out, ptr(player) == image + 0x365e460 ? player+0x50 : 0);
  out << ",\"normal_lod_center_xyz\":"; position(out, ptr(world + 0x13e0) + 0x200);
  out << ",\"lod_interest\":"; interest(out, manager(0x4c25b78,0x3684690), 0x1c8, 0x1d0);
  out << ",\"texture_interest\":"; interest(out, manager(0x48cdee0,0x35b3a90), 0x538, 0x534);
  Address terrain = manager(0x48cdee8,0x35b2ae8), handle{};
  uint8_t flag{};
  Link link{};
  out << ",\"terrain_resource_link_active\":";
  if (!terrain || !get(terrain + 0xa20, handle) || (handle && !get(handle, link))) out << "null";
  else if (link.object && link.flags >= 0) out << "null"; // A worker-local override may resolve an unflagged handle.
  else out << (link.object ? "true" : "false");
  out << ",\"terrain_resource_link_enabled\":";
  if (terrain && get(terrain+8, flag)) out << (flag ? "true" : "false");
  else out << "null";
  out << ",\"terrain_requests\":";
  if (!terrain || !flag || link.flags >= 0 || !terrain_requests(out, link.object)) out << "null";

  Scan scan;
  bool counted = census(meta, target, input[3], scan);
  auto population = [&](const Population& pop, const char* key, const char* positions_key) {
    out << ",\"" << key << "\":";
    if (!counted) { out << "null"; return; }
    out << "{\"spawners_checked\":" << scan.spawners << ",\"" << positions_key << "\":" << pop.positions
        << ",\"read_failures\":" << scan.failures << ",\"list_headers_unchanged\":"
        << (scan.headers_unchanged ? "true" : "false") << ",\"truncated\":" << (scan.truncated ? "true" : "false")
        << ",\"within_radius\":{";
    for (unsigned i = 0; i < 4; ++i) out << (i ? ",\"" : "\"") << names[i] << "\":" << pop.nearby[i];
    out << "},\"nearest_spawned\":"; witnesses(out, pop.nearest[1]);
    out << ",\"nearest_other\":"; witnesses(out, pop.nearest[0]);
    out << '}';
  };
  population(scan.humans, "humans", "human_positions_read");
  population(scan.boats, "water_vehicles", "vehicle_positions_read");
  if (world != world_root() || meta != ptr(world + 0x1688)) return lab_error(ok, "world changed during sample");
  out << ",\"presents\":[" << first << ',' << present_count() << "]}";
  return out.str();
}
} // namespace

void register_rig_streaming_lab() {
  if (lab_active()) lab_verb("rig_streaming", sample);
}
} // namespace aco

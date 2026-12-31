// What rays are traced against, looked at before the right eye may use it (docs/STEREO_PLAN.md, "Ray tracing in 3D: three checks").
//
// The right eye builds nothing of its own: it traces against the left one's structures (lists.cpp, `builds`). That is right only while three things hold,
// and nobody would see in a log that one doesn't: the right eye's picture would just be wrong. So each is checked, and if one doesn't hold, 3D goes off.
//
// 1. A list doesn't build after it has traced. The right eye's rays run after the whole of the left one's list, so they would meet the newer structure.
// 2. The boxes, one for each thing in the top structure, lie at places in the world. Boxes placed around the camera are right for the left eye alone. They
//    give themselves away when the camera moves: things that stand still then move by just as much the other way. While it stands, nothing shows that.
// 3. The CPU has written the boxes, or nobody can check the second. Resynced's CPU writes them, and the list that builds copies them into a buffer of the
//    card's directly before (captured, r11). So the copy is followed back to where the CPU wrote. After a dispatch in between, the card may have changed them. The
//    same goes for boxes that an earlier list has copied: nobody follows what happened to them since, so they count as not known.
//
// The boxes are read when the list is submitted: until then the game may still write them.
// All three look while 3D is off too, so that it doesn't come on to be switched off again. What a load does wrong passes with it: anvil12_eyes_switch.cpp.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <utility>

#include "core/log.h"
#include "ports/anvil12_eyes_hook.h"

namespace anvil12::eyes::boxes {
namespace {
constexpr UINT most_copies = 64, most_boxes = 65536;
struct Box {  // D3D12_RAYTRACING_INSTANCE_DESC, as far as it matters here
  float at[3];
  UINT64 what;
  UINT id;
};
struct Seen {
  camera::Vec eye{};
  std::vector<Box> boxes;
  unsigned along{};  // how many times in a row they have moved with the camera
};
struct Tally {  // for the log: without a refusal it has to show that anything was compared at all
  unsigned builds{}, compared{};
  UINT same{}, along{}, against{}, twins{};  // of the last comparison
  double way{};
  bool placed{};  // the first build's places are in the log
  UINT passes{}, repeated{};
  unsigned since{};
};
std::mutex g_lock;
std::map<UINT64, Seen> g_seen;  // by the structure that is built from them; g_lock
Tally g_tally;                  // g_lock
camera::Main g_eye;             // g_lock
bool numbers(const Box& b) { return std::isfinite(b.at[0]) && std::isfinite(b.at[1]) && std::isfinite(b.at[2]); }
constexpr double least = .05;  // metres that the camera has to have moved before it says anything
// Boxes around the camera: what stands still in the world moves by -e there, and what rides along with the camera, as a ship under it, doesn't move.
// Boxes at places in the world: what stands still doesn't move, and the ship moves by +e. So -e speaks for the one, +e for the other, and rest for neither.
enum class Told { nothing, world, once, twice };  // they lie in the world; they have moved with the camera
Told moves_along(Seen& seen, std::vector<Box>&& now, const camera::Main& camera) {
  if (!camera.known) return Told::nothing;
  if (seen.boxes.empty()) return seen.eye = camera.eye, seen.boxes = std::move(now), Told::nothing;
  const double e[3] = {camera.eye[0] - seen.eye[0], camera.eye[1] - seen.eye[1], camera.eye[2] - seen.eye[2]};
  const double way = std::sqrt(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]);
  if (!(way >= least)) return Told::nothing;
  // Matched by what they are, not by their place in the list: one more at its front would shift all. Only what is there once in both lists: of twins
  // nobody knows which is which.
  struct Pair {
    const Box *before{}, *now{};
    UINT befores{}, nows{};
  };
  std::map<std::pair<UINT64, UINT>, Pair> pairs;
  for (const auto& b : seen.boxes)
    if (auto& p = pairs[{b.what, b.id}]; b.what) p.before = &b, ++p.befores;
  for (const auto& b : now)
    if (auto& p = pairs[{b.what, b.id}]; b.what) p.now = &b, ++p.nows;
  UINT same = 0, along = 0, against = 0, twins = 0;
  for (const auto& [key, p] : pairs) {
    if (p.befores > 1 || p.nows > 1) twins += p.nows;
    if (p.befores != 1 || p.nows != 1 || !numbers(*p.before) || !numbers(*p.now)) continue;
    const auto &a = *p.before, &b = *p.now;
    double minus = 0, plus = 0;
    for (int k = 0; k < 3; ++k) minus += std::pow(double(b.at[k]) - a.at[k] + e[k], 2), plus += std::pow(double(b.at[k]) - a.at[k] - e[k], 2);
    ++same, along += std::sqrt(minus) < way / 4, against += std::sqrt(plus) < way / 4;  // a quarter: the camera known here can be the one of the frame before
  }
  seen.along = along >= 2 && along > against && along * 10 >= same ? seen.along + 1 : 0;
  ++g_tally.compared, g_tally.same = same, g_tally.along = along, g_tally.against = against, g_tally.twins = twins, g_tally.way = way;
  seen.eye = camera.eye, seen.boxes = std::move(now);
  return seen.along ? seen.along >= 2 ? Told::twice : Told::once : same >= 2 ? Told::world : Told::nothing;
}
void say_places(const std::vector<Box>& boxes, const camera::Main& camera) {
  if (g_tally.placed || !camera.known) return;
  float low[3]{INFINITY, INFINITY, INFINITY}, high[3]{-INFINITY, -INFINITY, -INFINITY};
  for (const auto& b : boxes)
    for (int k = 0; b.what && numbers(b) && k < 3; ++k) low[k] = std::min(low[k], b.at[k]), high[k] = std::max(high[k], b.at[k]);
  if (low[0] > high[0]) return;
  g_tally.placed = true;
  ACO_LOG("eyes: rays: the first %zu boxes lie from (%.1f %.1f %.1f) to (%.1f %.1f %.1f), the camera at (%.1f %.1f %.1f)", boxes.size(), low[0], low[1], low[2], high[0], high[1],
          high[2], camera.eye[0], camera.eye[1], camera.eye[2]);
}
}  // namespace

void begin(Items& items) { items.copies.clear(), items.built.clear(), items.works = items.drawn = items.copied = items.passes = items.repeated = 0, items.world = false; }
void copied(Items& items, ID3D12Resource* to, UINT64 a, ID3D12Resource* from, UINT64 b, UINT64 n) {
  auto* f = res_of(from);
  const bool cpu = f && f->upload;  // a copy from elsewhere counts too: it may cover what the CPU has written
  const Items::Copy c{to, a, cpu ? f : nullptr, b, f ? std::min(n, f->size - std::min(b, f->size)) : n, items.works};
  if (items.copies.size() < most_copies) items.copies.push_back(c);
  else items.copies[items.copied % most_copies] = c;
  ++items.copied;
}
void built(Items& items, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC& d) {
  const auto& in = d.Inputs;
  if (in.Type != D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL || !in.NumDescs) return;
  Items::Built one{d.DestAccelerationStructureData, nullptr, nullptr, 0, in.NumDescs};
  const UINT64 bytes = UINT64(in.NumDescs) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
  auto* r = res_at(in.InstanceDescs);
  if (in.DescsLayout != D3D12_ELEMENTS_LAYOUT_ARRAY) one.why = "they are listed by their addresses";
  else if (in.NumDescs > most_boxes) one.why = "there are more than 65536";
  else if (!r) one.why = "nobody knows the buffer they lie in";
  else if (r->upload) one.from = r, one.at = in.InstanceDescs - r->va;
  else {
    const UINT64 at = in.InstanceDescs - r->va;
    one.why = items.copied > most_copies ? "none of the list's last 64 copies brought them" : "no copy in the same list brought them";
    for (UINT i = 0; i < items.copies.size(); ++i) {
      const auto& c = items.copies[(items.copied - 1 - i) % most_copies];
      if (c.to != r->left || c.a >= at + bytes || c.a + c.n <= at) continue;  // elsewhere
      if (c.a > at || c.a + c.n < at + bytes) one.why = "the last copy brought only a part of them";
      else if (!c.from) one.why = "they were copied from memory that the CPU doesn't write";
      else if (c.works != items.works) one.why = "a pass ran between their copy and the build";
      else one.why = nullptr, one.from = c.from, one.at = c.b + (at - c.a);
      break;
    }
  }
  items.built.push_back(one);
}
Finding check(const Items& items) {
  if (items.built.empty()) return {fine, nullptr};
  std::lock_guard guard(g_lock);
  const auto& camera = g_eye;
  Finding all{fine, nullptr};
  for (const auto& b : items.built) {
    static std::vector<D3D12_RAYTRACING_INSTANCE_DESC> raw;
    ++g_tally.builds;
    if (!b.from) return {unknown, b.why};
    raw.resize(b.count);
    if (!written_by_cpu(b.from, b.at, b.count * sizeof(raw[0]), raw.data())) return {unknown, "the CPU's memory with them can't be read"};
    std::vector<Box> now(b.count);
    for (UINT i = 0; i < b.count; ++i) now[i] = {{raw[i].Transform[0][3], raw[i].Transform[1][3], raw[i].Transform[2][3]}, raw[i].AccelerationStructure, raw[i].InstanceID};
    say_places(now, camera);
    if (g_seen.size() >= 16 && !g_seen.contains(b.to)) g_seen.clear();
    const auto told = moves_along(g_seen[b.to], std::move(now), camera);
    if (told == Told::twice) return {around, nullptr};
    ++all.builds, all.compared += told == Told::world;
  }
  return all;
}
void camera(const camera::Main& main) {
  std::lock_guard guard(g_lock);
  if (main.known) g_eye = main;
}
void traced(UINT passes, UINT repeated) {
  std::lock_guard guard(g_lock);
  g_tally.passes += passes, g_tally.repeated += repeated;
}
void report(unsigned frame) {
  std::lock_guard guard(g_lock);
  if (frame - g_tally.since < g_set.report) return;
  const unsigned frames = frame - std::exchange(g_tally.since, frame);
  if (g_tally.passes) ACO_LOG("eyes: rays: in %u frames the card has got %u passes that trace, and %u for the right eye", frames, g_tally.passes, g_tally.repeated);
  g_tally.passes = g_tally.repeated = 0;
  if (!g_tally.builds) return;
  ACO_LOG("eyes: rays: %u builds, %u comparisons; in the last one the camera had moved %.2f m, and of %u boxes known before %u had moved against it by as much, %u with it; %u left out as twins", g_tally.builds,
          g_tally.compared, g_tally.way, g_tally.same, g_tally.along, g_tally.against, g_tally.twins);
  g_tally.builds = g_tally.compared = 0;
}
// Whether a world was drawn when something was refused: without one it came from a loading screen or a menu, and may pass (rays_unfit).
struct Drawn {
  unsigned frame{};
  UINT now{}, before{};
  void turn(unsigned to) {
    if (int(to - frame) > 0) before = to == frame + 1 ? now : 0, now = 0, frame = to;  // a thread may come late with an older one
  }
} g_drawn;  // g_lock
void drew(unsigned frame, UINT calls) {
  std::lock_guard guard(g_lock);
  g_drawn.turn(frame), g_drawn.now += calls;
}
UINT drawn(unsigned frame) {
  std::lock_guard guard(g_lock);
  return g_drawn.turn(frame), g_drawn.before;
}
void forget() {
  std::lock_guard guard(g_lock);
  const Tally kept{.passes = g_tally.passes, .repeated = g_tally.repeated, .since = g_tally.since};
  g_seen.clear(), g_tally = kept, g_eye = {};
}
}  // namespace anvil12::eyes::boxes

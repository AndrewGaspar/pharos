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
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>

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
std::mutex g_lock;
std::map<UINT64, Seen> g_seen;  // by the structure that is built from them; g_lock
bool numbers(const Box& b) { return std::isfinite(b.at[0]) && std::isfinite(b.at[1]) && std::isfinite(b.at[2]); }
constexpr double least = .05;  // metres that the camera has to have moved before it says anything
bool moves_along(Seen& seen, std::vector<Box>&& now, const camera::Main& camera) {
  if (!camera.known) return false;
  if (seen.boxes.empty()) return seen.eye = camera.eye, seen.boxes = std::move(now), false;
  const double e[3] = {camera.eye[0] - seen.eye[0], camera.eye[1] - seen.eye[1], camera.eye[2] - seen.eye[2]};
  const double way = std::sqrt(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]);
  if (!(way >= least)) return false;
  UINT same = 0, along = 0;
  for (size_t i = 0; i < std::min(now.size(), seen.boxes.size()); ++i) {
    const auto &a = seen.boxes[i], &b = now[i];
    if (a.what != b.what || a.id != b.id || !numbers(a) || !numbers(b)) continue;
    double left = 0;
    for (int k = 0; k < 3; ++k) left += std::pow(double(b.at[k]) - a.at[k] + e[k], 2);
    ++same, along += std::sqrt(left) < way / 4;  // a quarter: the camera known here can be the one of the frame before
  }
  seen.along = same && along * 2 > same ? seen.along + 1 : 0;
  seen.eye = camera.eye, seen.boxes = std::move(now);
  return seen.along >= 2;
}
}  // namespace

void begin(Items& items) { items.copies.clear(), items.built.clear(), items.works = items.drawn = 0, items.world = false; }
void copied(Items& items, ID3D12Resource* to, UINT64 a, ID3D12Resource* from, UINT64 b, UINT64 n) {
  auto* f = res_of(from);
  const bool cpu = f && f->upload;  // a copy from elsewhere counts too: it may cover what the CPU has written
  if (items.copies.size() == most_copies) items.copies.erase(items.copies.begin());
  items.copies.push_back({to, a, cpu ? f : nullptr, b, f ? std::min(n, f->size - std::min(b, f->size)) : n, items.works});
}
void built(Items& items, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC& d) {
  const auto& in = d.Inputs;
  if (in.Type != D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL || !in.NumDescs) return;
  Items::Built one{d.DestAccelerationStructureData, nullptr, 0, in.NumDescs};
  const UINT64 bytes = UINT64(in.NumDescs) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
  auto* r = in.DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY && in.NumDescs <= most_boxes ? res_at(in.InstanceDescs) : nullptr;
  if (r && r->upload) one.from = r, one.at = in.InstanceDescs - r->va;
  else if (r) {
    const UINT64 at = in.InstanceDescs - r->va;
    for (auto c = items.copies.rbegin(); c != items.copies.rend() && !one.from; ++c) {
      if (c->to != r->left || c->a >= at + bytes || c->a + c->n <= at) continue;  // elsewhere
      if (!c->from || c->works != items.works || c->a > at || c->a + c->n < at + bytes) break;
      one.from = c->from, one.at = c->b + (at - c->a);
    }
  }
  items.built.push_back(one);
}
Why check(const Items& items) {
  if (items.built.empty()) return fine;
  const auto camera = main_camera();
  std::lock_guard guard(g_lock);
  for (const auto& b : items.built) {
    static std::vector<D3D12_RAYTRACING_INSTANCE_DESC> raw;
    raw.resize(b.count);
    if (!b.from || !written_by_cpu(b.from, b.at, b.count * sizeof(raw[0]), raw.data())) return unknown;
    std::vector<Box> now(b.count);
    for (UINT i = 0; i < b.count; ++i) now[i] = {{raw[i].Transform[0][3], raw[i].Transform[1][3], raw[i].Transform[2][3]}, raw[i].AccelerationStructure, raw[i].InstanceID};
    if (g_seen.size() >= 16 && !g_seen.contains(b.to)) g_seen.clear();
    if (moves_along(g_seen[b.to], std::move(now), camera)) return around;
  }
  return fine;
}
// The log says of a refusal whether a world was drawn at the time: without one it came from a loading screen or a menu.
struct Drawn {
  unsigned frame{};
  UINT now{}, before{};
  void turn(unsigned to) {
    if (to != frame) before = to == frame + 1 ? now : 0, now = 0, frame = to;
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
  g_seen.clear();
}
}  // namespace anvil12::eyes::boxes

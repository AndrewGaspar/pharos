#include "ports/fanous_lab.h"

#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <vector>

#include "core/hook.h"
#include "core/log.h"
#include "ports/bifrost_present.h"
#include "ports/bifrost_uploads.h"

namespace port {
extern const size_t make_sampler;
}
namespace bifrost::icons {
namespace {
constexpr UINT view_bytes = 20 * 16, camera_bytes = 34 * 16;
struct Bounds {
  bool found{};
  UINT object{};
  float centre[3]{}, radius{}, half[3]{};
  bool placed{};
  float place[3]{};  // of its world matrix
  bool operator==(const Bounds&) const = default;
};
struct Draw {
  ID3D12CommandList* list{};
  int index{}, slot{};
  UINT64 vs{}, ps{}, camera{};
  Objects of;
  Bounds then;  // when the draw was recorded
};
std::mutex guard;
std::map<ID3D12CommandList*, Objects> latest;  // by list: what its last argument pass read
std::vector<Draw> pending;
UINT64 image[2]{};
UINT size[2]{};
int next[2]{};
bool looking{};
ULONGLONG look_at{};
std::atomic<int> moved_draw{-1}, moved_by{20};

std::vector<UINT> words(UINT64 at, UINT bytes) {
  const auto f = at ? read_constants(at, bytes) : std::vector<float>{};
  std::vector<UINT> u(f.size());
  if (!f.empty()) memcpy(u.data(), f.data(), bytes);
  return u;
}
UINT bits(float v) {
  UINT u;
  memcpy(&u, &v, 4);
  return u;
}
float half_float(UINT h) {
  const int e = h >> 10 & 31;
  const float m = float(h & 1023) / 1024, v = e ? std::ldexp(1 + m, e - 15) : std::ldexp(m, -14);
  return h & 0x8000 ? -v : v;
}
// The same steps as FillBatchInstanceBufferClusteredIndexedNoCulling, then the bounds as IndexedInstanceCullingNoOcclusion
// reads them.
Bounds find(const Objects& of, int slot) {
  Bounds b;
  if (slot < 0 || !of.records || !of.batch_stride || !of.element_stride) return b;
  const auto count = words(of.count, 16);
  if (count.empty() || UINT(slot) >= count[0]) return b;
  const auto element = words(of.elements + UINT64(slot) * of.element_stride, 4);
  if (element.empty()) return b;
  const auto batch = words(of.batches + UINT64(element[0] >> 16) * of.batch_stride, 12);
  const auto view = words(of.view, view_bytes);
  if (batch.empty() || view.empty()) return b;
  b.object = batch[0] + UINT(slot) - batch[2];
  // Its first row: .y leads to its world matrix, three rows with the place in .w (as VS_WaterZPrePass reads it), .w to its bounds.
  const auto row = [&](UINT n) { return read_constants(of.records + UINT64(n) * 16, 16); };
  const auto record = row(view[19 * 4 + 1] + (2 * b.object & 0x3ffffffe));
  if (record.empty()) return b;
  b.placed = true;
  for (UINT i = 0; i < 3 && b.placed; ++i) {
    const auto matrix = row(bits(record[1]) + i);
    b.placed = !matrix.empty() && std::isfinite(matrix[3]);
    if (b.placed) b.place[i] = matrix[3];
  }
  const auto centre = row(bits(record[3])), half = row(bits(record[3]) + 1);
  if (centre.empty() || half.empty()) return b;
  memcpy(b.centre, centre.data(), 12);
  memcpy(b.half, half.data(), 12);
  b.radius = half_float(bits(centre[3]) & 0xffff);
  b.found = std::isfinite(b.centre[0] + b.centre[1] + b.centre[2]);
  return b;
}
// Pixels in the interface, and the distance along the view.
void project(const float (*m)[4], const float* p, float* out) {
  const auto row = [&](int r) { return m[r][0] * p[0] + m[r][1] * p[1] + m[r][2] * p[2] + m[r][3]; };
  const float w = row(3);
  out[0] = w ? (row(0) / w * .5f + .5f) * float(size[0]) : 0;
  out[1] = w ? (-row(1) / w * .5f + .5f) * float(size[1]) : 0;
  out[2] = w;
}
void WINAPI make_sampler(ID3D12Device* dev, const D3D12_SAMPLER_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE to) {
  aco::orig<decltype(make_sampler)>(dev, port::make_sampler)(dev, desc, to);
  if (desc) sampler(desc->MipLODBias, "a sampler");
}
}  // namespace

bool on() {
  static const bool lab = GetEnvironmentVariableW(L"QUIVER_LAB", nullptr, 0) && option(L"debug", L"icons", 0);
  return lab;
}
void layer(UINT64 of, UINT width, UINT height, int eye) {
  std::lock_guard lock(guard);
  if (image[eye] != of) {
    image[eye] = of;
    static unsigned said;
    if (++said <= 8) ACO_LOG("icons: eye %d: the interface is drawn at %ux%u", eye, width, height);
  }
  if (!eye) size[0] = width, size[1] = height;
  next[eye] = 0;
  if (eye) return;
  const auto now = GetTickCount64();
  looking = now >= look_at && pending.empty();
  if (!looking) return;
  look_at = now + 1000;
  moved_draw = int(option(L"debug", L"icon_draw", UINT(-1)));
  moved_by = int(option(L"debug", L"icon_shift", 20));
}
bool draws_into(UINT64 of, int eye) {
  std::lock_guard lock(guard);
  return of && image[eye] == of;
}
void objects(ID3D12GraphicsCommandList* list, const Objects& of) {
  std::lock_guard lock(guard);
  latest[list] = of;
}
int draw(ID3D12GraphicsCommandList* list, int eye, int slot, UINT64 vs, UINT64 ps, UINT64 camera) {
  Draw d{list, 0, slot, vs, ps, camera, {}, {}};
  {
    std::lock_guard lock(guard);
    d.index = next[eye]++;
    if (eye || !looking) return d.index;
    if (const auto it = latest.find(list); it != latest.end()) d.of = it->second;
  }
  d.then = find(d.of, slot);
  std::lock_guard lock(guard);
  if (pending.size() < 200) pending.push_back(d);
  return d.index;
}
float shift(int index, int eye) {
  // In 3D the right eye, else the only one.
  return index == moved_draw.load(std::memory_order_relaxed) && eye == (image[1] ? 1 : 0) ? float(moved_by.load()) : 0;
}
void submitted(UINT count, ID3D12CommandList* const* lists, const float (*world_to_clip)[4]) {
  std::vector<Draw> draws;
  {
    std::lock_guard lock(guard);
    if (pending.empty()) return;
    std::erase_if(pending, [&](const Draw& d) {
      for (UINT i = 0; i < count; ++i)
        if (lists[i] == d.list) return draws.push_back(d), true;
      return false;
    });
  }
  static float scene[4][4]{};  // the interface's list may come in a later call than the scene's camera
  if (world_to_clip) memcpy(scene, world_to_clip, sizeof(scene));
  if (draws.empty()) return;
  ACO_LOG("icons: %zu draws", draws.size());
  for (const auto& d : draws) {
    const auto b = find(d.of, d.slot);
    float own[4][4]{}, at[3]{}, in_scene[3]{};
    if (const auto c = read_constants(d.camera, camera_bytes); !c.empty()) memcpy(own, &c[30 * 4], sizeof(own));
    if (b.found) project(own, b.centre, at), project(scene, b.centre, in_scene);
    ACO_LOG("icons: draw %d %s %d vs %016llx ps %016llx camera %llx object %u centre %.3f %.3f %.3f half %.3f %.3f %.3f radius %.3f "
            "own camera %.1f %.1f w %.3f scene camera %.1f %.1f w %.3f, when recorded %s",
            d.index, d.slot < 0 ? "direct" : "indirect", d.slot, d.vs, d.ps, d.camera, b.object, b.centre[0], b.centre[1], b.centre[2],
            b.half[0], b.half[1], b.half[2], b.radius, at[0], at[1], at[2], in_scene[0], in_scene[1], in_scene[2],
            !b.found ? "nothing" : b == d.then ? "the same" : d.then.found ? "another" : "nothing yet");
    if (!b.placed) continue;
    float place[3]{}, place_in_scene[3]{};
    project(own, b.place, place), project(scene, b.place, place_in_scene);
    ACO_LOG("icons: draw %d place %.3f %.3f %.3f own camera %.1f %.1f w %.3f scene camera %.1f %.1f w %.3f", d.index, b.place[0], b.place[1],
            b.place[2], place[0], place[1], place[2], place_in_scene[0], place_in_scene[1], place_in_scene[2]);
  }
}
void sampler(float bias, const char* from) {
  if (!on()) return;
  static std::map<int, UINT64> seen;
  std::lock_guard lock(guard);
  if (++seen[int(std::lround(bias * 1000))] == 1) ACO_LOG("icons: texture bias %.3f in %s", bias, from);
}
void observe_samplers(ID3D12Device* dev) {
  if (on()) aco::hook_vtable(dev, port::make_sampler, reinterpret_cast<void*>(make_sampler));
}
}  // namespace bifrost::icons

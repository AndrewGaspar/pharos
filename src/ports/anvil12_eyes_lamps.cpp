// The light of lamps in the right eye (docs/ANVIL12_VIEW.md, "Lamps light the right eye as if they stood beside their place"). Resynced's CPU
// writes each lamp's place (96 bytes) and its shadow matrices (744 bytes) relative to the camera, and two copies from upload memory bring them
// to two buffers of the GPU. The right eye has copies of both, filled from the same records, although its camera stands to the right.
// With [eyes] lamplight=1 its own come from records of ours, which are the game's, moved. Which copies these are is inferred from their sizes,
// so every sign has to be right, or the records go over as they are.
#include <algorithm>
#include <cmath>
#include <cstring>

#include "core/kept.h"
#include "core/log.h"
#include "ports/anvil12_eyes_hook.h"

namespace anvil12::eyes::lamps {
namespace {
using D = ID3D12Device;
constexpr UINT64 most = 512, lamp = 96, shadow = 744;  // the buffers have room for this many
std::mutex g_lock;
auto& g_all = aco::kept<std::vector<std::shared_ptr<Records>>>();
std::atomic<bool> g_on{};
struct {
  UINT64 moved, left;  // lamps that were moved, and copies that weren't
} g_counted;

bool plausible(float x) { return std::isfinite(x) && std::abs(x) < 1e6f; }
// A lamp's place in the first three numbers. Whether every lamp has one.
bool move_lamps(char* records, UINT64 count, const float (&step)[3]) {
  for (UINT64 i = 0; i < count; ++i) {
    float at[3];
    memcpy(at, records + i * lamp, 12);
    if (!std::all_of(at, at + 3, plausible)) return false;
    for (int k = 0; k < 3; ++k) at[k] -= step[k];
    memcpy(records + i * lamp, at, 12);
  }
  return true;
}
// Six sides of a cube, 80 bytes each from 48: four rows that take a place. Then the four of the pattern a lamp throws. Then six planes of 20
// bytes: a direction and two numbers, of which the second takes what the first makes of the step.
bool move_shadows(char* records, UINT64 count, const float (&step)[3]) {
  for (UINT64 i = 0; i < count; ++i) {
    auto* v = reinterpret_cast<float*>(records + i * shadow);
    const auto along = [&](const float* d) { return d[0] * step[0] + d[1] * step[1] + d[2] * step[2]; };
    for (int group = 0; group < 7; ++group)
      for (int row = 0; row < 4; ++row) {
        auto* r = v + (group < 6 ? 12 + group * 20 : 132) + row * 4;
        if (!std::all_of(r, r + 4, plausible)) return false;
        r[3] += along(r);
      }
    for (int plane = 0; plane < 6; ++plane) {
      auto* p = v + 156 + plane * 5;
      if (!std::all_of(p, p + 5, plausible)) return false;
      p[4] += p[3] * along(p);
    }
  }
  return true;
}
std::shared_ptr<Records> unused() {
  std::lock_guard guard(g_lock);
  for (auto& r : g_all)
    if (r.use_count() == 1) return r;  // neither a list nor the allocator that it was recorded with holds it: the GPU is done
  if (g_all.size() >= 64) return nullptr;
  auto r = std::make_shared<Records>();
  const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_UPLOAD};
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, d.Width = most * shadow, d.Height = d.DepthOrArraySize = d.MipLevels = 1;
  d.SampleDesc.Count = 1, d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  const D3D12_RANGE nothing{};
  void* p{};
  if (FAILED(real<&D::CreateCommittedResource>(g_device.Get(), &where, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&r->buffer))) ||
      FAILED(r->buffer->Map(0, &nothing, &p)))
    return nullptr;
  r->cpu = static_cast<char*>(p);
  g_all.push_back(r);
  return r;
}
}  // namespace

void turn(bool on) { g_on = on; }
bool on() { return g_on.load(std::memory_order_relaxed); }

// While a copy is recorded. What the game's memory holds is final only when the list is submitted.
std::shared_ptr<Records> take(ID3D12Resource* to, UINT64 at, ID3D12Resource* from, UINT64 first, UINT64 bytes) {
  auto *t = res_of(to), *f = res_of(from);
  if (!t || !f || at || !bytes || first % 256 || !t->writable || !t->written || !f->upload || f->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return nullptr;
  const bool shadows = t->size == most * shadow;
  if ((!shadows && t->size != most * lamp) || bytes > t->size || bytes % (shadows ? shadow : lamp)) return nullptr;
  auto r = unused();
  if (!r) return EYES_NOTE("no memory for the right eye's lamps: it gets the left one's"), nullptr;
  r->from = f, r->first = first, r->bytes = bytes, r->shadows = shadows, r->filled = false;
  return r;
}
// All such copies of one submission. A lamp's place and its shadow belong together: a pair is moved, or stays as it is. With ray tracing there are two: the
// lamps of the picture, and those that light what the rays hit. The shaders of both take places relative to the moved camera.
void fill(const std::vector<Records*>& all, const camera::Main& camera, double distance) {
  static std::vector<char> data[2];  // g_submitting
  const float step[3] = {float(camera.right[0] * distance), float(camera.right[1] * distance), float(camera.right[2] * distance)};
  const auto bring = [&](const Records& r, std::vector<char>& out, bool move) {
    void* p{};
    out.assign(r.bytes, 0);
    if (r.first + r.bytes > r.from->size || FAILED(r.from->left->Map(0, nullptr, &p))) return EYES_NOTE("the game's lamps can't be read: the right eye has none in this frame"), true;
    read_upload(out.data(), static_cast<const char*>(p) + r.first, r.bytes);
    const D3D12_RANGE nothing{};
    r.from->left->Unmap(0, &nothing);
    return !move || (r.shadows ? move_shadows : move_lamps)(out.data(), r.bytes / (r.shadows ? shadow : lamp), step);
  };
  const auto belong = [](const Records& a, const Records& b) {
    return !a.shadows && b.shadows && a.from == b.from && a.bytes / lamp == b.bytes / shadow && b.first == a.first + (a.bytes + 255) / 256 * 256;
  };
  for (auto* r : all) {
    if (r->shadows && std::any_of(all.begin(), all.end(), [&](auto* a) { return belong(*a, *r); })) continue;  // comes with its places
    std::vector<Records*> set{r};
    for (auto* b : all)
      if (belong(*r, *b)) set.push_back(b);
    bool moved = set.size() == 2 && camera.known && distance != 0;
    if (moved && !(moved = bring(*set[0], data[0], true) && bring(*set[1], data[1], true))) EYES_NOTE("a lamp's record holds something that is no place: the right eye gets them as they are");
    if (moved) g_counted.moved += r->bytes / lamp;
    else {
      if (set.size() != 2) EYES_NOTE("a copy with the size of lamps, or of their shadows, that isn't half of one pair: the right eye gets it as it is");
      if (distance != 0) g_counted.left += set.size();
    }
    for (size_t i = 0; i < set.size(); ++i) {
      auto& bytes = data[i != 0];
      if (!moved) bring(*set[i], bytes, false);
      memcpy(set[i]->cpu, bytes.data(), set[i]->bytes);
    }
  }
}
void report(double frames) {
  if (on()) ACO_LOG("eyes: the light of lamps, per frame: %.1f lamps moved; since the last line %llu copies went over as they are", double(g_counted.moved) / frames, (unsigned long long)g_counted.left);
  g_counted = {};
}
void forget() {  // the GPU is done with all of them
  std::lock_guard guard(g_lock);
  g_all.clear();
}
}  // namespace anvil12::eyes::lamps

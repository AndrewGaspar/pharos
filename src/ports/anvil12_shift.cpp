// Every constant block a submitted command list reads is looked at just before the list goes to the GPU. The main
// camera is read from b0/space1; whatever is tied to its position in any block, whatever the slot, is moved along
// its right axis, in the game's own upload memory. Nothing in the game's executable is touched.
#include "ports/anvil12_shift.h"

#include <smmintrin.h>

#include <algorithm>
#include <cwchar>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/log.h"
#include "ports/anvil12_camera.h"
#include "ports/anvil12_out.h"
#include "ports/anvil12_state.h"
#include "ports/anvil12_streamline.h"

namespace anvil12::shift {
namespace {
// ---------------------------------------------------------------- what a list binds
struct Use {
  const Param* param;  // of a root signature's record, which is never freed
  UINT64 value;        // a table's GPU handle or a root constant buffer's address
  bool operator==(const Use&) const = default;
};
struct List {
  Root* root[2]{};  // graphics, compute
  std::vector<Use> uses;
};
std::shared_mutex g_lists_lock;
std::unordered_map<ID3D12CommandList*, std::unique_ptr<List>> g_lists;  // kept: an address is reused with a new Reset
// One thread records a list at a time, and usually many calls in a row.
List& list_of(ID3D12CommandList* list) {
  thread_local ID3D12CommandList* last{};
  thread_local List* found{};
  if (list == last && found) return *found;
  {
    std::shared_lock guard(g_lists_lock);
    auto i = g_lists.find(list);
    found = i == g_lists.end() ? nullptr : i->second.get();
  }
  if (!found) {
    std::unique_lock guard(g_lists_lock);
    auto& entry = g_lists[list];
    if (!entry) entry = std::make_unique<List>();
    found = entry.get();
  }
  last = list;
  return *found;
}
void begin(ID3D12CommandList* list) {
  auto& l = list_of(list);
  l.root[0] = l.root[1] = nullptr;
  l.uses.clear();
}
void root(ID3D12CommandList* list, bool compute, Root* r) { list_of(list).root[compute] = r; }
void bind(ID3D12CommandList* list, bool compute, UINT index, UINT64 value) {
  auto& l = list_of(list);
  const auto* r = l.root[compute];
  if (!r || index >= r->params.size()) return;
  const auto& p = r->params[index];
  const bool constants =
      p.type == D3D12_ROOT_PARAMETER_TYPE_CBV ||
      (p.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE &&
       std::any_of(p.ranges.begin(), p.ranges.end(), [](const Range& x) { return x.type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV; }));
  if (constants && (l.uses.empty() || l.uses.back() != Use{&p, value})) l.uses.push_back({&p, value});
}

// ---------------------------------------------------------------- settings
struct Slot {
  UINT base, space, size;  // size 0: any
};
struct Settings {
  double distance{};  // metres to the camera's right
  std::vector<Slot> only, skip;
  bool operator==(const Settings& o) const {
    auto same = [](const auto& a, const auto& b) {
      return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                        [](const Slot& x, const Slot& y) { return x.base == y.base && x.space == y.space && x.size == y.size; });
    };
    return distance == o.distance && same(only, o.only) && same(skip, o.skip);
  }
};
// The run folder's anvil12-shift.ini, which can be written from outside while the game runs, before the game folder's.
std::wstring text(const wchar_t* key) {
  static const std::wstring files[2] = {aco::out_dir() + L"\\anvil12-shift.ini", aco::module_dir() + L"\\anvil12-probe.ini"};
  wchar_t value[256];
  for (const auto& f : files)
    if (GetPrivateProfileStringW(L"shift", key, L"", value, 256, f.c_str())) return value;
  return {};
}
std::vector<Slot> slots(const std::wstring& list) {  // b0/4, b0/3/768
  std::vector<Slot> out;
  for (size_t at = 0; at < list.size();) {
    const auto end = std::min(list.find(L',', at), list.size());
    Slot s{};
    if (swscanf(list.substr(at, end - at).c_str(), L" b%u/%u/%u", &s.base, &s.space, &s.size) >= 2) out.push_back(s);
    at = end + 1;
  }
  return out;
}
Settings settings() {
  Settings s;
  s.distance = wcstod(text(L"distance").c_str(), nullptr);
  if (!(std::abs(s.distance) <= 10)) s.distance = 0;
  s.only = slots(text(L"only")), s.skip = slots(text(L"skip"));
  return s;
}
bool listed(const std::vector<Slot>& list, const Constants& c) {
  return std::any_of(list.begin(), list.end(), [&](const Slot& s) {
    return s.base == c.base && s.space == c.space && (!s.size || s.size == c.size);
  });
}

// ---------------------------------------------------------------- moving
// What was changed in the game's memory, vec4 by vec4: anything it writes there itself replaces ours.
struct Row {
  UINT at;  // floats from the block's start
  float before[4], after[4];
};
struct Moved {
  std::vector<Row> rows;
  unsigned long long frame{};
};
constexpr UINT64 longest = 65536;  // no constant block is larger
struct Tally {
  unsigned blocks{}, moved{};
  std::string fields;  // of the latest block that had some
};
std::mutex g_lock;  // everything below
Settings g_settings;
camera::Main g_main;
bool g_main_fresh{};  // seen since the last present
bool g_streamline_agrees{};  // it has once named the main view's position
std::map<UINT64, Moved> g_moved;  // by address
unsigned long long g_frame{};
std::map<std::string, Tally> g_tally;  // by slot, since the last report
struct {
  unsigned unreadable, early, blind, others, strays, frames;
  UINT64 bytes, ticks;
} g_total{};
unsigned g_report_in{};

// Upload memory is usually write-combined: only streaming loads read it at a useful speed.
__attribute__((target("sse4.1"))) void fetch(float* to, const char* from, size_t bytes) {
  size_t i = 0;
  if (!(reinterpret_cast<uintptr_t>(from) & 15))
    for (; i + 16 <= bytes; i += 16)
      _mm_storeu_si128(reinterpret_cast<__m128i*>(reinterpret_cast<char*>(to) + i),
                       _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<char*>(from) + i)));
  memcpy(reinterpret_cast<char*>(to) + i, from + i, bytes - i);
}
struct Block {
  Constants at;
  char* memory{};
  std::vector<float> now, original;  // as it lies there, and as the game wrote it
  camera::View view{};
  camera::Main camera;  // of a main view's own block
};
using camera::apart;
// The search's own tolerance: a camera it can tell apart from the last one has to be looked for.
bool same_place(const camera::Vec& a, const camera::Vec& b) { return apart(a, b) < camera::slack(a); }
bool same_view(const camera::Vec& eye, const camera::Vec& right, const camera::Vec& other_eye, const camera::Vec& other_right) {
  return same_place(eye, other_eye) && apart(right, other_right) < camera::same_axis;
}
struct Mapping {  // for the length of one submission
  std::map<Resource*, char*> open;
  char* of(UINT64 va, UINT64& left) {
    UINT64 offset{};
    auto* r = buffer_of(va, offset);
    if (!r || !r->cpu || r->heap == D3D12_HEAP_TYPE_READBACK || !r->live) return nullptr;
    auto [i, fresh] = open.try_emplace(r, nullptr);
    if (fresh) {
      void* data{};
      if (SUCCEEDED(r->object->Map(0, nullptr, &data))) i->second = static_cast<char*>(data);
    }
    left = r->desc.Width - offset;
    return i->second ? i->second + offset : nullptr;
  }
  ~Mapping() {
    for (auto& [r, data] : open)
      if (data) r->object->Unmap(0, nullptr);
  }
};
void collect(const Use& use, std::unordered_set<UINT64>& done, std::vector<Constants>& out) {
  auto add = [&](UINT64 va, UINT size, UINT base, UINT space) {
    if (va && done.insert(va).second) out.push_back({va, size, base, space});
  };
  if (use.param->type == D3D12_ROOT_PARAMETER_TYPE_CBV) return add(use.value, 0, use.param->base, use.param->space);
  UINT base{};
  auto* heap = heap_at({use.value}, base);
  if (!heap) return;
  for (const auto& range : use.param->ranges) {
    if (range.type != D3D12_DESCRIPTOR_RANGE_TYPE_CBV || range.offset == UINT_MAX) continue;
    for (UINT i = 0; i < std::min(range.count, 64u) && UINT64(base) + range.offset + i < heap->desc.NumDescriptors; ++i)
      if (const auto& v = heap->views[base + range.offset + i]; v.kind == 'b') add(v.va, v.size, range.base + i, range.space);
  }
}
std::string slot_name(const Constants& c) { return format("b%u/%u/%u", c.base, c.space, c.size); }

void submit(ID3D12CommandQueue*, UINT count, ID3D12CommandList* const* lists) {
  std::lock_guard guard(g_lock);
  if (!g_settings.distance && g_moved.empty()) return;
  Inside inside;
  LARGE_INTEGER t0, t1;
  QueryPerformanceCounter(&t0);
  // Each block once per submission. Seeing one again later changes nothing, and its memory may have been reused.
  std::vector<Constants> wanted;
  std::unordered_set<UINT64> done;
  {
    struct Hash {
      size_t operator()(const Use& u) const { return size_t(u.value * 0x9e3779b97f4a7c15ull ^ reinterpret_cast<uintptr_t>(u.param)); }
    };
    std::unordered_set<Use, Hash> seen;
    for (UINT i = 0; i < count; ++i) {
      std::shared_lock hold(g_lists_lock);
      auto l = g_lists.find(lists[i]);
      if (l == g_lists.end()) continue;
      for (const auto& use : l->second->uses)
        if (seen.insert(use).second) collect(use, done, wanted);
    }
  }
  Mapping mapping;
  std::vector<Block> blocks;
  blocks.reserve(wanted.size());
  for (const auto& c : wanted) {
    UINT64 left{};
    Block b{c};
    b.memory = mapping.of(c.va, left);
    // A root constant buffer has no size: 4 KB, cut at the end of its buffer.
    const size_t bytes = size_t(std::min<UINT64>({c.size ? c.size : 4096u, 65536u, left})) & ~size_t(15);
    if (!b.memory || bytes < 16) {
      ++g_total.unreadable;
      continue;
    }
    b.now.resize(bytes / 4);
    fetch(b.now.data(), b.memory, bytes);
    g_total.bytes += bytes;
    b.original = b.now;
    // Rows the game hasn't written since they were moved: start again from what the game wrote. Blocks can overlap,
    // since a root constant buffer's length isn't known.
    for (auto m = g_moved.lower_bound(c.va > longest ? c.va - longest : 0); m != g_moved.end() && m->first < c.va + bytes; ++m)
      for (const auto& row : m->second.rows) {
        const UINT64 at = m->first + row.at * 4;
        if (at < c.va || at + 16 > c.va + bytes || (at - c.va) % 16) continue;
        const size_t i = size_t(at - c.va) / 4;
        if (!memcmp(&b.now[i], row.after, 16)) memcpy(&b.original[i], row.before, 16);
      }
    if (c.base == camera::layout.base && c.space == camera::layout.space) {
      const auto& found = b.camera;
      b.view = camera::read(b.original.data(), b.original.size(), b.camera);
      if (b.view == camera::View::main) {
        if (!g_main_fresh || (!same_view(found.eye, found.right, g_main.eye, g_main.right) &&
                              same_view(found.eye_before, found.right_before, g_main.eye, g_main.right))) {
          // The frame's camera, or already the next frame's: a game may submit that before it presents this one.
          g_main = found, g_main_fresh = true;
          camera::Vec eye{}, right{};
          g_streamline_agrees |= streamline::camera(eye.data(), right.data()) && same_place(eye, found.eye);
        } else if (!same_place(found.eye, g_main.eye) && !same_place(found.eye, g_main.eye_before)) {
          b.view = camera::View::other, ++g_total.strays;  // a second view with the same lens
        }
      } else if (b.view == camera::View::other) {
        ++g_total.others;
      }
    }
    blocks.push_back(std::move(b));
  }
  // Lists can be submitted before the main view's block is seen. The game tells Streamline the same camera earlier, so
  // look for that one and the last one seen. Without it only the last one is left: right while the camera stands still.
  camera::Main main = g_main;
  camera::Vec eye{}, right{};
  const bool told = g_main.known && g_streamline_agrees && streamline::camera(eye.data(), right.data());
  if (told && !same_view(eye, right, g_main.eye, g_main.right)) main = {eye, right, g_main.eye, g_main.right, true};
  if (!g_main_fresh) g_total.early += unsigned(blocks.size()), g_total.blind += told ? 0 : unsigned(blocks.size());
  for (auto& b : blocks) {
    auto next = b.original;
    std::vector<camera::Field> fields;
    // A shadow map is the same for every eye, and so is all the data in its own camera's block.
    if (g_settings.distance && b.view != camera::View::other && !listed(g_settings.skip, b.at) &&
        (g_settings.only.empty() || listed(g_settings.only, b.at)))
      fields = camera::find(next.data(), next.size(), b.view == camera::View::main ? b.camera : main);
    camera::move(next.data(), fields, b.view == camera::View::main ? b.camera : main, g_settings.distance);
    if (g_report_in || g_settings.distance) {
      auto& t = g_tally[slot_name(b.at)];
      ++t.blocks;
      if (!fields.empty()) ++t.moved, t.fields = camera::describe(fields);
    }
    Moved moved{{}, g_frame};
    for (size_t i = 0; i + 4 <= next.size(); i += 4) {
      // Memory the game leaves alone changes here while an earlier frame may still read it: once per new distance.
      if (memcmp(&next[i], &b.now[i], 16)) memcpy(b.memory + i * 4, &next[i], 16);
      if (!memcmp(&next[i], &b.original[i], 16)) continue;
      auto& row = moved.rows.emplace_back();
      row.at = UINT(i);
      memcpy(row.before, &b.original[i], 16), memcpy(row.after, &next[i], 16);
    }
    // The same address bound with a longer block earlier: its later rows still have to be put back one day.
    if (auto m = g_moved.find(b.at.va); m != g_moved.end())
      for (const auto& row : m->second.rows)
        if (row.at >= next.size()) moved.rows.push_back(row);
    if (moved.rows.empty())
      g_moved.erase(b.at.va);
    else
      g_moved[b.at.va] = std::move(moved);
  }
  QueryPerformanceCounter(&t1);
  g_total.ticks += UINT64(t1.QuadPart - t0.QuadPart);
}

void report() {
  LARGE_INTEGER hz;
  QueryPerformanceFrequency(&hz);
  const double n = std::max(g_total.frames, 1u);
  out::line("shift: distance %.4f, %u frames, per frame %.0f KB read, %.2f ms, %.1f blocks not readable, %.1f before the "
            "camera (%.1f of them with last frame's), %.1f of other views, %.1f of a second main view",
            g_settings.distance, g_total.frames, double(g_total.bytes) / 1024 / n,
            double(g_total.ticks) * 1000 / double(hz.QuadPart) / n, g_total.unreadable / n, g_total.early / n, g_total.blind / n,
            g_total.others / n, g_total.strays / n);
  out::line("shift: camera at %.4f %.4f %.4f, right %.5f %.5f %.5f%s", g_main.eye[0], g_main.eye[1], g_main.eye[2],
            g_main.right[0], g_main.right[1], g_main.right[2], g_main.known ? "" : " (never seen)");
  for (const auto& [slot, t] : g_tally)
    if (t.moved)
      out::line("shift: %s moved %.1f of %.1f blocks: %s", slot.c_str(), t.moved / n, t.blocks / n, t.fields.c_str());
  std::string rest;
  for (const auto& [slot, t] : g_tally)
    if (!t.moved) rest += " " + slot + format("x%.0f", t.blocks / n);
  if (!rest.empty()) out::line("shift: nothing of the camera in%s", rest.c_str());
  g_tally.clear();
  g_total = {};
}
// Puts back what no list has read for a while, unless the game has written there since.
void retire() {
  Inside inside;
  Mapping mapping;
  for (auto m = g_moved.begin(); m != g_moved.end();) {
    if (m->second.frame + 64 > g_frame) {
      ++m;
      continue;
    }
    for (const auto& row : m->second.rows) {
      UINT64 left{};
      float now[4];
      auto* memory = mapping.of(m->first + row.at * 4, left);
      if (!memory || left < 16) continue;
      fetch(now, memory, 16);
      if (!memcmp(now, row.after, 16)) memcpy(memory, row.before, 16);
    }
    m = g_moved.erase(m);
  }
}
void present() {
  std::lock_guard guard(g_lock);
  ++g_frame;
  if (g_settings.distance) ++g_total.frames;
  if (g_report_in && !--g_report_in) report();
  g_main_fresh = false;
  if (g_frame % 8 == 0) retire();
  if (g_frame % 30 == 0) {
    if (auto s = settings(); !(s == g_settings)) {
      if (g_total.frames) report();
      g_settings = std::move(s);
      g_tally.clear();
      g_total = {};
      if (g_settings.distance) g_report_in = 60;
      out::line("shift: distance is now %.4f m, only %zu slots, skipping %zu", g_settings.distance, g_settings.only.size(),
                g_settings.skip.size());
    }
  }
}
constexpr Follower follower{begin, root, bind, submit, present};
}  // namespace

void attach() {
  const bool on = _wtoi(text(L"enabled").c_str()) != 0;
  out::line("shift: built in, %s", on ? "on" : "off");
  if (!on) return;
  g_settings = settings();
  if (g_settings.distance) g_report_in = 60;
  out::line("shift: distance %.4f m", g_settings.distance);
  g_follower = &follower;
}
}  // namespace anvil12::shift

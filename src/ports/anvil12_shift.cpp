// Each draw's and dispatch's pipeline says which rows of which constant blocks its shaders take for the camera
// (anvil12_rows.h). Just before a list goes to the GPU, the main camera is read from b0/space1, and what is tied to its
// position in those rows is moved along its right axis, in the game's own upload memory. Nothing in the game's
// executable is touched.
#include "ports/anvil12_shift.h"

#include <smmintrin.h>

#include <algorithm>
#include <bit>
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
#include "ports/anvil12_rows.h"
#include "ports/anvil12_steps.h"
#include "ports/anvil12_state.h"
#include "ports/anvil12_streamline.h"

namespace anvil12::shift {
namespace {
// ---------------------------------------------------------------- what a list's draws and dispatches read
struct Use {
  const Param* param;  // of a root signature's record, which is never freed
  UINT64 value;        // a table's GPU handle or a root constant buffer's address
  const rows::Rule* rule;
  bool operator==(const Use&) const = default;
};
struct Hash {
  size_t operator()(const Use& u) const {
    return size_t((u.value ^ reinterpret_cast<uintptr_t>(u.param)) * 0x9e3779b97f4a7c15ull ^ reinterpret_cast<uintptr_t>(u.rule));
  }
};
struct List {
  struct Stage {
    Root* root{};
    std::vector<UINT64> values;  // by root parameter
  } stage[2];                    // graphics, compute: each keeps its own bindings
  const std::vector<const rows::Rule*>* rules{};  // of the pipeline that is set
  bool compute{}, changed{};
  std::unordered_set<Use, Hash> uses;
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
  for (auto& s : l.stage) s.root = nullptr, s.values.clear();
  l.rules = nullptr;
  l.uses.clear();
}
void pipeline(ID3D12CommandList* list, Pipeline* p) {
  auto& l = list_of(list);
  l.rules = &rows::of(p);
  l.compute = p && p->text.find(" cs=") != std::string::npos;
  l.changed = true;
}
void root(ID3D12CommandList* list, bool compute, Root* r) {
  auto& s = list_of(list).stage[compute];
  if (r == s.root) return;  // setting the same one again keeps the bindings
  s.root = r;
  s.values.assign(r ? r->params.size() : 0, 0);
}
void bind(ID3D12CommandList* list, bool compute, UINT index, UINT64 value) {
  auto& l = list_of(list);
  auto& values = l.stage[compute].values;
  if (index >= values.size() || values[index] == value) return;
  values[index] = value;
  l.changed = true;
}
bool holds(const Param& p, UINT space) {  // register b0 of this space
  if (p.type == D3D12_ROOT_PARAMETER_TYPE_CBV) return !p.base && p.space == space;
  return p.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE && std::any_of(p.ranges.begin(), p.ranges.end(), [&](const Range& r) {
    return r.type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV && !r.base && r.space == space && r.count && r.offset != UINT_MAX;
  });
}
void work(ID3D12CommandList* list) {
  auto& l = list_of(list);
  if (!l.changed) return;
  l.changed = false;
  const auto& s = l.stage[l.compute];
  if (!l.rules || !s.root) return;
  for (const auto* rule : *l.rules)
    for (size_t i = 0; i < s.values.size(); ++i)
      if (s.values[i] && holds(s.root->params[i], rule->space)) l.uses.insert({&s.root->params[i], s.values[i], rule});
}

// ---------------------------------------------------------------- settings
struct Settings {
  double distance{};  // metres to the camera's right
  std::vector<std::string> groups;  // of rules
  bool operator==(const Settings&) const = default;
  bool on(const rows::Rule& r) const { return std::find(groups.begin(), groups.end(), r.group) != groups.end(); }
  std::string names() const {
    std::string text;
    for (const auto& g : groups) text += (text.empty() ? "" : ",") + g;
    return text;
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
Settings settings() {
  Settings s;
  s.distance = wcstod(text(L"distance").c_str(), nullptr);
  if (!(std::abs(s.distance) <= 10)) s.distance = 0;
  auto names = text(L"groups");
  if (names.empty()) names = L"main";
  std::string name;
  for (const wchar_t c : names + L",") {
    if (c > L' ' && c < 127 && c != L',') name += char(c);
    if (c != L',' || name.empty()) continue;
    s.groups.push_back(name);
    name.clear();
  }
  return s;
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
  std::string fields, left;  // of the latest block that had some: moved, and found in rows that aren't listed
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
  unsigned unreadable, early, blind, others, strays, layouts, raced, implausible, frames;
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
// Only the numbers that change, never the whole row: the fourth may be a count that belongs to the game.
void put(char* to, const float* from, const float* there) {
  for (int i = 0; i < 4; ++i)
    if (memcmp(from + i, there + i, 4)) memcpy(to + i * 4, from + i, 4);
}
struct Block {
  Constants at;  // size: how much of it is read here
  std::vector<const rows::Rule*> rules;
  ID3D12CommandList* list{};  // the first one that reads it
  char* memory{};
  std::vector<float> now, original;  // as it lies there, and as the game wrote it
  camera::View view{};
  camera::Main camera;  // of a main view's own block
  // Which rule let the row at this float move; nullptr if it is only put back.
  const rows::Rule* rule_of(const Settings& s, const std::vector<camera::Field>& fields, UINT at) const {
    for (const auto& f : fields)
      if (at >= f.at && at < f.at + f.vectors * 4u)
        for (const auto* r : rules)
          if (s.on(*r) && r->allows(f.at / 4)) return r;
    return nullptr;
  }
  void sort(const Settings& s, const camera::Field& f, std::vector<camera::Field>& move, std::vector<camera::Field>& stay) const {
    std::vector<const rows::Rule*> on;
    std::copy_if(rules.begin(), rules.end(), std::back_inserter(on), [&](const auto* r) { return s.on(*r); });
    rows::sort(on, f, move, stay);
  }
};
using camera::apart;
// The search's own tolerance: a camera it can tell apart from the last one has to be looked for.
bool same_place(const camera::Vec& a, const camera::Vec& b) { return apart(a, b) < camera::slack(a); }
bool same_view(const camera::Vec& eye, const camera::Vec& right, const camera::Vec& other_eye, const camera::Vec& other_right) {
  return same_place(eye, other_eye) && apart(right, other_right) < camera::same_axis;
}
// The buffers whose rows are moved. Held from a submission that reads them, when the game must still own them, until
// nothing of ours is left in them: vkd3d frees a buffer's memory before anything can tell us that the game let it go.
struct Held {
  ComPtr<ID3D12Resource> object;
  char* memory{};
  unsigned long long used{};
};
auto& g_held = *new std::map<Resource*, Held>;  // g_lock. Never destroyed: the GPU can outlast this DLL at the process's end
char* reach(UINT64 va, UINT64& left, bool submitted) {
  UINT64 offset{};
  auto* r = buffer_of(va, offset);
  if (!r || !r->cpu || r->heap == D3D12_HEAP_TYPE_READBACK || !r->live) return nullptr;
  auto i = g_held.find(r);
  if (i == g_held.end()) {
    if (!submitted) return nullptr;
    i = g_held.try_emplace(r).first;
    void* data{};
    i->second.object = r->object;
    if (SUCCEEDED(r->object->Map(0, nullptr, &data))) i->second.memory = static_cast<char*>(data);
    ACO_LOG("shift: holds R%u, %llu bytes", r->id, (unsigned long long)r->desc.Width);
  }
  if (submitted) i->second.used = g_frame;
  left = r->desc.Width - offset;
  return i->second.memory ? i->second.memory + offset : nullptr;
}
void let_go() {
  for (auto i = g_held.begin(); i != g_held.end();) {
    auto* r = i->first;
    const auto row = g_moved.lower_bound(r->va > longest ? r->va - longest : 0);
    if (i->second.used + 64 > g_frame || (row != g_moved.end() && row->first < r->va + r->desc.Width)) {
      ++i;
      continue;
    }
    ACO_LOG("shift: lets go of R%u", r->id);
    if (i->second.memory) i->second.object->Unmap(0, nullptr);
    i = g_held.erase(i);
  }
}
// Where the block lies that this parameter gives for the rule's slot; size 0 if it is a root constant buffer.
Constants block_of(const Use& use) {
  const UINT space = use.rule->space;
  if (use.param->type == D3D12_ROOT_PARAMETER_TYPE_CBV) return {use.value, 0, 0, space};
  UINT base{};
  if (auto* heap = heap_at({use.value}, base))
    for (const auto& r : use.param->ranges)
      if (r.type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV && !r.base && r.space == space && r.offset != UINT_MAX &&
          UINT64(base) + r.offset < heap->desc.NumDescriptors)
        if (const auto& v = heap->views[base + r.offset]; v.kind == 'b') return {v.va, v.size, 0, space};
  return {};
}
std::string slot_name(const rows::Rule& r) {
  return r.group + format(" b0/%u/%u ", r.space, r.size) + r.name;
}

void submit(ID3D12CommandQueue*, UINT count, ID3D12CommandList* const* lists) {
  std::lock_guard guard(g_lock);
  if (!g_settings.distance && g_moved.empty()) return;
  Inside inside;
  LARGE_INTEGER t0, t1;
  QueryPerformanceCounter(&t0);
  // Each block once per submission. Seeing one again later changes nothing, and its memory may have been reused.
  std::vector<Block> wanted;
  std::unordered_map<UINT64, size_t> known;
  {
    std::unordered_set<Use, Hash> seen;
    for (UINT i = 0; i < count; ++i) {
      std::shared_lock hold(g_lists_lock);
      auto l = g_lists.find(lists[i]);
      if (l == g_lists.end()) continue;
      for (const auto& use : l->second->uses) {
        if (!seen.insert(use).second) continue;
        auto c = block_of(use);
        if (!c.va) continue;
        if (!use.rule->fits(c.size)) {
          ++g_total.layouts;
          continue;
        }
        // No further than the shader's own rows: what follows them can be anything.
        c.size = use.rule->size & ~15u;
        auto [at, fresh] = known.try_emplace(c.va, wanted.size());
        if (fresh) wanted.push_back({c}), wanted.back().list = lists[i];
        auto& block = wanted[at->second];
        block.at.size = std::max(block.at.size, c.size);
        if (std::find(block.rules.begin(), block.rules.end(), use.rule) == block.rules.end()) block.rules.push_back(use.rule);
      }
    }
  }
  std::vector<Block> blocks;
  blocks.reserve(wanted.size());
  for (auto& b : wanted) {
    const auto& c = b.at;
    UINT64 left{};
    auto moved = g_moved.lower_bound(c.va > longest ? c.va - longest : 0);
    if (c.space != camera::layout.space && std::none_of(b.rules.begin(), b.rules.end(), [](const auto* r) { return g_settings.on(*r); }) &&
        (moved == g_moved.end() || moved->first >= c.va + c.size))
      continue;  // nothing to move here, nor to put back
    b.memory = reach(c.va, left, true);
    const size_t bytes = size_t(std::min<UINT64>(c.size, left)) & ~size_t(15);
    if (!b.memory || bytes < 16) {
      ++g_total.unreadable;
      continue;
    }
    b.now.resize(bytes / 4);
    fetch(b.now.data(), b.memory, bytes);
    g_total.bytes += bytes;
    b.original = b.now;
    // Rows the game hasn't written since they were moved: start again from what the game wrote. Blocks can overlap.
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
    std::vector<camera::Field> stay;
    if (g_settings.distance && b.view != camera::View::other &&
        std::any_of(b.rules.begin(), b.rules.end(), [](const auto* r) { return g_settings.on(*r); }))
      for (const auto& f : camera::find(next.data(), next.size(), b.view == camera::View::main ? b.camera : main))
        b.sort(g_settings, f, fields, stay);
    camera::move(next.data(), fields, b.view == camera::View::main ? b.camera : main, g_settings.distance);
    // Nothing is copied from another block, and only coordinates are changed. A value that can't be one means this isn't the block
    // that the shader's rows describe: it stays as the game wrote it.
    for (size_t i = 0; i < next.size(); ++i) {
      if (!memcmp(&next[i], &b.original[i], 4) || camera::plausible(b.original[i], next[i], g_settings.distance)) continue;
      static unsigned logged;
      const auto* rule = b.rule_of(g_settings, fields, UINT(i & ~size_t(3)));
      if (logged++ < 32)
        ACO_LOG("shift: left a block alone: row %u.%c would go from %g (0x%08x) to %g. Shader %s %s", UINT(i / 4), "xyzw"[i % 4], b.original[i],
                std::bit_cast<UINT>(b.original[i]), next[i], rule ? rule->digest.c_str() : "?", rule ? rule->name.c_str() : "?");
      ++g_total.implausible;
      next = b.original, fields.clear();
      break;
    }
    if (g_report_in)
      for (const auto* rule : b.rules) {
        if (!g_settings.on(*rule)) continue;
        auto& t = g_tally[slot_name(*rule)];
        ++t.blocks;
        if (!fields.empty()) ++t.moved, t.fields = camera::describe(fields);
        if (!stay.empty()) t.left = camera::describe(stay);
      }
    Moved moved{{}, g_frame};
    float again[16];  // the 64 bytes around the row, read a second time
    size_t line = SIZE_MAX;
    for (size_t i = 0; i + 4 <= next.size(); i += 4) {
      // Memory the game leaves alone changes here while an earlier frame may still read it: once per new distance.
      if (memcmp(&next[i], &b.now[i], 16)) {
        // Between the first look and now the game must not have written here. If it has, what it wrote stays.
        if (line == SIZE_MAX) _mm_mfence();  // or a streaming load may give the first look's data
        if (line != i / 16) {
          line = i / 16;
          fetch(again, b.memory + line * 64, std::min<size_t>(64, (next.size() - line * 16) * 4));
        }
        if (memcmp(&again[i % 16], &b.now[i], 16)) {
          ++g_total.raced;
          continue;
        }
        if (steps::g_on) steps::wrote(b.rule_of(g_settings, fields, UINT(i)), b.at.va, UINT(i / 4), b.list, &b.now[i], &next[i]);
        put(b.memory + i * 4, &next[i], &b.now[i]);
      }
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
            "camera (%.1f of them with last frame's), %.1f of other views, %.1f of a second main view, %.1f of another layout; %u rows the game wrote meanwhile, %u blocks with a value that is no coordinate",
            g_settings.distance, g_total.frames, double(g_total.bytes) / 1024 / n,
            double(g_total.ticks) * 1000 / double(hz.QuadPart) / n, g_total.unreadable / n, g_total.early / n, g_total.blind / n,
            g_total.others / n, g_total.strays / n, g_total.layouts / n, g_total.raced, g_total.implausible);
  out::line("shift: camera at %.4f %.4f %.4f, right %.5f %.5f %.5f%s", g_main.eye[0], g_main.eye[1], g_main.eye[2],
            g_main.right[0], g_main.right[1], g_main.right[2], g_main.known ? "" : " (never seen)");
  for (const auto& [slot, t] : g_tally) {
    if (t.moved || !t.left.empty())
      out::line("shift: %s: moved %.1f of %.1f blocks: %s%s%s", slot.c_str(), t.moved / n, t.blocks / n, t.fields.c_str(),
                t.left.empty() ? "" : ", not listed and left: ", t.left.c_str());
    else
      out::line("shift: %s: nothing of the camera in %.1f blocks", slot.c_str(), t.blocks / n);
  }
  g_tally.clear();
  g_total = {};
}
// Puts back what no list has read for a while, unless the game has written there since.
void retire() {
  Inside inside;
  for (auto m = g_moved.begin(); m != g_moved.end();) {
    if (m->second.frame + 64 > g_frame) {
      ++m;
      continue;
    }
    for (const auto& row : m->second.rows) {
      UINT64 left{};
      float now[4];
      auto* memory = reach(m->first + row.at * 4, left, false);
      if (!memory || left < 16) continue;
      fetch(now, memory, 16);
      if (!memcmp(now, row.after, 16)) put(memory, row.before, now);
    }
    m = g_moved.erase(m);
  }
  let_go();
}
// The time between presents after a change, straight to disk: the last line before a hang says how far it got. If the game gets
// much slower than it was, the move is taken back.
struct {
  LONGLONG last{};
  double usual{};  // ms, a running average while nothing changes
  unsigned since{1000}, slow{};
} g_pace;
void pace() {
  LARGE_INTEGER now, hz;
  QueryPerformanceCounter(&now), QueryPerformanceFrequency(&hz);
  const double ms = g_pace.last ? double(now.QuadPart - g_pace.last) * 1000 / double(hz.QuadPart) : 0;
  g_pace.last = now.QuadPart;
  if (!ms) return;
  if (++g_pace.since > 600) {
    g_pace.usual = g_pace.usual ? g_pace.usual * .98 + ms * .02 : ms;
    return;
  }
  const auto n = g_pace.since;
  if (n <= 10 || n == 20 || n == 40 || n == 80 || n == 160 || n == 320 || n == 600) ACO_LOG("shift: present %u after the change, %.1f ms", n, ms);
  g_pace.slow = g_pace.usual && ms > std::max(100., 3 * g_pace.usual) ? g_pace.slow + 1 : 0;
  if (g_pace.slow < 3 || !g_settings.distance) return;
  ACO_LOG("shift: three presents in a row over 100 ms and three times the usual %.1f ms: back to 0", g_pace.usual);
  g_settings.distance = 0, g_pace.since = 0, g_pace.slow = 0;
}
void announce(const Settings& s) {
  for (const auto& g : s.groups)
    if (!rows::has_group(g)) ACO_LOG("shift: no rule has the group %s", g.c_str());
}
void present() {
  std::lock_guard guard(g_lock);
  if (!g_frame++) announce(g_settings);
  pace();
  if (g_settings.distance) ++g_total.frames;
  if (g_report_in && !--g_report_in) report();
  g_main_fresh = false;
  if (g_frame % 8 == 0) retire();
  if (g_frame % 30 == 0) {
    static Settings asked = g_settings;
    // After a stop, only another setting starts it again.
    if (auto s = settings(); !(s == asked)) {
      asked = s;
      if (g_total.frames) report();
      ACO_LOG("shift: distance is now %.4f m, groups %s (usually %.1f ms a present)", s.distance, s.names().c_str(), g_pace.usual);
      announce(s);
      g_settings = std::move(s);
      g_tally.clear();
      g_total = {};
      if (g_settings.distance) g_report_in = 60;
      g_pace.since = g_pace.slow = 0;
    }
  }
}
constexpr Follower follower{begin, root, bind, submit, present, pipeline, work};
}  // namespace

void attach() {
  const bool on = _wtoi(text(L"enabled").c_str()) != 0;
  out::line("shift: built in, %s", on ? "on" : "off");
  if (!on) return;
  g_settings = settings();
  if (g_settings.distance) g_report_in = 60;
  out::line("shift: distance %.4f m, groups %s", g_settings.distance, g_settings.names().c_str());
  g_follower = &follower;
}
}  // namespace anvil12::shift

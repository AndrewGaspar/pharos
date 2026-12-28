// A measurement runs in cycles of three phases with the same picture: a stamp at both ends of every list, stamps
// between the passes as well, and none at all. The three frame times and the two GPU times give the price of
// the stamps themselves. A stamp is written when everything before it has finished, so the time between two
// is what the work between them added; work that overlaps is counted once, for the earlier pass.
#include "ports/anvil12_times.h"

#include <x86intrin.h>

#include <algorithm>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/hook.h"
#include "core/log.h"
#include "ports/anvil12_hook.h"
#include "ports/anvil12_out.h"
#include "ports/anvil12_streamline.h"

namespace anvil12::times {
bool g_on{};
std::atomic<int> g_phase{};
namespace {
using L = ID3D12GraphicsCommandList;
using Q = ID3D12CommandQueue;
enum Phase { off, ends, all };
constexpr UINT block_size = 32, blocks = 2048;  // stamps in a list's block; 64K in all, for the frames in flight
constexpr unsigned warm = 8;                    // presents left out after a change of phase: lists span it
const GUID list_key = {0x2f0c5d1e, 0x7a43, 0x4b1c, {0x9a, 0x35, 0x61, 0x0e, 0xd2, 0x8b, 0x47, 0xf3}};

// What a stretch between two stamps held: a compute pipeline, or one of the kinds that share a line.
const Pipeline kinds[] = {{0, "draws"}, {0, "copies, clears and resolves"}, {0, "acceleration structures"},
                          {0, "Streamline"}, {0, "after Streamline"}, {0, "before a list's first work"}, {0, "unknown pipeline"}};
const Pipeline *const draws = &kinds[0], *const copies = &kinds[1], *const structures = &kinds[2],
                     *const evaluate = &kinds[3], *const rest = &kinds[4], *const start = &kinds[5], *const unknown = &kinds[6];

struct List {
  int phase{};
  bool finished{};
  const Pipeline *pipeline{}, *last{}, *targets = draws;
  bool compute{};
  std::vector<const Pipeline*> what;  // one for each stamp: what follows it. The last one has nothing
  std::vector<UINT> held;             // its blocks
  UINT64 ticks{};                     // our own time on the recording thread
  void clear() { finished = false, pipeline = last = nullptr, targets = draws, compute = false, what.clear(), held.clear(), ticks = 0; }
};
struct Clock {
  ComPtr<ID3D12Fence> fence;
  UINT64 value{}, frequency{};
};
struct Pending {
  Clock* clock;
  UINT64 value;
  unsigned cycle;
  int phase;  // off: only its blocks are given back
  std::vector<const Pipeline*> what;
  std::vector<UINT> held;
};
struct Sum {
  unsigned stretches{};
  double ms{};
};
struct Measured {  // one phase of a cycle
  unsigned presents{}, lists{}, stamps{}, backwards{};
  unsigned long long frames{};  // that the game told Streamline about
  double ms{}, gpu{}, cpu{};    // wall time, time in lists, our own time
};

std::shared_mutex g_lists_lock;
std::unordered_map<ID3D12CommandList*, std::unique_ptr<List>> g_lists;
// All below: g_lock. Held for a moment once a list, not once a stamp (a block lasts 32).
std::mutex g_lock;
ID3D12Device* g_owner{};  // the first device that records; kept
// Never destroyed: at the process's end lists with our stamps can still be running.
auto& g_heap = *new ComPtr<ID3D12QueryHeap>;
auto& g_results = *new ComPtr<ID3D12Resource>;
const UINT64* g_values{};
std::vector<UINT> g_free;
auto& g_clocks = *new std::map<Q*, Clock>;
std::deque<Pending> g_pending;
std::map<const Pipeline*, Sum> g_sums;
Measured g_measured[3];
unsigned g_cycle{}, g_cycles_left{}, g_presents{}, g_length{120}, g_since{}, g_files{};
unsigned g_none_left{}, g_twice{}, g_late{};
LARGE_INTEGER g_from{};
unsigned long long g_frames_from{};
UINT64 g_present_ticks{};
double g_tick_ms{};

struct Cost {  // of our own calls
  UINT64& sum;
  UINT64 from = __rdtsc();
  explicit Cost(UINT64& s) : sum(s) {}
  ~Cost() { sum += __rdtsc() - from; }
};

List* list_of(ID3D12CommandList* list, bool make) {
  thread_local ID3D12CommandList* last{};
  thread_local List* found{};
  if (list == last && found) return found;
  {
    std::shared_lock guard(g_lists_lock);
    if (auto i = g_lists.find(list); i != g_lists.end()) return last = list, found = i->second.get();
  }
  if (!make) {
    // Streamline may be handed its own wrapper of a list; what is attached to the list shows through.
    List* record{};
    UINT size = sizeof(record);
    return SUCCEEDED(list->GetPrivateData(list_key, &size, &record)) && size == sizeof(record) ? record : nullptr;
  }
  std::unique_lock guard(g_lists_lock);
  auto& entry = g_lists[list];
  if (!entry) entry = std::make_unique<List>();
  return last = list, found = entry.get();
}
// The same device made the heap and the list; false also when there is no memory for it.
bool ready(ID3D12CommandList* list) {
  ComPtr<ID3D12Device> device;
  if (FAILED(list->GetDevice(IID_PPV_ARGS(&device)))) return false;
  if (g_owner) return device.Get() == g_owner && g_values;
  g_owner = device.Get();
  g_owner->AddRef();
  D3D12_QUERY_HEAP_DESC heap{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, blocks * block_size};
  D3D12_HEAP_PROPERTIES memory{D3D12_HEAP_TYPE_READBACK};
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, desc.Width = blocks * block_size * sizeof(UINT64);
  desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1, desc.SampleDesc.Count = 1;
  desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  void* values{};
  if (FAILED(device->CreateQueryHeap(&heap, IID_PPV_ARGS(&g_heap))) ||
      FAILED(device->CreateCommittedResource(&memory, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&g_results))) ||
      FAILED(g_results->Map(0, nullptr, &values))) {
    out::line("times: no query heap or no memory for it, nothing is measured");
    return false;
  }
  g_values = static_cast<const UINT64*>(values);
  for (UINT i = blocks; i--;) g_free.push_back(i);
  return true;
}
// `what` is what comes next.
void stamp(ID3D12CommandList* list, List& l, const Pipeline* what) {
  const UINT at = UINT(l.what.size()) % block_size;
  if (!at) {
    std::lock_guard guard(g_lock);
    if (g_free.empty()) {
      ++g_none_left;
      return;
    }
    l.held.push_back(g_free.back());
    g_free.pop_back();
  }
  auto* native = static_cast<L*>(list);
  native->EndQuery(g_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, l.held.back() * block_size + at);
  l.what.push_back(what);
}
void give_back(std::vector<UINT>& held) {  // g_lock
  g_free.insert(g_free.end(), held.begin(), held.end());
  held.clear();
}

// ---------------------------------------------------------------- results
void read(const Pending& p) {
  if (p.phase == off || p.what.size() < 2) return;
  if (p.cycle != g_cycle) {
    ++g_late;
    return;
  }
  auto& m = g_measured[p.phase];
  const auto value = [&](size_t i) { return g_values[p.held[i / block_size] * block_size + i % block_size]; };
  const double ms = 1000. / double(p.clock->frequency);
  ++m.lists, m.stamps += UINT(p.what.size());
  for (size_t i = 0; i + 1 < p.what.size(); ++i) {
    const auto a = value(i), b = value(i + 1);
    if (b < a) {
      ++m.backwards;
      continue;
    }
    m.gpu += double(b - a) * ms;
    if (p.phase != all) continue;
    auto& s = g_sums[p.what[i]];
    ++s.stretches, s.ms += double(b - a) * ms;
  }
}
void report() {
  const auto& e = g_measured[ends];
  const auto& a = g_measured[all];
  const auto& o = g_measured[off];
  const auto each = [](const Measured& m) { return double(std::max(m.presents, 1u)); };
  // With frame generation a frame of the game's own spans several presents.
  const double frames = double(a.frames ? a.frames : a.presents), per = frames ? frames : 1;
  const double before = double(e.frames ? e.frames : std::max(e.presents, 1u));
  out::line("times: cycle %u, %u presents and %llu Streamline frames a phase. A present every %.3f ms without stamps, %.3f with "
            "them at the lists' ends, %.3f with all",
            g_cycle, a.presents, a.frames, o.ms / each(o), e.ms / each(e), a.ms / each(a));
  out::line("times: per frame, GPU time in lists %.3f ms with stamps at the ends, %.3f with all: the stamps between passes cost %.3f. "
            "%.1f lists, %.0f stamps",
            e.gpu / before, a.gpu / per, a.gpu / per - e.gpu / before, a.lists / per, a.stamps / per);
  out::line("times: our own time on the CPU %.3f ms a frame, over all threads; %u stamps out of order, %u late, %u without "
            "room, %u lists submitted twice",
            a.cpu / per, a.backwards + e.backwards, g_late, g_none_left, g_twice);
  std::vector<std::pair<const Pipeline*, Sum>> rows(g_sums.begin(), g_sums.end());
  std::sort(rows.begin(), rows.end(), [](auto& x, auto& y) { return x.second.ms > y.second.ms; });
  const auto dir = aco::out_dir() + L"\\probe";
  CreateDirectoryW(dir.c_str(), nullptr);
  const auto path = dir + L"\\times-" + std::to_wstring(++g_files) + L".txt";
  if (FILE* f = _wfopen(path.c_str(), L"wb")) {
    fprintf(f, "TIMES 1 cycle %u frames %.0f gpu %.4f ends-only %.4f present-off %.4f present-ends %.4f present-all %.4f\n", g_cycle,
            frames, a.gpu / per, e.gpu / before, o.ms / each(o), e.ms / each(e), a.ms / each(a));
    for (const auto& [p, s] : rows)
      fprintf(f, "TIME P%u %.4f ms %.2f stretches %s\n", p->id, s.ms / per, s.stretches / per, p->text.c_str());
    fputs("END\n", f);
    fclose(f);
  } else {
    out::line("times: can't write %ls", path.c_str());
  }
}
void enter(int phase) {  // g_lock
  g_since = 0;
  g_phase = phase;
}
void next() {  // g_lock; a phase is over
  const int phase = g_phase;
  LARGE_INTEGER now, hz;
  QueryPerformanceCounter(&now), QueryPerformanceFrequency(&hz);
  auto& m = g_measured[phase];
  m.presents = g_since - warm;
  m.frames = streamline::frames() - g_frames_from;
  m.ms = double(now.QuadPart - g_from.QuadPart) * 1000 / double(hz.QuadPart);
  if (phase == ends) return enter(all);
  if (phase == all) {
    m.cpu += double(g_present_ticks) * g_tick_ms;
    return enter(off);
  }
  report();
  for (auto& x : g_measured) x = {};
  g_sums.clear();
  g_late = g_none_left = g_twice = 0;
  ++g_cycle;
  if (--g_cycles_left) return enter(ends);
  out::line("times: done");
}
unsigned asked() {  // a file named probe-times in the run folder: how many cycles, 3 if it is empty
  static const auto path = aco::out_dir() + L"\\probe-times";
  FILE* f = _wfopen(path.c_str(), L"rb");
  if (!f) return 0;
  char text[16]{};
  fread(text, 1, sizeof(text) - 1, f);
  fclose(f);
  DeleteFileW(path.c_str());
  return *text ? unsigned(std::clamp(atoi(text), 1, 50)) : 3;
}
void calibrate() {  // the processor's counter against the clock, over the time since the DLL started
  static const UINT64 ticks = __rdtsc();
  static const LARGE_INTEGER from = [] { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t; }();
  LARGE_INTEGER now, hz;
  QueryPerformanceCounter(&now), QueryPerformanceFrequency(&hz);
  if (const UINT64 passed = __rdtsc() - ticks; now.QuadPart > from.QuadPart && passed)
    g_tick_ms = double(now.QuadPart - from.QuadPart) * 1000 / double(hz.QuadPart) / double(passed);
}
}  // namespace

void begin(ID3D12CommandList* list, ID3D12PipelineState* pipeline) {
  const auto type = list->GetType();
  if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE) return;
  auto& l = *list_of(list, true);
  if (!l.held.empty()) {  // recorded, never submitted
    std::lock_guard guard(g_lock);
    give_back(l.held);
  }
  l.clear();
  l.phase = g_phase;
  if (!l.phase) return;
  Inside inside;
  Cost cost(l.ticks);
  {
    std::lock_guard guard(g_lock);
    if (!ready(list)) {
      l.phase = off;
      return;
    }
  }
  auto* self = &l;
  list->SetPrivateData(list_key, sizeof(self), &self);
  stamp(list, l, start);
  l.last = start;
  if (pipeline) times::pipeline(static_cast<L*>(list), pipeline);
}
void pipeline(L* list, ID3D12PipelineState* state) {
  if (g_phase.load(std::memory_order_relaxed) != all) return;
  auto* l = list_of(list, false);
  if (!l || l->phase != all) return;
  Cost cost(l->ticks);
  l->pipeline = pipeline_of(state);
  l->compute = l->pipeline && l->pipeline->text.find(" cs=") != std::string::npos;
}
void targets(L* list, const std::vector<D3D12_CPU_DESCRIPTOR_HANDLE>& views) {
  if (g_phase.load(std::memory_order_relaxed) != all) return;
  auto* l = list_of(list, false);
  if (!l || l->phase != all) return;
  Cost cost(l->ticks);
  std::string text = "draws to";
  for (auto handle : views) {
    auto* v = handle.ptr ? view_at(handle) : nullptr;
    if (!v || !v->res) {
      text += " ?";
      continue;
    }
    const auto& d = v->res->desc;
    text += format(" %llux%u", d.Width, d.Height) + (d.DepthOrArraySize > 1 ? format("x%u", d.DepthOrArraySize) : "") +
            format(":f%u", UINT(d.Format)) + (v->mip ? format(":m%u", v->mip) : "");
  }
  if (views.empty()) text += " nothing";
  // By size and format, not by resource: a line stays the same from frame to frame. Never freed.
  static std::mutex lock;
  static std::map<std::string, std::unique_ptr<Pipeline>> known;
  std::lock_guard guard(lock);
  auto& entry = known[text];
  if (!entry) {
    entry = std::make_unique<Pipeline>();
    entry->text = text;
  }
  l->targets = entry.get();
}
void work(ID3D12CommandList* list, Work what) {
  if (!list || g_phase.load(std::memory_order_relaxed) != all) return;
  auto* l = list_of(list, false);
  if (!l || l->phase != all || l->finished) return;
  Inside inside;
  Cost cost(l->ticks);
  const Pipeline* next = what == Work::compute      ? (l->pipeline ? l->pipeline : unknown)
                         : what == Work::graphics   ? l->targets
                         : what == Work::copy       ? copies
                         : what == Work::structure  ? structures
                         : what == Work::streamline ? evaluate
                                                    : rest;
  if (next == l->last) return;
  stamp(list, *l, next);
  l->last = next;
}
void indirect(L* list) {
  if (g_phase.load(std::memory_order_relaxed) != all) return;
  if (auto* l = list_of(list, false)) work(list, l->compute ? Work::compute : Work::graphics);
}
void close(L* list) {
  auto* l = list_of(list, false);
  if (!l || !l->phase || l->finished || l->what.empty()) return;
  Inside inside;
  Cost cost(l->ticks);
  stamp(list, *l, nullptr);
  for (size_t i = 0; i < l->held.size(); ++i) {
    const UINT n = std::min(UINT(l->what.size() - i * block_size), block_size), at = l->held[i] * block_size;
    list->ResolveQueryData(g_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, at, n, g_results.Get(), at * sizeof(UINT64));
  }
  l->finished = true;
}
void submitted(Q* queue, UINT n, ID3D12CommandList* const* lists) {
  Inside inside;
  std::lock_guard guard(g_lock);
  Clock* clock{};
  for (UINT i = 0; i < n; ++i) {
    auto* l = list_of(lists[i], false);
    if (!l || !l->phase) continue;
    if (l->held.empty()) {
      ++g_twice;
      continue;
    }
    if (!clock) {
      clock = &g_clocks[queue];
      if (!clock->fence && (FAILED(g_owner->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&clock->fence))) ||
                            FAILED(queue->GetTimestampFrequency(&clock->frequency)) || !clock->frequency)) {
        out::line("times: no fence or no clock for a queue, stopped");
        clock->fence = nullptr;
        g_phase = off, g_cycles_left = 0;
        return;
      }
      ++clock->value;
    }
    const bool counts = l->finished && l->phase == g_phase && g_since >= warm;
    if (counts) g_measured[l->phase].cpu += double(l->ticks) * g_tick_ms;
    g_pending.push_back({clock, clock->value, g_cycle, counts ? l->phase : off, std::move(l->what), std::move(l->held)});
    l->what.clear(), l->held.clear();
  }
  // Under the lock: the values of one fence have to go up.
  if (clock) queue->Signal(clock->fence.Get(), clock->value);
}
void present() {
  Inside inside;
  std::lock_guard guard(g_lock);
  if (++g_presents % 30 == 0 && !g_cycles_left)
    if ((g_cycles_left = asked())) {
      out::line("times: measuring, %u cycles of three times %u presents. Keep the picture still", g_cycles_left, g_length);
      enter(ends);
      return;
    }
  if (!g_cycles_left && g_pending.empty()) return;
  UINT64 ticks{};
  {
    Cost cost(ticks);
    for (auto p = g_pending.begin(); p != g_pending.end();) {
      if (p->clock->fence->GetCompletedValue() < p->value) {
        ++p;
        continue;
      }
      read(*p);
      give_back(p->held);
      p = g_pending.erase(p);
    }
  }
  if (!g_cycles_left) return;
  if (g_phase == all && g_since >= warm) g_present_ticks += ticks;
  if (++g_since == warm) {
    calibrate();
    g_present_ticks = 0;
    QueryPerformanceCounter(&g_from);
    g_frames_from = streamline::frames();
  } else if (g_since == warm + g_length) {
    next();
  }
}
void attach() {
  wchar_t text[16];
  const auto file = aco::module_dir() + L"\\anvil12-probe.ini";
  GetPrivateProfileStringW(L"times", L"enabled", L"0", text, 16, file.c_str());
  g_on = _wtoi(text) != 0;
  GetPrivateProfileStringW(L"times", L"presents", L"120", text, 16, file.c_str());
  g_length = unsigned(std::clamp(_wtoi(text), 20, 2000));
  calibrate();
  out::line("times: built in, %s", g_on ? "on: waiting for a file named probe-times" : "off");
}
}  // namespace anvil12::times

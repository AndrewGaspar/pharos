#include "ports/anvil12_steps.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <ctime>
#include <deque>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

#include "core/log.h"
#include "ports/anvil12_out.h"

namespace anvil12::steps {
bool g_on{};
namespace {
using L2 = ID3D12GraphicsCommandList2;
constexpr UINT slots = 16384;      // recordings in flight; two numbers each
constexpr double stall = .5, long_stall = 3;  // seconds without a Present

// ---------------------------------------------------------------- the file (tools/lab/view-steps reads it)
struct RowNote {
  double seconds;
  UINT64 submission, block;
  UINT resource, offset, row, list;
  char group[12], digest[36], shader[64];
  float before[4], after[4];
};
struct File {
  static constexpr UINT rows = 4096, text_size = 60000;
  char magic[8];
  UINT pid, row_size;
  long long started;
  double seconds;  // of the newest change
  UINT64 frame, submission, rows_written;
  UINT text_serial, stalled;  // odd while the text changes
  char text[text_size];       // where the GPU is, at most 100 ms old
  RowNote ring[rows];
};
constexpr char magic[] = "VSTEPS01";
const GUID list_key = {0x6b1f0f52, 0x2c5e, 0x4d0a, {0x8e, 0x17, 0x3a, 0x90, 0x5b, 0xc4, 0x21, 0x7d}};
File* g_file{};

double seconds() {
  static const double tick = [] {
    LARGE_INTEGER hz;
    QueryPerformanceFrequency(&hz);
    return 1. / double(hz.QuadPart);
  }();
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return double(t.QuadPart) * tick;
}
template <size_t N>
void put(char (&to)[N], const std::string& from) {
  const size_t n = std::min(from.size(), N - 1);
  memcpy(to, from.data(), n), to[n] = 0;
}

// ---------------------------------------------------------------- what a list records
struct Step {
  const Pipeline* pipeline;  // nullptr for other work
  Work kind;
  UINT calls;
  bool marked;
};
struct List {
  L2* native{};
  UINT slot{UINT_MAX}, id{};
  bool compute{}, closed{}, inside{};  // inside: its passes are marked from here on
  const Pipeline* pipeline{};
  std::vector<Step> steps;
};
std::shared_mutex g_lists_lock;
std::unordered_map<ID3D12CommandList*, std::unique_ptr<List>> g_lists;  // kept, as in the others
List* list_of(ID3D12CommandList* list, bool make = false) {
  thread_local ID3D12CommandList* last{};
  thread_local List* found{};
  if (list == last && found) return found;
  if (!make) {
    std::shared_lock guard(g_lists_lock);
    auto i = g_lists.find(list);
    if (i != g_lists.end()) return last = list, found = i->second.get();
    guard.unlock();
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

// The two numbers per recording: begun, and everything before this step done.
struct Mark {
  UINT begun, passed;
};
std::mutex g_make;
std::atomic<volatile Mark*> g_marks{};
UINT64 g_marks_va{};
// Never destroyed: at the process's end the GPU can still be writing its marks here.
auto& g_owner = *new ComPtr<ID3D12Device>;
auto& g_memory = *new ComPtr<ID3D12Resource>;
bool g_failed{};
std::atomic<UINT> g_slot{};
bool ready(ID3D12CommandList* list) {
  if (g_marks.load(std::memory_order_acquire)) return true;
  std::lock_guard guard(g_make);
  if (g_marks.load(std::memory_order_relaxed)) return true;
  if (g_failed) return false;
  ComPtr<ID3D12Device> device;
  if (FAILED(list->GetDevice(IID_PPV_ARGS(&device)))) return false;
  const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, desc.Width = slots * sizeof(Mark);
  desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1, desc.SampleDesc.Count = 1;
  desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  void* memory{};
  if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&g_memory))) ||
      FAILED(g_memory->Map(0, nullptr, &memory))) {
    g_failed = true;
    ACO_LOG("steps: no memory for the GPU's marks: only the CPU's side is written");
    return false;
  }
  memset(memory, 0, slots * sizeof(Mark));
  g_owner = device, g_marks_va = g_memory->GetGPUVirtualAddress();
  g_marks.store(static_cast<volatile Mark*>(memory), std::memory_order_release);
  return true;
}
// Whose passes are marked: every list's, or a list's from the first pipeline on that has one of these shaders. Set once.
bool g_all{};
auto& g_around = *new std::vector<std::string>;
bool named(const Pipeline* p) {
  return p && std::any_of(g_around.begin(), g_around.end(), [&](const std::string& d) { return p->text.find(d) != std::string::npos; });
}
// The end of a list, just before Close, where vkd3d-proton records all it has gathered and ends the render pass anyway: this adds one
// write and changes nothing else (static, 8293130eb).
void mark_end(List& l) {
  const UINT number = UINT(l.steps.size() + 1);
  const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER where{g_marks_va + l.slot * sizeof(Mark) + 4, number};
  const D3D12_WRITEBUFFERIMMEDIATE_MODE mode = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
  l.native->WriteBufferImmediate(1, &where, &mode);
}
void mark(List& l, UINT number) {
  const UINT64 at = g_marks_va + l.slot * sizeof(Mark);
  const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER where[2] = {{at + 4, number}, {at, number}};
  // The one after everything before has left the pipe, the other as soon as the GPU gets here. Neither makes the GPU wait,
  // but vkd3d-proton first records the copies and acceleration structure builds it has gathered, and with query results pending it ends the
  // render pass: the commands aren't the same as without marks.
  const D3D12_WRITEBUFFERIMMEDIATE_MODE modes[2] = {D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT, D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_IN};
  l.native->WriteBufferImmediate(2, where, modes);
}

// ---------------------------------------------------------------- what was submitted
struct Run {
  UINT list, slot;
  std::vector<Step> steps;
  bool closed;
};
struct Submission {
  UINT64 number, frame;
  double seconds;
  UINT queue;
  std::vector<Run> runs;
};
std::mutex g_lock;  // the submissions; a moment per submission and present
std::deque<Submission> g_submissions;
std::atomic<UINT64> g_number{1}, g_frame{}, g_rows{};
std::atomic<double> g_beat{};
thread_local UINT64 t_submission{};  // the one this thread is handing over

const char* name(Work w) {
  switch (w) {
    case Work::compute: return "compute";
    case Work::graphics: return "draws";
    case Work::copy: return "copies, clears and resolves";
    case Work::structure: return "acceleration structures";
    case Work::streamline: return "Streamline";
    default: return "after Streamline";
  }
}
std::string text(const Run& r, UINT number) {  // steps count from 1
  if (!number || number > r.steps.size()) return number ? "the list's end" : "nothing";
  const auto& s = r.steps[number - 1];
  return format("%u: %s x%u%s%s", number, name(s.kind), s.calls, s.pipeline ? " " : "", s.pipeline ? s.pipeline->text.c_str() : "");
}
Mark mark_of(const Run& r) {
  auto* marks = g_marks.load(std::memory_order_acquire);
  return marks && r.slot < slots ? Mark{marks[r.slot].begun, marks[r.slot].passed} : Mark{UINT_MAX, UINT_MAX};
}
bool done(const Run& r) { return mark_of(r).passed > r.steps.size(); }
// One shader that tells this list from others, for [steps] around=: its first pipeline's compute, pixel or vertex shader.
std::string known_by(const Run& r) {
  for (const auto& s : r.steps)
    for (const char* stage : {" cs=", " ps=", " vs="}) {
      const auto at = s.pipeline ? s.pipeline->text.find(stage) : std::string::npos;
      if (at == std::string::npos) continue;
      const auto digest = s.pipeline->text.substr(at + 4, 32);
      if (digest.size() == 32 && digest.find_first_not_of("0123456789abcdef") == std::string::npos) return digest;
    }
  return {};
}
// Queue by queue, the oldest list that isn't done: what the GPU is at. g_lock.
std::string where() {
  std::string out;
  std::vector<UINT> queues;
  for (const auto& s : g_submissions)
    if (std::find(queues.begin(), queues.end(), s.queue) == queues.end()) queues.push_back(s.queue);
  const double now = seconds();
  for (const UINT q : queues) {
    unsigned open{}, shown{};
    for (const auto& s : g_submissions) {
      if (s.queue != q) continue;
      for (size_t i = 0; i < s.runs.size(); ++i) {
        const auto& r = s.runs[i];
        const auto m = mark_of(r);
        if (m.passed > r.steps.size()) continue;
        ++open;
        // The first one, and any other whose own marks say that it has begun.
        if (shown >= 4 || (shown && !m.begun)) continue;
        ++shown;
        out += format("q%u submission %llu (frame %llu, %.0f ms ago) list %u, %zu of %zu, %zu steps: ", q, (unsigned long long)s.number,
                      (unsigned long long)s.frame, (now - s.seconds) * 1000, r.list, i + 1, s.runs.size(), r.steps.size());
        UINT from = 1, to = UINT(r.steps.size());
        const bool inside = std::any_of(r.steps.begin(), r.steps.end(), [](const Step& x) { return x.marked; });
        if (!inside) {
          out += "not done, and it has an end mark only. All of its steps:\n";
        } else if (!m.begun) {
          out += "its first mark not reached. All of its steps:\n";
        } else {
          from = std::max(m.passed, 1u), to = std::clamp(m.begun, from, UINT(r.steps.size() + 1));
          out += format("not done from step %u, begun up to %u, what came before %s (marks %u, %u)\n", from, to,
                        m.passed ? "is done" : "its first mark ISN'T DONE EITHER", m.begun, m.passed);
        }
        for (UINT n = from; n <= to && n < from + 12; ++n) out += "  " + text(r, n) + "\n";
        if (to >= from + 12) out += format("  ... and %u more\n", to - from - 11);
        if (shown == 1) {  // what to ask for next time: this list and its neighbours
          std::string names;
          for (size_t k = i ? i - 1 : 0; k <= i + 1 && k < s.runs.size(); ++k)
            if (const auto d = known_by(s.runs[k]); !d.empty() && names.find(d) == std::string::npos) names += (names.empty() ? "" : ",") + d;
          if (!names.empty()) out += "  to mark the passes here: around=" + names + "\n";
        }
      }
    }
    if (open) out += format("q%u: %u lists not done\n", q, open);
  }
  return out.empty() ? "every submitted list is done\n" : out;
}
void log_lines(const std::string& all) {
  for (size_t at = 0; at < all.size();) {
    const auto end = std::min(all.find('\n', at), all.size());
    ACO_LOG("steps: %s", all.substr(at, end - at).c_str());
    at = end + 1;
  }
}
std::string row_text(const RowNote& n) {
  return format("submission %llu, list %u: %s, shader %s %s, row %u of the block at R%u+0x%x, %.4f %.4f %.4f %.4f -> %.4f %.4f %.4f %.4f",
                (unsigned long long)n.submission, n.list, n.group, n.digest, n.shader, n.row, n.resource, n.offset, n.before[0], n.before[1],
                n.before[2], n.before[3], n.after[0], n.after[1], n.after[2], n.after[3]);
}
DWORD WINAPI watch(void*) {
  ++t_inside;
  double reported{};
  std::string first;
  bool all{};
  for (;; Sleep(100)) {
    const double beat = g_beat, now = seconds();
    if (!beat) continue;
    std::string text;
    {
      std::lock_guard guard(g_lock);
      text = where();
    }
    ++g_file->text_serial;
    put(g_file->text, text);
    ++g_file->text_serial;
    const double waited = now - beat;
    if (waited < stall) {
      if (reported) ACO_LOG("steps: presents go on"), reported = 0, g_file->stalled = 0;
      continue;
    }
    if (!reported || reported != beat) {
      reported = beat, first = text, all = false, g_file->stalled = 1;
      ACO_LOG("steps: no Present for %.0f ms, frame %llu, submission %llu is the newest. The GPU:", waited * 1000,
              (unsigned long long)g_frame.load(), (unsigned long long)g_number.load() - 1);
      log_lines(text);
      if (const UINT64 n = g_rows) ACO_LOG("steps: the last row moved: %s", row_text(g_file->ring[(n - 1) % File::rows]).c_str());
      FlushViewOfFile(g_file, sizeof(File));
    }
    if (!all && waited >= long_stall) {
      all = true;
      ACO_LOG("steps: still no Present after %.1f s. The device: 0x%08lx. The GPU:", waited,
              (unsigned long)(g_owner ? g_owner->GetDeviceRemovedReason() : S_OK));
      log_lines(text);
      FlushViewOfFile(g_file, sizeof(File));
    }
  }
}
void open_file() {
  static File spare;  // without a file the log alone has it
  g_file = &spare;
  const auto path = aco::out_dir() + L"\\view-steps.bin";
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
  if (file != INVALID_HANDLE_VALUE) {
    if (HANDLE map = CreateFileMappingW(file, nullptr, PAGE_READWRITE, 0, sizeof(File), nullptr)) {
      if (void* view = MapViewOfFile(map, FILE_MAP_WRITE, 0, 0, sizeof(File))) g_file = static_cast<File*>(view);
      CloseHandle(map);
    }
    CloseHandle(file);
  }
  if (g_file == &spare) ACO_LOG("steps: view-steps.bin can't be written (error %lu)", GetLastError());
  g_file->pid = GetCurrentProcessId(), g_file->row_size = sizeof(RowNote), g_file->started = (long long)std::time(nullptr);
  memcpy(g_file->magic, magic, 8);
}
}  // namespace

void begin(ID3D12CommandList* list) {
  const auto type = list->GetType();
  if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE) return;
  Inside inside;
  auto& l = *list_of(list, true);
  l.steps.clear();
  l.pipeline = nullptr, l.compute = l.closed = false, l.inside = g_all, l.native = nullptr, l.slot = UINT_MAX;
  if (!l.id) {
    l.id = id_of(list);
    auto* self = &l;
    list->SetPrivateData(list_key, sizeof(self), &self);
  }
  ComPtr<L2> native;
  if (!ready(list) || FAILED(list->QueryInterface(IID_PPV_ARGS(&native)))) return;
  l.native = native.Get();  // the same object: the game keeps it
  l.slot = g_slot.fetch_add(1, std::memory_order_relaxed) % slots;
  auto* marks = g_marks.load(std::memory_order_acquire);
  marks[l.slot].begun = 0, marks[l.slot].passed = 0;
}
void pipeline(ID3D12CommandList* list, const Pipeline* p) {
  if (auto* l = list_of(list)) l->pipeline = p, l->compute = p && p->text.find(" cs=") != std::string::npos, l->inside = l->inside || named(p);
}
void work(ID3D12CommandList* list, Work what) {
  auto* l = list ? list_of(list) : nullptr;
  if (!l || !l->native || l->closed) return;
  const auto* p = what == Work::compute || what == Work::graphics ? l->pipeline : nullptr;
  if (!l->steps.empty() && l->steps.back().pipeline == p && l->steps.back().kind == what) {
    ++l->steps.back().calls;
    return;
  }
  Inside inside;
  l->steps.push_back({p, what, 1, l->inside});
  if (l->inside) mark(*l, UINT(l->steps.size()));
}
void indirect(ID3D12CommandList* list) {
  if (auto* l = list_of(list)) steps::work(list, l->compute ? Work::compute : Work::graphics);
}
void close(ID3D12CommandList* list) {
  auto* l = list_of(list);
  if (!l || !l->native || l->closed) return;
  Inside inside;
  if (l->inside && !l->steps.empty()) mark(*l, UINT(l->steps.size() + 1));
  else mark_end(*l);
  l->closed = true;
}
void submitting(ID3D12CommandQueue* queue, UINT n, ID3D12CommandList* const* lists) {
  Inside inside;
  Submission s{0, g_frame, seconds(), id_of(queue), {}};
  for (UINT i = 0; i < n; ++i)
    if (auto* l = list_of(lists[i])) s.runs.push_back({l->id, l->slot, l->steps, l->closed});
  std::lock_guard guard(g_lock);
  s.number = t_submission = g_number++;
  g_file->submission = s.number, g_file->seconds = s.seconds;
  g_submissions.push_back(std::move(s));
  if (g_submissions.size() > 4096) g_submissions.pop_front();
}
void wrote(const rows::Rule* rule, UINT64 block, UINT row, ID3D12CommandList* list, const float* before, const float* after) {
  const UINT64 at = g_rows.fetch_add(1, std::memory_order_relaxed);
  auto& n = g_file->ring[at % File::rows];
  UINT64 offset{};
  auto* r = buffer_of(block, offset);
  n.seconds = seconds(), n.submission = t_submission, n.block = block, n.row = row;
  n.resource = r ? r->id : 0, n.offset = UINT(offset);
  auto* l = list_of(list);
  n.list = l ? l->id : 0;
  put(n.group, rule ? rule->group : "back"), put(n.digest, rule ? rule->digest : ""), put(n.shader, rule ? rule->name : "");
  memcpy(n.before, before, 16), memcpy(n.after, after, 16);
  g_file->rows_written = at + 1;
}
void present() {
  g_beat = seconds();
  g_file->frame = ++g_frame;
  std::lock_guard guard(g_lock);
  while (!g_submissions.empty()) {  // from the oldest on; one that is open keeps the rest, which is little
    const auto& runs = g_submissions.front().runs;
    if (std::any_of(runs.begin(), runs.end(), [](const Run& r) { return !done(r); })) break;
    g_submissions.pop_front();
  }
}
void attach() {
  wchar_t text[1024];
  const auto ini = aco::module_dir() + L"\\anvil12-probe.ini";
  GetPrivateProfileStringW(L"steps", L"enabled", L"0", text, 16, ini.c_str());
  g_on = _wtoi(text) != 0;
  if (g_on) {  // around=all, or up to 16 shader digests with commas
    GetPrivateProfileStringW(L"steps", L"around", L"", text, 1024, ini.c_str());
    std::string word;
    for (const wchar_t* c = text;; ++c) {
      if (*c && *c != L',') {
        if (*c != L' ') word += char(*c < 128 ? *c : L'?');
        continue;
      }
      if (word == "all") g_all = true;
      else if (word.size() == 32 && word.find_first_not_of("0123456789abcdef") == std::string::npos && g_around.size() < 16) g_around.push_back(word);
      else if (!word.empty()) out::line("steps: around: '%s' is no shader digest, left out", word.c_str());
      word.clear();
      if (!*c) break;
    }
  }
  if (g_on && !g_all && !g_around.empty()) out::line("steps: built in, on: each list's end, and the passes of lists with one of %zu shaders", g_around.size());
  else out::line("steps: built in, %s", !g_on ? "off" : g_all ? "on: the end of each list and every pass" : "on: each list's end only");
  if (!g_on) return;
  open_file();
  if (HANDLE t = CreateThread(nullptr, 0, watch, nullptr, 0, nullptr)) CloseHandle(t);
}
}  // namespace anvil12::steps

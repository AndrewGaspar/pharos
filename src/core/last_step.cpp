#include "core/last_step.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>

#include "core/log.h"

namespace aco {
namespace {
constexpr double kStall = .5, kLongStall = 3;  // seconds without a Present: a line, then every step
constexpr char kMagic[] = "PHSTEPS1";

StepFile g_memory{};  // until the file is there, and without it
std::atomic<StepFile*> g_file{&g_memory};
std::atomic<uint64_t> g_next{0}, g_frame{0};
std::atomic<bool> g_on{false};
std::atomic<double> g_beat{0};  // the last Present that began or ended
bool g_opened = false;
double g_head_logged = 0;

double now() {
  static const double tick = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return 1. / double(f.QuadPart);
  }();
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return double(t.QuadPart) * tick;
}

const char* name(uint32_t step) { return step < uint32_t(Step::count) ? kStepNames[step] : "?"; }

std::string text(const StepEntry& e) {
  char b[128];
  snprintf(b, sizeof(b), "frame %llu %s %u", (unsigned long long)e.frame, name(e.step), e.detail);
  return b;
}

std::string text(const HeadNote& h) {
  if (!h.camera) return "no head window";
  char b[400];
  snprintf(b, sizeof(b),
           "frame %llu, eyes (%.0f %.0f %.0f) (%.0f %.0f %.0f) mm%s, camera %llx moved %.3f %.3f %.3f m, part %.3f %.3f %.3f %.3f, "
           "separation %.4f, glass at %.2f m",
           (unsigned long long)h.frame, h.left[0] * 1000, h.left[1] * 1000, h.left[2] * 1000, h.right[0] * 1000,
           h.right[1] * 1000, h.right[2] * 1000, h.tracking ? "" : " (held)", (unsigned long long)h.camera, h.offset[0],
           h.offset[1], h.offset[2], h.part[0], h.part[1], h.part[2], h.part[3], h.separation, h.convergence);
  return b;
}

// The newest `count` steps, oldest first, several to a line.
void log_steps(const StepFile& f, const char* what, uint32_t count) {
  const uint64_t end = f.next, n = std::min<uint64_t>({end, count, StepFile::kSteps});
  std::string line;
  for (uint64_t i = end - n; i < end; ++i) {
    const StepEntry& e = f.steps[i % StepFile::kSteps];
    char ms[32];
    snprintf(ms, sizeof(ms), " (%+.2f ms)", (e.seconds - f.steps[(end - 1) % StepFile::kSteps].seconds) * 1000);
    line += (line.empty() ? "" : "; ") + text(e) + ms;
    if (line.size() > 700 || i + 1 == end) {
      ACO_LOG("last step: %s: %s", what, line.c_str());
      line.clear();
    }
  }
}

void open_file() {
  const std::wstring path = out_dir() + L"\\last-step.bin";
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
  StepFile* f = nullptr;
  bool readable = false;  // another build's file can hold another number of steps
  if (file != INVALID_HANDLE_VALUE) {
    readable = GetFileSize(file, nullptr) == sizeof(StepFile);
    if (HANDLE map = CreateFileMappingW(file, nullptr, PAGE_READWRITE, 0, sizeof(StepFile), nullptr)) {
      f = static_cast<StepFile*>(MapViewOfFile(map, FILE_MAP_WRITE, 0, 0, sizeof(StepFile)));
      CloseHandle(map);
    }
    CloseHandle(file);
  }
  if (!f) {
    ACO_LOG("last step: %ls can't be written (error %lu); the log alone will have it", path.c_str(), GetLastError());
    f = &g_memory;
  } else if (readable && !memcmp(f->magic, kMagic, 8) && f->stalled) {
    const std::time_t at = std::time_t(f->started);
    char when[32] = "?";
    if (const std::tm* t = std::localtime(&at)) strftime(when, sizeof(when), "%F %T", t);
    ACO_LOG("last step: the run started %s ended while no Present came. Window: %s", when, text(f->head).c_str());
    log_steps(*f, "that run's", 60);
  }
  memset(f, 0, sizeof(*f));
  f->pid = GetCurrentProcessId();
  f->started = int64_t(std::time(nullptr));
  memcpy(f->magic, kMagic, 8);
  g_next = 0;
  g_file = f;
}

// ---- the GPU's side: a timestamp per step; the first one that isn't there is where the GPU is ----
struct Stamp {
  ID3D11Query* query = nullptr;
  StepEntry at{};
};
struct GpuSteps {
  static constexpr unsigned kStamps = 1024;  // several frames
  Stamp stamps[kStamps];
  uint64_t next = 0;
  ID3D11Device* device = nullptr;  // the queries' (owned)
  bool failed = false;
} G;
std::atomic<int> g_gpu{0};
std::mutex g_gpu_lock;

void gpu_reset() {
  for (Stamp& s : G.stamps)
    if (s.query) s.query->Release();
  if (G.device) G.device->Release();
  G = {};
}

void gpu_stamp(ID3D11DeviceContext* ctx, const StepEntry& e) {
  std::lock_guard lock(g_gpu_lock);
  if (G.failed || ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return;
  ID3D11Device* dev = nullptr;
  ctx->GetDevice(&dev);
  if (dev != G.device) {
    gpu_reset();
    G.device = dev;
  } else {
    dev->Release();
  }
  Stamp& s = G.stamps[G.next % GpuSteps::kStamps];
  const D3D11_QUERY_DESC d{D3D11_QUERY_TIMESTAMP, 0};
  if (!s.query && FAILED(G.device->CreateQuery(&d, &s.query))) {
    G.failed = true;
    ACO_LOG("last step: no timestamp queries; [debug] gpu_steps is off");
    return;
  }
  s.at = e;
  ctx->End(s.query);
  ++G.next;
}

// On the render thread, which owns the context: another thread's GetData isn't safe.
void gpu_report(ID3D11DeviceContext* ctx) {
  std::lock_guard lock(g_gpu_lock);
  if (!G.next || !ctx) return;
  const uint64_t first = G.next > GpuSteps::kStamps ? G.next - GpuSteps::kStamps : 0;
  const Stamp *done = nullptr, *missing = nullptr;
  unsigned open = 0;
  for (uint64_t i = first; i < G.next; ++i) {
    const Stamp& s = G.stamps[i % GpuSteps::kStamps];
    UINT64 ticks;
    if (ctx->GetData(s.query, &ticks, sizeof(ticks), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK) {
      if (!missing) done = &s;
    } else {
      if (!missing) missing = &s;
      ++open;
    }
  }
  ACO_LOG("last step: the GPU has passed: %s; not yet: %s (%u steps open)", done ? text(done->at).c_str() : "none",
          missing ? text(missing->at).c_str() : "none", open);
}

DWORD WINAPI watch(void*) {
  double reported = 0;
  bool all = false;
  for (;; Sleep(100)) {
    if (!g_on.load(std::memory_order_relaxed)) continue;
    const double beat = g_beat.load(), waited = now() - beat;
    StepFile& f = *g_file.load();
    if (waited < kStall) continue;
    if (beat != reported) {
      reported = beat;
      all = false;
      f.stalled = 1;
      const uint64_t n = f.next;
      ACO_LOG("last step: no Present for %.0f ms. At: %s. Window: %s", waited * 1000,
              n ? text(f.steps[(n - 1) % StepFile::kSteps]).c_str() : "none", text(f.head).c_str());
      if (&f != &g_memory) FlushViewOfFile(&f, sizeof(f));
    }
    if (!all && waited >= kLongStall) {
      all = true;
      log_steps(f, "still no Present", 80);
      if (&f != &g_memory) FlushViewOfFile(&f, sizeof(f));
    }
  }
}

// A Present began or ended.
void beat(ID3D11DeviceContext* imm) {
  const double t = now(), before = g_beat.exchange(t);
  if (before && t - before >= kStall) {
    ACO_LOG("last step: going on after %.0f ms", (t - before) * 1000);
    if (g_gpu) gpu_report(imm);
  }
  g_file.load()->stalled = 0;
}
ID3D11DeviceContext* g_imm = nullptr;  // borrowed: the presenting device's, set at each Present
}  // namespace

void last_step(Step step, uint32_t detail, ID3D11DeviceContext* ctx) {
  if (!g_on.load(std::memory_order_relaxed)) return;
  const StepEntry e{uint32_t(step), detail, g_frame.load(std::memory_order_relaxed), now()};
  StepFile& f = *g_file.load(std::memory_order_acquire);
  const uint64_t i = g_next.fetch_add(1, std::memory_order_relaxed);
  f.steps[i % StepFile::kSteps] = e;
  std::atomic_ref<uint64_t>(f.next).store(i + 1, std::memory_order_release);
  if (ctx && g_gpu.load(std::memory_order_relaxed)) gpu_stamp(ctx, e);
}

void last_step_head(const HeadNote& note) {
  if (!g_on.load(std::memory_order_relaxed)) return;
  StepFile& f = *g_file.load(std::memory_order_acquire);
  std::atomic_ref<uint32_t> serial(f.head_serial);
  serial.fetch_add(1);
  f.head = note;
  f.head.frame = g_frame.load(std::memory_order_relaxed);
  serial.fetch_add(1);
  if (const double t = now(); t - g_head_logged >= 2) {
    g_head_logged = t;
    ACO_LOG("head: %s", text(f.head).c_str());
  }
}

bool last_step_fine() { return g_gpu.load(std::memory_order_relaxed) > 1; }

void last_step_present_begin(ID3D11DeviceContext* imm, bool on, int gpu_steps) {
  g_gpu = gpu_steps;
  if (on != g_on.load()) {
    if (on && !g_opened) {
      g_opened = true;
      open_file();
      g_beat = 0;
      if (HANDLE t = CreateThread(nullptr, 0, watch, nullptr, 0, nullptr)) CloseHandle(t);
    }
    g_beat = on ? now() : 0;
    g_on = on;
  }
  if (!g_on) return;
  g_imm = imm;
  beat(imm);
  last_step(Step::present, 0, imm);
}

void last_step_shutdown() { g_file.load()->stalled = 0; }

void last_step_present_end() {
  if (!g_on) return;
  last_step(Step::presented);
  beat(g_imm);
  g_frame.fetch_add(1, std::memory_order_relaxed);
}
}  // namespace aco

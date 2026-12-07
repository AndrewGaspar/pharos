#include "core/frame_metrics.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <mutex>
#include <thread>

#include "core/log.h"
#include "core/quiver.h"
#include "core/quiver_mod.h"

namespace aco {
namespace {
struct State {
  std::atomic<bool> on{false};
  quiver_mod* q{};
  quiver_metric frame = QUIVER_NO_METRIC, real = QUIVER_NO_METRIC, generated = QUIVER_NO_METRIC,
                multiplier = QUIVER_NO_METRIC;
  int64_t qpc_per_s = 10000000;
  // Present threads.
  std::atomic<uint64_t> seq{0}, n_real{0}, n_generated{0};
  std::atomic<uint32_t> swapchain{1};
  // Publishing (whichever present thread finds the window over).
  std::atomic<int64_t> window_start{0};
  uint64_t last_real{}, last_generated{};
  // What was last published, for the log.
  std::atomic<double> p_real{0}, p_generated{0};
} g;

int64_t qpc(int64_t us) { return us / 1000000 * g.qpc_per_s + us % 1000000 * g.qpc_per_s / 1000000; }

// Twice a second: rendered and generated frames per second and the multiplier, the stand-ins a
// Quiver without a ring reads (SIGHT-HUD 3.18, "Rates"). Called at rendered frames only, so a
// window holds whole frames with their generated ones (at 2x it read 1.9x when a window ended
// between a generated frame and its real one).
void publish(int64_t now_us) {
  int64_t start = g.window_start.load(std::memory_order_relaxed);
  if (!start) {
    g.window_start.compare_exchange_strong(start, now_us, std::memory_order_relaxed);
    return;
  }
  const int64_t dt = now_us - start;
  if (dt < 500000 || !g.window_start.compare_exchange_strong(start, now_us, std::memory_order_acq_rel)) return;
  const uint64_t r = g.n_real.load(std::memory_order_relaxed), n = g.n_generated.load(std::memory_order_relaxed);
  const double real = double(r - g.last_real) * 1e6 / double(dt), generated = double(n - g.last_generated) * 1e6 / double(dt);
  g.last_real = r, g.last_generated = n;
  quiver_gauge(g.q, g.real, real);
  quiver_gauge(g.q, g.generated, generated);
  if (real > 0) quiver_gauge(g.q, g.multiplier, (real + generated) / real);
  g.p_real.store(real, std::memory_order_relaxed);
  g.p_generated.store(generated, std::memory_order_relaxed);
}

// Reports, off the present path, what Quiver made of the declarations and the rates it is sent.
void watch() {
  int frame_status = 0, ring = 0;
  double shown_real = 0, shown_ratio = 0;
  for (;;) {
    Sleep(2000);
    const int fs = quiver_metric_status(g.q, g.frame), rg = quiver_perf_wanted(g.q);
    if (fs != frame_status || rg != ring) {
      ACO_LOG("quiver SDK: frame records %s, ring %s; rates %s", fs > 0 ? "accepted" : fs < 0 ? "refused" : "pending",
              rg ? "mapped" : "not mapped",
              quiver_metric_status(g.q, g.real) > 0 ? "accepted" : "not accepted (yet)");
      frame_status = fs, ring = rg;
    }
    const double real = g.p_real.load(std::memory_order_relaxed), generated = g.p_generated.load(std::memory_order_relaxed);
    // Logged when the multiplier moves by 0.2 or the base rate by 20%.
    if (real <= 0) continue;
    const double ratio = (real + generated) / real;
    if (std::fabs(ratio - shown_ratio) >= 0.2 || std::fabs(real - shown_real) > 0.2 * shown_real) {
      ACO_LOG("quiver SDK: HUD frames: %.1f rendered + %.1f generated per second (%.2fx)", real, generated, ratio);
      shown_real = real, shown_ratio = ratio;
    }
  }
}
}  // namespace

void frame_metrics_init() {
  static std::once_flag once;
  std::call_once(once, [] {
    g.q = quiver_sdk();
    if (!quiver_sdk_opened()) return;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g.qpc_per_s = f.QuadPart;
    // The same descriptors as the options files' [metric.*] (keep them together).
    g.frame = quiver_metric_declare(
        g.q, "frame", QUIVER_FRAME,
        "{\"label\":\"Presents\",\"help\":\"One record per Present the mod makes: generated, real after generated, or "
        "real alone.\",\"clock\":\"qpc\",\"key\":\"present_seq\",\"fields\":[\"game_present\",\"present_call\","
        "\"present_return\"],\"sample\":\"per-frame\",\"group\":\"Frame generation\",\"level\":\"advanced\"}");
    g.real = quiver_metric_declare(
        g.q, "fps.real", QUIVER_GAUGE,
        "{\"label\":\"Rendered FPS\",\"short\":\"BASE\",\"help\":\"Frames the game rendered per second.\",\"unit\":\"fps\","
        "\"format\":{\"precision\":0},\"better\":\"higher\",\"sample\":2,\"roles\":[\"fps.base\"],"
        "\"group\":\"Frame generation\",\"level\":\"advanced\"}");
    g.generated = quiver_metric_declare(
        g.q, "fps.generated", QUIVER_GAUGE,
        "{\"label\":\"Generated FPS\",\"short\":\"GEN\",\"help\":\"Generated frames presented per second.\",\"unit\":\"fps\","
        "\"format\":{\"precision\":0},\"sample\":2,\"roles\":[\"fps.generated\"],\"group\":\"Frame generation\","
        "\"level\":\"advanced\"}");
    g.multiplier = quiver_metric_declare(
        g.q, "fg.multiplier", QUIVER_GAUGE,
        "{\"label\":\"FG multiplier\",\"help\":\"Presents per rendered frame; 1 while no frames are generated.\","
        "\"unit\":\"x\",\"format\":{\"precision\":1},\"sample\":2,\"roles\":[\"fg.ratio\"],\"group\":\"Frame generation\","
        "\"level\":\"advanced\"}");
    g.on.store(true, std::memory_order_release);
    std::thread(watch).detach();
  });
}

void frame_metrics_present(FrameKind kind, int64_t game_present_us, int64_t call_us, int64_t ret_us) {
  if (!g.on.load(std::memory_order_acquire)) return;
  (kind == FrameKind::generated ? g.n_generated : g.n_real).fetch_add(1, std::memory_order_relaxed);
  if (kind != FrameKind::generated) publish(ret_us);
  if (!quiver_perf_wanted(g.q)) return;
  quiver_frame fr{};
  fr.key = g.seq.fetch_add(1, std::memory_order_relaxed) + 1;
  fr.swapchain = g.swapchain.load(std::memory_order_relaxed);
  fr.flags = kind == FrameKind::generated ? QUIVER_FRAME_GENERATED
             : kind == FrameKind::real    ? QUIVER_FRAME_REAL
                                          : QUIVER_FRAME_REAL | QUIVER_FRAME_NOFG;
  fr.t = qpc(call_us);
  fr.nfields = 3;
  fr.f[0] = game_present_us ? qpc(game_present_us) : 0;
  fr.f[1] = qpc(call_us);
  fr.f[2] = qpc(ret_us);
  quiver_frame_submit(g.q, g.frame, &fr);
}

void frame_metrics_swapchain() {
  if (!g.on.load(std::memory_order_acquire)) return;
  g.swapchain.fetch_add(1, std::memory_order_relaxed);
  g.seq.store(0, std::memory_order_relaxed);
}

}  // namespace aco

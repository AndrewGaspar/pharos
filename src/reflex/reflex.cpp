#include "reflex/reflex.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <algorithm>
#include <cmath>
#include <atomic>
#include <map>
#include <mutex>
#include <memory>
#include <string>

#include "core/iat.h"
#include "core/last_step.h"
#include "core/log.h"
#include "core/waits.h"
#include "reflex/nvapi_min.h"

namespace aco {

namespace {

using PFN_QueryInterface = void*(__cdecl*)(nv::NvU32);
using PFN_Initialize = nv::Status(__cdecl*)();
using PFN_SetSleepMode = nv::Status(__cdecl*)(IUnknown*, nv::SetSleepModeParams*);
using PFN_Sleep = nv::Status(__cdecl*)(IUnknown*);
using PFN_GetSleepStatus = nv::Status(__cdecl*)(IUnknown*, nv::GetSleepStatusParams*);
using PFN_SetLatencyMarker = nv::Status(__cdecl*)(IUnknown*, nv::LatencyMarkerParams*);

struct Sleeper;
struct State {
  std::mutex mutex;
  bool loaded = false, available = false;
  PFN_SetSleepMode set_sleep_mode = nullptr;
  PFN_Sleep sleep = nullptr;
  PFN_GetSleepStatus get_sleep_status = nullptr;
  PFN_SetLatencyMarker set_marker = nullptr;
  uint64_t frame_id = 1;     // app frame ID for markers (one per Present)
  bool frame_begun = false;  // SIMULATION_START sent for frame_id
  bool present_begun = false;  // a marked Present needs its closing marker
  ID3D11Device* dev = nullptr;  // the swapchain’s device (owned ref)
  ID3D11Device* applied_dev = nullptr;
  std::string applied_mode;
  float applied_limit = -1.0f;
  bool applied_optimize = false;
  std::string applied_limiter;
  int64_t cap_next = 0;  // [reflex] limiter=cpu: when the next frame may start
  bool sleeping = false;
  // Robustness: Reflex is only armed after kArmFrames stable presents (not during startup /
  // device probing / swapchain changes), and the sleep runs on a sleeper thread with a watchdog:
  // DXVK waits on the driver's semaphore with no timeout, so a confused frame mapping could hang the
  // game (seen once at startup). A sleep that overruns the watchdog is usually just a hitch (e.g.
  // Frame Generation's D3D12/NGX initialisation, ~0.7 s, or loading), so the render thread carries
  // on without sleeping until the sleeper returns, then Reflex resumes. Only a sleep that hasn't
  // returned after kHangMs counts as a hang: the sleep mode is switched off (which can release the
  // wait), a fresh sleeper is started and Reflex is re-armed; after kMaxHangs it stays off.
  IDXGISwapChain* swapchain = nullptr;
  uint32_t stable_frames = 0;
  bool stalled = false;  // given up for the session
  std::shared_ptr<Sleeper> sleeper;
  bool sleep_pending = false;
  int64_t sleep_started = 0;
  int64_t overrun_since = 0;              // render thread stopped sleeping (watchdog) at
  uint32_t overrun_skips = 0, overruns = 0, hangs = 0;
  // A driver that holds every frame for about 100 ms (hold_check below).
  enum class Hold { watch, trial, done } hold = Hold::watch;
  int64_t hold_since = 0;
  uint32_t hold_frames = 0, hold_slow = 0;
  double hold_sleep_ms = 0, hold_fps = 0;
  // perf
  double sleep_ms_sum = 0;
  uint32_t sleeps = 0;
  int64_t last_report = 0;
} S;

int64_t now_us() {
  static const int64_t freq = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return f.QuadPart;
  }();
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  return c.QuadPart / freq * 1000000 + c.QuadPart % freq * 1000000 / freq;
}

bool load() {
  if (S.loaded) return S.available;
  S.loaded = true;
  HMODULE m = LoadLibraryW(L"nvapi64.dll");
  auto qi = m ? reinterpret_cast<PFN_QueryInterface>(GetProcAddress(m, "nvapi_QueryInterface")) : nullptr;
  if (!qi) {
    ACO_LOG("reflex: nvapi64.dll not available (Proton: PROTON_ENABLE_NVAPI=1)");
    return false;
  }
  auto init = reinterpret_cast<PFN_Initialize>(qi(nv::kId_Initialize));
  S.set_sleep_mode = reinterpret_cast<PFN_SetSleepMode>(qi(nv::kId_D3D_SetSleepMode));
  S.sleep = reinterpret_cast<PFN_Sleep>(qi(nv::kId_D3D_Sleep));
  S.get_sleep_status = reinterpret_cast<PFN_GetSleepStatus>(qi(nv::kId_D3D_GetSleepStatus));
  S.set_marker = reinterpret_cast<PFN_SetLatencyMarker>(qi(nv::kId_D3D_SetLatencyMarker));
  nv::Status st = init ? init() : -1;
  S.available = st == 0 && S.set_sleep_mode && S.sleep;
  ACO_LOG("reflex: NvAPI_Initialize -> %d; SetSleepMode=%p Sleep=%p", st, reinterpret_cast<void*>(S.set_sleep_mode),
          reinterpret_cast<void*>(S.sleep));
  return S.available;
}

constexpr uint32_t kArmFrames = 240;

constexpr int64_t kHangMs = 3000;
constexpr uint32_t kMaxHangs = 3;

// One sleeper thread at a time; after a hang a new one (with new events) replaces it and the old one
// is left to finish (or stay blocked) on its own.
struct Sleeper {
  HANDLE req = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  std::atomic<ID3D11Device*> device{nullptr};
  std::atomic<bool> retire{false};

  ~Sleeper() {
    if (req) CloseHandle(req);
    if (done) CloseHandle(done);
  }
};

DWORD WINAPI sleeper_main(void* arg) {
  std::unique_ptr<std::shared_ptr<Sleeper>> owner(static_cast<std::shared_ptr<Sleeper>*>(arg));
  const auto sleeper = std::move(*owner);
  owner.reset();
  for (;;) {
    if (WaitForSingleObject(sleeper->req, INFINITE) != WAIT_OBJECT_0) return 0;
    if (auto* dev = sleeper->device.exchange(nullptr, std::memory_order_acquire)) {
      S.sleep(dev);
      dev->Release();
      SetEvent(sleeper->done);
    }
    if (sleeper->retire.load(std::memory_order_acquire)) return 0;
  }
}

void retire_sleeper() {
  if (!S.sleeper) return;
  S.sleeper->retire.store(true, std::memory_order_release);
  SetEvent(S.sleeper->req);
  S.sleeper.reset();
  S.sleep_pending = false;
}

bool start_sleeper() {
  auto sleeper = std::make_shared<Sleeper>();
  if (!sleeper->req || !sleeper->done) return false;
  auto* owner = new std::shared_ptr<Sleeper>(sleeper);
  HANDLE thread = CreateThread(nullptr, 0, sleeper_main, owner, 0, nullptr);
  if (!thread) {
    delete owner;
    return false;
  }
  CloseHandle(thread);
  S.sleeper = std::move(sleeper);
  return true;
}

enum class SleepResult { ok, overrun, still_busy, unavailable };

// The request owns its device until the driver returns, including across a swapchain or watchdog reset.
SleepResult sleep_with_watchdog(DWORD timeout_ms) {
  if (!S.sleeper && !start_sleeper()) return SleepResult::unavailable;
  auto& sleeper = *S.sleeper;
  if (S.sleep_pending && WaitForSingleObject(sleeper.done, 0) != WAIT_OBJECT_0)
    return SleepResult::still_busy;
  S.sleep_started = now_us();
  S.dev->AddRef();
  sleeper.device.store(S.dev, std::memory_order_release);
  SetEvent(sleeper.req);
  const waits::Scope timer(waits::Site::reflex);
  S.sleep_pending = WaitForSingleObject(sleeper.done, timeout_ms) != WAIT_OBJECT_0;
  return S.sleep_pending ? SleepResult::overrun : SleepResult::ok;
}

// The user’s explicit cap takes precedence over frame generation’s automatic cap.
float effective_limit(const ReflexOptions& options) {
  const float limit = options.fps_limit > 0 ? options.fps_limit : options.frame_generation_cap;
  return std::isfinite(limit) && limit >= 1.0f ? limit : 0.0f;
}

// The limiter in effect. auto: our CPU wait while Frame Generation presents, else the driver's.
// Under FG the present thread makes 2-4 DXVK presents per game frame; DXVK's Reflex tracker (dxvk
// v3.1.1-174, GE-Proton11-12) expects one per marked app frame, resets on each unmarked present and
// then drops every marker, so the driver's minimum interval stops holding (real fps ran 30% above
// the auto cap, which then kept lowering itself). docs/FRAME_GENERATION.md, "Reflex markers under FG".
bool cpu_limiter(const ReflexOptions& options) {
  return options.limiter == "cpu" || (options.limiter == "auto" && options.frame_generation_active);
}

// (Re)applies the sleep mode when the config or the device changed.
void apply_mode(const ReflexOptions& options) {
  const float limit = effective_limit(options);
  if (S.stalled) return;
  const std::string mode(S.hold == State::Hold::trial ? std::string_view("off") : std::string_view(options.mode));
  if (S.applied_dev == S.dev && S.applied_mode == mode && std::fabs(S.applied_limit - limit) < 0.5f &&
      S.applied_optimize == options.optimize && S.applied_limiter == (cpu_limiter(options) ? "cpu" : "driver"))
    return;
  S.applied_limiter = cpu_limiter(options) ? "cpu" : "driver";
  S.applied_optimize = options.optimize;
  S.applied_dev = S.dev;
  S.applied_mode = mode;
  S.applied_limit = limit;
  nv::SetSleepModeParams p{};
  p.version = nv::kSetSleepModeVer;
  p.bLowLatencyMode = mode == "on" || mode == "boost";
  p.bLowLatencyBoost = mode == "boost";
  p.minimumIntervalUs = limit > 0 && S.applied_limiter != "cpu" ? static_cast<nv::NvU32>(1e6 / limit) : 0;
  p.bUseMarkersToOptimize = options.optimize;
  nv::Status st = S.set_sleep_mode(S.dev, &p);
  S.sleeping = st == 0 && p.bLowLatencyMode;
  S.frame_begun = false;
  static std::string last_logged;
  char key[96];
  snprintf(key, sizeof(key), "%d%d%d%d%d", p.bLowLatencyMode, p.bLowLatencyBoost, p.minimumIntervalUs > 0,
           p.bUseMarkersToOptimize, st);
  if (key == last_logged && options.fps_limit <= 0) return;  // only the automatic cap moved
  last_logged = key;
  ACO_LOG("reflex: SetSleepMode(low_latency=%d boost=%d min_interval=%uus optimize=%d) -> %d", p.bLowLatencyMode,
          p.bLowLatencyBoost, p.minimumIntervalUs, p.bUseMarkersToOptimize, st);
  if (S.get_sleep_status) {
    nv::GetSleepStatusParams gs{};
    gs.version = nv::kGetSleepStatusVer;
    nv::Status gst = S.get_sleep_status(S.dev, &gs);
    ACO_LOG("reflex: GetSleepStatus -> %d (low_latency=%d)", gst, gs.bLowLatencyMode);
  }
}

// ---- input probe (config [reflex] probe=1): which threads sample input, and when ---------------
// Hooks user32's calls into win32u, which every user32 caller in the process goes through.

struct ThreadStats {
  uint32_t peek = 0, peek_msgs = 0, wm_input = 0, bursts = 0, raw_data = 0, raw_buffer = 0, async = 0, kbd = 0;
  bool last_peek_empty = true;
  int64_t last_burst_us = 0, last_input_us = 0;
};

std::mutex g_probe_mutex;
std::map<DWORD, ThreadStats> g_threads;
int64_t g_since_input_sum = 0;
uint32_t g_since_input_n = 0, g_probe_frames = 0;
int64_t g_probe_last = 0;

using PFN_NtUserPeekMessage = BOOL(WINAPI*)(MSG*, HWND, UINT, UINT, UINT);
using PFN_NtUserGetRawInputData = UINT(WINAPI*)(HRAWINPUT, UINT, void*, UINT*, UINT);
using PFN_NtUserGetRawInputBuffer = UINT(WINAPI*)(RAWINPUT*, UINT*, UINT);
using PFN_NtUserGetAsyncKeyState = SHORT(WINAPI*)(INT);
using PFN_NtUserGetKeyboardState = BOOL(WINAPI*)(BYTE*);
PFN_NtUserPeekMessage o_peek;
PFN_NtUserGetRawInputData o_raw_data;
PFN_NtUserGetRawInputBuffer o_raw_buffer;
PFN_NtUserGetAsyncKeyState o_async;
PFN_NtUserGetKeyboardState o_kbd;

ThreadStats& tstats() { return g_threads[GetCurrentThreadId()]; }

BOOL WINAPI hk_peek(MSG* msg, HWND wnd, UINT lo, UINT hi, UINT flags) {
  BOOL r = o_peek(msg, wnd, lo, hi, flags);
  std::lock_guard lock(g_probe_mutex);
  auto& t = tstats();
  ++t.peek;
  if (r) ++t.peek_msgs;
  if (r && msg && msg->message == WM_INPUT) ++t.wm_input, t.last_input_us = now_us();
  if (t.last_peek_empty) ++t.bursts, t.last_burst_us = now_us();
  t.last_peek_empty = !r;
  return r;
}
UINT WINAPI hk_raw_data(HRAWINPUT h, UINT cmd, void* data, UINT* size, UINT hdr) {
  { std::lock_guard lock(g_probe_mutex); auto& t = tstats(); ++t.raw_data; t.last_input_us = now_us(); }
  return o_raw_data(h, cmd, data, size, hdr);
}
UINT WINAPI hk_raw_buffer(RAWINPUT* data, UINT* size, UINT hdr) {
  { std::lock_guard lock(g_probe_mutex); auto& t = tstats(); ++t.raw_buffer; t.last_input_us = now_us(); }
  return o_raw_buffer(data, size, hdr);
}
SHORT WINAPI hk_async(INT k) {
  { std::lock_guard lock(g_probe_mutex); ++tstats().async; }
  return o_async(k);
}
BOOL WINAPI hk_kbd(BYTE* k) {
  { std::lock_guard lock(g_probe_mutex); ++tstats().kbd; }
  return o_kbd(k);
}

template <typename T>
void probe_hook(const char* fn, T hk, T* orig) {
  if (!iat_hook(GetModuleHandleW(L"user32.dll"), "win32u.dll", fn, reinterpret_cast<void*>(hk),
                reinterpret_cast<void**>(orig)))
    ACO_LOG("reflex-probe: user32 does not import win32u!%s", fn);
}

void probe_install() {
  static bool done = false;
  if (done) return;
  done = true;
  probe_hook("NtUserPeekMessage", hk_peek, &o_peek);
  probe_hook("NtUserGetRawInputData", hk_raw_data, &o_raw_data);
  probe_hook("NtUserGetRawInputBuffer", hk_raw_buffer, &o_raw_buffer);
  probe_hook("NtUserGetAsyncKeyState", hk_async, &o_async);
  probe_hook("NtUserGetKeyboardState", hk_kbd, &o_kbd);
}

void probe_on_present() {
  std::lock_guard lock(g_probe_mutex);
  int64_t now = now_us();
  ++g_probe_frames;
  // Time since the latest input read on any thread, sampled at Present.
  int64_t latest = 0;
  for (auto& [tid, t] : g_threads) latest = std::max(latest, t.last_input_us);
  if (latest) g_since_input_sum += now - latest, ++g_since_input_n;
  if (now - g_probe_last < 2000000) return;
  double frames = g_probe_frames;
  if (g_probe_last) {
    ACO_LOG("reflex-probe: present tid %lu, %.0f frames, latest input read -> present avg %.2f ms",
            GetCurrentThreadId(), frames, g_since_input_n ? g_since_input_sum / 1000.0 / g_since_input_n : -1.0);
    for (auto& [tid, t] : g_threads) {
      if (!(t.peek | t.raw_data | t.raw_buffer | t.async | t.kbd)) continue;
      ACO_LOG("reflex-probe:   tid %5lu peek %6.2f/f msgs %5.2f/f WM_INPUT %5.2f/f bursts %4.2f/f rawdata %5.2f/f "
              "rawbuf %4.2f/f async %5.2f/f kbd %4.2f/f",
              tid, t.peek / frames, t.peek_msgs / frames, t.wm_input / frames, t.bursts / frames, t.raw_data / frames,
              t.raw_buffer / frames, t.async / frames, t.kbd / frames);
    }
  }
  for (auto& [tid, t] : g_threads) {
    ThreadStats fresh;
    fresh.last_peek_empty = t.last_peek_empty;
    fresh.last_burst_us = t.last_burst_us;
    fresh.last_input_us = t.last_input_us;
    t = fresh;
  }
  g_probe_last = now;
  g_probe_frames = 0;
  g_since_input_sum = 0;
  g_since_input_n = 0;
}

void marker(nv::LatencyMarker type, const ReflexOptions& options) {
  if (!S.set_marker || !options.markers) return;
  nv::LatencyMarkerParams p{};
  p.version = nv::kLatencyMarkerVer;
  p.frameID = S.frame_id;
  p.markerType = type;
  S.set_marker(S.dev, &p);
}

} // namespace

void reflex_on_device(ID3D11Device* dev) {
  std::lock_guard lock(S.mutex);
  if (S.dev == dev) return;
  retire_sleeper();
  if (S.sleeping && S.dev) {
    nv::SetSleepModeParams off{};
    off.version = nv::kSetSleepModeVer;
    S.set_sleep_mode(S.dev, &off);
  }
  if (dev) dev->AddRef();
  if (S.dev) S.dev->Release();
  S.dev = dev;
  S.applied_dev = nullptr;
  S.sleeping = S.frame_begun = S.present_begun = false;
  S.stable_frames = 0;
  S.cap_next = 0;
}

void reflex_on_resize() {
  std::lock_guard lock(S.mutex);
  S.stable_frames = 0;  // re-arm once the resized swapchain is stable
  S.frame_begun = false;
  S.cap_next = 0;
}

void reflex_on_present_begin(IDXGISwapChain* sc, const ReflexOptions& options) {
  std::lock_guard lock(S.mutex);
  S.present_begun = false;
  if (sc != S.swapchain) {  // new swapchain: re-arm after it has been stable for a while
    S.swapchain = sc;
    S.stable_frames = 0;
    S.frame_begun = false;
    S.cap_next = 0;
  }
  if (S.stable_frames < kArmFrames) {
    ++S.stable_frames;
    return;
  }
  if (options.probe) {
    probe_install();
    probe_on_present();
  }
  if (!S.dev || (!S.available && options.mode == "off") || !load()) return;
  apply_mode(options);
  if (!S.sleeping) return;
  if (!S.frame_begun) {  // first frame after enabling: no sleep happened yet
    marker(nv::SIMULATION_START, options);
    S.frame_begun = true;
  }
  if (options.full_markers) {
    marker(nv::SIMULATION_END, options);
    marker(nv::RENDERSUBMIT_START, options);
    marker(nv::RENDERSUBMIT_END, options);
  }
  marker(nv::PRESENT_START, options);
  S.present_begun = true;
}

// Reflex sleep at the start of the render thread's next frame: the driver (VK_NV_low_latency2 via
// DXVK) delays us just enough that the frame's GPU work arrives as the GPU frees up, which drains
// the render queue. Frames are delimited for the driver with markers, one app frame per Present
// (SIMULATION_START right after the sleep ... PRESENT_END). Without markers DXVK has to make the
// sleep wait for its CS thread to finish the previous frame, which costs throughput when CPU-bound.
// [reflex] limiter=cpu: our own frame cap on the render thread (independent of the driver's Reflex
// limiter, and of whether Reflex is on). Frame starts are kept on a fixed grid of 1/fps_limit; if the
// game falls behind by more than a frame the grid restarts from now (no catch-up bursts).
std::atomic<uint64_t> g_wait_us{0};  // reflex_wait_us()

void cpu_limit(const ReflexOptions& options) {
  const float limit = effective_limit(options);
  // limiter=driver needs Reflex sleeping; without it (mode=off, or not armed yet) we enforce the cap.
  if ((!cpu_limiter(options) && S.present_begun) || limit <= 0) {
    S.cap_next = 0;
    return;
  }
  const waits::Scope timer(waits::Site::reflex);
  int64_t interval = static_cast<int64_t>(1e6 / limit);
  int64_t now = now_us();
  if (!S.cap_next || now - S.cap_next > interval) S.cap_next = now;
  for (;;) {
    int64_t left = S.cap_next - now_us();
    if (left <= 0) break;
    if (left > 1500) Sleep(static_cast<DWORD>((left - 1000) / 1000));
    else YieldProcessor();
  }
  S.cap_next += interval;
  g_wait_us += uint64_t(now_us() - now);
}

// The NVIDIA driver can get stuck holding every frame until 100 ms after the last one, at any load,
// cap or vsync setting: 10 fps on an idle GPU (driver 620.85.02, SDR and HDR). One queue submit by a
// Vulkan layer that carries the frame's present ID starts it (docs/ANVIL11_HDR.md, "Reflex stuck at
// 10 fps"). When the sleep takes most of the frame below 15 fps for two seconds, the sleep mode goes
// off for a second and a half. If the game then runs at least twice as fast, Reflex stays off for the
// session (the frame cap still holds): turned on again, the driver holds at once (Syndicate r59, r60).
void hold_check() {
  if (S.hold == State::Hold::done || S.stalled) return;
  const int64_t now = now_us();
  if (!S.hold_since || now - S.hold_since > 5000000) {
    S.hold_since = now;
    S.hold_frames = S.hold_slow = 0;
    S.hold_sleep_ms = 0;
    return;
  }
  ++S.hold_frames;
  const double ms = (now - S.hold_since) / 1000.0;
  if (S.hold == State::Hold::watch) {
    if (ms < 1000) return;
    const bool slow = S.sleeping && S.hold_frames * 1000.0 / ms < 15 && S.hold_sleep_ms > 0.6 * ms;
    S.hold_slow = slow ? S.hold_slow + 1 : 0;
    S.hold_fps = S.hold_frames * 1000.0 / ms;
    if (S.hold_slow >= 2) {
      S.hold = State::Hold::trial;
      ACO_LOG("reflex: the driver's sleep holds the game at %.0f fps; trying without it", S.hold_fps);
    }
  } else {
    if (ms < 1500) return;
    const double fps = S.hold_frames * 1000.0 / ms;
    if (fps >= 2 * S.hold_fps) {
      S.hold = State::Hold::done;
      S.stalled = true;  // the sleep mode is off
      ACO_LOG("reflex: %.0f fps without the driver's sleep, %.0f with it: Reflex stays off for this session", fps, S.hold_fps);
    } else {
      S.hold = State::Hold::done;
      ACO_LOG("reflex: %.0f fps without the driver's sleep, %.0f with it: keeping Reflex", fps, S.hold_fps);
    }
    S.hold_slow = 0;
  }
  S.hold_since = now;
  S.hold_frames = 0;
  S.hold_sleep_ms = 0;
}

void reflex_on_present_end(const ReflexOptions& options, bool presented) {
  std::lock_guard lock(S.mutex);
  if (S.present_begun) marker(nv::PRESENT_END, options);
  if (!presented) {
    S.frame_begun = S.present_begun = false;
    S.stable_frames = 0;
    S.cap_next = 0;
    ++S.frame_id;
    return;
  }
  cpu_limit(options);
  hold_check();
  if (!S.present_begun || S.stalled) return;
  ++S.frame_id;
  int64_t t0 = now_us();
  // Generous: a legitimate sleep is at most about one frame (or one fps_limit interval).
  float limit = effective_limit(options);
  DWORD timeout = 500 + (limit > 0 ? static_cast<DWORD>(2000.0f / limit) : 0);
  last_step(Step::sleep, uint32_t(S.frame_id));
  SleepResult r = sleep_with_watchdog(timeout);
  last_step(Step::slept, uint32_t(r));
  if (r != SleepResult::ok) {
    if (r == SleepResult::unavailable) {
      S.stalled = true;
      S.sleeping = false;
      ACO_LOG("reflex: cannot create sleep worker; using the CPU cap");
    } else if (r == SleepResult::overrun) {
      S.overrun_since = t0;
      S.overrun_skips = 0;
      ++S.overruns;
      ACO_LOG("reflex: sleep did not return within %lu ms (hitch?); not sleeping until it does", timeout);
    } else {
      ++S.overrun_skips;
      int64_t waited = (now_us() - S.sleep_started) / 1000;
      if (waited > kHangMs) {
        // A real hang: switch the sleep mode off (may release the driver's wait), replace the sleeper
        // and re-arm (apply_mode re-applies the mode on the next present) - or give up.
        ++S.hangs;
        nv::SetSleepModeParams off{};
        off.version = nv::kSetSleepModeVer;
        nv::Status st = S.set_sleep_mode(S.dev, &off);
        S.sleeping = false;
        S.applied_dev = nullptr;
        S.stalled = S.hangs >= kMaxHangs;
        retire_sleeper();
        ACO_LOG("reflex: sleep hung for %lld ms (hang %u of %u; SetSleepMode off -> %d); %s", static_cast<long long>(waited),
                S.hangs, kMaxHangs, st, S.stalled ? "Reflex disabled for this session" : "re-arming with a new sleeper");
      }
    }
    marker(nv::SIMULATION_START, options);  // the frame goes on without a sleep
    S.frame_begun = true;
    return;
  }
  if (S.overrun_since) {
    ACO_LOG("reflex: sleeping again (the overrun sleep returned; %u frames went without a sleep, %.0f ms)",
            S.overrun_skips, (t0 - S.overrun_since) / 1000.0);
    S.overrun_since = 0;
  }
  int64_t t1 = now_us();
  marker(nv::SIMULATION_START, options);
  S.frame_begun = true;
  S.sleep_ms_sum += (t1 - t0) / 1000.0;
  S.hold_sleep_ms += (t1 - t0) / 1000.0;
  g_wait_us += uint64_t(t1 - t0);
  ++S.sleeps;
  if (t1 - S.last_report >= 2000000) {
    if (S.last_report)
      ACO_LOG("perf: reflex sleep avg %.2f ms over %u frames (overruns %u, hangs %u)", S.sleep_ms_sum / S.sleeps,
              S.sleeps, S.overruns, S.hangs);
    S.last_report = t1;
    S.sleep_ms_sum = 0;
    S.sleeps = 0;
  }
}


unsigned long long reflex_wait_us() { return g_wait_us.load(); }

} // namespace aco

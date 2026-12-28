#include "ports/bifrost_pacer.h"

#include <algorithm>
#include <cmath>

#include "core/hook.h"
#include "core/log.h"
#include "core/vtidx.h"
#include "ports/bifrost_dual.h"
#include "ports/bifrost_eye.h"
#include "ports/bifrost_guides.h"
#include "ports/bifrost_present.h"
#include "ports/bifrost_scene.h"
#include "ports/bifrost_trace.h"
#include "ports/bifrost_wide.h"

using Microsoft::WRL::ComPtr;
namespace port {
extern const size_t current_index;
}
namespace bifrost {
namespace {
using GetBuffer = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, REFIID, void**);
using CurrentIndex = UINT(WINAPI*)(IDXGISwapChain3*);
ComPtr<ID3D12Resource> physical_buffer(IDXGISwapChain* chain, UINT index) {
  ComPtr<ID3D12Resource> out;
  aco::orig<std::remove_pointer_t<GetBuffer>>(chain, aco::vt::SwapChain_GetBuffer)(chain, index, IID_PPV_ARGS(&out));
  return out;
}
UINT physical_index(IDXGISwapChain* chain) {
  ComPtr<IDXGISwapChain3> sc;
  if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&sc)))) return 0;
  return aco::orig<std::remove_pointer_t<CurrentIndex>>(sc.Get(), port::current_index)(sc.Get());
}
// pace=smooth's relax (docs/FRAME_GENERATION.md, "Frame pacing and generated-frame timing"): the
// first generated frame is held until one step after the previous real present, minus half of how
// early it is, so a delay never sticks.
constexpr double relax = 0.5;
}  // namespace

bool Pacer::wanted() {
  if (!option(L"fg", L"present_thread", 1)) return false;
  if (guides::supported) return guides::wanted() && (!eye::enabled() || dual::enabled());
  return !eye::enabled();
}

Pacer::Pacer(ID3D12CommandQueue* game, ID3D12CommandQueue* present, RealPresent real)
    : game_queue(game), present_queue(present), real_present(real) {
  dual::Internal internal;  // no second copy of its lists
  if (FAILED(game->GetDevice(IID_PPV_ARGS(&device))) ||
      FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&present_fence))) ||
      FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&frame_fence))))
    return;
  for (auto& slot : slots)
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator.Get(), nullptr,
                                         IID_PPV_ARGS(&slot.list))) ||
        FAILED(slot.list->Close()))
      return;
  // Timestamps: two per frame on the game queue, then one per traced present on the present queue.
  const UINT count = 2 * stamp_frames + stamp_presents;
  D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, count, 0};
  D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
  D3D12_RESOURCE_DESC bd{};
  bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bd.Width = count * sizeof(UINT64);
  bd.Height = bd.DepthOrArraySize = bd.MipLevels = bd.SampleDesc.Count = 1;
  bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  UINT64 frequency{};
  void* mapped{};
  if (SUCCEEDED(game->GetTimestampFrequency(&frequency)) && frequency &&
      SUCCEEDED(device->CreateQueryHeap(&qd, IID_PPV_ARGS(&stamps))) &&
      SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                IID_PPV_ARGS(&stamp_buffer))) &&
      SUCCEEDED(stamp_buffer->Map(0, nullptr, &mapped))) {
    stamp_values = static_cast<const UINT64*>(mapped);
    ticks_per_us = double(frequency) / 1e6;
  } else {
    stamps.Reset();
  }
  ok = true;
  thread = std::thread([this] { loop(); });
  ACO_LOG("Bifrost: presenting from Bifrost's own thread and queue (timestamps %s)", stamp_values ? "on" : "off");
}
Pacer::~Pacer() {
  if (thread.joinable()) {
    {
      std::lock_guard guard(jobs_lock);
      stop = true;
      jobs.clear();  // the swapchain is going away: nothing queued is presented to it
    }
    jobs_changed.notify_all();
    thread.join();
  }
  if (present_fence) wait_fence(present_fence.Get(), present_value, nullptr, 1000);
  // The game draws into our buffers, on its own queue. A leak is better than memory that goes while the GPU writes it.
  if (!proxies.empty() && !game_done()) new auto(std::move(proxies));
}

HRESULT Pacer::get_buffer(IDXGISwapChain* chain, UINT index, REFIID iid, void** out) {
  if (!out) return E_POINTER;
  *out = nullptr;
  DXGI_SWAP_CHAIN_DESC d{};
  HRESULT hr = chain->GetDesc(&d);
  if (FAILED(hr)) return hr;
  if (index >= d.BufferCount) return DXGI_ERROR_INVALID_CALL;
  if (proxies.size() != d.BufferCount) {
    proxies.assign(d.BufferCount, nullptr);
    proxy_read.assign(d.BufferCount, 0);
    game_index %= d.BufferCount;
  }
  if (!proxies[index]) {
    dual::Internal internal;  // the right eye's comes from dual::backbuffers
    auto physical = physical_buffer(chain, index);
    if (!physical) return DXGI_ERROR_INVALID_CALL;
    auto desc = physical->GetDesc();
    if (dual::enabled()) {
      // The game renders one eye; pairs are packed from its buffers with a shader.
      if (wide::attached(chain)) desc.Width /= 2;
      desc.Flags &= ~D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
      std::lock_guard guard(record);
      if (!open_pack(desc.Format)) return E_FAIL;
    }
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    hp.CreationNodeMask = hp.VisibleNodeMask = 1;
    if (FAILED(hr = device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_PRESENT,
                                                    nullptr, IID_PPV_ARGS(&proxies[index]))))
      return hr;
    proxies[index]->SetName(L"Bifrost game backbuffer");
  }
  return proxies[index]->QueryInterface(iid, out);
}
ID3D12Resource* Pacer::game_buffer() const {
  return game_index < proxies.size() ? proxies[game_index].Get() : nullptr;
}
void Pacer::advance(IDXGISwapChain*) {
  if (proxies.empty()) return;
  game_index = (game_index + 1) % proxies.size();
  const auto read = proxy_read[game_index];
  if (read > present_fence->GetCompletedValue()) game_queue->Wait(present_fence.Get(), read);
}
bool Pacer::settle() {
  if (!join(0, 2000)) {
    ACO_LOG("Bifrost: the present thread is still busy after 2 s: what it reads stays");
    return false;
  }
  std::lock_guard guard(record);
  return reached(present_fence.Get(), present_value);
}
bool Pacer::reached(ID3D12Fence* fence, UINT64 value, int ms) {
  if (fence->GetCompletedValue() >= value) return true;
  HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  const bool done = event && wait_fence(fence, value, event, DWORD(ms));
  if (done) CloseHandle(event);  // after a timeout the fence still holds it
  return done;
}
bool Pacer::game_done() {
  UINT64 value{};
  {
    std::lock_guard guard(record);
    if (!frame_fence || FAILED(game_queue->Signal(frame_fence.Get(), value = ++frame_value))) return false;
  }
  return reached(frame_fence.Get(), value);
}
bool Pacer::release_buffers(int ms) {
  UINT64 game{};
  {
    std::lock_guard guard(record);
    if (!frame_fence || FAILED(game_queue->Signal(frame_fence.Get(), game = ++frame_value))) return false;
  }
  const int64_t start = now_us();
  const auto spent = [&] { return int((now_us() - start) / 1000); };
  const auto slice = [&] { return std::clamp(ms - spent(), 0, 2000); };
  for (bool told = false;; told = true) {
    const char* busy = nullptr;
    if (!join(0, slice())) {
      busy = "a present call hasn't returned";
    } else {
      UINT64 value;
      {
        std::lock_guard guard(record);
        value = present_value;
      }
      if (!reached(present_fence.Get(), value, slice())) busy = "the present queue is still at work";
      else if (!reached(frame_fence.Get(), game, slice())) busy = "the game's queue is still at work";
    }
    if (!busy) {
      if (told) ACO_LOG("Bifrost: the resize goes on after %d ms", spent());
      break;
    }
    if (spent() >= ms) {
      ACO_LOG("Bifrost: a resize has waited %d ms: %s. Its buffers stay", spent(), busy);
      return false;
    }
    if (!told) ACO_LOG("Bifrost: a resize has waited %d ms: %s. Waiting up to %d ms", spent(), busy, ms);
  }
  std::lock_guard guard(record);
  swap_buffers.clear();
  proxies.clear();
  proxy_read.clear();
  game_index = 0;
  return true;
}
void Pacer::guard_set(int set) {
  const auto read = set_read[set].load();
  if (read > present_fence->GetCompletedValue()) game_queue->Wait(present_fence.Get(), read);
}

ID3D12GraphicsCommandList* Pacer::begin() {
  auto& slot = slots[slot_index++ % slots.size()];
  if (!wait_fence(present_fence.Get(), slot.done, nullptr, 0)) return nullptr;
  if (FAILED(slot.allocator->Reset()) || FAILED(slot.list->Reset(slot.allocator.Get(), nullptr))) return nullptr;
  return slot.list.Get();
}
UINT64 Pacer::submit() {
  auto& slot = slots[(slot_index - 1) % slots.size()];
  if (FAILED(slot.list->Close())) return 0;
  ID3D12CommandList* lists[]{slot.list.Get()};
  present_queue->ExecuteCommandLists(1, lists);
  present_queue->Signal(present_fence.Get(), ++present_value);
  return slot.done = present_value;
}
ID3D12Resource* Pacer::swap_buffer(IDXGISwapChain* chain) {
  const UINT index = physical_index(chain);
  if (swap_buffers.size() <= index) swap_buffers.resize(index + 1);
  if (!swap_buffers[index]) swap_buffers[index] = physical_buffer(chain, index);
  return swap_buffers[index].Get();
}
// Without an event there is no limit: `ms` counts only with one.
bool Pacer::wait_fence(ID3D12Fence* fence, UINT64 value, HANDLE event, DWORD ms) {
  if (fence->GetCompletedValue() >= value) return true;
  if (!event) return SUCCEEDED(fence->SetEventOnCompletion(value, nullptr)) && fence->GetCompletedValue() >= value;
  // An earlier wait that timed out can leave the event set: only the fence's value is trusted
  // (docs/FRAME_GENERATION.md, "Stale generated frames after GPU contention").
  const int64_t deadline = now_us() + int64_t(ms) * 1000;
  if (FAILED(fence->SetEventOnCompletion(value, event))) return false;
  while (fence->GetCompletedValue() < value) {
    const int64_t left = deadline - now_us();
    if (left <= 0) return false;
    WaitForSingleObject(event, DWORD(left / 1000 + 1));
  }
  return true;
}

bool Pacer::open_pack(DXGI_FORMAT format) {
  wait_fence(present_fence.Get(), present_value, nullptr, 2000);  // a new format replaces the pipeline
  D3D12_DESCRIPTOR_HEAP_DESC views{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, UINT(2 * slots.size()),
                                   D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE},
      targets{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, UINT(slots.size())};
  packs = (pack_views || SUCCEEDED(device->CreateDescriptorHeap(&views, IID_PPV_ARGS(&pack_views)))) &&
          (pack_targets || SUCCEEDED(device->CreateDescriptorHeap(&targets, IID_PPV_ARGS(&pack_targets)))) &&
          pack.open(device.Get(), format);
  if (!packs) ACO_LOG("Bifrost: the present thread can't pack the two eyes");
  return packs;
}
void Pacer::put(ID3D12GraphicsCommandList* list, ID3D12Resource* bb, ID3D12Resource* const (&eyes)[2],
                D3D12_RESOURCE_STATES state, const EyePack::Display* display) {
  if (!display) {
    transition(list, eyes[0], state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(list, bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyResource(bb, eyes[0]);
    transition(list, bb, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
    transition(list, eyes[0], D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    return;
  }
  if (!packs) return;
  const UINT slot = UINT((slot_index - 1) % slots.size());  // begin()'s: free, so its views are too
  const auto view_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  auto cpu = pack_views->GetCPUDescriptorHandleForHeapStart(), target = pack_targets->GetCPUDescriptorHandleForHeapStart();
  auto gpu = pack_views->GetGPUDescriptorHandleForHeapStart();
  cpu.ptr += SIZE_T(2 * slot) * view_size;
  gpu.ptr += UINT64(2 * slot) * view_size;
  target.ptr += SIZE_T(slot) * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  const unsigned count = eyes[1] == eyes[0] ? 1 : 2;
  for (auto* eye : eyes) {
    device->CreateShaderResourceView(eye, nullptr, cpu);
    cpu.ptr += view_size;
  }
  device->CreateRenderTargetView(bb, nullptr, target);
  for (unsigned i = 0; i < count; ++i) transition(list, eyes[i], state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  transition(list, bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
  const auto size = bb->GetDesc();
  pack.draw(list, pack_views.Get(), gpu, target, UINT(size.Width), size.Height, *display);
  transition(list, bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
  for (unsigned i = 0; i < count; ++i) transition(list, eyes[i], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, state);
}

HRESULT Pacer::present_now(IDXGISwapChain* chain, UINT interval, UINT flags, int64_t arrive, ID3D12Resource* right,
                           const EyePack::Display* display) {
  dual::Internal internal;
  join(0);
  auto* proxy = game_buffer();
  if (!proxy) return real_present(chain, interval, flags);
  {
    std::lock_guard guard(record);
    game_queue->Signal(frame_fence.Get(), ++frame_value);
    present_queue->Wait(frame_fence.Get(), frame_value);
    // The buffer first: a list that was begun has to be closed.
    auto* bb = swap_buffer(chain);
    auto* list = bb ? begin() : nullptr;
    if (!list) return real_present(chain, interval, flags);
    put(list, bb, {proxy, right ? right : proxy}, D3D12_RESOURCE_STATE_PRESENT, display);
    proxy_read[game_index] = submit();
  }
  const int event = trace::begin('N', 0, arrive, 0, 1, 0, 0);
  const int64_t call = now_us();
  const HRESULT hr = real_present(chain, interval, flags);
  const int64_t ret = now_us();
  trace::end(event, call, ret);
  aco::frame_metrics_present(aco::FrameKind::alone, arrive, call, ret);
  // The present thread is idle: the next generated frame starts a new interval chain.
  last_produced = last_real_call = 0;
  prev_call = 0;
  ++plain;
  return hr;
}

void Pacer::enqueue(const Job& job) {
  {
    std::lock_guard guard(jobs_lock);
    jobs.push_back(job);
  }
  jobs_changed.notify_all();
}
bool Pacer::join(size_t outstanding, int ms) {
  std::unique_lock guard(jobs_lock);
  auto done = [&] { return jobs.size() + size_t(active) <= outstanding; };
  if (done()) return true;
  const int64_t start = now_us();
  const bool joined = jobs_changed.wait_for(guard, std::chrono::milliseconds(ms), done);
  join_total += now_us() - start;
  ++join_count;
  return joined;
}
bool Pacer::behind() {
  std::lock_guard guard(jobs_lock);
  if (jobs.empty()) return false;
  const auto& next = jobs.front();
  return next.fence->GetCompletedValue() >= (next.generated_count ? next.ready[0] : next.real_ready);
}
int Pacer::stamp_slot() {
  if (!stamp_values) return -1;
  return next_frame_stamp++ % stamp_frames;
}
void Pacer::stamp(ID3D12GraphicsCommandList* list, int slot, int which) {
  if (slot < 0 || !stamps) return;
  const UINT index = UINT(slot * 2 + which);
  list->EndQuery(stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index);
  list->ResolveQueryData(stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index, 1, stamp_buffer.Get(), index * sizeof(UINT64));
}
bool Pacer::gpu_us(UINT64 ticks, int64_t* out) {
  static LARGE_INTEGER qpf = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return f;
  }();
  UINT64 gpu{}, cpu{};
  if (!ticks || ticks_per_us <= 0 || FAILED(present_queue->GetClockCalibration(&gpu, &cpu)) || !gpu) return false;
  const double cpu_us = double(cpu) * 1e6 / double(qpf.QuadPart);
  *out = int64_t(cpu_us + double(int64_t(ticks - gpu)) / ticks_per_us);
  return true;
}
void Pacer::trace_poll() {
  trace::poll(
      [this] {
        join(0);
        wait_fence(present_fence.Get(), present_value, nullptr, 2000);
      },
      [this](int event) -> int64_t {
        if (!stamp_values || event < 0 || event >= stamp_presents) return 0;
        int64_t us = 0;
        return gpu_us(stamp_values[2 * stamp_frames + event], &us) ? us : 0;
      });
}

void Pacer::loop() {
  dual::Internal internal;
  HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  for (;;) {
    Job job;
    {
      std::unique_lock guard(jobs_lock);
      jobs_changed.wait(guard, [this] { return stop || !jobs.empty(); });
      if (jobs.empty()) break;
      job = jobs.front();
      jobs.pop_front();
      active = true;
    }
    run(job, event);
    {
      std::lock_guard guard(jobs_lock);
      active = false;
    }
    jobs_changed.notify_all();
  }
  CloseHandle(event);
}

int64_t Pacer::show(const Job& job, ID3D12Resource* const (&source)[2], D3D12_RESOURCE_STATES state, UINT64 ready, char kind,
                    aco::FrameKind reported, int gi, int64_t step, HRESULT& hr) {
  int stamp = -1;
  {
    std::lock_guard guard(record);
    present_queue->Wait(job.fence, ready);
    auto* bb = swap_buffer(job.chain);
    auto* list = bb ? begin() : nullptr;
    if (!list) {
      last_status = hr = DXGI_ERROR_DEVICE_RESET;
      return now_us();
    }
    put(list, bb, source, state, job.pair ? &job.display : nullptr);
    const int event = trace::begin(kind, job.frame, job.arrive, gi, int(job.multiplier), step, interval_us);
    if (event >= 0 && event < stamp_presents && stamps) {
      stamp = 2 * stamp_frames + event;
      list->EndQuery(stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(stamp));
      list->ResolveQueryData(stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(stamp), 1, stamp_buffer.Get(),
                             UINT64(stamp) * sizeof(UINT64));
    }
    submit();
    const int64_t call = now_us();
    hr = real_present(job.chain, job.interval, job.flags);
    const int64_t ret = now_us();
    trace::end(event, call, ret);
    aco::frame_metrics_present(reported, job.arrive, call, ret);
    if (prev_call && call - prev_call < 100000) {
      const double gap = double(call - prev_call) / 1000;
      gap_sum += gap;
      gap_sq += gap * gap;
      gap_max = std::max(gap_max, gap);
      ++gaps;
    }
    prev_call = call;
    (kind == 'G' ? shown_generated : shown_real)++;
    if (FAILED(hr) || hr != S_OK) last_status = hr;
    return call;
  }
}

void Pacer::run(const Job& job, HANDLE event) {
  HRESULT hr = S_OK;
  const unsigned n = job.generated_count;
  int64_t step = 0, prev = 0;
  unsigned shown = 0;
  auto hold = [&](int64_t from, int64_t target) {
    if (target <= from) return;
    if (behind()) {  // the next frame is already done: catch up
      target = from + (target - from) / 2;
      ++catchups;
    }
    if (target - from < 2 * std::max<int64_t>(step, 1)) wait_until(target);
  };
  for (unsigned k = 0; k < n; ++k) {
    if (k == 0 && job.fence->GetCompletedValue() >= job.ready[0]) ++late;
    if (!wait_fence(job.fence, job.ready[k], event, 100)) {
      dropped += n - k;
      break;
    }
    const int64_t t_ready = now_us();
    if (k == 0) {
      // The real-frame interval from the GPU: when the game's frame was done (start of the evaluation),
      // frame to frame. Independent of this thread's own waits and of the game thread's.
      int64_t produced = t_ready;
      bool on_gpu = false;
      if (job.stamp >= 0) {
        const UINT64 start = stamp_values[job.stamp * 2], end = stamp_values[job.stamp * 2 + 1];
        if (start && end >= start) {
          produced = int64_t(double(start) / ticks_per_us);
          on_gpu = true;
          dlssg_us += double(end - start) / ticks_per_us;
          ++dlssg_n;
        }
      }
      if (job.continued && last_produced && on_gpu == produced_on_gpu && job.frame == last_frame + 1) {
        double dt = double(produced - last_produced);
        dt = std::max(dt, 1000.0);
        if (interval_us > 0) dt = std::min(dt, 2.5 * double(interval_us));
        interval_us = interval_us > 0 ? int64_t(0.9 * double(interval_us) + 0.1 * dt) : int64_t(std::min(dt, 50000.0));
      }
      last_produced = produced;
      produced_on_gpu = on_gpu;
      last_frame = job.frame;
      step = interval_us > 0 ? std::min<int64_t>(interval_us, 50000) / job.multiplier : 0;
      current_step = step;
    }
    if (step > 0) {
      if (k == 0) {
        if (last_real_call)
          hold(t_ready, last_real_call + step - int64_t(relax * double(last_real_call + step - t_ready)));
      } else {
        hold(now_us(), prev + step);
      }
    }
    prev = show(job, job.generated[k], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, job.ready[k], 'G',
                aco::FrameKind::generated, int(k) + 1, step, hr);
    ++shown;
  }
  if (!n) {
    // A frame whose history was reset: no generated frame, no interval.
    last_produced = 0;
  }
  if (shown && step > 0) hold(now_us(), prev + step);
  wait_fence(job.fence, job.real_ready, event, 100);
  last_real_call = show(job, job.real, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, job.real_ready, 'R',
                        shown ? aco::FrameKind::real : aco::FrameKind::alone, 0, step, hr);
  {
    std::lock_guard guard(record);
    set_read[job.set] = present_value;
  }
  report(now_us());
}

void Pacer::report(int64_t now) {
  if (!report_at) report_at = now;
  if (now - report_at < 5000000) return;
  const double seconds = double(now - report_at) / 1e6;
  const double mean = gaps ? gap_sum / gaps : 0;
  const double sd = gaps ? std::sqrt(std::max(0.0, gap_sq / gaps - mean * mean)) : 0;
  const unsigned joins = join_count.exchange(0);
  const int64_t joined = join_total.exchange(0), limited = limiter_total.exchange(0);
  const double frames = std::max(1u, shown_real);
  ACO_LOG(
      "Bifrost: FG presents %.1f/s (%.1f real), interval %.2f ms sd %.2f max %.1f, step %.2f ms, real interval %.1f ms, "
      "%s %.2f ms; late %u, caught up %u, dropped %u; game waited %u times %.2f ms/frame, limiter %.2f ms/frame, "
      "%u frames without generation",
      (shown_real + shown_generated) / seconds, shown_real / seconds, mean, sd, gap_max, current_step / 1000.0,
      interval_us / 1000.0, label.load(), dlssg_n ? dlssg_us / dlssg_n / 1000 : 0.0, late, catchups, dropped, joins,
      joined / 1000.0 / frames, limited / 1000.0 / frames, plain.exchange(0));
  report_at = now;
  shown_real = shown_generated = dropped = late = catchups = gaps = dlssg_n = 0;
  gap_sum = gap_sq = gap_max = dlssg_us = 0;
}
}  // namespace bifrost

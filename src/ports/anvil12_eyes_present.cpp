// The present thread for frame generation in 3D (anvil12_eyes_present.h). Everything here goes past the base's hooks: nothing of it is repeated for the
// right eye. Only the buffers that the game draws into are made as if by the game, so that they get their copy.
#include "ports/anvil12_eyes_present.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include "core/log.h"
#include "ports/anvil12_eyes_hook.h"

namespace anvil12::eyes {
namespace {
using D = ID3D12Device;
using L = ID3D12GraphicsCommandList;
using Q = ID3D12CommandQueue;
constexpr auto rest = D3D12_RESOURCE_STATE_PRESENT, from = D3D12_RESOURCE_STATE_COPY_SOURCE, to = D3D12_RESOURCE_STATE_COPY_DEST;
// How much of the distance to its place the first generated picture gives up when it is early, so that a delay never stays (Bifrost's).
constexpr double relax = .5;
// A frame that takes longer than this isn't spread any further: what a display with 40 pictures a second leaves of them, and never less than 10 a second.
int64_t longest(unsigned multiplier) { return std::max(100000, 25000 * int(multiplier)); }

ComPtr<ID3D12Resource> buffer_of(IDXGISwapChain* chain, UINT index) {
  ComPtr<ID3D12Resource> r;
  real<&IDXGISwapChain::GetBuffer>(chain, index, __uuidof(ID3D12Resource), reinterpret_cast<void**>(r.GetAddressOf()));
  return r;
}
// Only the fence's value counts: an earlier wait that ran out of time leaves its event set later.
bool reached(ID3D12Fence* fence, UINT64 value, DWORD ms, HANDLE event = nullptr) {
  const auto there = [&] { const auto now = fence->GetCompletedValue(); return now != ~0ull && now >= value; };
  if (there()) return true;
  if (!ms) return false;
  const int64_t end = now_us() + int64_t(ms) * 1000;
  if (event && FAILED(fence->SetEventOnCompletion(value, event))) return false;
  while (!there()) {
    const int64_t left = end - now_us();
    if (left <= 0 || fence->GetCompletedValue() == ~0ull) return false;
    if (event) WaitForSingleObject(event, DWORD(left / 1000 + 1));
    else Sleep(1);
  }
  return true;
}
void change(L* list, std::initializer_list<ID3D12Resource*> all, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
  D3D12_RESOURCE_BARRIER x[2]{};
  UINT n = 0;
  for (auto* r : all) x[n++].Transition = {r, 0, a, b};
  real<&L::ResourceBarrier>(list, n, x);
}
}  // namespace

int64_t now_us() {
  static const int64_t hz = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f.QuadPart; }();
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  return c.QuadPart / hz * 1000000 + c.QuadPart % hz * 1000000 / hz;
}
void wait_until(int64_t us) {
  for (int64_t left; (left = us - now_us()) > 0;)
    if (left > 2000) Sleep(DWORD((left - 1500) / 1000));
    else YieldProcessor();
}

Presenter::Presenter(Q* game) : game_(game) {
  Alone alone(nullptr);
  const D3D12_COMMAND_QUEUE_DESC wanted{D3D12_COMMAND_LIST_TYPE_DIRECT};
  if (FAILED(game->GetDevice(IID_PPV_ARGS(&device_))) || FAILED(real<&D::CreateCommandQueue>(device_.Get(), &wanted, IID_PPV_ARGS(&own_))) ||
      FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&shown_))) || FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&drawn_))))
    return;
  own_->SetName(L"Second eye: present thread");
  for (auto& s : slots_)
    if (FAILED(real<&D::CreateCommandAllocator>(device_.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator))) ||
        FAILED(real<&D::CreateCommandList>(device_.Get(), 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, s.allocator.Get(), nullptr, IID_PPV_ARGS(&s.list))) || FAILED(real<&L::Close>(s.list.Get())))
      return;
  constexpr UINT stamps = stamp_slots * marks;
  const D3D12_QUERY_HEAP_DESC q{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, stamps, 0};
  const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_READBACK};
  D3D12_RESOURCE_DESC b{};
  b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, b.Width = stamps * 8, b.Height = b.DepthOrArraySize = b.MipLevels = 1, b.SampleDesc.Count = 1, b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  UINT64 hz{};
  void* mapped{};
  if (SUCCEEDED(game->GetTimestampFrequency(&hz)) && hz && SUCCEEDED(real<&D::CreateQueryHeap>(device_.Get(), &q, IID_PPV_ARGS(&stamps_))) &&
      SUCCEEDED(real<&D::CreateCommittedResource>(device_.Get(), &where, D3D12_HEAP_FLAG_NONE, &b, to, nullptr, IID_PPV_ARGS(&stamp_buffer_))) && SUCCEEDED(stamp_buffer_->Map(0, nullptr, &mapped)))
    stamp_values_ = static_cast<const UINT64*>(mapped), ticks_per_us_ = double(hz) / 1e6;
  if (stamp_values_ && SUCCEEDED(real<&D::CreateCommandAllocator>(device_.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&mark_memory_))))
    for (int i = 0; i < stamp_slots; ++i) {
      ComPtr<L> l;
      if (FAILED(real<&D::CreateCommandList>(device_.Get(), 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, mark_memory_.Get(), nullptr, IID_PPV_ARGS(&l)))) break;
      stamp(l.Get(), i, Mark::game);
      if (SUCCEEDED(real<&L::Close>(l.Get()))) mark_lists_[size_t(i)] = l;
    }
  ok_ = true;
  thread_ = std::thread([this] { loop(); });
}
Presenter::~Presenter() {
  if (thread_.joinable()) {
    {
      std::lock_guard guard(jobs_lock_);
      stop_ = true, jobs_.clear();  // the swapchain goes: nothing more is shown on it
    }
    changed_.notify_all();
    thread_.join();
  }
  if (!ok_) return;
  // The game draws into our buffers and we read them. If either queue isn't done, the memory stays: a leak is better than a card that hangs.
  bool done = reached(shown_.Get(), shown_value_, 2000);
  if (SUCCEEDED(game_->Signal(drawn_.Get(), ++drawn_value_))) done &= reached(drawn_.Get(), drawn_value_, 2000);
  if (done) return;
  ACO_LOG("eyes: the present thread's memory stays, because the card isn't done with it");
  new auto(std::move(buffers_)), new auto(std::move(swap_buffers_)), new auto(std::move(slots_)), new auto(std::move(stamp_buffer_)), new auto(std::move(stamps_)), new auto(std::move(mark_lists_)), new auto(std::move(mark_memory_)), new auto(std::move(own_));
}

HRESULT Presenter::get_buffer(UINT index, REFIID iid, void** out) {
  if (!out) return E_POINTER;
  *out = nullptr;
  DXGI_SWAP_CHAIN_DESC d{};
  if (const auto hr = chain_->GetDesc(&d); FAILED(hr)) return hr;
  if (index >= d.BufferCount) return DXGI_ERROR_INVALID_CALL;
  if (buffers_.size() != d.BufferCount) buffers_.assign(d.BufferCount, nullptr), read_.assign(d.BufferCount, 0), index_ %= d.BufferCount;
  if (!buffers_[index]) {
    const auto shown = buffer_of(chain_, index);
    if (!shown) return DXGI_ERROR_INVALID_CALL;
    auto wanted = shown->GetDesc();
    wanted.Flags &= ~D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
    const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_DEFAULT};
    const int alone = std::exchange(t_alone, 0);  // as if the game made it: the base keeps its record and makes its copy
    const auto hr = device_->CreateCommittedResource(&where, D3D12_HEAP_FLAG_NONE, &wanted, rest, nullptr, IID_PPV_ARGS(&buffers_[index]));
    t_alone = alone;
    if (FAILED(hr)) return hr;
    buffers_[index]->SetName(L"Second eye: the game's back buffer");
  }
  return buffers_[index]->QueryInterface(iid, out);
}
void Presenter::advance() {
  if (buffers_.empty()) return;
  index_ = (index_ + 1) % buffers_.size();
  if (read_[index_] > shown_->GetCompletedValue()) game_->Wait(shown_.Get(), read_[index_]);
}
void Presenter::guard(int set) {
  if (const UINT64 read = set_read_[set]; read > shown_->GetCompletedValue()) game_->Wait(shown_.Get(), read);
}
bool Presenter::settle() {
  if (!join(0, 2000)) return ACO_LOG("eyes: the present thread is still at work after 2 s: what it reads stays"), false;
  std::lock_guard guard(record_);
  return reached(shown_.Get(), shown_value_, 2000);
}
bool Presenter::release_buffers() {
  const int64_t start = now_us();
  std::unique_lock guard(record_);
  if (FAILED(game_->Signal(drawn_.Get(), ++drawn_value_))) return false;
  for (bool told = false;; told = true) {
    guard.unlock();  // the present thread needs it to come to an end
    const bool idle = join(0, 1000);
    guard.lock();
    if (idle && reached(shown_.Get(), shown_value_, 1000) && reached(drawn_.Get(), drawn_value_, 1000)) break;
    if (now_us() - start > 10000000) return ACO_LOG("eyes: the swapchain's change of size has waited 10 s for the present thread: its buffers stay"), false;
    if (!told) ACO_LOG("eyes: the swapchain's change of size waits for the present thread");
  }
  swap_buffers_.clear(), buffers_.clear(), read_.clear();
  index_ = 0;
  return true;
}

L* Presenter::begin() {
  auto& s = slots_[slot_ % slots_.size()];
  if (!reached(shown_.Get(), s.done, 2000) || FAILED(real<&ID3D12CommandAllocator::Reset>(s.allocator.Get())) || FAILED(real<&L::Reset>(s.list.Get(), s.allocator.Get(), nullptr))) return nullptr;
  ++slot_;
  return s.list.Get();
}
bool Presenter::submit() {
  auto& s = slots_[(slot_ - 1) % slots_.size()];
  if (FAILED(real<&L::Close>(s.list.Get()))) return false;
  ID3D12CommandList* one[] = {s.list.Get()};
  real<&Q::ExecuteCommandLists>(own_.Get(), 1u, one);
  if (FAILED(own_->Signal(shown_.Get(), shown_value_ + 1))) return false;
  s.done = ++shown_value_;
  return true;
}
ID3D12Resource* Presenter::swap_buffer() {
  const UINT i = real<&IDXGISwapChain3::GetCurrentBackBufferIndex>(chain_);
  if (swap_buffers_.size() <= i) swap_buffers_.resize(i + 1);
  if (!swap_buffers_[i]) swap_buffers_[i] = buffer_of(chain_, i);
  return swap_buffers_[i].Get();
}

HRESULT Presenter::present_now(UINT sync, UINT flags) {
  auto* drawn = picture();
  const auto pass = [&] { return real<&IDXGISwapChain::Present>(chain_, sync, flags); };
  if (!drawn) return pass();
  if (!join(0)) return S_OK;  // two threads must not present on one swapchain: this picture is left out
  {
    std::lock_guard guard(record_);
    if (FAILED(game_->Signal(drawn_.Get(), ++drawn_value_)) || FAILED(own_->Wait(drawn_.Get(), drawn_value_))) return DXGI_ERROR_DEVICE_RESET;
    auto* shown = swap_buffer();
    auto* list = shown ? begin() : nullptr;
    if (!list) return DXGI_ERROR_DEVICE_RESET;
    change(list, {drawn}, rest, from), change(list, {shown}, rest, to);
    real<&L::CopyResource>(list, shown, drawn);
    change(list, {drawn}, from, rest), change(list, {shown}, to, rest);
    if (!submit()) return DXGI_ERROR_DEVICE_RESET;
    read_[index_] = shown_value_;
  }
  produced_ = last_real_ = last_call_ = 0;  // distances are counted anew from the next generated picture
  ++plain_;
  return pass();
}

void Presenter::enqueue(const Job& job) {
  {
    std::lock_guard guard(jobs_lock_);
    jobs_.push_back(job);
  }
  changed_.notify_all();
}
bool Presenter::join(size_t outstanding, int ms) {
  std::unique_lock guard(jobs_lock_);
  return changed_.wait_for(guard, std::chrono::milliseconds(ms), [&] { return jobs_.size() + size_t(active_) <= outstanding; });
}
bool Presenter::behind() {  // the next frame's first picture is done already
  std::lock_guard guard(jobs_lock_);
  if (jobs_.empty()) return false;
  const auto& next = jobs_.front();
  return next.fence->GetCompletedValue() >= (next.count ? next.ready[0] : next.real_ready);
}
int Presenter::stamp_slot() { return stamp_values_ ? next_stamp_++ % stamp_slots : -1; }
void Presenter::frame_begins(Q* queue) {
  if (auto* l = mark_lists_[size_t(next_stamp_ % stamp_slots)].Get()) {
    ID3D12CommandList* one[] = {l};
    real<&Q::ExecuteCommandLists>(queue, 1u, one);
  }
}
void Presenter::stamp(L* list, int slot, Mark which) {
  if (slot < 0) return;
  const UINT i = UINT(slot * marks + which);
  real<&L::EndQuery>(list, stamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i);
  real<&L::ResolveQueryData>(list, stamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i, 1u, stamp_buffer_.Get(), UINT64(i) * 8);
}

void Presenter::loop() {
  t_alone = 1;  // for good: whatever Direct3D calls on this thread is ours
  const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  for (;;) {
    Job job;
    {
      std::unique_lock guard(jobs_lock_);
      changed_.wait(guard, [this] { return stop_ || !jobs_.empty(); });
      if (jobs_.empty()) break;
      job = jobs_.front(), jobs_.pop_front(), active_ = true;
    }
    run(job, event);
    {
      std::lock_guard guard(jobs_lock_);
      active_ = false;
    }
    changed_.notify_all();
  }
  // The event stays: a fence can still hold it.
}
int64_t Presenter::show(const Job& job, ID3D12Resource* const (&halves)[2], D3D12_RESOURCE_STATES state, UINT64 ready, bool generated) {
  std::lock_guard guard(record_);
  const auto lost = [&] { status_ = DXGI_ERROR_DEVICE_RESET; return now_us(); };
  if (FAILED(own_->Wait(job.fence, ready))) return lost();
  auto* shown = swap_buffer();
  auto* list = shown ? begin() : nullptr;
  if (!list) return lost();
  if (state != drawn_rest) change(list, {halves[0], halves[1]}, state, from);
  change(list, {shown}, rest, to);
  const UINT half = UINT(shown->GetDesc().Width) / 2;
  for (UINT i = 0; i < 2; ++i) {
    const D3D12_TEXTURE_COPY_LOCATION t{shown}, s{halves[i]};
    real<&L::CopyTextureRegion>(list, &t, i * half, 0u, 0u, &s, nullptr);
  }
  if (state != drawn_rest) change(list, {halves[0], halves[1]}, from, state);
  change(list, {shown}, to, rest);
  if (!submit()) return lost();
  const int64_t call = now_us();
  const HRESULT hr = real<&IDXGISwapChain::Present>(chain_, job.sync, job.flags);
  if (hr != S_OK) status_ = hr;
  if (last_call_ && call - last_call_ < 100000) {
    const double gap = double(call - last_call_) / 1000;
    gap_sum_ += gap, gap_squares_ += gap * gap, gap_most_ = std::max(gap_most_, gap), ++gaps_;
  }
  last_call_ = call;
  ++(generated ? made_count_ : drawn_count_);
  return call;
}
void Presenter::run(const Job& job, HANDLE event) {
  int64_t step = 0, before = 0;
  const UINT64* card = job.stamp >= 0 ? stamp_values_ + job.stamp * marks : nullptr;
  // With another number of pictures the game is given another time for a frame, from this one on: they are spread over that at once. Else the first ones after
  // the change would come too fast or too slow, until the mean below has followed.
  const bool other = multiplier_ && job.multiplier != multiplier_ && job.count;
  if (other && interval_ > 0 && job.least) {
    const bool held = least_ && interval_ < least_ + least_ / 20;  // the game was as fast as it may be: so it will be
    interval_ = held ? job.least : std::max(interval_, job.least);
  }
  if (job.count) multiplier_ = job.multiplier, least_ = job.least;
  // A frame of 100 ms has its pictures done later than that: then they are waited for.
  const DWORD patience = DWORD(std::clamp<int64_t>(3 * interval_ / 1000, 100, 300));
  unsigned shown = 0;
  const auto hold = [&](int64_t now, int64_t until) {
    if (until <= now) return;
    if (behind()) until = now + (until - now) / 2, ++caught_up_;
    if (until - now < 2 * std::max<int64_t>(step, 1)) wait_until(until);
  };
  for (unsigned k = 0; k < job.count; ++k) {
    if (!k && job.fence->GetCompletedValue() >= job.ready[0]) ++late_;
    if (!reached(job.fence, job.ready[k], patience, event)) {
      dropped_ += job.count - k;
      break;
    }
    const int64_t now = now_us();
    if (!k) {
      // How long the game takes for a frame, from the card's clock where it can be had: neither this thread's waits nor the game's are in it.
      int64_t produced = now;
      bool on_card = false;
      if (job.stamp >= 0)
        if (const UINT64 a = card[begun], b = card[first]; a && b >= a)
          produced = int64_t(double(a) / ticks_per_us_), on_card = true, generating_ += double(b - a) / ticks_per_us_, ++timed_;
      if (job.continued && produced_ && on_card == on_card_ && job.frame == last_frame_ + 1 && !other) {
        double took = std::max(double(produced - produced_), 1000.);
        if (interval_ > 0) took = std::min(took, 2.5 * double(interval_));
        interval_ = interval_ > 0 ? int64_t(.9 * double(interval_) + .1 * took) : int64_t(std::min(took, double(longest(job.multiplier))));
      }
      produced_ = produced, on_card_ = on_card, last_frame_ = job.frame;
      step = step_ = interval_ > 0 ? std::min(interval_, longest(job.multiplier)) / job.multiplier : 0;
      if (step > 0 && last_real_) hold(now, last_real_ + step - int64_t(relax * double(last_real_ + step - now)));
    } else if (step > 0) {
      hold(now_us(), before + step);
    }
    before = show(job, job.made[k], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, job.ready[k], true);
    ++shown;
  }
  if (!job.count) produced_ = 0;  // the history began anew
  if (shown && step > 0) hold(now_us(), before + step);
  if (reached(job.fence, job.real_ready, patience, event) && card && job.count) {
    const UINT64 g = card[game], a = card[begun], b = card[first], c = card[all];
    if (b && c >= b) all_made_ += double(c - a) / ticks_per_us_;
    // Marks of an earlier frame stay in their slots: only one that lies behind the last frame's end is this one's.
    if (last_all_ && g >= last_all_ && g <= a && c >= b) {
      const double busy = double(c - g) / ticks_per_us_;
      busy_ = int64_t(busy), busy_sum_ += busy, ++busy_count_;
    }
    last_all_ = c;
  }
  last_real_ = show(job, job.real, drawn_rest, job.real_ready, false);
  {
    std::lock_guard guard(record_);
    set_read_[job.set] = shown_value_;
  }
  report(now_us());
}
void Presenter::report(int64_t now) {
  if (!report_at_) report_at_ = now;
  if (now - report_at_ < 5000000) return;
  const double seconds = double(now - report_at_) / 1e6, mean = gaps_ ? gap_sum_ / gaps_ : 0, spread = gaps_ ? std::sqrt(std::max(0., gap_squares_ / gaps_ - mean * mean)) : 0;
  ACO_LOG("eyes: generated frames: %.1f pictures a second, %.1f of them drawn; %.2f ms apart, sd %.2f, at most %.1f; a frame of the game's takes %.2f ms; the first picture for both eyes %.2f ms on the "
          "card, all of them %.2f, with the game's work %.2f; late %u, caught up %u, left out %u; the game was held for %.2f ms a frame; %u frames without",
          (drawn_count_ + made_count_) / seconds, drawn_count_ / seconds, mean, spread, gap_most_, double(interval_) / 1000, timed_ ? generating_ / timed_ / 1000 : 0., timed_ ? all_made_ / timed_ / 1000 : 0.,
          busy_count_ ? busy_sum_ / busy_count_ / 1000 : 0., late_, caught_up_, dropped_,
          double(held_.exchange(0)) / 1000 / std::max(1u, drawn_count_), plain_.exchange(0));
  report_at_ = now;
  drawn_count_ = made_count_ = late_ = caught_up_ = dropped_ = gaps_ = timed_ = 0;
  gap_sum_ = gap_squares_ = gap_most_ = generating_ = all_made_ = busy_sum_ = 0, busy_count_ = 0;
}
}  // namespace anvil12::eyes

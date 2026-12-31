// 3D on and off while the game runs, for the shared base (anvil12_eyes.h). On, at the end of a frame:
//   1. the copies' size against free video and system memory. Too little: nothing is touched, and the log says why.
//   2. all copies, second descriptor heaps and the right eye's views, while no other thread is in a hook of ours.
//   3. lists begun from here on are recorded for both eyes, but only the left one is submitted, until a whole frame
//      had second lists only.
//   4. what the left eye's resources hold is copied over, and the copies are put into the same states. From here both run.
// Off: no new second lists; once none is open and the GPU is done, the copies go.
#include <dxgi1_4.h>
#include <psapi.h>
#include <smmintrin.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <optional>
#include <utility>

#include "core/kept.h"
#include "core/log.h"
#include "core/quiver.h"
#include "ports/anvil12_eyes_hook.h"

namespace anvil12::eyes {
namespace {
using D = ID3D12Device;
using L = ID3D12GraphicsCommandList;
using Q = ID3D12CommandQueue;
constexpr double MiB = 1 << 20, GiB = 1 << 30;

// ---------------------------------------------------------------- the gate
struct Inside {
  std::atomic<int> in{};
  int depth{};
};
std::atomic<int> g_closed{};
std::mutex g_threads_lock, g_closing;
std::vector<Inside*> g_threads;  // a thread's stays when it ends
Inside& mine() {
  thread_local Inside* me{};
  if (!me) {
    me = new Inside;
    std::lock_guard guard(g_threads_lock);
    g_threads.push_back(me);
  }
  return *me;
}

// ---------------------------------------------------------------- settings
enum Show { left_eye, right_eye, middles, side_by_side };
struct Wish {
  bool stereo{};
  std::atomic<int> readers{99}, batch{16};
  std::atomic<bool> tails{};
  Show show{};
  unsigned compare{}, save{}, record{}, interface_{}, interface_frames = 120, after = 300;
  std::atomic<double> convergence{};
  double spare_video = 1, spare_system = 6;  // GiB that must stay free
};
Wish g_wish;
FILETIME g_read{};
std::string g_groups;  // as last read
bool g_from_start{};

// ---------------------------------------------------------------- state
enum class Phase { off, arming, on, closing } g_phase = Phase::off;
unsigned g_since{}, g_returns{}, g_fed_known{}, g_again{}, g_returned_at{}, g_again_seen{};
// Why there is no 3D, in words for the log and for the player. `passes`: it can end by itself, so it is tried again, every 600 frames.
struct Reason {
  aco::Flat flat;
  bool passes{};
};
constexpr Reason kGenerated{{"the game's frame generation is on. Switch it off first", "frame-generation", "3D doesn't work with the game's frame generation. Set it to Off on Quiver's page and start the game again."}, true};
constexpr Reason kUpscaler{{"DLSS is drawing, and the right eye has none. Use the game's own anti-aliasing, or dlss=1", "upscaler", "3D doesn't work with this upscaler. It comes back with DLSS or the game's own anti-aliasing."}, true};
constexpr Reason kTraced{{"ray tracing is on, and nobody has seen it in 3D yet. Switch it off, or tracing=1", "ray-tracing", "3D doesn't work with ray tracing yet. Set it to Off on Quiver's page and start the game again."}, true};
constexpr Reason kTracedOften{{"ray tracing ended it three times. It isn't tried again until it is switched off and on", "ray-tracing", "3D doesn't work with ray tracing yet. Set it to Off on Quiver's page and start the game again."}};
// With tracing=1: what the right eye's rays would get wrong (boxes::Why). Met in the world while 3D was on, they don't pass by themselves, so 3D doesn't
// come and go with a scene. Met in a load, or while 3D was off, they do: see Met.
constexpr Reason kUnfit[] = {
    {{"a list builds what rays meet after it has traced, so the right eye's rays would meet the newer one", "ray-tracing", "This ray tracing changes while a picture is drawn, and the second eye would see the change too early. Set it to Off on Quiver's page to play in 3D."}},
    {{"what rays meet is placed around the left eye and moves with it", "ray-tracing", "This ray tracing is laid out around one eye only, so the second eye would see it in the wrong place. Set it to Off on Quiver's page to play in 3D."}},
    {{"it isn't known that the CPU has placed what rays meet, so nobody can check it", "ray-tracing", "The mod can't check whether this ray tracing is right for the second eye. Set it to Off on Quiver's page to play in 3D."}}};
constexpr Reason kLoads{{"what the right eye's rays would meet wasn't right, but no world is drawn yet", "not-ready", "3D is off while the game loads. It comes back by itself in the game's world."}};
constexpr Reason kMemory{{"not enough memory would stay free", "memory", "There isn't enough free memory for 3D. Choose a smaller picture or lower texture quality, then turn 3D off and on again."}};
constexpr Reason kCopies{{"a copy couldn't be made. All were given back", "failed", "The second eye's picture couldn't be made. Turn 3D off and on again to try once more."}};
constexpr Reason kOldLists{{"for 600 frames some lists were older than the switch", "not-ready"}, true};
constexpr Reason kReturns{{"lists without a second one keep coming", "not-ready"}, true};
constexpr Reason kGaveUp{{"it couldn't start in several attempts", "failed", "3D couldn't start here. Turn it off and on again to try once more."}};
constexpr Reason kUnfinished{{"the GPU didn't finish copying the left eye's contents", "failed", "The second eye's picture couldn't be made. Turn 3D off and on again to try once more."}};
constexpr Reason kDlss{{"the right eye's DLSS doesn't work", "failed", "DLSS doesn't work for the second eye. Turn 3D off and on again to try once more."}};
constexpr Reason kNoPair{{"the pair can't be drawn", "failed", "The pictures for two eyes couldn't be made. Turn 3D off and on again to try once more."}};
constexpr Reason kStill{{"the right eye's picture stands still while the left one's changes", "failed", "The second eye's picture stood still. 3D is tried again in a moment."}, true};
constexpr Reason kStillOften{{"the right eye's picture stood still three times. It isn't tried again until it is switched off and on", "failed", "The second eye's picture stood still, so 3D is off. Turn 3D off and on again to try once more."}};
constexpr aco::Flat kOff{"3D is off", "off"};
const Reason* g_refused{};
unsigned g_refused_at{};
// Attempts that made all copies and gave up again: each takes some 200 ms, and what stood in the way may last for hours.
unsigned g_tries{};
std::atomic<bool> g_noticed{};  // for a test: that the right eye stood still
constexpr unsigned most_tries = 3;
// How often ray tracing ended 3D. Loads and menus build nothing for it, so after each time it has to be quiet for longer before 3D is tried again.
unsigned g_met_rays{};
bool g_rays_asked{};                 // the game's own settings file says that ray tracing is on
std::atomic<bool> g_rays_ended{};    // it said so, and since the right eye couldn't have it, it says off
std::atomic<int> g_unfit{};          // boxes::Why, until ray tracing is off, 3D is switched on again, or it passes (Met)
// What was refused passes once the world has been drawn for `calm` frames in a row and nothing was wrong in any of them. The world: at least one draw into the
// G-buffer if 3D was off when it was met, else `world_is` times as many as at that time, because a loading screen can show a figure. So what was met in the
// world itself, in 3D, stays, unless far more is drawn later. (Four is a guess until the game's log has shown the numbers.)
constexpr unsigned calm = 60, world_is = 4;
struct Met {
  UINT needs{};                // draws in a frame
  unsigned last{};             // the last frame in which something was wrong, or in which no world was drawn
  UINT builds{}, compared{};   // that were right since then
  bool in_world{};             // something was drawn when it was met, in 3D: a load can't be told from the world then, and the player is told the reason
  bool around{};               // only a camera that moves can show that this is over
  unsigned passed{};           // how often something has passed. Not more than most_tries times without ten seconds of 3D in between
} g_met;                       // g_met_lock
std::mutex g_met_lock;
std::atomic<unsigned> g_without{}, g_lists_seen{}, g_generated{~0u}, g_other{~0u}, g_traced{~0u}, g_blurred{~0u};
std::mutex g_queues_lock;
struct Owned {
  Q* queue;
  D3D12_COMMAND_LIST_TYPE type;
  bool foreign;
  ComPtr<ID3D12Fence> fence;  // ours, kept: a wait that ran out of time leaves a signal behind
  UINT64 value{};
};
// Nothing here is given back when the process ends: nobody waits for the GPU then.
auto& g_queues = aco::kept<std::vector<Owned>>();
std::atomic<Q*> g_foreign[16], g_nvidias[16];  // frame generators' queues; those of NVIDIA's are in both
struct Chain {
  IDXGISwapChain* chain;
  Q* queue;
};
std::vector<Chain> g_chains;

bool lost() { return FAILED(g_device->GetDeviceRemovedReason()); }
// By looking, not by an event: one that is closed after the time ran out would still be signalled. A lost device counts as busy.
bool reached(ID3D12Fence* fence, UINT64 value, DWORD ms) {
  const auto end = GetTickCount64() + ms;
  for (;;) {
    if (const auto now = fence->GetCompletedValue(); now != ~0ull && now >= value) return true;
    if (lost() || GetTickCount64() >= end) return false;
    Sleep(1);
  }
}

struct Worker {  // our own work on the queue that presents
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<L> list;
  ComPtr<ID3D12Fence> fence;
  UINT64 value{};
  bool wait(DWORD ms = 5000) const { return !fence || reached(fence.Get(), value, ms); }
  bool done() const { return wait(0); }
  L* open() {
    auto* d = g_device.Get();
    if (!list) {
      if (FAILED(real<&D::CreateCommandAllocator>(d, D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
          FAILED(real<&D::CreateCommandList>(d, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) ||
          FAILED(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
        return list.Reset(), nullptr;
      return list.Get();
    }
    if (!wait() || FAILED(real<&ID3D12CommandAllocator::Reset>(allocator.Get())) || FAILED(real<&L::Reset>(list.Get(), allocator.Get(), nullptr))) return nullptr;
    return list.Get();
  }
  bool submit(Q* queue) {
    if (FAILED(real<&L::Close>(list.Get()))) return false;
    ID3D12CommandList* one[] = {list.Get()};
    real<&Q::ExecuteCommandLists>(queue, 1u, one);
    return SUCCEEDED(queue->Signal(fence.Get(), ++value));  // if not, the value never comes, and nothing here is used again
  }
};
D3D12_RESOURCE_BARRIER change(ID3D12Resource* r, UINT part, UINT from, UINT to) {
  D3D12_RESOURCE_BARRIER b{};
  b.Transition = {r, part, D3D12_RESOURCE_STATES(from), D3D12_RESOURCE_STATES(to)};
  return b;
}
void put(L* list, std::vector<D3D12_RESOURCE_BARRIER>& all) {
  std::erase_if(all, [](const D3D12_RESOURCE_BARRIER& b) { return b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && b.Transition.StateBefore == b.Transition.StateAfter; });
  for (size_t i = 0; i < all.size(); i += 256) real<&L::ResourceBarrier>(list, UINT(std::min<size_t>(256, all.size() - i)), &all[i]);
  all.clear();
}

bool all_idle(DWORD ms = 3000) {  // with the gate closed
  std::lock_guard guard(g_queues_lock);
  for (auto& q : g_queues) {
    if (!q.fence && FAILED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&q.fence)))) return false;
    if (FAILED(q.queue->Signal(q.fence.Get(), ++q.value))) return false;
  }
  const auto end = GetTickCount64() + ms;  // for all of them together
  for (auto& q : g_queues) {
    const auto now = GetTickCount64();
    if (!reached(q.fence.Get(), q.value, now < end ? DWORD(end - now) : 0)) {
      ACO_LOG("eyes: queue %p isn't done after %lu ms%s: nothing is changed or given back", static_cast<void*>(q.queue), ms, lost() ? ", the device is lost" : "");
      return false;
    }
  }
  return true;
}

// ---------------------------------------------------------------- memory
struct Free {
  double budget{}, used{}, system{}, ours{};
};
Free free_memory() {
  Free f;
  ComPtr<IDXGIFactory4> factory;
  ComPtr<IDXGIAdapter3> adapter;
  DXGI_QUERY_VIDEO_MEMORY_INFO v{};
  static auto make = [] {
    wchar_t dir[MAX_PATH]{};
    GetSystemDirectoryW(dir, MAX_PATH);
    auto dxgi = LoadLibraryW((std::wstring(dir) + L"\\dxgi.dll").c_str());
    return dxgi ? reinterpret_cast<HRESULT(WINAPI*)(REFIID, void**)>(GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
  }();
  if (make && SUCCEEDED(make(IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->EnumAdapterByLuid(g_device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) &&
      SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &v)))
    f.budget = double(v.Budget), f.used = double(v.CurrentUsage);
  MEMORYSTATUSEX m{sizeof(m)};
  if (GlobalMemoryStatusEx(&m)) f.system = double(m.ullAvailPhys);
  PROCESS_MEMORY_COUNTERS p{sizeof(p)};
  if (GetProcessMemoryInfo(GetCurrentProcess(), &p, sizeof(p))) f.ours = double(p.WorkingSetSize);
  return f;
}
void log_memory(const char* when) {
  const auto f = free_memory();
  ACO_LOG("eyes: memory %s: video %.0f of %.0f MiB used, system %.0f MiB free, this process %.0f MiB", when, f.used / MiB, f.budget / MiB, f.system / MiB, f.ours / MiB);
}
bool fits() {
  const auto n = needed();
  const auto f = free_memory();
  const double ngx = double(dlss::needed() + generate::needed()), video = double(n.heaps + n.committed + n.reserved) + ngx, system = double(n.constants);
  ACO_LOG("eyes: 3D needs %.0f MiB of video memory (heaps %.0f, single %.0f, reserved %.0f, DLSS about %.0f) and %.0f MiB of system memory", video / MiB,
          n.heaps / MiB, n.committed / MiB, n.reserved / MiB, ngx / MiB, system / MiB);
  log_memory("before");
  if (!f.budget || !f.system) return ACO_LOG("eyes: 3D refused: free memory isn't known"), false;
  if (f.budget - f.used - video < g_wish.spare_video * GiB)
    return ACO_LOG("eyes: 3D refused: %.0f MiB of video memory would stay free, less than %.1f GiB", (f.budget - f.used - video) / MiB, g_wish.spare_video), false;
  if (f.system - system < g_wish.spare_system * GiB)
    return ACO_LOG("eyes: 3D refused: %.0f MiB of system memory would stay free, less than %.1f GiB", (f.system - system) / MiB, g_wish.spare_system), false;
  return true;
}

// ---------------------------------------------------------------- the left eye's contents
// Who has the memory now instead of it: of those that share it, one that was used later. nullptr: it has it itself.
const Res* covered(const Res& r, std::vector<std::pair<const Res*, UINT64>>& sizes) {
  if (!r.memory) return nullptr;
  const auto size = [&](const Res* x) {
    if (x->va) return x->size;
    for (auto& [at, n] : sizes)
      if (at == x) return n;
    return sizes.emplace_back(x, g_device->GetResourceAllocationInfo(0, 1, &x->desc).SizeInBytes).second;
  };
  const UINT64 end = r.at + size(&r);
  for (auto* o : r.memory->placed)
    if (o != &r && !o->gone && o->activated > r.activated && o->at < end && r.at < o->at + size(o)) return o;
  return nullptr;
}
auto& g_worker = aco::kept<Worker>();
unsigned g_close_at{};  // no attempt to give the copies back before that frame
bool g_unfinished{};  // the contents were sent, and the GPU didn't finish them in time
bool copy_contents(Q* queue) {
  auto* list = g_worker.open();
  if (!list) return false;
  std::vector<D3D12_RESOURCE_BARRIER> before, after, others;
  std::vector<Res*> copied;
  UINT hidden = 0, maps = 0;
  double bytes = 0;
  std::vector<Memory*> seen;
  std::vector<std::pair<const Res*, UINT64>> sizes;
  const Memory* last{};
  auto all = all_resources();
  std::stable_sort(all.begin(), all.end(), [](Res* a, Res* b) { return a->memory < b->memory; });
  constexpr UINT from = D3D12_RESOURCE_STATE_COPY_SOURCE, to = D3D12_RESOURCE_STATE_COPY_DEST, whole = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  for (auto* r : all) {
    if (!r->written) continue;
    if (r->memory != last) last = r->memory, sizes.clear();
    const Res* other = covered(*r, sizes);
    const bool here = !other && !(g_set.off & contents);
    hidden += !here;
    // Shadow maps are square. If the right eye's shadows are wrong after this, one of these should have been copied.
    if (other && !r->gone && (r->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && r->desc.Width == r->desc.Height && ++maps <= 12)
      ACO_LOG("eyes: a square depth map isn't copied: %s, used last as %llu; its memory has %s, used last as %llu", described(*r).c_str(), (unsigned long long)r->activated, described(*other).c_str(),
              (unsigned long long)other->activated);
    if (here) copied.push_back(r);
    if (r->va) continue;  // buffers are in the common state between submissions
    // The copy may be in other states than the original: while 3D rests, only the left eye's change.
    const auto &a = r->state, &b = r->right_state;
    const UINT parts = UINT(std::max(a.size(), b.size()));
    for (UINT i = 0; i < parts; ++i) {
      const UINT part = parts == 1 ? whole : i, left = a[a.size() == 1 ? 0 : i], right = b[b.size() == 1 ? 0 : i];
      if (here) {
        before.push_back(change(r->left, part, left, from)), after.push_back(change(r->left, part, from, left));
        before.push_back(change(r->right.Get(), part, right, to)), after.push_back(change(r->right.Get(), part, to, left));
      } else {
        others.push_back(change(r->right.Get(), part, right, left));
      }
    }
  }
  put(list, others);
  for (auto* r : copied)  // it has its memory now, whatever was put into a state above
    if (r->memory && !r->fed) {
      D3D12_RESOURCE_BARRIER b{D3D12_RESOURCE_BARRIER_TYPE_ALIASING};
      b.Aliasing.pResourceAfter = r->right.Get();
      others.push_back(b);
    }
  put(list, others), put(list, before);
  for (auto* r : copied) {
    bytes += r->va ? double(r->size) : double(g_device->GetResourceAllocationInfo(0, 1, &r->desc).SizeInBytes);
    real<&L::CopyResource>(list, r->right.Get(), r->left);
  }
  put(list, after);
  if (!g_worker.submit(queue) || !g_worker.wait()) return g_unfinished = true, false;
  for (auto* r : all)
    if (r->written) r->right_state = r->state;
  ACO_LOG("eyes: %zu resources copied from the left eye, %.0f MiB; %u share memory that another one has now (%u of them square depth maps)", copied.size(),
          bytes / MiB, hidden, maps);
  return true;
}

// ---------------------------------------------------------------- pictures: what the eyes differ by, and what is shown
struct Reader {
  Worker worker;
  ComPtr<ID3D12Resource> memory;
  const BYTE* mapped{};
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT at{};
  UINT64 size{};
  unsigned frame{}, save{};
  double distance{};
  bool settled{};  // that distance has been in use for a while: until then a history may hold the old one's pictures
  bool waiting{};
  bool shown{};  // `left` is what the window gets, with both eyes in it
  ComPtr<ID3D12Resource> left, right;  // until the copy is done: the game doesn't know of it
};
auto& g_readers = aco::kept<std::array<Reader, 4>>();
auto& g_shower = aco::kept<Worker>();
auto &g_spare = aco::kept<ComPtr<ID3D12Resource>>(), &g_shown = aco::kept<ComPtr<ID3D12Resource>>();
unsigned g_saved{}, g_recorded{}, g_interface{}, g_moved_at{};
bool g_kept_odd{};  // a pair at distance 0 with pixels that differ clearly

struct Colour {
  int c[3];
};
Colour colour(UINT v, DXGI_FORMAT f) {
  if (f == DXGI_FORMAT_R10G10B10A2_UNORM) return {{int(v & 1023) >> 2, int(v >> 10 & 1023) >> 2, int(v >> 20 & 1023) >> 2}};
  if (f == DXGI_FORMAT_B8G8R8A8_UNORM) return {{int(v >> 16 & 255), int(v >> 8 & 255), int(v & 255)}};
  return {{int(v & 255), int(v >> 8 & 255), int(v >> 16 & 255)}};
}
void save(const Reader& r, bool right) {
  wchar_t name[64];
  swprintf(name, 64, L"\\eyes-%u-%ls.ppm", r.frame, r.shown ? L"shown" : right ? L"right" : L"left");
  const auto& f = r.at.Footprint;
  if (FILE* out = _wfopen((aco::out_dir() + name).c_str(), L"wb")) {
    fprintf(out, "P6 %u %u 255\n", f.Width, f.Height);
    std::vector<BYTE> row(f.Width * 3);
    for (UINT y = 0; y < f.Height; ++y) {
      const auto* p = reinterpret_cast<const UINT*>(r.mapped + (right ? r.size : 0) + UINT64(y) * f.RowPitch);
      for (UINT x = 0; x < f.Width; ++x)
        for (int i = 0; i < 3; ++i) row[x * 3 + i] = BYTE(colour(p[x], f.Format).c[i]);
      fwrite(row.data(), 1, row.size(), out);
    }
    fclose(out);
  }
}
void look(Reader& r) {
  r.waiting = false, r.left.Reset(), r.right.Reset();
  if (r.shown) return save(r, false);
  const auto& f = r.at.Footprint;
  UINT different = 0, left = f.Width, top = f.Height, right = 0, bottom = 0;
  int most = 0;
  constexpr int clear = 10;
  struct {
    UINT n = 0, left = ~0u, top = ~0u, right = 0, bottom = 0, x = 0, y = 0;
    Colour a{}, b{};
  } odd;  // more than `clear`; x, y: the pixel that differs most
  for (UINT y = 0; y < f.Height; ++y) {
    const auto *a = reinterpret_cast<const UINT*>(r.mapped + UINT64(y) * f.RowPitch), *b = reinterpret_cast<const UINT*>(r.mapped + r.size + UINT64(y) * f.RowPitch);
    if (!memcmp(a, b, f.Width * 4)) continue;
    for (UINT x = 0; x < f.Width; ++x) {
      if (a[x] == b[x]) continue;
      ++different, left = std::min(left, x), right = std::max(right, x), top = std::min(top, y), bottom = std::max(bottom, y);
      const auto p = colour(a[x], f.Format), q = colour(b[x], f.Format);
      int here = 0;
      for (int i = 0; i < 3; ++i) here = std::max(here, std::abs(p.c[i] - q.c[i]));
      if (here > clear) {
        ++odd.n, odd.left = std::min(odd.left, x), odd.right = std::max(odd.right, x), odd.top = std::min(odd.top, y), odd.bottom = std::max(odd.bottom, y);
        if (here > most) odd.x = x, odd.y = y, odd.a = p, odd.b = q;
      }
      most = std::max(most, here);
    }
  }
  if (different) ACO_LOG("eyes: frame %u: %u of %u pixels differ, by at most %d of 255, within %u,%u to %u,%u", r.frame, different, f.Width * f.Height, most, left, top, right, bottom);
  else ACO_LOG("eyes: frame %u: both eyes are equal, %u pixels", r.frame, f.Width * f.Height);
  if (odd.n)
    ACO_LOG("eyes: frame %u, %.4f m: %u pixels differ by more than %d, within %u,%u to %u,%u; most at %u,%u: left %d,%d,%d, right %d,%d,%d", r.frame, r.distance, odd.n, clear, odd.left, odd.top,
            odd.right, odd.bottom, odd.x, odd.y, odd.a.c[0], odd.a.c[1], odd.a.c[2], odd.b.c[0], odd.b.c[1], odd.b.c[2]);
  const bool strange = odd.n && r.distance == 0 && r.settled && !g_kept_odd;
  g_kept_odd |= strange;
  if (strange) ACO_LOG("eyes: frame %u: this pair is saved, because the eyes stand in the same place", r.frame);
  if (r.save || strange) save(r, false), save(r, true);
}
void read_back(Q* queue, ID3D12Resource* left, ID3D12Resource* right, bool keep) {  // without `right`: what is shown
  auto& r = g_readers[right ? g_frame % 3 : 3];
  if (!r.worker.wait()) return;  // its memory is still being written
  if (r.waiting) look(r);
  const auto d = left->GetDesc();
  switch (d.Format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_R10G10B10A2_UNORM: break;
    default: return EYES_NOTE("pictures of format %d aren't compared", int(d.Format));
  }
  UINT64 size{};
  g_device->GetCopyableFootprints(&d, 0, 1, 0, &r.at, nullptr, nullptr, &size);
  size = (size + 511) & ~511ull;
  if (!r.memory || r.size != size) {
    const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC b{};
    b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, b.Width = size * 2, b.Height = b.DepthOrArraySize = b.MipLevels = 1;
    b.SampleDesc.Count = 1, b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* p{};
    if (FAILED(real<&D::CreateCommittedResource>(g_device.Get(), &where, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&r.memory))) ||
        FAILED(r.memory->Map(0, nullptr, &p)))
      return void(r.memory.Reset());
    r.mapped = static_cast<const BYTE*>(p), r.size = size;
  }
  auto* list = r.worker.open();
  if (!list) return;
  std::vector<D3D12_RESOURCE_BARRIER> b;
  for (auto* x : {left, right})
    if (x) b.push_back(change(x, 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE));
  put(list, b);
  for (int i = 0; i < (right ? 2 : 1); ++i) {
    D3D12_TEXTURE_COPY_LOCATION to{r.memory.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, from{i ? right : left, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    to.PlacedFootprint = r.at, to.PlacedFootprint.Offset = i * size;
    real<&L::CopyTextureRegion>(list, &to, 0u, 0u, 0u, &from, nullptr);
  }
  for (auto* x : {left, right})
    if (x) b.push_back(change(x, 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT));
  put(list, b);
  r.left = left, r.right = right, r.shown = !right;
  r.waiting = r.worker.submit(queue), r.frame = g_frame, r.save = keep, r.distance = moving().distance, r.settled = g_frame - g_moved_at >= 60;
}
void show(Q* queue, ID3D12Resource* left, ID3D12Resource* right) {
  const auto d = left->GetDesc();
  constexpr UINT rest = D3D12_RESOURCE_STATE_PRESENT, from = D3D12_RESOURCE_STATE_COPY_SOURCE, to = D3D12_RESOURCE_STATE_COPY_DEST;
  if (g_wish.show == middles && (!g_spare || g_spare->GetDesc().Width != d.Width || g_spare->GetDesc().Height != d.Height || g_spare->GetDesc().Format != d.Format)) {
    if (!g_shower.wait()) return;
    const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_DEFAULT};
    if (FAILED(real<&D::CreateCommittedResource>(g_device.Get(), &where, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_spare)))) return;
  }
  auto* list = g_shower.open();
  if (!list) return;
  g_shown = right;
  std::vector<D3D12_RESOURCE_BARRIER> b;
  const auto part = [&](ID3D12Resource* target, UINT x, ID3D12Resource* source, UINT left_edge) {
    const D3D12_TEXTURE_COPY_LOCATION t{target}, s{source};
    const D3D12_BOX box{left_edge, 0, 0, left_edge + UINT(d.Width) / 2, d.Height, 1};
    real<&L::CopyTextureRegion>(list, &t, x, 0u, 0u, &s, &box);
  };
  if (g_wish.show == middles) {
    b = {change(left, 0, rest, from), change(g_spare.Get(), 0, rest, to)}, put(list, b);
    part(g_spare.Get(), 0, left, UINT(d.Width) / 4);
    b = {change(left, 0, from, to), change(g_spare.Get(), 0, to, from), change(right, 0, rest, from)}, put(list, b);
    part(left, 0, g_spare.Get(), 0), part(left, UINT(d.Width) / 2, right, UINT(d.Width) / 4);
    b = {change(left, 0, to, rest), change(g_spare.Get(), 0, from, rest), change(right, 0, from, rest)}, put(list, b);
  } else {
    b = {change(left, 0, rest, to), change(right, 0, rest, from)}, put(list, b);
    real<&L::CopyResource>(list, left, right);
    b = {change(left, 0, to, rest), change(right, 0, from, rest)}, put(list, b);
  }
  g_shower.submit(queue);
}
// Whether the right eye's picture still changes. In r24 it stood still for minutes, and nothing noticed. So every fourth frame some rows of both eyes, in
// their full width as things lie beside each other, are compared with what the same buffer of the window held the last time: each buffer has a right
// eye's version of its own, and all of them may stand still with different pictures.
struct Watch {
  static constexpr UINT rows = 16, some = 4;  // so many rows of the left eye's have to change: a blinking sign doesn't count
  static constexpr unsigned limit = 30;       // samples in a row: 120 frames, and
  static constexpr ULONGLONG least = 2000;    // ms: a menu can run at hundreds of frames a second
  using Rows = std::array<UINT64, rows>;
  struct Seen {
    ID3D12Resource* buffer;  // only to tell them apart
    Rows left, right;
  };
  Worker worker;
  ComPtr<ID3D12Resource> memory, left, right;
  const BYTE* mapped{};
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT at{};
  UINT64 size{}, width{};
  std::vector<Seen> seen;
  unsigned still{};
  ULONGLONG since{};
  bool waiting{}, old{};  // old: the sample on its way is from before forget()
  void forget() { seen.clear(), still = 0, old = waiting; }
  bool stands() const { return still >= limit && GetTickCount64() - since >= least; }
  void judge() {
    if (!waiting || !worker.done()) return;
    waiting = false;
    if (std::exchange(old, false)) return left.Reset(), void(right.Reset());
    Seen now{left.Get()};
    for (UINT y = 0; y < rows; ++y)
      for (int eye = 0; eye < 2; ++eye) {
        UINT64 h = 14695981039346656037ull;
        const auto* p = reinterpret_cast<const UINT*>(mapped + eye * size + UINT64(y) * at.Footprint.RowPitch);
        for (UINT64 i = 0; i < width / 4; ++i) h = (h ^ p[i]) * 1099511628211ull;
        (eye ? now.right : now.left)[y] = h;
      }
    left.Reset(), right.Reset();
    const auto last = std::find_if(seen.begin(), seen.end(), [&](const Seen& s) { return s.buffer == now.buffer; });
    if (last == seen.end()) return seen.size() < 16 ? seen.push_back(now) : forget();
    UINT moved = 0;
    for (UINT y = 0; y < rows; ++y) moved += last->left[y] != now.left[y];
    if (last->right != now.right) still = 0;
    else if (moved >= some && !still++) since = GetTickCount64();
    *last = now;
  }
  void sample(Q* queue, ID3D12Resource* a, ID3D12Resource* b) {
    if (waiting) return;
    auto d = a->GetDesc();
    if (d.Height < rows * 2) return;
    const UINT64 height = d.Height;
    d.Height = rows;
    UINT64 one{}, bytes{};
    g_device->GetCopyableFootprints(&d, 0, 1, 0, &at, nullptr, &one, &bytes);
    bytes = (bytes + 511) & ~511ull;
    if (!memory || size != bytes) {
      if (!worker.wait()) return;
      forget();
      const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_READBACK};
      D3D12_RESOURCE_DESC m{};
      m.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, m.Width = bytes * 2, m.Height = m.DepthOrArraySize = m.MipLevels = 1;
      m.SampleDesc.Count = 1, m.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
      void* p{};
      if (FAILED(real<&D::CreateCommittedResource>(g_device.Get(), &where, D3D12_HEAP_FLAG_NONE, &m, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&memory))) ||
          FAILED(memory->Map(0, nullptr, &p)))
        return void(memory.Reset());
      mapped = static_cast<const BYTE*>(p), size = bytes;
    }
    width = one;
    auto* list = worker.open();
    if (!list) return;
    std::vector<D3D12_RESOURCE_BARRIER> all;
    for (auto* x : {a, b}) all.push_back(change(x, 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE));
    put(list, all);
    for (int eye = 0; eye < 2; ++eye) {
      D3D12_TEXTURE_COPY_LOCATION to{memory.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, from{eye ? b : a, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      to.PlacedFootprint = at, to.PlacedFootprint.Offset = eye * size;
      for (UINT y = 0; y < rows; ++y) {
        const UINT row = UINT((2 * y + 1) * height / (2 * rows));
        const D3D12_BOX box{0, row, 0, UINT(d.Width), row + 1, 1};
        real<&L::CopyTextureRegion>(list, &to, 0u, y, 0u, &from, &box);
      }
    }
    for (auto* x : {a, b}) all.push_back(change(x, 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT));
    put(list, all);
    left = a, right = b, waiting = worker.submit(queue);
  }
  bool rest() {  // before the window's buffers go
    if (!worker.wait()) return false;
    left.Reset(), right.Reset(), waiting = false;
    return forget(), true;
  }
};
auto& g_watch = aco::kept<Watch>();
ComPtr<ID3D12Resource> picture(IDXGISwapChain* chain) {
  ComPtr<IDXGISwapChain3> c;
  ComPtr<ID3D12Resource> left;
  if (SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&c)))) c->GetBuffer(c->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&left));
  return left;
}
void pictures(IDXGISwapChain* chain, Q* queue) {
  particles::drift(queue);
  for (auto& r : g_readers)
    if (r.waiting && r.worker.done()) look(r);
  const bool keep = g_wish.save != g_saved;
  const bool compare = keep || (g_wish.compare && g_frame % g_wish.compare == 0);
  if (!compare && g_wish.show == left_eye) return;
  const auto left = picture(chain);
  if (!left) return;
  auto* right = twin_of(left.Get());
  if (!right) {
    if (g_wish.show == side_by_side) output::present(chain, queue, left.Get(), nullptr);
    return EYES_NOTE("the picture that is shown has no right eye's version");
  }
  g_watch.judge();  // in every frame, so that the window's buffers are held no longer than needed
  if (g_wish.show != left_eye && g_frame % 4 == 0) g_watch.sample(queue, left.Get(), right);
  if (compare) read_back(queue, left.Get(), right, keep), g_saved = g_wish.save;
  if (g_wish.show == side_by_side) output::present(chain, queue, left.Get(), right);
  else if (g_wish.show != left_eye) show(queue, left.Get(), right);
  if (keep && g_wish.show != left_eye) read_back(queue, left.Get(), nullptr, true);
}

// Before the picture's buffers go: the game waits for its own work, and ours comes after that.
bool pictures_done() {
  bool all = g_shower.wait() && output::done() && g_watch.rest();
  for (auto& r : g_readers)
    if (r.worker.wait()) r.left.Reset(), r.right.Reset();
    else all = false;
  if (all) g_shown.Reset();
  else ACO_LOG("eyes: our copies of the picture aren't done");
  return all;
}

// ---------------------------------------------------------------- the switch
void keep_off(const Reason& why) { g_refused = &why, g_refused_at = g_frame; }
void refuse(const Reason& why) {
  static const Reason* said;
  if (std::exchange(said, &why) != &why || !why.passes) ACO_LOG("eyes: 3D refused: %s", why.flat.why);
  keep_off(why);
}
bool recently(const std::atomic<unsigned>& frame) {
  const unsigned f = frame;
  return f != ~0u && g_frame - f < 30;
}
// Why the right eye can't have the rays, for the player: a load is no reason to change a setting.
const Reason* unfit() {
  const UINT drawn = boxes::drawn(g_frame);
  std::lock_guard guard(g_met_lock);
  const int why = g_unfit;
  return !why ? nullptr : drawn < g_met.needs && !g_met.in_world && g_met.passed < most_tries ? &kLoads : &kUnfit[why - 1];
}
bool about_rays(const Reason* r) { return r == &kLoads || (r >= std::begin(kUnfit) && r < std::end(kUnfit)); }
void forgive() {
  std::lock_guard guard(g_met_lock);
  g_unfit = 0, g_met = {};
}
// Once a frame, while 3D is off.
void see_whether_it_has_passed() {
  const UINT drawn = boxes::drawn(g_frame);
  std::lock_guard guard(g_met_lock);
  if (!g_unfit || g_met.passed >= most_tries) return;
  if (drawn < g_met.needs) g_met.last = g_frame, g_met.builds = g_met.compared = 0;
  if (g_frame - g_met.last < calm) return;
  if (g_met.around ? g_met.compared < 2 : recently(g_traced) && !g_met.builds) return;
  ACO_LOG("eyes: frame %u: ray tracing in 3D may be tried again: for %u frames the world was drawn (%u draws into it in the last one) and nothing was wrong, in %u builds, %u of them compared", g_frame.load(),
          g_frame - g_met.last, drawn, g_met.builds, g_met.compared);
  g_unfit = 0, ++g_met.passed;
}
// What the player can switch off in the game's menu, if it is on now.
const Reason* in_the_way() {
  if (recently(g_generated)) return &kGenerated;
  if (g_unfit && g_set.tracing) return unfit();
  if (rays_kept_out()) return &kTraced;
  return nullptr;
}
bool rays_quiet() { return g_set.tracing || g_traced == ~0u || g_frame - g_traced >= (g_met_rays ? 300u << g_met_rays : 30u); }
void turn_on() {
  if (auto* why = rays_quiet() ? in_the_way() : &kTraced) return refuse(*why);
  if (recently(g_other)) return refuse(kUpscaler);
  LARGE_INTEGER hz, a, b;
  QueryPerformanceFrequency(&hz), QueryPerformanceCounter(&a);
  {
    ClosedGate gate;
    g_fed_known = g_fed, g_again = 0;
    if (!fits()) return keep_off(kMemory);
    if (!make_copies()) {
      drop_copies();
      log_memory("after the attempt");
      return refuse(kCopies);
    }
    g_without = 0, g_lists_seen = 0, g_since = g_frame;
    g_set.stereo = true;
  }
  QueryPerformanceCounter(&b);
  g_phase = Phase::arming;
  ACO_LOG("eyes: copies made in %.0f ms; waiting for a frame with second lists only", double(b.QuadPart - a.QuadPart) * 1000 / double(hz.QuadPart));
  log_memory("with the copies");
}
void turn_off(const char* why, const Reason* reason = nullptr) {
  ACO_LOG("eyes: 3D goes off: %s", why);
  if (reason) keep_off(*reason);
  if (g_phase == Phase::on && g_frame - g_since > 3600) g_tries = 0;
  if (std::lock_guard guard(g_met_lock); g_phase == Phase::on && g_frame - g_since > 600) g_met.passed = 0;
  if (reason == &kStill) {
    g_noticed = true;
    ACO_LOG("eyes: the right eye stood still, time %u of %u", ++g_tries, most_tries);
    if (g_tries >= most_tries) refuse(kStillOften);
  }
  if (reason == &kTraced && ++g_met_rays == most_tries) refuse(kTracedOften);
  if ((reason == &kReturns || reason == &kOldLists || reason == &kUpscaler) && ++g_tries == most_tries) {
    ACO_LOG("eyes: that was attempt %u: 3D isn't tried again until it is switched off and on", g_tries);
    keep_off(kGaveUp);
  }
  g_set.submit = false, g_set.stereo = false;
  g_phase = Phase::closing, g_since = g_frame;
}
void step(Q* queue) {
  const unsigned without = g_without.exchange(0), lists = g_lists_seen.exchange(0);
  switch (g_phase) {
    case Phase::off:
      if (g_unfit && g_rays_ended && !recently(g_traced)) ACO_LOG("eyes: ray tracing is off in the game's settings: 3D may come back"), forgive();
      see_whether_it_has_passed();
      if (about_rays(g_refused)) g_refused = unfit();
      if (g_refused && g_refused->passes && g_frame - g_refused_at >= 600) g_refused = nullptr, g_returns = 0;
      if ((g_refused == &kGenerated || g_refused == &kTraced) && g_frame - g_refused_at >= 60 && !in_the_way() && rays_quiet()) g_refused = nullptr;
      // Not while the window is where no pair can be shown: two eyes would be drawn for a flat picture.
      if (g_wish.stereo && !g_refused && g_frame > g_wish.after && queue && (g_wish.show != side_by_side || output::wanted())) turn_on();
      break;
    case Phase::arming:
      if (!g_wish.stereo) return turn_off("switched off");
      if (auto* why = in_the_way()) return turn_off(why == &kTraced ? "the game's ray tracing came on" : why == &kGenerated ? "the game's frame generation came on" : why->flat.why, why);
      if (g_frame - g_since > 600) return turn_off(kOldLists.flat.why, &kOldLists);
      if (g_frame - g_since < 3 || without || !lists) break;
      {
        ClosedGate gate;
        if (g_fed_known != g_fed) {  // the lists after this one know the new copies
          if (!all_idle()) break;
          g_fed_known = g_fed, g_since = g_frame;
          if (!make_copies()) turn_off("a copy couldn't be made", &kCopies);
          break;
        }
        if (!all_idle()) break;
        if (!copy_contents(queue)) {
          if (std::exchange(g_unfinished, false)) turn_off(kUnfinished.flat.why, &kUnfinished);
          break;
        }
        g_set.submit = true;
      }
      g_phase = Phase::on;
      g_watch.forget();  // the copies' new contents are no sign of life
      ACO_LOG("eyes: 3D is on from frame %u, %.4f m apart", g_frame + 1, published().distance);
      log_memory("in 3D");
      break;
    case Phase::on:
      if (!g_wish.stereo) return turn_off("switched off");
      if (auto* why = in_the_way()) return turn_off(why == &kTraced ? "the game's ray tracing came on" : why == &kGenerated ? "the game's frame generation came on" : why->flat.why, why);
      if (dlss::trouble()) return turn_off(dlss::trouble(), &kDlss);
      if (g_watch.stands()) return turn_off(kStill.flat.why, &kStill);
      if (recently(g_other)) {
        if (!g_from_start) return turn_off("DLSS draws, and the right eye has none", &kUpscaler);
        EYES_NOTE("DLSS draws, and the right eye has none");
      }
      if (g_wish.show == side_by_side && output::unwanted()) return output::broken() ? turn_off(kNoPair.flat.why, &kNoPair) : turn_off("the window can't show it where it is now");
      if (without && !g_from_start) {
        if (g_frame - std::exchange(g_returned_at, g_frame.load()) > 600) g_returns = 0;
        if (++g_returns > 5) return turn_off(kReturns.flat.why, &kReturns);
        ACO_LOG("eyes: %u lists without a second one in frame %u: the right eye starts again from the left one's contents", without, g_frame.load());
        g_set.submit = false, g_phase = Phase::arming, g_since = g_frame;
      } else if (g_fed_known != g_fed) {
        if (g_frame - std::exchange(g_again_seen, g_frame.load()) > 600) g_again = 0;
        if (++g_again > 5) {
          g_fed_known = g_fed;
          EYES_NOTE("buffers filled from what the GPU writes keep coming: from here on they are shared until 3D is switched on again");
          break;
        }
        ACO_LOG("eyes: frame %u: the right eye starts again, with copies of the buffers found since", g_frame.load());
        g_set.submit = false, g_phase = Phase::arming, g_since = g_frame;
      }
      break;
    case Phase::closing: {
      if (g_set.generate && !generate::settled()) break;
      ClosedGate gate;
      if ((g_frame - g_since) % 600 == 599) ACO_LOG("eyes: 3D still isn't off after %u frames: a list is open, or the GPU isn't done", g_frame - g_since);
      // A generator that really runs lets the game's queue wait for work that another thread still has to send, and the closed gate holds that thread back
      // (captured, r11). So then the wait is short, and the gate opens again before the next try.
      const bool generated = recently(g_generated);
      if (generated && g_frame < g_close_at) break;
      if (!no_list_open() || !all_idle(generated ? 50 : 3000) || !pictures_done()) {
        g_close_at = g_frame + 8;
        break;
      }
      if (g_set.generate) generate::give_back();
      dlss::give_back();
      drop_copies();
      g_phase = Phase::off;
      ACO_LOG("eyes: 3D is off, all copies given back");
      log_memory("after");
    }
  }
}
// What is wanted comes into use between two frames, once the GPU is done with all that was moved by the old distance and groups: such blocks are
// written anew where they lie, and a loop's length or an address in a block that changes while it is read can hang the GPU.
unsigned g_again_at{};
void follow() {
  auto want = published();
  const auto now = moving();
  std::optional<ClosedGate> gate;
  bool idle{};
  want.distance = comfort::limited(want.distance, g_set.submit, [&] {
    gate.emplace();
    return idle = all_idle(100);
  });
  if (want == now || (g_frame < g_again_at && !idle)) return;
  if (g_set.fault == Settings::torn && want.distance != now.distance) want.groups = now.groups;
  g_moved_at = g_frame;
  if (!g_set.submit) return move_by(want);
  if (!gate) gate.emplace();
  if (g_set.fault != Settings::early && !idle && !all_idle(100)) return void(g_again_at = g_frame + 16);
  move_by(want);
}
thread_local int t_presenting{};
struct Presenting {
  Presenting(IDXGISwapChain* chain, UINT flags) {
    if (!t_presenting++ && !(flags & DXGI_PRESENT_TEST)) before_present(chain);
  }
  ~Presenting() { --t_presenting; }
};
HRESULT WINAPI present(IDXGISwapChain* chain, UINT sync, UINT flags) {
  Presenting scope(chain, flags);
  if (HRESULT result; t_presenting == 1 && !(flags & DXGI_PRESENT_TEST) && generate::present(chain, sync, flags, result)) return result;
  return real<&IDXGISwapChain::Present>(chain, sync, flags);
}
HRESULT WINAPI present1(IDXGISwapChain1* chain, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* p) {
  Presenting scope(chain, flags);
  if (HRESULT result; t_presenting == 1 && !(flags & DXGI_PRESENT_TEST) && generate::present(chain, sync, flags, result)) return result;  // all of the picture, whatever changed
  return real<&IDXGISwapChain1::Present1>(chain, sync, flags, p);
}
// If the GPU doesn't finish our copies, we keep the old buffers, so that nothing goes while it is read; the game's call then has to say what it makes of that.
HRESULT WINAPI resize(IDXGISwapChain* chain, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT flags) {
  pictures_done();
  if (!generate::resizing(chain)) return DXGI_ERROR_WAS_STILL_DRAWING;
  return real<&IDXGISwapChain::ResizeBuffers>(chain, n, w, h, f, flags);
}
HRESULT WINAPI resize1(IDXGISwapChain3* chain, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT flags, const UINT* nodes, IUnknown* const* queues) {
  pictures_done();
  if (!generate::resizing(chain)) return DXGI_ERROR_WAS_STILL_DRAWING;
  DXGI_SWAP_CHAIN_DESC d{};
  std::vector<IUnknown*> own;  // the buffers belong to the queue that the chain is on
  if (auto* q = queues ? generate::queue_of(chain) : nullptr; q && SUCCEEDED(chain->GetDesc(&d))) own.assign(n ? n : d.BufferCount, q), queues = own.data();
  return real<&IDXGISwapChain3::ResizeBuffers1>(chain, n, w, h, f, flags, nodes, queues);
}
}  // namespace

Gate::Gate() {
  auto& me = mine();
  if (me.depth++) return;
  for (;;) {
    me.in.store(1, std::memory_order_relaxed);
    std::atomic_signal_fence(std::memory_order_seq_cst);  // the processor's part is done by FlushProcessWriteBuffers
    if (!g_closed.load(std::memory_order_acquire)) return;
    me.in.store(0, std::memory_order_release);
    while (g_closed.load(std::memory_order_acquire)) Sleep(1);
  }
}
Gate::~Gate() {
  auto& me = mine();
  if (!--me.depth) me.in.store(0, std::memory_order_release);
}
ClosedGate::ClosedGate() {
  g_closing.lock();
  auto& me = mine();
  ++me.depth;
  g_closed.store(1, std::memory_order_seq_cst);
  FlushProcessWriteBuffers();
  std::vector<Inside*> all;
  {
    std::lock_guard guard(g_threads_lock);
    all = g_threads;
  }
  for (auto* t : all)
    while (t != &me && t->in.load(std::memory_order_acquire)) Sleep(0);
}
ClosedGate::~ClosedGate() {
  --mine().depth;
  g_closed.store(0, std::memory_order_release);
  g_closing.unlock();
}

// Whether the game is set to trace rays, from its own settings file, which is only read. So 3D doesn't come on in the main menu, where nothing is traced
// yet, only to go off again in the first load. When the game writes the file isn't known: a change in its menu may show there only at its end.
void read_games() {
  static const std::wstring file = [] {
    wchar_t other[MAX_PATH]{}, exe[MAX_PATH]{};
    if (GetPrivateProfileStringW(L"eyes", L"game_settings", L"", other, MAX_PATH, (aco::module_dir() + L"\\" EYES_FILE L".ini").c_str())) return std::wstring(other);  // for tests
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const wchar_t* name = wcsrchr(exe, L'\\');
    if (!name || _wcsicmp(name + 1, L"ACBlackFlag.exe")) return std::wstring();
    using Folder = HRESULT(WINAPI*)(const GUID&, DWORD, HANDLE, wchar_t**);
    constexpr GUID documents{0xFDD39AD0, 0x238F, 0x46AF, {0xAD, 0xB4, 0x6C, 0x85, 0x48, 0x03, 0x69, 0xC7}};
    const auto folder = reinterpret_cast<Folder>(GetProcAddress(LoadLibraryW(L"shell32.dll"), "SHGetKnownFolderPath"));
    wchar_t* path{};
    if (!folder || FAILED(folder(documents, 0, nullptr, &path))) return std::wstring();
    const auto found = std::wstring(path) + L"\\Assassin's Creed Black Flag Resynced\\ACBlackFlag.ini";
    CoTaskMemFree(path);
    return found;
  }();
  static FILETIME read{};
  WIN32_FILE_ATTRIBUTE_DATA info{};
  if (file.empty() || !GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &info) || !CompareFileTime(&info.ftLastWriteTime, &read)) return;
  read = info.ftLastWriteTime;
  const int mode = int(GetPrivateProfileIntW(L"Feature", L"gi_mode", -1, file.c_str()));
  // Only the change counts: a file that said "off" while the game traced isn't to be believed, and 3D would come and go.
  if (g_rays_asked && !mode) g_rays_ended = true;
  g_rays_asked = mode > 0;
  ACO_LOG("eyes: the game's settings file says ray tracing is %s", mode < 0 ? "not known" : mode ? "on" : "off");
}
void read_settings(bool first) {
  if (g_set.on && packaged) read_games();
  const auto file = aco::module_dir() + L"\\" EYES_FILE L".ini";
  WIN32_FILE_ATTRIBUTE_DATA info{};
  GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &info);
  if (!first && !CompareFileTime(&info.ftLastWriteTime, &g_read)) return;
  g_read = info.ftLastWriteTime;
  // All keys in one read: the file may be replaced at any time, and what belongs together must come from the same one.
  static wchar_t lines[8192], shared[4096], frames[1024];
  lines[GetPrivateProfileSectionW(L"eyes", lines, 8190, file.c_str())] = 0;
  shared[GetPrivateProfileSectionW(L"stereo", shared, 4094, file.c_str())] = 0;
  frames[GetPrivateProfileSectionW(L"fg", frames, 1022, file.c_str())] = 0;
  const auto find = [&](const wchar_t* lines, const wchar_t* key, const wchar_t* fallback) {
    const auto plain = [](std::wstring_view v) {
      while (!v.empty() && v.front() <= L' ') v.remove_prefix(1);
      while (!v.empty() && v.back() <= L' ') v.remove_suffix(1);
      return std::string(v.begin(), v.end());
    };
    const auto name = plain(key);
    for (const wchar_t* line = lines; *line; line += wcslen(line) + 1)
      if (const auto* equals = wcschr(line, L'='); equals && !_stricmp(plain({line, size_t(equals - line)}).c_str(), name.c_str())) return plain(equals + 1);
    return plain(fallback);
  };
  const auto text = [&](const wchar_t* key, const wchar_t* fallback = L"") { return find(lines, key, fallback); };
  // [stereo] has the names and units that all our games share (dist/options/catalogue.toml). A key in [eyes] goes before.
  const auto option = [&](const wchar_t* key, const wchar_t* fallback = L"") { return find(shared, key, fallback); };
  const bool before = g_wish.stereo;
  const auto mode = option(L"mode"), wanted = text(L"stereo");
  g_wish.stereo = !wanted.empty() ? atoi(wanted.c_str()) != 0 : mode == "sbs" || (mode == "auto" && output::told_3d());
  g_wish.compare = unsigned(atoi(text(L"compare").c_str())), g_wish.save = unsigned(atoi(text(L"save").c_str())), g_wish.record = unsigned(atoi(text(L"record").c_str()));
  g_wish.interface_ = unsigned(atoi(text(L"interface").c_str())), g_wish.interface_frames = unsigned(std::max(1, atoi(text(L"interface_frames", L"120").c_str())));
  g_wish.readers = std::clamp(atoi(text(L"readers", L"99").c_str()), 0, 99);
  g_wish.batch = std::clamp(atoi(text(L"batch", L"16").c_str()), 1, 1024);
  g_wish.tails = atoi(text(L"tails").c_str()) != 0;
  particles::turn(text(L"share")), g_set.streaming_check = unsigned(std::max(0, atoi(text(L"streaming_check").c_str())));
  g_set.exposure_check = unsigned(std::max(0, atoi(text(L"exposure_check").c_str())));
  g_wish.after = unsigned(atoi(text(L"after", L"300").c_str()));
  g_wish.spare_video = atof(text(L"spare_video", L"1").c_str()), g_wish.spare_system = atof(text(L"spare_system", L"6").c_str());
  const auto either = [&](const wchar_t* key, const wchar_t* fallback = L"") {
    const auto own = text(key);
    return own.empty() ? option(key, fallback) : own;
  };
  comfort::want(atof(either(L"max_crossed").c_str()));
  const auto markers = either(L"markers", L"0");  // front, through, or 1 for front as in our other games. On the map they are the same, and there are no others yet
  worldmap::want(markers == "front" || markers == "through" || atoi(markers.c_str()) != 0);
  g_wish.convergence = std::max(0., atof(either(L"convergence").c_str()));
  const auto how = either(L"show", mode.empty() ? L"left" : L"sbs");
  g_wish.show = how == "right" ? right_eye : how == "middles" ? middles : how == "sbs" || how == "diff" ? side_by_side : left_eye;
  output::g_difference = how == "diff", output::g_swap = atoi(either(L"swap").c_str()) != 0, output::g_pointer = either(L"cursor", L"depth") == "depth";
  const auto generated = [&](const wchar_t* key, const wchar_t* own) {  // [fg] too has the shared names; in [eyes] they are `generate`, `multiplier`, `hz`
    const auto here = text(own);
    return here.empty() ? find(frames, key, L"0") : here;
  };
  const auto generation = [&](const wchar_t* key, const wchar_t* own) { return unsigned(std::max(0, atoi(generated(key, own).c_str()))); };
  generate::Wish wish;
  wish.on = generation(L"enabled", L"generate") != 0, wish.multiplier = generation(L"multiplier", L"multiplier"), wish.automatic = generated(L"multiplier", L"multiplier") == "auto";
  wish.low = generation(L"count_min", L"count_min"), wish.high = generation(L"count_max", L"count_max");
  if (!wish.high) wish.high = 6;
  wish.hz = generation(L"target_hz", L"hz"), wish.hudless = generation(L"hudless", L"hudless") != 0, wish.nearer = generated(L"hud", L"hud") == "nearer";
  generate::want(wish);
  const auto groups = text(L"groups");
  // `separation` is each eye's millimetres from the middle, `distance` the metres between the eyes. The left eye stays where the game's camera is.
  const auto apart = text(L"distance");
  const Moves moves{apart.empty() ? atof(option(L"separation").c_str()) * 2 / 1000 : atof(apart.c_str()), rows::groups(groups), atoi(text(L"lamplight").c_str()) != 0};
  publish(moves);
  if (!first && groups != g_groups) {
    ACO_LOG("eyes: the groups that move are now %s", rows::names(moves.groups).c_str());
    rows::announce("eyes", groups);
  }
  g_groups = groups;
  if (g_wish.stereo != before) g_refused = nullptr, g_returns = g_tries = g_met_rays = 0, forgive();
  if (first) {
    // The mod's hooks can only come with the device. Without 3D at the start there are none, and it needs a new start.
    g_set.on = packaged ? g_wish.stereo : atoi(text(L"enabled").c_str());
    g_set.check = atoi(text(L"check").c_str());
    g_set.dlss = atoi(text(L"dlss", packaged ? L"1" : L"0").c_str());
    g_set.tracing = atoi(text(L"tracing", packaged ? L"0" : L"1").c_str());
    g_set.hold_generator = atoi(text(L"hold_generator", packaged ? L"1" : L"0").c_str());
    g_set.generate = g_set.on && g_set.dlss && wish.on;
    if (g_set.generate) g_set.hold_generator = true;  // two of them would generate from each other's pictures
    g_set.shaders = atoi(text(L"shaders").c_str());
    g_set.report = unsigned(std::max(atoi(text(L"report", L"512").c_str()), 1));
    g_set.helpers = std::clamp(atoi(text(L"helpers", L"5").c_str()), 0, 15);
    g_set.cached = _strtoui64(text(L"cached").c_str(), nullptr, 10);
    move_by(moves);
    const auto off = text(L"off"), fault = text(L"fault");
    const std::pair<const char*, unsigned> kinds[] = {{"reserved", reserved}, {"placed", placed}, {"committed", committed}, {"constants", constants}, {"predication", predication},
                                                      {"queries", queries}, {"indirect", indirect}, {"contents", contents}, {"fed", fed}};
    for (auto [name, bit] : kinds)
      if (off.find(name) != off.npos) g_set.off |= bit;
    g_set.fault = fault == "delay" ? Settings::delay : fault == "narrow" ? Settings::narrow : fault == "full" ? Settings::full : fault == "unfilled" ? Settings::unfilled : fault == "leftover" ? Settings::leftover : fault == "aside" ? Settings::aside : fault == "lock" ? Settings::lock : fault == "alone" ? Settings::alone : fault == "torn" ? Settings::torn : fault == "rewrite" ? Settings::rewrite : fault == "early" ? Settings::early : fault == "history" ? Settings::history : fault == "rest" ? Settings::rest : fault == "nolist" ? Settings::nolist : fault == "seldom" ? Settings::seldom : fault == "old" ? Settings::old : fault == "rays" ? Settings::rays : fault == "owner" ? Settings::owner : fault == "heaps" ? Settings::near_heaps : fault == "still" ? Settings::still : fault == "quads" ? Settings::quads : fault == "few" ? Settings::few : fault == "stale" ? Settings::stale : fault == "lag" ? Settings::lag : fault == "whole" ? Settings::whole : fault == "direct" ? Settings::direct : fault == "once" ? Settings::once : fault == "bare" ? Settings::bare : fault == "trusting" ? Settings::trusting : Settings::none;
    g_saved = g_wish.save, g_recorded = g_wish.record, g_interface = g_wish.interface_;
    interface_::start(atoi(text(L"interface_keep").c_str()) != 0);
    glide::start(unsigned(std::clamp(atoi(text(L"glide_count").c_str()), 0, 100000)));
    g_from_start = g_wish.stereo && atoi(text(L"from_start").c_str());  // for tests: copies with the first resource
    if (g_from_start) g_set.copies = g_set.stereo = g_set.submit = true, g_phase = Phase::on;
  }
  ACO_LOG("eyes: %s, 3D %s, DLSS for the right eye %s, distance %.4f, convergence %.2f, show %d, compare %u, save %u, off 0x%x, fault %d, helpers %d, cached %llu, tails %d, readers %d, batch %d, lamplight %d, groups %s", g_set.on ? "loaded" : "switched off", g_wish.stereo ? "wanted" : "off",
          g_set.dlss ? "on" : "off", moves.distance, g_wish.convergence.load(), int(g_wish.show), g_wish.compare, g_wish.save, g_set.off, int(g_set.fault), g_set.helpers, (unsigned long long)g_set.cached, int(g_wish.tails), g_wish.readers.load(), g_wish.batch.load(), int(moves.lamplight),
          groups.empty() ? "main" : groups.c_str());
}
void queue_made(Q* queue, const D3D12_COMMAND_QUEUE_DESC& d) {
  if (g_set.generate && t_alone) return;  // made by NVIDIA's library for our own generated frames: no generator of the game's
  // Resynced's own queues have priority 0; frame generation at 2x brings two of priority 100 (captured, r11).
  const char* maker = framegen::maker();
  const bool other = maker || d.Priority >= D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
  std::lock_guard guard(g_queues_lock);
  g_queues.push_back({queue, d.Type, other, nullptr});
  ACO_LOG("eyes: queue %p type %d priority %d%s", static_cast<void*>(queue), int(d.Type), int(d.Priority), !other ? "" : maker && !strcmp(maker, "DLSS") && g_set.hold_generator ? ": taken for frame generation's, repeated only while that is kept off" : ": taken for frame generation's, not repeated");
  if (maker) ACO_LOG("eyes: that queue is made by %s frame generation", maker);
  const auto keep = [&](auto& queues) {
    if (auto free = std::find(std::begin(queues), std::end(queues), nullptr); free != std::end(queues)) *free = queue;
  };
  if (other) keep(g_foreign);
  if (maker && !strcmp(maker, "DLSS")) keep(g_nvidias);
  watch(queue, [](void* p) {
    Gate gate;
    std::lock_guard guard2(g_queues_lock);
    std::erase_if(g_queues, [&](const Owned& o) { return o.queue == p; });
    tails::gone(static_cast<Q*>(p)), glide::gone(static_cast<Q*>(p));
    for (auto* all : {&g_foreign, &g_nvidias})
      for (auto& f : *all)
        if (f == p) f = nullptr;
  }, queue);
}
bool foreign(Q* queue) {
  for (auto& f : g_foreign)
    if (f.load(std::memory_order_relaxed) == queue) {
      const bool fault = g_set.fault == Settings::still || (g_set.fault == Settings::once && !g_noticed), idle = !fault && framegen::kept_off() && std::any_of(std::begin(g_nvidias), std::end(g_nvidias), [&](auto& q) { return q.load(std::memory_order_relaxed) == queue; });
      // Held off, it makes no frames, but Streamline still carries the game's finished picture through this queue into the window's buffer (captured, r11;
      // live, r24, where the right eye stood still because of that). So its lists are the game's, and are repeated.
      if (idle) {
        EYES_NOTE("NVIDIA's generator is kept off, but the finished picture comes through its queue: that is repeated for the right eye");
        return false;
      }
      if (!fault) g_generated = g_frame.load();
      return true;
    }
  return false;
}
void submitted(Q*, UINT without) { g_without += without + (g_set.fault == Settings::old), ++g_lists_seen; }
void motion_blurred() { g_blurred.store(g_frame.load(std::memory_order_relaxed), std::memory_order_relaxed); }
unsigned last_blurred() { return g_blurred; }
void rays_traced() { g_traced.store(g_frame.load(std::memory_order_relaxed), std::memory_order_relaxed); }
bool rays_lately() { return recently(g_traced); }
// Asked before each submission: the build is recorded before its list is sent, so not even its first frame runs for the right eye.
bool rays_kept_out() { return g_set.tracing ? g_unfit != 0 : g_rays_asked || recently(g_traced); }
void rays_fit(const boxes::Finding& found) {
  if (!g_unfit) return;
  std::lock_guard guard(g_met_lock);
  g_met.builds += found.builds, g_met.compared += found.compared;
}
void rays_unfit(const boxes::Finding& found, UINT drawn) {
  std::lock_guard guard(g_met_lock);
  g_met.last = g_frame, g_met.builds = g_met.compared = 0;
  if (g_unfit) return void(g_met.around |= found.why == boxes::around);
  const bool seen = g_set.stereo && g_set.submit;  // by the right eye
  g_unfit = found.why, g_met.around = found.why == boxes::around, g_met.in_world = seen && drawn, g_met.needs = seen ? std::max(drawn * world_is, 1u) : 1;
  g_rays_ended = false;
  ACO_LOG("eyes: frame %u: no ray tracing in 3D: %s", g_frame.load(), kUnfit[found.why - 1].flat.why);
  if (found.detail) ACO_LOG("eyes: about what rays meet: %s", found.detail);
  if (drawn) ACO_LOG("eyes: that was with a world: %u draws into it in the frame before", drawn);
  else ACO_LOG("eyes: that was without a drawn world: in the frame before nothing was drawn into it, as on a loading screen or in a menu");
  if (g_met.passed >= most_tries) ACO_LOG("eyes: it has passed %u times and come back: 3D isn't tried again until it is switched off and on", g_met.passed);
  else ACO_LOG("eyes: 3D was %s: this passes once the world is drawn for %u frames, %u draws or more in each, and nothing is wrong", seen ? "on" : "off", calm, g_met.needs);
}
void other_code_drew() { g_other.store(g_frame.load(std::memory_order_relaxed), std::memory_order_relaxed); }
bool switched_on() { return g_phase == Phase::on; }
double convergence() { return g_wish.convergence; }
bool gpu_tails() { return g_wish.tails; }
int readers() { return g_wish.readers; }
int batch() { return g_wish.batch; }

void swapchain_made(IDXGISwapChain* chain, IUnknown* queue) {
  ComPtr<Q> q;
  if (queue) queue->QueryInterface(IID_PPV_ARGS(&q));
  aco::hook_vtable(chain, slot_of<&IDXGISwapChain::Present>(), reinterpret_cast<void*>(present));
  aco::hook_vtable(chain, slot_of<&IDXGISwapChain::ResizeBuffers>(), reinterpret_cast<void*>(resize));
  if (ComPtr<IDXGISwapChain3> newer; SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&newer))))
    aco::hook_vtable(newer.Get(), slot_of<&IDXGISwapChain3::ResizeBuffers1>(), reinterpret_cast<void*>(resize1));
  if (ComPtr<IDXGISwapChain1> newer; SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&newer))))
    aco::hook_vtable(newer.Get(), slot_of<&IDXGISwapChain1::Present1>(), reinterpret_cast<void*>(present1));
  std::lock_guard guard(g_queues_lock);
  std::erase_if(g_chains, [&](const Chain& c) { return c.chain == chain; });
  g_chains.push_back({chain, q.Get()});
}
void before_present(IDXGISwapChain* chain) {
  const unsigned frame = ++g_frame;
  if (g_set.on) aco::quiver_init();  // connects only if Quiver has offered a channel
  if (frame % 16 == 0) read_settings(false);
  Q* queue{};
  {
    std::lock_guard guard(g_queues_lock);
    for (const auto& c : g_chains)
      if (c.chain == chain) queue = c.queue;
  }
  const bool stopped = g_phase == Phase::on && rays_kept_out();  // part of this frame ran for the left eye only, and step() ends 3D
  if (g_phase == Phase::on && g_set.submit && queue && !stopped) {
    pictures(chain, queue);
    if (g_recorded != g_wish.record) g_recorded = g_wish.record, record::ask();
  }
  // While the right eye starts again (new buffers, a load) the window stays a pair, with the left eye's picture in both halves: without
  // its tag the display would change over twice.
  if (g_wish.show != side_by_side) output::rest(kOff);
  else if (const auto left = (g_phase == Phase::arming || stopped) && output::paired() && queue ? picture(chain) : nullptr) output::present(chain, queue, left.Get(), nullptr);
  else if (g_phase != Phase::on || !g_set.submit) {
    if (g_wish.stereo && !g_refused) output::look(chain);
    else output::rest(g_wish.stereo ? g_refused->flat : kOff);
  }
  worldmap::frame();
  if (interface_::keeps()) {
    DXGI_SWAP_CHAIN_DESC d{};
    chain->GetDesc(&d);
    interface_::frame(d.BufferDesc.Width, d.BufferDesc.Height);
    if (g_interface != g_wish.interface_) {
      if (g_phase == Phase::on) g_interface = g_wish.interface_, interface_::ask(g_wish.interface_, g_wish.interface_frames);
      else EYES_NOTE("the interface is written down as soon as 3D is on");
    }
  }
  glide::frame();
  follow();  // after the pictures, which were drawn with the old distance
  record::frame(queue);
  if (g_set.tracing) boxes::report(frame);
  step(queue);
}
}  // namespace anvil12::eyes

#pragma once
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "core/frame_metrics.h"
#include "ports/bifrost_pack.h"

namespace bifrost {
int64_t now_us();
void wait_until(int64_t t_us);

// Presentation for frame generation from Bifrost's own thread and command queue (docs/PORTS.md,
// Bifrost, "Frame pacing"). The game renders into Bifrost's backbuffers; the swapchain belongs to
// a second direct queue, so each present waits only for its own frame, not for whatever the game
// has queued since. Generated and real frames are presented one step apart (real-frame interval /
// multiplier) while the game already works on the next frame. In 3D every picture is a pair, and this thread also
// puts the two eyes next to each other (EyePack): both eyes of a present always belong to the same moment.
class Pacer {
 public:
  using RealPresent = HRESULT (*)(IDXGISwapChain* chain, UINT interval, UINT flags);
  static constexpr unsigned max_generated = 5;
  // One real frame's presents: its generated frames in order, then the real frame.
  struct Job {
    IDXGISwapChain* chain{};
    UINT interval{}, flags{};
    ID3D12Fence* fence{};  // on the game queue
    UINT64 ready[max_generated]{}, real_ready{};
    ID3D12Resource* generated[max_generated][2]{};  // left, right; in 2D only the first
    ID3D12Resource* real[2]{};
    bool pair{};  // 3D
    EyePack::Display display{};
    unsigned generated_count{}, multiplier{};
    int set{}, stamp{-1};
    int64_t arrive{};
    UINT64 frame{};
    bool continued{};  // the previous game frame was generated too
  };

  // [fg] present_thread (default on): decided before the swapchain exists. Not in 3D in Valhalla; in Mirage only when
  // frame generation is on at the start (guides::wanted).
  static bool wanted();
  Pacer(ID3D12CommandQueue* game, ID3D12CommandQueue* present, RealPresent real);
  ~Pacer();
  ID3D12CommandQueue* queue() const { return present_queue.Get(); }
  bool ready() const { return ok; }

  // The game's backbuffers.
  HRESULT get_buffer(IDXGISwapChain* chain, UINT index, REFIID iid, void** out);
  UINT current_index() const { return game_index; }
  ID3D12Resource* game_buffer() const;
  // After each game Present: the next game backbuffer, and a GPU wait so the game queue doesn't
  // overwrite it while the present queue still reads it.
  void advance(IDXGISwapChain* chain);
  // Before anything the presents read is released or made anew: true once no job is left and the present queue has done
  // all it was given. False after 2 s: then nothing may be released.
  bool settle();
  // Before ResizeBuffers: every present done, no swapchain buffer held. False after `ms`: nothing was released. Long, because a
  // slow resize is better than a game that takes the failure for a lost card and quits.
  bool release_buffers(int ms = 10000);
  // Presents the game's frame now on the game thread (no generation this frame). In 3D with `display` set, and the
  // right eye's picture, or null to show the game's one picture to both eyes.
  HRESULT present_now(IDXGISwapChain* chain, UINT interval, UINT flags, int64_t arrive, ID3D12Resource* right = nullptr,
                      const EyePack::Display* display = nullptr);
  // Generated presents: the set a job reads must not be rewritten by the game queue too early.
  void guard_set(int set);
  void enqueue(const Job& job);
  // Waits until at most `outstanding` jobs are queued or running. That is this side only: the present queue can still be
  // busy with what a finished job gave it (settle, guard_set). False after `ms`.
  bool join(size_t outstanding, int ms = 500);
  HRESULT status() { return last_status.exchange(S_OK); }
  // GPU timestamps around the evaluation on the game queue (frame done, first generated done).
  int stamp_slot();
  void stamp(ID3D12GraphicsCommandList* list, int slot, int which);
  // Game-thread bookkeeping for the periodic log line.
  void game_waited(int64_t limiter_us) { limiter_total += limiter_us; }
  // The frame generation backend named in the 5 s report ("DLSS-G" or "FSR FG").
  void backend_label(const char* name) { label.store(name); }
  void trace_poll();

 private:
  struct Slot {
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
    UINT64 done{};
  };
  void loop();
  void run(const Job& job, HANDLE event);
  // Records the copy, or the packing of a pair, into the swapchain's buffer.
  void put(ID3D12GraphicsCommandList* list, ID3D12Resource* bb, ID3D12Resource* const (&eyes)[2],
           D3D12_RESOURCE_STATES state, const EyePack::Display* display);
  bool open_pack(DXGI_FORMAT format);
  int64_t show(const Job& job, ID3D12Resource* const (&source)[2], D3D12_RESOURCE_STATES state, UINT64 ready, char kind,
               aco::FrameKind reported, int gi, int64_t step, HRESULT& hr);
  ID3D12GraphicsCommandList* begin();
  UINT64 submit();
  ID3D12Resource* swap_buffer(IDXGISwapChain* chain);
  bool wait_fence(ID3D12Fence* fence, UINT64 value, HANDLE event, DWORD ms);
  bool reached(ID3D12Fence* fence, UINT64 value, int ms = 2000);
  bool behind();
  bool game_done();  // the game queue has done all it was given so far; waits at most 2 s
  bool gpu_us(UINT64 ticks, int64_t* out);
  void report(int64_t now);

  Microsoft::WRL::ComPtr<ID3D12Device> device;
  Microsoft::WRL::ComPtr<ID3D12CommandQueue> game_queue, present_queue;
  Microsoft::WRL::ComPtr<ID3D12Fence> present_fence, frame_fence;
  RealPresent real_present;
  bool ok{};
  std::array<Slot, 16> slots;
  size_t slot_index{};
  UINT64 present_value{}, frame_value{};
  std::mutex record;  // slots and present queue submissions
  // 3D: per slot two shader views and a target view.
  EyePack pack;
  bool packs{};
  Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> pack_views, pack_targets;

  std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> proxies, swap_buffers;
  std::vector<UINT64> proxy_read;
  UINT game_index{};
  std::atomic<UINT64> set_read[2]{};

  Microsoft::WRL::ComPtr<ID3D12QueryHeap> stamps;
  Microsoft::WRL::ComPtr<ID3D12Resource> stamp_buffer;
  const UINT64* stamp_values{};
  static constexpr int stamp_frames = 32, stamp_presents = 64;
  int next_frame_stamp{};
  std::atomic<const char*> label{"DLSS-G"};
  double ticks_per_us{};

  std::thread thread;
  std::mutex jobs_lock;
  std::condition_variable jobs_changed;
  std::deque<Job> jobs;
  bool active{}, stop{};
  std::atomic<HRESULT> last_status{S_OK};

  // Present thread state.
  int64_t last_real_call{}, last_produced{}, interval_us{};
  bool produced_on_gpu{};
  UINT64 last_frame{};
  // Periodic statistics (present thread unless noted).
  int64_t report_at{}, prev_call{};
  unsigned shown_real{}, shown_generated{}, dropped{}, late{}, catchups{};
  double gap_sum{}, gap_sq{}, gap_max{};
  unsigned gaps{};
  double dlssg_us{};
  unsigned dlssg_n{};
  std::atomic<int64_t> join_total{}, limiter_total{};
  std::atomic<unsigned> join_count{}, plain{};
  int64_t current_step{};
};
}  // namespace bifrost

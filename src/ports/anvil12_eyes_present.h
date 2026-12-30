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

// Shows drawn and generated pictures at even distances, from a thread and a queue of its own, while the game already works on its next frame. The
// timing is Bifrost's and Fanous's (bifrost_pacer.cpp; docs/FRAME_GENERATION.md); the rest is written for the second eye's base, whose hooks these
// calls go past. The swapchain belongs to our queue, and the game draws into buffers of ours.
namespace anvil12::eyes {
int64_t now_us();
void wait_until(int64_t us);

class Presenter {
 public:
  static constexpr unsigned most = 5;  // generated pictures between two drawn ones
  // The state that drawn halves are in while nobody writes them. Our queue copies from them as they are: the game's can still read them meanwhile.
  static constexpr auto drawn_rest = D3D12_RESOURCE_STATES(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE);
  // What one of the game's frames shows: its generated pictures in order, then the drawn one. Each as two halves side by side.
  struct Job {
    UINT sync{}, flags{};
    ID3D12Fence* fence{};  // on the game's queue
    UINT64 ready[most]{}, real_ready{};
    ID3D12Resource *made[most][2]{}, *real[2]{};
    unsigned count{}, multiplier{1};
    int64_t least{};  // microseconds that the game is given for a frame, so that all its pictures fit the display; 0: it isn't held back
    int set{}, stamp{-1};
    UINT64 frame{};
    bool continued{};  // pictures were generated for the frame before, too
  };
  explicit Presenter(ID3D12CommandQueue* game);
  ~Presenter();
  bool ready() const { return ok_; }
  ID3D12CommandQueue* queue() const { return own_.Get(); }

  // The chain made on queue(). No reference is held: whoever gives the last one back ends this first.
  void attach(IDXGISwapChain3* chain) { chain_ = chain; }
  HRESULT get_buffer(UINT index, REFIID iid, void** out);
  UINT current_index() const { return index_; }
  ID3D12Resource* picture() const { return index_ < buffers_.size() ? buffers_[index_].Get() : nullptr; }  // that the game has just drawn
  // After each of the game's presents: its next buffer, which its queue doesn't write before ours has read it.
  void advance();
  HRESULT present_now(UINT sync, UINT flags);  // on the game's thread: the picture as it is
  void enqueue(const Job& job);
  bool join(size_t outstanding, int ms = 500);  // until at most so many jobs are left. That is this side only: the queue can still be at work
  void guard(int set);                          // the game's queue doesn't write this set before ours has read it
  bool settle();                                // nothing left to show, and our queue is done. False after 2 s: then nothing may be released
  bool release_buffers();                       // before ResizeBuffers. False after 10 s: nothing was released
  HRESULT status() { return status_.exchange(S_OK); }
  // Times on the card, a slot for each of the game's frames.
  enum Mark { begun, first, all, game, marks };  // the generator begins, has made the first picture, has made all; and before them, the game's first list
  int stamp_slot();
  void stamp(ID3D12GraphicsCommandList* list, int slot, Mark which);
  // Before the game's next list on its queue: from there to `all` is what the card has to do for a frame. With nothing else on that queue in between.
  void frame_begins(ID3D12CommandQueue* queue);
  double busy() { return double(busy_.exchange(0)); }  // that time of the newest frame, microseconds; 0: none since the last call
  void held(int64_t us) { held_ += us; }  // how long the game was kept waiting, for the report

 private:
  struct Slot {
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
    UINT64 done{};
  };
  void loop();
  void run(const Job& job, HANDLE event);
  int64_t show(const Job& job, ID3D12Resource* const (&halves)[2], D3D12_RESOURCE_STATES state, UINT64 ready, bool generated);
  ID3D12GraphicsCommandList* begin();
  bool submit();
  ID3D12Resource* swap_buffer();
  bool behind();
  void report(int64_t now);

  IDXGISwapChain3* chain_{};
  Microsoft::WRL::ComPtr<ID3D12Device> device_;
  Microsoft::WRL::ComPtr<ID3D12CommandQueue> game_, own_;
  Microsoft::WRL::ComPtr<ID3D12Fence> shown_, drawn_;  // on our queue; on the game's
  bool ok_{};
  std::array<Slot, 3 * (most + 1)> slots_;
  size_t slot_{};
  UINT64 shown_value_{}, drawn_value_{};
  std::mutex record_;  // slots, and what goes to our queue
  std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> buffers_, swap_buffers_;
  std::vector<UINT64> read_;  // of each buffer: when our queue has read it
  UINT index_{};
  std::atomic<UINT64> set_read_[2]{};
  Microsoft::WRL::ComPtr<ID3D12QueryHeap> stamps_;
  Microsoft::WRL::ComPtr<ID3D12Resource> stamp_buffer_;
  const UINT64* stamp_values_{};
  std::atomic<int> next_stamp_{};
  static constexpr int stamp_slots = 32;
  Microsoft::WRL::ComPtr<ID3D12CommandAllocator> mark_memory_;
  std::array<Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList>, stamp_slots> mark_lists_;  // recorded once. More than 32 frames are never on their way
  std::atomic<int64_t> busy_{};
  double ticks_per_us_{};

  std::mutex jobs_lock_;
  std::condition_variable changed_;
  std::deque<Job> jobs_;
  bool active_{}, stop_{};
  std::thread thread_;
  std::atomic<HRESULT> status_{S_OK};
  // The present thread's; the game's writes them only when no job is left.
  int64_t interval_{}, produced_{}, last_real_{}, last_call_{}, step_{}, report_at_{}, least_{};
  UINT64 last_all_{};  // the card's time
  unsigned multiplier_{};
  bool on_card_{};
  UINT64 last_frame_{};
  unsigned drawn_count_{}, made_count_{}, late_{}, caught_up_{}, dropped_{}, gaps_{}, timed_{};
  double gap_sum_{}, gap_squares_{}, gap_most_{}, generating_{}, all_made_{}, busy_sum_{};
  unsigned busy_count_{};
  std::atomic<unsigned> plain_{};
  std::atomic<int64_t> held_{};
};
}  // namespace anvil12::eyes

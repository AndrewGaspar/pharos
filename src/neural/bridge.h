#pragma once
// DLSS 5 for a Direct3D 11 picture, on a Direct3D 12 device beside it: the driver's core refuses it on Direct3D 11 (docs/DLSS5.md). Textures and fences
// are shared the way frame generation shares them (fg/fg_d3d12.cpp), with one difference: this result is needed in the same frame, so Direct3D 11's queue
// waits for Direct3D 12's on the GPU. Used by Pharos's switch (pass.cpp) and by the test program (tools/probe/neural_test.cpp).
#include <d3d11_4.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>

#include "neural/neural.h"

namespace aco::neural {

// How the picture is handed over. Which of these the network wants is a question for the card (the test program's `input`); the switch can do each.
struct Feed {
  enum As { bytes, code, light } as = bytes;  // the 8-bit picture | the same sRGB code in 16-bit floats | light, linear, in 16-bit floats
  bool history = true, depth = true;          // false: a reset with every frame | everything infinitely far away
};
struct Frame11 {
  ID3D11Texture2D* picture{};  // RGBA8, sRGB-encoded as in a finished SDR picture; the result replaces it
  ID3D11Resource *depth{}, *motion{};
  unsigned guide_width{}, guide_height{};
  float motion_x{}, motion_y{}, jitter_x{}, jitter_y{};  // as in Frame
  bool depth_inverted{}, reset{};
  int eye{};  // 0 or 1: each has a feature, and with it a history, of its own
  Feed feed;
};

// Milliseconds on the GPU, the mean of `frames`. The copies include a change of format. there: from the copied inputs to the start on Direct3D 12; back: from its end to Direct3D 11 going on.
// These two are waiting, and only known if both devices count on the same clock.
struct Times {
  unsigned frames{}, comparable{};
  double copy_in{}, there{}, network{}, back{}, copy_out{}, cpu{};
};

class Bridge {
 public:
  // NGX has been started on `d12`, which is on the same card as `d11`. False: see refused().
  bool start(ID3D11Device* d11, ID3D12Device* d12, HMODULE ngx_core);
  // With the immediate context. True if the picture was replaced. After the first refusal nothing is tried any more, and the picture stays as it is.
  bool run(ID3D11DeviceContext* ctx, const Frame11& f, const Look& look);
#ifdef NEURAL_TEST
  // Before start(): the processor waits for each queue, and the two fences between them are not used. For drivers that can't share fences; it says nothing about them.
  void replace_fences() { fences_ = false; }
#endif
  bool started() const { return queue_ != nullptr; }
  // The step that was refused, or null.
  const char* refused() const { return refused_; }
  NVSDK_NGX_Result why() const { return why_; }
  Times times();  // since the last call
  unsigned long long memory() { return eye_[0].params ? neural::memory(eye_[0].params) : 0; }

 private:
  template <class T>
  using ComPtr = Microsoft::WRL::ComPtr<T>;
  // At most `ahead` frames wait for the GPU. A slot is used again only after twice that, when Direct3D 11 is surely past it too and its times can be read.
  static constexpr int ahead = 4, ring = 2 * ahead;
  struct Shared {  // made by Direct3D 11, opened by Direct3D 12
    ComPtr<ID3D11Texture2D> t11;
    ComPtr<ID3D12Resource> t12;
    D3D11_TEXTURE2D_DESC desc{};
  };
  struct Eye {
    ngx::Params params;
    NVSDK_NGX_Handle* handle{};
    unsigned width{}, height{};
    int preset{-1};
    bool ran{};
  } eye_[2];
  struct Slot {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D11Query> span, at[4];
    UINT64 done{};
    bool timed{};
    double cpu{};
  } slot_[ring];

  bool refuse(const char* step, NVSDK_NGX_Result r);
  bool share(Shared& s, D3D11_TEXTURE2D_DESC d, bool written);
  bool input(Shared& s, ID3D11Resource* from, bool written = false);  // room for a copy of it
  bool converters(Feed::As as);
  bool convert(ID3D11ComputeShader* how, ID3D11Texture2D* from, ID3D11Texture2D* to);
  bool ensure(Eye& e, unsigned width, unsigned height, const Look& look);
  bool wait(UINT64 value);
  UINT64 submit(UINT64 after);  // the list, after this value of Direct3D 11 (0: at once)
  void collect(int i);
  void watch();

  ComPtr<ID3D11Device5> d11_;
  ComPtr<ID3D11DeviceContext4> ctx_;
  ComPtr<ID3D12Device> d12_;
  ComPtr<ID3D12CommandQueue> queue_;
  ComPtr<ID3D12GraphicsCommandList> list_;
  // One fence for each way: two queues never signal the same one (fg_d3d12.cpp says why).
  ComPtr<ID3D11Fence> in11_, out11_;
#ifdef NEURAL_TEST
  bool fences_ = true;
  bool wait11();
#endif
  ComPtr<ID3D12Fence> in12_, out12_;
  ComPtr<ID3D12QueryHeap> clocks_;
  ComPtr<ID3D12Resource> stamps_;
  const UINT64* stamp_{};
  UINT64 in_{}, frequency_{};
  std::atomic<UINT64> out_{};
  int next_{};
  Shared color_, depth_, motion_, result_;
  ComPtr<ID3D11ComputeShader> same_, to_light_, to_code_;
  Times sum_;
  const char* refused_{};
  NVSDK_NGX_Result why_{};
  std::atomic<bool> lost_{};
  NVSDK_NGX_Result(__cdecl* capabilities_)(NVSDK_NGX_Parameter**){};
  NVSDK_NGX_Result(__cdecl* create_)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**){};
  NVSDK_NGX_Result(__cdecl* evaluate_)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, void*){};
  NVSDK_NGX_Result(__cdecl* release_)(NVSDK_NGX_Handle*){};
};

}  // namespace aco::neural

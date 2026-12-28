// Checks when Bifrost's present thread (src/ports/bifrost_pacer.cpp) lets go of what the GPU may still use, without a game
// (tools/lab/pacer-test). Two queues, as in a game: "the game's" and the one that presents. One of them, or the present call, is held
// back on purpose, and then the pacer is asked whether its textures and buffers may go. Nothing is released too early here, not even
// to show the fault: a question that is answered too soon is only counted.
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>

#include "give_up.h"

#include "core/log.h"
#include "ports/bifrost_clock.h"
#include "ports/bifrost_dual.h"
#include "ports/bifrost_eye.h"
#include "ports/bifrost_guides.h"
#include "ports/bifrost_pacer.h"
#include "ports/bifrost_present.h"
#include "ports/bifrost_scene.h"
#include "ports/bifrost_trace.h"
#include "ports/bifrost_wide.h"

using Microsoft::WRL::ComPtr;

// ---- What the pacer calls in the mod. 2D, no trace, no options.
namespace port {
extern const size_t current_index;
const size_t current_index = 36;  // IDXGISwapChain3::GetCurrentBackBufferIndex
}
namespace aco {
void frame_metrics_present(FrameKind, int64_t, int64_t, int64_t) {}
}
namespace bifrost {
int64_t now_us() {
  return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
void wait_until(int64_t t) {
  if (const auto left = t - now_us(); left > 0) std::this_thread::sleep_for(std::chrono::microseconds(left));
}
UINT option(const wchar_t*, const wchar_t*, UINT fallback) { return fallback; }
void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
  D3D12_RESOURCE_BARRIER x{};
  x.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
  list->ResourceBarrier(1, &x);
}
bool EyePack::open(ID3D12Device*, DXGI_FORMAT) { return false; }
void EyePack::draw(ID3D12GraphicsCommandList*, ID3D12DescriptorHeap*, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, UINT, UINT,
                   const Display&) const {}
namespace trace {
int begin(char, UINT64, int64_t, int, int, int64_t, int64_t) { return -1; }
void end(int, int64_t, int64_t) {}
void poll(const std::function<void()>&, const std::function<int64_t(int)>&) {}
}  // namespace trace
namespace dual {
bool enabled() { return false; }
Internal::Internal() {}
Internal::~Internal() {}
}  // namespace dual
namespace eye { bool enabled() { return false; } }
namespace guides { bool wanted() { return true; } }
namespace wide { bool attached(IDXGISwapChain*) { return false; } }
}  // namespace bifrost

#define CHECK(x)                                                                                          \
  do {                                                                                                    \
    const HRESULT hr_ = (x);                                                                              \
    if (FAILED(hr_)) printf("FAILED 0x%08lx line %d: %s\n", hr_, __LINE__, #x), give_up();                \
  } while (0)
namespace {
using bifrost::now_us;
using bifrost::Pacer;
constexpr UINT W = 640, H = 360;
ComPtr<ID3D12Device> dev;
ComPtr<ID3D12CommandQueue> game, presents;
ComPtr<IDXGISwapChain3> chain;
std::atomic<int> blocked{}, presented{};  // ms that each present call takes
HRESULT slow_present(IDXGISwapChain* sc, UINT interval, UINT flags) {
  Sleep(blocked);
  ++presented;
  return sc->Present(interval, flags);
}
struct Fence {
  ComPtr<ID3D12Fence> f;
  UINT64 value{};
  Fence() { CHECK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f))); }
  UINT64 after(ID3D12CommandQueue* q) { CHECK(q->Signal(f.Get(), ++value)); return value; }  // done when all that q has is done
  bool done() const { return f->GetCompletedValue() >= value; }
  void wait() const {
    if (done()) return;
    const HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CHECK(f->SetEventOnCompletion(value, e));
    if (WaitForSingleObject(e, 20000) != WAIT_OBJECT_0) printf("FAILED: the GPU did not finish\n"), give_up();
    CloseHandle(e);
  }
};
// Holds a queue back until the time is up. The processor opens it, so nothing hangs if the test ends early.
struct Held {
  Fence gate;
  std::thread opener;
  Held(ID3D12CommandQueue* q, DWORD ms) {
    CHECK(q->Wait(gate.f.Get(), 1));
    opener = std::thread([this, ms] { Sleep(ms), gate.f->Signal(1); });
  }
  bool open() const { return gate.f->GetCompletedValue() >= 1; }
  ~Held() { opener.join(); }
};
ComPtr<ID3D12Resource> texture() {
  D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, d.Width = W, d.Height = H, d.DepthOrArraySize = d.MipLevels = 1;
  d.Format = DXGI_FORMAT_R8G8B8A8_UNORM, d.SampleDesc.Count = 1, d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  ComPtr<ID3D12Resource> r;
  CHECK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r)));
  return r;
}
int failed = 0;
void expect(bool ok, const char* what) {
  printf("%s: %s\n", ok ? "ok" : "FAILED", what);
  failed += !ok;
}
}  // namespace

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  aco::log_init(L"pacer-test.log");
  ComPtr<IDXGIFactory4> factory;
  ComPtr<IDXGIAdapter1> adapter;
  CHECK(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)));
  CHECK(factory->EnumAdapters1(0, &adapter));
  DXGI_ADAPTER_DESC1 ad{};
  CHECK(adapter->GetDesc1(&ad));
  printf("adapter %ls, vendor %04x\n", ad.Description, ad.VendorId);
  CHECK(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)));
  D3D12_COMMAND_QUEUE_DESC qd{};
  CHECK(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&game)));
  CHECK(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&presents)));
  WNDCLASSW wc{};
  wc.lpfnWndProc = DefWindowProcW, wc.hInstance = GetModuleHandleW(nullptr), wc.lpszClassName = L"pacer-test";
  RegisterClassW(&wc);
  const HWND hwnd = CreateWindowW(L"pacer-test", L"pacer-test", WS_POPUP | WS_VISIBLE, 0, 0, W, H, nullptr, nullptr, wc.hInstance, nullptr);
  DXGI_SWAP_CHAIN_DESC1 sd{};
  sd.Width = W, sd.Height = H, sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM, sd.SampleDesc.Count = 1;
  sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, sd.BufferCount = 3, sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  ComPtr<IDXGISwapChain1> one;
  CHECK(factory->CreateSwapChainForHwnd(presents.Get(), hwnd, &sd, nullptr, nullptr, &one));
  CHECK(one.As(&chain));

  auto pacer = std::make_unique<Pacer>(game.Get(), presents.Get(), slow_present);
  expect(pacer->ready(), "the present thread runs");
  // Two sets, as frame generation has them, in the states a job finds them in.
  const auto real = texture(), generated = texture();
  Fence frame;  // on the game's queue
  {
    ComPtr<ID3D12CommandAllocator> a;
    ComPtr<ID3D12GraphicsCommandList> l;
    CHECK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)));
    CHECK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a.Get(), nullptr, IID_PPV_ARGS(&l)));
    bifrost::transition(l.Get(), real.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    bifrost::transition(l.Get(), generated.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    CHECK(l->Close());
    ID3D12CommandList* lists[]{l.Get()};
    game->ExecuteCommandLists(1, lists);
    frame.after(game.Get()), frame.wait();
  }
  UINT64 number = 0;
  const auto job = [&] {
    Pacer::Job j;
    j.chain = chain.Get(), j.fence = frame.f.Get(), j.ready[0] = j.real_ready = frame.value;
    j.generated[0][0] = generated.Get(), j.real[0] = real.Get();
    j.generated_count = 1, j.multiplier = 2, j.arrive = now_us(), j.frame = ++number;
    pacer->enqueue(j);
  };
  for (int i = 0; i < 3; ++i) job(), pacer->join(1);
  expect(pacer->settle() && presented == 6, "six presents of three frames");

  {
    Held held(presents.Get(), 900);
    job();
    const bool idle = pacer->join(0);
    expect(idle && !held.open(), "the present queue is held back: the thread has nothing left to do, but the GPU still reads the textures");
    const auto from = now_us();
    const bool settled = pacer->settle();
    expect(settled && held.open(), "settle() waits for the GPU");
    printf("it took %lld ms\n", (now_us() - from) / 1000);
  }
  {
    blocked = 700;
    const int before = presented;
    job();
    expect(!pacer->join(0), "a present call that takes long: waiting for 500 ms isn't enough");
    const bool settled = pacer->settle();
    expect(settled && presented == before + 2, "settle() waits for the thread as well");
  }
  ComPtr<ID3D12Resource> buffer;
  CHECK(pacer->get_buffer(chain.Get(), 0, IID_PPV_ARGS(&buffer)));
  buffer.Reset();
  {
    blocked = 3000;
    job();
    expect(!pacer->settle(), "a present call that hangs: settle() says so after 2 s");
    expect(pacer->release_buffers() && !pacer->game_buffer(), "but a resize waits until it is over");
  }
  CHECK(pacer->get_buffer(chain.Get(), 0, IID_PPV_ARGS(&buffer)));
  buffer.Reset();
  {
    blocked = 6000;
    job();
    const auto from = now_us();
    const bool released = pacer->release_buffers();
    const auto took = (now_us() - from) / 1000;
    expect(!released && pacer->game_buffer() && took >= 9900 && took < 11000, "two calls that hang for 6 s each: refused after 10 s, and the buffers stay");
    blocked = 0;
    while (!pacer->join(0)) {}
    expect(pacer->settle(), "afterwards all is well");
  }
  {
    // What lists of the game use: kept until the GPU has done the third present from then.
    const auto holders = [](ID3D12Resource* r) { return r->AddRef(), r->Release(); };
    const auto early = texture(), old = texture();
    auto a = early, b = old;
    bifrost::retire(a);
    const auto before = bifrost::in_use_now();
    expect(!a && !bifrost::in_use_now().passed() && holders(early.Get()) == 2, "a texture given up before the first present stays");
    for (int i = 0; i < 3; ++i) bifrost::clock_present(game.Get());
    frame.after(game.Get()), frame.wait();
    bifrost::clock_present(game.Get());
    expect(holders(early.Get()) == 1 && before.passed() && !before.elsewhere(), "it goes after three");
    frame.after(game.Get()), frame.wait();
    bifrost::retire(b);
    const auto moment = bifrost::in_use_now();
    {
      Held held(game.Get(), 600);
      for (int i = 0; i < 6; ++i) bifrost::clock_present(game.Get());
      expect(!held.open() && !moment.passed() && holders(old.Get()) == 2, "six presents that the GPU hasn't done: it stays, however long that takes");
    }
    frame.after(game.Get()), frame.wait();
    bifrost::clock_present(game.Get());
    expect(moment.passed() && holders(old.Get()) == 1, "it goes when the GPU has done them");
  }
  {
    Held held(game.Get(), 600);
    frame.after(game.Get());  // "the game" draws into the buffer
    expect(!frame.done(), "the game's queue is held back");
    expect(pacer->release_buffers() && frame.done() && !pacer->game_buffer(), "release_buffers() waits for it");
  }
  CHECK(pacer->get_buffer(chain.Get(), 0, IID_PPV_ARGS(&buffer)));
  buffer.Reset();
  {
    Held shown(presents.Get(), 600);
    job(), pacer->join(0);
    Held drawn(game.Get(), 900);
    frame.after(game.Get());
    expect(!shown.open() && !frame.done(), "both queues are held back");
    pacer.reset();
    expect(shown.open() && frame.done(), "the end of the pacer waits for both");
  }
  CHECK(dev->GetDeviceRemovedReason());
  chain.Reset(), one.Reset();
  Fence theirs;
  frame.after(game.Get()), frame.wait(), theirs.after(presents.Get()), theirs.wait();
  puts(failed ? "NOT PASSED" : "PASSED");
  return failed != 0;
}

#include "ports/anvil11_stereo_display.h"

#include <cstdint>
#include <mutex>
#include <wrl/client.h>

#include "core/hook.h"
#include "core/hyprland.h"
#include "core/quiver.h"
#include "core/vtidx.h"

namespace anvil11::stereo_display {
namespace {
using Microsoft::WRL::ComPtr;
enum class Mode { off, automatic, forced };
std::mutex mutex;
Mode mode = Mode::off;
Layout desired_packing = Layout::hsbs;
IDXGISwapChain* owner = nullptr;  // Identity only. Never keeps a back buffer or chain alive.
HWND window = nullptr;
uint64_t revision = 0;
Layout last = Layout::mono;
bool announced = false;
struct Frame {
  IDXGISwapChain* chain = nullptr;
  uint64_t revision = 0;
  Layout packed = Layout::mono;
};
thread_local Frame frame;

Layout desired() {
  bool enabled = mode == Mode::forced || (mode == Mode::automatic && aco::hypr_display_stereo() == 1);
  return enabled ? desired_packing : Layout::mono;
}

void announce(Layout layout) {
  if (announced && layout == last) return;
  const char* name = layout == Layout::sbs ? "sbs" : layout == Layout::hsbs ? "hsbs" : "mono";
  aco::quiver_stereo_layout(name);
  if (layout != Layout::mono || last != Layout::mono)
    aco::hypr_set_window_tag(layout == Layout::sbs ? "stereo-sbs" : layout == Layout::hsbs ? "stereo-hsbs" : "");
  last = layout;
  announced = true;
}

HWND owned_window(IDXGISwapChain* chain) {
  DXGI_SWAP_CHAIN_DESC desc{};
  using GetDesc = HRESULT STDMETHODCALLTYPE(IDXGISwapChain*, DXGI_SWAP_CHAIN_DESC*);
  if (!chain || FAILED(aco::orig<GetDesc>(chain, aco::vt::SwapChain_GetDesc)(chain, &desc))) return nullptr;
  HWND h = desc.OutputWindow;
  DWORD pid = 0;
  if (!IsWindowVisible(h) || !GetWindowThreadProcessId(h, &pid) || pid != GetCurrentProcessId() ||
      GetAncestor(h, GA_ROOT) != h || GetWindow(h, GW_OWNER)) return nullptr;
  return h;
}
}  // namespace

void configure(const std::string& setting, const std::string& output) {
  const Mode next = setting == "auto" ? Mode::automatic : setting == "sbs" ? Mode::forced : Mode::off;
  const Layout layout = aco::stereo_output_full(output) ? Layout::sbs : Layout::hsbs;
  std::lock_guard lock(mutex);
  if (mode == next && desired_packing == layout) return;
  mode = next;
  desired_packing = layout;
  ++revision;
  if (owner) {
    announce(Layout::mono);
    if (mode != Mode::off) aco::hypr_watch_window(window);
  }
}

bool desktop_full_requested() {
  std::lock_guard lock(mutex);
  return mode != Mode::off && desired_packing == Layout::sbs;
}

Layout requested(IDXGISwapChain* chain) {
  std::lock_guard lock(mutex);
  return chain && chain == owner ? desired() : Layout::mono;
}

void begin(IDXGISwapChain* chain, UINT flags, bool game_chain) {
  if (flags & DXGI_PRESENT_TEST) return;
  frame = {};
  std::lock_guard lock(mutex);
  if (chain != owner || !owner) {
    if (!game_chain) return;
    HWND h = owned_window(chain);
    if (!h || (h != window && IsWindowVisible(window))) return;
    owner = chain;
    window = h;
    announce(Layout::mono);
    if (mode != Mode::off) aco::hypr_watch_window(h);
  }
  // Invalidates an older Present still in flight, even on a different thread.
  frame = {chain, ++revision, Layout::mono};
}

void packed(IDXGISwapChain* chain, Layout layout, ID3D11Texture2D* left, ID3D11Texture2D* right,
            ID3D11Texture2D* target) {
  if (!chain || frame.chain != chain) return;
  frame.packed = Layout::mono;
  if (layout == Layout::mono || !left || !right || !target ||
      left == right || left == target || right == target) return;
  D3D11_TEXTURE2D_DESC a{}, b{}, out{};
  left->GetDesc(&a);
  right->GetDesc(&b);
  target->GetDesc(&out);
  if (!a.Width || a.Width != b.Width || !a.Height || a.Height != b.Height || a.Height != out.Height ||
      (out.Width & 1) || (layout == Layout::sbs ? uint64_t(a.Width) * 2 : a.Width) != out.Width) return;
  ComPtr<ID3D11Texture2D> real;
  using GetBuffer = HRESULT STDMETHODCALLTYPE(IDXGISwapChain*, UINT, REFIID, void**);
  if (FAILED(aco::orig<GetBuffer>(chain, aco::vt::SwapChain_GetBuffer)(chain, 0, IID_PPV_ARGS(&real))) ||
      real.Get() != target) return;
  frame.packed = layout;
}

void finish(IDXGISwapChain* chain, UINT flags, HRESULT result) {
  if (flags & DXGI_PRESENT_TEST || !frame.chain) return;
  const Frame done = frame;
  frame = {};
  std::lock_guard lock(mutex);
  if (chain != owner || done.chain != chain || done.revision != revision) return;
  // WAS_STILL_DRAWING leaves the preceding image on screen.
  if (result == DXGI_ERROR_WAS_STILL_DRAWING) return;
  announce(result == S_OK && done.packed == desired() ? done.packed : Layout::mono);
}

void created(IDXGISwapChain* chain) {
  std::lock_guard lock(mutex);
  // DXGI can recycle a released chain's address for a different HWND.
  if (chain && chain == owner) {
    ++revision;
    owner = nullptr;
    window = nullptr;
    announce(Layout::mono);
    if (mode != Mode::off) aco::hypr_watch_window(nullptr);
  }
}

void invalidate(IDXGISwapChain* chain) {
  std::lock_guard lock(mutex);
  if (chain && chain == owner) {
    ++revision;
    announce(Layout::mono);
  }
}
}  // namespace anvil11::stereo_display

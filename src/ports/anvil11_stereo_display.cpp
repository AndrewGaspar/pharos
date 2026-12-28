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
const char* last_why = nullptr;
bool announced = false;
struct Frame {
  IDXGISwapChain* chain = nullptr;
  uint64_t revision = 0;
  Layout packed = Layout::mono;
  bool stream_mirror = false;
};
thread_local Frame frame;

Layout desired() {
  bool enabled = mode == Mode::forced || (mode == Mode::automatic && aco::hypr_display_stereo() == 1);
  return enabled ? desired_packing : Layout::mono;
}

void announce(Layout layout) {
  // Why it's flat (quiver_set_stereo_layout_reason): switched off, or no pair was presented yet. Auto on a flat
  // display asked for nothing.
  const char* why = layout != Layout::mono ? nullptr : mode == Mode::off ? "off" : desired() != Layout::mono ? "not-ready" : nullptr;
  if (announced && layout == last && why == last_why) return;
  const char* name = layout == Layout::sbs ? "sbs" : layout == Layout::hsbs ? "hsbs" : "mono";
  aco::quiver_stereo_layout(name, why);
  last_why = why;
  if (layout != Layout::mono || last != Layout::mono)
    aco::hypr_set_window_tag(layout == Layout::sbs ? "stereo-sbs" : layout == Layout::hsbs ? "stereo-hsbs" : "");
  last = layout;
  announced = true;
}

void invalidate_layout() {
  // The last presented stream frame is still packed until another frame replaces it.
  if (!aco::display_hint_sbs() || last != Layout::sbs) announce(Layout::mono);
}

HWND owned_window(IDXGISwapChain* chain) {
  DXGI_SWAP_CHAIN_DESC desc{};
  using GetDesc = HRESULT STDMETHODCALLTYPE(IDXGISwapChain*, DXGI_SWAP_CHAIN_DESC*);
  if (!chain || FAILED(aco::orig<GetDesc>(chain, aco::vt::SwapChain_GetDesc)(chain, &desc))) return nullptr;
  HWND h = desc.OutputWindow;
  return IsWindowVisible(h) && game_window(h) ? h : nullptr;
}

bool matches_buffer(IDXGISwapChain* chain, ID3D11Texture2D* target) {
  ComPtr<ID3D11Texture2D> real;
  using GetBuffer = HRESULT STDMETHODCALLTYPE(IDXGISwapChain*, UINT, REFIID, void**);
  return SUCCEEDED(aco::orig<GetBuffer>(chain, aco::vt::SwapChain_GetBuffer)(chain, 0, IID_PPV_ARGS(&real))) &&
         real.Get() == target;
}
}  // namespace

bool game_window(HWND window) {
  DWORD pid = 0;
  return IsWindow(window) && GetAncestor(window, GA_ROOT) == window && !GetWindow(window, GW_OWNER) &&
         GetWindowThreadProcessId(window, &pid) && pid == GetCurrentProcessId();
}

void configure(const std::string& setting, const std::string& output) {
  const Mode next = setting == "auto" ? Mode::automatic : setting == "sbs" ? Mode::forced : Mode::off;
  const Layout layout = aco::stereo_output_full(output) ? Layout::sbs : Layout::hsbs;
  std::lock_guard lock(mutex);
  if (mode == next && desired_packing == layout) return;
  mode = next;
  desired_packing = layout;
  ++revision;
  if (owner) {
    invalidate_layout();
    if (mode != Mode::off) aco::hypr_watch_window(window);
  }
}

bool desktop_full_configured() {
  std::lock_guard lock(mutex);
  return desired_packing == Layout::sbs;
}

bool desktop_full_requested() {
  std::lock_guard lock(mutex);
  return mode != Mode::off && desired_packing == Layout::sbs;
}

bool native_full_transport_available() {
  static const bool enabled = aco::process_env("WINE_VULKAN_ALLOW_LARGER_SWAPCHAIN") == "1" &&
                              GetModuleHandleW(L"winewayland.drv") && aco::hypr_available();
  return enabled;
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
    invalidate_layout();
    if (mode != Mode::off) aco::hypr_watch_window(h);
  }
  // Invalidates an older Present still in flight, even on a different thread.
  frame = {chain, ++revision, Layout::mono};
}

void packed(IDXGISwapChain* chain, Layout layout, ID3D11Texture2D* left, ID3D11Texture2D* right,
            ID3D11Texture2D* target) {
  if (!chain || frame.chain != chain) return;
  frame.packed = Layout::mono;
  frame.stream_mirror = false;
  if (layout == Layout::mono || !left || !right || !target ||
      left == right || left == target || right == target) return;
  D3D11_TEXTURE2D_DESC a{}, b{}, out{};
  left->GetDesc(&a);
  right->GetDesc(&b);
  target->GetDesc(&out);
  if (!a.Width || a.Width != b.Width || !a.Height || a.Height != b.Height || a.Height != out.Height ||
      (out.Width & 1) || (layout == Layout::sbs ? uint64_t(a.Width) * 2 : a.Width) != out.Width) return;
  if (matches_buffer(chain, target)) frame.packed = layout;
}

static bool matching_mirror(IDXGISwapChain* chain, ID3D11Texture2D* eye, ID3D11Texture2D* target) {
  if (!chain || frame.chain != chain || !eye || !target || eye == target) return false;
  D3D11_TEXTURE2D_DESC view{}, carrier{};
  eye->GetDesc(&view);
  target->GetDesc(&carrier);
  if (!view.Width || !view.Height || uint64_t(view.Width) * 2 != carrier.Width || view.Height != carrier.Height ||
      view.Format != carrier.Format || view.ArraySize != 1 || carrier.ArraySize != 1 || view.MipLevels != 1 ||
      carrier.MipLevels != 1 || view.SampleDesc.Count != 1 || carrier.SampleDesc.Count != 1 ||
      !matches_buffer(chain, target)) return false;
  return true;
}

void mirrored_stream(IDXGISwapChain* chain, ID3D11Texture2D* eye, ID3D11Texture2D* target) {
  if (!aco::display_hint_sbs() || !matching_mirror(chain, eye, target)) return;
  frame.packed = Layout::sbs;
  frame.stream_mirror = true;
}

void mirrored_native_hdr(IDXGISwapChain* chain, ID3D11Texture2D* eye, ID3D11Texture2D* target) {
  if (aco::display_hint_sbs() || !matching_mirror(chain, eye, target)) return;
  D3D11_TEXTURE2D_DESC desc{};
  target->GetDesc(&desc);
  if (desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT) return;
  frame.packed = Layout::sbs;
  frame.stream_mirror = false;
}

void finish(IDXGISwapChain* chain, UINT flags, HRESULT result) {
  if (flags & DXGI_PRESENT_TEST || !frame.chain) return;
  const Frame done = frame;
  frame = {};
  std::lock_guard lock(mutex);
  if (chain != owner || done.chain != chain || done.revision != revision) return;
  // Neither result puts a new image into the negotiated stream.
  if (result == DXGI_ERROR_WAS_STILL_DRAWING || (result == DXGI_STATUS_OCCLUDED && aco::display_hint_sbs())) return;
  announce(result == S_OK && (done.stream_mirror || done.packed == desired()) ? done.packed : Layout::mono);
}

void created(IDXGISwapChain* chain) {
  std::lock_guard lock(mutex);
  // DXGI can recycle a released chain's address for a different HWND.
  if (chain && chain == owner) {
    ++revision;
    owner = nullptr;
    window = nullptr;
    invalidate_layout();
    if (mode != Mode::off) aco::hypr_watch_window(nullptr);
  }
}

void invalidate(IDXGISwapChain* chain) {
  std::lock_guard lock(mutex);
  if (chain && chain == owner) {
    ++revision;
    invalidate_layout();
  }
}
}  // namespace anvil11::stereo_display

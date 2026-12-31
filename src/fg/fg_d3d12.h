#pragma once
#include <cstdint>
#include <mutex>

#include "dlss/upscaler.h"
#include "fg/fg.h"

struct _GUID;
struct ID3D11Texture2D;
#ifdef PHAROS_NEURAL
struct ID3D12Device;
#endif

namespace aco {
struct FgStereoInputs;

// Only for an inline mono scRGB producer. Its HUD-less texture contains physical scRGB
// (1.0 = 80 nits); draw the matching current HUD after decoding each generated PQ frame.
struct FgHdrOverlay {
  uint64_t generation = 0;
  bool (*compose)(IDXGISwapChain*, uint64_t generation, uint64_t render_frame,
                  ID3D11Texture2D* target, ID3D11Texture2D* decoded) = nullptr;
  uint64_t diagnostic_chart = 0;
};

// [fg] mode=d3d12: DLSS Frame Generation through NGX D3D12 on a vkd3d-proton device of our own,
// fed through textures shared with DXVK. Same contract as fg_present; with the proxy backbuffer
// active it always presents (also when not generating).
// external supplies borrowed inputs for an inline producer. An empty external frame breaks FG
// history and presents normally.
bool fg12_present(IDXGISwapChain* sc, UINT sync, UINT flags, PFN_RealPresent real, HRESULT* hr, uint64_t frames,
                  const FgInputs* external = nullptr, const FgHdrOverlay* hdr_overlay = nullptr);
// Inline-only: one matched pair of eye-local inputs, with the currently rendered stereo image
// already packed into the native swapchain. Each generated Present contains both eye outputs
// from the same evaluation index. Returns false if the caller should present the rendered pair.
bool fg12_present_stereo(IDXGISwapChain* sc, UINT sync, UINT flags, PFN_RealPresent real, HRESULT* hr, uint64_t frames,
                         const FgStereoInputs& inputs);
// Stereo pairs through the present thread: the caller (stereo/stereo.cpp, ports/anvil11_fg.cpp) has packed both eyes into the
// texture of fg12_ensure_proxy (or the proxy the game draws into) and passes each eye's own inputs. The
// generated pairs are packed the same way on the present thread. Presents the packed frame alone when
// there is nothing to generate; false only without such a proxy.
struct FgPair {
  bool wanted = false;           // generate when possible (fg12_pairs_blocked said nothing)
  bool matched = false;          // eye[] belongs to this frame, for every eye
  unsigned eyes = 2;             // 1: eye[0]'s picture in both halves (3D off on a 2x-wide swapchain)
  FgInputs eye[2];               // [left, right], borrowed
  ID3D11Texture2D* color[2]{};   // [left, right] finished pictures with the HUD, borrowed
  bool wide = true;              // each eye 1:1 in its half; false: squeezed to half width
  bool swap = false;             // left eye in the right half
};
bool fg12_present_pair(IDXGISwapChain* sc, UINT sync, UINT flags, PFN_RealPresent real, HRESULT* hr, uint64_t frames,
                       const FgPair& pair);
#ifdef ANVIL11_FG
// Whether both eyes' inputs belong together and fit a frame of the pair (fg12_present_pair's `matched`).
bool fg12_stereo_matched(const FgStereoInputs& inputs);
#else
// What the player is told about Frame Generation in 3D: `shown` in Quiver, whose HUD shows 48 bytes
// and which cut texts there before 3.6 (quiver_mod.h; a longer one doesn't compile), and `log`, the whole reason, in pharos.log.
struct FgNote {
  const char* shown;
  const char* log;
  template <size_t N, size_t M>
  consteval FgNote(const char (&s)[N], const char (&l)[M]) : shown(s), log(l) {
    static_assert(N - 1 <= 48, "Quiver's HUD shows 48 bytes of a text");
  }
  template <size_t N>
  consteval FgNote(const char (&s)[N]) : FgNote(s, s) {}
};
// Why pairs aren't generated; null = they are (or will be once DLSS-G is up). Also applies the hotkey
// and [fg] enabled.
const FgNote* fg12_pairs_blocked(IDXGISwapChain* sc);
#endif
void fg12_break_history();
#ifdef ANVIL11_FG
// AnvilNext's SR acquires this with try_lock so the game can continue presenting while
// the D3D12 bootstrap holds it. The two NGX API paths cannot initialise/evaluate concurrently.
std::mutex& fg12_ngx_bootstrap_gate();
bool fg12_bootstrapping();
bool fg12_started();
// A failed capability check or initialization is terminal for this process.
bool fg12_bootstrap_failed();
void fg12_note_bootstrap_present();
void fg12_start(IDXGISwapChain* sc);  // the lab: start now instead of at the first complete scene
#endif

// IDXGISwapChain::GetBuffer hook: with [fg] mode=d3d12 and present_thread=1 (decided at the first
// call) the game renders into a backbuffer of ours instead of the swapchain's.
using PFN_GetBuffer = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, const _GUID&, void**);
// Frame Generation's proxy back buffer + present thread is in use (decided at the first GetBuffer).
bool fg12_proxy_on(IDXGISwapChain* sc);
void fg12_copy_proxy(IDXGISwapChain* sc);
// The proxy back buffer (AddRef'd), or null.
ID3D11Texture2D* fg12_proxy_texture(IDXGISwapChain* sc);
HRESULT fg12_get_buffer(IDXGISwapChain* sc, UINT index, const _GUID& riid, void** out, PFN_GetBuffer real, bool eligible);
// For a producer that composes its own finished frames (the anvil11 ports' HDR carrier): the texture it
// draws them into instead of the swapchain's buffer (AddRef'd), so the present thread owns the swapchain.
// flush: waits for the queued presents and copies the frame into the swapchain's buffer, for a normal
// Present by the caller. drop: waits, then returns to the swapchain's own buffer.
ID3D11Texture2D* fg12_ensure_proxy(IDXGISwapChain* sc);
void fg12_flush_proxy(IDXGISwapChain* sc);
void fg12_drop_proxy(IDXGISwapChain* sc);
bool fg12_on_present_thread();
void fg12_before_resize(IDXGISwapChain* sc);
void fg12_after_resize(IDXGISwapChain* sc);
// [fg] auto_cap: the real-frame-rate cap Frame Generation currently wants (0 = none); enforced by the
// [reflex] limiter.
float fg12_auto_cap();
// Frame Generation presented generated frames for the last game frame (mode=d3d12, toggled on, ready).
bool fg12_generating();
// [fg] mode=d3d12 can run on an adapter of this PCI vendor: DLSS-G needs NVIDIA, FSR 3.1 ([fg] backend
// auto or fsr) runs anywhere.
bool fg12_supported(uint32_t vendor);
#ifdef PHAROS_NEURAL
// Starts that device from Present, also with [fg] mode=off; nothing is generated for it.
void fg12_start_device(IDXGISwapChain* sc);
// The Direct3D 12 device with NGX started on it, for DLSS 5 (neural/pass.cpp). 0 not started, 1 starting, 2 ready (*out, borrowed), 3 there is none.
int fg12_device(ID3D12Device** out);
#endif

} // namespace aco

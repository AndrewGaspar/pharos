#pragma once

#include <d3d11.h>
#include <dxgi1_2.h>

#include <cstdint>
#include <string>

#include "ports/anvil11_hdr_layout.h"
#include "ports/anvil11_hdr_compose.h"

namespace aco { struct FgInputs; struct FgHdrOverlay; }
namespace anvil11::hdr {

struct NativeEyePair;

bool configured();
bool native_eyes_configured();
struct NativeWideState { bool active = false, changed = false; };
NativeWideState update_native_wide(IDXGISwapChain* chain, UINT present_flags);
bool native_eye_extent(IDXGISwapChain* chain, Extent& eye);
// Capture independent private eye images. The actual carrier stays mono. The
// callback advances only the recorder's right-eye replay and supplies its camera verdict.
bool replay_native_eyes(IDXGISwapChain* chain, uint64_t recorder_serial, bool (*replay)(void*),
                        void* callback, NativeEyePair& result);
bool dump_native_eyes(IDXGISwapChain* chain, const NativeEyePair& pair);
bool pack_native_eyes(IDXGISwapChain* chain, const NativeEyePair& pair, bool swapped);
void submitted_native_wide(IDXGISwapChain* chain, uint64_t present_seq, UINT flags, HRESULT result);
FrameKey prepared_world(IDXGISwapChain* chain, HudPath& hud);
bool fg_configured();
bool has_stream_fg_world(IDXGISwapChain* chain);
// Returns the HUD path and current generation/render-frame inputs (textures AddRef'd). Only valid between
// prepare_present and submitted_present for an evaluated canonical HDR world frame.
HudPath fg_inputs(IDXGISwapChain* chain, aco::FgInputs& inputs, aco::FgHdrOverlay& overlay);
bool create(IDXGIFactory* factory, IUnknown* device, const DXGI_SWAP_CHAIN_DESC& desc, IDXGISwapChain** chain);
bool logical_desc(IDXGISwapChain* chain, DXGI_SWAP_CHAIN_DESC& desc);
bool logical_buffer(IDXGISwapChain* chain, ID3D11Texture2D** buffer);
// One snapshot of the tagged layout owner. The optional buffer is retained under
// the same lock as the generation and dimensions.
bool sr_layout(IDXGISwapChain* chain, RenderLayout& layout, uint64_t* generation = nullptr,
               ID3D11Texture2D** buffer = nullptr, bool* evaluate = nullptr);
bool evaluate_early(IDXGISwapChain* chain);
// The lab path owns the split already. A production stream waits for backend
// readiness before the first game-mode request. Warmup is eligible at native size.
// scale: the render scale the game is asked for (the desktop's configured DLSS scale, or the
// streams' two thirds).
bool layout_game_mode_ready(IDXGISwapChain* chain, RenderLayout* warmup_stream_sr = nullptr, unsigned* stream_hz = nullptr,
                            float* scale = nullptr);
// `[hdr] desktop` is requested for this launch (the first swapchain decides whether HDR runs).
bool desktop_requested();
// DLAA on the desktop route: the carrier evaluates NGX at its native size (generation for the SR engine).
bool native_evaluation(IDXGISwapChain* chain, uint64_t* generation);
// The desktop route runs DLSS in HDR: the game's own antialiasing goes off as for SDR DLSS.
bool desktop_dlss(IDXGISwapChain* chain);
// Unity's phone-size carrier may be ready before the engine adopts its scene mode.
Extent stream_game_mode_target(IDXGISwapChain* chain);
bool layout_client(HWND window, unsigned* width, unsigned* height);
bool layout_target(IDXGISwapChain* chain, DXGI_MODE_DESC& mode);
void headless_startup_modes(const DXGI_OUTPUT_DESC& output, UINT count, DXGI_MODE_DESC* modes, const void* caller);
HRESULT prepare_present(IDXGISwapChain* chain, bool full_image);
void submitted_present(IDXGISwapChain* chain, HRESULT result);
bool resize(IDXGISwapChain* chain, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags,
            bool from_game, HRESULT& result);
void leaving_borderless(IDXGISwapChain* chain);
void set_windowed(IDXGISwapChain* chain, BOOL windowed);
void watch(IDXGISwapChain* chain);
void shader_created(ID3D11Device* device, ID3D11PixelShader* original, const void* bytecode, SIZE_T size, uint64_t hash);
// Observe the native pass, or draw and return true for the guarded viewport correction.
bool before_draw(ID3D11DeviceContext* context, UINT count, UINT start);
enum class DumpRequest { none, pair, world_inputs, stereo_pair, movie };
std::string status(DumpRequest dump = DumpRequest::none);

}  // namespace anvil11::hdr

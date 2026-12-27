#pragma once

#include "fg/region.h"
#include <d3d11.h>

#include <functional>

#include "core/shaders.h"

struct IDXGISwapChain;

namespace aco {

// Replaces the engine's TAA resolve with DLSS Super Resolution or AMD FSR 3.1 ([upscaler] backend).
//
// Frame flow (AnvilNext 2.0, Origins): ... tonemap (LDR RGBA8, render res) -> TemporalAA resolve
// (render res) -> UI composite (display res, samples the TAA output with UVs).
//
//  * TemporalAA draw: record motion vectors and preserve the native TAA resolve and history.
//  * When the split list executes on the immediate context, evaluate the upscaler.
//  * UI composite: submit the draw with a matching successful output, otherwise use native TAA.
//
// Called once with the device that presents, after device hooks. `nvidia`: its adapter is NVIDIA's
// (DLSS is possible there; backend=auto picks DLSS there and FSR elsewhere, never loading NGX).
void upscaler_init(ID3D11Device* dev, ID3D11DeviceContext* immediate, bool nvidia);
// What [upscaler] backend resolves to on this machine: "dlss", "fsr", "bilinear", or "" (none / not yet).
const char* upscaler_backend();
void upscaler_on_resize(IDXGISwapChain* sc);  // after a successful resize of the rendering chain
void upscaler_on_present(IDXGISwapChain* sc);
uint64_t upscaler_frame();  // identifier used by TAA jobs for the pending Present

// Called for draws whose pixel shader is one of the classified engine passes. `draw` issues the
// original draw call. Returns true if the draw was handled (the caller must not draw again).
bool upscaler_on_draw(ID3D11DeviceContext* ctx, ShaderClass cls, const std::function<void()>& draw);

// Command list bookkeeping for split deferred lists.
void upscaler_on_finish_command_list(ID3D11DeviceContext* ctx, ID3D11CommandList* cl);
// Returns true if it executed the list itself (with DLSS spliced in).
bool upscaler_on_execute_command_list(ID3D11DeviceContext* ctx, ID3D11CommandList* cl, BOOL restore);

// Negative texture LOD bias for material samplers when rendering below display resolution.
void upscaler_adjust_sampler(D3D11_SAMPLER_DESC* desc);
// After CreateSamplerState: `asked` is the game's description, `made` the one created (with the bias).
void upscaler_sampler_created(ID3D11Device* dev, const D3D11_SAMPLER_DESC& asked, const D3D11_SAMPLER_DESC& made,
                              ID3D11SamplerState* sampler);
// *SetSamplers: after the render scale changed while the game runs, the samplers to bind instead
// (copies with the current LOD bias, written into tmp, which holds n <= 16), else v itself.
ID3D11SamplerState* const* upscaler_bind_samplers(ID3D11SamplerState* const* v, UINT n, ID3D11SamplerState** tmp);

// Inputs for DLSS Frame Generation, from the last DLSS job executed on the immediate context
// (i.e. the frame about to be presented). Pointers are AddRef'd; the caller releases them.
// The engine's camera for the frame (column-vector convention, rows as the shaders use them), read
// from the TAA pass's constant buffers at record time: PassParams.viewToWorld (cb1[4..6]),
// PassParams.RevProjParams.ClipXYZToViewPos (cb1[57..60]), InstanceParams.worldViewProjPrevFrame
// (cb3[12..15]).
struct FgCamera {
  bool valid = false;
  float view_to_world[3][4];
  float clip_to_view[4][4];
  float prev_view_proj[4][4];
  // A stereo eye's camera: the projection's x offset is the convergence shift, not TAA jitter, and
  // stays in ([fg] camera_unjitter would strip it).
  bool off_axis = false;
};

struct FgInputs {
  ID3D11Texture2D* mv = nullptr;       // RG16F, render res, UV units, prev - cur
  ID3D11Resource* depth = nullptr;     // R32F raw reversed-Z device depth, render res
  ID3D11Texture2D* hudless = nullptr;  // DLSS output before UI, sized to the displayed scene
  uint32_t render_w = 0, render_h = 0;
  float jitter_x = 0, jitter_y = 0;    // pixels
  uint64_t frame = 0;                  // upscaler frame counter at execution
  FgCamera cam;
  FgSceneRegion scene_region;
  // hudless is physical scRGB (1.0 = 80 nits) of the back buffer's size, for a scRGB swapchain.
  bool hudless_scrgb = false;
};
struct FgStereoInputs {
  FgInputs eye[2];  // borrowed; both must be from the current real frame
  ID3D11Texture2D* color[2]{};  // separate display-size eye images, including the HUD
  // Pack two interpolated eye images in the same layout as the already-packed rendered frame.
  // Called on the rendering thread. The backend restores the rendered image after the call(s).
  bool (*compose)(ID3D11Texture2D* dst, ID3D11Texture2D* left, ID3D11Texture2D* right) = nullptr;
  // Optional borrowed textures for two matched 2× MSAA premultiplied HUD layers. When present,
  // generate from each HUDless eye, then composite its layer before packing.
  ID3D11Texture2D* overlay[2]{};
  bool (*draw_overlay)(unsigned eye, ID3D11Texture2D* generated, ID3D11Texture2D* overlay,
                       ID3D11Texture2D** composite) = nullptr;
};
bool upscaler_fg_inputs(FgInputs* out);
// Stereo draws both eyes into the same textures: keep_left copies the left eye's inputs before the
// frame is submitted again for the right one (immediate-context thread, before upscaler_on_present).
// stereo_inputs: [left, right] of the frame about to be presented, pointers AddRef'd; false unless both
// eyes' upscaler output of this frame reached the picture.
void upscaler_fg_keep_left();
bool upscaler_fg_stereo_inputs(FgInputs out[2]);
// Engine depth (AddRef'd) before Present advances the frame, including native TAA.
ID3D11Texture2D* upscaler_cursor_depth(uint32_t& render_w, uint32_t& render_h);

// The last job's engine depth (AddRef'd; R32F reversed-Z device depth at render size) with the
// camera read for that job, and how many upscaler frames ago it ran. Touch walk_to's ground pick
// (world/walk_to.cpp); immediate-context thread (Present).
bool upscaler_pick_source(ID3D11Texture2D** depth, uint32_t* render_w, uint32_t* render_h, FgCamera* cam,
                          uint64_t* age);

// Called from DllMain: applies render_scale from pharos.ini to the game's ini (dlss/render_scale.h;
// later changes apply while the game runs).
void upscaler_preinit();

} // namespace aco

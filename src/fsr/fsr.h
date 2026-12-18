#pragma once
#include <d3d11.h>

#include <cstdint>

namespace aco::fsr {

// AMD FidelityFX Super Resolution 3.1 (the upscaler), run natively on D3D11: the FidelityFX SDK's own
// host code (third_party, MIT) drives a D3D11 implementation of its backend interface (fsr.cpp), and
// its HLSL passes are compiled for cs_5_0 at runtime (shaders.cpp). See docs/FSR.md.

struct Inputs {
  ID3D11ShaderResourceView* color = nullptr;     // render res (the texture may be larger)
  ID3D11ShaderResourceView* depth = nullptr;     // R32F device depth, reversed-Z
  ID3D11ShaderResourceView* mv = nullptr;        // RG motion vectors, render res
  ID3D11ShaderResourceView* reactive = nullptr;  // optional R8 reactive mask, render res
  ID3D11UnorderedAccessView* output = nullptr;   // out_w x out_h, typed UAV
  uint32_t render_w = 0, render_h = 0, out_w = 0, out_h = 0;
  float jitter_x = 0, jitter_y = 0;      // pixels, as DLSS takes them
  float mv_scale_x = 1, mv_scale_y = 1;  // motion vector -> pixels (as DLSS's MV_Scale)
  float dt_ms = 16.6f;
  bool reset = false;
  float near_z = 0.1f, fov_y = 1.0f;  // camera (radians)
  float far_z = 0;                   // the far plane; 0 = infinite. Finite in AnvilNext 2.0 and in Origins (60 km; 8 km on the map)
  float sharpness = 0;               // RCAS, 0 = off .. 1
  int lut = -1;  // the Lanczos LUT reprojection permutation: -1 = the SDK's choice (AMD), 0 = off, 1 = on (A/B)
};

enum class Status { off, compiling, ready, failed };

// Starts compiling FSR's shaders for this device on a background thread (once per process). `vendor` is
// the adapter's PCI vendor id: AMD gets the SDK's AMD choices (Lanczos LUT). `fp16`: -1 = from the
// device's min-precision support, 0 = off, 1 = on.
void start(ID3D11Device* dev, uint32_t vendor, int fp16);
Status status();
// Records FSR for one eye (0/1) on `ctx` (the immediate context, under the caller's private state).
// Creates the eye's context on first use and when the output size changes. False on failure.
bool evaluate(ID3D11DeviceContext* ctx, int eye, const Inputs& in);
// Drops the per-eye contexts (output resize; their history is stale).
void release();

// ---- Frame generation (FSR 3.1 frame interpolation + optical flow; mono, 2x) ----------------------
// One generated frame halfway between the previous real frame and `color`. The present path, pacing
// and HUD-less handling are Frame Generation's (fg/fg_d3d12.cpp, [fg] backend=fsr).
struct FgFrame {
  ID3D11Texture2D* color = nullptr;    // the real frame as presented (display size)
  ID3D11Texture2D* hudless = nullptr;  // optional: the same frame before the HUD (same size and format)
  ID3D11Texture2D* depth = nullptr;    // R32F device depth, reversed-Z, infinite far plane (render res)
  ID3D11Texture2D* mv = nullptr;       // RG motion vectors (render res)
  ID3D11Texture2D* output = nullptr;   // display size, color's format, UAV-capable
  uint32_t render_w = 0, render_h = 0;
  float jitter_x = 0, jitter_y = 0;      // pixels
  float mv_scale_x = 1, mv_scale_y = 1;  // motion vector -> render pixels
  float dt_ms = 16.6f;                   // real-frame interval
  float near_z = 0.1f, fov_y = 1.0f;     // camera (radians)
  float far_z = 0;                       // the far plane; 0 = infinite
  float cam_pos[3] = {}, cam_up[3] = {0, 1, 0}, cam_right[3] = {1, 0, 0}, cam_fwd[3] = {0, 0, 1};
  bool reset = false;
  uint64_t frame_id = 0;  // +1 per call; a gap resets the history
};
// Starts compiling the frame generation shaders (background thread, once per process).
void fg_start(ID3D11Device* dev, uint32_t vendor, int fp16);
Status fg_status();
// Records prepare + optical flow + interpolation on `ctx` (the immediate context; takes its
// multithread lock and swaps in a private device context state). The output is complete in GPU order:
// later work on the same context (copying it into the swapchain) needs no synchronisation.
bool fg_dispatch(ID3D11DeviceContext* ctx, const FgFrame& frame);
// Average GPU time per generated frame since the last call (ms): prepare (depth/motion dilation),
// optical flow, interpolation. False when nothing was measured.
bool fg_gpu_ms(double* prepare, double* flow, double* interpolate, uint32_t* n);
// Drops the contexts (size or format change, or Frame Generation released).
void fg_release();

}  // namespace aco::fsr

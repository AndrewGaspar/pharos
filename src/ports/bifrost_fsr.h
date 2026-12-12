#pragma once
#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>

// AMD FSR 3.1 for Bifrost through the FidelityFX API and AMD's signed amd_fidelityfx_dx12.dll (FidelityFX
// SDK v1.1.4: its DX12 backend and DXIL shader permutations, as AMD builds them; docs/FSR.md "Bifrost").
// The DLL sits beside Bifrost's d3d12.dll and is loaded only when an FSR backend is first chosen.
namespace bifrost::fsr {
// Loads the DLL once; false (logged once) when it is missing or lacks the API.
bool available();

struct UpscaleInputs {
  ID3D12Resource *color{}, *depth{}, *motion{}, *output{};  // color/depth/motion: NON_PIXEL_SHADER_RESOURCE
  D3D12_RESOURCE_STATES output_state{};
  UINT render_width{}, render_height{};
  float jitter[2]{};
  float near_z{}, far_z{}, fov{};
  float ms{}, sharpness{};
  bool reset{};
};
// One FSR 3.1 upscaler context (one per stereo eye, like a DLSS feature).
class Upscale {
 public:
  ~Upscale() { release(); }
  // (Re)creates the context for this output size; the caller has waited for the GPU to finish with
  // the old one. maxRenderSize is the output size, so render-scale changes don't recreate it.
  bool create(ID3D12Device* device, UINT width, UINT height);
  bool ready(UINT width, UINT height) const { return context && width == out_w && height == out_h; }
  bool dispatch(ID3D12GraphicsCommandList* list, const UpscaleInputs& in);
  void release();
  const char* version() const { return provider; }

 private:
  void* context{};
  UINT out_w{}, out_h{};
  const char* provider = "";
};

struct FrameInputs {
  ID3D12Resource *real{}, *hudless{}, *depth{}, *motion{}, *output{};
  D3D12_RESOURCE_STATES real_state{}, hudless_state{}, output_state{};
  UINT render_width{}, render_height{};
  float jitter[2]{};
  float near_z{}, far_z{}, fov{};
  float ms{};
  bool reset{};
  uint64_t frame{};  // increments by one per real frame; a gap resets FSR's history
};
// FSR 3.1 frame interpolation (the FidelityFX frame generation context without its swapchain): one
// generated frame between the previous real frame and this one, into `output`.
class FrameGen {
 public:
  ~FrameGen() { release(); }
  bool create(ID3D12Device* device, UINT width, UINT height, UINT render_width, UINT render_height,
              DXGI_FORMAT format);
  bool ready() const { return context != nullptr; }
  bool dispatch(ID3D12GraphicsCommandList* list, const FrameInputs& in);
  void release();
  const char* version() const { return provider; }

 private:
  void* context{};
  const char* provider = "";
};
// SDR back buffer formats FSR frame interpolation is given (HDR back buffers present normally).
bool frame_format_supported(DXGI_FORMAT format);
}  // namespace bifrost::fsr

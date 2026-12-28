#pragma once
#include <d3d12.h>
#include <wrl/client.h>

#include "dlss/upscaler.h"

namespace bifrost {
struct DrawState {
  ID3D12PipelineState* pso{};
  ID3D12RootSignature* signature{};
  D3D12_CPU_DESCRIPTOR_HANDLE targets[8]{}, depth{};
  UINT num_targets{};
  D3D_PRIMITIVE_TOPOLOGY topology{};
  UINT viewport_count{}, scissor_count{};
  D3D12_VIEWPORT
  viewports[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
  D3D12_RECT
  scissors[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
};
struct FrameInfo {
  UINT64 serial{}, native{};  // Resource identity, only compared while processing the submission.
  int eye{};
  UINT width{}, height{};
  float jitter[2]{};
  float world_to_clip[4][4]{};
  aco::FgCamera camera{};
  float previous_right[3]{};  // the previous view's right axis (eye_camera), only where the game's DLSS is followed
  // How the generator has to read motion and depth. Bifrost's own extraction makes these defaults.
  bool motion_jittered{}, depth_inverted = true;
};
struct Scene {
  FrameInfo info;
  Microsoft::WRL::ComPtr<ID3D12Resource> color, motion, depth, output;
};
bool record_scene(ID3D12GraphicsCommandList* list, const DrawState& state, const FrameInfo& info, ID3D12Resource* native);
// The camera alone, for a game whose upscaler takes the place of its TAA draw. `source` stands for the image.
void record_camera(ID3D12GraphicsCommandList* list, const FrameInfo& info, UINT64 source);
Scene recorded_scene(ID3D12Object* object);
void forward_scene(ID3D12Object* dst, const Scene& scene);
void clear_scene(ID3D12GraphicsCommandList* list);
void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                D3D12_RESOURCE_STATES after);
// Gives up a texture that lists in flight may still use: it stays for at least 5 s.
void retire(Microsoft::WRL::ComPtr<ID3D12Resource>& old);
HRESULT make_texture(ID3D12Device* dev, UINT width, UINT height, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags,
                     D3D12_RESOURCE_STATES initial, ID3D12Resource** out);
}  // namespace bifrost

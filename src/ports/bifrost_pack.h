#pragma once
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

namespace bifrost {
// The draw that puts the two eyes' finished pictures next to each other: squeezed to half width each, or at full
// width when the target is twice as wide. It also draws the mouse pointer at the depth of what is under it, and the
// [stereo] show views. StereoOutput uses it on the game's thread, Pacer on the present thread.
class EyePack {
 public:
  struct Display {  // the shader's constants
    UINT show, swap;
    float gain, radius, x, y, white;  // white: of the pointer, as the target encodes it
  };
  bool open(ID3D12Device* dev, DXGI_FORMAT format);
  // What to show, from the options (read once a second) and the pointer. On the thread the game presents from.
  Display display(IDXGISwapChain* chain, UINT height, bool hdr10);
  // `eyes`: two consecutive SRVs in `heap`, left then right, readable by a pixel shader. The target is a render target.
  void draw(ID3D12GraphicsCommandList* list, ID3D12DescriptorHeap* heap, D3D12_GPU_DESCRIPTOR_HANDLE eyes,
            D3D12_CPU_DESCRIPTOR_HANDLE target, UINT width, UINT height, const Display& display) const;

 private:
  Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
  Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
  DXGI_FORMAT target_format{};
  UINT show{}, swap{};
  bool depth_cursor = true;
  float difference_gain = 16;
  ULONGLONG next_settings{};
};
}  // namespace bifrost

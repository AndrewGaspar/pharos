#pragma once
// DLSS 5 on the finished picture of the upscaler, before the HUD is drawn over it. An experiment: only in builds with -DPHAROS_NEURAL=ON, which only the
// test version is made with (scripts/package-dlss5), and only with [neural] enabled=1, or after its key. It runs on frame generation's Direct3D 12 device
// (neural/bridge.h) and starts that one itself if [fg] mode doesn't; no frames are generated for it. docs/DLSS5.md
#include <d3d11.h>
#include <dxgi.h>

namespace aco {

struct NeuralInputs {
  ID3D11Texture2D* picture = nullptr;  // RGBA8, tone-mapped, display size; the result replaces it
  ID3D11Resource *depth = nullptr, *motion = nullptr;
  unsigned guide_width = 0, guide_height = 0;
  float motion_x = 0, motion_y = 0;  // times the motion texture = pixels of the guides
  float jitter_x = 0, jitter_y = 0;
  bool reset = false;
  int eye = 0;  // each has its own history
};
// On the immediate context. True if the picture was replaced. After the first refusal it stays off until the game ends.
bool neural_pass(ID3D11Device* dev, ID3D11DeviceContext* ctx, const NeuralInputs& in);
// From Present. With [neural] video=1: while the upscaler has nothing to do (the game plays a film from a file), the finished picture itself, with nothing
// known of depth and motion and so without a history.
void neural_on_present(IDXGISwapChain* sc);

}  // namespace aco

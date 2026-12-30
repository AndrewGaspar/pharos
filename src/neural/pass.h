#pragma once
// DLSS 5 on the finished picture of the upscaler, before the HUD is drawn over it. An experiment: only in builds with -DPHAROS_NEURAL=ON, which no
// package is made with, only in the Quiver lab, and only with [neural] enabled=1. docs/DLSS5.md
#include <d3d11.h>

namespace aco {

struct NeuralInputs {
  ID3D11Texture2D* picture = nullptr;  // RGBA8, tone-mapped, display size; the result replaces it
  ID3D11Resource *depth = nullptr, *motion = nullptr;
  unsigned guide_width = 0, guide_height = 0;
  float motion_x = 0, motion_y = 0;  // times the motion texture = pixels of the guides
  float jitter_x = 0, jitter_y = 0;
  bool reset = false;
  int eye = 0;
};
// On the immediate context, with NGX running. True if the picture was replaced. After the first refusal it stays off until the game ends.
bool neural_pass(ID3D11Device* dev, ID3D11DeviceContext* ctx, const NeuralInputs& in);

}  // namespace aco

#pragma once

#include <d3d11.h>

#include "fg/region.h"

namespace aco {

inline void copy_scene_region(ID3D11DeviceContext* context, ID3D11Texture2D* scene, ID3D11Texture2D* full,
                              FgSceneRegion region) {
  const D3D11_BOX box{region.x, region.y, 0, region.x + region.width, region.y + region.height, 1};
  context->CopySubresourceRegion(scene, 0, 0, 0, 0, full, 0, &box);
}

inline void place_scene_region(ID3D11DeviceContext* context, ID3D11Texture2D* dst, ID3D11Texture2D* original,
                               ID3D11Texture2D* scene, FgSceneRegion region) {
  context->CopyResource(dst, original);
  context->CopySubresourceRegion(dst, 0, region.x, region.y, 0, scene, 0, nullptr);
}

}  // namespace aco

#pragma once
#include <cstdint>
#include <vector>
struct ID3D11Device;
struct ID3D11DeviceContext;

namespace aco::rig {
struct LightingCamera;
struct View;

namespace gi_gather {
// A physical address in the native level's six-voxel page lattice. Recompute
// level placement and residency from the current native lighting inputs.
struct Page {
    uint32_t level{};
    int32_t key[3]{};
};

bool open(ID3D11Device* device, unsigned lenses);
void stop();
bool enabled();
bool start(ID3D11DeviceContext* context);
bool lens(ID3D11DeviceContext* context, unsigned index,
          const LightingCamera& gameplay, const View& optical);
void off(ID3D11DeviceContext* context);
void draw(ID3D11DeviceContext* context, unsigned indirect_offset);
void submit(ID3D11DeviceContext* context);
// Newest complete nonblocking readback. Empty result means no current demand.
bool poll(ID3D11DeviceContext* context, std::vector<Page>& pages);
}
}

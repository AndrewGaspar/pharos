#pragma once
#include <d3d11.h>

namespace aco::rig::gi_consumer {
// The provider AddRefs each returned resource, including any it sets on failure.
// The gate belongs to this generation and is published on the GPU for the current exposure.
using Source = bool (*)(ID3D11Buffer** descriptor, ID3D11ShaderResourceView** four,
                        ID3D11ShaderResourceView** stencil, ID3D11Buffer** gate);

// Returns true only after issuing the native indirect draw once.
bool issue(ID3D11DeviceContext* context, ID3D11Buffer* arguments, UINT offset, Source source);
}

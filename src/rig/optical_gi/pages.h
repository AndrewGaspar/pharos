#pragma once
#include <cstdint>
#include <d3d11.h>
#include "freshness.h"

namespace aco::gi_pages {
struct alignas(16) Input {
    uint32_t rows[512][4]{};
};
static_assert(sizeof(Input)==8192);
bool open(ID3D11DeviceContext* immediate);
void stop();
bool enabled();
bool set_plan(ID3D11DeviceContext* immediate,const Input&);
gi_freshness::Exposure expose(uint64_t tick,uint64_t recording_serial,unsigned lens,bool selected);
void issue(ID3D11DeviceContext* recording,UINT indirect_offset,uint64_t recording_serial);
bool bindings(ID3D11Buffer** descriptor,ID3D11ShaderResourceView** four,
              ID3D11ShaderResourceView** mask,ID3D11Buffer** gate);
}

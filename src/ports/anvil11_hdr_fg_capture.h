#pragma once

#include <atomic>
#include <cstdint>
#include <d3d11.h>

namespace anvil11::hdr_fg_capture {

extern std::atomic<bool> active;
// Only the explicit PQ interval opt-ins enable additional D3D11 copies.
extern std::atomic<bool> pq_active;
extern std::atomic<uint64_t> chart_request;
void pq_inputs(uint64_t serial, uint64_t chart, unsigned multiplier, ID3D11Texture2D* linear,
               ID3D11Texture2D* backbuffer, ID3D11Texture2D* hudless);
void pq_generated(uint64_t serial, unsigned index, ID3D11Texture2D* output);
void register_lab();
void poll();
uint64_t other_present();

// Only the inline mono FG path supplies labels. Reacquire the real physical image
// immediately before the driver call and keep it only for a successful Present.
uint64_t before(IDXGISwapChain* chain, ID3D11Texture2D* submitted, uint64_t serial,
                unsigned index, unsigned multiplier);
void after(uint64_t ticket, HRESULT result);

}  // namespace anvil11::hdr_fg_capture

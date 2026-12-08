// Lumiere (Assassin's Creed Unity): SR module, phase 0. Inert: the proxy, the options file and the
// frame recorder run, and every SR entry point passes the game's calls through unchanged. The real
// module replaces this once the frame is mapped (docs/LUMIERE.md).
#include "ports/anvil11_sr.h"

#include "core/log.h"

namespace anvil11::sr {
thread_local bool t_internal = false;

namespace {
bool g_installed = false;
}

void install(ID3D11Device*) {
  g_installed = true;
  ACO_LOG("sr: not implemented yet for this game: the frame is the game's own");
}
bool installed() { return g_installed; }
void swapchain_created(IDXGISwapChain*) {}
bool resize_buffers(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT, HRESULT*) { return false; }
bool get_buffer(IDXGISwapChain*, UINT, REFIID, void**) { return false; }
void adjust_desc(IDXGISwapChain*, UINT*, UINT*) {}
bool scaling_modes() { return false; }
void begin_modes(UINT, UINT, const std::vector<std::pair<UINT, UINT>>&) {}
void show_mode(UINT*, UINT*) {}
bool real_mode(UINT*, UINT*) { return false; }
void before_present(IDXGISwapChain*) {}
void pixel_shader_created(ID3D11PixelShader*, uint64_t) {}
void after_map(ID3D11DeviceContext*, ID3D11Resource*, D3D11_MAP, const D3D11_MAPPED_SUBRESOURCE*) {}
void before_unmap(ID3D11DeviceContext*, ID3D11Resource*) {}
const void* filter_update(ID3D11DeviceContext*, ID3D11Resource*, const D3D11_BOX*, const void* data, void*, size_t) {
  return data;
}
bool draw(ID3D11DeviceContext*, UINT, UINT) { return false; }
ID3D11RenderTargetView* clear_rtv(ID3D11DeviceContext*, ID3D11RenderTargetView* v) { return v; }
ID3D11DepthStencilView* clear_dsv(ID3D11DeviceContext*, ID3D11DepthStencilView* v) { return v; }
void finished_list(ID3D11DeviceContext*, ID3D11CommandList*) {}
void executing_list(ID3D11DeviceContext*, ID3D11CommandList*) {}
std::string status_json() { return "{\"on\":false,\"implemented\":false}"; }
std::string probe(const std::string&) { return "{\"probe\":false}"; }
}  // namespace anvil11::sr

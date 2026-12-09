#pragma once

#include <d3d11.h>
#include <dxgi.h>
#include <string>

namespace anvil11::stereo_display {
enum class Layout { mono, hsbs, sbs };

// A top-level, unowned window of this process, including before it becomes visible.
bool game_window(HWND window);

// A request from the matched display. Only the final composer can report actual packing.
Layout requested(IDXGISwapChain* chain);
// Explicit full-sized desktop packing for a Wine-Wayland client with the DXVK larger-buffer option.
bool desktop_full_configured();
bool desktop_full_requested();
bool native_full_transport_available();
// Call only after both independent eye renders were successfully composed onto this back buffer.
void packed(IDXGISwapChain* chain, Layout layout, ID3D11Texture2D* left, ID3D11Texture2D* right,
            ID3D11Texture2D* target);
// The negotiated Quiver stream keeps its packing when both halves carry one flat eye.
void mirrored_stream(IDXGISwapChain* chain, ID3D11Texture2D* eye, ID3D11Texture2D* target);
void mirrored_native_hdr(IDXGISwapChain* chain, ID3D11Texture2D* eye, ID3D11Texture2D* target);

void configure(const std::string& mode, const std::string& output);
void created(IDXGISwapChain* chain);
void invalidate(IDXGISwapChain* chain);
void begin(IDXGISwapChain* chain, UINT flags, bool game_chain);
void finish(IDXGISwapChain* chain, UINT flags, HRESULT result);
}  // namespace anvil11::stereo_display

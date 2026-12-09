#pragma once

#include <string_view>

struct ID3D11Device;
struct IDXGISwapChain;

namespace aco {

// NVIDIA Reflex for a game that has no Reflex support, through NVAPI (dxvk-nvapi -> DXVK's
// D3D11 low-latency device -> VK_NV_low_latency2).
struct ReflexOptions {
  std::string_view mode = "on";
  std::string_view limiter = "auto";
  float fps_limit = 0;
  bool markers = true;
  bool full_markers = false;
  bool optimize = false;
  bool probe = false;
  bool frame_generation_active = false;
  float frame_generation_cap = 0;
};

void reflex_on_device(ID3D11Device* dev);  // the presenting NVIDIA device, or nullptr
void reflex_on_present_begin(IDXGISwapChain* sc, const ReflexOptions& options);
void reflex_on_present_end(const ReflexOptions& options, bool presented = true);
void reflex_on_resize();  // swapchain resized: pause Reflex until stable again
// Total time the render thread has waited in the frame limiter and the Reflex sleep (us, monotonic):
// the slack the frame-rate cap leaves (Frame Generation's dynamic multiplier uses it).
unsigned long long reflex_wait_us();

} // namespace aco

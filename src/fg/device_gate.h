#pragma once
#include <windows.h>

#include <mutex>

namespace aco {

// NVIDIA's driver deadlocks when one thread creates a Vulkan device while another has NGX compile its CUDA
// kernels (vkCreateCuModuleNVX, only slow - and only then a risk - without a warm shader cache): each holds
// the lock the other waits for (driver 620.85.02; docs/FRAME_GENERATION.md, "A start that doesn't end").
// Games do create devices mid-game: Syndicate makes two when the player leaves the title screen, and they
// don't come through this DLL's exports. So the gate sits at DXVK's vkCreateDevice.
//
// Every NGX call that can compile kernels holds the gate; a device created meanwhile waits for it.
inline std::recursive_timed_mutex& device_gate() {
  static auto* gate = new std::recursive_timed_mutex;  // never destroyed: a start may outlive the process's exit
  return *gate;
}

// Puts the gate on the devices of a DXVK module (dxgi.dll, d3d11.dll). Before its first Vulkan instance:
// from DllMain for the modules the game imports.
void device_gate_hook(HMODULE dxvk);

}  // namespace aco

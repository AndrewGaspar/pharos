#include "fg/device_gate.h"

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <chrono>
#include <cstring>

#include "core/iat.h"
#include "core/log.h"

namespace aco {
namespace {

// How long a device waits for NGX. A cold start takes 6-8 s; after this the old risk is taken again.
constexpr std::chrono::seconds kWait{20};

using GetProc = FARPROC(WINAPI*)(HMODULE, LPCSTR);
constexpr int kModules = 2;
HMODULE g_module[kModules] = {};
GetProc g_get_proc[kModules] = {};
PFN_vkGetInstanceProcAddr g_instance_proc = nullptr;
PFN_vkCreateDevice g_create_device = nullptr;

VkResult VKAPI_CALL create_device(VkPhysicalDevice physical, const VkDeviceCreateInfo* info,
                                  const VkAllocationCallbacks* alloc, VkDevice* out) {
  std::unique_lock gate(device_gate(), std::try_to_lock);
  if (!gate) {
    const ULONGLONG t0 = GetTickCount64();
    ACO_LOG("fg: a graphics device is being created while NVIDIA's libraries start: it waits for them (up to 10 s after a driver "
            "update; the desktop may call the game not responding meanwhile: let it wait)");
    gate.try_lock_for(kWait);
    ACO_LOG("fg: that device waited %llu ms%s", GetTickCount64() - t0, gate ? "" : " and goes ahead: they are still not done");
  }
  return g_create_device(physical, info, alloc, out);
}

PFN_vkVoidFunction VKAPI_CALL instance_proc(VkInstance instance, const char* name) {
  const auto real = g_instance_proc(instance, name);
  if (!real || !name) return real;
  if (!strcmp(name, "vkGetInstanceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(instance_proc);
  if (strcmp(name, "vkCreateDevice")) return real;
  g_create_device = reinterpret_cast<PFN_vkCreateDevice>(real);
  return reinterpret_cast<PFN_vkVoidFunction>(create_device);
}

// DXVK resolves vkGetInstanceProcAddr with GetProcAddress, and everything else through it.
template <int I>
FARPROC WINAPI get_proc(HMODULE module, LPCSTR name) {
  const FARPROC real = g_get_proc[I](module, name);
  if (!real || IS_INTRESOURCE(name) || strcmp(name, "vkGetInstanceProcAddr")) return real;
  g_instance_proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(real);
  return reinterpret_cast<FARPROC>(instance_proc);
}

}  // namespace

void device_gate_hook(HMODULE dxvk) {
  if (!dxvk || dxvk == g_module[0] || dxvk == g_module[1]) return;
  const int i = g_module[0] ? 1 : 0;
  if (g_module[i]) return;
  void* hook = i ? reinterpret_cast<void*>(get_proc<1>) : reinterpret_cast<void*>(get_proc<0>);
  if (iat_hook(dxvk, "KERNEL32.dll", "GetProcAddress", hook, reinterpret_cast<void**>(&g_get_proc[i]))) g_module[i] = dxvk;
}

}  // namespace aco

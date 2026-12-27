#include "xr/runtime.h"

#include <openxr/openxr_loader_negotiation.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace aco::xr {
namespace {
std::string registry(HKEY root, const char* key, const char* value) {
  char b[1024] = {};
  DWORD size = sizeof(b) - 1;
  return RegGetValueA(root, key, value, RRF_RT_REG_SZ, nullptr, b, &size) == ERROR_SUCCESS ? b : "";
}

// The library named by the active runtime's manifest; Proton's bridge when there is none.
std::string library() {
  const std::string manifest = registry(HKEY_LOCAL_MACHINE, "Software\\Khronos\\OpenXR\\1", "ActiveRuntime");
  std::string text, path;
  if (FILE* f = manifest.empty() ? nullptr : fopen(manifest.c_str(), "rb")) {
    char b[4096];
    text.assign(b, fread(b, 1, sizeof(b), f));
    fclose(f);
  }
  if (size_t at = text.find("\"library_path\""); at != std::string::npos)
    if ((at = text.find(':', at)) != std::string::npos && (at = text.find('"', at)) != std::string::npos)
      for (++at; at < text.size() && text[at] != '"'; ++at) {
        if (text[at] == '\\' && at + 1 < text.size()) ++at;
        path += text[at] == '/' ? '\\' : text[at];
      }
  if (path.empty()) return "wineopenxr.dll";
  if (path.find('\\') == std::string::npos || path.find(':') != std::string::npos) return path;
  return manifest.substr(0, manifest.find_last_of("\\/") + 1) + path;
}

// Proton's bridge waits for ever for this value when the launch didn't set it.
bool bridge_ready() {
  DWORD state = 0, size = sizeof(state);
  return !GetProcAddress(GetModuleHandleA("ntdll.dll"), "wine_get_version") ||
         (RegGetValueA(HKEY_CURRENT_USER, "Software\\Wine\\VR", "state", RRF_RT_REG_DWORD, nullptr, &state, &size) ==
              ERROR_SUCCESS && state);
}
}  // namespace

bool Runtime::open(std::string& why) {
  if (!bridge_ready()) return why = "no OpenXR runtime (Proton's bridge found none at launch)", false;
  const std::string file = library();
  const HMODULE lib = LoadLibraryA(file.c_str());
  const auto negotiate = lib ? reinterpret_cast<PFN_xrNegotiateLoaderRuntimeInterface>(
                                   reinterpret_cast<void*>(GetProcAddress(lib, "xrNegotiateLoaderRuntimeInterface"))) : nullptr;
  if (!negotiate) return why = "no OpenXR runtime (" + file + ")", false;
  const XrNegotiateLoaderInfo loader{XR_LOADER_INTERFACE_STRUCT_LOADER_INFO, XR_LOADER_INFO_STRUCT_VERSION, sizeof(loader), 1,
                                     XR_CURRENT_LOADER_RUNTIME_VERSION, XR_MAKE_VERSION(1, 0, 0), XR_MAKE_VERSION(1, 0x3ff, 0xfff)};
  XrNegotiateRuntimeRequest runtime{XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST, XR_RUNTIME_INFO_STRUCT_VERSION, sizeof(runtime), 0, 0, nullptr};
  if (XR_FAILED(negotiate(&loader, &runtime)) || !runtime.getInstanceProcAddr)  // Proton's bridge looks once, at launch
    return why = "no OpenXR service or headset answered when the game was launched: start it first, then the game", false;
  const auto get = runtime.getInstanceProcAddr;

  PFN_xrEnumerateInstanceExtensionProperties extensions = nullptr;
  PFN_xrCreateInstance create = nullptr;
  get(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", reinterpret_cast<PFN_xrVoidFunction*>(&extensions));
  get(XR_NULL_HANDLE, "xrCreateInstance", reinterpret_cast<PFN_xrVoidFunction*>(&create));
  uint32_t n = 0;
  if (!extensions || !create || XR_FAILED(extensions(nullptr, 0, &n, nullptr))) return why = "no OpenXR runtime answers", false;
  std::vector<XrExtensionProperties> offered(n, {XR_TYPE_EXTENSION_PROPERTIES, nullptr, {}, 0});
  extensions(nullptr, n, &n, offered.data());
  const auto has = [&](const char* w) {
    return std::any_of(offered.begin(), offered.end(), [&](const auto& e) { return !strcmp(e.extensionName, w); });
  };
  if (!has(XR_KHR_D3D11_ENABLE_EXTENSION_NAME)) return why = "the runtime can't take Direct3D 11 pictures", false;
  rig = has(kViewRig);
  const char* const wanted[] = {XR_KHR_D3D11_ENABLE_EXTENSION_NAME, kViewRig};
  XrInstanceCreateInfo info{XR_TYPE_INSTANCE_CREATE_INFO};
  strcpy(info.applicationInfo.applicationName, "Pharos");
  info.applicationInfo.apiVersion = XR_API_VERSION_1_0;
  info.enabledExtensionCount = rig ? 2 : 1;
  info.enabledExtensionNames = wanted;
  if (const XrResult r = create(&info, &instance); XR_FAILED(r)) {
    instance = XR_NULL_HANDLE;
    later = r == XR_ERROR_RUNTIME_UNAVAILABLE || r == XR_ERROR_RUNTIME_FAILURE;
    return why = "xrCreateInstance failed (" + std::to_string(r) + ")", false;
  }
  bool all = true;
#define X(f) all &= XR_SUCCEEDED(get(instance, "xr" #f, reinterpret_cast<PFN_xrVoidFunction*>(&f))) && f;
  ACO_XR_FUNCTIONS(X)
#undef X
  all &= XR_SUCCEEDED(get(instance, "xrGetD3D11GraphicsRequirementsKHR",
                          reinterpret_cast<PFN_xrVoidFunction*>(&GetD3D11GraphicsRequirements))) && GetD3D11GraphicsRequirements;
  if (!all) return why = "the OpenXR runtime lacks a function", false;
  XrInstanceProperties p{XR_TYPE_INSTANCE_PROPERTIES};
  if (XR_SUCCEEDED(GetInstanceProperties(instance, &p))) name = p.runtimeName;
  in_process = name.find("DisplayXR") != std::string::npos;
  const XrSystemGetInfo any{XR_TYPE_SYSTEM_GET_INFO, nullptr, XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY};
  if (const XrResult r = GetSystem(instance, &any, &system); XR_FAILED(r)) {
    later = r == XR_ERROR_FORM_FACTOR_UNAVAILABLE || r == XR_ERROR_RUNTIME_FAILURE;
    return why = later ? "no headset is connected" : "no OpenXR display (" + std::to_string(r) + ")", false;
  }
  XrSystemProperties about{XR_TYPE_SYSTEM_PROPERTIES};
  if (XR_SUCCEEDED(GetSystemProperties(instance, system, &about))) display = about.systemName;
  panel = rig || display == "HypXRland 3D Display";
  return true;
}

void Runtime::close() {
  if (instance && DestroyInstance) DestroyInstance(instance);
  instance = XR_NULL_HANDLE;
}
}  // namespace aco::xr

#pragma once
// The active OpenXR runtime, loaded without the Khronos loader (no DLL to ship; API layers are not used).
#include <windows.h>
#include <d3d11.h>
#include <unknwn.h>

#include <string>

#define XR_NO_PROTOTYPES
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

namespace aco::xr {
// XR_DXR_view_rig (DisplayXR, provisional numbers): the picture on the display as a window into the scene.
// The two structures used here, as its header lays them out (specification version 6).
constexpr const char* kViewRig = "XR_DXR_view_rig";
constexpr XrStructureType XR_TYPE_DISPLAY_RIG_DXR = XrStructureType(1004999140);
constexpr XrStructureType XR_TYPE_VIEW_DISPLAY_RAW_DXR = XrStructureType(1004999142);
struct XrDisplayRigDXR {
  XrStructureType type;
  const void* next;
  XrPosef pose;                // the window in the space the views are asked in
  float virtualDisplayHeight;  // units of that space
  float ipdFactor, parallaxFactor, perspectiveFactor;
};
struct XrViewDisplayRawDXR {
  XrStructureType type;
  void* next;
  XrVector3f rawEyes[8];  // from the centre of the panel, not the window
  uint32_t eyeCountOutput;
  XrPosef displayPlanePose;
  XrRect2Di canvasRectPx;        // the window on the panel
  XrExtent2Df canvasSizeMeters;  // and its size
  int64_t sampleTimeNs;
  XrBool32 isTracking;
};

#define ACO_XR_FUNCTIONS(X)                                                                                        \
  X(DestroyInstance) X(GetInstanceProperties) X(GetSystem) X(PollEvent) X(CreateSession) X(DestroySession)          \
  X(BeginSession) X(EndSession) X(RequestExitSession) X(CreateReferenceSpace) X(DestroySpace) X(LocateViews)        \
  X(WaitFrame) X(BeginFrame) X(EndFrame) X(EnumerateSwapchainFormats) X(CreateSwapchain) X(DestroySwapchain)        \
  X(EnumerateEnvironmentBlendModes) X(GetSystemProperties) X(EnumerateSwapchainImages) X(AcquireSwapchainImage) X(WaitSwapchainImage) X(ReleaseSwapchainImage)

struct Runtime {
#define X(f) PFN_xr##f f = nullptr;
  ACO_XR_FUNCTIONS(X)
#undef X
  PFN_xrGetD3D11GraphicsRequirementsKHR GetD3D11GraphicsRequirements = nullptr;
  XrInstance instance = XR_NULL_HANDLE;
  XrSystemId system = XR_NULL_SYSTEM_ID;
  std::string name, display;
  bool rig = false;         // it has XR_DXR_view_rig
  bool panel = false;       // a 3D display on a desk, not something worn
  bool in_process = false;  // DisplayXR: it opens a window in the game's process
  bool later = false;       // open() failed, but may work later: no headset connected yet, or the service is away

  // An instance with D3D11 on the active runtime, and its display. `why` says what is missing.
  bool open(std::string& why);
  void close();
};
}  // namespace aco::xr

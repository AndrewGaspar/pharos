#include "ports/fanous_hdr.h"

#include <windows.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <vector>

#include "core/log.h"

namespace fanous {
namespace {
using Microsoft::WRL::ComPtr;
std::string environment(const char* name) {
  char text[32]{};
  return GetEnvironmentVariableA(name, text, sizeof(text)) ? text : "not set";
}
// GE-Proton's DXVK answers G2084 P2020 only if DXVK_HDR allows it and Wine says that the display is in HDR (its patch
// dxgi-respect-output-hdr-state). So this asks Wine as well.
void wine_displays() {
  UINT32 paths = 0, modes = 0;
  if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &paths, &modes)) return ACO_LOG("Fanous: HDR: Wine doesn't list its displays");
  std::vector<DISPLAYCONFIG_PATH_INFO> path(paths);
  std::vector<DISPLAYCONFIG_MODE_INFO> mode(modes);
  if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &paths, path.data(), &modes, mode.data(), nullptr))
    return ACO_LOG("Fanous: HDR: Wine doesn't list its displays");
  for (UINT32 i = 0; i < paths; ++i) {
    DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO color{};
    color.header = {DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO, sizeof(color), path[i].targetInfo.adapterId, path[i].targetInfo.id};
    if (const LONG error = DisplayConfigGetDeviceInfo(&color.header))
      ACO_LOG("Fanous: HDR: Wine's display %u: no answer about HDR (error %ld)", i, error);
    else
      ACO_LOG("Fanous: HDR: Wine's display %u: HDR %s, %s", i, color.advancedColorSupported ? "supported" : "not supported",
              color.advancedColorEnabled && !color.advancedColorForceDisabled ? "on" : "off");
  }
}
// The game asks each output the same, and wants G2084 P2020. A factory of our own gets the answer that the game gets.
void displays() {
  const auto dll = LoadLibraryW(L"dxgi.dll");
  const auto make = dll ? reinterpret_cast<decltype(&CreateDXGIFactory1)>(GetProcAddress(dll, "CreateDXGIFactory1")) : nullptr;
  ComPtr<IDXGIFactory1> factory;
  if (!make || FAILED(make(IID_PPV_ARGS(&factory)))) return ACO_LOG("Fanous: HDR: no DXGI factory to ask");
  ComPtr<IDXGIAdapter1> adapter;
  unsigned found = 0;
  for (UINT a = 0; SUCCEEDED(factory->EnumAdapters1(a, adapter.ReleaseAndGetAddressOf())); ++a) {
    ComPtr<IDXGIOutput> output;
    for (UINT o = 0; SUCCEEDED(adapter->EnumOutputs(o, output.ReleaseAndGetAddressOf())); ++o, ++found) {
      ComPtr<IDXGIOutput6> output6;
      DXGI_OUTPUT_DESC1 d{};
      const HRESULT hr = output.As(&output6);
      const HRESULT asked = SUCCEEDED(hr) ? output6->GetDesc1(&d) : hr;
      if (FAILED(asked)) {
        ACO_LOG("Fanous: HDR: adapter %u, display %u: IDXGIOutput6::GetDesc1 failed (0x%08lx)", a, o, asked);
        continue;
      }
      const bool hdr = d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
      ACO_LOG("Fanous: HDR: adapter %u, display %u %ls: colour space %d (%s), %u bits, %.4f to %.0f nits, %.0f over the whole screen", a, o,
              d.DeviceName, int(d.ColorSpace), hdr ? "G2084 P2020, as Mirage wants it" : "not the G2084 P2020 that Mirage wants", d.BitsPerColor,
              d.MinLuminance, d.MaxLuminance, d.MaxFullFrameLuminance);
    }
  }
  if (!found) ACO_LOG("Fanous: HDR: DXGI lists no display");
}
}  // namespace

void log_hdr(int file, int live) {
  static int last_file = -2, last_live = -2;
  if (file == last_file && live == last_live) return;
  if (last_file == -2)
    ACO_LOG("Fanous: HDR: DXVK_HDR %s, PROTON_ENABLE_HDR %s", environment("DXVK_HDR").c_str(), environment("PROTON_ENABLE_HDR").c_str());
  last_file = file, last_live = live;
  ACO_LOG("Fanous: HDR: HDREnabled is %d in ACMirage.ini and %d in the game's settings (-1: not known)", file, live);
  wine_displays();
  displays();
}
}  // namespace fanous

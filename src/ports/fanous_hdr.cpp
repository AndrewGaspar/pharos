#include "ports/fanous_hdr.h"

#include <windows.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstring>
#include <memory>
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
// Mirage's list of displays (static, ACMirage.exe 1.1.1): for each one bit 0 if GetDesc1 said G2084 P2020 when the list was made, bit 1 if
// NVAPI says that the display can do HDR10, bit 2 for AMD's FreeSync 2. When the swapchain is made, the check at `check_rva` wants bit 0, in exclusive
// fullscreen any of the three; else the game sets HDREnabled to 0 and saves it.
constexpr uint32_t check_rva = 0x3c14660, list_rva = 0x7259ab0;
constexpr uint8_t check[] = {0x48, 0x89, 0x5c, 0x24, 0x10, 0x48, 0x89, 0x6c, 0x24, 0x18, 0x56, 0x57, 0x41, 0x56, 0x48, 0x83,
                             0xec, 0x50, 0x48, 0x8d, 0x59, 0x18, 0x45, 0x0f, 0xb6, 0xf1, 0x41, 0x8b, 0xe8, 0x8b, 0xf2};
template <class T>
bool peek(uintptr_t at, T& out) {  // of this process; false instead of a fault if the game has just freed it
  SIZE_T n = 0;
  return at && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(at), &out, sizeof(out), &n) && n == sizeof(out);
}
std::string game_list(uintptr_t base) {
  uintptr_t holder = 0, list = 0, first = 0;
  uint32_t count = 0;
  if (!peek(base + list_rva, holder) || !peek(holder, list) || !peek(list, first) || !peek(list + 8, count)) return "none yet";
  count &= 0x7fff;
  std::string text = std::to_string(count) + (count == 1 ? " display" : " displays");
  for (uint32_t i = 0; i < count && i < 8; ++i) {
    uint8_t flags = 0;
    if (!peek(first + i * 0x90 + 0x70, flags)) return "being changed";
    text += "; " + std::to_string(i) + ": HDR flags " + std::to_string(flags) + (flags & 1 ? " (on)" : flags & 2 ? " (NVAPI only)" : " (no)");
  }
  return text;
}
DWORD WINAPI watcher(void* given) {
  const std::unique_ptr<std::wstring> ini(static_cast<std::wstring*>(given));
  aco::log_init(L"fanous.log");
  const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  uint8_t code[sizeof(check)]{};
  const bool known = peek(base + check_rva, code) && !memcmp(code, check, sizeof(check));
  if (!known) ACO_LOG("Fanous: HDR: the game's check of its displays isn't where it was expected");
  std::string shown;
  int before = -2;
  bool asked = false;
  const auto start = GetTickCount64();
  FILETIME seen{};
  while (GetTickCount64() - start < 120000) {
    WIN32_FILE_ATTRIBUTE_DATA file{};
    if (GetFileAttributesExW(ini->c_str(), GetFileExInfoStandard, &file) && CompareFileTime(&file.ftLastWriteTime, &seen)) {
      seen = file.ftLastWriteTime;
      const int now = int(GetPrivateProfileIntW(L"Graphics", L"HDREnabled", -1, ini->c_str()));
      if (now != before) ACO_LOG("Fanous: HDR: %llu ms after the start HDREnabled is %d in ACMirage.ini", GetTickCount64() - start, now);
      before = now;
    }
    if (known) {
      const auto list = game_list(base);
      if (list != shown) ACO_LOG("Fanous: HDR: %llu ms after the start the game's own list: %s", GetTickCount64() - start, list.c_str());
      shown = list;
      if (!asked && list != "none yet") {  // the same question at the same time, for comparison
        asked = true;
        wine_displays();
        displays();
      }
    }
    Sleep(5);
  }
  return 0;
}
}  // namespace

void watch_hdr(const std::wstring& ini) {
  auto* given = new std::wstring(ini);
  if (const HANDLE thread = CreateThread(nullptr, 0, watcher, given, 0, nullptr)) CloseHandle(thread);
  else delete given;
}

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

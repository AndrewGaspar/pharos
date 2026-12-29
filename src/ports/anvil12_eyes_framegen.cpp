// The game's own DLSS frame generation while 3D is there (docs/STEREO_PLAN.md, "Frame generation in 3D"). It makes frames from one picture, and
// that is the left eye's. So it is kept off, where the game asks NVIDIA's Streamline for it: slDLSSGSetOptions gets the game's options with the mode
// "off", which is what the game itself sends for Off. From the start of the game to its end: turning it off while it runs has crashed the unmodified
// game (r1, r7). FSR's and XeSS's generators aren't touched. 3D is refused as soon as a generator's queue gets work (anvil12_eyes_switch.cpp), but not for
// NVIDIA's once the game has its switch from here: its queue then makes no frames and only carries the finished picture.
#include <windows.h>
#include <winternl.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>

#include "core/log.h"
#include "ports/anvil12_eyes_hook.h"
#include "ports/anvil12_streamline_types.h"

namespace anvil12::eyes::framegen {
namespace {
// sl::DLSSGOptions up to version 5, from NVIDIA's public sl_dlss_g.h (Streamline 2.11.1, which the game ships).
struct Options {
  sl::Base base;
  uint32_t mode, count, flags, dynamic[2], buffers, depth[2], colour[2], formats[5];
  void* error;
  char reserved;          // since version 2
  uint32_t parallel;      // 3
  char recomposed;        // 4
  float target;           // 5
};
static_assert(offsetof(Options, mode) == 32 && offsetof(Options, error) == 96 && offsetof(Options, parallel) == 108 && offsetof(Options, target) == 116 && sizeof(Options) == 120);
constexpr sl::Type options_id{0xfac5f1cb, 0x2dfd, 0x4f36, {0xa1, 0xe6, 0x3a, 0x9e, 0x86, 0x52, 0x56, 0xc5}};
using Set = int(const sl::Viewport*, const Options*);
using Find = int(uint32_t feature, const char* name, void** out);
constexpr uint32_t generation = 1000;
Set* g_set_options{};
Find* g_find{};
std::atomic<bool> g_held{}, g_unknown{};  // the game asked and didn't get it; it sent options that aren't understood here and so went through
std::atomic<bool> g_followed{};           // the game has its switch from here. If it never asks for it this way, nothing is held off

int set_options(const sl::Viewport* view, const Options* asked) {
  const auto* known = asked && asked->base.type == options_id && asked->base.version >= 1 ? asked : nullptr;
  const bool wants = known && known->mode;
  if (asked && !known && !g_unknown.exchange(true)) ACO_LOG("eyes: the game's options for DLSS frame generation have a form nobody knows here: they go through unchanged");
  if (g_held.exchange(wants) != wants)
    ACO_LOG("eyes: frame %u: %s", g_frame.load(), wants ? "the game asks for DLSS frame generation: it stays off, because it can't make frames for two eyes" : "the game doesn't ask for DLSS frame generation any more");
  if (!wants) return g_set_options(view, asked);
  Options off{};
  const size_t has = known->base.version == 1 ? offsetof(Options, reserved) : known->base.version < 4 ? offsetof(Options, recomposed) : sizeof(Options);
  memcpy(&off, known, has);
  off.base.version = std::min<size_t>(known->base.version, 5), off.mode = 0;
  return g_set_options(view, &off);
}
int find(uint32_t feature, const char* name, void** out) {
  const int result = g_find(feature, name, out);
  if (!result && feature == generation && name && out && *out && !strcmp(name, "slDLSSGSetOptions") && *out != reinterpret_cast<void*>(set_options)) {
    g_set_options = reinterpret_cast<Set*>(*out), *out = reinterpret_cast<void*>(set_options), g_followed = true;
    static std::once_flag once;
    std::call_once(once, [] { ACO_LOG("eyes: the game's switch for DLSS frame generation is followed"); });
  }
  return result;
}
void attach(HMODULE streamline) {
  static BYTE* jumps;
  if (g_find) return;
  if (!replace_export(streamline, "slGetFeatureFunction", reinterpret_cast<void*>(find), jumps, reinterpret_cast<void**>(&g_find))) ACO_LOG("eyes: Streamline is out of reach: its frame generation isn't held off");
}
// ntdll's loader notification: documented, but in no header. As in anvil12_probe.cpp.
struct Loaded {
  ULONG flags;
  const UNICODE_STRING *full, *base;
  void* image;
  ULONG size;
};
void CALLBACK loaded(ULONG reason, const Loaded* data, void*) {
  if (reason != 1 || !data || !data->base) return;
  if (const std::wstring name(data->base->Buffer, data->base->Length / sizeof(wchar_t)); !_wcsicmp(name.c_str(), L"sl.interposer.dll")) attach(static_cast<HMODULE>(data->image));
}
}  // namespace

void follow() {
  if (!g_set.hold_generator) return;
  if (auto here = GetModuleHandleW(L"sl.interposer.dll")) return attach(here);
  using Register = LONG(NTAPI*)(ULONG, void(CALLBACK*)(ULONG, const Loaded*, void*), void*, void**);
  auto watch = reinterpret_cast<Register>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrRegisterDllNotification"));
  static void* cookie;
  if (!watch || watch(0, loaded, nullptr, &cookie) < 0) ACO_LOG("eyes: no loader notification: the game's frame generation isn't held off");
}
bool held() { return g_held; }
bool kept_off() { return g_followed && !g_unknown; }
// The one that asks for the queue itself: the first on the stack after us, Direct3D, and Streamline, through which all of the game's calls go too. A
// generator further down only has the game's own code running under it, and the game's queue must not be taken for its.
const char* maker() {
  void* frames[32];
  const int n = RtlCaptureStackBackTrace(0, 32, frames, nullptr);
  for (int i = 0; i < n; ++i) {
    HMODULE module{};
    wchar_t path[MAX_PATH]{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(frames[i]), &module) || !GetModuleFileNameW(module, path, MAX_PATH)) continue;
    const wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    static const HMODULE us = [] {
      HMODULE m{};
      GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&maker), &m);
      return m;
    }();
    static constexpr const wchar_t* between[] = {L"d3d12.dll", L"d3d12core.dll", L"dxgi.dll", L"ntdll.dll", L"sl.interposer.dll", L"sl.common.dll"};
    if (module == us || std::any_of(std::begin(between), std::end(between), [&](auto* b) { return !_wcsicmp(name, b); })) continue;
    if (!_wcsicmp(name, L"sl.dlss_g.dll") || !_wcsicmp(name, L"nvngx_dlssg.dll")) return "DLSS";
    if (!_wcsicmp(name, L"amd_fidelityfx_framegeneration_dx12.dll")) return "FSR";
    if (!_wcsicmp(name, L"libxess_fg.dll")) return "XeSS";
    return nullptr;
  }
  return nullptr;
}
}  // namespace anvil12::eyes::framegen

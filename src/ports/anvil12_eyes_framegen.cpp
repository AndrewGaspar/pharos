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
#include "ports/anvil12_eyes_present.h"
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

std::atomic<unsigned> g_mode{}, g_count{};  // as the game last asked

// sl::ReflexOptions, version 1, from NVIDIA's public sl_reflex.h (2.11.1). While we generate frames the game may not begin them faster than the display
// shows all pictures. Reflex can do that waiting before the game reads the player's input; our own wait, at the end of a frame, comes later than that. So
// a longer time between frames goes into the game's own call. We never call it ourselves: NVIDIA's header says that it isn't safe from two threads.
struct Reflex {
  sl::Base base;
  uint32_t mode, limit;  // limit: microseconds, 0: none
  bool markers;
  uint16_t key;
  uint32_t thread;
};
static_assert(offsetof(Reflex, limit) == 36 && sizeof(Reflex) == 48);
constexpr sl::Type reflex_id{0xf03af81a, 0x6d0b, 0x4902, {0xa6, 0x51, 0xc4, 0x96, 0x5e, 0x21, 0x54, 0x34}};
constexpr uint32_t reflex = 3;
using SetReflex = int(const Reflex*);
SetReflex* g_set_reflex{};
int set_reflex(const Reflex* asked) {
  const unsigned least = generate::frame_limit();
  static std::atomic<unsigned> calls, said;
  if (const unsigned n = ++calls; n == 1 || n == 600)
    ACO_LOG("eyes: frame %u: the game's call %u for Reflex: mode %u, limit %u us", g_frame.load(), n, asked ? asked->mode : 0, asked ? asked->limit : 0);
  if (!asked || asked->base.type != reflex_id || asked->base.version != 1 || !asked->mode || asked->limit >= least) return g_set_reflex(asked);
  auto mine = *asked;
  mine.limit = least;
  if (said.exchange(least) != least) ACO_LOG("eyes: frame %u: Reflex gives each of the game's frames at least %u us", g_frame.load(), least);
  return g_set_reflex(&mine);
}

// Where Reflex waits, the longer time between frames included.
using Sleep_ = int(const void* frame);
Sleep_* g_sleep{};
std::atomic<int64_t> g_slept{}, g_slept_at{};
int reflex_sleep(const void* frame) {
  const int64_t start = now_us();
  const int result = g_sleep(frame);
  const int64_t end = now_us();
  g_slept += end - start, g_slept_at = end;
  static std::once_flag once;
  std::call_once(once, [] { ACO_LOG("eyes: the game waits for Reflex through us"); });
  return result;
}

int set_options(const sl::Viewport* view, const Options* asked) {
  const auto* known = asked && asked->base.type == options_id && asked->base.version >= 1 ? asked : nullptr;
  const bool wants = known && known->mode;
  if (known) g_mode = known->mode, g_count = known->count;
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
  if (!result && g_set.generate && feature == reflex && name && out && *out && !strcmp(name, "slReflexSetOptions") && *out != reinterpret_cast<void*>(set_reflex))
    g_set_reflex = reinterpret_cast<SetReflex*>(*out), *out = reinterpret_cast<void*>(set_reflex);
  if (!result && g_set.generate && feature == reflex && name && out && *out && !strcmp(name, "slReflexSleep") && *out != reinterpret_cast<void*>(reflex_sleep))
    g_sleep = reinterpret_cast<Sleep_*>(*out), *out = reinterpret_cast<void*>(reflex_sleep);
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
Wish wish() {
  const unsigned mode = g_mode, count = g_count;
  return {mode != 0, std::clamp(count, 1u, 5u) + 1, mode > 1};
}
bool sleep_known() { return g_slept_at && now_us() - g_slept_at < 1000000; }
int64_t slept() { return g_slept.exchange(0); }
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

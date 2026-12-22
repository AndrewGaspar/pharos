// Syndicate's own display and graphics settings (docs/GASLIGHT.md, "The game's settings code").
//
// ACS.exe (the Ubisoft Connect build the lab runs) is packed; its code was read from a lab process's memory. The
// game keeps its options in one global object (AC.ini [Graphics], read and written field by field).
// Its menus apply them by writing that object and raising two flags that a job of the game's own
// picks up on its thread: "apply the settings" (Settings::Apply) and, for the display mode, "the mode
// changed" (Settings::Apply then resolves the mode from DisplayWidth/Height/RefreshRate and posts
// WM_APP to the game's window, whose handler switches the mode). Gaslight does the same: it writes
// the fields and raises the flags, and never calls into the game.
//
// The game resolves a mode from DisplayWidth/Height/RefreshRate against every mode the output has,
// not only those its Display page lists (720 lines or taller, in five aspect classes), so a size
// the page cannot show (32:9) is reached the same way. The page's filters are in code that the
// game's protection keeps read-only (VirtualProtect is refused), so they stay as they are.
//
// Every address is an RVA of this build; each is checked against the code's bytes first, and a
// mismatch turns the feature off with a log line.
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "core/log.h"
#include "core/hyprland.h"
#include "core/iat.h"
#include "ports/anvil11_config.h"
#include "ports/anvil11_hdr_gaslight_modes.h"
#include "ports/anvil11_profile.h"
#include "ports/anvil11_sr.h"
#include "ports/anvil11_stereo_display.h"
#include "ports/anvil11_camera.h"
#include "ports/gaslight_cloth.h"

namespace gaslight_game {
namespace {

uintptr_t g_base = 0;

bool readable(uintptr_t a, size_t n) {
  const uintptr_t end = a + n;
  while (a < end) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !mbi.Protect)
      return false;
    a = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
  }
  return true;
}

// pattern: hex bytes separated by blanks, ?? for any.
bool match(uintptr_t rva, const char* pattern) {
  std::vector<int> want;
  for (const char* p = pattern; *p;) {
    while (*p == ' ') ++p;
    if (!*p) break;
    if (p[0] == '?') {
      want.push_back(-1);
      p += 2;
    } else {
      want.push_back(int(strtoul(std::string(p, 2).c_str(), nullptr, 16)));
      p += 2;
    }
  }
  if (!readable(g_base + rva, want.size())) return false;
  auto* b = reinterpret_cast<const uint8_t*>(g_base + rva);
  for (size_t i = 0; i < want.size(); ++i)
    if (want[i] >= 0 && b[i] != want[i]) return false;
  return true;
}
// The RVA an instruction at `rva` refers to through the rel32 at rva + at, the instruction being len long.
uintptr_t rel_target(uintptr_t rva, int at, int len) {
  int32_t d;
  memcpy(&d, reinterpret_cast<const void*>(g_base + rva + at), 4);
  return uintptr_t(int64_t(rva) + len + d);
}

bool hdr_headless_modes_caller(const void* address) {
  using namespace anvil11::hdr;
  if (!g_base || reinterpret_cast<uintptr_t>(address) != g_base + kGaslightModeReturn) return false;
  const auto mode = g_base + kGaslightModeStart, output = g_base + kGaslightOutputStart;
  if (readable(mode, kGaslightModeSignature.size()) && readable(output, kGaslightOutputSignature.size()) &&
      gaslight_mode_caller(reinterpret_cast<uintptr_t>(address) - g_base,
                           {reinterpret_cast<const uint8_t*>(mode), kGaslightModeSignature.size()},
                           {reinterpret_cast<const uint8_t*>(output), kGaslightOutputSignature.size()})) return true;
  ACO_LOG("hdr: Syndicate headless startup mode list signature differed");
  return false;
}

// ACS enumerates active paths, then caches the preferred target dimensions in an output's
// desktop size. The two-pane Quiver carrier is one physical target, but the game projects
// into one optical view. Only the game's proved preferred-mode read needs the eye shape.
using QueryDisplay = LONG(WINAPI*)(UINT32, UINT32*, DISPLAYCONFIG_PATH_INFO*, UINT32*,
                                   DISPLAYCONFIG_MODE_INFO*, DISPLAYCONFIG_TOPOLOGY_ID*);
using DisplayInfo = LONG(WINAPI*)(DISPLAYCONFIG_DEVICE_INFO_HEADER*);
QueryDisplay g_query_display = nullptr;
DisplayInfo g_display_info = nullptr;
constexpr uintptr_t kQueryDisplayReturn = 0x1d4ebb1;
constexpr uintptr_t kPreferredTargetReturn = 0x1d4ed67;
static_assert(sizeof(DISPLAYCONFIG_PATH_INFO) == 72 && sizeof(DISPLAYCONFIG_MODE_INFO) == 64);
static_assert(sizeof(DISPLAYCONFIG_TARGET_PREFERRED_MODE) == 80 &&
              offsetof(DISPLAYCONFIG_TARGET_PREFERRED_MODE, width) == 20);

struct StreamTarget {
  LUID adapter{};
  UINT32 id = 0, width = 0, height = 0;
};
thread_local StreamTarget t_stream_target{};

bool same_adapter(LUID a, LUID b) {
  return a.HighPart == b.HighPart && a.LowPart == b.LowPart;
}

bool display_config_caller(uintptr_t site) {
  void* frames[16];
  const auto count = RtlCaptureStackBackTrace(0, 16, frames, nullptr);
  for (USHORT i = 0; i < count; ++i) {
    const uintptr_t addr = reinterpret_cast<uintptr_t>(frames[i]);
    // The game's two wrappers can return past the extra byte immediately after the call.
    if (addr == g_base + site || addr == g_base + site + 1) return true;
  }
  return false;
}

LONG WINAPI query_stream_display(UINT32 flags, UINT32* path_count, DISPLAYCONFIG_PATH_INFO* paths,
                                 UINT32* mode_count, DISPLAYCONFIG_MODE_INFO* modes,
                                 DISPLAYCONFIG_TOPOLOGY_ID* topology) {
  const LONG status = g_query_display(flags, path_count, paths, mode_count, modes, topology);
  if (flags != QDC_ONLY_ACTIVE_PATHS || !display_config_caller(kQueryDisplayReturn)) return status;
  t_stream_target = {};
  if (status != ERROR_SUCCESS || topology || !path_count || !mode_count || !paths || !modes ||
      *path_count != 1 || *mode_count != 2 || !anvil11::stereo_display::desktop_full_configured()) return status;
  const auto& path = paths[0];
  const auto& source = path.sourceInfo;
  const auto& target = path.targetInfo;
  if (!(path.flags & DISPLAYCONFIG_PATH_ACTIVE) || (path.flags & DISPLAYCONFIG_PATH_SUPPORT_VIRTUAL_MODE) ||
      !target.targetAvailable || source.modeInfoIdx >= *mode_count || target.modeInfoIdx >= *mode_count ||
      source.modeInfoIdx == target.modeInfoIdx) return status;
  const auto& source_mode = modes[source.modeInfoIdx];
  const auto& target_mode = modes[target.modeInfoIdx];
  if (source_mode.infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE ||
      target_mode.infoType != DISPLAYCONFIG_MODE_INFO_TYPE_TARGET ||
      source_mode.id != source.id || target_mode.id != target.id ||
      !same_adapter(source_mode.adapterId, source.adapterId) || !same_adapter(target_mode.adapterId, target.adapterId))
    return status;
  const auto& src = source_mode.sourceMode;
  const auto& signal = target_mode.targetMode.targetVideoSignalInfo.activeSize;
  if (signal.cx != src.width || signal.cy != src.height || !anvil11::sr::packed_stream_client(src.width, src.height))
    return status;
  t_stream_target = {target.adapterId, target.id, src.width, src.height};
  return status;
}

LONG WINAPI stream_display_info(DISPLAYCONFIG_DEVICE_INFO_HEADER* packet) {
  const LONG status = g_display_info(packet);
  if (status != ERROR_SUCCESS || !packet || packet->type != DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_PREFERRED_MODE ||
      packet->size != sizeof(DISPLAYCONFIG_TARGET_PREFERRED_MODE) || !display_config_caller(kPreferredTargetReturn))
    return status;
  const auto target = t_stream_target;
  t_stream_target = {};
  auto* preferred = reinterpret_cast<DISPLAYCONFIG_TARGET_PREFERRED_MODE*>(packet);
  if (!target.width || packet->id != target.id || !same_adapter(packet->adapterId, target.adapter) ||
      preferred->width != target.width || preferred->height != target.height ||
      !anvil11::stereo_display::desktop_full_configured() ||
      !anvil11::sr::packed_stream_client(target.width, target.height)) return status;
  preferred->width /= 2;
  ACO_LOG("game: Syndicate full-SBS preferred mode %ux%u -> %ux%u (target %u)",
          target.width, target.height, preferred->width, preferred->height, target.id);
  return status;
}

// ---- the settings object (AC.ini [Graphics]; field offsets from the game's AC.ini writer) ----
constexpr int kOutput = 0x14, kModeIndex = 0x18, kWindowMode = 0x28, kWidth = 0x2c, kHeight = 0x30, kRefresh = 0x34;
constexpr int kIniPath = 0xa2;  // the AC.ini path, UTF-16

struct Field {
  const wchar_t* key;     // Gaslight's ini ([graphics]) and AC.ini [Graphics]: the same names
  const char* name;
  int off;
  bool byte;
  int max;
};
// Checked in the AC.ini writer (RVA 0x1cbfc10): each value is read from the object right before its key.
constexpr Field kFields[] = {
    {L"EnvironmentQuality", "environment", 0x38, false, 4},
    {L"TextureQuality", "texture", 0x3c, false, 2},
    {L"ShadowQuality", "shadow", 0x40, false, 4},
    {L"ReflectionQuality", "reflection", 0x44, false, 2},
    {L"CharacterQuality", "character", 0x48, false, 2},
    {L"SSAO", "ssao", 0x54, false, 3},
    {L"AntiAliasingMode", "antialiasing", 0x60, false, 3},
    {L"Bloom", "bloom", 0xa0, true, 1},
    {L"Fog", "fog", 0x97, true, 1},
    {L"PostFX", "postfx", 0x9f, true, 1},
    {L"GlobalIllumination", "gi", 0xa1, true, 1},
    {L"VSync", "vsync", 0x94, true, 1},
    {L"WindowMode", "window_mode", kWindowMode, false, 2},
};
constexpr int kAA = 6, kWindow = 12;
constexpr int kNumFields = int(sizeof(kFields) / sizeof(kFields[0]));

struct Writer {
  uintptr_t rva;
  const char* bytes;
};
constexpr Writer kWriterChecks[] = {
    {0x1cbfd9e, "8b 4f 2c"}, {0x1cbfe03, "8b 4f 30"}, {0x1cbfe68, "8b 4f 34"}, {0x1cbfef1, "8b 4f 28"},
    {0x1cbff2c, "80 bf 94 00 00 00 00"}, {0x1cbff8e, "8b 4f 38"}, {0x1cbfff3, "8b 4f 3c"}, {0x1cc0058, "8b 4f 40"},
    {0x1cc00e5, "8b 4f 44"}, {0x1cc0122, "8b 4f 48"}, {0x1cc0187, "8b 4f 54"}, {0x1cc01e6, "80 bf a0 00 00 00 00"},
    {0x1cc021a, "8b 4f 60"}, {0x1cc0279, "80 bf 97 00 00 00 00"}, {0x1cc02a7, "80 bf 9f 00 00 00 00"},
    {0x1cc02d5, "80 bf a1 00 00 00 00"},
    {0x1cbfc6f, "48 8d 9f a2 00 00 00"},  // the AC.ini path the writer passes
};

uint8_t* g_settings = nullptr;   // the live object
uint8_t* g_committed = nullptr;  // the menus' copy of what was last applied
volatile uint8_t* g_flag_apply = nullptr;    // Settings::Apply wanted (the game's job runs it)
volatile uint8_t* g_flag_display = nullptr;  // the display mode changed (resolve and switch)
bool g_ok = false;

int get(const uint8_t* o, const Field& f) {
  if (f.byte) return o[f.off];
  int v;
  memcpy(&v, o + f.off, 4);
  return v;
}
void put(uint8_t* o, const Field& f, int v) {
  if (f.byte)
    o[f.off] = uint8_t(v);
  else
    memcpy(o + f.off, &v, 4);
}
int geti(int off) {
  int v;
  memcpy(&v, g_settings + off, 4);
  return v;
}
void puti(int off, int v) { memcpy(g_settings + off, &v, 4); }

bool check_settings() {
  // Settings getter: lea rax, [settings]; ret
  constexpr uintptr_t kGetter = 0x1cb65e0, kRequest = 0x1cc0620, kJob = 0x1cbc3d0, kApplyTail = 0x1ca7398,
                      kCommit = 0x1ca7230, kResolve = 0x1ca7aa0, kAppMsg = 0x1cbca84;
  if (!match(kGetter, "48 8d 05 ?? ?? ?? ?? c3")) return false;
  const uintptr_t settings = rel_target(kGetter, 3, 7);
  // RequestApply: mov byte [apply], 1; ret
  if (!match(kRequest, "c6 05 ?? ?? ?? ?? 01 c3")) return false;
  const uintptr_t apply = rel_target(kRequest, 2, 7);
  // The game's job: if (apply) { Settings::Apply(&settings); apply = 0; }
  if (!match(kJob, "48 83 ec 28 48 8b 09 48 8b 01 ff 50 50 80 3d ?? ?? ?? ?? 00 74 13 48 8d 0d ?? ?? ?? ?? e8 ?? ?? ?? ?? "
                   "c6 05 ?? ?? ?? ?? 00") ||
      rel_target(kJob + 13, 2, 7) != apply || rel_target(kJob + 22, 3, 7) != settings ||
      rel_target(kJob + 29, 1, 5) != 0x1ca7250 || rel_target(kJob + 34, 2, 7) != apply)
    return false;
  // Settings::Apply's end: if (display) PostMessage(window, WM_APP, &settings, 0)
  if (!match(kApplyTail, "80 3d ?? ?? ?? ?? 00 74 18 48 8b 8f 38 05 00 00 45 33 c9 4c 8b c3 ba 00 80 00 00")) return false;
  const uintptr_t display = rel_target(kApplyTail, 2, 7);
  // The committed copy: lea rdx, [settings]; lea rcx, [committed]; jmp copy
  if (!match(kCommit, "48 8d 15 ?? ?? ?? ?? 48 8d 0d ?? ?? ?? ?? e9") || rel_target(kCommit, 3, 7) != settings) return false;
  const uintptr_t committed = rel_target(kCommit + 7, 3, 7);
  // ResolveMode: the mode index at +0x18, -1 = pick it from the size and refresh rate
  if (!match(kResolve, "40 55 48 83 ec 30 8b 51 18 48 8b e9 83 fa ff 0f 85")) return false;
  // WM_APP handler: ChangeDisplayMode(renderer, mode index +0x18, window mode +0x28)
  if (!match(kAppMsg, "8b 51 14 48 8b cd 48 89 b4 24 80 00 00 00 e8 ?? ?? ?? ?? 44 8b 43 28 8b 53 18 48 8b cd e8"))
    return false;
  for (const auto& w : kWriterChecks)
    if (!match(w.rva, w.bytes)) {
      ACO_LOG("game: AC.ini writer at 0x%llx differs", (unsigned long long)w.rva);
      return false;
    }
  if (!readable(g_base + settings, 0x100) || !readable(g_base + committed, 0x100)) return false;
  g_settings = reinterpret_cast<uint8_t*>(g_base + settings);
  g_committed = reinterpret_cast<uint8_t*>(g_base + committed);
  g_flag_apply = reinterpret_cast<volatile uint8_t*>(g_base + apply);
  g_flag_display = reinterpret_cast<volatile uint8_t*>(g_base + display);
  ACO_LOG("game: settings object at RVA 0x%llx (committed copy 0x%llx), apply flags 0x%llx and 0x%llx",
          (unsigned long long)settings, (unsigned long long)committed, (unsigned long long)apply,
          (unsigned long long)display);
  return true;
}

std::wstring ac_ini() {
  const wchar_t* p = reinterpret_cast<const wchar_t*>(g_settings + kIniPath);
  std::wstring s;
  for (int i = 0; i < 260 && p[i]; ++i) s += p[i];
  if (s.size() < 6 || _wcsicmp(s.c_str() + s.size() - 6, L"AC.ini") != 0) return {};
  return s;
}

// ---- options ([graphics] in gaslight.ini) ----
struct Want {
  bool set = false;  // false: "game" (the game's setting)
  int value = 0;
};
Want g_last[kNumFields];       // the options as last applied
bool g_first = true;
unsigned g_seen_gen = ~0u;
bool g_last_disable_aa = false;
int g_saved_aa = -1;           // the game's AA before Gaslight switched it off for DLSS
uint64_t g_ini_check = 0;
std::mutex g_mu;
std::string g_status = "{}";
uint64_t g_applied = 0;
std::string g_last_change;

Want read_want(const Field& f) {
  std::string v = anvil11::ini_read(L"graphics", std::wstring(f.name, f.name + strlen(f.name)).c_str(), "game");
  Want w;
  if (v.empty() || v == "game") return w;
  char* end = nullptr;
  long n = strtol(v.c_str(), &end, 10);
  if (end == v.c_str() || n < 0 || n > f.max) {
    ACO_LOG("game: [graphics] %s=%s is not 0..%d or game: ignored", f.name, v.c_str(), f.max);
    return w;
  }
  w.set = true;
  w.value = int(n);
  return w;
}

void write_ini(const std::wstring& ini, const Field& f, int v) {
  if (ini.empty()) return;
  wchar_t buf[16];
  swprintf(buf, 16, L"%d", v);
  WritePrivateProfileStringW(L"Graphics", f.key, buf, ini.c_str());
}

void present_impl(uint64_t frame, bool disable_native_aa) {
  // The game has read AC.ini and picked its mode (index set), and nothing of its own is pending.
  if (frame < 120 || geti(kModeIndex) < 0 || *g_flag_apply || *g_flag_display) return;
  // While the game's AA is off for DLSS, AC.ini keeps the person's choice: the game rewrites the file
  // from its settings object when its menus apply something, and that object has AA off.
  if (disable_native_aa && g_saved_aa > 0 && frame >= g_ini_check && get(g_settings, kFields[kAA]) == 0) {
    g_ini_check = frame + 300;
    const std::wstring ini = ac_ini();
    if (!ini.empty() && int(GetPrivateProfileIntW(L"Graphics", kFields[kAA].key, -1, ini.c_str())) != g_saved_aa) {
      write_ini(ini, kFields[kAA], g_saved_aa);
      ACO_LOG("game: restored AC.ini AntiAliasingMode=%d during temporary AA override", g_saved_aa);
    }
  }
  const unsigned gen = anvil11::config_generation();
  if (gen == g_seen_gen && disable_native_aa == g_last_disable_aa) return;
  g_seen_gen = gen;
  g_last_disable_aa = disable_native_aa;
  const std::wstring ini = ac_ini();
  std::string changes, opts;
  bool any = false, display = false;
  for (int i = 0; i < kNumFields; ++i) {
    const Field& f = kFields[i];
    Want w = read_want(f);
    const bool changed = g_first ? w.set : (w.set != g_last[i].set || w.value != g_last[i].value);
    g_last[i] = w;
    if (changed) opts += std::string(" ") + f.name + "=" + (w.set ? std::to_string(w.value) : "game");
    if (!changed || !w.set) continue;
    const int cur = get(g_settings, f);
    // A temporary override can already hold the requested value in memory while the file differs.
    if (cur == w.value && !(i == kAA && g_saved_aa > 0)) continue;
    put(g_settings, f, w.value);
    put(g_committed, f, w.value);
    write_ini(ini, f, w.value);
    if (i == kWindow) display = true;
    if (i == kAA) g_saved_aa = -1;
    any = true;
    changes += std::string(changes.empty() ? "" : ", ") + f.name + " " + std::to_string(cur) + " -> " +
               std::to_string(w.value);
  }
  // DLSS and native stereo both require the game's AA to be off. Preserve its saved setting.
  const Field& aa = kFields[kAA];
  const int cur_aa = get(g_settings, aa);
  if (disable_native_aa && cur_aa != 0) {
    g_saved_aa = cur_aa;
    put(g_settings, aa, 0);
    put(g_committed, aa, 0);
    any = true;
    changes += std::string(changes.empty() ? "" : ", ") + "antialiasing " + std::to_string(cur_aa) + " -> 0 (renderer)";
  } else if (!disable_native_aa && g_saved_aa > 0 && cur_aa == 0) {
    put(g_settings, aa, g_saved_aa);
    put(g_committed, aa, g_saved_aa);
    any = true;
    changes += std::string(changes.empty() ? "" : ", ") + "antialiasing 0 -> " + std::to_string(g_saved_aa) +
               " (restored)";
  }
  if (!disable_native_aa && g_saved_aa > 0) {
    // A settings-menu Apply may have saved the temporary zero shortly before the override ended.
    write_ini(ini, aa, get(g_settings, aa));
    g_saved_aa = -1;
  }
  g_first = false;
  if (!opts.empty()) ACO_LOG("config: [graphics]%s", opts.c_str());
  if (!any) return;
  if (display) {
    puti(kModeIndex, -1);  // resolved again from the size, refresh rate and window mode
    *g_flag_display = 1;
  }
  std::atomic_thread_fence(std::memory_order_release);
  *g_flag_apply = 1;
  ++g_applied;
  g_last_change = changes;
  ACO_LOG("game: graphics options applied through the game's own path: %s%s", changes.c_str(),
          display ? " (display mode re-applied)" : "");
}

// ---- GameHooks ----
bool init() {
  g_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  gaslight_cloth::init(g_base);
  anvil11_camera::init(g_base, {0x6e782d0, 0x5dcd1eaa0, 0x1a4db30, {0x4c, 0x8b, 0xdc, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xec, 0x68, 0x80, 0x7a, 0x10, 0x00, 0x4c}});
  g_ok = check_settings();
  if (!g_ok) {
    ACO_LOG("game: ACS.exe's settings code differs from the build Gaslight knows: live render scale and "
            "graphics options off, the render scale applies at the next start");
    return false;
  }
  return true;
}

bool request_mode(unsigned w, unsigned h, unsigned refresh) {
  if (!g_ok || *g_flag_display || *g_flag_apply) return false;
  puti(kWidth, int(w));
  puti(kHeight, int(h));
  if (refresh) puti(kRefresh, int(refresh));
  puti(kModeIndex, -1);
  *g_flag_display = 1;
  std::atomic_thread_fence(std::memory_order_release);
  *g_flag_apply = 1;
  ACO_LOG("game: display mode %ux%u @%d requested through the game's apply path (window mode %d)", w, h, geti(kRefresh),
          geti(kWindowMode));
  return true;
}

void present(uint64_t frame, bool disable_native_aa) {
  gaslight_cloth::present();
  anvil11_camera::present();
  if (!g_ok) return;
  std::lock_guard lk(g_mu);
  present_impl(frame, disable_native_aa);
}

const char* status() {
  std::lock_guard lk(g_mu);
  if (!g_ok) return "{\"ok\":false}";
  std::string s = "{\"ok\":true,\"applied\":" + std::to_string(g_applied) + ",\"pending\":[" + std::to_string(*g_flag_apply) + "," +
                  std::to_string(*g_flag_display) + "],\"mode\":[" + std::to_string(geti(kOutput)) + "," +
                  std::to_string(geti(kModeIndex)) + "," + std::to_string(geti(kWidth)) + "," +
                  std::to_string(geti(kHeight)) + "," + std::to_string(geti(kRefresh)) + "],\"saved_aa\":" +
                  std::to_string(g_saved_aa) + ",\"graphics\":{";
  for (int i = 0; i < kNumFields; ++i)
    s += std::string(i ? "," : "") + "\"" + kFields[i].name + "\":" + std::to_string(get(g_settings, kFields[i]));
  s += "},\"last\":\"" + g_last_change + "\"}";
  g_status = s;
  return g_status.c_str();
}

}  // namespace

void install_stream_display_config() {
  if (!aco::display_hint_sbs()) return;
  static std::once_flag once;
  std::call_once(once, [] {
    // Actual ACS batches and their target-preferred consumer, captured in r125.
    if (!g_base || !match(0x1d4eb96, "b9 02 00 00 00 4c 89 74 24 28 48 89 b5 60 02 00 00 48 89 74 24 20 e8 d1 3f 07 06 41") ||
        !match(0x1d4ed55, "48 8d 4c 24 70 0f 11 74 24 70 89 7d 80 e8 83 fd 15 06 6e 49 8b fe") ||
        !match(0x1d4edcb, "8b 45 84 45 0f b7 5f 66 0f 57 ff 0f 57 f6 45 33 c9 f3 48 0f 2a f8 8b 45 88")) {
      ACO_LOG("game: Syndicate full-SBS preferred mode hook skipped (native call signatures)");
      return;
    }
    HMODULE user = GetModuleHandleW(L"user32.dll");
    const bool query = aco::iat_hook(user, "win32u.dll", "NtUserQueryDisplayConfig",
                                     reinterpret_cast<void*>(query_stream_display), reinterpret_cast<void**>(&g_query_display));
    const bool info = query && aco::iat_hook(user, "win32u.dll", "NtUserDisplayConfigGetDeviceInfo",
                                             reinterpret_cast<void*>(stream_display_info), reinterpret_cast<void**>(&g_display_info));
    ACO_LOG("game: Syndicate full-SBS preferred mode hooks query=%d target=%d", int(query), int(info));
  });
}

bool native_aa_off() {
  std::lock_guard lk(g_mu);
  return g_settings && g_flag_apply && !*g_flag_apply && get(g_settings, kFields[kAA]) == 0;
}
extern const anvil11::GameHooks kHooks;
const anvil11::GameHooks kHooks = {
    .init = init,
    .request_mode = request_mode,
    .present = present,
    .status = status,
    .native_aa_off = native_aa_off,
    .native_startup = nullptr,
    .startup_borderless = [] {
      return g_ok && !*g_flag_display && !*g_flag_apply && geti(kWindowMode) == 1;
    },
    .hdr_headless_modes_caller = hdr_headless_modes_caller,
    .hdr_game_mode_matches = [](unsigned w, unsigned h, unsigned hz) {
      std::lock_guard lk(g_mu);
      return g_ok && g_settings && geti(kWidth) == int(w) && geti(kHeight) == int(h) &&
             geti(kRefresh) == int(hz) && geti(kWindowMode) == 1 && get(g_settings, kFields[kAA]) == 0;
    },
};
}  // namespace gaslight_game

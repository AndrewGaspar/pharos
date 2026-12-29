// Unity's own display and graphics settings (docs/LUMIERE.md, "The game's settings code").
//
// ACU.exe (the Ubisoft Connect build the lab runs) is packed; its code was read from a lab
// process's memory (run r34). The settings live in three copies of one 0x890-byte object, all with
// the ACU.ini [Graphics] fields at the same offsets: the current settings, the copy the game applies
// (its menus edit it) and the committed copy the Display page reverts to. A job of the game's own,
// once a frame, applies the second copy when its byte +0x84 is set: Settings::Apply loads the
// quality preset the object names (+0x24, 5 = custom) over its fields, hands the object to the
// renderer, resolves the display mode from DisplayWidth/Height/RefreshRate when the mode index is
// -1, and posts WM_APP to the game's window, whose handler switches the mode. Lumière writes the
// fields (with the values the game's own setters derive from them, and the preset that matches)
// into the three copies and sets the byte; it never calls into the game.
//
// Every address is an RVA of this build; each is checked against the code's bytes first, and a
// mismatch turns the feature off with a log line.
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "core/log.h"
#include "ports/anvil11_camera.h"
#include "ports/anvil11_config.h"
#include "ports/anvil11_profile.h"
#include "ports/anvil11_sr.h"

namespace lumiere {
void lab_present();  // lumiere_lab.cpp
}

namespace lumiere_game {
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

// ---- the settings object (ACU.ini [Graphics]; field offsets from the game's ACU.ini writer) ----
constexpr size_t kSize = 0x890;
constexpr int kPreset = 0x24, kModeIndex = 0x18, kWindowMode = 0x20, kWidth = 0x40, kHeight = 0x44, kRefresh = 0x48;
constexpr int kApply = 0x84;    // in the applied copy: Settings::Apply wanted (the game's job runs it)
constexpr int kIniPath = 0x86;  // the ACU.ini path, UTF-16

struct Field {
  const wchar_t* key;  // ACU.ini [Graphics]
  const char* name;    // Lumière's ini ([graphics])
  int off;
  bool byte;
  int max;
};
// Checked in the ACU.ini writer (RVA 0x217ba90): each value is read from the object right before its key.
constexpr Field kFields[] = {
    {L"EnvironmentQuality", "environment", 0x70, false, 4},
    {L"TextureQuality", "texture", 0x74, false, 2},
    {L"ShadowQuality", "shadow", 0x78, false, 2},
    {L"SSAO", "ssao", 0x38, false, 2},
    {L"AntiAliasingMode", "antialiasing", 0x3c, false, 5},
    {L"Bloom", "bloom", 0x7e, true, 1},
    {L"Tessellation", "tessellation", 0x7f, true, 1},
    {L"VSync", "vsync", 0x7c, true, 1},
    {L"Stretching", "stretching", 0x7d, true, 1},
    {L"WindowMode", "window_mode", kWindowMode, false, 2},
};
constexpr int kEnv = 0, kShadow = 2, kAA = 4;
constexpr int kNumFields = int(sizeof(kFields) / sizeof(kFields[0]));

struct Check {
  uintptr_t rva;
  const char* bytes;
};
constexpr Check kChecks[] = {
    // the ACU.ini writer: the field it reads before each key
    {0x217bbb9, "8b 4f 40"}, {0x217bc1e, "8b 4f 44"}, {0x217bc83, "8b 4f 48"}, {0x217bce8, "8b 4f 20"},
    {0x217bd47, "80 7f 7c 00"}, {0x217bd72, "80 7f 7d 00"}, {0x217bda3, "8b 4f 70"}, {0x217be08, "8b 4f 74"},
    {0x217be6d, "8b 4f 78"}, {0x217befa, "8b 4f 38"}, {0x217bf31, "80 7f 7e 00"}, {0x217bf62, "8b 4f 3c"},
    {0x217bfc1, "80 7f 7f 00"}, {0x217baef, "48 8d 9f 86 00 00 00"},
    // the preset matcher: preset i matches when environment, SSAO, AA, bloom, shadow and texture equal its fields
    {0x2170310, "40 53 48 83 ec 20 44 8b 59 70"},
    {0x2170350, "4d 63 11 49 8b c2 48 69 c0 90 08 00 00 48 03 c3 44 3b 58 70 75 29 8b 48 38 39 4a 38 75 21 8b 48 3c "
                "39 4a 3c 75 19 0f b6 48 7e 38 4a 7e 75 10 8b 48 78 39 4a 78 75 08 8b 48 74 39 4a 74 74 18"},
    {0x2170396, "41 83 f8 05 72 b4 b8 05 00 00 00"},
    // the environment setter: +0x60, +0x64 and the byte +0x81 for each level (0..4)
    {0x217d8c0, "40 53 48 83 ec 20 33 c0 85 d2 48 8b d9 0f 44 d0 b8 04 00 00 00 3b d0 0f 43 d0 89 51 70"},
    {0x217d8e5, "c6 81 81 00 00 00 01"},
    {0x217d8f4, "c7 41 60 32 00 00 00 c7 41 64 46 00 00 00"},
    {0x217d910, "c7 41 60 2d 00 00 00 c7 41 64 41 00 00 00"},
    {0x217d92c, "c7 41 60 28 00 00 00 c7 41 64 3c 00 00 00"},
    {0x217d948, "c7 41 60 23 00 00 00 c7 41 64 37 00 00 00"},
    {0x217d958, "c7 41 60 1e 00 00 00 c7 41 64 32 00 00 00 c6 81 81 00 00 00 00"},
    // the shadow setter: +0x68, +0x6c and the float +0x50 for each level (0..2)
    {0x217e950, "40 53 48 83 ec 20 33 c0 85 d2 48 8b d9 0f 44 d0 b8 02 00 00 00 3b d0 0f 43 d0 89 51 78"},
    {0x217e979, "c7 41 68 15 00 00 00 c7 41 6c 28 00 00 00 c7 41 50 00 00 00 40"},
    {0x217e99c, "c7 41 68 0f 00 00 00 c7 41 6c 1e 00 00 00 c7 41 50 00 00 80 3f"},
    {0x217e9bf, "c7 41 68 09 00 00 00 c7 41 6c 14 00 00 00 c7 41 50 00 00 00 3f"},
    // Settings::Apply (0x215adb0): the preset loader skips 5 (custom); the mode resolves from the size
    // when the index is -1; then PostMessage(window, WM_APP, &settings, 0)
    {0x215af71, "8b 53 24 48 8b cb e8"},
    {0x215b0b0, "83 fa 05 0f 84"},
    {0x215b07c, "48 8b 44 24 40 45 33 c9 48 8b 88 f0 06 00 00 4c 8b c3 ba 00 80 00 00"},
    {0x216c830, "48 89 5c 24 18 57 48 83 ec 30 0f b7 05 ?? ?? ?? ?? 48 8b f9 8b 49 14 3b c8"},
    {0x216c885, "8b 4f 18 0f b7 43 0a 3b c8"},
    // WM_APP handler: ChangeDisplayMode(renderer, ResolveMode(settings), window mode +0x20)
    {0x2178f80, "81 fa 00 80 00 00 0f 85 ?? ?? ?? ?? 57 48 83 ec 20 48 89 5c 24 30 48 8b 1d ?? ?? ?? ?? 48 8b f9 e8 "
                "?? ?? ?? ?? 44 8b 47 20"},
};

uint8_t* g_settings = nullptr;   // the current settings
uint8_t* g_applied = nullptr;    // the copy the job applies (the menus edit it)
uint8_t* g_committed = nullptr;  // the Display page's copy of what was last kept
const uint8_t* g_presets = nullptr;  // five objects: low .. ultra
bool g_ok = false;

uint8_t* copies(int i) { return i == 0 ? g_settings : i == 1 ? g_applied : g_committed; }

bool check_settings() {
  constexpr uintptr_t kGetter = 0x216b8e0, kGetApplied = 0x216e710, kJob = 0x21dc830, kCommit = 0x217c030,
                      kApplyFn = 0x215adb0, kPresetLea = 0x2170348;
  for (const auto& c : kChecks)
    if (!match(c.rva, c.bytes)) {
      ACO_LOG("game: ACU.exe's settings code at 0x%llx differs", (unsigned long long)c.rva);
      return false;
    }
  // Settings getters: lea rax, [object]; ret
  if (!match(kGetter, "48 8d 05 ?? ?? ?? ?? c3") || !match(kGetApplied, "48 8d 05 ?? ?? ?? ?? c3")) return false;
  const uintptr_t settings = rel_target(kGetter, 3, 7), applied = rel_target(kGetApplied, 3, 7);
  // The game's job: if (applied.+0x84) { Settings::Apply(&applied); applied.+0x84 = 0; }
  if (!match(kJob, "48 83 ec 28 e8 ?? ?? ?? ?? e8 ?? ?? ?? ?? 80 b8 84 00 00 00 00 74 19 e8 ?? ?? ?? ?? 48 8b c8 e8 "
                   "?? ?? ?? ?? e8 ?? ?? ?? ?? c6 80 84 00 00 00 00") ||
      rel_target(kJob + 9, 1, 5) != kGetApplied || rel_target(kJob + 23, 1, 5) != kGetApplied ||
      rel_target(kJob + 31, 1, 5) != kApplyFn || rel_target(kJob + 36, 1, 5) != kGetApplied)
    return false;
  if (rel_target(0x215af77, 1, 5) != 0x215b0b0) return false;
  // The committed copy: lea rdx, [settings]; lea rcx, [committed]; jmp copy
  if (!match(kCommit, "48 8d 15 ?? ?? ?? ?? 48 8d 0d ?? ?? ?? ?? e9") || rel_target(kCommit, 3, 7) != settings)
    return false;
  const uintptr_t committed = rel_target(kCommit + 7, 3, 7);
  if (!match(kPresetLea, "48 8d 1d")) return false;
  const uintptr_t presets = rel_target(kPresetLea, 3, 7);
  if (!readable(g_base + settings, kSize) || !readable(g_base + applied, kSize) ||
      !readable(g_base + committed, kSize) || !readable(g_base + presets, 5 * kSize))
    return false;
  g_settings = reinterpret_cast<uint8_t*>(g_base + settings);
  g_applied = reinterpret_cast<uint8_t*>(g_base + applied);
  g_committed = reinterpret_cast<uint8_t*>(g_base + committed);
  g_presets = reinterpret_cast<const uint8_t*>(g_base + presets);
  ACO_LOG("game: settings object at RVA 0x%llx (applied copy 0x%llx, committed 0x%llx, presets 0x%llx)",
          (unsigned long long)settings, (unsigned long long)applied, (unsigned long long)committed,
          (unsigned long long)presets);
  return true;
}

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
int geti(const uint8_t* o, int off) {
  int v;
  memcpy(&v, o + off, 4);
  return v;
}
void puti(uint8_t* o, int off, int v) { memcpy(o + off, &v, 4); }

// What the game's setters derive from a value (checked above), then the preset the fields match.
void derive(uint8_t* o, int field) {
  if (field == kEnv) {
    static constexpr int a[] = {0x1e, 0x23, 0x28, 0x2d, 0x32}, b[] = {0x32, 0x37, 0x3c, 0x41, 0x46};
    const int e = std::min(std::max(geti(o, 0x70), 0), 4);
    puti(o, 0x60, a[e]);
    puti(o, 0x64, b[e]);
    o[0x81] = e >= 2;
  } else if (field == kShadow) {
    static constexpr int a[] = {9, 0xf, 0x15}, b[] = {0x14, 0x1e, 0x28};
    static constexpr float c[] = {0.5f, 1.0f, 2.0f};
    const int s = std::min(std::max(geti(o, 0x78), 0), 2);
    puti(o, 0x68, a[s]);
    puti(o, 0x6c, b[s]);
    memcpy(o + 0x50, &c[s], 4);
  }
}
int preset_of(const uint8_t* o) {
  for (int i = 0; i < 5; ++i) {
    const uint8_t* p = g_presets + i * kSize;
    if (geti(o, 0x70) == geti(p, 0x70) && geti(o, 0x38) == geti(p, 0x38) && geti(o, 0x3c) == geti(p, 0x3c) &&
        o[0x7e] == p[0x7e] && geti(o, 0x78) == geti(p, 0x78) && geti(o, 0x74) == geti(p, 0x74))
      return i;
  }
  return 5;
}
void set_field(int i, int v) {
  for (int c = 0; c < 3; ++c) {
    uint8_t* o = copies(c);
    put(o, kFields[i], v);
    derive(o, i);
    puti(o, kPreset, preset_of(o));
  }
}

std::wstring acu_ini() {
  const wchar_t* p = reinterpret_cast<const wchar_t*>(g_settings + kIniPath);
  std::wstring s;
  for (int i = 0; i < 260 && p[i]; ++i) s += p[i];
  if (s.size() < 7 || _wcsicmp(s.c_str() + s.size() - 7, L"ACU.ini") != 0) return {};
  return s;
}

// ---- options ([graphics] in lumiere.ini) ----
struct Want {
  bool set = false;  // false: "game" (the game's setting)
  int value = 0;
};
Want g_last[kNumFields];  // the options as last applied
bool g_first = true;
unsigned g_seen_gen = ~0u;
bool g_last_disable_aa = false;
int g_saved_aa = -1;  // the game's AA before Lumière switched it off for DLSS
uint64_t g_ini_check = 0;
std::mutex g_mu;
std::string g_status = "{}";
uint64_t g_count = 0;
std::string g_last_change;

bool busy() { return g_applied[kApply] != 0; }
std::atomic<bool> g_mode_sync{false};  // a mode request is applied: copy the mode the game resolved to the current settings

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

// ---- the frame's shape (docs/LUMIERE.md, "Display shapes"; static from dump r46, live r50) ----
// The renderer (a global, RVA 0x523e648 in this build) points at its config at +0x50; the config's
// int +0xc0 is the frame fit the game gives every view (0x2226e80 copies it into the view, 0x21f69c0
// computes the view's rectangle from it): 2 = a 16:9 rectangle inside the back buffer (on 16:10 a
// letterbox, stretched by the final copy when Stretching=1; on shapes between 16:9 and 2.3 a
// pillarbox), 1/3 = 4:3, 0 = the whole back buffer. The game sets 2. [display] view = extend writes
// 0, so the scene (and the HUD's layout) fill the display: the game's projection keeps its vertical
// field of view, which makes wider shapes Hor+, and the SR engine widens narrower ones (Vert+,
// sr::set_vert_plus) so they keep 16:9's horizontal one. view = game: the game's own value.
constexpr uintptr_t kWmApp = 0x2178f80, kViewSync = 0x2226e70, kFinalFit = 0x22edd0e, kFitFn = 0x21f69c0;
uintptr_t g_renderer_rva = 0;
bool g_view_ok = false;
bool g_extend = false;
int g_fit_game = -1;  // the game's own value, once seen
uintptr_t g_cfg = 0;  // the renderer's config, once readable

bool check_view() {
  if (!match(kWmApp + 22, "48 8b 1d") ||
      !match(kViewSync, "48 8b 81 20 04 00 00 48 85 c0 74 ?? 48 8b 48 50 8b 81 c0 00 00 00 39 87 44 02 00 00") ||
      !match(kFinalFit, "48 8b 46 50 f3 0f 11 45 c8 f3 0f 11 4d cc 44 8b 88 c0 00 00 00 e8") ||
      rel_target(kFinalFit + 21, 1, 5) != kFitFn ||
      !match(kFitFn, "48 83 ec 28 41 83 f9 04 0f 84 ?? ?? ?? ?? 48 8b 81 20 04 00 00"))
    return false;
  g_renderer_rva = rel_target(kWmApp + 22, 3, 7);
  return readable(g_base + g_renderer_rva, 8);
}

void view_frame() {
  if (!g_view_ok) return;
  const uintptr_t renderer = *reinterpret_cast<const uintptr_t*>(g_base + g_renderer_rva);
  if (!renderer) return;
  if (!g_cfg) {
    if (!readable(renderer + 0x50, 8)) return;
    const uintptr_t cfg = *reinterpret_cast<const uintptr_t*>(renderer + 0x50);
    if (!cfg || !readable(cfg + 0xc0, 4)) return;
    g_cfg = cfg;
  } else if (*reinterpret_cast<const uintptr_t*>(renderer + 0x50) != g_cfg) {
    g_cfg = 0;
    return;
  }
  auto* fit = reinterpret_cast<volatile int32_t*>(g_cfg + 0xc0);
  const int cur = *fit;
  if (cur < 0 || cur > 4) return;  // not the field this build has
  if (g_extend) {
    if (cur == 0) return;
    g_fit_game = cur;
    *fit = 0;
    ACO_LOG("game: frame fit %d -> 0 (the whole display: [display] view=extend)", cur);
  } else if (g_fit_game > 0 && cur == 0) {
    *fit = g_fit_game;
    ACO_LOG("game: frame fit 0 -> %d (the game's: [display] view=game)", g_fit_game);
  }
}

// In borderless mode Unity draws its scene at the current settings' width and height, not at its
// back buffer's size (0x22f1250, static). After a request of ours those come from the mode list it
// read at startup, or are the desktop's when size and refresh rate aren't in it, so the scene kept
// its old size and DLSS stopped (live r164-r167). They follow the back buffer from our first request
// on. ACU.ini keeps the person's resolution: the game writes its settings there on every apply.
struct FollowBuffer {
  bool on = false;
  int ini_w = 0, ini_h = 0;    // the person's, read before our first request
  int w = 0, h = 0;            // what we wrote to the settings last
  uint64_t check = 0;
} g_follow;

int ini_size(const wchar_t* key) {
  const std::wstring ini = acu_ini();
  return ini.empty() ? 0 : int(GetPrivateProfileIntW(L"Graphics", key, 0, ini.c_str()));
}

void follow_buffer(uint64_t frame) {
  unsigned w = 0, h = 0;
  if (!g_follow.on || geti(g_settings, kWindowMode) != 1 || !anvil11::sr::game_buffer_size(&w, &h) || !w || !h) return;
  if (geti(g_settings, kWidth) != int(w) || geti(g_settings, kHeight) != int(h)) {
    ACO_LOG("game: borderless scene size %dx%d -> %ux%u (the back buffer's)", geti(g_settings, kWidth),
            geti(g_settings, kHeight), w, h);
    puti(g_settings, kWidth, int(w));
    puti(g_settings, kHeight, int(h));
    g_follow.w = int(w);
    g_follow.h = int(h);
    g_follow.check = frame + 60;
  }
  if (frame < g_follow.check || g_follow.ini_w <= 0 || g_follow.ini_h <= 0) return;
  g_follow.check = frame + 300;
  const int iw = ini_size(L"DisplayWidth"), ih = ini_size(L"DisplayHeight");
  if (iw != g_follow.w || ih != g_follow.h || (iw == g_follow.ini_w && ih == g_follow.ini_h)) return;
  const std::wstring ini = acu_ini();
  WritePrivateProfileStringW(L"Graphics", L"DisplayWidth", std::to_wstring(g_follow.ini_w).c_str(), ini.c_str());
  WritePrivateProfileStringW(L"Graphics", L"DisplayHeight", std::to_wstring(g_follow.ini_h).c_str(), ini.c_str());
  ACO_LOG("game: ACU.ini keeps DisplayWidth/Height %dx%d (the game had saved %dx%d)", g_follow.ini_w, g_follow.ini_h,
          iw, ih);
}

void present_impl(uint64_t frame, bool disable_native_aa) {
  // The game has read ACU.ini and applied its mode, and nothing of its own is pending.
  if (frame < 120 || busy()) return;
  if (g_mode_sync) {  // as the menus' Apply copies the applied copy to the current settings
    g_mode_sync = false;
    for (int off : {0x14, kModeIndex, 0x1c, kWidth, kHeight, kRefresh}) puti(g_settings, off, geti(g_applied, off));
  }
  follow_buffer(frame);
  if (geti(g_settings, kModeIndex) < 0) return;
  // While the game's AA is off for DLSS, ACU.ini keeps the person's choice: the game rewrites the
  // file from its settings object when its menus apply something, and that object has AA off.
  if (disable_native_aa && g_saved_aa > 0 && frame >= g_ini_check && get(g_settings, kFields[kAA]) == 0) {
    g_ini_check = frame + 300;
    const std::wstring ini = acu_ini();
    if (!ini.empty() && int(GetPrivateProfileIntW(L"Graphics", kFields[kAA].key, -1, ini.c_str())) != g_saved_aa) {
      write_ini(ini, kFields[kAA], g_saved_aa);
      ACO_LOG("game: restored ACU.ini AntiAliasingMode=%d during temporary AA override", g_saved_aa);
    }
  }
  const unsigned gen = anvil11::config_generation();
  if (gen == g_seen_gen && disable_native_aa == g_last_disable_aa) return;
  g_seen_gen = gen;
  g_last_disable_aa = disable_native_aa;
  const std::wstring ini = acu_ini();
  std::string changes, opts;
  bool any = false;
  for (int i = 0; i < kNumFields; ++i) {
    const Field& f = kFields[i];
    Want w = read_want(f);
    const bool changed = g_first ? w.set : (w.set != g_last[i].set || w.value != g_last[i].value);
    g_last[i] = w;
    if (changed) opts += std::string(" ") + f.name + "=" + (w.set ? std::to_string(w.value) : "game");
    if (!changed || !w.set) continue;
    const int cur = get(g_settings, f);
    // A temporary override can already hold the requested value in memory while the file differs.
    if (cur == w.value && get(g_applied, f) == w.value && !(i == kAA && g_saved_aa > 0)) continue;
    set_field(i, w.value);
    write_ini(ini, f, w.value);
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
    set_field(kAA, 0);
    any = true;
    changes += std::string(changes.empty() ? "" : ", ") + "antialiasing " + std::to_string(cur_aa) + " -> 0 (renderer)";
  } else if (!disable_native_aa && g_saved_aa > 0 && cur_aa == 0) {
    set_field(kAA, g_saved_aa);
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
  std::atomic_thread_fence(std::memory_order_release);
  g_applied[kApply] = 1;
  ++g_count;
  g_last_change = changes;
  ACO_LOG("game: graphics options applied through the game's own path: %s (preset %d)", changes.c_str(),
          geti(g_applied, kPreset));
}

// ---- GameHooks ----
bool init() {
  g_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  anvil11_camera::init(g_base, {0x4ef6160, 0x4dcd1eaa0, 0x1f63d10, {0x4c, 0x8b, 0xdc, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xec, 0x68, 0x80, 0x7a, 0x10, 0x00, 0x4c}});
  g_ok = check_settings();
  if (!g_ok) {
    ACO_LOG("game: ACU.exe's settings code differs from the build Lumière knows: live render scale and "
            "graphics options off, the render scale applies at the next start");
    return false;
  }
  g_view_ok = check_view();
  if (!g_view_ok)
    ACO_LOG("game: ACU.exe's frame fit code differs from the build Lumière knows: [display] view off (the game's "
            "16:9 frame)");
  else
    ACO_LOG("game: renderer at RVA 0x%llx", (unsigned long long)g_renderer_rva);
  return true;
}

bool request_mode(unsigned w, unsigned h, unsigned refresh) {
  if (!g_ok || busy()) return false;
  if (!g_follow.on) {
    g_follow.ini_w = ini_size(L"DisplayWidth");
    g_follow.ini_h = ini_size(L"DisplayHeight");
    g_follow.on = true;
  }
  puti(g_applied, kWidth, int(w));
  puti(g_applied, kHeight, int(h));
  if (refresh) puti(g_applied, kRefresh, int(refresh));
  puti(g_applied, kModeIndex, -1);  // Settings::Apply resolves it from the size and refresh rate
  g_mode_sync = true;                // then the current settings take the mode it found (present)
  std::atomic_thread_fence(std::memory_order_release);
  g_applied[kApply] = 1;
  ACO_LOG("game: display mode %ux%u @%d requested through the game's apply path (window mode %d)", w, h,
          geti(g_applied, kRefresh), geti(g_applied, kWindowMode));
  return true;
}

void present(uint64_t frame, bool disable_native_aa) {
  anvil11_camera::present();
  if (!g_ok) return;
  std::lock_guard lk(g_mu);
  static unsigned view_gen = ~0u;
  if (const unsigned gen = anvil11::config_generation(); gen != view_gen) {
    const bool extend = anvil11::ini_read(L"display", L"view", "extend") != "game";
    if (extend != g_extend || view_gen == ~0u) ACO_LOG("config: [display] view=%s", extend ? "extend" : "game");
    view_gen = gen;
    g_extend = extend;
    anvil11::sr::set_vert_plus(extend && g_view_ok ? 16.0f / 9.0f : 0.0f);
  }
  view_frame();
  present_impl(frame, disable_native_aa);
  lumiere::lab_present();
}

const char* status() {
  std::lock_guard lk(g_mu);
  if (!g_ok) return "{\"ok\":false}";
  std::string s = "{\"ok\":true,\"applied\":" + std::to_string(g_count) + ",\"pending\":" +
                  std::to_string(g_applied[kApply]) + ",\"mode\":[";
  for (int c = 0; c < 2; ++c) {
    const uint8_t* o = copies(c);
    s += std::string(c ? "," : "") + "[" + std::to_string(geti(o, 0x14)) + "," + std::to_string(geti(o, kModeIndex)) +
         "," + std::to_string(geti(o, kWidth)) + "," + std::to_string(geti(o, kHeight)) + "," +
         std::to_string(geti(o, kRefresh)) + "]";
  }
  s += "],\"preset\":[" + std::to_string(geti(g_settings, kPreset)) + "," + std::to_string(geti(g_applied, kPreset)) +
       "],\"saved_aa\":" + std::to_string(g_saved_aa) + ",\"graphics\":{";
  for (int i = 0; i < kNumFields; ++i)
    s += std::string(i ? "," : "") + "\"" + kFields[i].name + "\":[" + std::to_string(get(g_settings, kFields[i])) +
         "," + std::to_string(get(g_applied, kFields[i])) + "]";
  s += "},\"last\":\"" + g_last_change + "\",\"view\":{\"ok\":" + (g_view_ok ? "true" : "false") +
       ",\"extend\":" + (g_extend ? "true" : "false") + ",\"fit\":" +
       std::to_string(g_cfg ? *reinterpret_cast<const int32_t*>(g_cfg + 0xc0) : -1) + ",\"fit_game\":" +
       std::to_string(g_fit_game) + "}}";
  g_status = s;
  return g_status.c_str();
}

}  // namespace

bool native_aa_off() {
  std::lock_guard lk(g_mu);
  if (!g_ok || busy() || geti(g_settings, kModeIndex) < 0) return false;
  const auto& aa = kFields[kAA];
  return get(g_settings, aa) == 0 && get(g_applied, aa) == 0;
}

bool native_startup() {
  // A single-pane 720p60 display in exclusive mode stalls before Present when the initial
  // Quality mode is advertised (r81/r86/r87). Native startup reaches Present (r88).
  if (geti(g_settings, kWindowMode) != 2 || geti(g_applied, kWindowMode) != 2 || busy()) return false;
  DEVMODEW desktop{};
  desktop.dmSize = sizeof(desktop);
  return EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &desktop) && desktop.dmPelsWidth == 1280 &&
         desktop.dmPelsHeight == 720 && desktop.dmDisplayFrequency == 60;
}

extern const anvil11::GameHooks kHooks;
const anvil11::GameHooks kHooks = {
    .init = init,
    .request_mode = request_mode,
    .present = present,
    .status = status,
    .native_aa_off = native_aa_off,
    .native_startup = native_startup,
    .startup_borderless = [] {
      return g_ok && !busy() && geti(g_settings, kWindowMode) == 1 && geti(g_applied, kWindowMode) == 1;
    },
    .hdr_game_mode_matches = [](unsigned w, unsigned h, unsigned hz) {
      std::lock_guard lk(g_mu);
      if (!g_ok) return false;
      const auto& aa = kFields[kAA];
      return geti(g_applied, kWidth) == int(w) && geti(g_applied, kHeight) == int(h) &&
             geti(g_applied, kRefresh) == int(hz) && geti(g_applied, kWindowMode) == 1 &&
             geti(g_settings, kWindowMode) == 1 && get(g_settings, aa) == 0 && get(g_applied, aa) == 0;
    },
    .mode_lost = [](unsigned w, unsigned h) {
      std::lock_guard lk(g_mu);
      return g_ok && !busy() && !g_mode_sync && geti(g_settings, kModeIndex) >= 0 &&
             (geti(g_applied, kWidth) != int(w) || geti(g_applied, kHeight) != int(h));
    },
};
}  // namespace lumiere_game

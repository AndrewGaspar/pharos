#include "dlss/render_scale.h"

#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

#include "core/config.h"
#include "core/d3d11_title.h"
#include "core/log.h"
#include "dlss/upscaler.h"
#include "stereo/stereo.h"

namespace aco {
namespace {

// ---- Where the game keeps its Resolution Scale (PixelDensity) -------------------------------------
// RVAs of ACOrigins.exe 1.62 and ACOdyssey.exe 1.5.6; docs/ENGINE_NOTES.md, "Render scale
// (PixelDensity) while the game runs", has how each was found. Both games hold their graphics
// options twice: `edited` (what the options menu's sliders write) and `applied` (what the game runs
// with). The menu's Apply copies edited -> applied, then copies applied's VSyncMode and PixelDensity
// into the renderer's settings, which the renderer reads every frame. Pharos writes the scale into
// all three the same way, without calling game code; each step is checked first.
struct Layout {
  uintptr_t edited, applied;          // the two graphics-option objects (static, in the image)
  uint32_t pd, vsync;                 // their PixelDensity (float) and VSyncMode (int) fields
  uintptr_t render_root;              // a pointer in the image to the render system ...
  uint32_t render_member;             // ... whose pointer at this offset is the renderer's settings,
  uint32_t render_pd, render_vsync;   // with PixelDensity and VSyncMode copied in by Apply
  struct Sig {
    uintptr_t rva;
    const uint8_t* bytes;
    size_t n;
  };
  Sig sigs[4];
};

#ifdef AEGIS_ODYSSEY
// The tail of the routine Apply calls to push the applied options into the renderer's settings
// (b064a30(applied, renderer, 1)): VSyncMode +0xcc -> +0xa0, PixelDensity +0xf4 -> +0xa4.
constexpr uint8_t kPush[] = {0x8b, 0x87, 0xcc, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x5c, 0x24, 0x30, 0x48,
                             0x8b, 0x6c, 0x24, 0x38, 0x89, 0x86, 0xa0, 0x00, 0x00, 0x00, 0x8b, 0x87,
                             0xf4, 0x00, 0x00, 0x00, 0x89, 0x86, 0xa4, 0x00, 0x00, 0x00};
// In Apply (aec2xxx): rbx = [[571e6a8]+0x60] (the renderer's settings); rcx = applied (getter c40b10);
// call c32280 (-> b064a30, above).
constexpr uint8_t kApply[] = {0x48, 0x8b, 0x05, 0x06, 0xb8, 0x85, 0xfa, 0x48, 0x8b, 0x58, 0x60, 0xe8, 0x65, 0xdc, 0xd7,
                              0xf5, 0x48, 0x89, 0xc1, 0x41, 0xb0, 0x01, 0x48, 0x89, 0xda, 0xe8, 0xc7, 0xf3, 0xd6, 0xf5};
// The two getters' function-static objects: applied (getter c40b00) at 572a980, edited (c43f10) at 572abe0.
constexpr uint8_t kAppliedLea[] = {0x48, 0x8d, 0x05, 0x21, 0x42, 0x58, 0xfa};
constexpr uint8_t kEditedLea[] = {0x48, 0x8d, 0x05, 0x31, 0x91, 0x54, 0xfa};
constexpr Layout kLayout = {
    0x572abe0, 0x572a980, 0xf4, 0xcc, 0x571e6a8, 0x60, 0xa4, 0xa0,
    {{0xb064a80, kPush, sizeof(kPush)},
     {0xaec2e9b, kApply, sizeof(kApply)},
     {0xb1a6758, kAppliedLea, sizeof(kAppliedLea)},
     {0xb1e1aa8, kEditedLea, sizeof(kEditedLea)}}};
#else
// a4c5a0, which the VSync option calls when it applies (and Apply's last step does inline):
//   mov rax,[49af518]; mov rcx,[rax+0x50]; mov eax,[applied+0x84]; mov [rcx+0xa4],eax;
//   movss xmm0,[applied+0xb4]; movss [rcx+0xa8],xmm0; ret
constexpr uint8_t kPush[] = {0x48, 0x8b, 0x05, 0x71, 0x2f, 0xf6, 0x03, 0x48, 0x8b, 0x48, 0x50, 0x8b, 0x05,
                             0x03, 0x6e, 0xf5, 0x03, 0x89, 0x81, 0xa4, 0x00, 0x00, 0x00, 0xf3, 0x0f, 0x10,
                             0x05, 0x25, 0x6e, 0xf5, 0x03, 0xf3, 0x0f, 0x11, 0x81, 0xa8, 0x00, 0x00, 0x00, 0xc3};
// The getters: applied (a582e0) -> 49a3330, edited (a596d0) -> 49a3540.
constexpr uint8_t kAppliedGetter[] = {0x48, 0x8d, 0x05, 0x49, 0xb0, 0xf4, 0x03, 0xc3};
constexpr uint8_t kEditedGetter[] = {0x48, 0x8d, 0x05, 0x69, 0x9e, 0xf4, 0x03, 0xc3};
// The Resolution Scale slider's setter (229bf..): call a596d0 (edited); ...; movss [rax+0xb4],xmm6.
constexpr uint8_t kSlider[] = {0xe8, 0x17, 0xd7, 0x7b, 0xfe, 0x48, 0x8d, 0x4b, 0x10, 0xba, 0xd9,
                               0xe3, 0x2f, 0xd6, 0xf3, 0x0f, 0x11, 0xb0, 0xb4, 0x00, 0x00, 0x00};
constexpr Layout kLayout = {
    0x49a3540, 0x49a3330, 0xb4, 0x84, 0x49af518, 0x50, 0xa8, 0xa4,
    {{0xa4c5a0, kPush, sizeof(kPush)},
     {0xa582e0, kAppliedGetter, sizeof(kAppliedGetter)},
     {0xa596d0, kEditedGetter, sizeof(kEditedGetter)},
     {0x229bfb4, kSlider, sizeof(kSlider)}}};
#endif

enum class Live { untried, ok, off };

struct State {
  Live live = Live::untried;
  float game_value = 1.0f;   // the ini's PixelDensity at startup, before Pharos wrote its own
  float last_config = 0.0f;  // render_scale as last applied (or written at startup)
  bool half_eye = false;     // last_config was applied for eyes of half the window's size
  bool pending = false;      // a change waiting for the game's settings to exist
  float pending_value = 0.0f;
  int not_ready = 0;
} S;

// [upscaler] quality -> render scale, at the backend's own ratios: DLSS's (NVIDIA's programming guide:
// 0.667 / 0.58 / 0.5 / 0.333) or FSR's (AMD's: 1/1.5, 1/1.7, 1/2, 1/3). Before the backend is known
// (DllMain, backend=auto), DLSS's: the live apply moves to FSR's once auto has resolved to it.
float configured_scale(const Config& cfg) {
  if (cfg.quality.empty() || cfg.quality == "custom") return cfg.render_scale;
  const char* b = upscaler_backend();
  const bool fsr = !strcmp(b, "fsr") || (!*b && cfg.backend == "fsr");
  const std::string& q = cfg.quality;
  if (q == "native") return 1.0f;
  if (q == "quality") return fsr ? 1.0f / 1.5f : 0.667f;
  if (q == "balanced") return fsr ? 1.0f / 1.7f : 0.58f;
  if (q == "performance") return 0.5f;
  if (q == "ultra_performance") return fsr ? 1.0f / 3.0f : 0.333f;
  return cfg.render_scale;
}

uintptr_t image() { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }

bool readable(uintptr_t p, size_t n) {
  MEMORY_BASIC_INFORMATION mbi{};
  if (!p || !VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi))) return false;
  if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
  return p + n <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
}

bool writable(uintptr_t p, size_t n) {
  MEMORY_BASIC_INFORMATION mbi{};
  if (!readable(p, n) || !VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi))) return false;
  return mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY);
}

std::wstring game_ini_path() {
  wchar_t* docs = nullptr;
  std::wstring p;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) {
    p = std::wstring(docs) + title::game_ini;
    CoTaskMemFree(docs);
  }
  return p;
}

float read_ini_scale(const std::wstring& ini) {
  wchar_t buf[32];
  GetPrivateProfileStringW(L"Graphics", L"PixelDensity", L"1.0", buf, 32, ini.c_str());
  return static_cast<float>(_wtof(buf));
}

void write_ini_scale(const std::wstring& ini, float v) {
  wchar_t s[32];
  swprintf(s, 32, L"%.5f", v);
  WritePrivateProfileStringW(L"Graphics", L"PixelDensity", s, ini.c_str());
}

bool plausible(float v) { return std::isfinite(v) && v >= 0.1f && v <= 4.0f; }

// The code the addresses come from is the one this build was written against.
bool verify() {
  const uintptr_t b = image();
  for (const auto& s : kLayout.sigs) {
    if (!readable(b + s.rva, s.n) || memcmp(reinterpret_cast<const void*>(b + s.rva), s.bytes, s.n)) {
      ACO_LOG("render scale: game code at %#llx differs from this build's (another game version?); "
              "render_scale changes apply at the next start", static_cast<unsigned long long>(s.rva));
      return false;
    }
  }
  return true;
}

// The renderer's settings, or null before the game has created them.
uintptr_t renderer() {
  const uintptr_t root = image() + kLayout.render_root;
  if (!readable(root, 8)) return 0;
  const uintptr_t sys = *reinterpret_cast<const uintptr_t*>(root);
  if (!readable(sys + kLayout.render_member, 8)) return 0;
  const uintptr_t r = *reinterpret_cast<const uintptr_t*>(sys + kLayout.render_member);
  return readable(r + kLayout.render_pd, 4) && writable(r + kLayout.render_pd, 4) ? r : 0;
}

enum class Apply { done, not_ready, mismatch };

// Sets the running game's PixelDensity as its Apply does: edited, applied, then the renderer's copy.
Apply apply(float v) {
  const uintptr_t b = image();
  const uintptr_t edited = b + kLayout.edited, applied = b + kLayout.applied;
  const uintptr_t r = renderer();
  if (!r || !writable(edited + kLayout.pd, 4) || !writable(applied + kLayout.pd, 4)) return Apply::not_ready;
  auto f = [](uintptr_t p) { return reinterpret_cast<volatile float*>(p); };
  auto i = [](uintptr_t p) { return reinterpret_cast<volatile int32_t*>(p); };
  const float was = *f(applied + kLayout.pd), was_r = *f(r + kLayout.render_pd);
  // Apply leaves the renderer's copy equal to the applied options: both fields must agree (and the
  // options object be initialised) before anything is written.
  if (!plausible(was) || was != was_r || *i(applied + kLayout.vsync) != *i(r + kLayout.render_vsync)) {
    ACO_LOG("render scale: the game's settings don't look as expected (applied %g, renderer %g, vsync %d/%d)", was,
            was_r, *i(applied + kLayout.vsync), *i(r + kLayout.render_vsync));
    return Apply::mismatch;
  }
  *f(edited + kLayout.pd) = v;
  *f(applied + kLayout.pd) = v;
  *f(r + kLayout.render_pd) = v;
  ACO_LOG("render scale: PixelDensity %g -> %g while running", was, v);
  return Apply::done;
}

} // namespace

float render_scale_preinit() {
  const Config& cfg = config();
  std::wstring ini = game_ini_path();
  if (ini.empty()) return 1.0f;
  S.game_value = read_ini_scale(ini);
  if (!plausible(S.game_value)) S.game_value = 1.0f;
  const float want = configured_scale(cfg);
  S.last_config = want;
  if (cfg.enabled && want > 0.0f) {
    write_ini_scale(ini, want);
    ACO_LOG("upscaler: set %ls PixelDensity=%.5f (the ini had %g; quality=%s)", title::game_ini + 1, want, S.game_value,
            cfg.quality.c_str());
  }
  const float start = read_ini_scale(ini);
  ACO_LOG("upscaler: render scale (PixelDensity) %g", start);
  return start;
}

void render_scale_on_present() {
  const Config& cfg = config();
  const float want = configured_scale(cfg);
  // The scale is relative to what the scene is upscaled to; for eyes of half the width the engine's own render rect
  // is halved instead (stereo/eye_width.h). With the game's own Resolution Scale (0) nothing is
  // halved: the game saves the running value into its ini, where a halved one would become its setting.
  const bool half_eye = want > 0.0f && stereo_eye_size() == EyeSize::half;
  if (want != S.last_config || half_eye != S.half_eye) {
    S.last_config = want;
    S.half_eye = half_eye;
    const float v = want > 0.0f ? want : S.game_value;
    if (!plausible(v)) {
      ACO_LOG("render scale: %g is out of range; ignored", v);
      return;
    }
    // The ini too, so the next start uses it (and the game's own save writes the same value).
    if (std::wstring ini = game_ini_path(); !ini.empty()) write_ini_scale(ini, v);
    if (S.live == Live::untried) S.live = verify() ? Live::ok : Live::off;
    if (S.live == Live::off) return;
    S.pending = true;
    S.pending_value = half_eye ? std::max(v * 0.5f, 0.1f) : v;
    S.not_ready = 0;
  }
  if (!S.pending || S.live != Live::ok) return;
  switch (apply(S.pending_value)) {
    case Apply::done: S.pending = false; break;
    case Apply::not_ready:
      if (S.not_ready++ == 0) ACO_LOG("render scale: the game's settings aren't there yet; applying when they are");
      break;
    case Apply::mismatch:
      S.pending = false;
      S.live = Live::off;
      ACO_LOG("render scale: live changes off for this session; render_scale applies at the next start");
      break;
  }
}

} // namespace aco

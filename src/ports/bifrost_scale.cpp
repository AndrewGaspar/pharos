// Valhalla's Resolution Scale (ACValhalla.ini [Graphics] PixelDensity) from bifrost.ini, during play.
//
// The game keeps its options in two static records, each behind a thread-safe accessor: the saved
// record (loaded from ACValhalla.ini at startup, written back to it) and the live record (the copy
// that the options menu edits). PixelDensity is the float at +0x10c of both. The Screen page's
// Resolution Scale slider writes the live record's field; Apply calls RequestApply, which posts a job
// (ApplyGraphicsOptions) that copies the live record into the saved one, pushes the saved values
// into the engine's graphics configuration (PixelDensity at +0xac of [[G]+0x60]), which the renderer
// reads, and saves ACValhalla.ini. Bifrost writes the live record and calls RequestApply.
// RVAs are for ACValhalla.exe as tested (docs/PORTS.md, "Render scale"); the code checks the
// instructions it relies on before reading, writing or calling anything, and on a mismatch only
// writes the ini, which the game reads at its next start.
#include "ports/bifrost_scale.h"

#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <initializer_list>
#include <string>

#include "core/log.h"
#include "ports/bifrost_backend.h"

namespace bifrost {
namespace {
// |saved.PixelDensity - live.PixelDensity| > epsilon: calls both accessors and reads +0x10c of each.
constexpr uintptr_t compare_rva = 0x33d97e0;
// The Resolution Scale getter of the options' data binding: live()->PixelDensity.
constexpr uintptr_t getter_rva = 0x32d6520;
// Inside ApplyGraphicsOptions (0x80faf0, the job RequestApply posts): saved(); rcx = [G]; rsi = [rcx+60h];
// ... engine+0xa8 = saved+0xe4; engine+0xac = saved+0x10c.
constexpr uintptr_t push_rva = 0x80fed3;
// RequestApply(): the menus' "apply graphics options" (followed by a save of the saved record).
constexpr uintptr_t request_rva = 0x813680;
constexpr uint32_t density_offset = 0x10c, engine_offset = 0xac;
constexpr float minimum = 0.33f, maximum = 1.0f;

struct State {
  bool resolved = false;
  float* saved = nullptr;  // the record the game loads from and saves to ACValhalla.ini
  float* live = nullptr;   // the record the menu edits
  uint8_t** engine = nullptr;  // G: the engine's graphics configuration owner ([G]+0x60)
  void (*request)() = nullptr;
  float applied = -1.0f;  // the render_scale last applied (-1: none yet)
  float game = -1.0f;     // the game's own PixelDensity before Bifrost first changed it (-1: unknown)
  std::wstring note;      // what scale_preinit did (DllMain runs before the log exists)
} S;

const std::wstring& bifrost_ini() {
  static const std::wstring path = [] {
    wchar_t buf[MAX_PATH]{};
    HMODULE self{};
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&bifrost_ini), &self);
    GetModuleFileNameW(self, buf, MAX_PATH);
    std::wstring p = buf;
    p = p.substr(0, p.find_last_of(L"\\/") + 1) + L"bifrost.ini";
    return p;
  }();
  return path;
}

// Documents\Assassin's Creed Valhalla\ACValhalla.ini
const std::wstring& game_ini() {
  static const std::wstring path = [] {
    wchar_t* docs = nullptr;
    std::wstring p;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs)))
      p = std::wstring(docs) + L"\\Assassin's Creed Valhalla\\ACValhalla.ini";
    CoTaskMemFree(docs);
    return p;
  }();
  return path;
}

std::wstring setting(const wchar_t* key, const wchar_t* fallback) {
  wchar_t text[32]{};
  GetPrivateProfileStringW(L"upscaler", key, fallback, text, 32, bifrost_ini().c_str());
  return text;
}

// [upscaler] quality other than custom: its ratio for the resolved upscaler (bifrost_backend.cpp).
// Otherwise render_scale: 0, the game's own setting, or a value clamped to the option's range.
float wanted() {
  if (const float q = quality_scale(); q > 0.0f) return std::clamp(q, minimum, maximum);
  float v = wcstof(setting(L"render_scale", L"0").c_str(), nullptr);
  if (!(v > 0.0f)) return 0.0f;
  return std::clamp(v, minimum, maximum);
}

float ini_density() {
  if (game_ini().empty()) return -1.0f;
  wchar_t text[32]{};
  GetPrivateProfileStringW(L"Graphics", L"PixelDensity", L"", text, 32, game_ini().c_str());
  return text[0] ? wcstof(text, nullptr) : -1.0f;
}

bool write_ini(float v) {
  if (game_ini().empty() || GetFileAttributesW(game_ini().c_str()) == INVALID_FILE_ATTRIBUTES) return false;
  wchar_t text[32];
  swprintf(text, 32, L"%.5f", v);  // the game's own format
  return WritePrivateProfileStringW(L"Graphics", L"PixelDensity", text, game_ini().c_str()) != FALSE;
}

uint8_t* image() { return reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)); }

size_t image_size() {
  auto* base = image();
  auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
  auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
  return nt->OptionalHeader.SizeOfImage;
}

bool in_image(const void* p, size_t n) {
  auto* b = static_cast<const uint8_t*>(p);
  return b >= image() && b + n <= image() + image_size();
}

bool readable(const void* p, size_t n) {
  MEMORY_BASIC_INFORMATION mbi{};
  if (!p || !VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
  if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
  return static_cast<const uint8_t*>(p) + n <= static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
}

bool code(uintptr_t rva, size_t n) { return in_image(image() + rva, n) && readable(image() + rva, n); }

bool same(const uint8_t* at, std::initializer_list<uint8_t> bytes) {
  return memcmp(at, bytes.begin(), bytes.size()) == 0;
}

const uint8_t* rel32(const uint8_t* next, const uint8_t* disp) {
  int32_t d;
  memcpy(&d, disp, 4);
  return next + d;
}

// A record accessor: `jmp` to the static-record initialiser that returns the record.
const uint8_t* accessor_body(const uint8_t* fn) {
  if (!in_image(fn, 5) || !readable(fn, 5) || fn[0] != 0xe9) return nullptr;
  return rel32(fn + 5, fn + 1);
}

bool resolve(std::string& why) {
  auto* base = image();
  if (!code(compare_rva, 0x42) || !code(getter_rva, 0x16) || !code(push_rva, 0x5d) || !code(request_rva, 0x90)) {
    why = "code not found";
    return false;
  }
  const uint8_t* c = base + compare_rva;
  const uint8_t* g = base + getter_rva;
  // sub rsp,38h; movaps [rsp+20h],xmm6; call saved; movss xmm6,[rax+10Ch]; call live; movss xmm0,[rax+10Ch]
  if (!same(c, {0x48, 0x83, 0xec, 0x38, 0x0f, 0x29, 0x74, 0x24, 0x20, 0xe8}) ||
      !same(c + 14, {0xf3, 0x0f, 0x10, 0xb0, 0x0c, 0x01, 0x00, 0x00, 0xe8}) ||
      !same(c + 27, {0xf3, 0x0f, 0x10, 0x80, 0x0c, 0x01, 0x00, 0x00})) {
    why = "option comparison differs";
    return false;
  }
  // sub rsp,28h; call live; movss xmm0,[rax+10Ch]; add rsp,28h; ret
  if (!same(g, {0x48, 0x83, 0xec, 0x28, 0xe8}) ||
      !same(g + 9, {0xf3, 0x0f, 0x10, 0x80, 0x0c, 0x01, 0x00, 0x00, 0x48, 0x83, 0xc4, 0x28, 0xc3})) {
    why = "Resolution Scale getter differs";
    return false;
  }
  const uint8_t* saved_fn = rel32(c + 14, c + 10);
  const uint8_t* live_fn = rel32(c + 27, c + 23);
  const uint8_t* saved_body = accessor_body(saved_fn);
  const uint8_t* live_body = accessor_body(live_fn);
  if (rel32(g + 9, g + 5) != live_fn || saved_fn == live_fn || !saved_body || !live_body) {
    why = "record accessors differ";
    return false;
  }
  using Get = uint8_t* (*)();
  uint8_t* saved = reinterpret_cast<Get>(const_cast<uint8_t*>(saved_fn))();
  uint8_t* live = reinterpret_cast<Get>(const_cast<uint8_t*>(live_fn))();
  // Both records are statics of the executable.
  for (auto* r : {saved, live}) {
    if (!in_image(r, density_offset + 4) || !readable(r + density_offset, 4)) {
      why = "records outside the image";
      return false;
    }
  }
  S.saved = reinterpret_cast<float*>(saved + density_offset);
  S.live = reinterpret_cast<float*>(live + density_offset);
  // The engine push: call saved; mov rcx,[G]; mov rbx,rax; mov rsi,[rcx+60h] ...
  //   mov eax,[rbx+0E4h]; mov [rsi+0A8h],eax; mov eax,[rbx+10Ch]; mov [rsi+0ACh],eax
  const uint8_t* p = base + push_rva;
  if (p[0] == 0xe8 && rel32(p + 5, p + 1) == saved_body && same(p + 5, {0x48, 0x8b, 0x0d}) &&
      same(p + 12, {0x48, 0x8b, 0xd8, 0x48, 0x8b, 0x71, 0x60}) &&
      same(p + 0x45, {0x8b, 0x83, 0xe4, 0x00, 0x00, 0x00, 0x89, 0x86, 0xa8, 0x00, 0x00, 0x00, 0x8b, 0x83, 0x0c, 0x01,
                      0x00, 0x00, 0x89, 0x86, 0xac, 0x00, 0x00, 0x00})) {
    auto* holder = const_cast<uint8_t*>(rel32(p + 12, p + 8));
    if (in_image(holder, 8)) S.engine = reinterpret_cast<uint8_t**>(holder);
  }
  // RequestApply: push rbx; sub rsp,60h; call live-record body; ... lea rax,[job vtable]; ... call post
  const uint8_t* r = base + request_rva;
  if (same(r, {0x40, 0x53, 0x48, 0x83, 0xec, 0x60, 0xe8}) && rel32(r + 11, r + 7) == live_body &&
      same(r + 0x68, {0x48, 0x8d, 0x05}) && r[0x85] == 0xe8 && same(r + 0x8a, {0x48, 0x83, 0xc4, 0x60, 0x5b, 0xc3}))
    S.request = reinterpret_cast<void (*)()>(const_cast<uint8_t*>(r));
  ACO_LOG("Bifrost: render scale: option records at ACValhalla.exe+0x%llx and +0x%llx (PixelDensity %.5g / %.5g), "
          "engine configuration %s, RequestApply %s",
          static_cast<unsigned long long>(saved - base), static_cast<unsigned long long>(live - base), *S.saved,
          *S.live, S.engine ? "found" : "not found", S.request ? "found" : "not found");
  return true;
}

float* engine_density() {
  if (!S.engine || !readable(S.engine, 8)) return nullptr;
  uint8_t* owner = *S.engine;
  if (!readable(owner + 0x60, 8)) return nullptr;
  uint8_t* config = *reinterpret_cast<uint8_t**>(owner + 0x60);
  if (!readable(config + engine_offset, 4)) return nullptr;
  return reinterpret_cast<float*>(config + engine_offset);
}

// How a change reaches the renderer ([upscaler] render_scale_apply, a diagnostic). menu (default): the
// live record and RequestApply, as the graphics menu does; the posted job copies the record, pushes it
// to the engine and saves the ini. engine (and menu without RequestApply): both records and the
// engine's configuration, the job's own writes for this value. records: both records only, which the
// renderer does not see (lab r74).
const char* store(float v) {
  const auto how = setting(L"render_scale_apply", L"menu");
  *reinterpret_cast<volatile float*>(S.live) = v;
  if (how == L"menu" && S.request) {
    S.request();
    return "the live record and RequestApply";
  }
  *reinterpret_cast<volatile float*>(S.saved) = v;
  if (how == L"records") return "the option records";
  if (auto* e = engine_density()) {
    *reinterpret_cast<volatile float*>(e) = v;
    return "the option records and the engine configuration";
  }
  return "the option records (no engine configuration yet)";
}
}  // namespace

void scale_preinit() {
  const float v = wanted();
  S.game = ini_density();
  if (v > 0.0f) {
    if (write_ini(v)) {
      wchar_t text[112];
      swprintf(text, 112, L"wrote PixelDensity %.5f to ACValhalla.ini before the game read it (it was %.5g)", v,
               S.game);
      S.note = text;
    } else {
      S.note = L"no ACValhalla.ini to write at startup";
    }
  }
}

void scale_guard() {
  if (!S.live || !(S.applied > 0.0f)) return;
  const float now = *reinterpret_cast<volatile float*>(S.live);
  if (std::fabs(now - S.applied) < 1e-4f) return;
  // The game changed Resolution Scale while render_scale holds it: its own slider, or the Screen
  // page, which turns any value off its 50-200% grid of tenths into 200% when the player leaves it
  // (lab r74, r77). render_scale wins; 0 hands the setting back to the game.
  const auto tick = GetTickCount64();
  static ULONGLONG next = 0;
  if (tick < next) return;
  next = tick + 250;
  const char* how = store(S.applied);
  write_ini(S.applied);
  ACO_LOG("Bifrost: render scale: the game set PixelDensity %.5g; render_scale %.3f applied again through %s", now,
          S.applied, how);
}

void scale_poll() {
  if (!S.resolved) {
    S.resolved = true;
    if (!S.note.empty()) ACO_LOG("Bifrost: render scale: %ls", S.note.c_str());
    std::string why;
    if (!resolve(why)) {
      S.saved = S.live = nullptr;
      S.engine = nullptr;
      S.request = nullptr;
      ACO_LOG("Bifrost: render scale: %s; render_scale changes apply at the next start (ACValhalla.ini)",
              why.c_str());
    }
  }
  const float v = wanted();
  if (v == S.applied) return;
  const bool first = S.applied < 0.0f;
  const bool from_game = S.applied == 0.0f;
  S.applied = v;
  if (v > 0.0f) {
    // The game's own value: at startup, what the ini held before scale_preinit; after "0", the live
    // value, which the player may have changed with the game's slider meanwhile.
    if (S.live && (from_game || S.game < 0.0f)) S.game = *S.live;
    const float before = S.live ? *S.live : -1.0f;
    const char* how = S.live ? store(v) : "ACValhalla.ini only";
    const bool saved = write_ini(v);
    if (!first || before != v)
      ACO_LOG("Bifrost: render scale %.3f (was %.5g) through %s%s", v, before, how,
              saved ? "; saved in ACValhalla.ini" : "");
    return;
  }
  if (first) return;  // 0 from the start: the game's own setting, untouched
  // Back to the game's own setting: restore what it had before Bifrost changed it.
  if (S.game > 0.0f) {
    const char* how = S.live ? store(S.game) : "ACValhalla.ini only";
    write_ini(S.game);
    ACO_LOG("Bifrost: render scale: the game's own %.5g restored through %s", S.game, how);
  }
  S.game = -1.0f;
}
}  // namespace bifrost

// Mirage's own graphics settings from fanous.ini: [graphics] and [game]. `game` leaves a setting to the game's menu.
//
// Before the game reads ACMirage.ini, chosen values are written into it. While it runs, a changed quality setting goes into
// the live record through the menu's own setter, followed by the menu's own apply request (src/ports/fanous_records.h). The
// rest, and settings that the game itself takes only at its start, wait for the next start. What the player had before is
// kept in fanous-game.ini and comes back with `game`; a value changed in the game's menu meanwhile counts as the player's.
#include <windows.h>
#include <shlobj.h>

#include <cmath>
#include <cstdio>
#include <cwchar>
#include <iterator>
#include <optional>
#include <string>

#include "core/log.h"
#include "ports/bifrost_present.h"
#include "ports/bifrost_scale.h"
#include "ports/fanous_hdr.h"
#include "ports/fanous_records.h"
#include "ports/fanous_window.h"

namespace bifrost {
namespace {
struct Setting {
  const wchar_t *section, *key;  // in fanous.ini
  const wchar_t* game;           // in ACMirage.ini [Graphics]
  int type = -1;                 // its place in the game's table of quality settings, -1: not one
  unsigned levels = 0;           // as in that table
  bool restart = true;           // as in that table
};
// Names, levels and restarts: static, from the table in ACMirage.exe. Not here: CrowdDensity, Culling and Lighting, which
// have a single level.
constexpr Setting settings[] = {
    {L"graphics", L"adaptive_quality", L"AdaptiveQuality", 0, 4, false},
    {L"graphics", L"antialiasing", L"Antialiasing", 1, 3, false},
    {L"graphics", L"bloom", L"Bloom", 2, 2, false},
    {L"graphics", L"character", L"Character", 3, 5, true},
    {L"graphics", L"character_texture", L"CharacterTexture", 4, 3, true},
    {L"graphics", L"clouds", L"Cloud", 5, 4, false},
    {L"graphics", L"clutter", L"Clutter", 6, 4, true},
    {L"graphics", L"depth_of_field", L"DOF", 9, 3, false},
    {L"graphics", L"environment", L"Environment", 10, 5, true},
    {L"graphics", L"fog", L"Fog", 11, 3, false},
    {L"graphics", L"motion_blur", L"MotionBlur", 13, 2, false},
    {L"graphics", L"rain", L"Rain", 14, 4, false},
    {L"graphics", L"reflection", L"Reflection", 15, 2, false},
    {L"graphics", L"shadow", L"Shadow", 16, 5, true},
    {L"graphics", L"ssao", L"SSAO", 17, 4, false},
    {L"graphics", L"terrain", L"Terrain", 18, 2, false},
    {L"graphics", L"tessellation", L"Tessellation", 19, 4, false},
    {L"graphics", L"texture", L"Texture", 20, 5, true},
    {L"graphics", L"texture_filtering", L"TextureFiltering", 21, 3, false},
    {L"graphics", L"water", L"Water", 22, 3, false},
    {L"graphics", L"vsync", L"VSyncMode"},
    {L"graphics", L"window_mode", L"WindowMode"},
    {L"game", L"upscaler", L"UpsampleType"},
    {L"game", L"quality", L"UpsampleQualityMode"},
    {L"game", L"sharpness", L"UpsampleSharpenStrength"},
};
constexpr size_t count = std::size(settings);

std::wstring beside(const wchar_t* name) {
  wchar_t path[MAX_PATH]{};
  HMODULE self{};
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     reinterpret_cast<LPCWSTR>(&beside), &self);
  GetModuleFileNameW(self, path, MAX_PATH);
  const std::wstring p = path;
  return p.substr(0, p.find_last_of(L"\\/") + 1) + name;
}
const std::wstring& kept() {
  static const std::wstring path = beside(L"fanous-game.ini");
  return path;
}
const std::wstring& game_ini() {
  static const std::wstring path = [] {
    wchar_t* docs = nullptr;
    std::wstring p;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs)))
      p = std::wstring(docs) + L"\\Assassin's Creed Mirage\\ACMirage.ini";
    CoTaskMemFree(docs);
    return p;
  }();
  return path;
}
std::wstring read(const std::wstring& file, const wchar_t* section, const wchar_t* key) {
  wchar_t text[64]{};
  GetPrivateProfileStringW(section, key, L"", text, 64, file.c_str());
  return text;
}
bool equal(const std::wstring& a, const std::wstring& b) {
  return !a.empty() && !b.empty() && std::fabs(wcstod(a.c_str(), nullptr) - wcstod(b.c_str(), nullptr)) < 1e-4;
}

// What fanous.ini asks for, as ACMirage.ini would hold it. Empty: leave it to the game (also for text that means nothing).
std::wstring wanted(const Setting& s) {
  const auto text = option_text(s.section, s.key, L"game");
  if (!wcscmp(s.key, L"upscaler")) {  // DLSS and TAA were seen in the ini; the other two follow the menu's order
    constexpr const wchar_t* names[] = {L"taa", L"dlss", L"xess", L"fsr"};
    for (size_t i = 0; i < std::size(names); ++i)
      if (text == names[i]) return std::to_wstring(i);
    return {};
  }
  if (!wcscmp(s.key, L"quality")) {  // Native and Quality were seen; the rest follows the menu's order
    constexpr const wchar_t* names[] = {L"native", L"quality", L"balanced", L"performance", L"ultra_performance"};
    for (size_t i = 0; i < std::size(names); ++i)
      if (text == names[i]) return std::to_wstring(i);
    return {};
  }
  wchar_t* end{};
  const double v = wcstod(text.c_str(), &end);
  if (end == text.c_str() || *end || !std::isfinite(v) || v < 0) return {};
  if (!wcscmp(s.key, L"sharpness")) {
    wchar_t out[32];
    swprintf(out, 32, L"%.5f", v > 1 ? 1. : v);  // the game's own format
    return out;
  }
  auto level = unsigned(v);
  // The shared option counts windowed, borderless, fullscreen from 0; Mirage from 1 (its menu shows 2 as Borderless).
  if (!wcscmp(s.key, L"window_mode")) return level <= 2 ? std::to_wstring(level + 1) : std::wstring{};
  if (!wcscmp(s.key, L"vsync")) return level <= 1 ? std::to_wstring(level) : std::wstring{};
  return std::to_wstring(level < s.levels ? level : s.levels - 1);
}

// The value a setting should get now, if it has to change; keeps account of the player's own.
std::optional<std::wstring> settle(const Setting& s, const std::wstring& want, const std::wstring& now) {
  const auto before = read(kept(), L"before", s.game), wrote = read(kept(), L"wrote", s.game);
  const auto keep = [&](const wchar_t* section, const wchar_t* value) {
    WritePrivateProfileStringW(section, s.game, value, kept().c_str());
  };
  if (!want.empty()) {
    if (before.empty() || !equal(now, wrote)) keep(L"before", now.c_str());
    if (!equal(want, wrote)) keep(L"wrote", want.c_str());
    if (equal(want, now)) return {};
    return want;
  }
  if (before.empty()) return {};
  keep(L"before", nullptr);
  keep(L"wrote", nullptr);
  if (equal(now, wrote) && !equal(now, before)) return before;
  return {};
}

struct State {
  std::wstring applied[count];  // what fanous.ini asked for when it was last read
  unsigned written{};           // by scale_preinit, which runs before the log exists
  bool no_ini{}, resolved{};
  fanous::Records records;
  FILETIME seen{};
} S;

using Get = uint8_t* (*)();
uint32_t* field(const uint8_t* accessor, int type) {
  return reinterpret_cast<uint32_t*>(reinterpret_cast<Get>(const_cast<uint8_t*>(accessor))() + fanous::level_at) + type;
}
bool readable(const uint8_t* p, size_t n) {
  MEMORY_BASIC_INFORMATION mbi{};
  if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
    return false;
  return p + n <= static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
}
const char* resolve() {
  const auto* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  const size_t size = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew)->OptionalHeader.SizeOfImage;
  const auto code = [&](uint32_t rva, size_t n) {
    return rva < size && n <= size - rva && readable(base + rva, n) ? base + rva : nullptr;
  };
  fanous::Records found;
  if (const char* why = fanous::find(found, code)) return why;
  const auto* table = reinterpret_cast<const fanous::Quality*>(found.table);
  for (const auto& s : settings) {
    if (s.type < 0) continue;
    const auto& q = table[s.type];
    const std::string name(q.name, strnlen(q.name, sizeof(q.name)));
    if (std::wstring(name.begin(), name.end()) != s.game || q.levels != s.levels || (q.restart != 0) != s.restart)
      return "the table of quality settings differs";
  }
  S.records = found;
  return nullptr;
}
bool live(const Setting& s) { return S.records.set && s.type >= 0 && !s.restart; }
}  // namespace

void scale_preinit() {
  if (game_ini().empty() || GetFileAttributesW(game_ini().c_str()) == INVALID_FILE_ATTRIBUTES) {
    S.no_ini = true;  // the first start: the game writes it later
    return;
  }
  for (size_t i = 0; i < count; ++i) {
    const auto& s = settings[i];
    S.applied[i] = wanted(s);
    const auto now = read(game_ini(), L"Graphics", s.game);
    if (now.empty()) continue;
    if (const auto value = settle(s, S.applied[i], now))
      S.written += WritePrivateProfileStringW(L"Graphics", s.game, value->c_str(), game_ini().c_str()) != FALSE;
  }
  if (option(L"debug", L"settings", 0)) fanous::watch_hdr(game_ini());
}

// Where the saved record keeps HDREnabled (docs/FANOUS.md, "HDR").
constexpr unsigned hdr_at = 0x14a;
void hdr_poll() {
  if (!option(L"debug", L"settings", 0)) return;
  const auto text = read(game_ini(), L"Graphics", L"HDREnabled");
  const int live = S.records.saved ? reinterpret_cast<Get>(const_cast<uint8_t*>(S.records.saved))()[hdr_at] : -1;
  fanous::log_hdr(text.empty() ? -1 : _wtoi(text.c_str()), live);
}

void scale_poll() {
  if (!S.resolved) {
    S.resolved = true;
    const char* why = resolve();
    ACO_LOG("Fanous: the game's settings: %u written before it read them%s; changes during play: %s", S.written,
            S.no_ini ? " (no ACMirage.ini yet)" : "", why ? why : "through its own menu code");
    if (S.records.saved && option(L"debug", L"settings", 0)) {  // which field holds which key: compare with the ini
      const auto* words = reinterpret_cast<const uint32_t*>(reinterpret_cast<Get>(const_cast<uint8_t*>(S.records.saved))());
      for (unsigned at = 0; at < 0x180; at += 0x20) {
        char line[160];
        int n = 0;
        for (unsigned j = 0; j < 8; ++j) n += snprintf(line + n, sizeof(line) - n, " %08x", words[at / 4 + j]);
        ACO_LOG("Fanous: saved settings +0x%03x:%s", at, line);
      }
    }
  }
  hdr_poll();
  static const std::wstring own = beside(L"fanous.ini");
  WIN32_FILE_ATTRIBUTE_DATA file{};
  if (!GetFileAttributesExW(own.c_str(), GetFileExInfoStandard, &file) || !CompareFileTime(&file.ftLastWriteTime, &S.seen))
    return;
  S.seen = file.ftLastWriteTime;
  fanous::window::configure();
  bool apply = false;
  for (size_t i = 0; i < count; ++i) {
    const auto& s = settings[i];
    const auto want = wanted(s);
    if (want == S.applied[i]) continue;
    S.applied[i] = want;
    if (!live(s)) {
      ACO_LOG("Fanous: %ls: %ls at the next start", s.game, want.empty() ? L"the game's own" : want.c_str());
      continue;
    }
    const auto now = std::to_wstring(*field(S.records.live, s.type));
    const auto value = settle(s, want, now);
    if (!value) continue;
    using Set = void (*)(void*, uint32_t, uint32_t);
    reinterpret_cast<Set>(const_cast<uint8_t*>(S.records.set))(
        reinterpret_cast<Get>(const_cast<uint8_t*>(S.records.live))(), uint32_t(s.type), wcstoul(value->c_str(), nullptr, 10));
    ACO_LOG("Fanous: %ls %ls -> %ls", s.game, now.c_str(), value->c_str());
    apply = true;
  }
  if (apply) reinterpret_cast<void (*)()>(const_cast<uint8_t*>(S.records.request))();
}

void scale_guard() {}
}  // namespace bifrost

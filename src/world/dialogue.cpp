#include "world/dialogue.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "core/lab.h"
#include "core/log.h"

namespace aco {
namespace {

// ACOdyssey.exe 1.5.6 RVAs (docs/DIALOGUE.md). Type names come from the engine's TypeInfo records
// (name at +0, size at +0x10, constructor at +0x40); the constructor stores the vtable.
constexpr uintptr_t kSubtitlesManagerPtr = 0x59eed30;  // SubtitlesManager* (global)
constexpr uintptr_t kSubtitlesManagerVt = 0x41ce470;
constexpr uintptr_t kSubtitlesLock = 0x59f0d20;  // CRITICAL_SECTION taken by its text getters
constexpr uintptr_t kSubtitleTextGetter = 0x18e09e0;  // checked: it takes kSubtitlesLock
constexpr size_t kSubLineId = 0x78, kSubDuration = 0x90, kSubText = 0x118, kSubSpeaker = 0x120;

constexpr uintptr_t kChoiceModulePtr = 0x5b06180;  // DialoguePlayerChoiceModule* while shown
constexpr uintptr_t kChoiceModuleVt = 0x441e8f0;
constexpr uintptr_t kChoiceItemVt = 0x441e738;  // DialogueChoiceViewModel
constexpr size_t kModHighlight = 0x228, kModItems = 0x230, kModCount = 0x238, kModTimer = 0x260,
                 kModPicked = 0x268, kModTimed = 0x26c, kModEntity = 0x270, kModShown = 0x278;
constexpr size_t kItemText = 0x20, kItemKey = 0x28, kItemChoice = 0x38, kItemFlags = 0x40;

constexpr uintptr_t kSubtitleModuleVt = 0x442ea38;  // HUDSubtitleModule
constexpr uintptr_t kSubtitleViewModelVt = 0x442e970;
constexpr size_t kSubModViewModel = 0x200, kVmHidden = 0x3c;
constexpr uint32_t kVmHiddenProperty = 0xb0438131;  // data-binding property hash of +0x3c

constexpr unsigned kUpdateSlot = 36;  // HUD module per-frame update (vtable +0x120)
constexpr uintptr_t kChoiceUpdate = 0x2e53dd0, kSubtitleUpdate = 0x2f31130;
constexpr uintptr_t kConfirm = 0x2e27b00;     // DialoguePlayerChoiceModule::Confirm(module, index)
constexpr uintptr_t kNotify = 0x18a0490;      // DataBindable::Notify(this + 0x10, property hash)
constexpr uintptr_t kSetVisible = 0x18fd580;  // UI entity visibility (entity, visible, immediate)

struct Sig {
  uintptr_t rva;
  uint8_t bytes[16];
};
const Sig kSigs[] = {
    {kChoiceUpdate, {0x40, 0x53, 0x48, 0x83, 0xec, 0x40, 0x80, 0xb9, 0x90, 0x02, 0x00, 0x00, 0x00, 0x48, 0x8b, 0xd9}},
    {kSubtitleUpdate, {0x40, 0x57, 0x41, 0x55, 0x48, 0x83, 0xec, 0x48, 0x4c, 0x8b, 0xe9, 0xe8, 0xb0, 0xf9, 0xff, 0xff}},
    {kConfirm, {0x48, 0x89, 0x5c, 0x24, 0x18, 0x57, 0x48, 0x81, 0xec, 0x40, 0x02, 0x00, 0x00, 0x48, 0x8b, 0x05}},
    {kNotify, {0x48, 0x83, 0xec, 0x28, 0x48, 0x8b, 0x49, 0x08, 0x45, 0x33, 0xc0, 0x8b, 0xd2, 0xe8, 0x4e, 0xf4}},
    {kSetVisible, {0x48, 0x89, 0x6c, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57, 0x48, 0x83, 0xec, 0x20, 0x41}},
    // mov [rsp+8],rbx; push rdi; sub rsp,0x20; mov rbx,rcx; mov rdi,rdx; lea rcx,[rip+kSubtitlesLock]
    {kSubtitleTextGetter, {0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9, 0x48, 0x8b, 0xfa}},
};

using UpdateFn = void(__fastcall*)(uintptr_t module);
using ConfirmFn = void(__fastcall*)(uintptr_t module, uint32_t index);
using NotifyFn = void(__fastcall*)(uintptr_t bindable, uint32_t property);
using SetVisibleFn = uintptr_t(__fastcall*)(uintptr_t entity, bool visible, bool immediate);

uintptr_t base() { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }

bool readable(uintptr_t p, size_t n) {
  if (p < 0x10000) return false;
  MEMORY_BASIC_INFORMATION mbi{};
  if (!VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
  if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
  return p + n <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
}
template <typename T>
T rd(uintptr_t p) {
  T v{};
  if (readable(p, sizeof(T))) memcpy(&v, reinterpret_cast<void*>(p), sizeof(T));
  return v;
}
// The engine's handles: {object, meta}; the object is valid while bit 31 of meta is set.
uintptr_t deref(uintptr_t handle) {
  if (!readable(handle, 16)) return 0;
  return (rd<uint64_t>(handle + 8) & 0x80000000ull) ? rd<uintptr_t>(handle) : 0;
}

std::string utf16(uintptr_t p, size_t max_chars = 2048) {
  if (!p) return {};
  std::wstring w;
  for (size_t i = 0; i < max_chars; ++i) {
    if (!readable(p + i * 2, 2)) break;
    wchar_t c = *reinterpret_cast<const wchar_t*>(p + i * 2);
    if (!c) break;
    w.push_back(c);
  }
  if (w.empty()) return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
  std::string s(size_t(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
  return s;
}
std::string ascii(uintptr_t p, size_t max = 64) {
  std::string s;
  for (size_t i = 0; p && i < max && readable(p + i, 1); ++i) {
    char c = *reinterpret_cast<const char*>(p + i);
    if (!c) break;
    s.push_back(c);
  }
  return s;
}

bool sigs_ok() {
  static int state = 0;  // 0 unchecked, 1 ok, -1 mismatch
  if (state) return state > 0;
  const uintptr_t b = base();
  for (const Sig& s : kSigs) {
    if (!readable(b + s.rva, 16) || memcmp(reinterpret_cast<void*>(b + s.rva), s.bytes, 16)) {
      ACO_LOG("dialog: signature mismatch at +%llx: off", static_cast<unsigned long long>(s.rva));
      state = -1;
      return false;
    }
  }
  // The getter's lea must point at the lock we take.
  const int32_t rel = rd<int32_t>(b + kSubtitleTextGetter + 0x13);
  if (b + kSubtitleTextGetter + 0x17 + rel != b + kSubtitlesLock) {
    ACO_LOG("dialog: subtitle lock mismatch: off");
    state = -1;
    return false;
  }
  state = 1;
  return true;
}

uintptr_t choice_module() {
  const uintptr_t m = rd<uintptr_t>(base() + kChoiceModulePtr);
  return m && rd<uintptr_t>(m) == base() + kChoiceModuleVt ? m : 0;
}
uint32_t choice_count(uintptr_t m) { return rd<uint32_t>(m + kModCount) >> 17; }

// ---- hooks on the HUD modules' per-frame update (the game's UI thread) ----
UpdateFn g_choice_update = nullptr, g_subtitle_update = nullptr;
std::atomic<int> g_pick{-1};          // pending pick, consumed by the choice module's update
std::atomic<int> g_pick_result{0};    // 1 done, -1 refused
std::atomic<bool> g_hide{false};      // hide the game's subtitle and choice widgets
std::atomic<unsigned> g_choice_updates{0}, g_subtitle_updates{0};

void __fastcall choice_update_hook(uintptr_t module) {
  g_choice_updates.fetch_add(1, std::memory_order_relaxed);
  g_choice_update(module);
  const int n = g_pick.load();
  if (n >= 0 && module == choice_module()) {
    const bool ok = uint32_t(n) < choice_count(module) && rd<int32_t>(module + kModPicked) < 0 &&
                    rd<uintptr_t>(rd<uintptr_t>(module + kModItems) + size_t(n) * 8);
    if (ok) {
      // What the game's own number-key path does after moving its list highlight: Confirm sets the
      // choice container's index and the picked index (+0x268), hides the widget and plays the
      // confirm sound. The dialogue's player-choice clip polls the picked index and branches.
      reinterpret_cast<ConfirmFn>(base() + kConfirm)(module, uint32_t(n));
      ACO_LOG("dialog: [ui thread %lu] picked choice %d", GetCurrentThreadId(), n);
    }
    g_pick_result.store(ok ? 1 : -1);
    g_pick.store(-1);
  }
  if (g_hide.load(std::memory_order_relaxed) && module == choice_module()) {
    const uintptr_t entity = rd<uintptr_t>(module + kModEntity);
    if (entity) reinterpret_cast<SetVisibleFn>(base() + kSetVisible)(entity, false, true);
  }
}

void __fastcall subtitle_update_hook(uintptr_t module) {
  g_subtitle_updates.fetch_add(1, std::memory_order_relaxed);
  g_subtitle_update(module);
  const uintptr_t vm = deref(rd<uintptr_t>(module + kSubModViewModel));
  if (!vm || rd<uintptr_t>(vm) != base() + kSubtitleViewModelVt) return;
  // The view model's hidden flag (+0x3c); the module caches what it last set at +0x208.
  const bool want_hidden = g_hide.load(std::memory_order_relaxed) || !rd<uint8_t>(module + 0x208);
  if (bool(rd<uint8_t>(vm + kVmHidden)) != want_hidden) {
    *reinterpret_cast<uint8_t*>(vm + kVmHidden) = want_hidden;
    reinterpret_cast<NotifyFn>(base() + kNotify)(vm + 0x10, kVmHiddenProperty);
  }
}

bool hook_slot(uintptr_t vt_rva, uintptr_t expect_rva, void* fn, UpdateFn* original) {
  auto* slot = reinterpret_cast<uintptr_t*>(base() + vt_rva + kUpdateSlot * 8);
  if (!readable(reinterpret_cast<uintptr_t>(slot), 8) || *slot != base() + expect_rva) {
    ACO_LOG("dialog: update slot of vtable +%llx mismatch", static_cast<unsigned long long>(vt_rva));
    return false;
  }
  *original = reinterpret_cast<UpdateFn>(*slot);
  DWORD old;
  if (!VirtualProtect(slot, 8, PAGE_READWRITE, &old)) return false;
  *slot = reinterpret_cast<uintptr_t>(fn);
  VirtualProtect(slot, 8, old, &old);
  return true;
}

std::atomic<bool> g_hooked{false}, g_choice_hooked{false};

// ---- the verb ----
std::string line_json() {
  const uintptr_t b = base();
  const uintptr_t mgr = rd<uintptr_t>(b + kSubtitlesManagerPtr);
  if (!mgr || rd<uintptr_t>(mgr) != b + kSubtitlesManagerVt) return "null";
  auto* cs = reinterpret_cast<CRITICAL_SECTION*>(b + kSubtitlesLock);
  bool locked = false;
  for (int i = 0; i < 200 && !(locked = TryEnterCriticalSection(cs)); ++i) Sleep(1);
  if (!locked) return "{\"error\":\"subtitle lock busy\"}";
  const std::string text = utf16(rd<uintptr_t>(mgr + kSubText));
  const std::string speaker = utf16(rd<uintptr_t>(mgr + kSubSpeaker));
  const uint32_t id = rd<uint32_t>(mgr + kSubLineId);
  const float duration = rd<float>(mgr + kSubDuration);
  LeaveCriticalSection(cs);
  char extra[96];
  snprintf(extra, sizeof(extra), ",\"id\":%u,\"duration\":%.3f}", id, duration);
  return "{\"visible\":" + std::string(text.empty() ? "false" : "true") + ",\"speaker\":" + json_str(speaker) +
         ",\"text\":" + json_str(text) + extra;
}

std::string choices_json() {
  const uintptr_t m = choice_module();
  if (!m) return "null";
  const uint32_t n = choice_count(m);
  const uintptr_t items = rd<uintptr_t>(m + kModItems);
  std::string out = "{\"count\":" + std::to_string(n) + ",\"highlighted\":" +
                    std::to_string(rd<int32_t>(m + kModHighlight)) + ",\"picked\":" +
                    std::to_string(rd<int32_t>(m + kModPicked)) + ",\"shown\":" +
                    (rd<uint8_t>(m + kModShown) ? "true" : "false") + ",\"timed\":" +
                    (rd<uint8_t>(m + kModTimed) ? "true" : "false") + ",\"timer\":[" +
                    std::to_string(rd<int32_t>(m + kModTimer)) + "," + std::to_string(rd<int32_t>(m + kModTimer + 4)) +
                    "],\"items\":[";
  for (uint32_t i = 0; i < n && i < 16; ++i) {
    const uintptr_t vm = rd<uintptr_t>(items + i * 8);
    if (i) out += ",";
    if (!vm || rd<uintptr_t>(vm) != base() + kChoiceItemVt) {
      out += "null";
      continue;
    }
    const uint32_t flags = rd<uint32_t>(vm + kItemFlags);
    const uintptr_t choice = deref(rd<uintptr_t>(vm + kItemChoice));
    out += "{\"text\":" + json_str(utf16(rd<uintptr_t>(vm + kItemText))) + ",\"key\":" +
           json_str(ascii(rd<uintptr_t>(vm + kItemKey))) + ",\"flags\":" + std::to_string(flags) +
           ",\"important\":" + ((flags & 1) ? "true" : "false") + ",\"seen\":" + ((flags & 2) ? "true" : "false") +
           ",\"choice\":\"" + (choice ? "ok" : "none") + "\"}";
  }
  return out + "]}";
}

std::string verb(const std::vector<std::string>& a, bool& ok) {
  if (!sigs_ok()) return lab_error(ok, "ACOdyssey.exe 1.5.6 signatures do not match");
  if (!a.empty() && a[0] == "pick") {
    if (a.size() < 2) return lab_error(ok, "dialog pick <n> (0-based)");
    if (!g_choice_hooked.load()) return lab_error(ok, "the choice module update is not hooked");
    const uintptr_t m = choice_module();
    if (!m || !choice_count(m)) return lab_error(ok, "no choices are offered");
    g_pick_result.store(0);
    g_pick.store(atoi(a[1].c_str()));
    for (int i = 0; i < 150 && g_pick.load() >= 0; ++i) Sleep(10);
    if (g_pick.load() >= 0) {
      g_pick.store(-1);
      return lab_error(ok, "the choice module did not update");
    }
    if (g_pick_result.load() < 0) return lab_error(ok, "refused (index out of range or already picked)");
    return "{\"picked\":" + a[1] + "}";
  }
  if (!a.empty() && a[0] == "hide") {
    if (a.size() > 1) g_hide.store(a[1] == "on" || a[1] == "1");
    return std::string("{\"hide\":") + (g_hide.load() ? "true" : "false") + "}";
  }
  return "{\"line\":" + line_json() + ",\"choices\":" + choices_json() + ",\"hooked\":" +
         (g_hooked.load() ? "true" : "false") + ",\"updates\":[" + std::to_string(g_choice_updates.load()) + "," +
         std::to_string(g_subtitle_updates.load()) + "]}";
}

}  // namespace

void dialogue_init() {
  if (!lab_active()) return;
  lab_verb("dialog", verb);
}

void dialogue_on_present() {
  if (!lab_active() || g_hooked.load()) return;
  static unsigned tries = 0;
  if (++tries % 60) return;  // a second or two between attempts until the engine's HUD is up
  if (!sigs_ok()) return;
  if (!rd<uintptr_t>(base() + kSubtitlesManagerPtr)) return;
  const bool c = hook_slot(kChoiceModuleVt, kChoiceUpdate, reinterpret_cast<void*>(&choice_update_hook), &g_choice_update);
  const bool s =
      hook_slot(kSubtitleModuleVt, kSubtitleUpdate, reinterpret_cast<void*>(&subtitle_update_hook), &g_subtitle_update);
  g_choice_hooked.store(c);
  g_hooked.store(true);
  ACO_LOG("dialog: HUD update hooks: choices %s, subtitles %s", c ? "on" : "off", s ? "on" : "off");
}

}  // namespace aco

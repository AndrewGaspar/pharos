#include "world/dialogue.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "core/config.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/quiver.h"
#include "core/screen.h"
#include "stereo/stereo.h"
#include "ui/cards.h"
#include "core/vswap.h"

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
constexpr uint32_t kFlagImportant = 0x1, kFlagSeen = 0x2;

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

// ---- what the UI thread saw: the offered choices, copied out each update ----
struct ChoiceItem {
  std::string text;  // UTF-8, the game's markup still in
  uint32_t flags = 0;
  bool operator==(const ChoiceItem& o) const { return text == o.text && flags == o.flags; }
};
struct ChoiceSnap {
  bool open = false;  // offered and waiting (count > 0, not picked, widget shown)
  uint64_t set = 0;   // bumped whenever an open set differs from the last one
  int highlighted = -1;
  std::vector<ChoiceItem> items;
};
std::mutex g_snap_mu;
ChoiceSnap g_snap;

// ---- hooks on the HUD modules' per-frame update (the game's UI thread) ----
UpdateFn g_choice_update = nullptr, g_subtitle_update = nullptr;
std::atomic<int> g_pick{-1};           // pending pick (0-based), consumed by the choice module's update
std::atomic<uint64_t> g_pick_set{0};   // the set it was meant for (0 = any: the lab verb)
std::atomic<int> g_pick_result{0};     // 1 done, -1 refused
std::atomic<bool> g_hide{false};       // lab: hide the game's subtitle and choice widgets
std::atomic<bool> g_hide_choices{false}, g_hide_subtitles{false};  // the cards are drawn instead
std::atomic<unsigned> g_choice_updates{0}, g_subtitle_updates{0};
uintptr_t g_hidden_entity = 0;  // the choice widget we hid (UI thread)

void snapshot(uintptr_t module) {
  ChoiceSnap s;
  const uint32_t n = choice_count(module);
  s.open = n > 0 && rd<int32_t>(module + kModPicked) < 0 && rd<uint8_t>(module + kModShown);
  s.highlighted = rd<int32_t>(module + kModHighlight);
  if (s.open) {
    const uintptr_t items = rd<uintptr_t>(module + kModItems);
    for (uint32_t i = 0; i < n && i < 32; ++i) {
      const uintptr_t vm = rd<uintptr_t>(items + i * 8);
      if (!vm || rd<uintptr_t>(vm) != base() + kChoiceItemVt) {
        s.open = false;  // a set we can't read whole stays the game's
        break;
      }
      s.items.push_back({utf16(rd<uintptr_t>(vm + kItemText)), rd<uint32_t>(vm + kItemFlags)});
    }
    if (s.items.empty()) s.open = false;
  }
  std::lock_guard lk(g_snap_mu);
  s.set = g_snap.set;
  if (s.open && (!g_snap.open || g_snap.items != s.items)) ++s.set;
  if (s.set != g_snap.set)
    ACO_LOG("dialog: choice set %llu: %zu choices", static_cast<unsigned long long>(s.set), s.items.size());
  g_snap = std::move(s);
}

void __fastcall choice_update_hook(uintptr_t module) {
  g_choice_updates.fetch_add(1, std::memory_order_relaxed);
  g_choice_update(module);
  if (module != choice_module()) return;
  const int n = g_pick.load();
  if (n >= 0) {
    uint64_t current;
    {
      std::lock_guard lk(g_snap_mu);
      current = g_snap.set;
    }
    const uint64_t want = g_pick_set.load();
    const bool ok = (!want || want == current) && uint32_t(n) < choice_count(module) &&
                    rd<int32_t>(module + kModPicked) < 0 && rd<uintptr_t>(rd<uintptr_t>(module + kModItems) + size_t(n) * 8);
    if (ok) {
      // What the game's own number-key path does after moving its list highlight: Confirm sets the
      // choice container's index and the picked index (+0x268), hides the widget and plays the
      // confirm sound. The dialogue's player-choice clip polls the picked index and branches.
      reinterpret_cast<ConfirmFn>(base() + kConfirm)(module, uint32_t(n));
      ACO_LOG("dialog: [ui thread %lu] picked choice %d of set %llu", GetCurrentThreadId(), n,
              static_cast<unsigned long long>(current));
      if (g_hidden_entity == rd<uintptr_t>(module + kModEntity)) g_hidden_entity = 0;  // Confirm hid it
    } else {
      ACO_LOG("dialog: pick %d for set %llu refused (current set %llu, %u offered)", n,
              static_cast<unsigned long long>(want), static_cast<unsigned long long>(current), choice_count(module));
    }
    g_pick_result.store(ok ? 1 : -1);
    g_pick.store(-1);
  }
  snapshot(module);
  const uintptr_t entity = rd<uintptr_t>(module + kModEntity);
  if (!entity) return;
  const bool hide = g_hide.load(std::memory_order_relaxed) || g_hide_choices.load(std::memory_order_relaxed);
  bool open;
  {
    std::lock_guard lk(g_snap_mu);
    open = g_snap.open;
  }
  if (hide && open) {
    reinterpret_cast<SetVisibleFn>(base() + kSetVisible)(entity, false, true);
    g_hidden_entity = entity;
  } else if (!hide && g_hidden_entity == entity) {
    // The cards went away (the phone left, the option went off) with this set still offered:
    // show the game's own widget again.
    if (open) {
      reinterpret_cast<SetVisibleFn>(base() + kSetVisible)(entity, true, true);
      ACO_LOG("dialog: the game's choice widget shown again");
    }
    g_hidden_entity = 0;
  }
}

void __fastcall subtitle_update_hook(uintptr_t module) {
  g_subtitle_updates.fetch_add(1, std::memory_order_relaxed);
  g_subtitle_update(module);
  const uintptr_t vm = deref(rd<uintptr_t>(module + kSubModViewModel));
  if (!vm || rd<uintptr_t>(vm) != base() + kSubtitleViewModelVt) return;
  // The view model's hidden flag (+0x3c); the module caches what it last set at +0x208.
  const bool want_hidden = g_hide.load(std::memory_order_relaxed) ||
                           g_hide_subtitles.load(std::memory_order_relaxed) || !rd<uint8_t>(module + 0x208);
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

std::atomic<bool> g_hooked{false}, g_choice_hooked{false}, g_subtitle_hooked{false};

// ---- the line ----
struct Line {
  bool ok = false;  // the manager was read
  std::string speaker, text;
  uint32_t id = 0;
  float duration = 0;
};
// Reads SubtitlesManager under its lock. tries = how many 1 ms waits for the lock (0 at Present:
// a busy lock keeps the last line).
bool read_line(Line* out, int tries) {
  const uintptr_t b = base();
  const uintptr_t mgr = rd<uintptr_t>(b + kSubtitlesManagerPtr);
  if (!mgr || rd<uintptr_t>(mgr) != b + kSubtitlesManagerVt) return false;
  auto* cs = reinterpret_cast<CRITICAL_SECTION*>(b + kSubtitlesLock);
  bool locked = TryEnterCriticalSection(cs);
  for (int i = 0; i < tries && !locked; ++i) {
    Sleep(1);
    locked = TryEnterCriticalSection(cs);
  }
  if (!locked) return false;
  out->text = utf16(rd<uintptr_t>(mgr + kSubText));
  out->speaker = utf16(rd<uintptr_t>(mgr + kSubSpeaker));
  out->id = rd<uint32_t>(mgr + kSubLineId);
  out->duration = rd<float>(mgr + kSubDuration);
  LeaveCriticalSection(cs);
  out->ok = true;
  return true;
}

// ---- the cards (render thread) ----
std::atomic<int> g_force{-1};  // lab: 1 cards without a phone, 0 never, -1 from the option and the phone
struct Test {
  bool on = false;
  int n = 4;
  int orient = -1;  // -1 from the viewport, 0 landscape, 1 portrait
  int hand = -1;    // -1 from the viewport, 0 right/both, 1 left
} g_test;
std::mutex g_state_mu;  // g_test, g_status
std::atomic<uint64_t> g_items_set{0};  // the set whose items the phone has (0 = none)
std::atomic<bool> g_cards_on{false};   // the cards replace the game's dialogue UI now
std::atomic<bool> g_choices_drawn{false};
Line g_line;  // render thread
ui::DrawList g_list;
uint64_t g_list_frame = 0, g_present_n = 0;
struct Status {
  bool active = false, visible = false, covered = true;
  uint64_t set = 0;
  size_t cards = 0;
  std::string regions, why = "off";
  float px_per_pt = 0, frame[2] = {}, map[4] = {};
} g_status;

const char* kTestChoices[] = {
    "<font face='DINPro_Bold'>I would like to begin the tour.</font>",
    "Who are you?",
    "What do you think of this place?",
    "Tell me about the philosophers who argue here, and why the Athenians listen to them for hours.",
    "Goodbye.",
    "What is the Stoa Poikile?",
};
const uint32_t kTestFlags[] = {0x51, 0x52, 0x50, 0x50, 0x50, 0x50};

bool has_word(const std::string& list, const char* word) {
  const size_t n = strlen(word);
  for (size_t i = 0; i <= list.size();) {
    size_t e = list.find(',', i);
    if (e == std::string::npos) e = list.size();
    if (e - i == n && list.compare(i, n, word) == 0) return true;
    i = e + 1;
  }
  return false;
}

// Where the frame sits in the phone's video (fractions), and the phone's points in frame pixels.
// The frame is fitted into the video and centred: the phone letterboxes a 16:9 stream in portrait
// (layout "rotation": "fit"), and gamescope centres a window held smaller than the stream (the
// 16:9 dialogue box in a portrait stream, [touch] dialog_portrait). Equal shapes map 1:1.
struct Mapping {
  float fx = 0, fy = 0, fw = 1, fh = 1;
};
// stereo: each eye is half the presented picture; wide: that picture is two frames wide (sbs).
ui::Metrics metrics_for(const TouchView* v, const Test& t, float W, float H, bool stereo, bool wide, Mapping* map) {
  const bool portrait_test = t.on && t.orient >= 0;
  const int hand = t.on ? t.hand : -1;
  if (!v || v->orientation.empty() || !(v->video[2] > 0) || !(v->video[3] > 0)) {
    *map = {};
    return ui::default_metrics(W, H, portrait_test && t.orient == 1, hand == 1);
  }
  const float va = v->video[2] / v->video[3], fa = (wide ? 2 * W : W) / H;
  Mapping mp;
  if (fa >= va) mp.fw = 1, mp.fh = va / fa, mp.fy = (1 - mp.fh) * 0.5f;
  else mp.fh = 1, mp.fw = fa / va, mp.fx = (1 - mp.fw) * 0.5f;
  *map = mp;
  ui::Metrics m;
  m.frame_w = W;
  m.frame_h = H;
  m.px_per_pt = H / (v->video[3] * mp.fh);
  m.portrait = portrait_test ? t.orient == 1 : v->orientation == "portrait";
  m.left_hand = hand >= 0 ? hand == 1 : v->hand == "left";
  // The safe area: points -> fractions of the video -> of the frame -> pixels.
  auto fx = [&](float pt) { return ((pt - v->video[0]) / v->video[2] - mp.fx) / mp.fw; };
  auto fy = [&](float pt) { return ((pt - v->video[1]) / v->video[3] - mp.fy) / mp.fh; };
  float x0 = std::clamp(fx(v->safe[0]), 0.0f, 1.0f), x1 = std::clamp(fx(v->safe[0] + v->safe[2]), 0.0f, 1.0f);
  float y0 = std::clamp(fy(v->safe[1]), 0.0f, 1.0f), y1 = std::clamp(fy(v->safe[1] + v->safe[3]), 0.0f, 1.0f);
  if (!(v->safe[2] > 0) || x1 <= x0 || y1 <= y0) x0 = y0 = 0, x1 = y1 = 1;
  if (stereo) x0 = 0, x1 = 1;  // each eye is half the picture; keep its whole width
  m.safe = {x0 * W, y0 * H, (x1 - x0) * W, (y1 - y0) * H};
  return m;
}

void fmt_region(std::string& out, const char* kind, float x, float y, float w, float h, const char* extra) {
  x = std::clamp(x, 0.0f, 1.0f), y = std::clamp(y, 0.0f, 1.0f);
  w = std::clamp(w, 0.0f, 1.0f - x), h = std::clamp(h, 0.0f, 1.0f - y);
  char b[256];
  snprintf(b, sizeof(b), "%s{\"kind\":\"%s\",\"x\":%.5f,\"y\":%.5f,\"w\":%.5f,\"h\":%.5f%s}", out.empty() ? "" : ",", kind,
           x, y, w, h, extra);
  out += b;
}

// One card's or the subtitle's rectangle (frame pixels) in video fractions; eye 1 = the right half.
void to_video(const ui::Rect& r, float W, float H, const Mapping& mp, bool stereo, int eye, float* o) {
  float x = r.x / W, w = r.w / W;
  if (stereo) x = (eye + x) * 0.5f, w *= 0.5f;
  o[0] = mp.fx + x * mp.fw;
  o[1] = mp.fy + r.y / H * mp.fh;
  o[2] = w * mp.fw;
  o[3] = r.h / H * mp.fh;
}

bool cards_wanted(const TouchView* v, std::string* why) {
  const int f = g_force.load();
  if (f == 0) return *why = "forced off", false;
  if (!sigs_ok() || !g_choice_hooked.load() || !g_subtitle_hooked.load()) return *why = "not hooked", false;
  if (!ui::fonts_ready()) return *why = "no fonts", false;
  if (f == 1) return *why = "forced on", true;
  if (!config().touch_dialog_cards) return *why = "[touch] dialog_cards=off", false;
  if (!v || v->orientation.empty()) return *why = "no phone", false;
  if (!v->items) return *why = "the phone does not press items", false;
  return *why = "on", true;
}

void overlay(ID3D11Device* dev, ID3D11DeviceContext* imm, ID3D11Texture2D* eye_image, int) {
  if (g_list_frame == g_present_n && !g_list.empty()) ui::render(dev, imm, eye_image, g_list);
}

void update_cards(IDXGISwapChain* sc) {
  ++g_present_n;
  TouchView view;
  const bool have_view = quiver_touch_view(&view);
  std::string why;
  const bool active = cards_wanted(have_view ? &view : nullptr, &why);
  bool test_on;
  Test test;
  {
    std::lock_guard lk(g_state_mu);
    test = g_test;
    test_on = g_test.on;
  }
  // The content: the game's line and choices, or the lab's test set.
  ChoiceSnap snap;
  {
    std::lock_guard lk(g_snap_mu);
    snap = g_snap;
  }
  Line line;
  if (read_line(&line, 0)) g_line = line;
  line = g_line;
  std::vector<ui::Card> cards;
  ui::Subtitle sub;
  uint64_t set = snap.set;
  if (test_on) {
    for (int i = 0; i < test.n && i < int(std::size(kTestChoices)); ++i) {
      ui::Card c;
      c.text = ui::decode_ui_text(kTestChoices[i]);
      c.important = kTestFlags[i] & kFlagImportant;
      c.seen = kTestFlags[i] & kFlagSeen;
      c.highlighted = i == 2;
      cards.push_back(c);
    }
    sub.speaker = U"ASPASIA";
    sub.text = ui::utf32("Where else could you find philosophers, merchants and politicians arguing in the same square?");
    set = 1000000 + uint64_t(test.n);
  } else {
    if (snap.open)
      for (size_t i = 0; i < snap.items.size(); ++i) {
        ui::Card c;
        c.text = ui::decode_ui_text(snap.items[i].text);
        c.important = snap.items[i].flags & kFlagImportant;
        c.seen = snap.items[i].flags & kFlagSeen;
        // No mark for the game's highlighted option: it is the keyboard/controller focus (the first
        // choice by default), meaningless on touch, and it read as a selection on the phone.
        c.highlighted = false;
        cards.push_back(c);
      }
    sub.speaker = ui::decode_ui_text(line.speaker);
    sub.text = ui::decode_ui_text(line.text);
  }
  // Text the fonts can't draw (a CJK or Arabic game language) keeps the game's own UI.
  bool cover_choices = true;
  for (const auto& c : cards) cover_choices = cover_choices && ui::fonts_cover(c.text);
  const bool cover_line = ui::fonts_cover(sub.text) && ui::fonts_cover(sub.speaker);
  g_hide_choices.store(active && cover_choices && !test_on);
  g_hide_subtitles.store(active && cover_line && !test_on);
  // Drawn while the world is up: not over a menu, the map or a loading screen.
  std::string ctx;
  const bool ctx_said = quiver_touch_context_said(&ctx);
  const bool world = !ctx_said || has_word(ctx, "dialog") || ctx.rfind("explore", 0) == 0;
  const bool visible = (active || test_on) && world;
  g_cards_on.store(active && (cover_choices || cover_line));
  DXGI_SWAP_CHAIN_DESC d{};
  sc->GetDesc(&d);
  // The presented frame's size: the window's, also while the game renders portrait dialogue's
  // 16:9 frame (core/vswap.h).
  UINT rw = d.BufferDesc.Width, rh = d.BufferDesc.Height;
  if (vswap_active()) vswap_real_size(sc, &rw, &rh);
  const float W = float(rw), H = float(rh);
  const bool stereo = stereo_active();
  Mapping mp;
  const ui::Metrics m = metrics_for(have_view ? &view : nullptr, test, W, H, stereo, stereo && stereo_wide(sc), &mp);
  g_list.clear();
  ui::Placed placed;
  const bool draw_choices = visible && !cards.empty() && (cover_choices || test_on);
  const bool draw_line = visible && !sub.text.empty() && (cover_line || test_on);
  g_choices_drawn.store(draw_choices && !test_on);
  if ((draw_choices || draw_line) && W > 0 && H > 0)
    placed = ui::draw_dialogue(g_list, m, draw_choices ? cards : std::vector<ui::Card>{}, draw_line ? &sub : nullptr);
  g_list_frame = g_present_n;
  // The phone's regions: one item per card, and the subtitle (its widgets keep out of it).
  std::string regions;
  if (placed.cards.size() || placed.subtitle.w > 0) {
    char extra[128];
    const float radius = std::clamp(placed.radius_px / H * mp.fh, 0.0f, 0.5f);
    for (int eye = 0; eye < (stereo ? 2 : 1); ++eye) {
      for (size_t i = 0; i < placed.cards.size(); ++i) {
        float r[4];
        to_video(placed.cards[i], W, H, mp, stereo, eye, r);
        snprintf(extra, sizeof(extra), ",\"id\":\"dlg.c%llu.%zu%s\",\"value\":%zu,\"radius\":%.4f",
                 static_cast<unsigned long long>(set), i + 1, eye ? ".r" : "", i + 1, radius);
        fmt_region(regions, "item", r[0], r[1], r[2], r[3], extra);
      }
      if (placed.subtitle.w > 0) {
        float r[4];
        to_video(placed.subtitle, W, H, mp, stereo, eye, r);
        fmt_region(regions, "subtitle", r[0], r[1], r[2], r[3], "");
      }
    }
  }
  g_items_set.store(placed.cards.empty() ? 0 : set);
  // Items only to a phone that presses them; the lab's forced cards send them for `quiver touch
  // status` (a phone without items treats them as hud regions).
  quiver_touch_ui_set("dialog", visible ? regions : std::string());
  if (!stereo && !g_list.empty()) {
    ID3D11Texture2D* bb = nullptr;
    if ((bb = vswap_frame(sc))) {
      ID3D11Device* dev = nullptr;
      bb->GetDevice(&dev);
      ID3D11DeviceContext* imm = nullptr;
      if (dev) dev->GetImmediateContext(&imm);
      if (imm) ui::render(dev, imm, bb, g_list);
      if (imm) imm->Release();
      if (dev) dev->Release();
      bb->Release();
    }
  }
  std::lock_guard lk(g_state_mu);
  const bool changed = g_status.active != active || g_status.visible != visible || g_status.set != set ||
                       g_status.cards != placed.cards.size();
  g_status.active = active;
  g_status.visible = visible;
  g_status.covered = cover_choices && cover_line;
  g_status.set = set;
  g_status.cards = placed.cards.size();
  g_status.regions = regions;
  g_status.why = why;
  g_status.px_per_pt = m.px_per_pt;
  g_status.frame[0] = W, g_status.frame[1] = H;
  g_status.map[0] = mp.fx, g_status.map[1] = mp.fy, g_status.map[2] = mp.fw, g_status.map[3] = mp.fh;
  if (changed)
    ACO_LOG("dialog: cards %s (%s), %s, set %llu, %zu cards%s, %.2f px/pt%s", active ? "on" : "off", why.c_str(),
            visible ? "drawn" : "not drawn", static_cast<unsigned long long>(set), placed.cards.size(),
            placed.subtitle.w > 0 ? " + subtitle" : "", m.px_per_pt, (cover_choices && cover_line) ? "" : ", text not covered");
}

// ---- the phone's taps: dlg.c<set>.<n>[.r] (SDK thread) ----
bool on_action(const char* id, int phase, float, float, float) {
  if (strncmp(id, "dlg.c", 5) != 0) return false;
  char* e = nullptr;
  const unsigned long long set = strtoull(id + 5, &e, 10);
  if (!e || *e != '.') return true;
  const long n = strtol(e + 1, &e, 10);
  if (phase != 2) return true;  // the phone sends Press then Release on a lift inside the card
  if (!set || set != g_items_set.load() || n < 1) {
    ACO_LOG("dialog: tap %s dropped (the phone has set %llu)", id, static_cast<unsigned long long>(g_items_set.load()));
    return true;
  }
  if (set >= 1000000) {
    ACO_LOG("dialog: tap %s on the lab's test set", id);
    return true;
  }
  g_pick_result.store(0);
  g_pick_set.store(set);
  g_pick.store(int(n - 1));
  ACO_LOG("dialog: tap %s -> choice %ld", id, n);
  return true;
}

// Aegis's refinement of the screen context (core/screen.h): `dialog_cards` while the cards replace
// the game's dialogue UI, `dialog_game` while the game's own shows. A set of choices with the HUD's
// compass still up (a moment the detector reads as explore) is dialogue too.
std::string context_filter(const std::string& d) {
  const bool cards = g_cards_on.load();
  if (d == "dialog") return cards ? "dialog,dialog_cards" : "dialog,dialog_game";
  if (cards && g_choices_drawn.load() && d.rfind("explore", 0) == 0) return "dialog,dialog_cards";
  return d;
}

// ---- the verb ----
std::string line_json() {
  Line l;
  if (!rd<uintptr_t>(base() + kSubtitlesManagerPtr)) return "null";
  if (!read_line(&l, 200)) return "{\"error\":\"subtitle lock busy or no manager\"}";
  char extra[96];
  snprintf(extra, sizeof(extra), ",\"id\":%u,\"duration\":%.3f}", l.id, l.duration);
  return "{\"visible\":" + std::string(l.text.empty() ? "false" : "true") + ",\"speaker\":" + json_str(l.speaker) +
         ",\"text\":" + json_str(l.text) + extra;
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

std::string cards_json() {
  std::lock_guard lk(g_state_mu);
  char b[320];
  snprintf(b, sizeof(b),
           "{\"active\":%s,\"why\":%s,\"visible\":%s,\"covered\":%s,\"set\":%llu,\"cards\":%zu,\"px_per_pt\":%.3f,"
           "\"frame\":[%.0f,%.0f],\"in_video\":[%.4f,%.4f,%.4f,%.4f],\"force\":%d,\"test\":%s,",
           g_status.active ? "true" : "false", json_str(g_status.why).c_str(), g_status.visible ? "true" : "false",
           g_status.covered ? "true" : "false", static_cast<unsigned long long>(g_status.set), g_status.cards,
           g_status.px_per_pt, g_status.frame[0], g_status.frame[1], g_status.map[0], g_status.map[1], g_status.map[2],
           g_status.map[3], g_force.load(), g_test.on ? "true" : "false");
  return std::string(b) + "\"regions\":[" + g_status.regions + "]}";
}

std::string cards_verb(const std::vector<std::string>& a, bool& ok) {
  // dialog cards [on|off|auto | test [n] [landscape|portrait|auto] [left|right|auto] | test off | tap <n>]
  if (a.size() >= 2 && (a[1] == "on" || a[1] == "off" || a[1] == "auto")) {
    g_force.store(a[1] == "on" ? 1 : a[1] == "off" ? 0 : -1);
  } else if (a.size() >= 2 && a[1] == "test") {
    std::lock_guard lk(g_state_mu);
    if (a.size() >= 3 && a[2] == "off") {
      g_test.on = false;
    } else {
      g_test.on = true;
      g_test.n = a.size() >= 3 ? std::clamp(atoi(a[2].c_str()), 0, int(std::size(kTestChoices))) : 4;
      g_test.orient = a.size() >= 4 ? (a[3] == "portrait" ? 1 : a[3] == "landscape" ? 0 : -1) : -1;
      g_test.hand = a.size() >= 5 ? (a[4] == "left" ? 1 : a[4] == "right" ? 0 : -1) : -1;
    }
  } else if (a.size() >= 3 && a[1] == "tap") {
    const std::string id = "dlg.c" + std::to_string(g_items_set.load()) + "." + a[2];
    on_action(id.c_str(), 1, 0, -1, -1);
    on_action(id.c_str(), 2, 0, -1, -1);
    for (int i = 0; i < 150 && g_pick.load() >= 0; ++i) Sleep(10);
    if (g_pick.load() >= 0) return lab_error(ok, "the choice module did not update");
    return "{\"tapped\":" + json_str(id) + ",\"result\":" + std::to_string(g_pick_result.load()) + "}";
  } else if (a.size() >= 2) {
    return lab_error(ok, "dialog cards [on|off|auto | test [n] [landscape|portrait] [left|right] | test off | tap <n>]");
  }
  if (a.size() >= 2) wait_presents(3, 3000);
  return cards_json();
}

std::string verb(const std::vector<std::string>& a, bool& ok) {
  if (!sigs_ok()) return lab_error(ok, "ACOdyssey.exe 1.5.6 signatures do not match");
  if (!a.empty() && a[0] == "cards") return cards_verb(a, ok);
  if (!a.empty() && a[0] == "pick") {
    if (a.size() < 2) return lab_error(ok, "dialog pick <n> (0-based)");
    if (!g_choice_hooked.load()) return lab_error(ok, "the choice module update is not hooked");
    const uintptr_t m = choice_module();
    if (!m || !choice_count(m)) return lab_error(ok, "no choices are offered");
    g_pick_result.store(0);
    g_pick_set.store(0);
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
         std::to_string(g_subtitle_updates.load()) + "],\"cards\":" + cards_json() + "}";
}

void install_hooks() {
  if (g_hooked.load()) return;
  static unsigned tries = 0;
  if (++tries % 60) return;  // a second or two between attempts until the engine's HUD is up
  if (!sigs_ok()) return;
  if (!rd<uintptr_t>(base() + kSubtitlesManagerPtr)) return;
  const bool c = hook_slot(kChoiceModuleVt, kChoiceUpdate, reinterpret_cast<void*>(&choice_update_hook), &g_choice_update);
  const bool s =
      hook_slot(kSubtitleModuleVt, kSubtitleUpdate, reinterpret_cast<void*>(&subtitle_update_hook), &g_subtitle_update);
  g_choice_hooked.store(c);
  g_subtitle_hooked.store(s);
  g_hooked.store(true);
  ACO_LOG("dialog: HUD update hooks: choices %s, subtitles %s", c ? "on" : "off", s ? "on" : "off");
}

}  // namespace

void dialogue_init() {
  quiver_touch_on_action(on_action);
  screen_set_context_filter(context_filter);
  stereo_set_overlay(overlay);
  if (lab_active()) lab_verb("dialog", verb);
}

bool dialogue_speaker(std::string* out) {
  if (!g_hooked.load()) return false;
  *out = g_line.text.empty() ? std::string() : g_line.speaker;
  return true;
}

void dialogue_on_present(IDXGISwapChain* sc) {
  // The hooks go in once the option is on (or in the lab); they only copy and hide.
  if (!lab_active() && !config().touch_dialog_cards && !g_hooked.load()) return;
  install_hooks();
  if (!g_hooked.load()) return;
  update_cards(sc);
}

}  // namespace aco

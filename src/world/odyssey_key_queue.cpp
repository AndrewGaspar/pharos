#include "world/odyssey_key_queue.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace aco::odyssey_key_queue {
namespace {
using Address = uintptr_t;
const Address base = reinterpret_cast<Address>(GetModuleHandleW(nullptr));
struct Key {
  unsigned char mask;
  USHORT scan;
  USHORT vk;
};
// Shift (left, scan 0x2a) and C (0x2e) are held only by the option-gated parkour walk, and Shift
// also by the move stick pushed hard (set_run, world/stick_run.h).
constexpr Key keys[]{{1, 0x11, 'W'},  {2, 0x1e, 'A'},        {4, 0x1f, 'S'}, {8, 0x20, 'D'},
                     {16, 0x39, VK_SPACE}, {32, 0x2a, VK_SHIFT}, {64, 0x2e, 'C'}};
constexpr UINT producer = 0x9d6e90;
std::mutex lock;
std::atomic<HWND> game_window{};
// Every subclass keeps the handler it actually replaced, including when an
// older swapchain window remains alive and other handlers are stacked above us.
struct Observer { WNDPROC previous{}; bool destroying{}; };
std::unordered_map<HWND, Observer> observers;
unsigned wanted{}, owned{};
constexpr unsigned kShift = 32;
const Key& shift_key = keys[5];
bool run{};  // set_run: Left Shift wanted beside the walk's keys (never while a walk is active)
unsigned target() { return wanted | (run ? kShift : 0); }
Address owned_queue{};
bool posted{}, retry{}, active{};
std::atomic<bool> lost_focus{};

UINT wakeup() {
  static const UINT message = RegisterWindowMessageW(L"Aegis.UpdateDiscoveryWalkKeys");
  return message;
}

bool readable(Address address, size_t n) {
  MEMORY_BASIC_INFORMATION page{};
  return address && VirtualQuery(reinterpret_cast<void*>(address), &page, sizeof(page)) &&
         page.State == MEM_COMMIT && !(page.Protect & (PAGE_NOACCESS | PAGE_GUARD)) && n <= page.RegionSize &&
         address - reinterpret_cast<Address>(page.BaseAddress) <= page.RegionSize - n;
}

template <size_t N>
bool matches(Address rva, const unsigned char (&signature)[N]) {
  return readable(base + rva, N) && !std::memcmp(reinterpret_cast<const void*>(base + rva), signature, N);
}

bool compatible() {
  // Odyssey 1.5.6. The WM_INPUT branch checks GetRawInputData's byte count,
  // passes its RAWINPUT to the producer and returns to the window procedure.
  const unsigned char window_call[]{0x48, 0x8b, 0xcb, 0xe8, 0xfe, 0x4b, 0x2e,
                                    0xfd, 0xe9, 0x2f, 0x04, 0x00, 0x00};
  const unsigned char entry[]{0xe9, 0xab, 0x05, 0x75, 0x09, 0xcc, 0xcc, 0xcc};
  const unsigned char key_branch[]{0x8b, 0x03, 0x83, 0xf8, 0x01, 0x75, 0x47};
  const unsigned char translate[]{0xe8, 0x49, 0x27, 0x88, 0xf6, 0x3c, 0xff};
  return matches(0x36f228a, window_call) && matches(producer, entry) && matches(0xa1274c3, key_branch) &&
         matches(0xa146712, translate);
}

Address keyboard_queue() {
  static const bool game_supported = compatible();
  if (!game_supported || !readable(base + 0x56c02e0, sizeof(Address)) || !readable(base + 0x4991d90, 1))
    return 0;
  const auto queue = *reinterpret_cast<const Address*>(base + 0x56c02e0);
  // 0x9c40c0 constructs the keyboard queue (+8) and RAWINPUT record pool (+0x38).
  return readable(queue, 0x40) && *reinterpret_cast<const Address*>(queue + 0x38) == base + 0x4097930 &&
         *reinterpret_cast<const Address*>(queue + 8) &&
         *reinterpret_cast<const unsigned char*>(base + 0x4991d90) ? queue : 0;
}

bool physical(const Key& key) {
  const auto mapped = MapVirtualKeyExW(key.scan, MAPVK_VSC_TO_VK_EX, GetKeyboardLayout(0));
  return (GetAsyncKeyState(mapped ? static_cast<int>(mapped) : key.vk) & 0x8000) != 0;
}

void transition(const Key& key, bool down) {
  // The stock producer copies the 48-byte RAWINPUT storage and adds its QPC
  // timestamp. Its keyboard consumer uses MakeCode and Flags from RAWKEYBOARD.
  static_assert(sizeof(RAWINPUT) == 48 && offsetof(RAWINPUT, data.keyboard) == 24);
  RAWINPUT input{};
  input.header.dwType = RIM_TYPEKEYBOARD;
  input.header.dwSize = sizeof(RAWINPUTHEADER) + sizeof(RAWKEYBOARD);
  input.header.wParam = RIM_INPUT;
  input.data.keyboard.MakeCode = key.scan;
  input.data.keyboard.Flags = down ? RI_KEY_MAKE : RI_KEY_BREAK;
  input.data.keyboard.VKey = key.vk;
  input.data.keyboard.Message = down ? WM_KEYDOWN : WM_KEYUP;
  reinterpret_cast<void (*)(const RAWINPUT*)>(base + producer)(&input);
}

// Called under lock, exclusively by the observed game's window procedure.
void apply() {
  const Address queue = keyboard_queue();
  if (!queue) {
    wanted = 0;
    run = false;
    retry = owned != 0;
    return;
  }
  if (queue != owned_queue) owned = 0;
  owned_queue = queue;
  // The game's upcoming raw key-up or repeat owns a physically held direction.
  for (const auto& key : keys) {
    if (!(owned & key.mask) || (target() & key.mask)) continue;
    if (!physical(key)) transition(key, false);
    owned &= ~key.mask;
  }
  for (const auto& key : keys) {
    if (!(target() & key.mask) || (owned & key.mask) || physical(key)) continue;
    transition(key, true);
    owned |= key.mask;
  }
}

bool schedule() {
  if (posted || target() == owned) return true;
  const auto message = wakeup();
  const HWND window = game_window.load();
  posted = window && message && PostMessageW(window, message, 0, 0);
  retry = !posted;
  return posted;
}

bool focused(HWND window) {
  if (!window || GetForegroundWindow() != GetAncestor(window, GA_ROOT)) return false;
  GUITHREADINFO info{};
  info.cbSize = sizeof(info);
  const DWORD thread = GetWindowThreadProcessId(window, nullptr);
  return thread && GetGUIThreadInfo(thread, &info) &&
         (window == info.hwndFocus || (info.hwndFocus && IsChild(window, info.hwndFocus)));
}

void interrupt_route() {
  if (active) lost_focus.store(true);
  wanted = 0;
  run = false;
}

LRESULT CALLBACK key_proc(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
  WNDPROC previous{};
  const UINT wake = wakeup();
  const bool dispatch = wake && msg == wake;
  {
    std::lock_guard guard(lock);
    const auto it = observers.find(window);
    if (it != observers.end()) {
      previous = it->second.previous;
      if (msg == WM_NCDESTROY) it->second.destroying = true;
    }
    if (window == game_window.load()) {
      const bool leaving = msg == WM_KILLFOCUS || msg == WM_NCDESTROY || (msg == WM_ACTIVATEAPP && !wp);
      if (dispatch || leaving || retry) {
        posted = retry = false;
        if (leaving || (target() && !focused(window))) interrupt_route();
        if (target() != owned) apply();
        if (msg == WM_NCDESTROY) game_window.store(nullptr);
      }
    }
  }
  if (dispatch) return 0;
  const LRESULT result = previous ? CallWindowProcW(previous, window, msg, wp, lp) : DefWindowProcW(window, msg, wp, lp);
  if (msg == WM_NCDESTROY) {
    std::lock_guard guard(lock);
    observers.erase(window);
  }
  return result;
}
}  // namespace

void attach(HWND window) {
  if (!window || game_window.load() == window) return;
  DWORD pid{};
  if (!GetWindowThreadProcessId(window, &pid) || pid != GetCurrentProcessId()) return;
  std::lock_guard guard(lock);
  const HWND old = game_window.load();
  // A secondary, unfocused swapchain must not steal keyboard ownership.
  if (old == window || (old && !focused(window))) return;
  auto [it, fresh] = observers.try_emplace(window);
  if (fresh) {
    it->second.previous = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(key_proc)));
    if (!it->second.previous) {
      observers.erase(it);
      return;
    }
  } else if (it->second.destroying) {
    return;
  }
  if (old) interrupt_route();
  game_window.store(window);
  posted = retry = false;
  schedule();  // drain any remaining owned releases on the new window's thread
}

void begin() {
  std::lock_guard guard(lock);
  active = true;
  run = false;  // the walk owns the queue's keys
  const HWND window = game_window.load();
  lost_focus.store(window && !focused(window));
}

bool interrupted() {
  return lost_focus.load();
}

bool set(float right, float forward, bool jump, unsigned modifiers) {
  if (!std::isfinite(right) || !std::isfinite(forward)) {
    stop();
    return false;
  }
  unsigned next = 0;
  const auto major = std::max(std::abs(right), std::abs(forward));
  if (major > 0.001f) {
    const float edge = major * 0.41421356f;  // tan(pi/8), nearest keyboard octant
    if (std::abs(right) >= edge) next |= right > 0 ? 8 : 2;
    if (std::abs(forward) >= edge) next |= forward > 0 ? 1 : 4;
  }
  if (jump) next |= 16;
  if (modifiers & kParkourUp) next |= 32;
  if (modifiers & kParkourDown) next |= 64;
  std::lock_guard guard(lock);
  const HWND window = game_window.load();
  if (lost_focus.load() || (window && !focused(window))) {
    interrupt_route();
    schedule();
    return true;  // focus loss cancels the route; it never selects the stick fallback
  }
  if (!window || !keyboard_queue()) {
    wanted = 0;
    schedule();
    return false;
  }
  wanted = next;
  return schedule();
}

void stop() {
  std::lock_guard guard(lock);
  active = false;
  wanted = 0;
  schedule();
}
}  // namespace aco::odyssey_key_queue

namespace aco::odyssey_key_queue {
bool set_run(bool on) {
  std::lock_guard guard(lock);
  if (!on) {
    run = false;
    schedule();
    return true;
  }
  const HWND window = game_window.load();
  if (active || !window || !focused(window) || !keyboard_queue()) {
    run = false;
    schedule();
    return false;
  }
  run = true;
  return schedule();
}

void run_tick() {
  std::lock_guard guard(lock);
  if (!run) return;
  if (owned & kShift) {
    // The player holds Shift too (the climb layer's Climb up): the game's raw key-up will be the
    // player's, so the queue gives up its claim without a release of its own.
    if (physical(shift_key)) owned &= ~kShift;
  } else if (!physical(shift_key)) {
    schedule();  // pressed again once the player's Shift is up
  }
}

unsigned run_state() {
  std::lock_guard guard(lock);
  return (run ? 1u : 0u) | ((owned & kShift) ? 2u : 0u) | (physical(shift_key) ? 4u : 0u);
}
}  // namespace aco::odyssey_key_queue

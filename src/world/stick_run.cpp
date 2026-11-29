#include "world/stick_run.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include "core/config.h"
#include "core/d3d11_title.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/quiver.h"
#include "world/odyssey_key_queue.h"
#include "world/walk_to.h"

namespace aco {
namespace {

constexpr float kPress = 0.9f, kLetGo = 0.8f;  // the deflection, 0..1
constexpr ULONGLONG kQuietMs = 300;            // no Value for this long: let go

std::mutex g_mu;
bool g_down = false;        // between the stick's Press and Release
bool g_hard = false;        // the deflection's hysteresis: past kPress, not yet under kLetGo
float g_mag = 0;            // the last Value's deflection
ULONGLONG g_value_at = 0;   // the last Press or Value
bool g_held = false;        // Aegis asked the queue for Shift
bool g_refused = false;     // the queue refused it (logged once until it is held again)
unsigned g_presses = 0, g_values = 0, g_holds = 0;
std::string g_why = "none";  // why Shift was last let go

// The phone's contexts allow it: explore (with climb or hud_game), not a station's view (a push there
// closes the view, world/station.h).
bool context_ok() {
  std::string ctx;
  if (!quiver_touch_context_said(&ctx)) return false;
  if (ctx.rfind("explore", 0) != 0) return false;
  return ctx.find("station") == std::string::npos;
}

// The chord's keys part: W, A, S or D down in the keyboard state Windows (Wine) keeps, which is
// what the host's injected keys from the phone (and a physical keyboard) set. The keyboard queue's own
// keys go straight to the game's raw-input producer and never show here. By scan code, so a non-QWERTY
// layout reads the same keys the phone presses (evdev KEY_W/A/S/D).
bool chord_keys_held() {
  const HKL layout = GetKeyboardLayout(0);
  for (UINT scan : {0x11u, 0x1eu, 0x1fu, 0x20u}) {
    const UINT vk = MapVirtualKeyExW(scan, MAPVK_VSC_TO_VK_EX, layout);
    if (vk && (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000)) return true;
  }
  return false;
}

// Under g_mu. Holds or lets go of Shift as the stick and the game's state say.
void decide(ULONGLONG now) {
  const char* why = nullptr;
  if (!config().touch_stick_run) why = "stick_run off";
  else if (!g_down) why = "released";
  else if (!g_hard) why = "eased off";
  // The phone sends a Value only when the thumb moves, so a thumb pinned at the rim goes quiet. While
  // the chord's keys are held the thumb is still down (they come up with it), so the quiet only counts
  // once none is: a lost Release.
  else if (now - g_value_at > kQuietMs && !chord_keys_held()) why = "no Value for 300 ms and no W/A/S/D held";
  else if (walk_active()) why = "a walk started";
  else if (!context_ok()) why = "not in explore";
  if (g_held && !(odyssey_key_queue::run_state() & 1)) {
    // The queue let go by itself: a focus loss, a walk's begin() or a lost queue.
    g_held = false;
    g_why = "dropped by the queue (focus, a walk or no queue)";
    ACO_LOG("stick_run: Shift let go (%s)", g_why.c_str());
  }
  if (why) {
    if (g_held) {
      odyssey_key_queue::set_run(false);
      g_held = false;
      g_why = why;
      ACO_LOG("stick_run: Shift let go (%s; %.2f)", why, g_mag);
    }
    g_refused = false;
    return;
  }
  if (g_held) return;
  if (odyssey_key_queue::set_run(true)) {
    g_held = true;
    g_refused = false;
    ++g_holds;
    ACO_LOG("stick_run: Shift held (%.2f)", g_mag);
  } else if (!g_refused) {
    g_refused = true;
    ACO_LOG("stick_run: Shift refused by the keyboard queue (a walk, no focus or no queue)");
  }
}

bool on_touch(const char* id, int phase, float value, float x, float y) {
  if (strcmp(id, "dt.move")) return false;
  std::lock_guard lk(g_mu);
  const ULONGLONG now = GetTickCount64();
  if (phase == 1) {  // Press: the thumb lands, the stick at its centre
    g_down = true;
    g_hard = false;
    g_mag = 0;
    g_value_at = now;
    ++g_presses;
  } else if (phase == 2) {  // Release: the thumb lifts
    g_down = false;
    g_hard = false;
    g_mag = 0;
  } else if (phase == 3) {
    // A Value without a point is an older phone's (value = x only): no deflection to read.
    if (x < 0 || y < 0 || !std::isfinite(value)) return true;
    // Values without a Press (a Press lost, or the mod restarted mid-push) count as a push.
    g_down = true;
    g_mag = std::clamp(value, 0.0f, 1.0f);
    g_value_at = now;
    ++g_values;
    if (g_mag >= kPress) g_hard = true;
    else if (g_mag < kLetGo) g_hard = false;
  }
  decide(now);
  return true;
}

std::string status_json() {
  std::lock_guard lk(g_mu);
  const unsigned q = odyssey_key_queue::run_state();
  const ULONGLONG now = GetTickCount64();
  char b[512];
  snprintf(b, sizeof(b),
           "{\"on\":%s,\"down\":%s,\"hard\":%s,\"mag\":%.3f,\"since_value_ms\":%llu,\"held\":%s,\"keys\":%s,"
           "\"queue\":{\"wanted\":%s,\"owned\":%s,\"physical\":%s},\"presses\":%u,\"values\":%u,\"holds\":%u,"
           "\"last_let_go\":\"%s\"}",
           config().touch_stick_run ? "true" : "false", g_down ? "true" : "false", g_hard ? "true" : "false", g_mag,
           static_cast<unsigned long long>(g_value_at ? now - g_value_at : 0), g_held ? "true" : "false", chord_keys_held() ? "true" : "false",
           q & 1 ? "true" : "false", q & 2 ? "true" : "false", q & 4 ? "true" : "false", g_presses, g_values,
           g_holds, g_why.c_str());
  return b;
}

}  // namespace

void stick_run_init() {
  if (title::origins) return;
  quiver_touch_on_action(on_touch);
  if (!lab_active()) return;
  // stick_run: the stick as Aegis last heard it, and whether the queue holds Shift.
  lab_verb("stick_run", [](const std::vector<std::string>&, bool&) -> std::string { return status_json(); });
}

void stick_run_on_present() {
  if (title::origins) return;
  {
    std::lock_guard lk(g_mu);
    if (g_held || g_down) decide(GetTickCount64());
  }
  odyssey_key_queue::run_tick();
}

}  // namespace aco

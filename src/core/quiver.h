#pragma once

#include <string>

struct quiver_mod;

namespace aco {

// Quiver mod SDK (core/quiver_mod.h 3.7). Pharos still takes its options from
// pharos.ini; the SDK channel tells Quiver how the presented frames are packed (stereo), so its
// HUD and Sight panel are drawn once per eye, and carries the phone's touch controls. Inert when
// not running under Quiver.
// Touch clients supply their current viewport grace period. Other ports use only the SDK metrics.
void quiver_init(int (*viewport_grace_ms)() = nullptr);
// "sbs" | "hsbs" | "mono": what the presented image is (not whether stereo rendering is on). For "mono" where 3D was
// asked for: why (the codes of quiver_set_stereo_layout_reason), and a sentence that Quiver shows the player at once.
void quiver_stereo_layout(const char* layout, const char* code = nullptr, const char* text = nullptr);
bool quiver_sdk_connected();  // a Quiver SDK channel is up now
bool quiver_sdk_opened();     // Quiver offered an SDK channel (it launched us), connected yet or not
quiver_mod* quiver_sdk();     // the SDK handle (null before quiver_init; the no-op handle outside Quiver)

// ---- Touch (Quiver design/TOUCH-SDK.md; a phone streaming the game) ----

// The phone's viewport, copied out of the SDK's (which is valid during its callback only).
// Points; rects are {x, y, w, h}. orientation "" = no touch client.
struct TouchView {
  std::string orientation, hand;
  float screen_w = 0, screen_h = 0, scale = 0;
  float safe[4] = {}, video[4] = {};
  bool items = false;    // 3.4: the phone presses "item" regions and sends their actions (TOUCH-SDK §9.6)
  bool streams = false;  // 3.4: a drag or pinch bound to an action streams Press, Values, Release
  bool groups = false;   // 3.5: the phone scrolls "group" regions and streams "stream" items (TOUCH-SDK §9.6)
  std::string json;  // the whole viewport
};
// Subscribers run on the SDK thread, on every viewport (connect, rotation, hand change, leave);
// one registered after a viewport arrived is called once with it. At most 8. A leave ("") is
// held for [touch] viewport_grace_ms first (quiver.cpp): subscribers and quiver_touch_view() see
// it only if no viewport came back by then, and one that comes back with the same shape is not
// passed on at all.
using TouchViewFn = void (*)(const TouchView& v);
void quiver_touch_on_viewport(TouchViewFn fn);
bool quiver_touch_view(TouchView* out);  // the latest viewport; false = none yet

// Action handlers run on the SDK thread, in registration order, until one returns true.
// phase: 1 press, 2 release, 3 value. value -1..1; x, y in 0..1 of the video, < 0 = no point.
using TouchActionFn = bool (*)(const char* id, int phase, float value, float x, float y);
void quiver_touch_on_action(TouchActionFn fn);  // at most 16

void quiver_touch_layout(const char* json);    // replace the layout (copied; resent on reconnect)
void quiver_touch_context(const char* names);  // "explore", "map,menu", ... ("" = default); deduplicated
// Where the game draws UI now (TOUCH-SDK §9.2): {"regions":[{"kind","x","y","w","h"}]} in
// fractions of the video; "" = none. Deduplicated; the SDK resends it after a reconnect.
void quiver_touch_ui(const char* json);
// Several modules own UI regions (the dialogue cards' items and subtitle; later the tour list).
// Each sets its own members of the "regions" array under a key ("" = none: `{...},{...}`), and
// the union goes out through quiver_touch_ui. Items must keep ids unique across keys (TOUCH-SDK
// §9.6: at most 32 items besides 32 other regions, 16 KB in all).
void quiver_touch_ui_set(const char* key, const std::string& members);
// The contexts last said through quiver_touch_context; false = none said yet this session.
bool quiver_touch_context_said(std::string* out);

} // namespace aco

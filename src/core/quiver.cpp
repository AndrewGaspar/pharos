#ifdef PORT_NAME
#define QUIVER_MOD_VERSION PORT_NAME
static constexpr auto mod_id = PORT_NAME;
#else
#define QUIVER_MOD_VERSION "pharos"
static constexpr auto mod_id = "aco-dlss";
#endif
#define QUIVER_MOD_IMPLEMENTATION
#include "core/quiver_mod.h"

#include "core/quiver.h"

#include <windows.h>

#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/log.h"

namespace aco {
namespace {
quiver_mod* g_q = nullptr;
std::string g_layout, g_layout_code, g_layout_text;  // last said
int (*g_viewport_grace_ms)() = nullptr;

// Touch: subscribers, the latest viewport and context.
std::mutex g_touch_mu;
TouchViewFn g_view_fns[8];
int g_view_n = 0;
constexpr int kMaxActionFns = 16;
TouchActionFn g_action_fns[kMaxActionFns];
int g_action_n = 0;
TouchView g_view;
bool g_have_view = false;
std::string g_touch_ctx = "\x01";  // nothing said yet
std::string g_touch_ui = "\x01";   // nothing said yet

// A lost viewport ("" orientation) is held for [touch] viewport_grace_ms before anyone sees it: a
// phone that drops for a moment (2026-11-27: quiverd said "viewport is gone" mid-stream) would
// otherwise release the window hold at once, resize the swapchain to the desktop and make the
// stream host re-create its encoder. Until the grace ends, subscribers and quiver_touch_view()
// keep the last viewport; one that comes back with the same shape changes nothing.
uint64_t g_view_gen = 0;     // bumped by every viewport the SDK sends
bool g_none_pending = false;  // a "none" is being held
ULONGLONG g_none_since = 0;
TouchView g_none_view;        // the held "none"
std::mutex g_dispatch_mu;     // the SDK thread and the grace timer pass viewports on one at a time, in order

bool same_shape(const TouchView& a, const TouchView& b) {
  if (a.orientation != b.orientation || a.hand != b.hand || a.screen_w != b.screen_w || a.screen_h != b.screen_h ||
      a.scale != b.scale || a.items != b.items || a.streams != b.streams || a.groups != b.groups)
    return false;
  for (int i = 0; i < 4; i++)
    if (a.safe[i] != b.safe[i] || a.video[i] != b.video[i]) return false;
  return true;
}

// Called with g_touch_mu held: sets the viewport and copies the subscribers out.
int take_view(const TouchView& t, TouchViewFn* fns) {
  g_view = t;
  g_have_view = true;
  for (int i = 0; i < g_view_n; i++) fns[i] = g_view_fns[i];
  return g_view_n;
}

void dispatch(const TouchView& t, TouchViewFn* fns, int n) {
  ACO_LOG("quiver touch: viewport %s %.0fx%.0f (video %.0f,%.0f %.0fx%.0f, hand %s, scale %.1f%s%s%s)",
          t.orientation.empty() ? "(none)" : t.orientation.c_str(), t.screen_w, t.screen_h, t.video[0],
          t.video[1], t.video[2], t.video[3], t.hand.c_str(), t.scale, t.items ? ", items" : "",
          t.streams ? ", streams" : "", t.groups ? ", groups" : "");
  for (int i = 0; i < n; i++) fns[i](t);
}

void on_viewport(void*, const quiver_viewport* v) {
  TouchView t;
  t.orientation = v->orientation ? v->orientation : "";
  t.hand = v->hand ? v->hand : "";
  t.screen_w = v->screen_w;
  t.screen_h = v->screen_h;
  t.scale = v->scale;
  const quiver_rect* rs[2] = {&v->safe, &v->video};
  float* ds[2] = {t.safe, t.video};
  for (int i = 0; i < 2; i++) {
    ds[i][0] = rs[i]->x;
    ds[i][1] = rs[i]->y;
    ds[i][2] = rs[i]->w;
    ds[i][3] = rs[i]->h;
  }
  t.items = v->items != 0;
  t.streams = v->streams != 0;
  t.json = v->json ? v->json : "null";
  t.groups = v->groups != 0;
  const int grace = g_viewport_grace_ms();
  TouchViewFn fns[8];
  int n;
  std::lock_guard<std::mutex> dk(g_dispatch_mu);
  {
    std::lock_guard<std::mutex> lk(g_touch_mu);
    if (t.orientation.empty() && grace > 0 && g_have_view && !g_view.orientation.empty()) {
      g_none_view = t;
      if (g_none_pending) return;  // already holding: the first "none"'s timer stands
      const uint64_t gen = ++g_view_gen;
      g_none_pending = true;
      g_none_since = GetTickCount64();
      ACO_LOG("quiver touch: viewport gone; keeping %s %.0fx%.0f for %d ms", g_view.orientation.c_str(),
              g_view.screen_w, g_view.screen_h, grace);
      std::thread([gen, grace] {
        Sleep(grace);
        TouchViewFn f[8];
        int k;
        TouchView none;
        std::lock_guard<std::mutex> dk(g_dispatch_mu);
        {
          std::lock_guard<std::mutex> lk(g_touch_mu);
          if (!g_none_pending || g_view_gen != gen) return;  // a viewport came back in time
          g_none_pending = false;
          none = g_none_view;
          k = take_view(none, f);
        }
        ACO_LOG("quiver touch: viewport still gone after %d ms: released", grace);
        dispatch(none, f, k);
      }).detach();
      return;
    }
    ++g_view_gen;
    if (g_none_pending) {
      g_none_pending = false;
      const bool same = !t.orientation.empty() && same_shape(t, g_view);
      ACO_LOG("quiver touch: viewport back after %llu ms (%s)",
              (unsigned long long)(GetTickCount64() - g_none_since),
              same ? "same shape: nothing changes" : t.orientation.empty() ? "none, grace off" : "new shape");
      if (same) {
        g_view = t;
        return;
      }
    }
    n = take_view(t, fns);
  }
  dispatch(t, fns, n);
}

void on_action(void*, const char* id, quiver_touch_phase phase, float value, float x, float y) {
  TouchActionFn fns[kMaxActionFns];
  int n;
  {
    std::lock_guard<std::mutex> lk(g_touch_mu);
    n = g_action_n;
    for (int i = 0; i < n; i++) fns[i] = g_action_fns[i];
  }
  for (int i = 0; i < n; i++)
    if (fns[i](id, (int)phase, value, x, y)) return;
  ACO_LOG("quiver touch: action %s (phase %d) not handled", id, (int)phase);
}
}  // namespace

void quiver_init(int (*viewport_grace_ms)()) {
  if (g_q) return;
  g_q = quiver_open(mod_id, nullptr, 0);
  if (!g_q) return;
  g_viewport_grace_ms = viewport_grace_ms;
  if (g_viewport_grace_ms) {
    quiver_on_viewport_cb(g_q, on_viewport, nullptr);
    quiver_on_touch_action_cb(g_q, on_action, nullptr);
  }
  std::thread([] {
    for (int i = 0; i < 120; i++) {
      if (quiver_connected(g_q)) {
        ACO_LOG("quiver SDK: connected (%.1f s after open)", i * 0.5);
        return;
      }
      Sleep(500);
    }
    ACO_LOG("quiver SDK: not connected 60 s after open (not under Quiver, or no channel offered)");
  }).detach();
}

void quiver_stereo_layout(const char* layout, const char* code, const char* text) {
  if (!code) code = "";
  if (!text) text = "";
  if (g_layout == layout && g_layout_code == code && g_layout_text == text) return;
  g_layout = layout, g_layout_code = code, g_layout_text = text;
  if (g_q) quiver_set_stereo_layout_reason(g_q, layout, code, text);
  ACO_LOG("quiver SDK: stereo layout %s%s%s%s%s", layout, *code ? " (" : "", code, *text ? ": " : "", *code ? (std::string(text) + ")").c_str() : text);
}

bool quiver_sdk_connected() { return g_q && quiver_connected(g_q); }
// quiver_open hands back an inert handle when Quiver offers no channel (QUIVER_MODS_PIPE unset).
bool quiver_sdk_opened() { return QV_LIVE(g_q); }
quiver_mod* quiver_sdk() { return g_q; }

void quiver_touch_on_viewport(TouchViewFn fn) {
  TouchView t;
  bool have;
  {
    std::lock_guard<std::mutex> lk(g_touch_mu);
    if (g_view_n >= 8) return;
    g_view_fns[g_view_n++] = fn;
    have = g_have_view;
    t = g_view;
  }
  if (have) fn(t);
}

bool quiver_touch_view(TouchView* out) {
  std::lock_guard<std::mutex> lk(g_touch_mu);
  if (g_have_view && out) *out = g_view;
  return g_have_view;
}

void quiver_touch_on_action(TouchActionFn fn) {
  std::lock_guard<std::mutex> lk(g_touch_mu);
  if (g_action_n < kMaxActionFns) g_action_fns[g_action_n++] = fn;
  else ACO_LOG("quiver touch: no room for another action handler");
}

void quiver_touch_layout(const char* json) {
  if (g_q && !quiver_touch_layout(g_q, json)) ACO_LOG("quiver touch: layout refused by the SDK");
}

void quiver_touch_context(const char* names) {
  {
    std::lock_guard<std::mutex> lk(g_touch_mu);
    if (g_touch_ctx == names) return;
    g_touch_ctx = names;
  }
  if (g_q) quiver_touch_context(g_q, names);
  ACO_LOG("quiver touch: context %s", names[0] ? names : "(default)");
}

void quiver_touch_ui(const char* json) {
  if (!json) json = "";
  {
    std::lock_guard<std::mutex> lk(g_touch_mu);
    if (g_touch_ui == json) return;
    g_touch_ui = json;
  }
  if (g_q && !quiver_touch_ui(g_q, json)) ACO_LOG("quiver touch: UI regions refused by the SDK");
  ACO_LOG("quiver touch: ui %s", json[0] ? json : "(none)");
}

namespace {
std::mutex g_ui_parts_mu;
std::vector<std::pair<std::string, std::string>> g_ui_parts;  // key -> array members, in first-set order
}  // namespace

void quiver_touch_ui_set(const char* key, const std::string& members) {
  std::string json;
  {
    std::lock_guard<std::mutex> lk(g_ui_parts_mu);
    bool found = false;
    for (auto& p : g_ui_parts)
      if (p.first == key) {
        if (p.second == members) return;
        p.second = members;
        found = true;
      }
    if (!found) {
      if (members.empty()) return;
      g_ui_parts.emplace_back(key, members);
    }
    std::string all;
    for (auto& p : g_ui_parts)
      if (!p.second.empty()) all += (all.empty() ? "" : ",") + p.second;
    json = "{\"regions\":[" + all + "]}";
  }
  quiver_touch_ui(json.c_str());
}

bool quiver_touch_context_said(std::string* out) {
  std::lock_guard<std::mutex> lk(g_touch_mu);
  if (g_touch_ctx == "\x01") return false;
  *out = g_touch_ctx;
  return true;
}

} // namespace aco

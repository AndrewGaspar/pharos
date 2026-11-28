#include "world/key_prompts.h"

#include <windows.h>
#include <d3d11.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "core/config.h"
#include "core/d3d11_title.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/quiver.h"
#include "core/screen.h"

namespace aco {
namespace {

// ---- ACOdyssey.exe 1.5.6 draw signatures (docs/TOUCH.md, "Key prompts") ----
constexpr uint64_t kSpriteVS = 0x76b57ce1598793e5ULL;  // the UI sprite pair (core/screen.cpp)
constexpr uint64_t kSpritePS = 0x97091288f72ad57cULL;

// A key glyph: the UI sprite with the key cap's picture at t70 over the 4x4 white at t69.
std::vector<ScreenDrawSig> glyph_sigs() {
  std::vector<ScreenDrawSig> v;
  ScreenDrawSig g{};
  g.vs = kSpriteVS, g.ps = kSpritePS;
  g.w69 = 4, g.h69 = 4, g.f69 = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
  g.w70 = 64, g.h70 = 64, g.f70 = DXGI_FORMAT_BC3_UNORM;
  v.push_back(g);
  return v;
}
// The label follows its glyph as one text draw.
constexpr int kFollow = 1;

// The contexts (words of the context Aegis sends) whose layer has a phone button for every key
// prompt the game shows there (dist/touch/5059/discovery-tour.json). Anything else keeps the game's
// prompts: Yes/No dialogs (their glyphs are the answers), menus, the map, loading screens.
constexpr const char* kHideIn[] = {"explore", "tour_card", "info_card", "station", "ikaros", "photo", "tour_info"};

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

std::atomic<int> g_force{-1};  // lab: -1 auto, 0 off, 1 on (as if a phone were up)
std::atomic<int> g_follow{kFollow};
std::mutex g_mu;
struct Status {
  bool active = false, hiding = false;
  std::string why, context;
  unsigned glyphs = 0, texts = 0;                           // totals (screen_skip_lead_hits)
  std::map<std::string, std::pair<unsigned, unsigned>> by;  // context -> glyphs, texts dropped there
} g_st;

bool phone(std::string* why) {
  if (const int f = g_force.load(); f >= 0) return *why = f ? "forced on (lab)" : "forced off (lab)", f == 1;
  if (!config().touch_key_prompts_hide) return *why = "[touch] key_prompts=show", false;
  TouchView v;
  if (!quiver_touch_view(&v) || v.orientation.empty()) return *why = "no phone", false;
  return *why = "a phone", true;
}

std::string status_json() {
  std::lock_guard lk(g_mu);
  std::string by = "{";
  for (const auto& [k, v] : g_st.by) {
    char b[160];
    snprintf(b, sizeof(b), "%s%s:[%u,%u]", by.size() > 1 ? "," : "", json_str(k).c_str(), v.first, v.second);
    by += b;
  }
  char b[512];
  snprintf(b, sizeof(b),
           "{\"active\":%s,\"why\":%s,\"context\":%s,\"hiding\":%s,\"follow\":%d,\"dropped\":{\"glyphs\":%u,\"texts\":%u},"
           "\"by_context\":",
           g_st.active ? "true" : "false", json_str(g_st.why).c_str(), json_str(g_st.context).c_str(),
           g_st.hiding ? "true" : "false", g_follow.load(), g_st.glyphs, g_st.texts);
  return std::string(b) + by + "}}";
}

}  // namespace

void key_prompts_init() {
  if (title::origins) return;
  if (!lab_active()) return;
  // prompts: what is hidden and where; prompts on|off|auto: force (A/B); prompts follow N: text draws
  // dropped after each glyph.
  lab_verb("prompts", [](const std::vector<std::string>& a, bool& ok) -> std::string {
    if (!a.empty()) {
      if (a[0] == "on" || a[0] == "off" || a[0] == "auto") g_force.store(a[0] == "on" ? 1 : a[0] == "off" ? 0 : -1);
      else if (a[0] == "follow" && a.size() >= 2) g_follow.store(std::stoi(a[1]));
      else if (a[0] == "reset") {
        std::lock_guard lk(g_mu);
        g_st.by.clear();
      } else
        return lab_error(ok, "prompts [on|off|auto | follow <n> | reset]");
      wait_presents(3, 3000);
    }
    return status_json();
  });
}

void key_prompts_on_present() {
  if (title::origins) return;
  std::string why;
  const bool active = phone(&why);
  std::string ctx;
  quiver_touch_context_said(&ctx);
  bool hide = false;
  if (active)
    for (const char* w : kHideIn) hide = hide || has_word(ctx, w);
  static bool was = false;
  if (hide != was) {
    was = hide;
    ACO_LOG("prompts: %s (%s, context %s)", hide ? "the game's key prompts left out" : "the game's key prompts drawn",
            why.c_str(), ctx.c_str());
  }
  screen_skip_lead("key_prompts", hide ? glyph_sigs() : std::vector<ScreenDrawSig>{}, g_follow.load());
  unsigned glyphs = 0, texts = 0;
  screen_skip_lead_hits("key_prompts", &glyphs, &texts);
  std::lock_guard lk(g_mu);
  if (glyphs != g_st.glyphs || texts != g_st.texts) {
    auto& c = g_st.by[ctx];
    c.first += glyphs - g_st.glyphs, c.second += texts - g_st.texts;
  }
  g_st.active = active, g_st.hiding = hide, g_st.why = why, g_st.context = ctx;
  g_st.glyphs = glyphs, g_st.texts = texts;
}

}  // namespace aco

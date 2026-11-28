#include "world/key_prompts.h"

#include <windows.h>
#include <d3d11.h>

#include <algorithm>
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

// A key glyph: the UI sprite with the key cap's picture at t70, a 64x64 BC3, over the 4x4 white at t69.
// From the censuses of r8-r17 (static reading of saved dumps): Ikaros's legend (Set Marker, Stationary
// Mode, Boost, Back) drew exactly four of them (7 mips), photo mode 17, the info card two, a Yes/No's
// answers and the loading hint's Q/E the same; the map's 165 icons are 64x64 BC7, not BC3.
std::vector<ScreenDrawSig> glyph_sigs() {
  std::vector<ScreenDrawSig> v;
  ScreenDrawSig g{};
  g.vs = kSpriteVS, g.ps = kSpritePS;
  g.w69 = 4, g.h69 = 4, g.f69 = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
  g.w70 = 64, g.h70 = 64, g.f70 = DXGI_FORMAT_BC3_UNORM;
  v.push_back(g);
  // Photo mode's box behind Preview / Take Photo (a 32x32 BC1 over a 32x32 BC3; the detector's photo-mode
  // signal, classified before it is dropped): empty once its legends are gone.
  g.w69 = 32, g.h69 = 32, g.f69 = DXGI_FORMAT_BC1_UNORM;
  g.w70 = 32, g.h70 = 32, g.f70 = DXGI_FORMAT_BC3_UNORM;
  v.push_back(g);
  return v;
}
// The "+" between a legend's glyphs (photo mode's Alt + mouse, left + mouse): a 32x32 BC3 over the white.
std::vector<ScreenDrawSig> join_sigs() {
  ScreenDrawSig g{};
  g.vs = kSpriteVS, g.ps = kSpritePS;
  g.w69 = 4, g.h69 = 4, g.f69 = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
  g.w70 = 32, g.h70 = 32, g.f70 = DXGI_FORMAT_BC3_UNORM;
  return {g};
}
// The label is drawn before its glyph (live, touch-dt r77: "Interact" is the text right before the E;
// the narration, info card, Ikaros and map legends the same), so the text right before a glyph goes
// with it and none after. Not more: the info card's caption and date come right before its first
// legend (r79). Photo mode's legends are different: some labels sit two texts before their glyph
// (TILT, then ZOOM, then Alt), and photo mode shows nothing but its legends and its settings list
// (whose rows aren't glyphs), so there every text right before a glyph goes, up to kBeforePhoto.
constexpr int kBefore = 1, kBeforePhoto = 4, kFollow = 0;

// The contexts (words of the context Aegis sends) whose layer has a phone button for every key
// prompt the game shows there (dist/touch/5059/discovery-tour.json). Anything else keeps the game's
// prompts: Yes/No dialogs (their glyphs are the answers), menus (the tour menu's Q/E tab hints),
// loading screens (Q/E Cycle Hints: no button; a portrait phone gets Aegis's hint card instead).
constexpr const char* kHideIn[] = {"explore", "tour_card", "info_card", "station", "ikaros",   "photo",
                                   "tour_info", "dialog",  "story_end", "map",     "map_card", "map_cards"};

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
std::atomic<int> g_before{kBefore}, g_follow{kFollow};
std::mutex g_mu;
struct Status {
  bool active = false, hiding = false;
  int before = 0;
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
  char b[640];
  snprintf(b, sizeof(b),
           "{\"active\":%s,\"why\":%s,\"context\":%s,\"hiding\":%s,\"before\":%d,\"follow\":%d,"
           "\"dropped\":{\"glyphs\":%u,\"texts\":%u},\"by_context\":",
           g_st.active ? "true" : "false", json_str(g_st.why).c_str(), json_str(g_st.context).c_str(),
           g_st.hiding ? "true" : "false", g_st.before, g_follow.load(), g_st.glyphs, g_st.texts);
  return std::string(b) + by + "}}";
}

}  // namespace

void key_prompts_init() {
  if (title::origins) return;
  if (!lab_active()) return;
  // prompts: whether the prompts are hidden, why, and the draws dropped in each context; prompts
  // on|off|auto: force (A/B; on = as if a phone were up); before|follow N: the texts dropped before and
  // after each glyph (photo mode takes at least kBeforePhoto before); reset: clear the counts.
  lab_verb("prompts", [](const std::vector<std::string>& a, bool& ok) -> std::string {
    if (!a.empty()) {
      if (a[0] == "on" || a[0] == "off" || a[0] == "auto") g_force.store(a[0] == "on" ? 1 : a[0] == "off" ? 0 : -1);
      else if (a[0] == "follow" && a.size() >= 2) g_follow.store(std::stoi(a[1]));
      else if (a[0] == "before" && a.size() >= 2) g_before.store(std::stoi(a[1]));
      else if (a[0] == "reset") {
        std::lock_guard lk(g_mu);
        g_st.by.clear();
      } else
        return lab_error(ok, "prompts [on|off|auto | before <n> | follow <n> | reset]");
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
  static int was = -1;
  if (int(hide) != was) {
    was = hide;
    ACO_LOG("prompts: %s (%s, context %s)", hide ? "the game's key prompts left out" : "the game's key prompts drawn",
            why.c_str(), ctx.c_str());
  }
  const int before = has_word(ctx, "photo") ? std::max(g_before.load(), kBeforePhoto) : g_before.load();
  screen_skip_lead("key_prompts", hide ? glyph_sigs() : std::vector<ScreenDrawSig>{}, join_sigs(), before, g_follow.load());
  unsigned glyphs = 0, texts = 0;
  screen_skip_lead_hits("key_prompts", &glyphs, &texts);
  std::lock_guard lk(g_mu);
  if (glyphs != g_st.glyphs || texts != g_st.texts) {
    auto& c = g_st.by[ctx];
    c.first += glyphs - g_st.glyphs, c.second += texts - g_st.texts;
  }
  g_st.active = active, g_st.hiding = hide, g_st.why = why, g_st.context = ctx, g_st.before = before;
  g_st.glyphs = glyphs, g_st.texts = texts;
}

}  // namespace aco

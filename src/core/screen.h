#pragma once
#include <d3d11.h>

#include <atomic>
#include <string>
#include <vector>

#include "core/shaders.h"

namespace aco {

// Which screen the game is on (Odyssey only; inert in Pharos), for the phone's touch layout
// (Quiver design/TOUCH-SDK.md §4, §9.3). Recognised from draw signatures noted in UI-classed draws
// (shader hashes plus the sizes and formats of the textures at t69/t70), combined at Present into
// one context string sent with quiver_touch_context:
//   confirm | map | map,map_card | menu | tour_info | explore | explore,tour_card |
//   explore,info_card | ikaros | photo,photo_compose | photo,photo_edit | meditate | dialog | loading
// docs/TOUCH.md lists the signatures and how each was established. Runs while a Quiver SDK
// channel is connected or in the lab; `quiver lab call <i> screen [census]` reports it.
void screen_init();
// From ctxhooks' draw path, for draws whose pixel shader is one of the classes screen_wants().
inline bool screen_wants(ShaderClass c) {
  return c == ShaderClass::UiSprite || c == ShaderClass::UiScreen || c == ShaderClass::UIComposite;
}
void screen_note_draw(ID3D11DeviceContext* ctx, ShaderClass c);
// The lab's `screen skip <t70 view>...`: drop those UI draws (after screen_note_draw has classified
// them, so detection still sees them), to tell which draw is which.
extern std::atomic<bool> g_screen_skipping;
inline bool screen_skipping() { return g_screen_skipping.load(std::memory_order_relaxed); }
bool screen_skip_draw(ID3D11DeviceContext* ctx, ShaderClass c);  // true: don't draw it
// A module's own set of UI draws to drop, the same way: draws whose t70 view is one of `views` or
// whose pixel shader is one of `ps` (the UI composite never). The set replaces the owner's previous
// one; empty lists remove it. Set it only while the module draws its own replacement (Aegis's startup
// screen and loading hint, world/loadscreen.h). hits counts the owner's dropped draws.
void screen_skip_set(const char* owner, const std::vector<uintptr_t>& views, const std::vector<uint64_t>& ps = {});
unsigned screen_skip_hits(const char* owner);
// A set can instead be a run of draws, for a UI element that shares its textures and shaders with the
// rest of the screen but is drawn as one block (the map's card, world/menus_map.cpp; docs/MENUS.md,
// "The card at one side"): from the first draw that matches `opens` up to the UI composite, every UI
// sprite, text and screen draw on that context is dropped. A run still open a whole frame later ends
// at the Present. Null removes the owner's run. A set is views and shaders or a run, not both.
struct ScreenDrawSig {
  uint64_t vs = 0, ps = 0;  // shader_hash of both
  UINT w69 = 0, h69 = 0;    // the textures at t69 and t70 (size and format; any mip count)
  DXGI_FORMAT f69 = DXGI_FORMAT_UNKNOWN;
  UINT w70 = 0, h70 = 0;
  DXGI_FORMAT f70 = DXGI_FORMAT_UNKNOWN;
};
void screen_skip_run(const char* owner, const ScreenDrawSig* opens);

// Cutting the game's UI to a band of the frame: the game's UI sprites and text keep only the rows
// [top, bottom] (fractions of the viewport), by a scissor, so its chrome along the top and bottom
// edges never reaches the frame (Aegis's map tab, under its own bar: world/menus_map.cpp). The draws
// still happen after classification, so detection sees them. top >= bottom turns it off.
void screen_clip_band(float top, float bottom);
extern std::atomic<bool> g_screen_clipping;
struct ScreenClipSave {
  ID3D11RasterizerState* rs = nullptr;  // the game's state (a reference)
  D3D11_RECT rects[16]{};
  UINT n = 0;
};
bool screen_clip_begin(ID3D11DeviceContext* ctx, ScreenClipSave* save);  // true: restore with _end
void screen_clip_end(ID3D11DeviceContext* ctx, ScreenClipSave* save);
struct ScreenClipScope {
  ID3D11DeviceContext* ctx;
  ScreenClipSave save;
  bool on;
  explicit ScreenClipScope(ID3D11DeviceContext* c)
      : ctx(c), on(g_screen_clipping.load(std::memory_order_relaxed) && screen_clip_begin(c, &save)) {}
  ~ScreenClipScope() {
    if (on) screen_clip_end(ctx, &save);
  }
};
// `screen census`: every draw of one frame is noted (lab diagnosis of new screens).
extern std::atomic<bool> g_screen_census;
inline bool screen_census() { return g_screen_census.load(std::memory_order_relaxed); }
void screen_note_scene();  // depth linearisation ran (the 3D world is being rendered)
void screen_on_present();
// Modules that know more than the draw signatures refine the context before it is sent (Aegis's
// dialogue cards: `dialog,dialog_cards` or `dialog,dialog_game`; its Learn More page: `learn_more`;
// docs/TOUCH.md). Called at Present with the detected context, each filter's result passed to the
// next in registration order; the last one's is sent. Up to 4; adding the same one twice is a no-op.
using ScreenContextFilter = std::string (*)(const std::string& detected);
void screen_set_context_filter(ScreenContextFilter fn);
// The 1920x1080 photograph that Learn More and a station's info card draw (docs/TOUCH.md,
// Signatures): fn gets its texture on the drawing thread, while detection runs, with the draw's
// material constants (the sprite PS's b3 and its first byte, for screen_sprite_uv_*); it AddRefs
// what it keeps. One sink (Aegis's Learn More page, world/learnmore.h).
using ScreenPhotoFn = void (*)(ID3D11Texture2D* photo, ID3D11Buffer* material, UINT material_first_byte);
void screen_set_photo_sink(ScreenPhotoFn fn);
// How a UI sprite draw maps its picture (docs/DIALOGUE.md section 7, "The photo's orientation"):
// the game stores some pictures top row first and others bottom row first, and each draw's
// material says which way to read it (its Layer0 UV matrix). Render thread, immediate context:
// begin copies the material's constants into a staging buffer (null if it can't); poll reads it
// without waiting: 0 not yet, 1 read (flip_u / flip_v: sample the picture mirrored that way),
// -1 unusable (the caller keeps the picture as stored). Poll releases the staging buffer once it
// returns non-zero.
ID3D11Buffer* screen_sprite_uv_begin(ID3D11DeviceContext* imm, ID3D11Buffer* material, UINT first_byte);
int screen_sprite_uv_poll(ID3D11DeviceContext* imm, ID3D11Buffer*& staging, bool* flip_u, bool* flip_v);
// Every UI sprite draw (VS 76b57ce1598793e5 with PS 97091288f72ad57c, docs/TOUCH.md): fn gets the
// SRVs at t69 and t70 (either may be null) on the drawing thread, while detection runs. It AddRefs
// what it keeps. Up to 4 sinks, called in registration order (Aegis's menus: the photos in rows,
// world/menus.cpp; its startup screen: the emblem and logo, world/loadscreen.cpp).
using ScreenSpriteFn = void (*)(ID3D11ShaderResourceView* t69, ID3D11ShaderResourceView* t70);
void screen_set_sprite_sink(ScreenSpriteFn fn);
// Aegis has just held M for the phone's Meditate button (`dt.meditate`, world/walk_to.cpp). The
// meditation that follows is a sky shot without the HUD and without any UI, which the signatures
// alone read as `dialog`; it reads `meditate` instead (docs/TOUCH.md, "Meditation").
void screen_expect_meditation();

} // namespace aco

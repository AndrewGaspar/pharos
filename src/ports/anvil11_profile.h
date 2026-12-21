#pragma once
#include <dxgiformat.h>

#include <cstddef>
#include <cstdint>

// What the shared SR engine (anvil11_sr.cpp) needs to know about one game: its passes, by pixel
// shader hash, and the layout of its main camera constant buffer. Each port defines profile() in its
// own file (gaslight_profile.cpp, lumiere_profile.cpp).
namespace anvil11 {

// The passes SR acts on (docs/GASLIGHT.md, "The frame"):
//  * kComposite: the UI composite, a full-screen Draw with the graded scene as its render target and
//    the UI layer (multisampled) at t0.
//  * kCopy: the final copy into the game's back buffer.
//  * kLinearDepth: the pass whose render target `depth_rt` is an R32F copy of the device depth.
//  * kTonemap, kGrade: their Draw marks the frame's scene as made.
//  * kMovie: Unity's pre-rendered video conversion draw.
enum Role : int { kNone, kComposite, kCopy, kLinearDepth, kTonemap, kGrade,
                  kMotionBase, kMotionFlagZ, kMotionFlagW, kMovie, kRoles };
struct PassHash {
  uint64_t hash;  // the first 8 bytes of the DXBC checksum, as the recorder names shaders
  Role role;
  const char* name;
};

// The main camera's constant buffer: float4 rows, matrices as `dp4` rows (row i . column vector).
struct CamLayout {
  unsigned bytes;   // the buffer's ByteWidth, which picks it out among the game's uploads
  int proj;         // projection rows proj..proj+3; jitter goes in [proj][2] and [proj+1][2]
  int vp;           // view-projection rows vp..vp+3
  int rel_vp;       // camera-relative view-projection rows (used with position - eye)
  int eye;          // the eye's world position
  int inv_first;    // inverse projection and inverse view-projection rows, inv_first..inv_last:
  int inv_last;     //   their fourth column gets the inverse jitter
  int inv_size;     // (1/render width, 1/render height, ...)
  int clip_uv;      // (0.5, -0.5, 0.5, 0.5)
};

// What a port knows about its game's own settings code (Gaslight: gaslight_game.cpp,
// docs/GASLIGHT.md "The game's display and graphics settings"). Every function checks the game's
// code first (init) and does nothing when that failed.
struct GameHooks {
  // Signature checks, once the game's device exists. False: the port works as without hooks.
  bool (*init)();
  // On the game's window thread, after it listed the display modes again: ask the game, through its
  // own apply path, to switch to the mode it is shown as w x h (refresh 0: keep the game's). False if
  // it can't now (busy) or at all.
  bool (*request_mode)(unsigned w, unsigned h, unsigned refresh);
  // Every Present: the port's graphics options.
  void (*present)(uint64_t frame, bool disable_native_aa);
  // Lab: state as JSON.
  const char* (*status)();
  // Optional: the title has applied native antialiasing Off and is not pending a change.
  bool (*native_aa_off)() = nullptr;
  // Optional: hold the game's first display mode at native size until its renderer is up.
  bool (*native_startup)() = nullptr;
  // Optional: the title has selected borderless mode without a pending display change.
  bool (*startup_borderless)() = nullptr;
  // Optional: recognize the title's startup mode-list fill call from its verified bytes.
  bool (*hdr_headless_modes_caller)(const void* return_address) = nullptr;
  // Optional: verified borderless settings agree with our active HDR mode
  // request even while the native display apply is in progress.
  bool (*hdr_game_mode_matches)(unsigned w, unsigned h, unsigned hz) = nullptr;
  // Optional: the title has settled (nothing pending) on a display mode other than w x h.
  bool (*mode_lost)(unsigned w, unsigned h) = nullptr;
};

struct Profile {
  const PassHash* passes;
  size_t npasses;
  CamLayout cam;
  int depth_rt;                 // kLinearDepth: the render target slot holding the R32F device depth
  DXGI_FORMAT scene_format;     // the graded scene the UI is composited over (DLSS's colour input)
  const GameHooks* game;        // nullptr: render scale at startup only, no graphics options
  // The game resizes to the desktop's own size, whether or not the scaled mode list shows it
  // (Unity; docs/LUMIERE.md, "The render size"). That request keeps its real size and the game gets
  // a back buffer at the render size. Syndicate picks from the list (false).
  bool desktop_mode_scaled;
  void (*install)();  // the port's own hooks, at the game's first device (nullptr: none)
  // A message to the game's window, before the game sees it: may rewrite *l (nullptr: none).
  void (*window_message)(unsigned msg, intptr_t* l);
  // The size a display mode is shown as, from the size it renders at (the real mode scaled per axis,
  // or the real mode at render scale 1): Unity accepts only display modes of a shape it classifies
  // and crashes at startup when its desktop's mode is not one (docs/LUMIERE.md, "Display shapes").
  // The game then renders at its window's client size, which keeps the mode's shape. nullptr
  // (Syndicate): the mode is shown at its render size.
  void (*mode_shape)(unsigned rw, unsigned rh, unsigned* sw, unsigned* sh);
  // kCopy is drawn with blending off: Unity's copy blends premultiplied over a back buffer it
  // cleared (docs/LUMIERE.md, "The frame"). Syndicate: the game's own state (false).
  bool copy_unblended;
  // The scene may be smaller than the back buffer on one axis, placed by the final copy's viewport:
  // Unity on a display narrower than 16:9 draws a 16:9 frame (docs/LUMIERE.md, "Displays narrower
  // than 16:9"). DLSS then runs on that scene. Syndicate renders every shape natively (false).
  bool scene_fit;
  // Vertex shader for the verified full-screen movie quad, or 0 if the port has no movie hook.
  uint64_t movie_vs = 0;
  // Observed DXGI startup surface before a verified 1920x1080 borderless HDR mode takes effect.
  UINT hdr_startup_width = 0;
  UINT hdr_startup_height = 0;
  // Vert+ (sr::set_vert_plus) widens the b2 camera only. The game's GPU culling keeps its own
  // frustum planes and occlusion camera (Unity: anvil11_vert_cull.h): the compute shaders known to
  // read them in that layout. Vert+ applies once one of them is created and widens those buffers
  // too; until then the camera stays native. nullptr: no Vert+ (the port's projection is kept).
  const uint64_t* cull_shaders = nullptr;
  size_t ncull_shaders = 0;
};
const Profile& profile();

constexpr unsigned kMaxCamBytes = 1024;  // the recorder's UpdateSubresource scratch
}  // namespace anvil11

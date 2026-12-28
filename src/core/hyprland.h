#pragma once
// Ported from torchbearer (src/core/hyprland.h, same author).
#include <windef.h>

#include <string>

#include "core/launch_display.h"
#include "core/unix_env.h"

namespace aco {

// Hyprland / HypXRland IPC from inside Wine: Wine's winsock bridges AF_UNIX sockets, so the
// mod talks to the compositor's request socket ($XDG_RUNTIME_DIR/hypr/$HYPRLAND_INSTANCE_SIGNATURE/
// .socket.sock, reached as Z:\...) like hyprctl does. Inert when not running under Hyprland.

// True when the environment names a Hyprland instance.
bool hypr_available();
// One request ("j/clients", "dispatch tagwindow +x address:0x…"); the reply, or "" on failure.
std::string hypr_request(const std::string& req);

// Keep the Hyprland window tag `tag` on this process's top-level game window (empty = none),
// removing the previously applied one. Applied from a background thread once the window is mapped
// (the compositor learns it a moment after CreateWindow); safe to call at any time.
void hypr_set_window_tag(const std::string& tag);

// Start the background poll (window tag, display state) if running under Hyprland. Idempotent.
void hypr_start();
// Watch only this presenting HWND. Switching windows clears the old display result and desired tag.
// The compositor worker discovers the matched client asynchronously.
void hypr_watch_window(HWND hwnd);
// Stereo on the mapped compositor client verified for this process. A missing client
// is mono (0); unavailable IPC is unknown (-1). The startup probe uses the swapchain
// HWND when supplied so auto can choose stereo before FG allocates a back buffer.
int hypr_display_stereo();
int hypr_display_stereo_now(HWND hwnd = nullptr);
// [stereo] mode = auto: 1 = 3D, 0 = 2D, -1 = not known yet. What Quiver started the game for decides; an eye-tracked
// monitor ("sr") counts only that way, being as often meant for 2D. Not told, it's the functions above.
int auto_stereo();
int auto_stereo_now(HWND hwnd = nullptr);
// A matched native Wayland surface on a stereo display. Xwayland cannot use Wine's oversized swapchain.
bool hypr_native_stereo_window(HWND hwnd);

// The mapped client of the watched window and its monitor, from the worker's last poll (at most a second old, and
// refreshed as soon as a tag changed). False while no poll has found the window.
struct HyprView {
  std::string monitor, layout;  // the monitor's name, and its "stereo": "" or "off", "sbs", "sr"
  int width = 0, height = 0;    // its pixels (one eye's on an sbs output)
  double hz = 0, scale = 1;
  int place = -1, places = 0;   // which monitor from the left in X's layout, of how many
  bool splits = false;          // HypXRland: windows have a stereo layout
  std::string client_layout;    // this window's: "off", "hsbs", ...
  int client_x = 0, client_y = 0, client_w = 0, client_h = 0;  // this window in the monitor's pixels, from its corner
};
bool hypr_view(HyprView& out);

// The Origins artwork is a separate short-lived GDI window. Negotiate half SBS
// for that HWND without selecting it as the game swapchain or tagging later windows.
// An explicit stereo mode also permits raw half SBS where no compositor could split the window. Under HypXRland the
// window needs a side-by-side output; on any other monitor the game's own flat artwork stays.
// added_tag is true only when a new tag must be undone if painting fails.
bool hypr_prepare_splash_stereo(HWND hwnd, bool forced, bool* added_tag = nullptr);
void hypr_clear_splash_stereo(HWND hwnd);

// Quiver's display hint (its design/MOD-CONFIG.md, "The display hint"): a game started into a
// side-by-side 3D stream's display gets QUIVER_DISPLAY_STEREO=sbs. The display (the stream's
// headless gamescope, no Hyprland) is then side by side at full resolution per eye: a window twice
// an eye's width. "hsbs" and "mono" are a launch on this desktop (launch_display.h). Read once; unset or any other
// value = no hint (decide as on the desktop).
// Under the hint the functions above answer stereo without asking Hyprland and apply no window
// tag (the stream client tags its own window).
bool display_hint_sbs();
const LaunchDisplay& launch_display();
// Logs, once, what Quiver told of the display, and for a stream what that decides for these [stereo] values.
void display_hint_log(const std::string& mode, const std::string& output);
// [stereo] output = auto under the hint is full side by side (a 2x-wide swapchain); else hsbs.
bool stereo_output_full(const std::string& output);

}  // namespace aco

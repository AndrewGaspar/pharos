#pragma once
// Ported from torchbearer (src/core/hyprland.h, same author).
#include <windef.h>

#include <string>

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
// A matched native Wayland surface on a stereo display. Xwayland cannot use Wine's oversized swapchain.
bool hypr_native_stereo_window(HWND hwnd);

// The Origins artwork is a separate short-lived GDI window. Negotiate half SBS
// for that HWND without selecting it as the game swapchain or tagging later windows.
// An explicit stereo mode also permits raw half SBS outside a stereo compositor.
// added_tag is true only when a new tag must be undone if painting fails.
bool hypr_prepare_splash_stereo(HWND hwnd, bool forced, bool* added_tag = nullptr);
void hypr_clear_splash_stereo(HWND hwnd);

// An environment variable from Windows or, for variables Wine omits, its Unix environment.
std::string process_env(const char* name);

// Quiver's display hint (its design/MOD-CONFIG.md, "The display hint"): a game started into a
// side-by-side 3D stream's display gets QUIVER_DISPLAY_STEREO=sbs. The display (the stream's
// headless gamescope, no Hyprland) is then side by side at full resolution per eye: a window twice
// an eye's width. Read once; unset or any other value = no hint (decide as on the desktop).
// Under the hint the functions above answer stereo without asking Hyprland and apply no window
// tag (the stream client tags its own window).
bool display_hint_sbs();
// Logs, once, that the hint was read and what it decides for these [stereo] values.
void display_hint_log(const std::string& mode, const std::string& output);
// [stereo] output = auto under the hint is full side by side (a 2x-wide swapchain); else hsbs.
bool stereo_output_full(const std::string& output);

}  // namespace aco

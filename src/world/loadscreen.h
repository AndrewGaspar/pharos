#pragma once

struct IDXGISwapChain;

namespace aco {

// Odyssey's startup screen for a portrait phone ([touch] loading_cards, direction C; docs/TOUCH.md,
// "The startup screen").
//
// The startup screen (PressStartPage: "Checking for additional content...", then "PRESS ANY KEY")
// is laid out for 16:9 and scaled by the window's height, so a portrait window crops its emblem and
// logo at both sides. While that page is on top of the game's page stack, the window is portrait
// and a phone that presses items is connected, Aegis:
//   - reports the context `loading,startup` (not `menu`, whose layer adds "Turn sideways to read
//     this" and a Back button);
//   - copies the game's emblem and logo from its own UI sprite draws (core/screen.h's sprite sink)
//     and draws them stacked, scaled to the phone's width, and the page's status line (its view
//     model's string id, through world/loc.h) centred near the bottom. The game's background stays:
//     its own portrait crop of the art;
//   - drops the game's draws of the emblem, the logo and the status text while its own are drawn
//     (core/screen.h, screen_skip_set);
//   - offers the whole screen as one TouchUi item (`ls.<n>.start`) that presses Space, since the
//     page waits for any key.
//
// Independently of the phone, the world the game renders before its first page (no page on the
// stacks since load) reads `loading`, not `dialog`: that reading started the portrait dialogue slice
// (world/dialog_pan.h) at every launch and showed the same rotate hint.
//
// Addresses are checked against ACOdyssey.exe 1.5.6 (vtables); on a mismatch the game's screen stays.
// Lab verb `loadscreen`.
void loadscreen_init();                          // DllMain, after loading_hint_init
void loadscreen_on_present(IDXGISwapChain* sc);  // Present, after the loading hint

}  // namespace aco

#pragma once

struct IDXGISwapChain;

namespace aco {

// A loading screen's hint, drawn by Aegis for a portrait phone ([touch] loading_hint_cards,
// direction C; docs/TOUCH.md, "Loading hints").
//
// Odyssey lays its loading hint (a gold title, a paragraph, "Q E CYCLE HINTS") out for 16:9, so in
// a portrait window the paragraph runs off the right edge. While the context is `loading`, the
// window is portrait and a phone that presses items is connected, Aegis draws the same title and
// text as a card wrapped to the phone's safe width in the lower third, with Previous and Next buttons
// (TouchUi items `lh.<n>.prev|next`) that press the game's Q and E, and leaves the game's hint (its
// text and its Q/E glyphs) out of the frame meanwhile (core/screen.h, screen_skip_set).
//
// The data is HUDHintsModule's: its HUDHintViewModel (Title and Description, UIStringEx: text or a
// string id resolved through world/loc.h), read on the module's per-frame update (vtable slot 36).
// Addresses are checked against ACOdyssey.exe 1.5.6 (code bytes and vtables); on a mismatch the
// game's hint stays. Lab verb `hint`.
void loading_hint_init();                        // DllMain, after learn_more_init
void loading_hint_on_present(IDXGISwapChain* sc);  // Present, after the Learn More page

}  // namespace aco

#pragma once

#include <string>

struct IDXGISwapChain;

namespace aco {

// Odyssey's dialogue, read from the game's own objects (docs/DIALOGUE.md) and, for a phone,
// drawn by Aegis as touch cards ([touch] dialog_cards = on, direction C).
//
// While a phone that presses items streams (its viewport says "items": true), Aegis hides the
// game's subtitle and choice widgets, draws the line (speaker and text) and one card per offered
// choice into the frame (ui/cards.h; in both eyes in stereo), and sends each card to the phone as
// a TouchUi item `dlg.c<set>.<n>` (n from 1, value n). A tap picks choice n through the game's own
// Confirm on the game's UI thread; taps from an older set are dropped. Without such a phone, or
// with text the bundled fonts don't cover, the game's own UI stays.
//
// Lab verb `dialog` (docs/DIALOGUE.md, "Lab verb"): read, pick, hide, and `dialog cards ...`.
// Every address is checked against ACOdyssey.exe 1.5.6 (vtables and code bytes); on a mismatch
// nothing is hooked and the game's UI stays.
void dialogue_init();                         // DllMain, after lab_init and quiver_init
void dialogue_on_present(IDXGISwapChain* sc);  // Present, after stereo (draws the mono frame)
// The speaker of the subtitle line on screen ("" between lines); false when the line isn't read
// (the hooks aren't in). Render thread; the line read at the last Present.
bool dialogue_speaker(std::string* out);

}  // namespace aco

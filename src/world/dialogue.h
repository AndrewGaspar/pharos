#pragma once

namespace aco {

// Odyssey's dialogue model, read from the game's own objects (docs/DIALOGUE.md). Lab only for
// now (the feasibility study for game-styled touch cards): the verb `dialog` returns the current
// subtitle line and the player's choices; `dialog pick <n>` selects and confirms choice n through
// the game's own confirm call on the game's UI thread; `dialog hide on|off` hides the game's
// subtitle and choice widgets while the conversation runs. Every address is checked against
// ACOdyssey.exe 1.5.6 (vtables and code bytes) and the verb refuses on a mismatch.
void dialogue_init();        // DllMain, after lab_init (registers the verb when the lab is active)
void dialogue_on_present();  // Present (installs the update hooks once the game's image is ready)

}  // namespace aco

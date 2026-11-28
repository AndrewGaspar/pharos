#pragma once

struct IDXGISwapChain;

namespace aco {

// Odyssey's keyboard prompts, left out of the frame while a phone drives the game ([touch]
// key_prompts=hide; docs/TOUCH.md, "Key prompts").
//
// The game draws its prompts ("E Interact" at a tour station's beam, the legends under the info card,
// the station view, the tour card, Learn More, narration, Ikaros and photo mode) as a key glyph (a UI
// sprite whose texture is the key cap) followed by its label (the HUD font). While a phone's viewport
// is up and the context is one whose layer has a button for each of those keys, the glyph draws and the
// text draws right after them are dropped after the screen detector has classified them
// (core/screen.h, screen_skip_lead), so the contexts and the confirm signal are unchanged. Nothing in the
// game is written or called. Desktop play (no viewport) keeps every prompt. Lab verb `prompts`.
void key_prompts_init();        // DllMain, after screen_init
void key_prompts_on_present(IDXGISwapChain* sc);  // Present (after the context filters have run at the detector)

}  // namespace aco

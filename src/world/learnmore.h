#pragma once

struct IDXGISwapChain;

namespace aco {

// A Discovery Tour station's Learn More page, drawn by Aegis for a phone ([touch] learn_more_cards,
// direction C; docs/DIALOGUE.md §7).
//
// While the game shows Learn More (context tour_info) and a phone that presses items and streams
// gestures is connected, Aegis draws its own page over the whole frame (ui/learnmore.h): the
// station's photo, its title and text in a readable size, scrolled by the finger with momentum, and
// Transcript, Listen, Photo and Close under the thumb; the photo opens full screen, pinched and
// panned. The page is opaque, so the game's own page stays behind it unseen. The context becomes
// `learn_more` (layout revision 17's learn-more layer). Listen and Close press the game's E and Q;
// Transcript and Photo are Aegis's own.
//
// The data is the game's: DiscoveryStationPageViewModel (found when the page's vtable slot that
// builds it runs), its info view model and station, with string ids resolved through the game's own
// lookup (world/loc.h). The photo is the texture of the page's own photograph draw (core/screen.h).
// Every address is checked against ACOdyssey.exe 1.5.6 (code bytes and vtables); on a mismatch the
// game's page stays. Lab verb `learnmore` (docs/DIALOGUE.md, "Lab verb").
void learn_more_init();                        // DllMain, after dialogue_init
void learn_more_on_present(IDXGISwapChain* sc);  // Present, after the dialogue cards

}  // namespace aco

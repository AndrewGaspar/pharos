#pragma once

#include <string>

namespace aco {

// Pinch to zoom the camera's field of view on a phone ([touch] fov; docs/TOUCH.md, "Field of view").
// The explore layer binds `pinch` to the gesture stream `dt.fov` (layout revision 20): spread
// narrows the view, pinch widens it, within the game's own Field of View range in landscape and
// out to 2.0 in a window narrower than 16:9 (portrait sees a narrow strip). Aegis writes the
// game's live FOV scale, GameSetting::FOVMultiplier (+0x344; the value the Options page's Field of
// View and ACOdyssey.ini's [Options] FOVScale hold), so the game's camera, its CPU culling and
// photo mode all see the same view. The change is for the session only: Aegis never calls the
// option's setter or the settings save. It puts the person's saved value back whenever the screen
// leaves the world (menus and Options included, so they show and keep the saved value), when the
// phone leaves, and at exit; and it adopts a value the game itself writes (an Options change) as
// the new saved one, dropping the pinch.
// Lab verbs: `fov` (status), `fov set <scale>`, `fov clear`, `fov gesture <press|value|release> <v>`.
void fov_touch_init();        // DllMain, after quiver_init
void fov_touch_on_present();  // Present
void fov_touch_shutdown();    // DLL_PROCESS_DETACH: the saved value back
// For phones without gesture streams (layout revision N + 1000): `dt.fov`'s pinch becomes null.
// False if the layout has no `dt.fov` binding (then nothing changes).
bool fov_touch_old_layout(std::string& layout);

}  // namespace aco

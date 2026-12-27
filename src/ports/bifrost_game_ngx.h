#pragma once
namespace bifrost {
// Games that call DLSS themselves (Mirage): evaluates it for the second eye too, on the right eye's
// command list and textures, with a feature of its own so that each eye keeps its own history. The
// calls are caught at the exports of NVIDIA's NGX core (_nvngx.dll); the game isn't touched.
// Call before the game looks the exports up. Does nothing unless both eyes are rendered.
void observe_game_ngx();
}  // namespace bifrost

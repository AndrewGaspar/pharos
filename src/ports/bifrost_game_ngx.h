#pragma once
namespace bifrost {
// Games that call DLSS themselves (Mirage): evaluates it for the second eye too, on the right eye's
// command list and textures, with a feature of its own so that each eye keeps its own history. The
// calls are caught at the exports of NVIDIA's NGX core (_nvngx.dll); the game isn't touched. Frame generation takes
// its motion vectors and depth from the same calls (bifrost_guides.h), in 2D as well.
// Call before the game looks the exports up. Does nothing unless both eyes are rendered or frame generation is on.
void observe_game_ngx();
}  // namespace bifrost

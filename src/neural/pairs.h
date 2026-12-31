#pragma once
// The network's input and its output of the same frame, written to <out_dir>\pairs, so that a face can be compared without and with DLSS 5 at exactly the
// same moment (docs/DLSS5.md). For the lab, by the verb
//   quiver lab call origins neural-pairs COUNT [LEFT TOP RIGHT BOTTOM]     the next COUNT frames that the network draws; a part of the picture, as shares of it
//   quiver lab call origins neural-pairs                                   {"left":.., "set":.., "written":.., "passes":..}
// Every frame waits for the card and the disk: meant for the virtual clock, where that takes no game time.
#include <d3d11.h>

namespace aco::neural {

struct PairNote {
  bool reset = false, video = false;
  int eye = 0, preset = 0;
  unsigned style = 0;
};
void pairs_init();  // the verb
void pairs_before(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* picture);
void pairs_after(ID3D11DeviceContext* ctx, ID3D11Texture2D* picture, bool ran, const PairNote& note);

}  // namespace aco::neural

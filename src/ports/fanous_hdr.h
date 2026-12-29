// With [debug] settings=1: what Mirage's choice between SDR and HDR10 depends on (docs/FANOUS.md, "HDR"). Only reads and logs.
#pragma once
#include <string>

namespace fanous {
// Once a second. file, live: HDREnabled in ACMirage.ini and in the game's settings, -1: not known.
void log_hdr(int file, int live);
}  // namespace fanous

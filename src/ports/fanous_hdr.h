// With [debug] settings=1: what Mirage's choice between SDR and HDR10 depends on (docs/FANOUS.md, "HDR"). Only reads and logs.
#pragma once
#include <string>

namespace fanous {
// Once a second. file, live: HDREnabled in ACMirage.ini and in the game's settings, -1: not known.
void log_hdr(int file, int live);
// From the game's start, for two minutes, on a thread of its own: when HDREnabled in the file changes, and what the game's own list of
// displays says about HDR (its check of that list is what switches HDREnabled off). For DllMain, before the game reads the file.
void watch_hdr(const std::wstring& ini);
}  // namespace fanous

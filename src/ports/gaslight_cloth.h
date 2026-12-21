#pragma once

#include <cstdint>

// Syndicate's cloth simulation rate ([cloth] mode, docs/GASLIGHT.md "Cloth simulation rate").
namespace gaslight_cloth {
void init(uintptr_t base);
void present();  // every Present, on the game's thread
}  // namespace gaslight_cloth

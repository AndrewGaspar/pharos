#pragma once
#include <string>

// gaslight.ini, next to the DLL (Quiver's options surface "gaslight" writes it). Re-read every 64
// presents.
namespace gaslight {
struct Config {
  // [trace] enabled: auto = the frame recorder runs in the Quiver lab only | on | off. Read once,
  // when the game's first device is created.
  bool trace = false;
};
const Config& config();
void reload_config();
std::string config_json();
}  // namespace gaslight

// Bifrost has its own bifrost.ini; the shared core (core/quiver.cpp) reads a few Pharos settings
// through aco::config(). Bifrost uses their defaults.
#include "core/config.h"

namespace aco {
const Config& config() {
  static const Config defaults{};
  return defaults;
}
}  // namespace aco

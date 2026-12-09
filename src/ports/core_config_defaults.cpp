// Ports with their own INI use the shared Quiver SDK defaults for touch viewport timing.
#include "core/config.h"

namespace aco {
const Config& config() {
  static const Config defaults{};
  return defaults;
}
}  // namespace aco

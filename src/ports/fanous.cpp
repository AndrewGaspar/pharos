// What Fanous (Assassin's Creed Mirage) has in place of Bifrost's Valhalla-only code. Everything else is Bifrost's.
#include "ports/bifrost_scale.h"

namespace bifrost {
// Mirage's option records haven't been located, and its own menu sets the resolution scale.
void scale_preinit() {}
void scale_poll() {}
void scale_guard() {}
}  // namespace bifrost

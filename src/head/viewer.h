#pragma once
#include "head/window.h"

namespace aco::head {
// The viewer's eyes now, from [head] viewer. False = no viewer: the game's own picture.
bool viewer_eyes(Eyes& out);
}  // namespace aco::head

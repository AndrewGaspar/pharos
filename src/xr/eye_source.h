#pragma once
#include "head/window.h"

namespace aco::xr {
// The eyes from hypxr-eyes' shared page, held and eased while tracking is lost, at a steady distance from
// each other; `rest`, the nominal viewer, while there is no page. Always true.
bool page_eyes(const head::Eyes& rest, head::Eyes& out);
const char* page_status();  // whose eyes the last page_eyes() gave, for the options page; null before it
double seconds();  // of the performance counter
}  // namespace aco::xr

#pragma once
#include "head/window.h"

namespace aco::xr {
// The eyes from hypxr-eyes' shared page, held and eased while tracking is lost, at a steady distance from
// each other. False until the page has given a sample once. `rest` is the nominal viewer.
bool page_eyes(const head::Eyes& rest, head::Eyes& out);
double seconds();  // of the performance counter
}  // namespace aco::xr

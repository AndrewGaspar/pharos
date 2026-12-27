#pragma once
#include <d3d12.h>

// Output of the passive Direct3D 12 probe (docs/ANVIL12_PROBE.md). Everything goes to the Quiver lab's run
// folder (or ACO_DLSS_OUT); outside those the probe never turns on. Logged values and descriptions
// only: no images, shader bytecode or raw buffer contents.
namespace anvil12::out {
// One line in the capture, in the order of the calls. Any thread, the loader lock included: lines are
// queued in memory and written later by the thread that presents. Dropped while the probe is off.
void line(const char* fmt, ...) __attribute__((format(gnu_printf, 1, 2)));
// The same, placed between the passes recorded on `list`: it appears where the list is submitted. Falls
// back to line() if the probe doesn't know the list or no frame is being captured.
void on_list(ID3D12CommandList* list, const char* fmt, ...) __attribute__((format(gnu_printf, 2, 3)));
// True while a frame is being captured. Lines outside a capture are kept as well (up to a limit), so
// check this before logging something on every call.
bool capturing();
}  // namespace anvil12::out

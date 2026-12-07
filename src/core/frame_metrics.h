#pragma once
#include <cstdint>

namespace aco {

// Per-present frame records for Quiver's Sight HUD (Quiver design/SIGHT-HUD.md 3.18): what the
// mod presents, so the HUD can show the base frame rate and the frame-generation multiplier
// ("79 -> 158", "FG 2x") when Quiver's own count (the Sight layer's, from Reflex) has none.
// Declares `<surface>.frame` (one ring record per present: REAL, GENERATED, or REAL|NOFG) and,
// for a Quiver without a ring, the gauges `fps.real`, `fps.generated` and `fg.multiplier`
// claiming the stand-in roles fps.base, fps.generated and fg.ratio (sent twice a second).
// The descriptors match dist/quiver-options.toml and dist/ports/*-options.toml ([metric.*]).
// Inert when Quiver isn't there (the SDK's no-op handle).

enum class FrameKind : uint8_t {
  generated,  // a generated (interpolated) frame
  real,       // the rendered frame after its generated frames
  alone,      // a rendered frame with no generated frames (FG off, paused, a reset)
};

// After quiver_init(): declares the metrics once.
void frame_metrics_init();
// After every Present the mod makes, from whichever thread makes it. Times are microseconds on
// the QueryPerformanceCounter clock (the mods' now_us()): the game's Present, the call and its
// return. No locks, no syscalls, no allocation.
void frame_metrics_present(FrameKind kind, int64_t game_present_us, int64_t call_us, int64_t ret_us);
// The swapchain was created or resized: a new present sequence.
void frame_metrics_swapchain();

}  // namespace aco

#pragma once

#include <cstdint>

#include "ports/anvil11_hdr_compose.h"

namespace anvil11::hdr_fg_capture {

struct Leg {
  uint64_t serial, epoch, world, sequence;
  unsigned index, multiplier;  // 0 is the rendered frame. Generated indices begin at 1.
  hdr::HudPath hud = hdr::HudPath::none;
};

enum class Decision { skip, keep, finish, reject };

// Keep one uninterrupted R(n-1), G1…Gm, R(n) group. A dynamic multiplier may change
// between frames. Its value must agree across every leg in the measured interval.
struct Group {
  Leg anchor{};
  unsigned size = 0, multiplier = 0;

  Decision next(const Leg& leg) const {
    if (leg.multiplier < 2 || leg.multiplier > 6 || leg.index >= leg.multiplier ||
        !leg.epoch || !leg.serial || !leg.world || leg.hud == hdr::HudPath::none)
      return size ? Decision::reject : Decision::skip;
    if (!size) return leg.index == 0 ? Decision::keep : Decision::skip;
    if (leg.serial != anchor.serial + 1 || leg.epoch != anchor.epoch || leg.hud != anchor.hud ||
        leg.world != anchor.world + 1 || leg.sequence != anchor.sequence + size ||
        (size > 1 && leg.multiplier != multiplier))
      return Decision::reject;
    if (leg.index == size && size < leg.multiplier) return Decision::keep;
    if (leg.index == 0 && size == leg.multiplier) return Decision::finish;
    return Decision::reject;
  }

  void accepted(const Leg& leg) {
    if (!size) anchor = leg;
    else multiplier = leg.multiplier;
    ++size;
  }
};

}  // namespace anvil11::hdr_fg_capture

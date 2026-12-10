// g++ -std=c++20 -Isrc -fsyntax-only tools/interop-test/anvil11_hdr_mode_request_test.cpp
#include "ports/anvil11_hdr_layout.h"

using namespace anvil11::hdr;

constexpr bool request_has_one_bounded_window(unsigned hz) {
  StreamSrRequest request;
  if (request.waiting(7) || request.accepts_echo(7, hz) || request.expired(7)) return false;
  request.begin(100);
  if (!request.waiting(100) || request.accepts_echo(100, hz)) return false;
  request.accepted_hz = hz;
  if (!request.accepts_echo(279, hz) || request.expired(279)) return false;
  if (request.accepts_echo(280, hz) || !request.expired(280)) return false;
  if (request.accepts_echo(110, hz == 60 ? 120 : 60)) return false;
  request.begin(125);  // A second request cannot inherit the first one's confirmed rate.
  if (request.accepts_echo(125, hz)) return false;
  request = {};  // a successful commitment closes the initial echo window
  return !request.accepts_echo(125, hz) && !request.expired(280);
}

constexpr bool checked_stream_modes() {
  for (unsigned hz = 0; hz <= 240; ++hz) {
    const auto canonical = stream_sr_layout(kLayoutOutput, hz, false);
    if (canonical.split() != (hz == 60 || hz == 120) ||
        stream_sr_layout(kGaslightPhoneSrLayout.output, hz, true).split() != (hz == 120) ||
        stream_sr_layout(kGaslightPhoneSrLayout.output, hz, false).split()) return false;
    for (int count = 0; count <= 6; ++count) {
      if (stream_fg_mode(canonical, count, true) != (canonical.split() && count == 2) ||
          stream_fg_mode(canonical, count, false) || stream_fg_mode(kGaslightPhoneSrLayout, count, true))
        return false;
    }
    StreamSrRequest request;
    request.begin(10);
    request.accepted_hz = hz;
    if (request.accepts_echo(11, hz) != (hz == 60 || hz == 120)) return false;
  }
  return true;
}

static_assert(checked_stream_modes());
static_assert(request_has_one_bounded_window(60) && request_has_one_bounded_window(120));
static_assert(stream_fg_cpu_pacing(true, "on", "auto"));
static_assert(stream_fg_cpu_pacing(true, "on", "cpu"));
static_assert(!stream_fg_cpu_pacing(false, "on", "auto"));
static_assert(!stream_fg_cpu_pacing(true, "off", "auto"));
static_assert(!stream_fg_cpu_pacing(true, "boost", "auto"));
static_assert(!stream_fg_cpu_pacing(true, "on", "driver"));
static_assert(!stream_sr_split(kCanonicalSrLayout, kLayoutOutput, false, true));
static_assert(stream_sr_split(kCanonicalSrLayout, kLayoutOutput, false, true, true));
static_assert(!stream_sr_split(kCanonicalSrLayout, kLayoutOutput, false, false, true));
static_assert(stream_sr_split(kCanonicalSrLayout, kLayoutOutput, true, true));
static_assert(!stream_sr_split(kCanonicalSrLayout, kLayoutOutput, true, false));  // restore the native allocation
static_assert(stream_sr_split(kCanonicalSrLayout, kLayoutQuality, false, true));
static_assert(!stream_sr_split(kCanonicalSrLayout, kLayoutQuality, false, false));
static_assert(!stream_sr_split(kCanonicalSrLayout, {1912, 880}, false, true, true));

static_assert(stream_sr_layout({1920, 1080}, 60, false) == kCanonicalSrLayout);
static_assert(stream_sr_layout({1920, 1080}, 120, true) == kCanonicalSrLayout);
static_assert(!stream_sr_layout({2868, 1320}, 120, false).split());
static_assert(!stream_sr_layout({2868, 1320}, 60, true).split());
static_assert(!stream_sr_layout({3036, 1320}, 120, true).split());
static_assert(!stream_sr_layout({2346, 1080}, 120, true).split());
static_assert(stream_sr_layout({2868, 1320}, 120, true) == kGaslightPhoneSrLayout);
static_assert(stream_sr_split(kGaslightPhoneSrLayout, {2868, 1320}, false, true, true));
static_assert(!stream_sr_split(kGaslightPhoneSrLayout, {2868, 1320}, false, true));
static_assert(!stream_sr_split(kGaslightPhoneSrLayout, {1721, 792}, false, true, true));

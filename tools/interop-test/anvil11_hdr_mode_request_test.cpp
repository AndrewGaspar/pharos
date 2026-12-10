// g++ -std=c++20 -Isrc -fsyntax-only tools/interop-test/anvil11_hdr_mode_request_test.cpp
#include "ports/anvil11_hdr_layout.h"

using namespace anvil11::hdr;

constexpr bool request_has_one_bounded_window() {
  StreamSrRequest request;
  if (request.waiting(7) || request.accepts_echo(7) || request.expired(7)) return false;
  request.begin(100);
  if (!request.waiting(100) || request.accepts_echo(100)) return false;
  request.accepted = true;
  if (!request.accepts_echo(279) || request.expired(279)) return false;
  if (request.accepts_echo(280) || !request.expired(280)) return false;
  request = {};  // a successful commitment closes the initial echo window
  return !request.accepts_echo(125) && !request.expired(280);
}

static_assert(request_has_one_bounded_window());
static_assert(!stream_sr_split(kCanonicalSrLayout, kLayoutOutput, false, true));
static_assert(stream_sr_split(kCanonicalSrLayout, kLayoutOutput, false, true, true));
static_assert(!stream_sr_split(kCanonicalSrLayout, kLayoutOutput, false, false, true));
static_assert(stream_sr_split(kCanonicalSrLayout, kLayoutOutput, true, true));
static_assert(!stream_sr_split(kCanonicalSrLayout, kLayoutOutput, true, false));  // restore the native allocation
static_assert(stream_sr_split(kCanonicalSrLayout, kLayoutQuality, false, true));
static_assert(!stream_sr_split(kCanonicalSrLayout, kLayoutQuality, false, false));
static_assert(!stream_sr_split(kCanonicalSrLayout, {1912, 880}, false, true, true));

static_assert(stream_sr_layout({1920, 1080}, 60, false) == kCanonicalSrLayout);
static_assert(!stream_sr_layout({1920, 1080}, 120, true).split());
static_assert(!stream_sr_layout({2868, 1320}, 120, false).split());
static_assert(!stream_sr_layout({2868, 1320}, 60, true).split());
static_assert(!stream_sr_layout({3036, 1320}, 120, true).split());
static_assert(!stream_sr_layout({2346, 1080}, 120, true).split());
static_assert(stream_sr_layout({2868, 1320}, 120, true) == kGaslightPhoneSrLayout);
static_assert(stream_sr_split(kGaslightPhoneSrLayout, {2868, 1320}, false, true, true));
static_assert(!stream_sr_split(kGaslightPhoneSrLayout, {2868, 1320}, false, true));
static_assert(!stream_sr_split(kGaslightPhoneSrLayout, {1721, 792}, false, true, true));

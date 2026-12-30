#include "head/viewer.h"

#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>
#include <utility>

#include "core/config.h"
#include "core/log.h"
#include "core/quiver.h"
#include "core/quiver_mod.h"
#include "fg/color.h"
#include "xr/eye_page.h"
#include "xr/eye_source.h"
#include "xr/session.h"

namespace aco::head {
using Microsoft::WRL::ComPtr;

namespace {
// viewer=eyes: the place that shows the game's own framing, metres. Taken with openxr.recenter_key or head.recentre and saved
// as head.centre; until that comes back from Quiver (or if it can't be saved), the place taken counts. z 0 = none: in front of
// the display's middle, at head.distance.
std::mutex g_seat_lock;
Vec3 g_taken;
float g_before[3];  // [head] centre when the place was taken
bool g_have_taken = false;
xr::SeatFinder g_finder;

Vec3 centre() {
  const HeadConfig& c = config().head;
  if (c.viewer != "eyes") return {};
  std::lock_guard guard(g_seat_lock);
  if (g_have_taken && std::equal(g_before, g_before + 3, c.centre)) return g_taken;
  g_have_taken = false;
  if (!(c.centre[2] >= 100 && c.centre[2] < 10000 && std::fabs(c.centre[0]) < 5000 && std::fabs(c.centre[1]) < 5000)) return {};
  return {c.centre[0] / 1000, c.centre[1] / 1000, c.centre[2] / 1000};
}

void set_centre(const Vec3& seat, const char* said) {
  char text[64];
  // In whole millimetres, as it is saved.
  snprintf(text, sizeof(text), "%ld,%ld,%ld", std::lround(seat.x * 1000), std::lround(seat.y * 1000), std::lround(seat.z * 1000));
  {
    std::lock_guard guard(g_seat_lock);
    g_taken = seat, g_have_taken = true;
    std::copy_n(config().head.centre, 3, g_before);
  }
  ACO_LOG("head: %s (%s mm)", said, text);
  quiver_changed(quiver_sdk(), "head.centre", text, 1);
}

// Once a Present: the key, and the choice in Sight, which goes back to "keep" by itself.
void look_for_recentre(const HeadConfig& c, bool pressed) {
  static std::string last = c.recentre;  // what stands there at the start was done long ago
  const std::string now = std::exchange(last, c.recentre) == c.recentre ? "keep" : c.recentre;
  if (now == "here" || now == "middle") quiver_changed(quiver_sdk(), "head.recentre", "keep", 1);
  if (c.viewer != "eyes" || c.mode == "off") {
    if (now != "keep") ACO_LOG("head: recentre=%s does nothing: it needs the window view and viewer=eyes", now.c_str());
    return;
  }
  if (now == "middle") {
    {
      std::lock_guard guard(g_seat_lock);
      g_finder.cancel();
    }
    return set_centre({}, "the middle is in front of the display again");
  }
  if (!pressed && now != "here") return;
  std::lock_guard guard(g_seat_lock);
  g_finder.ask();
}
}  // namespace

bool viewer_eyes(Eyes& out) {
  const HeadConfig& c = config().head;
  const float half = c.ipd / 2000;
  float at[3] = {c.at[0], c.at[1], c.at[2]};
  if (c.viewer == "eyes" || c.viewer == "openxr") {
    Setup s;
    viewer_setup(s);
    const float away = s.distance;
    const Vec3 mid = centre();
    const Eyes rest{{mid.x - half, mid.y, away}, {mid.x + half, mid.y, away}, false};
    if (c.viewer == "openxr") return xr::session_eyes(rest, out);
    xr::page_eyes(rest, out);
    xr::SeatFinder::Result result;
    Vec3 seat;
    {
      std::lock_guard guard(g_seat_lock);
      result = g_finder.step(out, xr::seconds());
      if (result == xr::SeatFinder::found) seat = g_finder.seat();
    }
    if (result == xr::SeatFinder::found) set_centre(seat, "the middle is where the viewer sits now");
    if (result == xr::SeatFinder::gave_up) ACO_LOG("head: the middle stays: the display's eye tracking didn't see the viewer for half a second on end");
    for (Vec3* eye : {&out.left, &out.right}) eye->x -= mid.x, eye->y -= mid.y;
    static std::atomic<const char*> told{nullptr};
    if (const char* from = xr::page_status(); from && told.exchange(from) != from) quiver_readout(quiver_sdk(), "head.eyes", from);
    return true;
  }
  if (c.viewer == "sway") {
    const double turn = 6.283185307179586 * std::fmod(xr::seconds() / std::max(c.period, .1f), 1.);
    at[0] += c.sway[0] * float(std::sin(turn));
    at[1] += c.sway[1] * float(std::sin(2 * turn));
    at[2] += c.sway[2] * float(std::cos(turn));
  } else if (c.viewer != "fixed") {
    return false;
  }
  out.left = {at[0] / 1000 - half, at[1] / 1000, at[2] / 1000};
  out.right = {at[0] / 1000 + half, at[1] / 1000, at[2] / 1000};
  out.tracking = true;
  return true;
}

void viewer_setup(Setup& s) {
  const HeadConfig& c = config().head;
  s.width = c.screen_width / 1000;
  s.distance = c.distance / 1000;
  s.depth = c.depth;
  s.motion = c.motion;
  s.reach = c.reach / 1000;
  if (const Vec3 mid = centre(); mid.z > 0) s.distance = mid.z;
  const xr::Screen shown = c.viewer == "openxr" ? xr::session_screen() : xr::Screen{};
  if (!(shown.width > 0)) return;
  s.width = shown.width;
  if (shown.headset) s.depth = config().openxr.depth, s.reach = config().openxr.reach;
  else s.reach *= shown.distance / s.distance;
  s.distance = shown.distance;
}

void viewer_on_present(IDXGISwapChain* sc, PFN_GetBuffer real_get_buffer, bool side_by_side, bool wide) {
  const HeadConfig& c = config().head;
  const OpenxrConfig& x = config().openxr;
  static bool was_down = false;
  const int key = config_key_vk(x.recenter_key);
  const bool down = key && (GetAsyncKeyState(key) & 0x8000), pressed = down && !was_down;
  was_down = down;
  look_for_recentre(c, pressed);
  if (c.viewer != "openxr") return xr::session_stop();
  xr::session_options({x.display == "headset" ? xr::Options::headset : x.display == "panel" ? xr::Options::panel : xr::Options::automatic,
                       c.openxr_on_nvidia, c.screen_width / 1000, c.distance / 1000, x.width, x.distance, x.height, x.predict,
                       x.layer == "projection"});
  if (pressed) xr::session_recentre();

  DXGI_SWAP_CHAIN_DESC d{};
  const bool hdr = SUCCEEDED(sc->GetDesc(&d)) && fg_color::is_hdr(fg_color::space(sc, d.BufferDesc.Format));
  static bool told = false;
  if (hdr && !told) ACO_LOG("openxr: nothing to show: the game's HDR is on, and the session is SDR");
  told = hdr;
  if (hdr) return xr::session_blank();
  ComPtr<ID3D11Texture2D> picture;
  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> imm;
  if (FAILED(real_get_buffer(sc, 0, IID_PPV_ARGS(&picture)))) return;
  picture->GetDevice(&dev);
  dev->GetImmediateContext(&imm);
  xr::session_show(dev.Get(), imm.Get(), picture.Get(),
                   wide ? xr::Layout::full : side_by_side ? xr::Layout::squeezed : xr::Layout::flat);
}
}  // namespace aco::head

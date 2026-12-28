#include "head/viewer.h"

#include <windows.h>
#include <wrl/client.h>

#include <atomic>

#include "core/config.h"
#include "core/log.h"
#include "core/quiver.h"
#include "core/quiver_mod.h"
#include "fg/color.h"
#include "xr/eye_source.h"
#include "xr/session.h"

namespace aco::head {
using Microsoft::WRL::ComPtr;

bool viewer_eyes(Eyes& out) {
  const HeadConfig& c = config().head;
  const float half = c.ipd / 2000;
  float at[3] = {c.at[0], c.at[1], c.at[2]};
  if (c.viewer == "eyes" || c.viewer == "openxr") {
    Setup s;
    viewer_setup(s);
    const float away = s.distance;
    const Eyes rest{{-half, 0, away}, {half, 0, away}, false};
    if (c.viewer == "openxr") return xr::session_eyes(rest, out);
    xr::page_eyes(rest, out);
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
  const xr::Screen shown = c.viewer == "openxr" ? xr::session_screen() : xr::Screen{};
  if (!(shown.width > 0)) return;
  s.width = shown.width;
  if (shown.headset) s.depth = config().openxr.depth, s.reach = config().openxr.reach;
  else s.reach *= shown.distance / s.distance;
  s.distance = shown.distance;
}

void viewer_on_present(IDXGISwapChain* sc, PFN_GetBuffer real_get_buffer, bool side_by_side, bool wide) {
  const HeadConfig& c = config().head;
  if (c.viewer != "openxr") return xr::session_stop();
  const OpenxrConfig& x = config().openxr;
  xr::session_options({x.display == "headset" ? xr::Options::headset : x.display == "panel" ? xr::Options::panel : xr::Options::automatic,
                       c.openxr_on_nvidia, c.screen_width / 1000, c.distance / 1000, x.width, x.distance, x.height, x.predict,
                       x.layer == "projection"});
  static bool was_down = false;
  const int key = config_key_vk(x.recenter_key);
  const bool down = key && (GetAsyncKeyState(key) & 0x8000);
  if (down && !was_down) xr::session_recentre();
  was_down = down;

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

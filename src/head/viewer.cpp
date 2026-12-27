#include "head/viewer.h"

#include <windows.h>
#include <wrl/client.h>

#include "core/config.h"
#include "core/log.h"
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
    const float away = c.distance / 1000;
    const Eyes rest{{-half, 0, away}, {half, 0, away}, false};
    return c.viewer == "eyes" ? xr::page_eyes(rest, out) : xr::session_eyes(rest, out);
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

float viewer_width() {
  const HeadConfig& c = config().head;
  const float shown = c.viewer == "openxr" ? xr::session_width() : 0;
  return shown > 0 ? shown : c.screen_width / 1000;
}

void viewer_on_present(IDXGISwapChain* sc, PFN_GetBuffer real_get_buffer, bool side_by_side, bool nvidia) {
  const HeadConfig& c = config().head;
  bool on = c.mode != "off" && c.viewer == "openxr";
  const char* why = nullptr;
  DXGI_SWAP_CHAIN_DESC d{};
  if (on && !side_by_side) why = "[stereo] is off: there is one eye's picture only";
  else if (on && SUCCEEDED(sc->GetDesc(&d)) && fg_color::is_hdr(fg_color::space(sc, d.BufferDesc.Format)))
    why = "the game's HDR is on, and the session is SDR";
  // A second window with a device of its own in this process can lose the game's device there (docs/OPENXR.md).
  else if (on && nvidia && !c.openxr_on_nvidia) why = "on NVIDIA it can crash the game ([head] openxr_on_nvidia=1 allows it)";
  static const char* told = nullptr;
  if (why && why != told) ACO_LOG("openxr: off: %s", why);
  told = why;
  on &= !why;
  if (!on) return xr::session_stop();
  ComPtr<ID3D11Texture2D> picture;
  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> imm;
  if (FAILED(real_get_buffer(sc, 0, IID_PPV_ARGS(&picture)))) return;
  picture->GetDevice(&dev);
  dev->GetImmediateContext(&imm);
  xr::session_show(dev.Get(), imm.Get(), picture.Get());
}
}  // namespace aco::head

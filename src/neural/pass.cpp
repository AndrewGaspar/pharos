#include "neural/pass.h"

#include <wrl/client.h>

#include <cstdint>

#include "core/config.h"
#include "core/lab.h"
#include "core/log.h"
#include "neural/neural.h"

namespace aco {
namespace {
using Microsoft::WRL::ComPtr;
struct Eye {
  NVSDK_NGX_Handle* handle = nullptr;
  ngx::Params params;  // the core's capability parameters: with freshly allocated ones the library is reported not to start
  ComPtr<ID3D11Texture2D> out;
  unsigned width = 0, height = 0;
  int preset = -1;
  bool ran_last_time = false;
} g_eye[2];
bool g_refused = false;

bool refuse(const char* step, NVSDK_NGX_Result r) {
  ACO_LOG("neural: refused at %s: %s (0x%08x); off until the game ends", step, ngx::result_str(r), unsigned(r));
  g_refused = true;
  return false;
}
bool ensure(ID3D11Device* dev, ID3D11DeviceContext* ctx, Eye& e, const D3D11_TEXTURE2D_DESC& picture, const neural::Look& look) {
  if (e.handle && e.width == picture.Width && e.height == picture.Height && e.preset == look.preset) return true;
  if (e.handle) ngx::release_feature(e.handle), e.handle = nullptr;
  e.ran_last_time = false;
  if (!e.params) {
    e.params = ngx::capability_params();
    if (!e.params) return refuse("capability parameters", NVSDK_NGX_Result_Fail);
    int available = -1, old_driver = -1, first = 0;
    e.params.get("DLSSNR.Available", &available), e.params.get("DLSSNR.NeedsUpdatedDriver", &old_driver), e.params.get("DLSSNR.FeatureInitResult", &first);
    ACO_LOG("neural: available=%d, needs a newer driver=%d, first answer %s", available, old_driver, ngx::result_str(NVSDK_NGX_Result(first)));
    if (available == 0) return refuse("available", NVSDK_NGX_Result(first));
  }
  auto d = picture;
  d.Usage = D3D11_USAGE_DEFAULT, d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, d.CPUAccessFlags = d.MiscFlags = 0;
  if (FAILED(dev->CreateTexture2D(&d, nullptr, e.out.ReleaseAndGetAddressOf()))) return refuse("its texture", NVSDK_NGX_Result_FAIL_OutOfGPUMemory);
  neural::set_create(e.params, d.Width, d.Height, look);
  NVSDK_NGX_Result r{};
  e.handle = ngx::create_feature(ctx, neural::feature, e.params, &r);
  if (!e.handle) return refuse("create", r);
  e.width = d.Width, e.height = d.Height, e.preset = look.preset;
  ACO_LOG("neural: DLSS 5 (eye %d) %ux%u, preset %d; the library says %llu MB", int(&e - g_eye), d.Width, d.Height, look.preset, neural::memory(e.params) >> 20);
  return true;
}
}  // namespace

bool neural_pass(ID3D11Device* dev, ID3D11DeviceContext* ctx, const NeuralInputs& in) {
  const NeuralConfig& c = config().neural;
  Eye& e = g_eye[in.eye & 1];
  if (!c.enabled || g_refused || !lab_active() || !in.picture || !in.depth || !in.motion) {
    e.ran_last_time = false;
    return false;
  }
  neural::Look look;
  look.preset = c.preset, look.style = unsigned(c.style), look.intensity = c.intensity, look.tone = c.tone, look.structure = c.structure;
  look.auto_mask = c.auto_mask, look.skin = c.skin;
  D3D11_TEXTURE2D_DESC d;
  in.picture->GetDesc(&d);
  if (!ensure(dev, ctx, e, d, look)) return false;
  neural::Frame<ID3D11Resource> f;
  f.color = in.picture, f.output = e.out.Get(), f.depth = in.depth, f.motion = in.motion;
  f.width = d.Width, f.height = d.Height, f.guide_width = in.guide_width, f.guide_height = in.guide_height;
  f.motion_x = in.motion_x, f.motion_y = in.motion_y, f.jitter_x = in.jitter_x, f.jitter_y = in.jitter_y;
  f.depth_inverted = true, f.reset = in.reset || !e.ran_last_time;
  neural::set_frame(e.params, f, look);
  const auto r = ngx::evaluate(ctx, e.handle, e.params);
  if (NVSDK_NGX_FAILED(r)) return refuse("evaluate", r);
  if (!e.ran_last_time) ACO_LOG("neural: on (eye %d), guides %ux%u, style %u, intensity %g, tone %g, structure %g", in.eye & 1, in.guide_width, in.guide_height, look.style, look.intensity, look.tone, look.structure);
  e.ran_last_time = true;
  ctx->CopyResource(in.picture, e.out.Get());
  return true;
}

}  // namespace aco

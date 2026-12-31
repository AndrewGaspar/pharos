#include "neural/pass.h"

#include <wrl/client.h>

#include <algorithm>
#include <vector>

#include "core/config.h"
#include "core/function_key.h"
#include "core/lab.h"
#include "core/log.h"
#include "fg/fg_d3d12.h"
#include "neural/bridge.h"
#include "neural/pairs.h"

namespace aco {
namespace {
neural::Bridge& bridge() {
  static auto* b = new neural::Bridge;  // never destroyed: its thread and the GPU may outlive the process's exit
  return *b;
}
void report() {
  static ULONGLONG last = GetTickCount64();
  if (GetTickCount64() - last < 2000) return;
  last = GetTickCount64();
  const auto t = bridge().times();
  if (!t.frames) return;
  ACO_LOG("perf: neural gpu ms: copies there %.3f, way there %.3f, DLSS 5 %.3f, way back %.3f, copy back %.3f; cpu %.3f (%u frames, the ways from %u)", t.copy_in, t.there, t.network, t.back,
          t.copy_out, t.cpu, t.frames, t.comparable);
}
int g_presents_without = 0;  // presents since the upscaler came by
bool g_video = false;
bool g_on = false;  // [neural] enabled, or what the key made of it since
bool g_dlss = false;  // DLSS had a picture since the last look
void update_on(const NeuralConfig& c) {
  static bool first = true, was = false, down = false;
  if (first || c.enabled != was) {
    if (!first) ACO_LOG("neural: [neural] enabled=%d in the ini -> DLSS 5 %s", c.enabled, c.enabled ? "on" : "off");
    first = false, g_on = was = c.enabled;
  }
  const int key = function_key(std::string_view(c.toggle_key));
  const bool now = key && (GetAsyncKeyState(key) & 0x8000);
  if (now && !down) g_on = !g_on, ACO_LOG("neural: key %s -> DLSS 5 %s", c.toggle_key.c_str(), g_on ? "on" : "off");
  down = now;
}

bool pass(ID3D11Device* dev, ID3D11DeviceContext* ctx, const NeuralInputs& in, bool video) {
  const NeuralConfig& c = config().neural;
  static bool ran[2]{};
  const int eye = in.eye & 1;
  if (!g_on || bridge().refused() || !in.picture || !in.depth || !in.motion) {
    ran[eye] = false;
    return false;
  }
  if (!bridge().started()) {
    ID3D12Device* d12 = nullptr;
    const int state = fg12_device(&d12);
    static int said = -1;
    if (said != state) said = state, ACO_LOG("neural: frame generation's Direct3D 12 device %s", state == 2 ? "is there" : state == 3 ? "isn't to be had: DLSS 5 stays off" : "isn't ready yet: the picture stays as it is until then");
    if (state != 2 || !bridge().start(dev, d12, ngx::core_module())) return false;
  }
  neural::Look look;
  look.preset = c.preset, look.style = unsigned(c.style), look.intensity = c.intensity, look.tone = c.tone, look.structure = c.structure;
  look.auto_mask = c.auto_mask, look.skin = c.skin;
  neural::Frame11 f;
  f.picture = in.picture, f.depth = in.depth, f.motion = in.motion, f.guide_width = in.guide_width, f.guide_height = in.guide_height;
  f.motion_x = in.motion_x, f.motion_y = in.motion_y, f.jitter_x = in.jitter_x, f.jitter_y = in.jitter_y;
  f.depth_inverted = true, f.reset = in.reset || !ran[eye] || video, f.eye = eye;
  f.feed = {neural::Feed::As(c.feed), c.history, c.depth};
  const bool was = ran[eye];
  neural::pairs_before(dev, ctx, in.picture);
  ran[eye] = bridge().run(ctx, f, look);
  neural::pairs_after(ctx, in.picture, ran[eye], {f.reset || !c.history, video, eye, look.preset, look.style});
  if (ran[eye] && !was)
    ACO_LOG("neural: on (eye %d), guides %ux%u, style %u, intensity %g, tone %g, structure %g, feed %d, history %d, depth %d", eye, in.guide_width, in.guide_height, look.style, look.intensity, look.tone, look.structure, c.feed, c.history, c.depth);
  report();
  return ran[eye];
}

template <class T>
using ComPtr = Microsoft::WRL::ComPtr<T>;
struct Film {
  ComPtr<ID3D11Texture2D> picture, depth, motion;
  UINT width = 0, height = 0;
} g_film;
bool film_ready(ID3D11Device* dev, UINT width, UINT height) {
  if (g_film.width == width && g_film.height == height) return true;
  g_film = {};
  D3D11_TEXTURE2D_DESC t{width, height, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0};
  if (FAILED(dev->CreateTexture2D(&t, nullptr, &g_film.picture))) return false;
  t.Width = std::max(1u, width / 2), t.Height = std::max(1u, height / 2), t.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  const std::vector<float> zero(size_t(t.Width) * t.Height);  // four bytes a pixel in both; as a depth it is far away
  const D3D11_SUBRESOURCE_DATA s{zero.data(), t.Width * 4, 0};
  t.Format = DXGI_FORMAT_R32_FLOAT;
  if (FAILED(dev->CreateTexture2D(&t, &s, &g_film.depth))) return false;
  t.Format = DXGI_FORMAT_R16G16_FLOAT;
  if (FAILED(dev->CreateTexture2D(&t, &s, &g_film.motion))) return false;
  g_film.width = width, g_film.height = height;
  return true;
}
}  // namespace

bool neural_pass(ID3D11Device* dev, ID3D11DeviceContext* ctx, const NeuralInputs& in) {
  g_presents_without = 0, g_dlss = true;
  return pass(dev, ctx, in, false);
}

void neural_on_present(IDXGISwapChain* sc) {
  const NeuralConfig& c = config().neural;
  update_on(c);
  if (g_on && g_dlss && !bridge().refused()) fg12_start_device(sc);  // once; it does nothing after that
  if (!lab_active()) return;
  neural::pairs_init();
  const bool film = ++g_presents_without > 3 && c.video && g_on && !bridge().refused();
  if (film != g_video) g_video = film, ACO_LOG("neural: %s", film ? "no upscaler: the finished picture goes to the network, as with a film" : "the finished picture is left alone");
  if (!film) return;
  ComPtr<ID3D11Texture2D> back;
  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> ctx;
  if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&back)))) return;
  back->GetDevice(&dev), dev->GetImmediateContext(&ctx);
  D3D11_TEXTURE2D_DESC d;
  back->GetDesc(&d);
  const bool rgba = d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || d.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS;
  if (!rgba || d.SampleDesc.Count != 1 || !film_ready(dev.Get(), d.Width, d.Height)) {
    static bool said = false;
    if (!said) said = true, ACO_LOG("neural: this picture can't go over: %ux%u, format %d", d.Width, d.Height, d.Format);
    return;
  }
  ctx->CopyResource(g_film.picture.Get(), back.Get());
  NeuralInputs in;
  in.picture = g_film.picture.Get(), in.depth = g_film.depth.Get(), in.motion = g_film.motion.Get();
  in.guide_width = std::max(1u, d.Width / 2), in.guide_height = std::max(1u, d.Height / 2);
  if (pass(dev.Get(), ctx.Get(), in, true)) ctx->CopyResource(back.Get(), g_film.picture.Get());
}

}  // namespace aco

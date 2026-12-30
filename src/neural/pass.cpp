#include "neural/pass.h"

#include "core/config.h"
#include "core/lab.h"
#include "core/log.h"
#include "fg/fg_d3d12.h"
#include "neural/bridge.h"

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
}  // namespace

bool neural_pass(ID3D11Device* dev, ID3D11DeviceContext* ctx, const NeuralInputs& in) {
  const NeuralConfig& c = config().neural;
  static bool ran[2]{};
  const int eye = in.eye & 1;
  if (!c.enabled || bridge().refused() || !lab_active() || !in.picture || !in.depth || !in.motion) {
    ran[eye] = false;
    return false;
  }
  if (!bridge().started()) {
    ID3D12Device* d12 = nullptr;
    const int state = fg12_device(&d12);
    static int said = -1;
    if (said != state) said = state, ACO_LOG("neural: frame generation's Direct3D 12 device %s", state == 2 ? "is there" : state == 3 ? "isn't to be had: DLSS 5 stays off" : "isn't ready yet ([fg] mode=d3d12 starts it)");
    if (state != 2 || !bridge().start(dev, d12, ngx::core_module())) return false;
  }
  neural::Look look;
  look.preset = c.preset, look.style = unsigned(c.style), look.intensity = c.intensity, look.tone = c.tone, look.structure = c.structure;
  look.auto_mask = c.auto_mask, look.skin = c.skin;
  neural::Frame11 f;
  f.picture = in.picture, f.depth = in.depth, f.motion = in.motion, f.guide_width = in.guide_width, f.guide_height = in.guide_height;
  f.motion_x = in.motion_x, f.motion_y = in.motion_y, f.jitter_x = in.jitter_x, f.jitter_y = in.jitter_y;
  f.depth_inverted = true, f.reset = in.reset || !ran[eye], f.eye = eye;
  f.feed = {neural::Feed::As(c.feed), c.history, c.depth};
  const bool was = ran[eye];
  ran[eye] = bridge().run(ctx, f, look);
  if (ran[eye] && !was)
    ACO_LOG("neural: on (eye %d), guides %ux%u, style %u, intensity %g, tone %g, structure %g, feed %d, history %d, depth %d", eye, in.guide_width, in.guide_height, look.style, look.intensity, look.tone, look.structure, c.feed, c.history, c.depth);
  report();
  return ran[eye];
}

}  // namespace aco

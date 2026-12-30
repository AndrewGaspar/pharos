#pragma once
// The call of DLSS 5 ("DLSS NR", NGX feature 18), for the test program (tools/probe/neural_test.cpp) and for the switch in Pharos. Always through the
// driver's NGX core and under Pharos's own application number: if that is refused, it stays off (docs/DLSS5.md, "The check on the caller").
// NVIDIA's header with these names (nvsdk_ngx_defs_dlssnr.h) isn't public. The names are as public programs use them; the values and their defaults
// follow RTX Remix's rtx_dlss_neural_rendering.h.
#include <nvsdk_ngx_defs.h>

#include <string>

#include "dlss/ngx.h"

namespace aco::neural {

constexpr auto feature = static_cast<NVSDK_NGX_Feature>(18);

struct Look {
  int preset = 2;          // the network: 1 full, 2 light and fast (what Remix always uses), 0 the library's choice. Fixed when the feature is made
  unsigned style = 0;      // 0, 1, 2: Remix's models A, B, C
  float intensity = 1.0f, tone = 0.3f, structure = 0.7f;
  bool auto_mask = true;   // finds characters by itself
  float skin = 0.5f;       // with the automatic mask only
};

template <class Resource>
struct Frame {
  Resource *color{}, *output{}, *depth{}, *motion{};
  unsigned width{}, height{};              // of the picture, before and after
  unsigned guide_width{}, guide_height{};  // of depth and motion
  float motion_x{}, motion_y{};            // times the motion texture = pixels of the guides, from this frame to the one before
  float jitter_x{}, jitter_y{};            // pixels of the guides
  bool depth_inverted{}, reset{};
};

inline void set_create(ngx::Params& p, unsigned width, unsigned height, const Look& look) {
  p.set("DLSSNR.Width", width);
  p.set("DLSSNR.Height", height);
  p.set("DLSSNR.Hint.Render.Preset", look.preset);
  p.set("DLSSNR.Enabled", 1);
  p.set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
  p.set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
  p.set(NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, 1);
}

template <class Resource>
void set_frame(ngx::Params& p, const Frame<Resource>& f, const Look& look) {
  const auto part = [&](const char* name, Resource* r, unsigned w, unsigned h) {
    const std::string n = std::string("DLSSNR.") + name;
    p.set(n.c_str(), r);
    p.set((n + "SubrectBaseX").c_str(), 0u);
    p.set((n + "SubrectBaseY").c_str(), 0u);
    p.set((n + "SubrectWidth").c_str(), w);
    p.set((n + "SubrectHeight").c_str(), h);
  };
  part("Color", f.color, f.width, f.height);
  part("Output", f.output, f.width, f.height);
  part("Depth", f.depth, f.guide_width, f.guide_height);
  part("MVec", f.motion, f.guide_width, f.guide_height);
  p.set("DLSSNR.ControlMask", static_cast<Resource*>(nullptr));
  p.set("DLSSNR.Width", f.width);
  p.set("DLSSNR.Height", f.height);
  p.set("DLSSNR.MVecScaleX", f.motion_x);
  p.set("DLSSNR.MVecScaleY", f.motion_y);
  p.set(NVSDK_NGX_Parameter_Jitter_Offset_X, f.jitter_x);
  p.set(NVSDK_NGX_Parameter_Jitter_Offset_Y, f.jitter_y);
  p.set("DLSSNR.DepthInverted", f.depth_inverted ? 1 : 0);
  p.set("DLSSNR.Reset", f.reset ? 1 : 0);
  p.set("DLSSNR.Enabled", 1);
  p.set("DLSSNR.UICorrection", 0);  // it runs before the HUD is drawn
  p.set("DLSSNR.Intensity", look.intensity);
  p.set("DLSSNR.LocalToneStrength", look.tone);
  p.set("DLSSNR.LocalStructureStrength", look.structure);
  p.set("DLSSNR.Style", look.style);
  p.set("DLSSNR.UseAutoMask", look.auto_mask ? 1 : 0);
  p.set("DLSSNR.MaskBlendMode", look.auto_mask ? 2 : 0);  // the smaller of the two masks | none
  p.set("DLSSNR.SkinStructureStrength", look.auto_mask ? look.skin : 0.0f);
}

// What the library says it has allocated on the card, in bytes; 0 if it doesn't say.
inline unsigned long long memory(ngx::Params& p) {
  void* callback = nullptr;
  if (!p.get("DLSSNRGetStatsCallback", &callback) || !callback) return 0;
  if (NVSDK_NGX_FAILED(reinterpret_cast<NVSDK_NGX_Result(__cdecl*)(NVSDK_NGX_Parameter*)>(callback)(p.get()))) return 0;
  unsigned long long bytes = 0;
  return p.get(NVSDK_NGX_Parameter_SizeInBytes, &bytes) ? bytes : 0;
}

}  // namespace aco::neural

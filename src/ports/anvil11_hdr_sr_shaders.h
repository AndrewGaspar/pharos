#pragma once

#include <cstddef>
#include <cstdint>

namespace anvil11::hdr {

// Shader constants for a same-owner, same-frame and same-eye set of scene and HUD textures.
// The offsets locate output pixel centres in the retained render-resolution source.
struct alignas(16) SrShaderParams {
  uint32_t input_width, input_height;
  uint32_t output_width, output_height;
  float render_offset_x, render_offset_y;
  float paper_white_nits, peak_nits;
  float hud_scale = 1;  // the HUD's white over paper white
  float unused[3]{};
};
static_assert(sizeof(SrShaderParams) == 48);
static_assert(offsetof(SrShaderParams, render_offset_x) == 16);

bool valid_sr_shader_params(const SrShaderParams& params);

// ps_5_0 entry points and their bindings. Each writes private single-sample FP16 RGBA.
// prefilter: t0 exposed FP16, t1 pre-HUD gamma-encoded grade through a raw RGBA8 UNORM SRV.
// prepareGainGuide: t1 same grade, t2 the exact normalized FP16 texture submitted to HDR SR.
// composeOutput: t3 finite normalized HDR SR result, t4 matched FP16 RGB gain guide,
// and t5 raw RGBA8 UNORM 2x MSAA output-sized HUD. All three must fill the same output viewport.
// composeSpatialHud: same bindings, with the diagnostic HUD at native render extent.
// encodeForFilter, decodeFiltered: t3 linear scene or filtered code values (anvil11_hdr_filter.h).
// The caller validates the texture shapes, graph receipts, pixel origin and stable SR output.
extern const char kSrSceneShaders[];

}  // namespace anvil11::hdr

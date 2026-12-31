#include "rig/capture.h"
#include "rig/local_lights.h"
#include "rig/optical_gi/gather.h"
#include "rig/optical_gi/pages.h"
#include "rig/gi_consumer.h"
#include "rig/occlusion.h"
#include "core/d3d11_title.h"
#include "core/ctxhooks.h"
#include "core/screen.h"

#include <windows.h>
#include <d3d11_1.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <mutex>

#include "core/cbshadow.h"
#include "core/config.h"
#include "core/d3d11_forward.h"
#include "core/ctxgate.h"
#include "core/hook.h"
#include "core/log.h"
#include "core/memtool.h"
#include "world/world.h"
#ifdef AEGIS_ODYSSEY
#include "world/cinefill.h"
#include "world/dialog_pan.h"
#include "world/hud.h"
#endif
#include "core/shaders.h"
#include "core/vtidx.h"
#include "dlss/upscaler.h"
#include "dlss/particle_sampling.h"
#include "stereo/camera.h"
#include "stereo/markers.h"
#include "stereo/cursor.h"
#include "stereo/record.h"
#include "stereo/temporal.h"
#include "stereo/stereo.h"
#include "trace/trace.h"
#include "trace/ui_dump.h"

namespace aco {

namespace {

using namespace vt;
using Microsoft::WRL::ComPtr;
constexpr GUID kParticleSampleShader = {0xaa03b727, 0x6d49, 0x457d, {0xb0,0x68,0x22,0xde,0xa7,0x3e,0x24,0x2a}};
constexpr GUID kEngineRenderer = {0x7df65a03, 0x5113, 0x49f5, {0x84,0x40,0x31,0xb4,0x25,0x34,0x58,0xd6}};

// Per-context class of the bound pixel shader. Contexts are few (immediate + ~9 deferred), so a
// small linear table keeps lookups lock-free.
struct CtxState {
  std::atomic<ID3D11DeviceContext*> ctx{nullptr};
  std::atomic<ShaderClass> ps{ShaderClass::None};
  std::atomic<ShaderClass> cs{ShaderClass::None};
  // The bound shader when it is a CamEffect (stereo camera copies) or an Origins culling pass, else null.
  std::atomic<ID3D11DeviceChild*> ps_fx{nullptr};
  std::atomic<ID3D11DeviceChild*> cs_fx{nullptr};
  std::atomic<bool> cs_has_classes{false};
  std::atomic<rig::local_lights::Pass> local_lights{rig::local_lights::Pass::None};
};
constexpr size_t kMaxContexts = 64;
CtxState g_ctx[kMaxContexts];
std::mutex g_ctx_mutex;

CtxState* state_for(ID3D11DeviceContext* ctx) {
  for (auto& s : g_ctx) {
    ID3D11DeviceContext* c = s.ctx.load(std::memory_order_acquire);
    if (c == ctx) return &s;
    if (!c) break;
  }
  std::lock_guard lock(g_ctx_mutex);
  for (auto& s : g_ctx) {
    ID3D11DeviceContext* c = s.ctx.load();
    if (c == ctx) return &s;
    if (!c) {
      s.ps.store(ShaderClass::None);
      s.cs.store(ShaderClass::None);
      s.ctx.store(ctx, std::memory_order_release);
      return &s;
    }
  }
  return nullptr;
}

inline ShaderClass ps_class(ID3D11DeviceContext* ctx) {
  CtxState* s = state_for(ctx);
  return s ? s->ps.load(std::memory_order_relaxed) : ShaderClass::None;
}

#define ORIG(T, slot) orig<T>(self, slot)

// ---- context hooks ---------------------------------------------------------------------------

void STDMETHODCALLTYPE hk_PSSetShader(ID3D11DeviceContext* self, ID3D11PixelShader* ps, ID3D11ClassInstance* const* ci, UINT n) {
  if (ACO_REC_WANT(self)) rec_ps_set_shader(ps, ci, n);
  ctx_gate(self);
  if (CtxState* s = state_for(self)) {
    ShaderClass c = shader_class_fast(ps);
    s->ps.store(c, std::memory_order_relaxed);
    s->ps_fx.store(c == ShaderClass::CamEffect ? ps : nullptr, std::memory_order_relaxed);
  }
  ORIG(decltype(hk_PSSetShader), Context_PSSetShader)(self, ps, ci, n);
}

void STDMETHODCALLTYPE hk_CSSetShader(ID3D11DeviceContext* self, ID3D11ComputeShader* cs, ID3D11ClassInstance* const* ci,
                                      UINT n) {
  if (ACO_REC_WANT(self)) rec_cs_set_shader(cs, ci, n);
  ctx_gate(self);
  if (CtxState* s = state_for(self)) {
    ShaderClass c = shader_class_fast(cs);
    s->cs.store(c, std::memory_order_relaxed);
    s->cs_has_classes.store(n != 0, std::memory_order_relaxed);
    if (title::origins && rig::local_lights::requested.load(std::memory_order_relaxed))
      s->local_lights.store(n ? rig::local_lights::Pass::None : rig::local_lights::pass(shader_hash(cs)),
                            std::memory_order_relaxed);
    const bool camera = c == ShaderClass::CamEffect || (title::origins && c == ShaderClass::Culling);
    s->cs_fx.store(camera ? cs : nullptr, std::memory_order_relaxed);
  }
  ORIG(decltype(hk_CSSetShader), Context_CSSetShader)(self, cs, ci, n);
}

// A draw/dispatch with a CamEffect shader bound: its camera copies per eye around the call.
template <typename F>
inline bool cam_effect_call(ID3D11DeviceContext* ctx, bool compute, F&& issue, const UINT* groups = nullptr) {
  if (!g_cam_on.load(std::memory_order_relaxed)) return false;
  CtxState* s = state_for(ctx);
  ID3D11DeviceChild* sh = s ? (compute ? s->cs_fx : s->ps_fx).load(std::memory_order_relaxed) : nullptr;
  if (!sh) return false;
  CamFx fx;
  cam_effect_begin(ctx, compute ? kCS : kPS, sh, &fx);
  issue();
  if (title::origins && groups && fx.optical_occlusion && rig::armed() && !s->cs_has_classes.load(std::memory_order_relaxed))
    rig::dispatch_occlusion(ctx, static_cast<ID3D11ComputeShader*>(sh), groups[0], groups[1], groups[2]);
  cam_effect_end(ctx, &fx);
  return true;
}

inline bool skinning_cs(ID3D11DeviceContext* ctx) {
  CtxState* s = state_for(ctx);
  return s && s->cs.load(std::memory_order_relaxed) == ShaderClass::Skinning;
}

inline bool culling_cs(ID3D11DeviceContext* ctx) {
  CtxState* s = state_for(ctx);
  return s && s->cs.load(std::memory_order_relaxed) == ShaderClass::Culling;
}

void STDMETHODCALLTYPE hk_ClearState(ID3D11DeviceContext* self) {
  if (ACO_REC_WANT(self)) rec_clear_state();
  ctx_gate(self);
  if (CtxState* s = state_for(self)) {
    s->ps.store(ShaderClass::None, std::memory_order_relaxed);
    s->cs.store(ShaderClass::None, std::memory_order_relaxed);
    s->ps_fx.store(nullptr, std::memory_order_relaxed);
    s->cs_fx.store(nullptr, std::memory_order_relaxed);
    s->local_lights.store(rig::local_lights::Pass::None, std::memory_order_relaxed);
  }
  ORIG(decltype(hk_ClearState), Context_ClearState)(self);
}

// skipdraw experiment (trace/skipdraw.txt): drop draws matching a pixel-shader hash prefix.
inline bool skip_this_draw(ID3D11DeviceContext* self, UINT count) {
  if (!skipdraw_active()) return false;
  ID3D11PixelShader* ps = nullptr;
  self->PSGetShader(&ps, nullptr, nullptr);
  bool hit = ps && skipdraw_match(shader_hash(ps), count);
  if (ps) ps->Release();
  return hit;
}

// Each of the four samples in this target represents a different internal scene
// pixel. The game's unpack CS preserves them. Only change shading in that pass.
template <typename F>
bool draw_sampled_particle(ID3D11DeviceContext* ctx, F&& issue) {
  if (!config().enabled || !config().particle_samples) return false;
  ComPtr<ID3D11RenderTargetView> color;
  ComPtr<ID3D11DepthStencilView> depth;
  ctx->OMGetRenderTargets(1, color.GetAddressOf(), depth.GetAddressOf());
  if (!color || !depth) return false;
  D3D11_RENDER_TARGET_VIEW_DESC rt{};
  D3D11_DEPTH_STENCIL_VIEW_DESC ds{};
  color->GetDesc(&rt);
  depth->GetDesc(&ds);
  if (rt.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2DMS || rt.Format != DXGI_FORMAT_R16G16B16A16_FLOAT ||
      ds.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2DMS || ds.Format != DXGI_FORMAT_D32_FLOAT_S8X24_UINT) return false;
  ComPtr<ID3D11Resource> resource;
  ComPtr<ID3D11Texture2D> texture;
  color->GetResource(resource.GetAddressOf());
  if (FAILED(resource.As(&texture))) return false;
  D3D11_TEXTURE2D_DESC desc{};
  texture->GetDesc(&desc);
  if (desc.SampleDesc.Count != 4) return false;

  ComPtr<ID3D11PixelShader> game, sampled;
  ctx->PSGetShader(game.GetAddressOf(), nullptr, nullptr);
  UINT size = sizeof(ID3D11PixelShader*);
  if (!game || FAILED(game->GetPrivateData(kParticleSampleShader, &size, sampled.GetAddressOf())) || !sampled)
    return false;
  auto bind = orig<decltype(hk_PSSetShader)>(ctx, Context_PSSetShader);
  if (trace_capturing()) trace_note(ctx, "\"what\":\"particle-samples\",\"ps\":\"" + hex64(shader_hash(game.Get())) + "\"");
  bind(ctx, sampled.Get(), nullptr, 0);
  issue();
  bind(ctx, game.Get(), nullptr, 0);
  static std::once_flag first;
  std::call_once(first, [&] {
    ACO_LOG("particles: per-sample draw %016llx in %ux%u RGBA16F x4",
            static_cast<unsigned long long>(shader_hash(game.Get())), desc.Width, desc.Height);
  });
  return true;
}

// Common draw path: trace, then let the upscaler intercept classified passes.
template <typename F>
inline void draw_common(ID3D11DeviceContext* self, const char* op, const char* args, F&& issue) {
  if (skipdraw_range_hit(self)) return;  // range-form experiment (counts every draw)
  ctx_gate(self);
  tmp_on_draw(self);
  trace_draw(self, op, args);
  ShaderClass c = ps_class(self);
  if (screen_wants(c) || screen_census()) {
    screen_note_draw(self, c);
    // Once per Learn More photo: the same draw again, its vertices streamed out (core/screen.h).
    ScreenUvSave uvs;
    if (screen_uv_begin(self, &uvs)) {
      issue();
      screen_uv_end(self, &uvs);
    }
  }
  if (screen_skipping() && screen_skip_draw(self, c)) return;  // classified first, then dropped (lab)
  const ScreenClipScope clip(self);  // the game's UI cut to a band (Aegis's map tab), restored after the draw
  const ScreenStretchScope stretch(self, c);  // a UI picture enlarged to the frame's edges (Aegis's startup screen)
  if (c == ShaderClass::PackedParticle && draw_sampled_particle(self, issue)) return;
  if (c == ShaderClass::LinearZ) screen_note_scene();
  if (c == ShaderClass::SceneTonemap && rig::armed()) rig::scene_color(self);
  const int dumped = ui_dumping() ? ui_dump_draw(self, op, args, c, issue) : -1;
  if (c == ShaderClass::UiSprite || c == ShaderClass::UiPlain || c == ShaderClass::UiRichText || c == ShaderClass::UiTourIntro) {
#ifdef AEGIS_ODYSSEY
    cinefill_note_ui(self);  // the game's 16:9 cinematic box (world/cinefill.h)
#endif
    UINT caption_offset;
    if (c != ShaderClass::UiRichText && panel_begin(self, c, &caption_offset)) {
      issue();
      cam_bind_panel_plane(self, caption_offset);
      return;
    }
    MarkerDraw shifted = markers_begin(self, c);
    if (dumped >= 0) ui_dump_marker(dumped, shifted, markers_last());
    if (shifted == MarkerDraw::Measure) issue(), shifted = markers_measured(self);
    issue();
    markers_end(self, shifted);
    return;
  }
  if (c == ShaderClass::CamEffect && cam_effect_call(self, false, issue)) return;
#ifdef AEGIS_ODYSSEY
  if (c == ShaderClass::DirectDisplay) {
    // Cinematic bars: dropped by a geometry shader where they lie outside the 16:9 box (world/cinefill.h).
    CinefillSave cs;
    const bool culled = cinefill_draw_begin(self, &cs);
    issue();
    if (culled) cinefill_draw_end(self, &cs);
    return;
  }
  if (c == ShaderClass::Dof) dialog_pan_note_dof(self);
  if (c == ShaderClass::UIComposite) cinefill_note_composite(self);  // the UI layer, for the menu test
  // Portrait dialogue: the game's UI layer, moved to where the slice is (world/dialog_pan.h).
  ID3D11ShaderResourceView* ui_saved = nullptr;
  const bool ui_moved = c == ShaderClass::UIComposite && dialog_pan_ui_begin(self, &ui_saved);
  // In the world on a phone: the game's compass and tour panel cut out of that layer (world/hud.h).
  const bool ui_cut = !ui_moved && c == ShaderClass::UIComposite && hud_ui_begin(self, &ui_saved);
  if (c != ShaderClass::None && upscaler_on_draw(self, c, issue)) {
    if (ui_moved) dialog_pan_ui_end(self, ui_saved);
    if (ui_cut) hud_ui_end(self, ui_saved);
    return;
  }
  issue();
  if (ui_moved) dialog_pan_ui_end(self, ui_saved);
  if (ui_cut) hud_ui_end(self, ui_saved);
#else
  if (c != ShaderClass::None && upscaler_on_draw(self, c, issue)) return;
  issue();
#endif
}

void STDMETHODCALLTYPE hk_Draw(ID3D11DeviceContext* self, UINT a, UINT b) {
  if (skip_this_draw(self, a)) return;
  if (ACO_REC_WANT(self)) rec_draw(a, b);
  if constexpr (title::origins) geo_count(a, false);
  char args[64] = "";
  if (trace_capturing() || ui_dumping()) snprintf(args, sizeof(args), "%u,%u", a, b);
  draw_common(self, "Draw", args, [&] { ORIG(decltype(hk_Draw), Context_Draw)(self, a, b); });
}
void STDMETHODCALLTYPE hk_DrawIndexed(ID3D11DeviceContext* self, UINT a, UINT b, INT c) {
  if (skip_this_draw(self, a)) return;
  if (ACO_REC_WANT(self)) rec_draw_indexed(a, b, c);
  if constexpr (title::origins) geo_count(a, false);
  char args[64] = "";
  if (trace_capturing() || ui_dumping()) snprintf(args, sizeof(args), "%u,%u,%d", a, b, c);
  draw_common(self, "DrawIndexed", args, [&] { ORIG(decltype(hk_DrawIndexed), Context_DrawIndexed)(self, a, b, c); });
}
void STDMETHODCALLTYPE hk_DrawInstanced(ID3D11DeviceContext* self, UINT a, UINT b, UINT c, UINT d) {
  if (skip_this_draw(self, b)) return;
  if (ACO_REC_WANT(self)) rec_draw_instanced(a, b, c, d);
  if constexpr (title::origins) geo_count(uint64_t(a) * b, false);
  char args[64] = "";
  if (trace_capturing() || ui_dumping()) snprintf(args, sizeof(args), "%u,%u,%u,%u", a, b, c, d);
  draw_common(self, "DrawInstanced", args,
              [&] { ORIG(decltype(hk_DrawInstanced), Context_DrawInstanced)(self, a, b, c, d); });
}
void STDMETHODCALLTYPE hk_DrawIndexedInstanced(ID3D11DeviceContext* self, UINT a, UINT b, UINT c, INT d, UINT e) {
  if (skip_this_draw(self, b)) return;
  if (ACO_REC_WANT(self)) rec_draw_indexed_instanced(a, b, c, d, e);
  if constexpr (title::origins) geo_count(uint64_t(a) * b, false);
  char args[80] = "";
  if (trace_capturing() || ui_dumping()) snprintf(args, sizeof(args), "%u,%u,%u,%d,%u", a, b, c, d, e);
  draw_common(self, "DrawIndexedInstanced", args,
              [&] { ORIG(decltype(hk_DrawIndexedInstanced), Context_DrawIndexedInstanced)(self, a, b, c, d, e); });
}
void STDMETHODCALLTYPE hk_DrawIndexedInstancedIndirect(ID3D11DeviceContext* self, ID3D11Buffer* buf, UINT off) {
  if (skip_this_draw(self, off)) return;
  // The stereo cursor's sprite and Odyssey's menu background, recognised by their pixel shader's
  // class before any other work: this runs at every indirect draw on every context.
  CursorDraw cursor = CursorDraw::Game;
  if (cursor_needs_depth()) {
    const ShaderClass ps = ps_class(self);
    if (ps == ShaderClass::UiSprite || ps == ShaderClass::UiMenu) cursor = cursor_prepare(self, buf, off);
  }
  if (cursor == CursorDraw::Hide) return;
  if (ACO_REC_WANT(self)) rec_draw_indexed_instanced_indirect(buf, off);
  if constexpr (title::origins) geo_count(0, true);
  char args[64] = "";
  if (trace_capturing() || ui_dumping()) snprintf(args, sizeof(args), "\"%p\",%u", static_cast<void*>(buf), off);
  draw_common(self, "DrawIndexedInstancedIndirect", args, [&] {
    ORIG(decltype(hk_DrawIndexedInstancedIndirect), Context_DrawIndexedInstancedIndirect)(self, buf, off);
  });
  if (cursor == CursorDraw::Capture) cursor_restore(self);
}
void STDMETHODCALLTYPE hk_DrawInstancedIndirect(ID3D11DeviceContext* self, ID3D11Buffer* buf, UINT off) {
  if (skip_this_draw(self, off)) return;
  if (ACO_REC_WANT(self)) rec_draw_instanced_indirect(buf, off);
  char args[64] = "";
  if (trace_capturing() || ui_dumping()) snprintf(args, sizeof(args), "\"%p\",%u", static_cast<void*>(buf), off);
  draw_common(self, "DrawInstancedIndirect", args,
              [&] {
                if (gi_pages::enabled()) {
                  rig::gi_gather::draw(self,off);
                  if (rig::gi_consumer::issue(self,buf,off,gi_pages::bindings))return;
                }
                ORIG(decltype(hk_DrawInstancedIndirect), Context_DrawInstancedIndirect)(self, buf, off);
              });
}
void STDMETHODCALLTYPE hk_Dispatch(ID3D11DeviceContext* self, UINT x, UINT y, UINT z) {
  if (ACO_REC_WANT(self)) rec_dispatch(x, y, z);
  tmp_on_dispatch(self);
  ctx_gate(self);
  bool capture_output = false;
  if (trace_capturing()) {
    char args[64];
    snprintf(args, sizeof(args), "%u,%u,%u", x, y, z);
    capture_output = trace_dispatch(self, "Dispatch", args);
  }
  auto issue = [&] {
    auto native = [&] { ORIG(decltype(hk_Dispatch), Context_Dispatch)(self, x, y, z); };
    if (title::origins && rig::local_lights::requested.load(std::memory_order_relaxed)) {
      if (auto* state = state_for(self)) {
        auto stage = state->local_lights.load(std::memory_order_relaxed);
        if (stage != rig::local_lights::Pass::None) {
          ComPtr<ID3D11ComputeShader> real;
          UINT instances = 0;
          self->CSGetShader(&real, nullptr, &instances);
          if (!instances && rig::local_lights::pass(shader_hash(real.Get())) == stage) {
            rig::local_lights::observe(self, stage, x, y, z);
            if (rig::local_lights::issue(self, stage, x, y, z, native)) {
              if (capture_output) trace_unpacked(self);
              return;
            }
          }
        }
      }
    }
    native();
    if (capture_output) trace_unpacked(self);
  };
  if (title::origins && skinning_cs(self)) skin_count(uint64_t(x) * y * z);
  if (title::origins && culling_cs(self)) {
    auto cull = [&] { world_on_culling_dispatch(self, issue, y == 1 ? z : 0); };
    if (!cam_effect_call(self, true, cull)) cull();
    return;
  }
  const UINT groups[] = {x, y, z};
  if (cam_effect_call(self, true, issue, groups)) return;
  issue();
}
void STDMETHODCALLTYPE hk_DispatchIndirect(ID3D11DeviceContext* self, ID3D11Buffer* buf, UINT off) {
  if (ACO_REC_WANT(self)) rec_dispatch_indirect(buf, off);
  tmp_on_dispatch(self);
  ctx_gate(self);
  char args[64] = "";
  if (trace_capturing()) snprintf(args, sizeof(args), "\"%p\",%u", static_cast<void*>(buf), off);
  trace_dispatch(self, "DispatchIndirect", args);
  if (title::origins && skinning_cs(self)) skin_count(0);
  if (title::origins && culling_cs(self)) {
    auto cull = [&] {
      world_on_culling_dispatch(self, [&] { ORIG(decltype(hk_DispatchIndirect), Context_DispatchIndirect)(self, buf, off); });
    };
    if (!cam_effect_call(self, true, cull)) cull();
    return;
  }
  if (cam_effect_call(self, true, [&] { ORIG(decltype(hk_DispatchIndirect), Context_DispatchIndirect)(self, buf, off); }))
    return;
  ORIG(decltype(hk_DispatchIndirect), Context_DispatchIndirect)(self, buf, off);
  if (gi_pages::enabled())gi_pages::issue(self,off,rec_source_serial());
}
void STDMETHODCALLTYPE hk_CopyResource(ID3D11DeviceContext* self, ID3D11Resource* dst, ID3D11Resource* src) {
  if (ACO_REC_WANT(self)) rec_copy_resource(dst, src);
  tmp_on_copy(self, dst, src);
  ctx_gate(self);
  trace_copy_resource(self, dst, src);
  ORIG(decltype(hk_CopyResource), Context_CopyResource)(self, dst, src);
}
void STDMETHODCALLTYPE hk_CopySubresourceRegion(ID3D11DeviceContext* self, ID3D11Resource* dst, UINT dsub, UINT x, UINT y,
                                                UINT z, ID3D11Resource* src, UINT ssub, const D3D11_BOX* box) {
  if (ACO_REC_WANT(self)) rec_copy_subresource(dst, dsub, x, y, z, src, ssub, box);
  tmp_on_copy(self, dst, src);
  ctx_gate(self);
  trace_copy_subresource(self, dst, dsub, x, y, z, src, ssub, box);
  ORIG(decltype(hk_CopySubresourceRegion), Context_CopySubresourceRegion)(self, dst, dsub, x, y, z, src, ssub, box);
}
void STDMETHODCALLTYPE hk_ClearRenderTargetView(ID3D11DeviceContext* self, ID3D11RenderTargetView* v, const FLOAT c[4]) {
  if (ACO_REC_WANT(self)) rec_clear_rtv(v, c);
  tmp_on_clear(self, v);
  ctx_gate(self);
  trace_clear_rtv(self, v, c);
  ORIG(decltype(hk_ClearRenderTargetView), Context_ClearRenderTargetView)(self, v, c);
}
void STDMETHODCALLTYPE hk_ClearDepthStencilView(ID3D11DeviceContext* self, ID3D11DepthStencilView* v, UINT f, FLOAT d,
                                                UINT8 st) {
  if (ACO_REC_WANT(self)) rec_clear_dsv(v, f, d, st);
  tmp_on_clear(self, v);
  ctx_gate(self);
  trace_clear_dsv(self, v, f, d, st);
  ORIG(decltype(hk_ClearDepthStencilView), Context_ClearDepthStencilView)(self, v, f, d, st);
}
void STDMETHODCALLTYPE hk_ClearUAVFloat(ID3D11DeviceContext* self, ID3D11UnorderedAccessView* v, const FLOAT c[4]) {
  if (ACO_REC_WANT(self)) rec_clear_uav_float(v, c);
  tmp_on_clear(self, v);
  ctx_gate(self);
  trace_clear_uav(self, v, true);
  ORIG(decltype(hk_ClearUAVFloat), Context_ClearUnorderedAccessViewFloat)(self, v, c);
}
void STDMETHODCALLTYPE hk_ClearUAVUint(ID3D11DeviceContext* self, ID3D11UnorderedAccessView* v, const UINT c[4]) {
  if (ACO_REC_WANT(self)) rec_clear_uav_uint(v, c);
  tmp_on_clear(self, v);
  ctx_gate(self);
  trace_clear_uav(self, v, false);
  ORIG(decltype(hk_ClearUAVUint), Context_ClearUnorderedAccessViewUint)(self, v, c);
}
HRESULT STDMETHODCALLTYPE hk_FinishCommandList(ID3D11DeviceContext* self, BOOL restore, ID3D11CommandList** out) {
  HRESULT hr = ORIG(decltype(hk_FinishCommandList), Context_FinishCommandList)(self, restore, out);
  skipdraw_reset_ctx(self);
  if (!restore)
    if (CtxState* s = state_for(self)) {
      s->ps.store(ShaderClass::None, std::memory_order_relaxed);
      s->cs.store(ShaderClass::None, std::memory_order_relaxed);
      s->ps_fx.store(nullptr, std::memory_order_relaxed);
      s->cs_fx.store(nullptr, std::memory_order_relaxed);
      s->local_lights.store(rig::local_lights::Pass::None, std::memory_order_relaxed);
    }
  if (SUCCEEDED(hr) && out && *out) {
    cam_finish_command_list(self, *out);
    tmp_on_finish_command_list(self, *out);
    trace_finish_command_list(self, *out);
    upscaler_on_finish_command_list(self, *out);
  }
  return hr;
}
void STDMETHODCALLTYPE hk_ExecuteCommandList(ID3D11DeviceContext* self, ID3D11CommandList* cl, BOOL restore) {
  if (ACO_REC_WANT(self)) rec_execute(cl, restore);
  if (g_cam_on.load(std::memory_order_relaxed)) cam_before_execute(self, cl, stereo_eye());
  tmp_on_execute(self, cl);
  ctx_gate(self);
  trace_execute_command_list(self, cl);
  if (!upscaler_on_execute_command_list(self, cl, restore))
    ORIG(decltype(hk_ExecuteCommandList), Context_ExecuteCommandList)(self, cl, restore);
  if (!restore)
    if (CtxState* s = state_for(self)) {
      s->ps.store(ShaderClass::None, std::memory_order_relaxed);
      s->cs.store(ShaderClass::None, std::memory_order_relaxed);
      s->ps_fx.store(nullptr, std::memory_order_relaxed);
      s->cs_fx.store(nullptr, std::memory_order_relaxed);
      s->local_lights.store(rig::local_lights::Pass::None, std::memory_order_relaxed);
    }
}

// ---- device hooks ----------------------------------------------------------------------------

HRESULT STDMETHODCALLTYPE hk_CreateBuffer(ID3D11Device* self, const D3D11_BUFFER_DESC* desc,
                                          const D3D11_SUBRESOURCE_DATA* data, ID3D11Buffer** out) {
  HRESULT hr = ORIG(decltype(hk_CreateBuffer), Device_CreateBuffer)(self, desc, data, out);
  if (SUCCEEDED(hr) && desc && out && *out && (desc->BindFlags & D3D11_BIND_CONSTANT_BUFFER)) {
    cbshadow_created(*out);
    cam_created(*out, data ? data->pSysMem : nullptr);
  }
  return hr;
}
HRESULT STDMETHODCALLTYPE hk_CreateVertexShader(ID3D11Device* self, const void* bc, SIZE_T n, ID3D11ClassLinkage* l,
                                                ID3D11VertexShader** out) {
  HRESULT hr = ORIG(decltype(hk_CreateVertexShader), Device_CreateVertexShader)(self, bc, n, l, out);
  if (SUCCEEDED(hr) && out) shaders_register(*out, ShaderKind::VS, bc, n);
  return hr;
}
HRESULT STDMETHODCALLTYPE hk_CreatePixelShader(ID3D11Device* self, const void* bc, SIZE_T n, ID3D11ClassLinkage* l,
                                               ID3D11PixelShader** out) {
  HRESULT hr = ORIG(decltype(hk_CreatePixelShader), Device_CreatePixelShader)(self, bc, n, l, out);
  if (SUCCEEDED(hr) && out && *out) {
    ShaderClass material = ShaderClass::None;
    std::vector<uint8_t> code;
    if (!l && particle_sample_shader(bc, n, code)) {
      ComPtr<ID3D11PixelShader> sampled;
      auto create = ORIG(decltype(hk_CreatePixelShader), Device_CreatePixelShader);
      if (SUCCEEDED(create(self, code.data(), code.size(), nullptr, sampled.GetAddressOf())) &&
          SUCCEEDED((*out)->SetPrivateDataInterface(kParticleSampleShader, sampled.Get()))) {
        material = ShaderClass::PackedParticle;
      }
    }
    shaders_register(*out, ShaderKind::PS, bc, n, material);
    auto cls = shader_class_fast(*out);
    if (cls == ShaderClass::UIComposite || cls == ShaderClass::LinearZ || cls == ShaderClass::TemporalAA) {
      const BOOL game = TRUE;
      self->SetPrivateData(kEngineRenderer, sizeof(game), &game);
    }
  }
  return hr;
}
HRESULT STDMETHODCALLTYPE hk_CreateComputeShader(ID3D11Device* self, const void* bc, SIZE_T n, ID3D11ClassLinkage* l,
                                                 ID3D11ComputeShader** out) {
  HRESULT hr = ORIG(decltype(hk_CreateComputeShader), Device_CreateComputeShader)(self, bc, n, l, out);
  if (SUCCEEDED(hr) && out) shaders_register(*out, ShaderKind::CS, bc, n);
  return hr;
}
HRESULT STDMETHODCALLTYPE hk_CreateDeferredContext(ID3D11Device* self, UINT flags, ID3D11DeviceContext** out) {
  HRESULT hr = ORIG(decltype(hk_CreateDeferredContext), Device_CreateDeferredContext)(self, flags, out);
  if (SUCCEEDED(hr) && out && *out) {
    static std::atomic<int> n{0};
    ACO_LOG("CreateDeferredContext #%d -> %p", ++n, static_cast<void*>(*out));
    ctxhooks_install_context(*out);
  }
  return hr;
}
HRESULT STDMETHODCALLTYPE hk_CreateSamplerState(ID3D11Device* self, const D3D11_SAMPLER_DESC* desc,
                                                ID3D11SamplerState** out) {
  if (desc && d3d11_upscale_device(self)) {
    D3D11_SAMPLER_DESC d = *desc;
    upscaler_adjust_sampler(&d);
    HRESULT hr = ORIG(decltype(hk_CreateSamplerState), Device_CreateSamplerState)(self, &d, out);
    if (SUCCEEDED(hr) && out) upscaler_sampler_created(self, *desc, d, *out);
    return hr;
  }
  return ORIG(decltype(hk_CreateSamplerState), Device_CreateSamplerState)(self, desc, out);
}

} // namespace

bool ctxhooks_engine_renderer(ID3D11Device* dev) {
  BOOL game = FALSE;
  UINT size = sizeof(game);
  return SUCCEEDED(dev->GetPrivateData(kEngineRenderer, &size, &game)) && game;
}

void ctxhooks_install_context(ID3D11DeviceContext* ctx) {
  cbshadow_install(ctx);
  rec_install_cb_hooks(ctx);
  hook_vtable(ctx, Context_PSSetShader, reinterpret_cast<void*>(hk_PSSetShader));
  hook_vtable(ctx, Context_CSSetShader, reinterpret_cast<void*>(hk_CSSetShader));
  hook_vtable(ctx, Context_ClearState, reinterpret_cast<void*>(hk_ClearState));
  hook_vtable(ctx, Context_Draw, reinterpret_cast<void*>(hk_Draw));
  hook_vtable(ctx, Context_DrawIndexed, reinterpret_cast<void*>(hk_DrawIndexed));
  hook_vtable(ctx, Context_DrawInstanced, reinterpret_cast<void*>(hk_DrawInstanced));
  hook_vtable(ctx, Context_DrawIndexedInstanced, reinterpret_cast<void*>(hk_DrawIndexedInstanced));
  hook_vtable(ctx, Context_DrawIndexedInstancedIndirect, reinterpret_cast<void*>(hk_DrawIndexedInstancedIndirect));
  hook_vtable(ctx, Context_DrawInstancedIndirect, reinterpret_cast<void*>(hk_DrawInstancedIndirect));
  hook_vtable(ctx, Context_Dispatch, reinterpret_cast<void*>(hk_Dispatch));
  hook_vtable(ctx, Context_DispatchIndirect, reinterpret_cast<void*>(hk_DispatchIndirect));
  hook_vtable(ctx, Context_CopyResource, reinterpret_cast<void*>(hk_CopyResource));
  hook_vtable(ctx, Context_CopySubresourceRegion, reinterpret_cast<void*>(hk_CopySubresourceRegion));
  hook_vtable(ctx, Context_ClearRenderTargetView, reinterpret_cast<void*>(hk_ClearRenderTargetView));
  hook_vtable(ctx, Context_ClearDepthStencilView, reinterpret_cast<void*>(hk_ClearDepthStencilView));
  hook_vtable(ctx, Context_ClearUnorderedAccessViewFloat, reinterpret_cast<void*>(hk_ClearUAVFloat));
  hook_vtable(ctx, Context_ClearUnorderedAccessViewUint, reinterpret_cast<void*>(hk_ClearUAVUint));
  hook_vtable(ctx, Context_FinishCommandList, reinterpret_cast<void*>(hk_FinishCommandList));
  hook_vtable(ctx, Context_ExecuteCommandList, reinterpret_cast<void*>(hk_ExecuteCommandList));
}

void ctxhooks_install_device(ID3D11Device* dev) {
  hook_vtable(dev, Device_CreateBuffer, reinterpret_cast<void*>(hk_CreateBuffer));
  hook_vtable(dev, Device_CreateVertexShader, reinterpret_cast<void*>(hk_CreateVertexShader));
  hook_vtable(dev, Device_CreatePixelShader, reinterpret_cast<void*>(hk_CreatePixelShader));
  hook_vtable(dev, Device_CreateComputeShader, reinterpret_cast<void*>(hk_CreateComputeShader));
  hook_vtable(dev, Device_CreateDeferredContext, reinterpret_cast<void*>(hk_CreateDeferredContext));
  hook_vtable(dev, Device_CreateSamplerState, reinterpret_cast<void*>(hk_CreateSamplerState));
  ID3D11DeviceContext* imm = nullptr;
  dev->GetImmediateContext(&imm);
  ctxhooks_install_context(imm);
  imm->Release();
}

HRESULT orig_FinishCommandList(ID3D11DeviceContext* ctx, BOOL restore, ID3D11CommandList** out) {
  return orig<decltype(hk_FinishCommandList)>(ctx, Context_FinishCommandList)(ctx, restore, out);
}
void orig_ExecuteCommandList(ID3D11DeviceContext* ctx, ID3D11CommandList* cl, BOOL restore) {
  orig<decltype(hk_ExecuteCommandList)>(ctx, Context_ExecuteCommandList)(ctx, cl, restore);
}

} // namespace aco

#include "core/d3d11_title.h"
#include "stereo/camera.h"
#include "stereo/writes.h"

#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/config.h"
#include "rig/capture.h"
#include "rig/clouds.h"
#include "rig/lighting.h"
#include "rig/local_lights.h"
#include "rig/occlusion.h"
#include "core/hook.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/vtidx.h"
#include "stereo/record.h"
#include "stereo/cursor.h"
#include "stereo/eye_blur.h"
#include "stereo/eye_width.h"
#include "stereo/geometry.h"
#include "stereo/markers.h"
#include "stereo/stereo.h"
#include "world/teleport.h"
#include "world/marker_targets.h"

namespace aco {

std::atomic<bool> g_cam_on{false};

namespace {

// ---- layouts (float4 registers, from the shaders' reflection data) ------------------------------

constexpr UINT kPassParamsBytes = 2048;  // pool buffer size of PassParams (cb1)
constexpr UINT kInstanceBytes = 512;     // pool buffer size of InstanceParams (cb3)
constexpr UINT kPassSlot = title::pass_slot, kInstanceSlot = title::instance_slot;
constexpr int kEyePos = title::eye, kEyePosPrev = kEyePos + 1, kViewToWorld = title::view_to_world,
              kViewToWorldPrev = kViewToWorld + 4, kWorldToView = title::world_to_view, kWorldToViewPrev = kWorldToView + 4,
              kProj = title::projection, kViewProj = title::view_proj, kVNTP = kViewProj + 4,
              kViewProjPrev = kViewProj + 8, kVNTPPrev = kViewProj + 12, kViewTrans = title::view_translation,
              kViewTransPrev = kViewTrans + 1, kFrustum = title::frustum, kClipToView = title::clip_to_view,
              kClipToWorld = title::clip_to_world;
// InstanceParams
constexpr int kWorld = 0, kWVP = 8, kWVPPrev = 12;

struct F4 {
  float x, y, z, w;
};

inline float dot3(const F4& r, const float d[3]) { return r.x * d[0] + r.y * d[1] + r.z * d[2]; }
inline void add_row(F4& a, const F4& b, float k) {
  a.x += k * b.x;
  a.y += k * b.y;
  a.z += k * b.z;
  a.w += k * b.w;
}

// The view a PassParams describes, if it is a candidate main view: perspective, not square (cube
// faces and shadow views are square or orthographic).
bool is_main_view(const F4* c) {
  const F4& r3 = c[kProj + 3];
  if (std::fabs(r3.z) < 0.5f || std::fabs(r3.w) > 1e-4f || std::fabs(r3.x) > 1e-4f || std::fabs(r3.y) > 1e-4f)
    return false;
  float m00 = c[kProj].x, m11 = c[kProj + 1].y;
  if (std::fabs(m00) < 1e-4f) return false;
  float a = std::fabs(m11 / m00);
  return std::fabs(a - 1.0f) > 0.05f;
}

// Per-eye parameters of one view.
struct Eye {
  float d[3];   // world offset of the eye (this frame)
  float dp[3];  // same with the previous frame's camera
  float k;      // NDC shift (convergence)
};

// r27: the Predator Bow puts the camera at Bayek's head and uses m11=6.19.
std::atomic<bool> zoom_seen{false};
std::atomic<int> aim_bias{0};
std::atomic<bool> menu_seen{false}, menu_previous_frame{false};
void eye_params(const F4* c, float dv, float conv_m, Eye* e) {
  float m00 = c[kProj].x;
  for (int i = 0; i < 3; ++i) {
    // Camera right vector = column 0 of viewToWorld (rows are output components).
    e->d[i] = dv * (&c[kViewToWorld + i].x)[0];
    e->dp[i] = dv * (&c[kViewToWorldPrev + i].x)[0];
  }
  e->k = conv_m > 0 ? m00 * dv / conv_m : 0.0f;
}

// PassParams of a main view -> the eye's.
void transform_pass(F4* c, const Eye& e, float dv) {
  for (int i = 0; i < 3; ++i) {
    (&c[kEyePos].x)[i] += e.d[i];
    (&c[kEyePosPrev].x)[i] += e.dp[i];
    c[kViewToWorld + i].w += e.d[i];
    c[kViewToWorldPrev + i].w += e.dp[i];
    (&c[kViewTrans].x)[i] += e.d[i];
    (&c[kViewTransPrev].x)[i] += e.dp[i];
  }
  c[kWorldToView].w -= dv;
  c[kWorldToViewPrev].w -= dv;
  add_row(c[kProj], c[kProj + 3], e.k);
  for (int r = 0; r < 4; ++r) {
    c[kViewProj + r].w -= dot3(c[kViewProj + r], e.d);
    c[kViewProjPrev + r].w -= dot3(c[kViewProjPrev + r], e.dp);
  }
  add_row(c[kViewProj], c[kViewProj + 3], e.k);
  add_row(c[kViewProjPrev], c[kViewProjPrev + 3], e.k);
  add_row(c[kVNTP], c[kVNTP + 3], e.k);
  add_row(c[kVNTPPrev], c[kVNTPPrev + 3], e.k);
  for (int r = 0; r < 4; ++r) c[kFrustum + r].w -= dot3(c[kFrustum + r], e.d);
  for (int r = 0; r < 4; ++r) {
    c[kClipToView + r].w -= e.k * c[kClipToView + r].x;
    c[kClipToWorld + r].w -= e.k * c[kClipToWorld + r].x;
  }
  for (int i = 0; i < 3; ++i) add_row(c[kClipToWorld + i], c[kClipToWorld + 3], e.d[i]);
}

// ---- passes drawn for the main view without its projection ------------------------------------
// Fullscreen passes (sky/cloud composite, ...) bind a PassParams with a flat projection but the
// main camera's matrices, and rebuild view directions from them. Left alone, both eyes rebuild the
// same directions: the sky lands at screen depth. Such a PassParams (non-perspective projection,
// camera equal to the latest main view's) gets the eye's camera; its projection stays.
struct MainView {
  bool valid = false;
  F4 vp[4], vpp[4];  // mono viewProj / previous
  Eye eye[2];
  // For recognising copies of this camera in effect constant buffers (mono; p = previous frame):
  float pos[3], posp[3];      // camera position
  float c0[3], c1[3];         // right / m00, up / m11 (screen-to-world columns)
  float c0p[3], c1p[3];
  float right[3], look[3];    // unit vectors
  float m00 = 0, m11 = 0;
  // The frustum's middle, tangents right and up: off-centre with the head window (and by the jitter).
  float centre_x = 0, centre_y = 0, centre_xp = 0, centre_yp = 0;
  float depth_a = 0, depth_b = 0;
};

void fill_main(MainView& mv, const F4* c) {
  float m00 = c[kProj].x, m11 = c[kProj + 1].y;
  mv.m00 = m00;
  mv.m11 = m11;
  mv.centre_x = c[kProj].z / m00;
  mv.centre_y = c[kProj + 1].z / m11;
  mv.centre_xp = mv.centre_yp = 0;
  mv.depth_a = c[kProj + 2].z;
  mv.depth_b = c[kProj + 2].w;
  for (int i = 0; i < 3; ++i) {
    const F4& v = c[kViewToWorld + i];
    const F4& w = c[kViewToWorldPrev + i];
    mv.pos[i] = v.w;
    mv.posp[i] = w.w;
    mv.c0[i] = v.x / m00;
    mv.c1[i] = v.y / m11;
    mv.c0p[i] = w.x / m00;
    mv.c1p[i] = w.y / m11;
    mv.right[i] = v.x;
    mv.look[i] = -v.z;  // the view looks down -z
    mv.centre_xp += (&c[kViewProjPrev].x)[i] * w.z / m00;
    mv.centre_yp += (&c[kViewProjPrev + 1].x)[i] * w.z / m11;
  }
}

std::mutex g_main_mutex;
rig::LightingCamera g_light_source_camera{};
bool g_observe_light_source = false;
bool g_light_source_valid=false;
F4 g_main_v2w[3];        // latest main view's viewToWorld rows (mono)
F4 g_main_c2v[4];        // and its ClipXYZToViewPos rows (cursor depth)
float g_main_m00 = 0;    // and its projection's m00
bool g_main_valid = false;
F4 g_scene_z{}, g_scene_w{};
float g_scene_m00 = 0;
F4 g_scene_vp[4]{};
F4 g_scene_proj[2]{};
MarkerCamera g_scene_camera{};
MainView g_last_main;    // and the rest of it (effect cameras, any context)

void note_main(const F4* c, const MainView& mv) {
  std::lock_guard lock(g_main_mutex);
  memcpy(g_main_v2w, c + kViewToWorld, sizeof(g_main_v2w));
  memcpy(g_main_c2v, c + kClipToView, sizeof(g_main_c2v));
  g_main_m00 = c[kProj].x;
  if (c[kEyePos].x || c[kEyePos].y || c[kEyePos].z) {
    if (g_observe_light_source) {
      g_light_source_camera={{{mv.right[0],mv.right[1],mv.right[2]},
                              {mv.c1[0]*mv.m11,mv.c1[1]*mv.m11,mv.c1[2]*mv.m11},
                              {-mv.look[0],-mv.look[1],-mv.look[2]}},
                             {mv.pos[0],mv.pos[1],mv.pos[2]},mv.m00,mv.m11};
      g_light_source_valid=mv.valid;
    }
    memcpy(g_scene_vp, c + kViewProj, sizeof(g_scene_vp));
    memcpy(g_scene_proj, c + kProj, sizeof(g_scene_proj));
    memcpy(g_scene_camera.pos, mv.pos, sizeof(mv.pos));
    memcpy(g_scene_camera.look, mv.look, sizeof(mv.look));
    g_scene_camera.m00 = mv.m00;
    g_scene_z = c[kClipToView + 2];
    g_scene_w = c[kClipToView + 3];
    g_scene_m00 = g_main_m00;
  }
  g_main_valid = true;
  g_last_main = mv;
}

bool last_main(MainView* out) {
  std::lock_guard lock(g_main_mutex);
  if (!g_last_main.valid) return false;
  *out = g_last_main;
  return true;
}

bool matches_main(const F4* c, float* m00) {
  std::lock_guard lock(g_main_mutex);
  if (!g_main_valid) return false;
  for (int r = 0; r < 3; ++r) {
    const float* a = &c[kViewToWorld + r].x;
    const float* b = &g_main_v2w[r].x;
    for (int i = 0; i < 3; ++i)
      if (std::fabs(a[i] - b[i]) > 1e-3f) return false;
    if (std::fabs(a[3] - b[3]) > 0.01f) return false;  // position, metres
  }
  *m00 = g_main_m00;
  return true;
}

// A matrix whose last row is (0, 0, 0, 1) isn't a perspective one.
inline bool perspective_rows(const F4* m) {
  return std::fabs(m[3].x) + std::fabs(m[3].y) + std::fabs(m[3].z) > 0.5f;
}

void transform_screen_pass(F4* c, const Eye& e, float dv) {
  for (int i = 0; i < 3; ++i) {
    (&c[kEyePos].x)[i] += e.d[i];
    (&c[kEyePosPrev].x)[i] += e.dp[i];
    c[kViewToWorld + i].w += e.d[i];
    c[kViewToWorldPrev + i].w += e.dp[i];
    (&c[kViewTrans].x)[i] += e.d[i];
    (&c[kViewTransPrev].x)[i] += e.dp[i];
  }
  c[kWorldToView].w -= dv;
  c[kWorldToViewPrev].w -= dv;
  if (perspective_rows(c + kViewProj)) {
    for (int r = 0; r < 4; ++r) c[kViewProj + r].w -= dot3(c[kViewProj + r], e.d);
    add_row(c[kViewProj], c[kViewProj + 3], e.k);
  }
  if (perspective_rows(c + kViewProjPrev)) {
    for (int r = 0; r < 4; ++r) c[kViewProjPrev + r].w -= dot3(c[kViewProjPrev + r], e.dp);
    add_row(c[kViewProjPrev], c[kViewProjPrev + 3], e.k);
  }
  if (perspective_rows(c + kVNTP)) add_row(c[kVNTP], c[kVNTP + 3], e.k);
  if (perspective_rows(c + kVNTPPrev)) add_row(c[kVNTPPrev], c[kVNTPPrev + 3], e.k);
  for (int r = 0; r < 4; ++r) {
    c[kClipToView + r].w -= e.k * c[kClipToView + r].x;
    c[kClipToWorld + r].w -= e.k * c[kClipToWorld + r].x;
  }
  for (int i = 0; i < 3; ++i) add_row(c[kClipToWorld + i], c[kClipToWorld + 3], e.d[i]);
}

// ---- pool --------------------------------------------------------------------------------------

// Deferred contexts' camera constants: a ring of chunks in one buffer, each command list's chunks
// uploaded (UpdateSubresource) for the eye being drawn just before the list executes.
constexpr UINT kPoolBytes = 32u << 20;
constexpr UINT kChunkBytes = 256u << 10;
constexpr UINT kRingBytes = kPoolBytes;

ID3D11Device* g_dev = nullptr;
ID3D11DeviceContext* g_imm = nullptr;
ID3D11Buffer* g_pool = nullptr;
std::atomic<UINT> g_ring{0};
bool g_pool_failed = false;

// The immediate context's camera constants go into dynamic buffers of ours, one per binding point,
// written with Map(WRITE_DISCARD) as the game writes its own: DXVK gives the buffer new storage and
// nothing is copied on the GPU. They used to be UpdateSubresource calls into the pool, one per
// bind: ~2,500 transfers a frame (both eyes) between the immediate context's draws in Odyssey,
// each ending the render pass and adding a barrier (see docs/STEREO.md, Performance). The buffers are a
// size the camera hooks don't shadow (kPassParamsBytes/kInstanceBytes + 256).
constexpr int kStages = 6;  // CamStage
ID3D11Buffer* g_imm_cb[kStages][2] = {};  // [stage][PassParams, InstanceParams]
struct FxCb {
  CamStage st;
  UINT slot, bytes;
  ID3D11Buffer* buf;
};
std::mutex g_fx_cb_mutex;
std::vector<FxCb> g_fx_cb;  // effect cameras on the immediate context, per (stage, slot, size)

ID3D11Buffer* create_dynamic_cb(UINT bytes) {
  D3D11_BUFFER_DESC d{};
  d.ByteWidth = bytes;
  d.Usage = D3D11_USAGE_DYNAMIC;
  d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  ID3D11Buffer* b = nullptr;
  return SUCCEEDED(g_dev->CreateBuffer(&d, nullptr, &b)) ? b : nullptr;
}

void release_dynamic_cbs() {
  for (auto& st : g_imm_cb)
    for (auto*& b : st)
      if (b) b->Release(), b = nullptr;
  std::lock_guard lock(g_fx_cb_mutex);
  for (auto& f : g_fx_cb) f.buf->Release();
  g_fx_cb.clear();
}

// Writes `bytes` of `data` into one of our dynamic buffers through the original Map/Unmap (our
// hooks would shadow or record it).
using MapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT,
                                          D3D11_MAPPED_SUBRESOURCE*);
using UnmapFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
void write_dynamic_cb(ID3D11DeviceContext* ctx, ID3D11Buffer* buf, const void* data, UINT bytes) {
  auto map = reinterpret_cast<MapFn>(original(ctx, vt::Context_Map));
  auto unmap = reinterpret_cast<UnmapFn>(original(ctx, vt::Context_Unmap));
  D3D11_MAPPED_SUBRESOURCE m{};
  if (FAILED(map(ctx, buf, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)) || !m.pData) return;
  memcpy(m.pData, data, bytes);
  unmap(ctx, buf, 0);
}

struct Chunk {
  struct RigSlot {
    UINT offset;
    rig::Slot kind;
    float depth_a, depth_b;
  };
  std::vector<RigSlot> rig_slots;
  std::vector<rig::clouds::Field> cloud_fields;
  struct LightingSlot {
    UINT offset;
    rig::LightingCamera camera;
    rig::LightingField field;
  };
  std::vector<LightingSlot> lighting_slots;
  UINT base = 0;  // offset in the pool
  UINT used = 0;
  std::vector<uint8_t> eye[2];
};

std::shared_ptr<Chunk> new_chunk() {
  auto c = std::make_shared<Chunk>();
  c->base = g_ring.fetch_add(kChunkBytes) % kRingBytes;
  c->eye[0].resize(kChunkBytes);
  c->eye[1].resize(kChunkBytes);
  return c;
}

// Attached to a command list (private data), released with it.
// {9c4f2d8e-1b7a-4e3c-8f5d-2a6b0c9e7d14}
const GUID kCamGuid = {0x9c4f2d8e, 0x1b7a, 0x4e3c, {0x8f, 0x5d, 0x2a, 0x6b, 0x0c, 0x9e, 0x7d, 0x14}};
struct ClChunks final : IUnknown {
  int captured_sight_eye = -1;
  std::atomic<ULONG> refs{1};
  std::vector<std::shared_ptr<Chunk>> chunks;
  int by = 0;  // its context and which of its lists it is
  uint64_t list = 0;
  std::vector<std::pair<const void*, Write>> uses;
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
    if (riid == __uuidof(IUnknown)) {
      *out = this;
      AddRef();
      return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG r = --refs;
    if (!r) delete this;
    return r;
  }
};

// ---- per-context state -------------------------------------------------------------------------

struct MapOpen {
  void* real = nullptr;
  UINT size = 0;
};

// Last written contents of a shadowed constant buffer. `valid` is false once the buffer was
// written some other way (WRITE_NO_OVERWRITE, a partial UpdateSubresource): then the shadow no
// longer holds what the GPU will read.
using Shadow = Written;
Writes g_writes;

struct MarkerView {
  F4 z, w, scale;
  // The head window (markers.cpp): lens = the drawn projection's scale and centre; part = the drawn
  // frustum's size in the game's, a crosshair, and 0 off / 1 drawn by the moved camera / 2 flat;
  // move = the drawn camera's offset (right, up, back).
  F4 lens{}, part{}, move{};
};
struct CamCtx {
  int captured_sight_eye = -1;
  bool marker_view = false;
  bool marker_screen = false;
  bool panel = false;
  MarkerGroup group;
  OdysseyGroup odyssey_group;
  F4 group_vp[4]{};  // the scene camera odyssey_group was drawn with, and whether on the flat HUD
  bool group_screen = false;
  // Original VS camera of the currently bound flat UI pass, before stereo translation.
  F4 ui_camera[kPassParamsBytes / sizeof(F4)]{};
  MarkerView marker[2]{};
  F4 marker_vp[4]{};
  F4 marker_proj[2]{};    // the scene projection behind marker_vp
  float marker_pos[3]{};  // and its camera
  UINT target_offset = UINT(-1);
  ID3D11DeviceContext* ctx = nullptr;
  // The immediate context's maps can come from several game threads: every access to this state
  // holds the lock (uncontended for deferred contexts).
  std::mutex mutex;
  std::unordered_map<ID3D11Resource*, MapOpen> open;
  Shadows writes;
  std::vector<std::shared_ptr<Chunk>> chunks;  // since the last FinishCommandList
  MainView main;                               // the main view bound at cb1 (latest)
  MainView last_main;                          // the latest main view of this command list
};

constexpr size_t kMaxCtx = Writes::kContexts;
CamCtx g_ctx[kMaxCtx];
std::atomic<size_t> g_nctx{0};
std::mutex g_ctx_mutex;

CamCtx* ctx_state(ID3D11DeviceContext* ctx) {
  size_t n = g_nctx.load(std::memory_order_acquire);
  for (size_t i = 0; i < n; ++i)
    if (g_ctx[i].ctx == ctx) return &g_ctx[i];
  std::lock_guard lock(g_ctx_mutex);
  n = g_nctx.load();
  for (size_t i = 0; i < n; ++i)
    if (g_ctx[i].ctx == ctx) return &g_ctx[i];
  if (n >= kMaxCtx) return nullptr;
  g_ctx[n].ctx = ctx;
  g_ctx[n].writes.by = int(n);
  if (ctx == g_imm) g_writes.immediate.store(int(n), std::memory_order_relaxed);
  g_nctx.store(n + 1, std::memory_order_release);
  return &g_ctx[n];
}

// Sizes of the effect constant buffers (learned at their draws/dispatches: a buffer bound there
// without a shadow adds its size, and its later writes are shadowed).
constexpr size_t kMaxFxSizes = 8;
std::atomic<UINT> g_fx_sizes[kMaxFxSizes];
std::atomic<size_t> g_fx_nsizes{0};
std::mutex g_fx_sizes_mutex;

bool fx_size(UINT bw) {
  size_t n = g_fx_nsizes.load(std::memory_order_acquire);
  for (size_t i = 0; i < n; ++i)
    if (g_fx_sizes[i].load(std::memory_order_relaxed) == bw) return true;
  return false;
}

void learn_fx_size(UINT bw) {
  if (bw == kPassParamsBytes || bw == kInstanceBytes || bw > 65536 || fx_size(bw)) return;
  std::lock_guard lock(g_fx_sizes_mutex);
  size_t n = g_fx_nsizes.load();
  if (fx_size(bw) || n >= kMaxFxSizes) return;
  g_fx_sizes[n].store(bw, std::memory_order_relaxed);
  g_fx_nsizes.store(n + 1, std::memory_order_release);
  ACO_LOG("stereo: shadowing %u-byte constant buffers (effect cameras)", bw);
}

bool shadow_size(ID3D11Resource* res, UINT* size) {
  D3D11_RESOURCE_DIMENSION dim;
  res->GetType(&dim);
  if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) return false;
  D3D11_BUFFER_DESC d;
  static_cast<ID3D11Buffer*>(res)->GetDesc(&d);
  if (!(d.BindFlags & D3D11_BIND_CONSTANT_BUFFER)) return false;
  if (d.ByteWidth != kPassParamsBytes && d.ByteWidth != kInstanceBytes && !fx_size(d.ByteWidth)) return false;
  *size = d.ByteWidth;
  return true;
}

// ---- statistics --------------------------------------------------------------------------------

std::atomic<uint64_t> st_pass_main{0}, st_pass_screen{0}, st_pass_other{0}, st_inst_main{0}, st_inst_other{0}, st_nodata{0},
    st_uploads{0}, st_upload_bytes{0}, st_imm_writes{0}, st_fx_draws{0}, st_fx_moved{0}, st_fx_nodata{0}, st_fx_nomatch{0}, st_fx_cross{0},
    st_fx_stale{0}, st_fx_other{0}, st_cam_stale{0}, st_cam_other{0}, st_cam_elsewhere{0}, st_uses{0}, st_use_early{0}, st_use_late{0};

// Copies the slot data into a chunk of this context (new chunk if full). Returns the pool offset.
UINT put_slot(CamCtx* cs, const void* l, const void* r, UINT size) {
  if (cs->chunks.empty() || cs->chunks.back()->used + size > kChunkBytes) cs->chunks.push_back(new_chunk());
  Chunk& ch = *cs->chunks.back();
  memcpy(ch.eye[0].data() + ch.used, l, size);
  memcpy(ch.eye[1].data() + ch.used, r, size);
  UINT off = ch.base + ch.used;
  ch.used += (size + 255) & ~255u;  // constant buffer offsets: multiples of 16 constants
  return off;
}

void upload_chunk(ID3D11DeviceContext* imm, const Chunk& ch, int eye) {
  if (!ch.used) return;
  D3D11_BOX b{ch.base, 0, 0, ch.base + ch.used, 1, 1};
  const uint8_t* bytes = ch.eye[eye].data();
  thread_local std::vector<uint8_t> projected;
  if (const auto* view = rig::replay_view(); view && (!ch.rig_slots.empty() || !ch.lighting_slots.empty())) {
    projected.assign(bytes, bytes + ch.used);
    for (const auto& field : ch.cloud_fields) rig::clouds::project(field, projected.data() + field.offset, *view);
    for (const auto& slot : ch.rig_slots)
      rig::project(slot.kind, projected.data() + slot.offset, *view, slot.depth_a, slot.depth_b);
    for (const auto& slot : ch.lighting_slots)
      rig::project_lighting_tiles(projected.data() + slot.offset, slot.camera, view->pose, view->sx, view->sy, slot.field);
    bytes = projected.data();
  }
  imm->UpdateSubresource(g_pool, 0, &b, bytes, 0, 0);
  st_uploads.fetch_add(1, std::memory_order_relaxed);
  st_upload_bytes.fetch_add(ch.used, std::memory_order_relaxed);
}

// An immediate-context bind's constants (a one-slot chunk at offset 0) into its dynamic buffer.
void upload_imm(ID3D11DeviceContext* imm, ID3D11Buffer* buf, const Chunk& ch, int eye) {
  const uint8_t* bytes = ch.eye[eye].data();
  thread_local std::vector<uint8_t> projected;
  if (const auto* view = rig::replay_view(); view && !ch.rig_slots.empty()) {
    projected.assign(bytes, bytes + ch.used);
    for (const auto& slot : ch.rig_slots)
      rig::project(slot.kind, projected.data() + slot.offset, *view, slot.depth_a, slot.depth_b);
    bytes = projected.data();
  }
  write_dynamic_cb(imm, buf, bytes, ch.used);
  st_imm_writes.fetch_add(1, std::memory_order_relaxed);
}

// ---- effect cameras ----------------------------------------------------------------------------
// Effects with constant buffers of their own carry copies of the main camera, outside PassParams
// (names from the shaders' reflection data, values checked on captures at the Alexandria harbour
// and Giza). Left alone, both eyes use the left eye's copy: the right eye's reflections, fog and
// clouds are drawn from the wrong place (the sky's clouds land near screen depth).
//
// The shaders that read them are recognised when the game creates them (cbuffer names in the
// bytecode; offsets of the fields from the reflection data). At each of their draws/dispatches the
// buffer bound at that slot is copied into the pool with the fields moved to each eye (each field
// is first checked against the main view's camera: a copy of something else is left alone), the
// slot is pointed at the copy for that one call, and then given back.

enum FxKind : uint8_t {
  kFxVP,         // world -> clip (rows): viewProj with its own depth row
  kFxVPPrev,     //   the previous frame's
  kFxSS2WS,      // (x z, y z, z, 1) -> world (rows), x/y = NDC: columns right/m00, up/m11, look, position
  kFxSS2WSPrev,  //   the previous frame's
  kFxPos,        // camera position
  kFxP2W,        // cloud composite: (cs.x, cs.y, 1) -> view direction (rows, .x .y .w), cs ~ NDC
  kFxRayTL,      // cloud ray march: ray = PlaneTopLeft + u PlaneRight - v PlaneUp
  kFxRayR,
  kFxRayUp,
  kFxTileLighting,
  kFxRigOcclusion,
  kFxCurrentFrameBlend,
  kFxSSToLast,   // screen to the last frame's screen: wrong only for an off-centre frustum
  kFxCull,       // world - the position after it -> clip (rows): the GPU's occlusion tests
  kFxBlur,       // steps of a blur over the picture (stereo/eye_blur.h): no camera, the same for both eyes
};

enum FxGroup : uint8_t { kGrSSR, kGrFog, kGrClouds, kGrCloudMarch, kGrShadow, kGrFlare, kGrCull, kGrRigLighting, kGrRigOcclusion, kGrBlur };
const char* const kGroupNames[] = {"ssr", "fog", "clouds", "cloudmarch", "shadow", "flare", "cull"};

struct FxFieldName {
  const char* name;
  FxKind kind;
};
struct FxCbuffer {
  const char* cbuffer;
  FxGroup group;
  FxFieldName fields[5];
  rig::LightingField lighting = rig::LightingField::DeferredTiles;
};
const FxCbuffer kFxCbuffers[] = {
    {"NewSSLRShared_cbuffer", kGrSSR, {{"worldToProj", kFxVP}, {"prevWorldToProj", kFxVPPrev}}},
    {"VolumetricFogAllParamsCustomLayout_cbuffer", kGrFog, {{"SSToWS", kFxSS2WS}, {"EyePositionWS", kFxPos}}},
    {"VolumetricFogSunSkyLighting_cbuffer", kGrFog, {{"ExponentialBlend", kFxCurrentFrameBlend}, {"SSToLastFrameSS", kFxSSToLast}}},
    {"VolumetricFogLightingUpscale_cbuffer", kGrFog, {{"ExponentialBlend", kFxCurrentFrameBlend}, {"SSToLastFrameSS", kFxSSToLast}}},
    {"CloudsCompositeViewCache_cbuffer", kGrClouds, {{"Proj2World", kFxP2W}}},
    {"CombineCloudsTexture_cbuffer", kGrClouds, {{"ExponentialBlend", kFxCurrentFrameBlend}, {"SSToLastFrameSS", kFxSSToLast}}},
    {"CloudsRayMarch_cbuffer",
     kGrCloudMarch,
     {{"PlaneTopLeft", kFxRayTL}, {"PlaneRight", kFxRayR}, {"PlaneUp", kFxRayUp}}},
    {"ShadowMaskStabilization_cbuffer", kGrShadow, {{"LastSSToWS", kFxSS2WSPrev}, {"SSToWS", kFxSS2WS}}},
    {"SunFlareOcclusion_cbuffer", kGrFlare, {{"ViewProj", kFxVP}}},
    {"HZBConsts_cbuffer", kGrCull, {{"ViewProjectionNoTranslation", kFxCull}, {"ViewTranslation", kFxCull}}},
    {"MSAATransparentConvertToMSAA_cbuffer", kGrRigLighting, {{"loadCoordFactorAndBufferMaxSize", kFxTileLighting}},
     rig::LightingField::FogFlare},
    {"SSBCCommon_cbuffer", kGrRigOcclusion, {{"temporalRotationVector", kFxRigOcclusion}}},
    {"DeferredLightingTileClassification_cbuffer", kGrRigLighting,
     {{"cascadeInnerPlanes", kFxTileLighting}, {"cascadeOuterPlanes", kFxTileLighting},
      {"innerLocalCubemapPlanes", kFxTileLighting}, {"outerLocalCubemapPlanes", kFxTileLighting},
      {"tileIDToTileFrustum", kFxTileLighting}}},
    {"GIIndoorVolumes_cbuffer", kGrRigLighting,
     {{"Planes", kFxTileLighting}, {"PlaneDesc", kFxTileLighting}}, rig::LightingField::IndoorPlanes},
    {"GIIntersectVolumesHi_cbuffer", kGrRigLighting, {{"ThreadToVSHi", kFxTileLighting}}, rig::LightingField::TileRays},
    {"GIIntersectVolumes_cbuffer", kGrRigLighting, {{"ViewSpaceToWorldSpace", kFxTileLighting}},
     rig::LightingField::NormalToWorld},
};

// In the lab also the passes we only look at.
const eye_blur::Pass* blur_pass(uint64_t hash) {
  static const bool lab = lab_active();
  const eye_blur::Pass* pass = title::origins ? eye_blur::find(hash) : nullptr;
  return pass && (lab || !pass->watch) ? pass : nullptr;
}

bool rig_effect_matches(const FxCbuffer& c, uint64_t hash) {
  if (c.lighting == rig::LightingField::FogFlare) return title::origins && hash == 0x2b66252d3458938cULL;
  if (c.group == kGrRigOcclusion) return title::origins && hash == rig::occlusion_shader_hash;
  if (c.group == kGrCull) return title::origins;
  if (c.group == kGrRigLighting || c.fields[0].kind == kFxCurrentFrameBlend) return title::origins;
  return true;
}

struct FxField {
  FxKind kind;
  UINT offset;  // bytes in the cbuffer
};
struct FxSlot {
  UINT slot;
  FxGroup group;
  std::vector<FxField> fields;
  rig::LightingField lighting;
  const eye_blur::Pass* blur = nullptr;
};
struct FxShader {
  rig::clouds::Pass cloud_pass = rig::clouds::Pass::None;
  uint64_t hash = 0;
  std::vector<FxSlot> slots;
};

std::shared_mutex g_fx_mutex;
std::unordered_map<ID3D11DeviceChild*, FxShader> g_fx;

// ---- DXBC reflection (RDEF chunk) ----
struct Rdef {
  const uint8_t* p = nullptr;
  size_t n = 0;
  bool sm5 = false;
  bool ok(size_t off, size_t len) const { return off <= n && len <= n - off; }
  uint32_t u32(size_t off) const {
    uint32_t v = 0;
    if (ok(off, 4)) memcpy(&v, p + off, 4);
    return v;
  }
  uint16_t u16(size_t off) const {
    uint16_t v = 0;
    if (ok(off, 2)) memcpy(&v, p + off, 2);
    return v;
  }
  bool name_is(uint32_t off, const char* s) const {
    size_t l = strlen(s);
    return ok(off, l + 1) && memcmp(p + off, s, l + 1) == 0;
  }
};

bool find_rdef(const uint8_t* bc, size_t n, Rdef* r) {
  if (n < 32 || memcmp(bc, "DXBC", 4) != 0) return false;
  uint32_t count;
  memcpy(&count, bc + 28, 4);
  if (count > 64 || 32 + size_t(count) * 4 > n) return false;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t off;
    memcpy(&off, bc + 32 + i * 4, 4);
    if (off + 8ull > n) continue;
    if (memcmp(bc + off, "RDEF", 4) != 0) continue;
    uint32_t len;
    memcpy(&len, bc + off + 4, 4);
    if (off + 8ull + len > n) return false;
    r->p = bc + off + 8;
    r->n = len;
    r->sm5 = r->ok(0, 28) && r->p[13] >= 5;  // major version
    return true;
  }
  return false;
}

// Offset of the first member called `name` under a type (structs and arrays of them: element 0).
bool find_member(const Rdef& r, uint32_t type_off, const char* name, UINT base, UINT* out, int depth) {
  if (depth > 6 || !r.ok(type_off, 12)) return false;
  uint16_t cls = r.u16(type_off), members = r.u16(type_off + 10);
  uint32_t moff = r.u32(type_off + 12);
  if (cls != 5 /* D3D_SVC_STRUCT */ || !members) return false;
  for (uint16_t m = 0; m < members; ++m) {
    uint32_t md = moff + m * 12u;
    if (!r.ok(md, 12)) return false;
    uint32_t mname = r.u32(md), mtype = r.u32(md + 4), mo = r.u32(md + 8);
    if (r.name_is(mname, name)) {
      *out = base + mo;
      return true;
    }
    if (find_member(r, mtype, name, base + mo, out, depth + 1)) return true;
  }
  return false;
}

// Offset of variable `name` in cbuffer `cb` (top level or a member of a struct variable).
bool find_var(const Rdef& r, uint32_t cb, const char* name, UINT* out) {
  uint32_t nvars = r.u32(cb + 4), voff = r.u32(cb + 8);
  size_t vsz = r.sm5 ? 40 : 24;
  if (nvars > 4096) return false;
  for (uint32_t v = 0; v < nvars; ++v) {
    size_t vd = voff + v * vsz;
    if (!r.ok(vd, vsz)) return false;
    uint32_t vname = r.u32(vd), vstart = r.u32(vd + 4), vtype = r.u32(vd + 16);
    if (r.name_is(vname, name)) {
      *out = vstart;
      return true;
    }
    if (find_member(r, vtype, name, vstart, out, 0)) return true;
  }
  return false;
}

rig::clouds::Pass cloud_pass(const Rdef& r, uint32_t cd, unsigned slot, FxGroup group, uint64_t hash) {
  using namespace rig::clouds;
  if (!title::origins || slot != 6) return Pass::None;
  auto member = [&](const char* name, UINT expected) {
    UINT offset;
    return find_var(r, cd, name, &offset) && offset == expected;
  };
  if (group == kGrCloudMarch && (hash == local_shader || hash == far_shader) && r.u32(cd + 12) == 4640 &&
      member("CylinderMinMaxDistance", 16) && member("PSRScale", 32) && member("PlaneRight", 112) &&
      member("PlaneUp", 128) && member("PlaneTopLeft", 144) && member("ViewRange", 156))
    return hash == local_shader ? Pass::Local : Pass::Far;
  if (group == kGrClouds && hash == composite_shader && r.u32(cd + 12) == 12448 &&
      member("Proj2World", 12288) && member("RingTileHeight", 12432)) return Pass::Composite;
  return Pass::None;
}

// A pass of the table that `width` blurs too wide: its block must be the one the table describes.
void parse_blur(const Rdef& r, const eye_blur::Pass& pass, FxShader* fx) {
  const uint32_t ncb = r.u32(0), cboff = r.u32(4), nbind = r.u32(8), bindoff = r.u32(12);
  if (ncb > 64 || nbind > 512) return;
  bool bound = false;
  for (uint32_t b = 0; b < nbind; ++b) {
    const size_t bd = bindoff + b * 32u;
    if (r.ok(bd, 32) && r.u32(bd + 4) == 0 /* D3D_SIT_CBUFFER */ && r.name_is(r.u32(bd), pass.cbuffer)) bound = r.u32(bd + 20) == eye_blur::slot;
  }
  for (uint32_t c = 0; bound && c < ncb; ++c) {
    const size_t cd = cboff + c * 24u;
    UINT offset;
    if (!r.ok(cd, 24) || !r.name_is(r.u32(cd), pass.cbuffer)) continue;
    if (r.u32(cd + 12) == pass.size && find_var(r, uint32_t(cd), pass.field, &offset) && offset == pass.offset)
      fx->slots.push_back({eye_blur::slot, kGrBlur, {{kFxBlur, offset}}, rig::LightingField::DeferredTiles, &pass});
    return;
  }
}

bool parse_fx(const uint8_t* bc, size_t n, FxShader* fx) {
  Rdef r;
  if (!find_rdef(bc, n, &r) || !r.ok(0, 28)) return false;
  if (const eye_blur::Pass* pass = blur_pass(fx->hash)) {
    parse_blur(r, *pass, fx);
    if (fx->slots.empty()) ACO_LOG("stereo: blur %016llx: not the block we know, left alone", static_cast<unsigned long long>(fx->hash));
    return !fx->slots.empty();
  }
  uint32_t ncb = r.u32(0), cboff = r.u32(4), nbind = r.u32(8), bindoff = r.u32(12);
  if (ncb > 64 || nbind > 512) return false;
  for (const FxCbuffer& want : kFxCbuffers) {
    if (!rig_effect_matches(want, fx->hash)) continue;
    // Bind point of the cbuffer.
    int slot = -1;
    for (uint32_t b = 0; b < nbind; ++b) {
      size_t bd = bindoff + b * 32u;
      if (!r.ok(bd, 32)) return false;
      if (r.u32(bd + 4) == 0 /* D3D_SIT_CBUFFER */ && r.name_is(r.u32(bd), want.cbuffer)) {
        slot = int(r.u32(bd + 20));
        break;
      }
    }
    if (slot < 0 || slot >= 14) continue;
    for (uint32_t c = 0; c < ncb; ++c) {
      size_t cd = cboff + c * 24u;
      if (!r.ok(cd, 24)) return false;
      if (!r.name_is(r.u32(cd), want.cbuffer)) continue;
      FxSlot fs{UINT(slot), want.group, {}, want.lighting, nullptr};
      for (const FxFieldName& f : want.fields) {
        if (!f.name) break;
        UINT off;
        if (find_var(r, uint32_t(cd), f.name, &off) && off % 16 == 0) fs.fields.push_back({f.kind, off});
      }
      if (want.group == kGrCull) {
        if (fs.fields.size() != 2 || fs.fields[1].offset != fs.fields[0].offset + 64) break;
        fs.fields.resize(1);  // one block of 80 bytes
      } else if (want.group == kGrRigOcclusion) {
        // Only this exact native kernel leaves b5[7] unused. Its auxiliary fields share the AO output.
        if (slot != 5 || r.u32(cd + 12) != 128 || fs.fields.size() != 1 || fs.fields[0].offset != 112) break;
      } else if (want.group == kGrRigLighting && want.lighting == rig::LightingField::DeferredTiles) {
        // All four arrays must match the reflected layout before rebasing the block.
        if (fs.fields.size() != 5) break;
        UINT start = fs.fields[0].offset;
        if (fs.fields[1].offset != start + 24 * 16 || fs.fields[2].offset != start + 48 * 16 ||
            fs.fields[3].offset != start + 174 * 16 ||
            fs.fields[4].offset != start + rig::lighting_ray_register * 16) break;
        fs.fields.resize(1);
      } else if (want.group == kGrRigLighting && want.lighting == rig::LightingField::IndoorPlanes) {
        if (fs.fields.size() != 2 || fs.fields[1].offset != fs.fields[0].offset + rig::indoor_plane_count * 16) break;
        fs.fields.resize(1);
      } else if (want.lighting == rig::LightingField::FogFlare) {
        UINT projection, intensity, near_z;
        if (n != 7432 || slot != 5 || r.u32(cd + 12) != 112 || fs.fields.size() != 1 || fs.fields[0].offset != 0 ||
            !find_var(r, cd, "Proj2FlareUV", &projection) || projection != 32 ||
            !find_var(r, cd, "FlareIntensityScaleBias", &intensity) || intensity != 96 ||
            !find_var(r, cd, "NearFogVolumeZ", &near_z) || near_z != 108) break;
      }
      if (!fs.fields.empty()) {
        auto pass = cloud_pass(r, cd, slot, want.group, fx->hash);
        if (pass != rig::clouds::Pass::None) fx->cloud_pass = pass;
        fx->slots.push_back(std::move(fs));
      }
      break;
    }
  }
  return !fx->slots.empty();
}

// ---- per-eye versions of the fields ----

inline float dot3f(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
inline bool near3(const float* a, const float* b, float tol) {
  return std::fabs(a[0] - b[0]) <= tol && std::fabs(a[1] - b[1]) <= tol && std::fabs(a[2] - b[2]) <= tol;
}
inline float len3(const float* a) { return std::sqrt(dot3f(a, a)); }
inline bool near_rel(const float* a, const float* b, float rel) { return near3(a, b, rel * (len3(b) + 1e-6f)); }

// NDC x of a view direction (mono main view; m00's sign included).
inline float ndc_x(const MainView& mv, const float* dir) {
  float z = dot3f(dir, mv.look);
  return std::fabs(z) < 1e-9f ? 0.0f : mv.m00 * dot3f(dir, mv.right) / z;
}

bool match_vp(const F4* m, const F4* vp) {
  for (int r : {0, 1, 3})
    if (!near_rel(&m[r].x, &vp[r].x, 2e-3f) || std::fabs(m[r].w - vp[r].w) > 2e-3f * (std::fabs(vp[r].w) + 1.0f))
      return false;
  return true;
}

// Columns 0 and 1 of a screen-to-world matrix.
bool match_ss2ws(const F4* m, const float* c0, const float* c1) {
  float a[3] = {m[0].x, m[1].x, m[2].x}, b[3] = {m[0].y, m[1].y, m[2].y};
  return near_rel(a, c0, 2e-3f) && near_rel(b, c1, 2e-3f);
}

const char* kind_name(FxKind k) {
  switch (k) {
    case kFxVP: return "vp";
    case kFxVPPrev: return "vp-prev";
    case kFxSS2WS: return "ss2ws";
    case kFxSS2WSPrev: return "ss2ws-prev";
    case kFxPos: return "pos";
    case kFxP2W: return "proj2world";
    case kFxRayTL: return "ray";
    case kFxRayR: return "ray-right";
    case kFxRayUp:
      return "ray-up";
    case kFxRigOcclusion: return "optical-ao";
    case kFxCurrentFrameBlend: return "current-frame-blend";
    case kFxSSToLast: return "ss-to-last";
    case kFxTileLighting: return "lighting-tiles";
    case kFxCull: return "cull";
    case kFxBlur: return "blur";
  }
  return "?";
}

void log_field(const char* what, uint64_t hash, UINT slot, const FxField& f, const F4* m, int nreg, const MainView& mv) {
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1) >= 40) return;
  char buf[1024];
  int o = snprintf(buf, sizeof(buf), "stereo: effect %s %s cb%u+%u (shader %016llx):", what, kind_name(f.kind), slot, f.offset,
                   static_cast<unsigned long long>(hash));
  for (int i = 0; i < nreg && o < int(sizeof(buf)) - 64; ++i)
    o += snprintf(buf + o, sizeof(buf) - o, " [%g %g %g %g]", m[i].x, m[i].y, m[i].z, m[i].w);
  snprintf(buf + o, sizeof(buf) - o, " | main pos %g %g %g right %g %g %g look %g %g %g m00 %g", mv.pos[0], mv.pos[1], mv.pos[2],
           mv.right[0], mv.right[1], mv.right[2], mv.look[0], mv.look[1], mv.look[2], mv.m00);
  ACO_LOG("%s", buf);
}

// Moves the fields of one constant buffer (l = left eye's copy, r = right's; both start as the
// game's data, `bytes` long). Returns the number of fields moved.
int move_fields(const FxShader& fs, const FxSlot& slot, const MainView& mv, uint8_t* l, uint8_t* r, UINT bytes,
                std::vector<Chunk::RigSlot>& rig_fields) {
  int moved = 0;
  uint8_t* out[2] = {l, r};
  // The ray march's plane pair is handled together.
  int ray_up = -1, ray_r = -1;
  for (const FxField& f : slot.fields) {
    if (f.kind == kFxRayUp) ray_up = int(f.offset);
    if (f.kind == kFxRayR) ray_r = int(f.offset);
  }
  for (const FxField& f : slot.fields) {
    UINT need = f.kind == kFxPos || f.kind == kFxRayTL || f.kind == kFxRayR ? 16 : 64;
    if (f.kind == kFxCurrentFrameBlend) need = sizeof(float);
    if (f.kind == kFxRigOcclusion) need = 16;
    if (f.kind == kFxCull) need = 80;
    if (f.offset + need > bytes) continue;
    const F4* m = reinterpret_cast<const F4*>(l + f.offset);
    bool ok = false;
    auto field = [&](rig::Slot kind, UINT off) {
      if (rig::armed()) rig_fields.push_back({off, kind, mv.depth_a, mv.depth_b});
    };
    switch (f.kind) {
      case kFxVP:
      case kFxVPPrev: {
        bool cur = match_vp(m, mv.vp), prev = match_vp(m, mv.vpp);
        if (!cur && !prev) break;
        if (rig::armed()) {
          // Reflections store conventional depth even when the main camera uses reverse Z.
          // Preserve this buffer's clip.z = scale * clip.w + bias after replacing its view.
          const double norm = double(m[3].x) * m[3].x + double(m[3].y) * m[3].y + double(m[3].z) * m[3].z;
          if (norm > 1e-8) {
            const double scale =
                (double(m[2].x) * m[3].x + double(m[2].y) * m[3].y + double(m[2].z) * m[3].z) / norm;
            rig_fields.push_back({f.offset, rig::Slot::ViewProjection, float(-scale), float(m[2].w - scale * m[3].w)});
          }
        }
        bool use_prev = prev && (f.kind == kFxVPPrev || !cur);
        F4 mm[4];
        memcpy(mm, m, sizeof(mm));
        for (int e = 0; e < 2; ++e) {
          F4* d = reinterpret_cast<F4*>(out[e] + f.offset);
          memcpy(d, mm, sizeof(mm));
          const float* dd = use_prev ? mv.eye[e].dp : mv.eye[e].d;
          for (int i = 0; i < 4; ++i) d[i].w -= dot3(d[i], dd);
          add_row(d[0], d[3], mv.eye[e].k);
        }
        ok = true;
        break;
      }
      case kFxSS2WS:
      case kFxSS2WSPrev: {
        bool cur = match_ss2ws(m, mv.c0, mv.c1), prev = match_ss2ws(m, mv.c0p, mv.c1p);
        if (!cur && !prev) break;
        bool use_prev = prev && (f.kind == kFxSS2WSPrev || !cur);
        F4 mm[4];
        memcpy(mm, m, sizeof(mm));
        if (g_head_geometry.load(std::memory_order_relaxed)) {
          // The engine builds these for a symmetric frustum: column 2 is the direction of the frustum's middle.
          const float x = mv.m00 * (use_prev ? mv.centre_xp : mv.centre_x), y = mv.m11 * (use_prev ? mv.centre_yp : mv.centre_y);
          for (F4& row : mm) row.z += x * row.x + y * row.y;
        }
        bool affine = std::fabs(mm[3].x) + std::fabs(mm[3].y) + std::fabs(mm[3].z) < 1e-6f && std::fabs(mm[3].w - 1.0f) < 1e-6f;
        if (affine) field(rig::Slot::ScreenToWorld, f.offset);
        for (int e = 0; e < 2; ++e) {
          F4* d = reinterpret_cast<F4*>(out[e] + f.offset);
          memcpy(d, mm, sizeof(mm));
          const float* dd = use_prev ? mv.eye[e].dp : mv.eye[e].d;
          float k = mv.eye[e].k;
          // The eye's NDC x is the centre's + k: (x z) -> ((x - k) z), i.e. column 2 -= k column 0.
          for (int i = 0; i < 4; ++i) d[i].z -= k * d[i].x;
          // Then the eye's position.
          if (affine) {
            for (int i = 0; i < 3; ++i) d[i].w += dd[i];
          } else {
            for (int i = 0; i < 3; ++i) add_row(d[i], d[3], dd[i]);
          }
        }
        ok = true;
        break;
      }
      case kFxPos: {
        bool cur = near3(&m->x, mv.pos, 0.01f), prev = near3(&m->x, mv.posp, 0.01f);
        if (!cur && !prev) break;
        field(rig::Slot::EyePosition, f.offset);
        for (int e = 0; e < 2; ++e) {
          float* d = reinterpret_cast<float*>(out[e] + f.offset);
          const float* dd = cur ? mv.eye[e].d : mv.eye[e].dp;
          for (int i = 0; i < 3; ++i) d[i] += dd[i];
        }
        ok = true;
        break;
      }
      case kFxP2W: {
        // dir(cs) = rows . (cs.x, cs.y, 1) (x, y, w components), divided by row 3's. The eye's
        // pixel at cs sees the centre's direction at cs - kcs: column w -= kcs column x, with kcs
        // the eye's NDC shift in cs units (measured on the matrix itself).
        auto dir = [&](float x, float* o) {
          float w = m[3].x * x + m[3].w;
          for (int i = 0; i < 3; ++i) o[i] = ((&m[i].x)[0] * x + (&m[i].x)[3]) / (std::fabs(w) > 1e-9f ? w : 1.0f);
        };
        float a[3], b[3];
        dir(-0.5f, a);
        dir(0.5f, b);
        float slope = ndc_x(mv, b) - ndc_x(mv, a);  // NDC per cs unit
        // Its columns x/y must be the main view's right/up (a camera-aligned matrix).
        float cx[3] = {m[0].x, m[1].x, m[2].x};
        float c = dot3f(cx, mv.right) / (len3(cx) + 1e-12f);
        if (std::fabs(c) < 0.999f || std::fabs(slope) < 1e-3f) break;
        field(rig::Slot::CloudProjection, f.offset);
        for (int e = 0; e < 2; ++e) {
          F4* d = reinterpret_cast<F4*>(out[e] + f.offset);
          float kcs = mv.eye[e].k / slope;
          for (int i = 0; i < 4; ++i) d[i].w -= kcs * d[i].x;
        }
        static std::atomic<int> once{0};
        if (once.fetch_add(1) < 2)
          ACO_LOG("stereo: effect proj2world: %.4f NDC per composite unit, eye shifts %.5f %.5f", slope,
                  mv.eye[0].k / slope, mv.eye[1].k / slope);
        ok = true;
        break;
      }
      case kFxRayTL: {
        if (ray_r < 0 || UINT(ray_r) + 16 > bytes) break;
        // Copies: l is also the left eye's output, written below.
        float tl[3] = {m->x, m->y, m->z}, pr[3];
        memcpy(pr, l + ray_r, sizeof(pr));
        // Only the main view's camera: PlaneRight along its right vector.
        float c = dot3f(pr, mv.right) / (len3(pr) + 1e-12f);
        if (std::fabs(c) < 0.999f) break;
        float a[3], b[3];
        for (int i = 0; i < 3; ++i) {
          a[i] = tl[i] + 0.25f * pr[i];
          b[i] = tl[i] + 0.75f * pr[i];
        }
        float slope = 2.0f * (ndc_x(mv, b) - ndc_x(mv, a));  // NDC per unit of u
        // And spanning the screen (u 0..1 = NDC -1..1): the cloud view cache's ring cameras can
        // line up with the right vector too.
        float mid[3];
        for (int i = 0; i < 3; ++i) mid[i] = tl[i] + 0.5f * pr[i];
        if (std::fabs(std::fabs(slope) - 2.0f) > 0.2f || std::fabs(ndc_x(mv, mid) - mv.m00 * mv.centre_x) > 0.2f) break;
        field(rig::Slot::RayTopLeft, f.offset);
        field(rig::Slot::RayRight, ray_r);
        if (ray_up >= 0 && UINT(ray_up) + 16 <= bytes) field(rig::Slot::RayUp, ray_up);
        for (int e = 0; e < 2; ++e) {
          float* d = reinterpret_cast<float*>(out[e] + f.offset);
          float du = mv.eye[e].k / slope;
          for (int i = 0; i < 3; ++i) d[i] = tl[i] - du * pr[i];
        }
        static std::atomic<int> once{0};
        if (once.fetch_add(1) < 2) ACO_LOG("stereo: effect ray march: %.4f NDC per unit of u", slope);
        ok = true;
        break;
      }
      case kFxCull: {
        // Left alone, each eye's depth is tested where the centre view sees things, and the clusters beside
        // an edge disappear. These lists are recorded early, when the main view known here can still be the
        // frame before: the eyes are placed along this matrix's own axes.
        const float* look = &m[3].x;
        float right[3], up[3];
        const float x = dot3f(&m[0].x, look), y = dot3f(&m[1].x, look);
        for (int i = 0; i < 3; ++i) {
          right[i] = (&m[0].x)[i] - x * look[i];
          up[i] = (&m[1].x)[i] - y * look[i];
        }
        const float sx = len3(right), sy = len3(up), wx = std::fabs(mv.m00), wy = std::fabs(mv.m11);
        if (std::fabs(len3(look) - 1) > 0.01f || dot3f(look, mv.look) < 0.9f || std::fabs(sx - wx) > 0.1f * wx ||
            std::fabs(sy - wy) > 0.1f * wy || !near3(&m[4].x, mv.pos, 3.0f)) break;
        for (int e = 0; e < 2; ++e) {
          F4* d = reinterpret_cast<F4*>(out[e] + f.offset);
          const float along = dot3f(mv.eye[e].d, mv.right) * (dot3f(right, mv.right) < 0 ? -1 : 1) / sx;
          add_row(d[0], d[3], mv.eye[e].k * sx / wx);
          for (int i = 0; i < 3; ++i) (&d[4].x)[i] += along * right[i];
        }
        ok = true;
        break;
      }
      case kFxRayUp:
      case kFxRayR:
        continue;  // with kFxRayTL
      case kFxTileLighting:
      case kFxBlur:
        continue;  // handled as a block at the draw
      case kFxRigOcclusion: {
        if (!rig::armed()) continue;
        // Keep the follow-up dispatch idle in the ordinary execution of this command list.
        for (auto* copy : out) memset(copy + f.offset + 12, 0, sizeof(uint32_t));
        field(rig::Slot::AmbientOcclusion, f.offset);
        ok = true;
        break;
      }
      case kFxCurrentFrameBlend: {
        // Each sensor replay has its own projection and shares the game's previous-frame textures.
        // The replay uses current optical lighting. Its gameplay copy keeps the game's blend.
        if (!rig::armed()) continue;
        field(rig::Slot::CurrentFrameBlend, f.offset);
        ok = true;
        break;
      }
      case kFxSSToLast: {
        // The last frame's projection times the engine's screen-to-world of a symmetric frustum (as kFxSS2WS):
        // uncorrected, a head window that stands still moves the clouds' and the fog's history by its own shift
        // every frame. Both eyes' screens move alike, so they share it.
        if (rig::armed() || !g_head_geometry.load(std::memory_order_relaxed)) continue;
        const float x = mv.m00 * mv.centre_x, y = mv.m11 * mv.centre_y;
        for (uint8_t* copy : out) {
          F4* d = reinterpret_cast<F4*>(copy + f.offset);
          for (int i = 0; i < 4; ++i) d[i].z += x * d[i].x + y * d[i].y;
        }
        ok = true;
        break;
      }
    }
    if (ok) {
      moved++;
      static std::atomic<int> logged_ok[kFxCull + 1];
      if (logged_ok[f.kind].fetch_add(1) < 1) log_field("moved", fs.hash, slot.slot, f, m, need / 16, mv);
    } else {
      st_fx_nomatch.fetch_add(1, std::memory_order_relaxed);
      log_field("not the main camera", fs.hash, slot.slot, f, m, need / 16, mv);
    }
  }
  return moved;
}

using SetCb1 = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext1*, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*);

void get_cb(ID3D11DeviceContext* ctx, CamStage st, UINT slot, ID3D11Buffer** b, UINT* first, UINT* num) {
  auto* c1 = static_cast<ID3D11DeviceContext1*>(ctx);
  if (st == kCS)
    c1->CSGetConstantBuffers1(slot, 1, b, first, num);
  else
    c1->PSGetConstantBuffers1(slot, 1, b, first, num);
}

// Binds without our hooks (no camera filtering, not recorded).
void set_cb(ID3D11DeviceContext* ctx, CamStage st, UINT slot, ID3D11Buffer* b, UINT first, UINT num) {
  auto set = reinterpret_cast<SetCb1>(
      original(ctx, st == kCS ? vt::Context1_CSSetConstantBuffers1 : vt::Context1_PSSetConstantBuffers1));
  set(static_cast<ID3D11DeviceContext1*>(ctx), slot, 1, &b, &first, &num);
}

bool group_on(FxGroup g) {
  if (g == kGrRigLighting) return title::origins && (rig::armed() || (config().debug_light_tiles && g_head_geometry.load(std::memory_order_relaxed)));
  if (g == kGrRigOcclusion) return title::origins && rig::armed();
  if (g == kGrBlur) {
    static const bool lab = lab_active();  // looks at the constants at the window's width too
    return lab || (config().stereo_round_blur && stereo_eye_size() == EyeSize::width);
  }
  const std::string& s = config().stereo_effects;
  const char* n = kGroupNames[g];
  size_t l = strlen(n);
  for (size_t p = s.find(n); p != std::string::npos; p = s.find(n, p + 1))
    if ((p == 0 || !isalnum(static_cast<unsigned char>(s[p - 1]))) &&
        (p + l == s.size() || !isalnum(static_cast<unsigned char>(s[p + l]))))
      return true;
  return false;
}

}  // namespace

void cam_init(ID3D11Device* dev, ID3D11DeviceContext* imm) {
  if (g_dev == dev) return;
  g_dev = dev;
  g_imm = imm;
  if (g_pool) g_pool->Release();
  g_pool = nullptr;
  release_dynamic_cbs();
  g_pool_failed = false;
}

namespace {
void create_pool() {
  ID3D11Device* dev = g_dev;
  D3D11_BUFFER_DESC d{};
  d.ByteWidth = kPoolBytes;
  d.Usage = D3D11_USAGE_DEFAULT;
  d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  HRESULT hr = dev->CreateBuffer(&d, nullptr, &g_pool);
  for (auto& st : g_imm_cb) {
    st[0] = create_dynamic_cb(kPassParamsBytes + 256);
    st[1] = create_dynamic_cb(kInstanceBytes + 256);
    if (!st[0] || !st[1]) hr = E_FAIL;
  }
  g_pool_failed = FAILED(hr);
  ACO_LOG("stereo: camera constant pool %u MB: 0x%08lx", kPoolBytes >> 20, hr);
}
}  // namespace

void cam_map(ID3D11DeviceContext* ctx, ID3D11Resource* res, D3D11_MAP type, D3D11_MAPPED_SUBRESOURCE* m) {
  if (!g_cam_on.load(std::memory_order_relaxed) || !m || !m->pData) return;
  if (type != D3D11_MAP_WRITE_DISCARD && type != D3D11_MAP_WRITE_NO_OVERWRITE) return;
  UINT size;
  if (!shadow_size(res, &size)) return;
  CamCtx* cs = ctx_state(ctx);
  if (!cs) return;
  std::lock_guard lock(cs->mutex);
  if (type == D3D11_MAP_WRITE_NO_OVERWRITE) {
    g_writes.write_unfollowed(cs->writes, res, g_rec_replaying);  // in place: the shadow goes stale
    return;
  }
  auto& s = cs->writes.own[res];
  s.data.resize(size);
  s.valid = false;  // until Unmap
  cs->open[res] = MapOpen{m->pData, size};
  m->pData = s.data.data();
}

void cam_unmap(ID3D11DeviceContext* ctx, ID3D11Resource* res) {
  if (!g_nctx.load(std::memory_order_relaxed)) return;
  CamCtx* cs = ctx_state(ctx);
  if (!cs) return;
  std::lock_guard lock(cs->mutex);
  auto it = cs->open.find(res);
  if (it == cs->open.end()) return;
  Shadow& s = cs->writes.own[res];
  memcpy(it->second.real, s.data.data(), it->second.size);
  cs->open.erase(it);
  g_writes.write(cs->writes, res, s, true, g_rec_replaying);
}

void cam_update(ID3D11DeviceContext* ctx, ID3D11Resource* res, const D3D11_BOX* box, const void* data) {
  if (!g_cam_on.load(std::memory_order_relaxed) || !data) return;
  UINT size;
  if (!shadow_size(res, &size)) return;
  CamCtx* cs = ctx_state(ctx);
  if (!cs) return;
  std::lock_guard lock(cs->mutex);
  if (!box || (box->left == 0 && box->right >= size)) {
    auto& s = cs->writes.own[res];
    s.data.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
    g_writes.write(cs->writes, res, s, true, g_rec_replaying);
  } else {
    g_writes.write_unfollowed(cs->writes, res, g_rec_replaying);
  }
}

// Called with whatever locks the creator holds, some of ours too (temporal.cpp, record.cpp, D3D's own in stereo.cpp): it takes
// no context's lock (writes.h).
void cam_created(ID3D11Buffer* buf, const void* data) {
  UINT size = 0;
  if (!g_cam_on.load(std::memory_order_relaxed) || !shadow_size(buf, &size)) data = nullptr;
  g_writes.created(buf, data, size);
}

namespace {
// A shader reads a write now that isn't its own list's: is it what the GPU has in the buffer?
void note_order(const void* res, const Write& use, const LastWritten* last) {
  st_uses.fetch_add(1, std::memory_order_relaxed);
  const uint64_t has = last ? held(*last, [](const Write& w) { return g_writes.ran(w); }) : 0;
  if (!has || has == use.at) return;
  const bool early = !g_writes.ran(use);
  (early ? st_use_early : st_use_late).fetch_add(1, std::memory_order_relaxed);
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1) < 20)
    ACO_LOG("stereo: constants %p: %s", res,
            early ? "read before the command list that wrote them ran" : "another command list's write ran after the one we took");
}

// Writes::read, noting the order. Called with the context's lock held; the result is only good while it is.
const Shadow* contents(CamCtx* cs, ID3D11Buffer* b, const Shadow*& own, Shadow* other, bool* stale) {
  return g_writes.read(cs->writes, b, own, other, stale, g_rec_replaying,
                       [b](const Write& use, const LastWritten* last) { note_order(b, use, last); });
}

// PassParams or InstanceParams: this context's own last write isn't what the buffer holds. Until 2026-12-28 it was used.
void note_stale_camera(UINT size, const Shadow& own, const Shadow* now) {
  st_cam_stale.fetch_add(1, std::memory_order_relaxed);
  if (now && own.data.size() == now->data.size() && !memcmp(own.data.data(), now->data.data(), own.data.size())) return;
  st_cam_other.fetch_add(1, std::memory_order_relaxed);
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1) < 10)
    ACO_LOG("stereo: %s: this context's own copy is older than %s", size == kPassParamsBytes ? "PassParams" : "InstanceParams",
            now ? (std::to_string(now->at - own.at) + " writes, and another camera's").c_str() : "a write we don't follow");
}
}  // namespace

unsigned cam_filter(ID3D11DeviceContext* ctx, CamStage stage, UINT start, UINT n, ID3D11Buffer* const* bufs,
                    const UINT* first, ID3D11Buffer** out_buf, UINT* out_first, UINT* out_num) {
  if (!g_cam_on.load(std::memory_order_relaxed) || !bufs || !g_pool || g_pool_failed) return 0;
  if (start > kInstanceSlot || start + n <= kPassSlot) return 0;
  CamCtx* cs = ctx_state(ctx);
  if (!cs) return 0;
  // No D3D call while the lock is held (a game thread holding the device's lock may be waiting
  // for it in Map): the immediate context's uploads happen after the loop.
  std::unique_lock cs_lock(cs->mutex);
  std::shared_ptr<Chunk> imm_up[16];
  ID3D11Buffer* imm_buf[16];
  int n_up = 0;
  unsigned mask = 0;
  const Config& cfg = config();
  const StereoGeometry geometry = stereo_geometry();
  for (UINT i = 0; i < n; ++i) {
    UINT slot = start + i;
    if (stage == kVS && slot == kPassSlot) {
      cs->marker_screen = cs->marker_view = cs->panel = false;
      cs->group = {};
    }
    if (slot != kPassSlot && slot != kInstanceSlot) continue;
    ID3D11Buffer* b = bufs[i];
    if (!b) continue;
    UINT size;
    if (!shadow_size(b, &size)) continue;
    if ((slot == kPassSlot) != (size == kPassParamsBytes)) continue;
    if (slot == kInstanceSlot && size != kInstanceBytes) continue;
    auto it = cs->writes.own.find(b);
    const Shadow* own = it != cs->writes.own.end() ? &it->second : nullptr;
    thread_local Shadow other;
    bool stale;
    const Shadow* now = contents(cs, b, own, &other, &stale);
    // Its own write is the newest, but one we don't follow: what we have, as ever.
    if (!now && own && !stale) now = own;
    if (stale) note_stale_camera(size, *own, now);
    if (!own && now) st_cam_elsewhere.fetch_add(1, std::memory_order_relaxed);
    if (!now) {
      st_nodata.fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    UINT off = first ? first[i] * 16 : 0;
    if (off + size > now->data.size()) continue;
    const F4* src = reinterpret_cast<const F4*>(now->data.data() + off);
    alignas(16) F4 l[kPassParamsBytes / 16], r[kPassParamsBytes / 16];
    UINT nreg = size / 16;
    if (slot == kPassSlot) {
      // Odyssey uses a separate perspective camera at the origin for its flat HUD.
      // Its instance transforms must keep the same projection in both eyes.
      if (!title::origins && !src[kEyePos].x && !src[kEyePos].y && !src[kEyePos].z) {
        cs->main.valid = false;
        if (stage == kVS) {
          cs->marker_screen = true;
          memcpy(cs->ui_camera, src, kPassParamsBytes);
          if (!cfg.stereo_markers) continue;
          std::lock_guard lock(g_main_mutex);
          cs->marker_view = g_scene_m00 != 0;
          cs->target_offset = UINT(-1);
          memcpy(cs->marker_vp, g_scene_vp, sizeof(cs->marker_vp));
          // Odyssey leaves the flat HUD camera intact. Its scanning ring needs
          // only the new scene disparity, with zero native disparity to undo.
          for (int e = 0; e < 2; ++e) {
            const float eye = (e ? 1.f : -1.f) * geometry.separation;
            cs->marker[e] = {g_scene_z, g_scene_w, {0, std::abs(g_scene_m00) * eye,
                              geometry.convergence > 0 ? 1.f / geometry.convergence : 0.f, 0}};
          }
        }
        continue;
      }
      int bias = aim_bias.load(std::memory_order_relaxed);
      float sep = geometry.separation;
      auto offset = [&](int eye, float m00) { return sep * ((eye ? 1 : -1) + bias) * (m00 < 0 ? -1 : 1); };
      if (!is_main_view(src)) {
        cs->main.valid = false;
        float m00 = 0;
        if (perspective_rows(src + kProj) || !matches_main(src, &m00)) {
          st_pass_other.fetch_add(1, std::memory_order_relaxed);
          continue;
        }
        // A screen pass of the main view: eye parameters from the main projection.
        F4 tmp[kPassParamsBytes / 16];
        memcpy(tmp, src, size);
        tmp[kProj].x = m00;
        Eye ey[2];
        for (int e = 0; e < 2; ++e) eye_params(tmp, offset(e, m00), geometry.convergence, &ey[e]);
        memcpy(l, src, size);
        memcpy(r, src, size);
        transform_screen_pass(l, ey[0], offset(0, m00));
        transform_screen_pass(r, ey[1], offset(1, m00));
        st_pass_screen.fetch_add(1, std::memory_order_relaxed);
      } else {
        MainView& mv = cs->main;
        mv.valid = true;
        // The flat HUD: a camera of its own at the origin, with everything on a plane 2.5 m ahead (Origins). It lies on
        // the glass: moved like the scene it stood in front of it, by a distance that follows the viewer's head. Parallel eyes
        // have no glass (all of the scene stands in front of the display), so there it keeps its 2.5 m.
        const bool flat_hud = title::origins && geometry.convergence > 0 && !src[kEyePos].x && !src[kEyePos].y && !src[kEyePos].z;
        memcpy(mv.vp, src + kViewProj, sizeof(mv.vp));
        memcpy(mv.vpp, src + kViewProjPrev, sizeof(mv.vpp));
        float m00 = src[kProj].x;
        if (stage == kVS) {
          cs->marker_screen = !src[kEyePos].x && !src[kEyePos].y && !src[kEyePos].z;
          if (cs->marker_screen) memcpy(cs->ui_camera, src, kPassParamsBytes);
          std::lock_guard lock(g_main_mutex);
          memcpy(cs->marker_vp, cs->marker_screen ? g_scene_vp : src+kViewProj, sizeof(cs->marker_vp));
          memcpy(cs->marker_proj, cs->marker_screen ? g_scene_proj : src + kProj, sizeof(cs->marker_proj));
          memcpy(cs->marker_pos, cs->marker_screen ? g_scene_camera.pos : &src[kEyePos].x, sizeof(cs->marker_pos));
          cs->target_offset = UINT(-1);
          float scene_m00 = cs->marker_screen ? g_scene_m00 : m00;
          cs->marker_view = scene_m00 != 0;
          for (int e = 0; e < 2; ++e) {
            auto& marker = cs->marker[e];
            marker.z = cs->marker_screen ? g_scene_z : src[kClipToView + 2];
            marker.w = cs->marker_screen ? g_scene_w : src[kClipToView + 3];
            marker.scale = {flat_hud ? 0 : m00 * offset(e, m00), scene_m00 * offset(e, scene_m00),
                            geometry.convergence > 0 ? 1.0f / geometry.convergence : 0.0f, cs->marker_screen ? 0.0f : 1.0f};
          }
        }
        if (std::fabs(src[kProj + 1].y) > 4.0f) zoom_seen.store(true, std::memory_order_relaxed);
        for (int e = 0; e < 2; ++e) eye_params(src, offset(e, m00), geometry.convergence, &mv.eye[e]);
        fill_main(mv, src);
        if constexpr (title::origins) {
          // clip.w is -z of the view, so rows x and y times row w are minus the projection's third column: the jitter, as this camera looks
          // straight ahead. The block's own projection holds it too (r35: the two cancel).
          if (static const bool lab = lab_active(); lab)
            eye_width_drawn(-dot3(src[kViewProj], &src[kViewProj + 3].x), -dot3(src[kViewProj + 1], &src[kViewProj + 3].x));
        }
        cs->last_main = mv;
        note_main(src, mv);
        memcpy(l, src, size);
        memcpy(r, src, size);
        if (flat_hud) mv.eye[0] = mv.eye[1] = {};
        else {
          transform_pass(l, mv.eye[0], offset(0, m00));
          transform_pass(r, mv.eye[1], offset(1, m00));
        }
        st_pass_main.fetch_add(1, std::memory_order_relaxed);
      }
    } else {
      // InstanceParams: worldViewProj of the main view? (== viewProj x world)
      const MainView& mv = cs->main;
      if (!mv.valid) {
        st_inst_other.fetch_add(1, std::memory_order_relaxed);
        continue;
      }
      const F4* w = src + kWorld;
      const F4* wvp = src + kWVP;
      float err = 0, mag = 1e-6f;
      for (int rr = 0; rr < 4; ++rr)
        for (int cc = 0; cc < 4; ++cc) {
          float v = 0;
          for (int j = 0; j < 4; ++j) v += (&mv.vp[rr].x)[j] * (&w[j].x)[cc];
          float g = (&wvp[rr].x)[cc];
          err = std::fmax(err, std::fabs(v - g));
          mag = std::fmax(mag, std::fabs(g));
        }
      if (err > 1e-3f * mag) {
        st_inst_other.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 6) {
          const F4* pp = nullptr;
          (void)pp;
          ACO_LOG("stereo: InstanceParams not matched (err %g mag %g) world [%g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g] "
                  "wvp [%g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g] vp0 [%g %g %g %g] vp3 [%g %g %g %g] c16 [%g %g %g %g] c17 [%g %g %g %g] c18 [%g %g %g %g]",
                  err, mag, w[0].x, w[0].y, w[0].z, w[0].w, w[1].x, w[1].y, w[1].z, w[1].w, w[2].x, w[2].y, w[2].z, w[2].w,
                  w[3].x, w[3].y, w[3].z, w[3].w, wvp[0].x, wvp[0].y, wvp[0].z, wvp[0].w, wvp[1].x, wvp[1].y, wvp[1].z,
                  wvp[1].w, wvp[2].x, wvp[2].y, wvp[2].z, wvp[2].w, wvp[3].x, wvp[3].y, wvp[3].z, wvp[3].w, mv.vp[0].x,
                  mv.vp[0].y, mv.vp[0].z, mv.vp[0].w, mv.vp[3].x, mv.vp[3].y, mv.vp[3].z, mv.vp[3].w, src[16].x, src[16].y,
                  src[16].z, src[16].w, src[17].x, src[17].y, src[17].z, src[17].w, src[18].x, src[18].y, src[18].z, src[18].w);
        }
        continue;
      }
      memcpy(l, src, size);
      memcpy(r, src, size);
      for (int e = 0; e < 2; ++e) {
        F4* c = e ? r : l;
        const Eye& ey = mv.eye[e];
        for (int rr = 0; rr < 4; ++rr) {
          c[kWVP + rr].w -= dot3(mv.vp[rr], ey.d);
          c[kWVPPrev + rr].w -= dot3(mv.vpp[rr], ey.dp);
        }
        add_row(c[kWVP], c[kWVP + 3], ey.k);
        add_row(c[kWVPPrev], c[kWVPPrev + 3], ey.k);
      }
      st_inst_main.fetch_add(1, std::memory_order_relaxed);
    }
    if (stage == kVS && slot == kPassSlot && cs->marker_screen && menu_previous_frame.load(std::memory_order_relaxed)) {
      memcpy(l, src, size);
      memcpy(r, src, size);
      cs->panel = true;
    }
    (void)nreg;
    UINT poff;
    ID3D11Buffer* target = g_pool;
    if (ctx == g_imm) {
      // Immediate context: the bind takes effect now; write the left eye's version into this
      // binding point's dynamic buffer right away, and have the replay write the right eye's
      // before its copy of this bind.
      auto ch = std::make_shared<Chunk>();
      UINT bytes = 256 * ((size + 255) / 256);
      ch->base = 0;
      ch->eye[0].resize(bytes);
      ch->eye[1].resize(bytes);
      memcpy(ch->eye[0].data(), l, size);
      memcpy(ch->eye[1].data(), r, size);
      ch->used = UINT(ch->eye[0].size());
      poff = 0;
      target = g_imm_cb[stage][slot == kPassSlot ? 0 : 1];
      imm_buf[n_up] = target;
      imm_up[n_up++] = std::move(ch);
    } else {
      poff = put_slot(cs, l, r, size);
    }
    if (rig::armed() && (slot == kInstanceSlot || src[kEyePos].x || src[kEyePos].y || src[kEyePos].z)) {
      auto& chunk = ctx == g_imm ? imm_up[n_up - 1] : cs->chunks.back();
      auto kind = slot == kInstanceSlot ? rig::Slot::Instance : cs->main.valid ? rig::Slot::Main : rig::Slot::Screen;
      float a = cs->main.depth_a, b = cs->main.depth_b;
      if (kind == rig::Slot::Screen && src[kClipToView + 3].z != 0) {
        b = 1 / src[kClipToView + 3].z;
        a = src[kClipToView + 3].w * b;
      }
      if (b > 0) chunk->rig_slots.push_back({poff - chunk->base, kind, a, b});
    }
    out_buf[i] = target;
    out_first[i] = poff / 16;
    out_num[i] = ((size + 255) / 256) * 16;
    mask |= 1u << i;
  }
  cs_lock.unlock();
  for (int u = 0; u < n_up; ++u) {
    std::shared_ptr<Chunk> ch = imm_up[u];
    ID3D11Buffer* buf = imm_buf[u];
    upload_imm(g_imm, buf, *ch, stereo_eye());
    if (g_rec_on.load(std::memory_order_relaxed))
      rec_push([ch, buf](ID3D11DeviceContext* c) { upload_imm(c, buf, *ch, 1); }, RecKind::Upload);
  }
  return mask;
}

void cam_finish_command_list(ID3D11DeviceContext* ctx, ID3D11CommandList* cl) {
  if (!g_nctx.load(std::memory_order_relaxed)) return;
  CamCtx* cs = ctx_state(ctx);
  if (!cs) return;
  std::lock_guard lock(cs->mutex);
  Shadows& w = cs->writes;
  const uint64_t list = w.list++;
  cs->main.valid = false;
  cs->marker_view = false;
  cs->panel = false;
  cs->group = {};
  cs->odyssey_group = {};
  cs->last_main.valid = false;
  if (cs->chunks.empty() && !w.wrote && w.uses.empty()) return;
  auto* h = new ClChunks;
  h->by = w.by;
  h->list = list;
  h->uses = std::move(w.uses);
  w.uses.clear();
  w.wrote = false;
  if (!cs->chunks.empty()) h->captured_sight_eye = std::exchange(cs->captured_sight_eye, -1);
  h->chunks = std::move(cs->chunks);
  cs->chunks.clear();
  if (cl) cl->SetPrivateDataInterface(kCamGuid, h);
  h->Release();
}

bool cam_effect_bytecode(const void* bc, size_t n) {
  Rdef r;
  if (!find_rdef(static_cast<const uint8_t*>(bc), n, &r)) return false;
  uint64_t hash;
  memcpy(&hash, static_cast<const uint8_t*>(bc) + 4, sizeof(hash));
  if (blur_pass(hash)) return true;
  for (const FxCbuffer& c : kFxCbuffers) {
    if (!rig_effect_matches(c, hash)) continue;
    size_t l = strlen(c.cbuffer);
    for (size_t i = 0; i + l <= r.n; ++i)
      if (r.p[i] == c.cbuffer[0] && memcmp(r.p + i, c.cbuffer, l) == 0) return true;
  }
  return false;
}

void cam_register_effect(ID3D11DeviceChild* sh, uint64_t hash, const void* bc, size_t n) {
  FxShader fx;
  fx.hash = hash;
  if (!parse_fx(static_cast<const uint8_t*>(bc), n, &fx)) return;
  char desc[256];
  int o = 0;
  for (const FxSlot& sl : fx.slots)
    for (const FxField& f : sl.fields)
      if (o < int(sizeof(desc)) - 40) o += snprintf(desc + o, sizeof(desc) - o, " %s@cb%u+%u", kind_name(f.kind), sl.slot, f.offset);
  ACO_LOG("stereo: effect shader %016llx:%s", static_cast<unsigned long long>(hash), desc);
  std::unique_lock lock(g_fx_mutex);
  g_fx[sh] = std::move(fx);
}

namespace {
// Immediate context: this binding point's dynamic buffer, holding this eye's version, written now.
// (The replay runs the draw's hook again for the right eye.)
ID3D11Buffer* imm_fx_buffer(CamStage st, UINT slot, const uint8_t* data, UINT bytes) {
  ID3D11Buffer* buf = nullptr;
  {
    std::lock_guard lock(g_fx_cb_mutex);
    for (const FxCb& f : g_fx_cb)
      if (f.st == st && f.slot == slot && f.bytes == bytes) buf = f.buf;
  }
  if (!buf) {
    buf = create_dynamic_cb(bytes);
    if (!buf) return nullptr;
    std::lock_guard lock(g_fx_cb_mutex);
    g_fx_cb.push_back({st, slot, bytes, buf});
  }
  write_dynamic_cb(g_imm, buf, data, bytes);
  st_imm_writes.fetch_add(1, std::memory_order_relaxed);
  return buf;
}
}  // namespace

namespace {
// The light shaders' loop counts (int, bytes from the block's start): local cubemaps (21 at most), indoor volumes (16).
bool block_fits(const FxSlot& sl, const uint8_t* block, size_t bytes, int* count) {
  if (sl.group != kGrRigLighting) return true;
  if (sl.lighting == rig::LightingField::DeferredTiles) return loop_count_fits(block, bytes, 0, 21, count);
  if (sl.lighting == rig::LightingField::IndoorPlanes) return loop_count_fits(block, bytes, 4608, 16, count);
  return true;
}

// This context's own last write isn't what the buffer holds. Until 2026-12-28 it was used all the same.
void note_stale(uint64_t hash, const FxSlot& sl, const Shadow& own, const Shadow* now, UINT off, UINT bytes) {
  st_fx_stale.fetch_add(1, std::memory_order_relaxed);
  if (own.data.size() < off + bytes || !now || now->data.size() < off + bytes || !memcmp(own.data.data() + off, now->data.data() + off, bytes)) return;
  st_fx_other.fetch_add(1, std::memory_order_relaxed);
  int count = 0;
  const bool fits = block_fits(sl, own.data.data() + off, bytes, &count);
  static std::atomic<int> logged{0}, misfits{0};
  if (fits ? logged.fetch_add(1) < 10 : misfits.fetch_add(1) < 40)
    ACO_LOG("stereo: shader %016llx cb%u: this context's own copy is %llu writes older%s", static_cast<unsigned long long>(hash), sl.slot,
            static_cast<unsigned long long>(now->at - own.at),
            fits ? "" : (", and another block's: it would loop " + std::to_string(count) + " times").c_str());
}
}  // namespace

namespace {
struct Size {
  UINT w = 0, h = 0;
};
Size size_of(ID3D11View* view) {
  Size s;
  ID3D11Resource* r = nullptr;
  if (view) view->GetResource(&r);
  if (!r) return s;
  D3D11_RESOURCE_DIMENSION dim;
  r->GetType(&dim);
  if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
    D3D11_TEXTURE2D_DESC d;
    static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
    s = {d.Width, d.Height};
  }
  r->Release();
  return s;
}
Size blurred_picture(ID3D11DeviceContext* ctx, CamStage st, const eye_blur::Pass& pass) {
  ID3D11ShaderResourceView* v = nullptr;
  st == kCS ? ctx->CSGetShaderResources(pass.picture, 1, &v) : ctx->PSGetShaderResources(pass.picture, 1, &v);
  const Size s = size_of(v);
  if (v) v->Release();
  return s;
}

// The lab's record of what the engine gives a blur, once for each size of its picture.
void look_at_blur(ID3D11DeviceContext* ctx, CamStage st, uint64_t hash, const eye_blur::Pass& pass, Size from, const uint8_t* block, UINT bytes, bool halved) {
  static std::mutex mutex;
  static std::set<std::tuple<uint64_t, UINT, UINT, bool>> seen;
  if (bytes < pass.offset + pass.count * 16) return;
  {
    std::lock_guard lock(mutex);
    if (seen.size() >= 400 || !seen.insert({hash, from.w, from.h, halved}).second) return;
  }
  Size to;
  if (st == kPS) {
    ID3D11RenderTargetView* v = nullptr;
    ctx->OMGetRenderTargets(1, &v, nullptr);
    to = size_of(v);
    if (v) v->Release();
  }
  char text[1024];
  int n = snprintf(text, sizeof(text), "stereo: blur %016llx %s.%s, %ux%u -> %ux%u, %s:", static_cast<unsigned long long>(hash), pass.cbuffer, pass.field, from.w,
                   from.h, to.w, to.h, halved ? "sideways halved" : "as the game has it");
  for (UINT i = 0; i < pass.count && n < int(sizeof(text)) - 80; ++i) {
    float v[4];
    memcpy(v, block + pass.offset + i * 16, sizeof(v));
    n += snprintf(text + n, sizeof(text) - n, " [%g %g %g %g]", v[0], v[1], v[2], v[3]);
  }
  if (float focus; eye_blur::has_focus(pass) && eye_blur::focus_of(block, bytes, &focus) && n < int(sizeof(text)) - 80) {
    float b;
    memcpy(&b, block + eye_blur::focus_offset + 4, sizeof(b));
    snprintf(text + n, sizeof(text) - n, ", sharp at %.2f m, %.1f pixels at infinity", focus, std::fabs(b));
  }
  ACO_LOG("%s", text);
}
}  // namespace

void cam_effect_begin(ID3D11DeviceContext* ctx, CamStage st, ID3D11DeviceChild* sh, CamFx* fx) {
  fx->n = 0;
  fx->optical_occlusion = false;
  if (!g_cam_on.load(std::memory_order_relaxed) || !g_pool || g_pool_failed || !sh) return;
  // No D3D call while one of our locks is held (see cam_filter): the shader's description is
  // copied out, the bindings read first, the per-eye copies made under the context's lock, and
  // the uploads and binds done after.
  FxShader fs;
  {
    std::shared_lock fx_lock(g_fx_mutex);
    auto fit = g_fx.find(sh);
    if (fit == g_fx.end()) return;
    fs = fit->second;
  }
  using rig::clouds::Pass;
  const auto cloud = st == kCS ? fs.cloud_pass : Pass::None;
  const bool requested_cloud = cloud != Pass::None && rig::clouds::requested();
  const auto weather = requested_cloud ? rig::clouds::source(ctx, cloud) : rig::clouds::Source{};
  st_fx_draws.fetch_add(1, std::memory_order_relaxed);
  CamCtx* cs = ctx_state(ctx);
  if (!cs) return;
  struct Bound {
    const FxSlot* sl;
    ID3D11Buffer* b;
    UINT first, num, width;
    Size blurred;
  } bound[CamFx::kMax];
  int nb = 0;
  for (const FxSlot& sl : fs.slots) {
    if (nb >= CamFx::kMax) break;
    if (sl.fields.front().kind == kFxCurrentFrameBlend && !rig::armed() && !g_head_geometry.load(std::memory_order_relaxed))
      continue;
    if (!group_on(sl.group)) continue;
    ID3D11Buffer* b = nullptr;
    UINT first = 0, num = 0;
    get_cb(ctx, st, sl.slot, &b, &first, &num);
    if (!b) continue;
    D3D11_BUFFER_DESC d;
    b->GetDesc(&d);
    if (b == g_pool || first * 16 >= d.ByteWidth || !num) {
      b->Release();
      continue;
    }
    bound[nb++] = {&sl, b, first, num, d.ByteWidth, sl.blur ? blurred_picture(ctx, st, *sl.blur) : Size{}};
  }
  if (!nb) return;
  thread_local std::vector<uint8_t> lb[CamFx::kMax], rb[CamFx::kMax];
  UINT poff[CamFx::kMax], pbytes[CamFx::kMax];
  bool use[CamFx::kMax] = {}, seen[CamFx::kMax] = {}, halved[CamFx::kMax] = {};
  std::vector<Chunk::RigSlot> fields[CamFx::kMax];
  bool imm = ctx == g_imm;
  auto* immediate_eye_data = imm && stereo_eye() ? rb : lb;
  {
    std::lock_guard lock(cs->mutex);
    MainView mv;
    bool have = cs->last_main.valid;
    if (have) mv = cs->last_main;
    if (!have) have = last_main(&mv);  // g_main_mutex: no D3D calls under it either
    for (int i = 0; have && i < nb; ++i) {
      const Bound& bd = bound[i];
      UINT off = bd.first * 16;
      UINT bytes = std::min<UINT>(bd.num * 16, bd.width - off);
      auto it = cs->writes.own.find(bd.b);
      const Shadow* own = it != cs->writes.own.end() ? &it->second : nullptr;
      const Shadow* sh;
      // Written on another context since: its latest write (copied, under the store's lock).
      thread_local Shadow other;
      bool stale;
      sh = contents(cs, bd.b, own, &other, &stale);
      if (sh && sh != own) st_fx_cross.fetch_add(1, std::memory_order_relaxed);
      if (stale) note_stale(fs.hash, *bd.sl, *own, sh, off, bytes);
      if (!sh || sh->data.size() < off + bytes) {
        learn_fx_size(bd.width);
        st_fx_nodata.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 30)
          ACO_LOG("stereo: effect no data: shader %016llx cb%u (%u bytes, constants %u+%u) on %s: %s",
                  static_cast<unsigned long long>(fs.hash), bd.sl->slot, bd.width, bd.first, bd.num,
                  imm ? "immediate" : "deferred",
                  !sh ? (own ? "stale" : "not written") : "short");
        continue;
      }
      if (int count = 0; !block_fits(*bd.sl, sh->data.data() + off, bytes, &count)) {
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 10)
          ACO_LOG("stereo: light shader %016llx cb%u would loop %d times: not its block, left alone",
                  static_cast<unsigned long long>(fs.hash), bd.sl->slot, count);
        continue;
      }
      pbytes[i] = (bytes + 255) & ~255u;
      lb[i].assign(pbytes[i], 0);
      rb[i].assign(pbytes[i], 0);
      memcpy(lb[i].data(), sh->data.data() + off, bytes);
      memcpy(rb[i].data(), sh->data.data() + off, bytes);
      if (cloud == Pass::Far && weather && bd.sl->slot == 6) rig::clouds::record_far(weather, lb[i].data(), bytes);
      if (const eye_blur::Pass* blur = bd.sl->blur) {
        seen[i] = true;
        bool refocused = false;
        if (HeadView head; eye_blur::has_focus(*blur) && (stereo_head_view(mv.pos, &head) || stereo_newest_head_view(&head)))
          refocused = eye_blur::move_focus(lb[i].data(), bytes, head.back) && eye_blur::move_focus(rb[i].data(), bytes, head.back);
        // Only a picture with half the pixels in a row: the view keeps the window's shape.
        const bool wide = blur->count && !blur->watch && config().stereo_round_blur && stereo_eye_size() == EyeSize::width && mv.m00 &&
                          eye_blur::half_as_wide(bd.blurred.w, bd.blurred.h, std::fabs(mv.m11 / mv.m00));
        if (!wide && !refocused) continue;
        if (wide && !eye_blur::plausible(*blur, lb[i].data(), bytes, bd.blurred.w, bd.blurred.h)) {
          static std::atomic<int> logged{0};
          if (logged.fetch_add(1) < 10)
            ACO_LOG("stereo: blur %016llx, %ux%u: steps of more than 64 pixels, not its block, left alone", static_cast<unsigned long long>(fs.hash),
                    bd.blurred.w, bd.blurred.h);
          continue;
        }
        if (wide && (!eye_blur::halve(*blur, lb[i].data(), bytes) || !eye_blur::halve(*blur, rb[i].data(), bytes))) continue;
        halved[i] = wide;
      }
      const bool lighting = bd.sl->group == kGrRigLighting;
      Chunk::LightingSlot tiles{};
      if (lighting) {
        const UINT start = bd.sl->fields[0].offset;
        tiles.field = bd.sl->lighting;
        if (start > bytes || bytes - start < rig::lighting_registers(tiles.field) * 16) continue;
        tiles.offset = start;
        tiles.camera = {{{mv.right[0], mv.right[1], mv.right[2]},
                         {mv.c1[0] * mv.m11, mv.c1[1] * mv.m11, mv.c1[2] * mv.m11},
                         {-mv.look[0], -mv.look[1], -mv.look[2]}},
                        {mv.pos[0], mv.pos[1], mv.pos[2]}, mv.m00, mv.m11};
        if (!rig::armed()) {
          bool shifted = true;
          for (int e = 0; e < 2; ++e) {
            const Eye& eye = mv.eye[e];
            const rig::Vec d{eye.d[0], eye.d[1], eye.d[2]};
            const auto& axis = tiles.camera.axis;
            shifted &= rig::shift_lighting_tiles((e ? rb : lb)[i].data() + start, tiles.field, mv.centre_x - eye.k / mv.m00,
                                                 mv.centre_y, {d.dot(axis[0]), d.dot(axis[1]), d.dot(axis[2])});
          }
          if (!shifted) continue;
        }
      } else if (!bd.sl->blur && !move_fields(fs, *bd.sl, mv, lb[i].data(), rb[i].data(), bytes, fields[i])) {
        continue;
      }
      if (!imm) {
        poff[i] = put_slot(cs, lb[i].data(), rb[i].data(), pbytes[i]);
        auto& chunk = *cs->chunks.back();
        if (requested_cloud && bd.sl->slot == 6) {
          for (const auto& f : fields[i]) {
            bool local = cloud == Pass::Local && bytes >= 160 && f.kind == rig::Slot::RayTopLeft && f.offset == 144;
            bool composite = cloud == Pass::Composite && bytes >= 12436 &&
                             f.kind == rig::Slot::CloudProjection && f.offset == 12288;
            if (local || composite) {
              chunk.cloud_fields.push_back({poff[i] - chunk.base, cloud, weather});
              break;
            }
          }
        }
        if (lighting) {
          tiles.offset += poff[i] - chunk.base;
          chunk.lighting_slots.push_back(tiles);
        }
        for (auto field : fields[i]) {
          field.offset += poff[i] - chunk.base;
          chunk.rig_slots.push_back(field);
        }
      } else if (const auto* v = rig::replay_view()) {
        if (lighting)
          rig::project_lighting_tiles(immediate_eye_data[i].data() + tiles.offset, tiles.camera, v->pose, v->sx, v->sy,
                                     tiles.field);
        for (auto field : fields[i])
          rig::project(field.kind, rb[i].data() + field.offset, *v, field.depth_a, field.depth_b);
      }
      use[i] = true;
    }
  }
  for (int i = 0; i < nb; ++i) {
    const Bound& bd = bound[i];
    if (static const bool lab = lab_active(); lab && seen[i]) look_at_blur(ctx, st, fs.hash, *bd.sl->blur, bd.blurred, lb[i].data(), pbytes[i], halved[i]);
    if (!use[i]) {
      bd.b->Release();
      continue;
    }
    ID3D11Buffer* target = g_pool;
    if (imm) {
      target = imm_fx_buffer(st, bd.sl->slot, immediate_eye_data[i].data(), pbytes[i]);
      if (!target) {
        bd.b->Release();
        continue;
      }
      poff[i] = 0;
    }
    set_cb(ctx, st, bd.sl->slot, target, poff[i] / 16, pbytes[i] / 16);
    if (bd.sl->group == kGrRigOcclusion) fx->optical_occlusion = true;
    fx->s[fx->n++] = {st, bd.sl->slot, bd.b, bd.first, bd.num};  // keeps the reference until cam_effect_end
    st_fx_moved.fetch_add(1, std::memory_order_relaxed);
  }

}

void cam_effect_end(ID3D11DeviceContext* ctx, CamFx* fx) {
  for (int i = 0; i < fx->n; ++i) {
    auto& e = fx->s[i];
    set_cb(ctx, CamStage(e.st), e.slot, e.buf, e.first, e.num);
    e.buf->Release();
  }
  fx->n = 0;
}

bool cam_owns_immediate_occlusion(ID3D11DeviceContext* ctx, ID3D11Buffer* main, ID3D11Buffer* ssbc) {
  if (ctx != g_imm || !main || main != g_imm_cb[kCS][0]) return false;
  std::lock_guard lock(g_fx_cb_mutex);
  for (const FxCb& cb : g_fx_cb)
    if (cb.st == kCS && cb.slot == 5 && cb.buf == ssbc) return true;
  return false;
}

bool cam_read_eyes(ID3D11DeviceContext* ctx, ID3D11Buffer* buf, UINT offset, UINT bytes, void* left, void* right) {
  if (!buf || buf != g_pool) return false;
  CamCtx* cs = ctx_state(ctx);
  if (!cs) return false;
  std::lock_guard lock(cs->mutex);
  for (auto it = cs->chunks.rbegin(); it != cs->chunks.rend(); ++it) {
    const Chunk& ch = **it;
    if (offset < ch.base || offset + bytes > ch.base + ch.used) continue;
    memcpy(left, ch.eye[0].data() + (offset - ch.base), bytes);
    memcpy(right, ch.eye[1].data() + (offset - ch.base), bytes);
    return true;
  }
  return false;
}

void cam_before_execute(ID3D11DeviceContext* imm, ID3D11CommandList* cl, int eye) {
  if (!cl) return;
  IUnknown* u = nullptr;
  UINT size = sizeof(u);
  if (FAILED(cl->GetPrivateData(kCamGuid, &size, &u)) || !u) return;
  auto* h = static_cast<ClChunks*>(u);
  if (!eye) {
    for (const auto& [res, write] : h->uses) g_writes.look(res, [&](const LastWritten* last) { note_order(res, write, last); });
    g_writes.run(h->by, h->list);
  }
  for (auto& ch : h->chunks) upload_chunk(imm, *ch, eye);
  if (h->captured_sight_eye == eye) markers_note_aim_draw(eye);
  u->Release();
}

// The tour viewer draws its photo and then the entire caption panel with the same
// VS PassParams. Use the native film gate for the photo. Give the overlay one
// binocular shift, including its text shading and button legends. A matching
// guard band keeps the shading over the full viewport on the displaced side.
bool cam_begin_panel(ID3D11DeviceContext* ctx, bool menu, UINT* caption_offset) {
  if (menu) {
    menu_seen.store(true, std::memory_order_relaxed);
    cursor_note_flat_menu();
  }
  if (ctx == g_imm) return false;
  CamCtx* cs = ctx_state(ctx);
  if (!cs) return false;
  UINT photo_offset;
  {
    std::lock_guard lock(cs->mutex);
    if (!cs->marker_screen || cs->panel) return false;
    const F4* mono = cs->ui_camera;
    photo_offset = put_slot(cs, mono, mono, kPassParamsBytes);
    cs->panel = true;
    if (menu) {
      *caption_offset = photo_offset;
    } else {
      F4 eyes[2][kPassParamsBytes / sizeof(F4)];
      const float shift = std::min(0.012f, std::fabs(mono[kProj].x) * stereo_geometry().separation * 0.15f);
      for (int eye = 0; eye < 2; ++eye) {
        memcpy(eyes[eye], mono, kPassParamsBytes);
        F4* vp = eyes[eye] + kVNTP;
        // Odyssey clips the scrollable caption to a fixed vertical rectangle.
        // Its horizontal guard band must preserve the native line baselines.
        const int guard_rows = title::origins ? 2 : 1;
        for (int row = 0; row < guard_rows; ++row)
          for (int col = 0; col < 4; ++col) (&vp[row].x)[col] *= 1.0f + shift;
        add_row(vp[0], vp[3], eye == 0 ? shift : -shift);
      }
      *caption_offset = put_slot(cs, eyes[0], eyes[1], kPassParamsBytes);
    }
  }
  cam_bind_panel_plane(ctx, photo_offset);
  return true;
}

void cam_bind_panel_plane(ID3D11DeviceContext* ctx, UINT offset) {
  const UINT first = offset / 16, count = kPassParamsBytes / 16;
  auto set = reinterpret_cast<SetCb1>(original(ctx, vt::Context1_VSSetConstantBuffers1));
  set(static_cast<ID3D11DeviceContext1*>(ctx), kPassSlot, 1, &g_pool, &first, &count);
}

// Project the engine's target positions through this UI pass's scene camera.
struct MarkerTargets {
  UINT count, padding[3];
  F4 points[kMaxMarkerTargets];  // screen XY, reciprocal view distance, nominal vertical icon lift
  F4 drawn[kMaxMarkerTargets];   // with the head window, XY is the game's own view and this the drawn one
};

// The drawn view of a point at reciprocal distance k, in the game's own view. False behind its camera.
bool game_view(const MarkerView& v, float k, float* x, float* y) {
  const float d = 1 - v.move.z * k;
  if (d <= 0.02f) return false;
  *x = v.part.x * (*x - v.lens.z + v.lens.x * v.move.x * k) / d;
  *y = v.part.y * (*y - v.lens.w + v.lens.y * v.move.y * k) / d;
  return true;
}

// The head window of the pass being drawn; part.w stays 0 without one.
MarkerView head_marker(const CamCtx* cs) {
  MarkerView v{};
  HeadView head{};
  if (!title::origins || !stereo_head_view(cs->marker_pos, &head)) return v;
  const F4* p = cs->marker_proj;  // clip.w = -view z
  v.lens = {p[0].x, p[1].y, -p[0].z, -p[1].z};
  v.part = {head.w, head.h, 0, cs->marker_screen ? 2.f : 1.f};
  v.move = {head.right, head.up, head.back, 0};
  return v;
}

UINT put_targets(CamCtx* cs) {
  static thread_local MarkerTarget positions[kMaxMarkerSamples];
  size_t n = marker_targets_read(positions, kMaxMarkerSamples);
  MarkerTargets block{};
  const F4* vp = cs->marker_vp;
  const MarkerView head = head_marker(cs);
  float eye[3];
  {
    std::lock_guard lock(g_main_mutex);
    memcpy(eye, g_scene_camera.pos, sizeof(eye));
  }
  auto range = [&](const MarkerTarget& p) {
    return std::sqrt((p.x - eye[0]) * (p.x - eye[0]) + (p.y - eye[1]) * (p.y - eye[1]) +
                     (p.z - eye[2]) * (p.z - eye[2]));
  };
  if (n > kMaxMarkerTargets) {
    // Busy areas track more positions than the shader takes. Keep the nearest.
    std::nth_element(positions, positions + kMaxMarkerTargets, positions + n,
                     [&](const MarkerTarget& a, const MarkerTarget& b) { return range(a) < range(b); });
    n = kMaxMarkerTargets;
  }
  for (size_t i = 0; i < n; ++i) {
    const auto& p = positions[i];
    auto project = [&](int row) {
      const F4& r = vp[row];
      return r.x * p.x + r.y * p.y + r.z * p.z + r.w;
    };
    float w = project(3);
    if (w <= 0.05f) continue;
    float x = project(0) / w, y = project(1) / w;
    // Icons float above their targets: about 2 m in Origins and 2.2 m above
    // Odyssey's tour stations. Odyssey's allowance covers the banner's top edge.
    constexpr float kLift = title::origins ? 2.f : 3.f;
    const float raised_w = w + kLift * vp[3].z;
    float raised_y = raised_w > 0.05f ? (project(1) + kLift * vp[1].z) / raised_w : y;
    if (head.part.w > 0) {
      block.drawn[block.count] = {x, y, 0, 0};
      float raised_x = x;
      if (!game_view(head, 1 / w, &x, &y)) continue;
      if (raised_w <= 0.05f || !game_view(head, 1 / raised_w, &raised_x, &raised_y)) raised_y = y;
    }
    block.points[block.count++] = {x, y, 1 / w, raised_y - y};
  }
  return put_slot(cs, &block, &block, sizeof(block));
}

bool cam_bind_marker(ID3D11DeviceContext* ctx, MarkerRole role, MarkerGroup::Step* group, bool can_capture_aim, int* sight_eye) {
  if (ctx == g_imm) return false;
  CamCtx* cs = ctx_state(ctx);
  if (!cs) return false;
  UINT offset, target_offset;
  {
    std::lock_guard lock(cs->mutex);
    if (!cs->marker_view || cs->panel) return false;
    if constexpr (!title::origins) {
      // The game may bind the same camera again between a group's parts; only another one ends the group.
      if (cs->group_screen != cs->marker_screen || memcmp(cs->group_vp, cs->marker_vp, sizeof(cs->group_vp))) {
        cs->odyssey_group = {};
        cs->group_screen = cs->marker_screen;
        memcpy(cs->group_vp, cs->marker_vp, sizeof(cs->group_vp));
      }
      *group = cs->odyssey_group.next(role, cs->marker_screen);
      role = group->mode == OdysseyGroup::kReticle ? MarkerRole::Reticle : MarkerRole::Ordinary;
    } else if (cs->marker_screen) {
      *group = MarkerGroup::next_hud(role);
    } else {
      *group = cs->group.next(role == MarkerRole::Bracket ? MarkerRole::Icon : role);
    }
    if (group->skip) return false;
    if (cs->target_offset == UINT(-1)) cs->target_offset = put_targets(cs);
    target_offset = cs->target_offset;
    MarkerView eyes[] = {cs->marker[0], cs->marker[1]};
    if (!title::origins) eyes[0].scale.w = eyes[1].scale.w = group->mode;
    if (cs->marker_screen && role == MarkerRole::Reticle) {
      eyes[0].scale.w = eyes[1].scale.w = 2;
      if (title::origins && (eyes[0].scale.y == 0) != (eyes[1].scale.y == 0)) {
        *sight_eye = eyes[0].scale.y == 0 ? 0 : 1;
        eyes[1 - *sight_eye].scale.w = 3;
        if (can_capture_aim) cs->captured_sight_eye = *sight_eye;
      }
    }
    const MarkerView head = head_marker(cs);
    for (auto& eye : eyes) {
      eye.lens = head.lens, eye.part = head.part, eye.move = head.move;
      eye.part.z = role == MarkerRole::Reticle;
    }
    offset = put_slot(cs, &eyes[0], &eyes[1], sizeof(MarkerView));
  }
  Microsoft::WRL::ComPtr<ID3D11DeviceContext1> ctx1;
  if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&ctx1)))) return false;
  UINT first = target_offset / 16, count = ((sizeof(MarkerTargets) + 255) / 256) * 16;
  ctx1->GSSetConstantBuffers1(12, 1, &g_pool, &first, &count);
  first = offset / 16;
  count = 16;
  ctx1->GSSetConstantBuffers1(13, 1, &g_pool, &first, &count);
  return true;
}

bool cam_right_aim() { return aim_bias.load(std::memory_order_relaxed) < 0; }
MarkerCamera cam_marker_view() {
  std::lock_guard lock(g_main_mutex);
  return g_scene_camera;
}

void rig::observe_lighting_camera(bool enabled) {
  std::lock_guard lock(g_main_mutex);
  g_observe_light_source = enabled;
  g_light_source_valid = false;
}

bool rig::local_lights::game_camera(rig::LightingCamera& out) {
  std::lock_guard lock(g_main_mutex);
  if (!g_light_source_valid) return false;
  out=g_light_source_camera;
  return true;
}

bool cam_cursor_view(float* m00, float clip_to_view[4][4]) {
  std::lock_guard lock(g_main_mutex);
  if (!g_main_valid) return false;
  *m00 = g_main_m00;
  for (int r = 0; r < 4; ++r) memcpy(&clip_to_view[r][0], &g_main_c2v[r].x, 16);
  return true;
}

void cam_on_present(bool stereo_on) {
  rig::clouds::next_present();
  if (stereo_on && !g_pool && !g_pool_failed && g_dev) create_pool();  // only once stereo runs
  g_cam_on.store(stereo_on && g_pool && !g_pool_failed, std::memory_order_relaxed);
  marker_targets_frame(stereo_on && config().stereo_markers);
  menu_previous_frame.store(menu_seen.exchange(false) && stereo_on);
  bool zoom = zoom_seen.exchange(false);
  int bias = 0;
  if (title::origins && stereo_on && zoom && camera_at_player_head()) {
    g_aim_seen.store(GetTickCount64(), std::memory_order_relaxed);  // the Predator Bow's view through its sight
    const auto& eye = config().stereo_aim_eye;
    bias = eye == "left" ? 1 : eye == "right" ? -1 : 0;
  }
  if (aim_bias.exchange(bias) != bias)
    ACO_LOG("stereo: bow camera %s", bias > 0 ? "left" : bias < 0 ? "right" : "centred");
  static uint64_t frames = 0;
  if (!stereo_on) return;
  if (g_imm)
    if (CamCtx* cs = ctx_state(g_imm)) {
      std::lock_guard lock(cs->mutex);
      cs->last_main.valid = false;
      ++cs->writes.list;
    }
  if (++frames % 300 == 0 || frames == 60) {
    ACO_LOG("stereo: effect cameras/frame: draws %.1f, buffers moved %.1f (written on another context %.1f, there an older one of its own %.1f, with other contents %.1f), no data %.1f, fields not the main camera %.1f",
            st_fx_draws.exchange(0) / 300.0, st_fx_moved.exchange(0) / 300.0, st_fx_cross.exchange(0) / 300.0,
            st_fx_stale.exchange(0) / 300.0, st_fx_other.exchange(0) / 300.0,
            st_fx_nodata.exchange(0) / 300.0, st_fx_nomatch.exchange(0) / 300.0);
    ACO_LOG("stereo: camera binds/frame: PassParams main %.0f screen %.0f other %.0f, InstanceParams main %.0f other %.0f, no data %.0f; "
            "command-list uploads %.0f (%.2f MB), immediate-context writes %.0f; the context's own write not the newest %.2f, "
            "with other contents %.2f, only written on another context %.2f",
            st_pass_main.exchange(0) / 300.0, st_pass_screen.exchange(0) / 300.0, st_pass_other.exchange(0) / 300.0, st_inst_main.exchange(0) / 300.0,
            st_inst_other.exchange(0) / 300.0, st_nodata.exchange(0) / 300.0, st_uploads.exchange(0) / 300.0,
            st_upload_bytes.exchange(0) / 300.0 / 1048576.0, st_imm_writes.exchange(0) / 300.0,
            st_cam_stale.exchange(0) / 300.0, st_cam_other.exchange(0) / 300.0, st_cam_elsewhere.exchange(0) / 300.0);
    ACO_LOG("stereo: constants written outside the command list that reads them/frame: %.1f; read before its writer ran %.2f, another write ran after it %.2f",
            st_uses.exchange(0) / 300.0, st_use_early.exchange(0) / 300.0, st_use_late.exchange(0) / 300.0);
  }
}

} // namespace aco

#include "world/cinefill.h"

#include <windows.h>
#include <shlobj.h>
#include <d3d11.h>
#include <d3dcommon.h>
#include <dxgi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "core/config.h"
#include "core/d3d11_title.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/shaders.h"
#include "dlss/kernels.h"
#include "stereo/stereo.h"

namespace aco {
namespace {

// ---- Odyssey 1.5.6 (live, touch-dt r86 captures at 5120x1440; docs/PORTS.md, "Cinematics and the HUD
// on a wide or tall screen") ------------------------------------------------------------------------
// The bars: Draw(6) with VS 061479461c6e9549 (POSITION, COLOR, TEXCOORD -> SV_Position, TEXCOORD0,
// COLOR0 through InstanceParams.worldViewProj, an orthographic pixel-space matrix) and PS
// 3b474b8c430bdc76 (DirectDisplayConsts: a 4x4 texture x vertex colour x ConstColor + ConstColorAdd),
// three draws into the 2560x720 HDR scene before the temporal resolve and four into the back buffer
// after the UI composite. Dropping that PS's draws removed the bars and nothing else (r86).
// The geometry shader below takes that VS's output signature, so it is bound only after that VS.
constexpr uint64_t kBarsVs = 0x061479461c6e9549ULL;
constexpr float kWide = 16.0f / 9.0f;
constexpr float kAspectTol = 0.01f;  // a viewport within 1% of 16:9 has no bars

// Drops screen-space triangles (w = 1) lying wholly outside the centred box of half extents
// box.xy (NDC), with box.z of tolerance. Anything that reaches into the box passes unchanged.
constexpr char kGs[] = R"(
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 col : COLOR0; };
cbuffer C : register(b0) { float4 box; float4 opt; };  // opt.x: test the UI layer at t0
Texture2D<float4> ui : register(t0);  // the game's UI layer (premultiplied: alpha is its cover)
cbuffer D : register(b1) { float4 constColor; float4 constColorAdd; };  // the PS's DirectDisplayConsts (b8)
[maxvertexcount(3)]
void main(triangle V v[3], inout TriangleStream<V> s) {
  // A menu over the cinematic (the pause menu) dims the whole 16:9 box in the UI layer and nothing
  // outside it: then the bars stay. The shot's own UI (subtitles, choices) leaves the box's edges clear.
  bool menu = false;
  if (opt.x > 0) {
    uint w, h;
    ui.GetDimensions(w, h);
    float2 sz = float2(w, h), e0 = (1 - box.xy) * 0.5 * sz + 3, e1 = (1 + box.xy) * 0.5 * sz - 4;
    int covered = 0;
    [unroll] for (int k = 0; k < 3; ++k) {
      float f = 0.3 + 0.2 * k;
      float2 a = box.x < 1 ? float2(e0.x, f * sz.y) : float2(f * sz.x, e0.y);
      float2 b = box.x < 1 ? float2(e1.x, f * sz.y) : float2(f * sz.x, e1.y);
      covered += ui.Load(int3(a, 0)).a > 0.08 ? 1 : 0;
      covered += ui.Load(int3(b, 0)).a > 0.08 ? 1 : 0;
    }
    menu = covered >= 5;
  }
  bool flat2d = !menu;
  float2 lo = float2(1e9, 1e9), hi = float2(-1e9, -1e9);
  [unroll] for (int i = 0; i < 3; ++i) {
    flat2d = flat2d && abs(v[i].pos.w - 1.0) < 1e-3;
    float2 p = v[i].pos.xy / v[i].pos.w;
    lo = min(lo, p);
    hi = max(hi, p);
  }
  bool outside = hi.x <= -box.x + box.z || lo.x >= box.x - box.z || hi.y <= -box.y + box.z || lo.y >= box.y - box.z;
  // Empty triangles draw nothing: passed on, so they don't count as dropped bars (the game draws
  // its bars every frame, and they are empty outside cinematics).
  float alpha = 0;
  [unroll] for (int j = 0; j < 3; ++j) alpha = max(alpha, v[j].col.a * constColor.a + constColorAdd.a);
  bool empty = hi.x - lo.x < 1e-5 || hi.y - lo.y < 1e-5 || (box.w > 0 && alpha < 0.002);
  if (flat2d && outside && !empty) return;
  s.Append(v[0]);
  s.Append(v[1]);
  s.Append(v[2]);
}
)";

std::mutex g_mu;
ID3D11Device* g_dev = nullptr;
ID3D11GeometryShader* g_gs = nullptr;
bool g_tried = false;
struct BoxCb {
  int kx = 0, ky = 0;
  bool blend = false, ui = false;
  ID3D11Buffer* cb = nullptr;
};
std::vector<BoxCb> g_cbs;

// Pipeline statistics around each draw the shader is bound to: GSInvocations - GSPrimitives is the
// number of triangles dropped, i.e. bars the game drew (for the tap guard, which can't see black
// edges once the bars are gone).
constexpr int kQueries = 64;
struct Q {
  ID3D11Query* q = nullptr;
  bool busy = false;
};
Q g_q[kQueries];
int g_q_next = 0;

std::atomic<bool> g_on{false};
std::atomic<int> g_force{-1};   // lab: -1 auto, 0 off, 1 on
std::atomic<UINT> g_bb_w{0}, g_bb_h{0};
std::atomic<uint64_t> g_frame{0};
std::atomic<uint64_t> g_draws{0}, g_skipped_vs{0}, g_culled{0}, g_culled_frame{0};
std::atomic<uint64_t> g_ui_box_frame{0}, g_ui_box{0};
std::atomic<uint64_t> g_unknown_vs{0};
std::atomic<uint64_t> g_blended{0};  // draws that blend by source alpha
std::atomic<uint64_t> g_ui_tested{0};  // back-buffer draws tested against the UI layer
ID3D11ShaderResourceView* g_ui_srv = nullptr;  // the last UI composite's UI layer (g_mu)
const char* g_why = "not yet";

uint64_t g_last_dropped_frame = 0;  // present thread

void release_all() {
  for (auto& c : g_cbs)
    if (c.cb) c.cb->Release();
  g_cbs.clear();
  if (g_gs) g_gs->Release(), g_gs = nullptr;
  if (g_ui_srv) g_ui_srv->Release(), g_ui_srv = nullptr;
  for (auto& q : g_q)
    if (q.q) q.q->Release(), q = Q{};
}

// g_mu held.
bool ensure(ID3D11Device* dev) {
  if (g_dev == dev && g_gs) return true;
  if (g_dev == dev && g_tried) return false;
  release_all();
  g_dev = dev;
  g_tried = true;
  if (ID3DBlob* b = kernels::compile_code(kGs, sizeof(kGs) - 1, "aegis_cinefill_gs.hlsl", "gs_5_0")) {
    if (FAILED(dev->CreateGeometryShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_gs))) g_gs = nullptr;
    b->Release();
  }
  D3D11_QUERY_DESC qd{D3D11_QUERY_PIPELINE_STATISTICS, 0};
  for (auto& q : g_q)
    if (FAILED(dev->CreateQuery(&qd, &q.q))) q.q = nullptr;
  ACO_LOG("cinefill: bar culling %s", g_gs ? "ready" : "failed (the game's bars stay)");
  return g_gs != nullptr;
}

// g_mu held.
// box.w: the draw blends with its alpha, so an alpha of 0 draws nothing. opt.x: test the UI layer.
ID3D11Buffer* box_cb(float bx, float by, bool blend, bool ui) {
  const int kx = int(std::lround(bx * 4096)), ky = int(std::lround(by * 4096));
  for (auto& c : g_cbs)
    if (c.kx == kx && c.ky == ky && c.blend == blend && c.ui == ui) return c.cb;
  if (g_cbs.size() >= 16) {
    for (auto& c : g_cbs)
      if (c.cb) c.cb->Release();
    g_cbs.clear();
  }
  const float data[8] = {bx, by, 0.004f, blend ? 1.0f : 0.0f, ui ? 1.0f : 0.0f, 0, 0, 0};  // tolerance: ~5 px of 2560
  D3D11_BUFFER_DESC bd{};
  bd.ByteWidth = sizeof(data);
  bd.Usage = D3D11_USAGE_IMMUTABLE;
  bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  D3D11_SUBRESOURCE_DATA sd{data, 0, 0};
  BoxCb c{kx, ky, blend, ui, nullptr};
  if (FAILED(g_dev->CreateBuffer(&bd, &sd, &c.cb))) return nullptr;
  g_cbs.push_back(c);
  return c.cb;
}

// Wanted for a window of this aspect (width / height)?
bool wanted(float aspect) {
  const Config& cfg = config();
  if (!(aspect > 0.05f) || std::fabs(aspect / kWide - 1.0f) < kAspectTol) return false;
  // Portrait: [touch] dialog_portrait (world/dialog_pan.h) owns cinematics there. With the vertical
  // field of view kept, the render under a portrait window's bars is a full-height slice of the shot,
  // which dialog_portrait=pan already shows, framed and with a drag to pan.
  if (aspect < 1.0f) return false;
  return cfg.display_cinematic_bars == "fill";
}

void poll_queries(ID3D11DeviceContext* imm) {
  std::lock_guard lk(g_mu);
  for (auto& q : g_q) {
    if (!q.busy || !q.q) continue;
    D3D11_QUERY_DATA_PIPELINE_STATISTICS st{};
    const HRESULT hr = imm->GetData(q.q, &st, sizeof(st), D3D11_ASYNC_GETDATA_DONOTFLUSH);
    if (hr == S_FALSE) continue;
    q.busy = false;
    if (hr == S_OK && st.GSInvocations > st.GSPrimitives) {
      g_culled.fetch_add(st.GSInvocations - st.GSPrimitives, std::memory_order_relaxed);
      g_last_dropped_frame = g_frame.load(std::memory_order_relaxed);
    }
  }
  g_culled_frame.store(g_last_dropped_frame, std::memory_order_relaxed);
}

// ---- [display] ui_area: the game's own WideAspectStretchedHUDMode -----------------------------------
// Live (touch-dt r87, 5120x1440): with ACOdyssey.ini [Options] WideAspectStretchedHUDMode=0 the
// world's HUD (compass, tour panel, prompts) is laid out in the centred 16:9 box, and world-anchored
// icons stay on their objects in the sides; 1 (the game's default) spreads the HUD to the window's
// edges. The Options page has no row for it, and writing 1 into each unknown byte of GameSetting's
// [Options] flags (+0x388..+0x3a7) at runtime moved nothing, so Aegis sets the key in the file at
// DLL attach, before the game reads its ini (the game's later writes of its ini keep the value it read).
int g_ui_ini_before = -2, g_ui_ini_after = -2;  // -1: no key; -2: not read
const char* g_ui_why = "not tried";

void ui_area_to_ini() {
  const std::string v = config().display_ui_area;
  const int want = v == "16:9" ? 0 : v == "full" ? 1 : -1;
  if (want < 0) {
    g_ui_why = "ui_area=game: the ini is left alone";
    return;
  }
  wchar_t* docs = nullptr;
  if (FAILED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) {
    g_ui_why = "no Documents folder";
    return;
  }
  const std::wstring path = std::wstring(docs) + title::game_ini;
  CoTaskMemFree(docs);
  std::string t;
  if (FILE* f = _wfopen(path.c_str(), L"rb")) {
    char b[4096];
    size_t n;
    while ((n = fread(b, 1, sizeof(b), f)) > 0) t.append(b, n);
    fclose(f);
  } else {
    g_ui_why = "no game ini yet (the game writes its defaults on its first run)";
    return;
  }
  const std::string key = "WideAspectStretchedHUDMode=";
  const std::string eol = t.find("\r\n") != std::string::npos ? "\r\n" : "\n";
  // The key's line, if any, and where [Options] starts.
  size_t at = std::string::npos, opts = std::string::npos;
  for (size_t i = 0; i < t.size();) {
    size_t e = t.find('\n', i);
    if (e == std::string::npos) e = t.size();
    if (t.compare(i, key.size(), key) == 0) at = i;
    if (t.compare(i, 9, "[Options]") == 0) opts = std::min(e + 1, t.size());
    i = e + 1;
  }
  std::string out;
  if (at != std::string::npos) {
    size_t e = t.find_first_of("\r\n", at);
    if (e == std::string::npos) e = t.size();
    g_ui_ini_before = atoi(t.substr(at + key.size(), e - at - key.size()).c_str());
    if (g_ui_ini_before == want) {
      g_ui_ini_after = want;
      g_ui_why = "the ini already says so";
      return;
    }
    out = t.substr(0, at) + key + std::to_string(want) + t.substr(e);
  } else {
    g_ui_ini_before = -1;
    const std::string line = key + std::to_string(want) + eol;
    if (opts == std::string::npos) out = t + (t.empty() || t.back() == '\n' ? "" : eol) + "[Options]" + eol + line;
    else out = t.substr(0, opts) + line + t.substr(opts);
  }
  const std::wstring tmp = path + L".aegis-tmp";
  bool ok = false;
  if (FILE* f = _wfopen(tmp.c_str(), L"wb")) {
    ok = fwrite(out.data(), 1, out.size(), f) == out.size();
    ok = fclose(f) == 0 && ok;
  }
  ok = ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
  if (!ok) DeleteFileW(tmp.c_str());
  g_ui_ini_after = ok ? want : g_ui_ini_before;
  g_ui_why = ok ? "written" : "write failed";
  ACO_LOG("cinefill: ui_area=%s: the game's ini WideAspectStretchedHUDMode %d -> %d (%s)", v.c_str(), g_ui_ini_before,
          want, ok ? "written" : "FAILED");
}

std::string status_json() {
  const Config& cfg = config();
  const UINT w = g_bb_w.load(), h = g_bb_h.load();
  const uint64_t f = g_frame.load();
  char b[1024];
  snprintf(b, sizeof(b),
           "{\"on\":%d,\"force\":%d,\"why\":\"%s\",\"cinematic_bars\":\"%s\",\"frame\":[%u,%u],"
           "\"aspect\":%.4f,\"gs\":%d,\"draws\":%llu,\"blended\":%llu,\"ui_tested\":%llu,\"wrong_vs\":%llu,\"culled_triangles\":%llu,"
           "\"frames_since_culled\":%lld,\"ui_box_draws\":%llu,\"frames_since_ui_box\":%lld,\"bars_recent\":%d,"
           "\"ui_area\":\"%s\",\"ui_ini\":[%d,%d],\"ui_why\":\"%s\"}",
           g_on.load(), g_force.load(), g_why, cfg.display_cinematic_bars.c_str(), w, h,
           h ? double(w) / h : 0.0, g_gs != nullptr, (unsigned long long)g_draws.load(), (unsigned long long)g_blended.load(), (unsigned long long)g_ui_tested.load(),
           (unsigned long long)g_skipped_vs.load(), (unsigned long long)g_culled.load(),
           g_culled_frame.load() ? (long long)(f - g_culled_frame.load()) : -1LL, (unsigned long long)g_ui_box.load(),
           g_ui_box_frame.load() ? (long long)(f - g_ui_box_frame.load()) : -1LL, cinefill_bars_recent(),
           cfg.display_ui_area.c_str(), g_ui_ini_before, g_ui_ini_after, g_ui_why);
  return b;
}

}  // namespace

void cinefill_init() {
  ui_area_to_ini();
  if (!lab_active()) return;
  // cinefill [on|off|auto]: force the bars' removal on or off (any window shape but 16:9), or follow
  // the ini; reports the state and counters.
  lab_verb("cinefill", [](const std::vector<std::string>& a, bool& ok) -> std::string {
    if (!a.empty()) {
      if (a[0] == "on") g_force.store(1);
      else if (a[0] == "off") g_force.store(0);
      else if (a[0] == "auto") g_force.store(-1);
      else return lab_error(ok, "cinefill [on|off|auto]");
    }
    return status_json();
  });
}

void cinefill_on_present(IDXGISwapChain* sc) {
  const uint64_t frame = g_frame.fetch_add(1, std::memory_order_relaxed) + 1;
  DXGI_SWAP_CHAIN_DESC d{};
  if (sc && SUCCEEDED(sc->GetDesc(&d))) {
    g_bb_w.store(d.BufferDesc.Width, std::memory_order_relaxed);
    g_bb_h.store(d.BufferDesc.Height, std::memory_order_relaxed);
  }
  const UINT w = d.BufferDesc.Width, h = d.BufferDesc.Height;
  const float aspect = h ? float(w) / float(h) : 0.0f;
  const int force = g_force.load(std::memory_order_relaxed);
  bool on;
  if (stereo_active()) on = false, g_why = "stereo";
  else if (force == 0) on = false, g_why = "lab: off";
  else if (!(aspect > 0.05f) || std::fabs(aspect / kWide - 1.0f) < kAspectTol) on = false, g_why = "16:9";
  else if (force == 1) on = true, g_why = "lab: on";
  else on = wanted(aspect), g_why = on ? "ini" : "ini: game";
  if (on != g_on.load(std::memory_order_relaxed))
    ACO_LOG("cinefill: %s (%ux%u, %s)", on ? "the game's cinematic bars are removed" : "the game's bars stay", w, h, g_why);
  g_on.store(on, std::memory_order_relaxed);
  if (sc && (frame & 3) == 0) {
    ID3D11Device* dev = nullptr;
    if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) && dev) {
      ID3D11DeviceContext* imm = nullptr;
      dev->GetImmediateContext(&imm);
      if (imm) poll_queries(imm), imm->Release();
      dev->Release();
    }
  }
}

bool cinefill_draw_begin(ID3D11DeviceContext* ctx, CinefillSave* save) {
  if (!g_on.load(std::memory_order_relaxed)) return false;
  D3D11_PRIMITIVE_TOPOLOGY topo;
  ctx->IAGetPrimitiveTopology(&topo);
  if (topo != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST) return false;
  ID3D11VertexShader* vs = nullptr;
  ctx->VSGetShader(&vs, nullptr, nullptr);
  const uint64_t vh = shader_hash(vs);
  if (vs) vs->Release();
  if (vh != kBarsVs) {
    if (g_unknown_vs.exchange(vh) != vh) ACO_LOG("cinefill: a DirectDisplay draw with VS %016llx is left alone", (unsigned long long)vh);
    g_skipped_vs.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  D3D11_VIEWPORT vp{};
  UINT n = 1;
  ctx->RSGetViewports(&n, &vp);
  if (!n || vp.Width < 16 || vp.Height < 16) return false;
  const float aspect = vp.Width / vp.Height;
  if (std::fabs(aspect / kWide - 1.0f) < kAspectTol) return false;
  const float bx = aspect > kWide ? kWide / aspect : 1.0f, by = aspect < kWide ? aspect / kWide : 1.0f;
  // Does the draw blend by its source alpha? Then an alpha of 0 is an empty quad (the game's bars
  // outside cinematics). Opaque, they draw their colour whatever their alpha.
  bool blend = false;
  {
    ID3D11BlendState* bs = nullptr;
    FLOAT factor[4];
    UINT mask = 0;
    ctx->OMGetBlendState(&bs, factor, &mask);
    if (bs) {
      D3D11_BLEND_DESC bd;
      bs->GetDesc(&bd);
      const D3D11_RENDER_TARGET_BLEND_DESC& rt = bd.RenderTarget[0];
      blend = rt.BlendEnable && rt.SrcBlend == D3D11_BLEND_SRC_ALPHA;
      bs->Release();
    }
  }
  ID3D11Buffer* cb = nullptr;
  ID3D11Query* q = nullptr;
  ID3D11ShaderResourceView* srv = nullptr;
  {
    std::lock_guard lk(g_mu);
    ID3D11Device* dev = nullptr;
    ctx->GetDevice(&dev);
    const bool ok = dev && ensure(dev);
    if (dev) dev->Release();
    // The back buffer's bars come after the UI composite: test this frame's UI layer.
    if (ok && g_ui_srv && UINT(vp.Width + 0.5f) == g_bb_w.load(std::memory_order_relaxed) &&
        UINT(vp.Height + 0.5f) == g_bb_h.load(std::memory_order_relaxed))
      srv = g_ui_srv, srv->AddRef();
    if (!ok || !(cb = box_cb(bx, by, blend, srv != nullptr))) {
      if (srv) srv->Release();
      return false;
    }
    g_ui_tested.fetch_add(srv != nullptr, std::memory_order_relaxed);
    g_blended.fetch_add(blend, std::memory_order_relaxed);
    for (int i = 0; i < kQueries; ++i) {
      Q& e = g_q[(g_q_next + i) % kQueries];
      if (e.q && !e.busy) {
        e.busy = true;
        q = e.q;
        g_q_next = (g_q_next + i + 1) % kQueries;
        break;
      }
    }
  }
  save->n_inst = 8;
  ctx->GSGetShader(&save->gs, save->inst, &save->n_inst);
  ctx->GSGetConstantBuffers(0, 2, save->cb);
  ID3D11Buffer* bind[2] = {cb, nullptr};
  ctx->PSGetConstantBuffers(8, 1, &bind[1]);  // DirectDisplayConsts: the quads' colour, for the alpha test
  ctx->GSSetShader(g_gs, nullptr, 0);
  ctx->GSSetConstantBuffers(0, 2, bind);
  if (bind[1]) bind[1]->Release();
  ctx->GSGetShaderResources(0, 1, &save->srv);
  ctx->GSSetShaderResources(0, 1, &srv);
  if (srv) srv->Release();
  if (q) ctx->Begin(q);
  save->query = q;
  g_draws.fetch_add(1, std::memory_order_relaxed);
  return true;
}

void cinefill_draw_end(ID3D11DeviceContext* ctx, CinefillSave* save) {
  if (save->query) ctx->End(save->query);
  ctx->GSSetShader(save->gs, save->n_inst ? save->inst : nullptr, save->n_inst);
  ctx->GSSetConstantBuffers(0, 2, save->cb);
  ctx->GSSetShaderResources(0, 1, &save->srv);
  if (save->srv) save->srv->Release();
  if (save->gs) save->gs->Release();
  for (UINT i = 0; i < save->n_inst && i < 8; ++i)
    if (save->inst[i]) save->inst[i]->Release();
  for (ID3D11Buffer* b : save->cb)
    if (b) b->Release();
  *save = CinefillSave{};
}

void cinefill_note_composite(ID3D11DeviceContext* ctx) {
  if (!g_on.load(std::memory_order_relaxed)) return;
  ID3D11ShaderResourceView* v = nullptr;
  ctx->PSGetShaderResources(85, 1, &v);  // the UI layer (live, r86: t85 of the composite)
  std::lock_guard lk(g_mu);
  if (g_ui_srv) g_ui_srv->Release();
  g_ui_srv = v;
}

void cinefill_note_ui(ID3D11DeviceContext* ctx) {
  const UINT W = g_bb_w.load(std::memory_order_relaxed), H = g_bb_h.load(std::memory_order_relaxed);
  if (!W || !H) return;
  D3D11_VIEWPORT vp{};
  UINT n = 1;
  ctx->RSGetViewports(&n, &vp);
  if (!n || vp.Height < 16) return;
  const bool smaller = vp.Width < float(W) - 2 || vp.Height < float(H) - 2;
  const bool box = std::fabs(vp.Width / vp.Height / kWide - 1.0f) < kAspectTol;
  const bool centred = std::fabs(vp.TopLeftX + vp.Width * 0.5f - W * 0.5f) < 2 && std::fabs(vp.TopLeftY + vp.Height * 0.5f - H * 0.5f) < 2;
  if (smaller && box && centred) {
    g_ui_box.fetch_add(1, std::memory_order_relaxed);
    g_ui_box_frame.store(g_frame.load(std::memory_order_relaxed), std::memory_order_relaxed);
  }
}

bool cinefill_bars_recent() {
  const uint64_t f = g_frame.load(std::memory_order_relaxed), c = g_culled_frame.load(std::memory_order_relaxed);
  return c && f - c <= 8;  // the queries come back a few frames late
}

}  // namespace aco

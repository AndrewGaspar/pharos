#include "world/world.h"
#include "rig/capture.h"

#include <windows.h>
#include <d3d11_1.h>
#include <wrl/client.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "core/cbshadow.h"
#include "core/hook.h"
#include "core/vtidx.h"
#include "core/config.h"
#include "core/log.h"
#include "core/shaders.h"
#include "world/lodpatch.h"
#include "world/visibility_query.h"

namespace aco {

namespace {

// MiscCullingConsts layout (from the shaders' reflection data).
constexpr UINT kSlot = 8;
constexpr UINT kSize = 620;
constexpr UINT kCullingFlags = 556, kVPosToUV = 592;
constexpr UINT kMinTriangleArea = 552, kFOVDistanceFactor = 564, kLODDistanceBias = 568, kLODDistanceScale = 572;
constexpr UINT kOwnBytes = 640;  // our copy: kSize rounded up to 16

std::mutex g_mutex;
std::unordered_map<ID3D11DeviceContext*, ID3D11Buffer*> g_own;  // one dynamic CB per context
std::atomic<uint32_t> g_patched{0}, g_unshadowed{0}, g_dispatches{0};
std::atomic<float> g_seen_scale{0}, g_seen_bias{0}, g_seen_fov{0}, g_seen_tri{0};

// Diagnostics: dispatches per culling shader (hash), last CullingFlags / VPosToUV seen per shader.
struct PerShader {
  uint32_t dispatches = 0, skipped = 0, flags = 0;
  float vpos[4] = {};
};
std::mutex g_stats_mutex;
std::unordered_map<uint64_t, PerShader> g_stats;


using Microsoft::WRL::ComPtr;
constexpr GUID kVisibleQueryShader = {0xb3eea4b6, 0xa8bc, 0x4ddf, {0xb6,0xed,0xba,0x0c,0xc9,0x42,0x85,0x58}};
constexpr GUID kFullClusterShader = {0x02377842, 0xeb32, 0x4a71, {0x95,0xa1,0x74,0x76,0xd0,0x5f,0xb8,0x2b}};
constexpr GUID kTerrainShader = {0x261e531f, 0x5763, 0x4492, {0x9d,0xc7,0x6c,0x43,0x7a,0x39,0x96,0x2e}};
std::atomic<unsigned> g_visible_queries{0};
struct ClusterCounts { std::atomic<unsigned> eligible{0}, applied{0}; };
ClusterCounts g_cluster_counts[2];
std::atomic<unsigned> g_terrain_applied{0}, g_terrain_unbound{0}, g_terrain_unshadowed{0}, g_terrain_capacity{0}, g_terrain_shader_failed{0};
std::atomic<unsigned> g_terrain_stages{0}, g_cluster_stages[2]{};

// A short capture can start and finish before the periodic Present report.
// Identify the first successful source and replay dispatch in its own log.
void note_stage(std::atomic<unsigned>& seen, const char* pass) {
  const unsigned stage = rig::replay_view() ? 2 : 1;
  if (!(seen.load(std::memory_order_relaxed) & stage) && !(seen.fetch_or(stage, std::memory_order_relaxed) & stage))
    ACO_LOG("rig: %s applied on %s dispatch", pass, stage == 2 ? "optical replay" : "source");
}

bool scene_query_hzb(ID3D11DeviceContext* ctx) {
  ComPtr<ID3D11ShaderResourceView> view;
  ctx->CSGetShaderResources(99, 1, &view);
  if (!view) return false;
  ComPtr<ID3D11Resource> resource;
  ComPtr<ID3D11Texture2D> texture;
  view->GetResource(&resource);
  if (FAILED(resource.As(&texture))) return false;
  D3D11_TEXTURE2D_DESC d{};
  texture->GetDesc(&d);
  // r42: t99 is a mipmapped R32 scene pyramid with RTV/SRV/UAV access.
  // The cascaded-shadow pyramid (SRV/UAV) and dummy (SRV) have different bindings.
  return d.Format == DXGI_FORMAT_R32_FLOAT && d.ArraySize == 1 && d.SampleDesc.Count == 1 && d.MipLevels > 1 &&
         d.BindFlags == (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
}

using BuildVariant = bool (*)(const std::vector<uint8_t>&, std::vector<uint8_t>&);
ComPtr<ID3D11ComputeShader> cached_variant(ID3D11ComputeShader* game, const GUID& key, BuildVariant build) {
  ComPtr<ID3D11ComputeShader> shader;
  UINT bytes = sizeof(ID3D11ComputeShader*);
  if (SUCCEEDED(game->GetPrivateData(key, &bytes, shader.GetAddressOf()))) return shader;
  const auto* info = shader_info(game);
  std::vector<uint8_t> code;
  if (!info || !build(info->bytecode, code)) return {};
  ComPtr<ID3D11Device> device;
  game->GetDevice(&device);
  if (FAILED(device->CreateComputeShader(code.data(), code.size(), nullptr, &shader))) return {};
  game->SetPrivateDataInterface(key, shader.Get());
  return shader;
}

void issue_variant(ID3D11DeviceContext* ctx, ID3D11ComputeShader* game, ID3D11ComputeShader* variant,
                   const std::function<void()>& dispatch) {
  if (!variant) {
    dispatch();
    return;
  }
  // The recorder already captured the game's dispatch; don't record these
  // transient binds as extra application commands after it.
  using SetCS = void STDMETHODCALLTYPE(ID3D11DeviceContext*, ID3D11ComputeShader*, ID3D11ClassInstance* const*, UINT);
  auto bind = orig<SetCS>(ctx, vt::Context_CSSetShader);
  bind(ctx, variant, nullptr, 0);
  dispatch();
  bind(ctx, game, nullptr, 0);
}

void issue_hzb_query(ID3D11DeviceContext* ctx, ID3D11ComputeShader* game, const std::function<void()>& dispatch) {
  ComPtr<ID3D11ComputeShader> variant;
  if (rig::visibility_probe() && scene_query_hzb(ctx)) variant = cached_variant(game, kVisibleQueryShader, build_visible_hzb_query);
  issue_variant(ctx, game, variant.Get(), dispatch);
  if (!variant) return;
  g_visible_queries.fetch_add(1, std::memory_order_relaxed);
  static std::once_flag first;
  std::call_once(first, [] { ACO_LOG("rig: forcing CPU-readback scene HZB query results visible (68e7cc98aeb34779)"); });
}

UINT terrain_view_elements(ID3D11UnorderedAccessView* view, DXGI_FORMAT format, UINT bind, UINT misc, UINT element_bytes) {
  if (!view) return 0;
  D3D11_UNORDERED_ACCESS_VIEW_DESC vd{};
  view->GetDesc(&vd);
  if (vd.ViewDimension != D3D11_UAV_DIMENSION_BUFFER || vd.Format != format ||
      vd.Buffer.FirstElement || vd.Buffer.Flags) return 0;
  ComPtr<ID3D11Resource> resource;
  ComPtr<ID3D11Buffer> buffer;
  view->GetResource(&resource);
  if (FAILED(resource.As(&buffer))) return 0;
  D3D11_BUFFER_DESC d{};
  buffer->GetDesc(&d);
  if (d.BindFlags != bind || d.MiscFlags != misc || d.StructureByteStride ||
      vd.Buffer.NumElements > d.ByteWidth / element_bytes) return 0;
  return vd.Buffer.NumElements;
}

ComPtr<ID3D11ComputeShader> terrain_variant(ID3D11DeviceContext* ctx, ID3D11ComputeShader* game, UINT tiles) {
  ComPtr<ID3D11DeviceContext1> c1;
  ComPtr<ID3D11Buffer> cb;
  UINT first = 0, num = 0;
  if (SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&c1)))) c1->CSGetConstantBuffers1(5, 1, &cb, &first, &num);
  ComPtr<ID3D11UnorderedAccessView> index_view, args_view;
  ctx->CSGetUnorderedAccessViews(0, 1, &index_view);
  ctx->CSGetUnorderedAccessViews(1, 1, &args_view);
  UINT indices = terrain_view_elements(index_view.Get(), DXGI_FORMAT_R16_UINT,
      D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_INDEX_BUFFER, 0, 2);
  UINT args = terrain_view_elements(args_view.Get(), DXGI_FORMAT_R32_UINT,
      D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, 4);
  uint32_t params[165]; // b5 through NumberPrimitives[5], offset 656 inclusive
  if (!cb || num * uint64_t(16) < sizeof(params) || !indices || !args) {
    g_terrain_unbound.fetch_add(1, std::memory_order_relaxed);
    return {};
  }
  D3D11_BUFFER_DESC d{};
  cb->GetDesc(&d);
  // The tile table is a common allocation size (2 KiB in r42). Track this
  // particular resource so the experiment does not copy every CB of that size.
  cbshadow_watch(cb.Get());
  if (first * uint64_t(16) + sizeof(params) > d.ByteWidth || !cbshadow_read(ctx, cb.Get(), first * 16, sizeof(params), params)) {
    g_terrain_unshadowed.fetch_add(1, std::memory_order_relaxed);
    return {};
  }
  if (!terrain_ranges_fit(params, tiles, indices, args)) {
    g_terrain_capacity.fetch_add(1, std::memory_order_relaxed);
    return {};
  }
  auto variant = cached_variant(game, kTerrainShader, build_terrain_visibility);
  (variant ? g_terrain_applied : g_terrain_shader_failed).fetch_add(1, std::memory_order_relaxed);
  return variant;
}

bool skip_hash(const std::string& list, uint64_t hash) {
  if (list.empty() || !hash) return false;
  std::string h = hex64(hash);
  size_t pos = 0;
  while (pos <= list.size()) {
    size_t end = list.find(',', pos);
    if (end == std::string::npos) end = list.size();
    std::string item = list.substr(pos, end - pos);
    if (!item.empty() && h.compare(0, item.size(), item) == 0) return true;
    pos = end + 1;
  }
  return false;
}

ID3D11Buffer* own_buffer(ID3D11DeviceContext* ctx) {
  std::lock_guard lock(g_mutex);
  auto it = g_own.find(ctx);
  if (it != g_own.end()) return it->second;
  ID3D11Device* dev = nullptr;
  ctx->GetDevice(&dev);
  D3D11_BUFFER_DESC d{};
  d.ByteWidth = kOwnBytes;
  d.Usage = D3D11_USAGE_DYNAMIC;
  d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  ID3D11Buffer* b = nullptr;
  if (dev) dev->CreateBuffer(&d, nullptr, &b);
  if (dev) dev->Release();
  g_own[ctx] = b;
  return b;
}

// mode=far: per (game shader, k) a patched copy that scales only the far end of every LOD range.
std::mutex g_variant_mutex;
std::unordered_map<ID3D11ComputeShader*, std::pair<uint32_t, ID3D11ComputeShader*>> g_variants;  // k bits, variant
std::unordered_map<ID3D11ComputeShader*, bool> g_unpatchable;
std::vector<ID3D11ComputeShader*> g_retired;

ID3D11ComputeShader* far_variant(ID3D11DeviceContext* ctx, ID3D11ComputeShader* cs, float k) {
  uint32_t kb;
  memcpy(&kb, &k, 4);
  std::lock_guard lock(g_variant_mutex);
  if (g_unpatchable.count(cs)) return nullptr;
  auto it = g_variants.find(cs);
  if (it != g_variants.end() && it->second.first == kb) return it->second.second;
  const ShaderInfo* info = shader_info(cs);
  std::vector<uint8_t> out;
  std::string why;
  if (!info || !lod_patch_far(info->bytecode, k, out, &why)) {
    ACO_LOG("world: culling shader %s not patched (%s)", info ? hex64(info->hash).c_str() : "?",
            info ? why.c_str() : "unknown shader");
    g_unpatchable[cs] = true;
    return nullptr;
  }
  ID3D11Device* dev = nullptr;
  ctx->GetDevice(&dev);
  ID3D11ComputeShader* v = nullptr;
  HRESULT hr = dev ? dev->CreateComputeShader(out.data(), out.size(), nullptr, &v) : E_FAIL;
  if (dev) dev->Release();
  if (FAILED(hr) || !v) {
    ACO_LOG("world: CreateComputeShader for the patched %s failed (0x%08lx)", hex64(info->hash).c_str(), hr);
    g_unpatchable[cs] = true;
    return nullptr;
  }
  if (it != g_variants.end()) {
    // The previous k's variant is kept alive: command lists recorded with it may not have run yet.
    g_retired.push_back(it->second.second);
    it->second = {kb, v};
  } else {
    g_variants[cs] = {kb, v};
  }
  if (const ShaderInfo* vi = shader_info(v)) {
    std::wstring dir = out_dir() + L"\\lodpatch";
    CreateDirectoryW(dir.c_str(), nullptr);
    shader_dump(*vi, dir);
  }
  ACO_LOG("world: culling shader %s: far-range variant for lod_distance=%g", hex64(info->hash).c_str(), k);
  return v;
}

float f_at(const uint8_t* p, UINT off) {
  float v;
  memcpy(&v, p + off, 4);
  return v;
}
void f_set(uint8_t* p, UINT off, float v) { memcpy(p + off, &v, 4); }

} // namespace

void world_on_culling_dispatch(ID3D11DeviceContext* ctx, const std::function<void()>& dispatch, unsigned terrain_tiles) {
  ID3D11ComputeShader* cs = nullptr;
  ctx->CSGetShader(&cs, nullptr, nullptr);
  uint64_t hash = cs ? shader_hash(cs) : 0;
  if (hash == kHzbQueryHash) {
    issue_hzb_query(ctx, cs, dispatch);
    cs->Release();
    return;
  }
  if (hash == kTerrainClassifierHash) {
    ComPtr<ID3D11ComputeShader> variant;
    if (rig::terrain_visibility_probe()) variant = terrain_variant(ctx, cs, terrain_tiles);
    else g_terrain_stages.store(0, std::memory_order_relaxed);
    issue_variant(ctx, cs, variant.Get(), dispatch);
    if (variant) note_stage(g_terrain_stages, "terrain classifier a6f72cdac5815f4b");
    cs->Release();
    return;
  }
  const Config& cfg = config();
  g_dispatches.fetch_add(1, std::memory_order_relaxed);
  bool active = cfg.world_lod_distance != 1.0f && cfg.world_lod_distance > 0.0f;
  // far: patched shaders extend only the far end of LOD ranges (k > 1). k < 1 (shorter draw distance)
  // keeps the old behaviour: every range scaled through the cbuffer.
  bool far_mode = cfg.world_lod_mode != "all" && cfg.world_lod_distance > 1.0f;
  bool skip = skip_hash(cfg.world_lod_skip, hash);
  if (skip) active = false;

  ID3D11DeviceContext1* c1 = nullptr;
  ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&c1));
  ID3D11Buffer* cb = nullptr;
  UINT first = 0, num = 0;
  if (c1) c1->CSGetConstantBuffers1(kSlot, 1, &cb, &first, &num);
  if (!cb) {
    if (c1) c1->Release();
    if (cs) cs->Release();
    dispatch();
    return;
  }
  D3D11_BUFFER_DESC bd{};
  cb->GetDesc(&bd);
  cbshadow_watch_size(bd.ByteWidth);  // shadowed from the next upload on
  uint8_t data[kOwnBytes] = {};
  bool have = cbshadow_read(ctx, cb, first * 16, kSize, data);
  if (have) {
    g_seen_scale.store(f_at(data, kLODDistanceScale), std::memory_order_relaxed);
    g_seen_bias.store(f_at(data, kLODDistanceBias), std::memory_order_relaxed);
    g_seen_fov.store(f_at(data, kFOVDistanceFactor), std::memory_order_relaxed);
    g_seen_tri.store(f_at(data, kMinTriangleArea), std::memory_order_relaxed);
    std::lock_guard lock(g_stats_mutex);
    PerShader& ps = g_stats[hash];
    ps.dispatches++;
    if (skip) ps.skipped++;
    memcpy(&ps.flags, data + kCullingFlags, 4);
    memcpy(ps.vpos, data + kVPosToUV, 16);
  } else {
    g_unshadowed.fetch_add(1, std::memory_order_relaxed);
  }
  // The display camera's visibility and hierarchical depth buffer cannot cull
  // the other directions of a sensor rig. Leave square shadow-map jobs alone.
  bool rig_views = rig::armed() && have && f_at(data, kVPosToUV + 8) != f_at(data, kVPosToUV + 12);
  ComPtr<ID3D11ComputeShader> full_masks;
  const bool cluster_probe = rig::cluster_visibility_probe();
  const bool cluster_pass = hash == kGbufferClusterHash || hash == kPrepassClusterHash;
  if (cluster_pass && !cluster_probe) g_cluster_stages[hash == kPrepassClusterHash].store(0, std::memory_order_relaxed);
  if (have && cluster_probe && cluster_pass) {
    uint32_t flags;
    memcpy(&flags, data + kCullingFlags, sizeof(flags));
    const float width = f_at(data, kVPosToUV + 8), height = f_at(data, kVPosToUV + 12);
    // The depth prepass uses a dummy t99 even for shadow draws, so retain the
    // nonsquare gate there. The G-buffer pass supplies a verifiable main HZB,
    // including when the pyramid or the image is square.
    bool main_job = hash == kGbufferClusterHash ? scene_query_hzb(ctx) : rig_views;
    if (width > 0 && height > 0 && !(flags & 3) && main_job) {
      auto& counts = g_cluster_counts[hash == kPrepassClusterHash];
      counts.eligible.fetch_add(1, std::memory_order_relaxed);
      full_masks = cached_variant(cs, kFullClusterShader, build_full_cluster_masks);
    }
  }
  auto issue = [&] {
    issue_variant(ctx, cs, full_masks.Get(), dispatch);
    if (full_masks) {
      bool depth = hash == kPrepassClusterHash;
      g_cluster_counts[depth].applied.fetch_add(1, std::memory_order_relaxed);
      note_stage(g_cluster_stages[depth], depth ? "full cluster mask e92e8b4af208a49f" : "full cluster mask f102fd20b5eef90b");
    }
  };
  if (rig_views) {
    uint32_t flags;
    memcpy(&flags, data + kCullingFlags, 4);
    flags &= ~(0x10u | 4u);
    memcpy(data + kCullingFlags, &flags, 4);
    memset(data + 544, 0, 8);  // FrustumPlaneCount and AntiFrustumPlaneCount
  }
  if (active && far_mode && !rig_views) {
    cb->Release();
    if (c1) c1->Release();
    ID3D11ComputeShader* v = cs ? far_variant(ctx, cs, cfg.world_lod_distance) : nullptr;
    if (v) {
      ctx->CSSetShader(v, nullptr, 0);
      dispatch();
      ctx->CSSetShader(cs, nullptr, 0);
      g_patched.fetch_add(1, std::memory_order_relaxed);
    } else {
      issue();
    }
    if (cs) cs->Release();
    return;
  }
  ID3D11Buffer* own = ((active || rig_views) && have) ? own_buffer(ctx) : nullptr;
  if (!own) {
    cb->Release();
    if (c1) c1->Release();
    issue();
    if (cs) cs->Release();
    return;
  }
  if (cfg.world_lod_distance > 0.0f)
    f_set(data, kLODDistanceScale, f_at(data, kLODDistanceScale) / cfg.world_lod_distance);

  D3D11_MAPPED_SUBRESOURCE m{};
  if (SUCCEEDED(ctx->Map(own, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
    memcpy(m.pData, data, kOwnBytes);
    ctx->Unmap(own, 0);
    ctx->CSSetConstantBuffers(kSlot, 1, &own);
    issue();
    c1->CSSetConstantBuffers1(kSlot, 1, &cb, &first, &num);
    g_patched.fetch_add(1, std::memory_order_relaxed);
  } else {
    issue();
  }
  cb->Release();
  c1->Release();
  if (cs) cs->Release();
}

void world_on_present() {
  static ULONGLONG last = 0;
  ULONGLONG now = GetTickCount64();
  if (now - last < 2000) return;
  if (last) {
    auto queries = g_visible_queries.exchange(0, std::memory_order_relaxed);
    if (queries) ACO_LOG("rig: %u scene HZB readback dispatches forced visible", queries);
    unsigned terrain = g_terrain_applied.exchange(0), bindings = g_terrain_unbound.exchange(0);
    unsigned shadow = g_terrain_unshadowed.exchange(0), range = g_terrain_capacity.exchange(0), shader = g_terrain_shader_failed.exchange(0);
    if (terrain || bindings || shadow || range || shader)
      ACO_LOG("rig: terrain classifier a6f72cdac5815f4b applied=%u skipped(bindings=%u cb=%u capacity=%u shader=%u)",
              terrain, bindings, shadow, range, shader);
    for (unsigned i = 0; i < 2; ++i) {
      unsigned eligible = g_cluster_counts[i].eligible.exchange(0, std::memory_order_relaxed);
      unsigned applied = g_cluster_counts[i].applied.exchange(0, std::memory_order_relaxed);
      if (eligible) ACO_LOG("rig: full cluster mask %s: %u/%u eligible dispatches",
                            i ? "e92e8b4af208a49f" : "f102fd20b5eef90b", applied, eligible);
    }
    const Config& cfg = config();
    ACO_LOG("world: %u culling dispatches, %u patched, %u unshadowed | game LODDistanceScale=%g bias=%g "
            "FOVDistanceFactor=%g MinTriangleArea=%g | lod_distance=%g lod_mode=%s",
            g_dispatches.exchange(0), g_patched.exchange(0), g_unshadowed.exchange(0), g_seen_scale.load(),
            g_seen_bias.load(), g_seen_fov.load(), g_seen_tri.load(), cfg.world_lod_distance, cfg.world_lod_mode.c_str());
  }
  static int n = 0;
  if (last && ++n % 15 == 0) {  // per-shader breakdown every ~30 s
    std::lock_guard lock(g_stats_mutex);
    for (auto& [h, ps] : g_stats)
      ACO_LOG("world:   cs %s: %u dispatches (%u lod_skip) flags=0x%x VPosToUV=(%g %g %g %g)", hex64(h).c_str(),
              ps.dispatches, ps.skipped, ps.flags, ps.vpos[0], ps.vpos[1], ps.vpos[2], ps.vpos[3]);
    g_stats.clear();
  }
  last = now;
}

} // namespace aco

#include "ports/anvil11_trace.h"

#include <d3d11_1.h>
#include <d3dcompiler.h>

#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <type_traits>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/ctxgate.h"
#include "core/hook.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/vtidx.h"
#include "core/waits.h"
#include "ports/anvil11_sr.h"
#include "ports/anvil11_hdr_runtime.h"
#include "ports/anvil11_hdr_hud.h"
#ifdef ANVIL11_STEREO_REPLAY
#include <wrl/client.h>
#include "ports/anvil11_stereo.h"
#include "stereo/record.h"
#endif
#ifdef GASLIGHT_STEREO_CAMERA_PROBE
#include "ports/gaslight_stereo_camera.h"
#endif

using namespace aco;
using namespace aco::vt;

namespace anvil11::trace {
namespace {

// {6a1c1e44-3f51-4a59-9d0e-52a8f1c0b7d3}: the shader's hash, stored on the shader object.
const GUID kHashTag = {0x6a1c1e44, 0x3f51, 0x4a59, {0x9d, 0x0e, 0x52, 0xa8, 0xf1, 0xc0, 0xb7, 0xd3}};
constexpr GUID kContextDevice{0x30351c4b, 0xcdb1, 0x4ab9, {0xa6, 0xf5, 0xfc, 0x4e, 0x97, 0x4d, 0xff, 0xc8}};

struct Shader {
  const char* kind;
  std::vector<uint8_t> bytecode;
};
bool g_save_bytecode = false;  // Set before observing any shader creation.
std::shared_mutex g_shaders_mu;
std::unordered_map<uint64_t, Shader> g_shaders;

std::atomic<int> g_left{0};     // frames left to record
std::atomic<bool> g_shadow{false};  // constant-buffer shadowing (one frame before recording, and during it)
std::atomic<int> g_pending{0};  // frames requested by arm(), started at the next Present
std::atomic<bool> g_pending_all{false};
std::atomic<uint64_t> g_frame{0};
std::atomic<ID3D11DeviceContext*> g_immediate{nullptr};
std::atomic<ID3D11Device*> g_owner_device{nullptr};
thread_local bool t_internal = false;
// The port's own calls (SR) are not recorded either.
inline bool internal() {
#ifdef ANVIL11_STEREO_REPLAY
  if (aco::g_rec_replaying) return true;
#endif
  return t_internal || anvil11::sr::t_internal;
}

std::mutex g_mu;  // everything below
std::vector<std::string> g_events;
std::unordered_map<ID3D11DeviceContext*, std::vector<std::string>> g_deferred;
std::unordered_map<ID3D11CommandList*, std::vector<std::string>> g_lists;
std::set<uint64_t> g_used;
std::set<std::string> g_dumped;
std::vector<std::string> g_watch;
bool g_all_cbs = false;
std::wstring g_dir;
int g_index = 0;
struct CbShadow {
  std::vector<uint8_t> bytes;
  uint32_t version = 0;
};
std::unordered_map<ID3D11Buffer*, CbShadow> g_cbs;
std::map<std::pair<ID3D11DeviceContext*, ID3D11Resource*>, void*> g_maps;

// Recording runs through the shadow frame too, so command lists the game records a frame ahead
// of executing them are complete in the first recorded frame; the immediate stream restarts.
bool capturing() { return g_left.load(std::memory_order_relaxed) > 0 || g_shadow.load(std::memory_order_relaxed); }

void tag_context(ID3D11DeviceContext* ctx, ID3D11Device* device) {
  ctx->SetPrivateData(kContextDevice, sizeof(device), &device);
}

bool game_context(ID3D11DeviceContext* ctx) {
  const auto* owner = g_owner_device.load(std::memory_order_acquire);
  if (!owner) return false;
  if (ctx == g_immediate.load(std::memory_order_relaxed)) {
    if (!internal()) aco::ctx_gate(ctx);  // our own calls may hold the context's lock
    return true;
  }
  // A D3D11 implementation can use the same vtable on every device. The context keeps its
  // originating device alive, so a token on the context survives deferred recording and reuse.
  ID3D11Device* device = nullptr;
  UINT size = sizeof(device);
  if (FAILED(ctx->GetPrivateData(kContextDevice, &size, &device)) || size != sizeof(device)) {
    ctx->GetDevice(&device);
    if (!device) return false;
    tag_context(ctx, device);
    device->Release();
  }
  return device == owner;
}

bool capturing_context(ID3D11DeviceContext* ctx) { return capturing() && !internal() && game_context(ctx); }

void appendf(std::string& s, const char* fmt, ...) __attribute__((format(gnu_printf, 2, 3)));
void appendf(std::string& s, const char* fmt, ...) {
  char buf[1024];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (n > 0) s.append(buf, std::min<size_t>(n, sizeof(buf) - 1));
}

void describe_resource(std::string& s, ID3D11Resource* r) {
  D3D11_RESOURCE_DIMENSION dim;
  r->GetType(&dim);
  appendf(s, "\"r\":\"%p\"", static_cast<void*>(r));
  if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
    D3D11_TEXTURE2D_DESC d;
    static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
    appendf(s, ",\"t\":\"2d\",\"w\":%u,\"h\":%u,\"arr\":%u,\"mips\":%u,\"fmt\":%d,\"ms\":%u,\"bind\":%u,\"use\":%d",
            d.Width, d.Height, d.ArraySize, d.MipLevels, d.Format, d.SampleDesc.Count, d.BindFlags, d.Usage);
  } else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
    D3D11_TEXTURE3D_DESC d;
    static_cast<ID3D11Texture3D*>(r)->GetDesc(&d);
    appendf(s, ",\"t\":\"3d\",\"w\":%u,\"h\":%u,\"d\":%u,\"mips\":%u,\"fmt\":%d,\"bind\":%u", d.Width, d.Height,
            d.Depth, d.MipLevels, d.Format, d.BindFlags);
  } else if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
    D3D11_BUFFER_DESC d;
    static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
    appendf(s, ",\"t\":\"buf\",\"size\":%u,\"stride\":%u,\"bind\":%u,\"misc\":%u,\"use\":%d", d.ByteWidth,
            d.StructureByteStride, d.BindFlags, d.MiscFlags, d.Usage);
  } else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE1D) {
    D3D11_TEXTURE1D_DESC d;
    static_cast<ID3D11Texture1D*>(r)->GetDesc(&d);
    appendf(s, ",\"t\":\"1d\",\"w\":%u,\"fmt\":%d", d.Width, d.Format);
  }
}

void describe_view(std::string& s, ID3D11View* v, int vfmt, int mip, int slice) {
  ID3D11Resource* r = nullptr;
  v->GetResource(&r);
  s += "{";
  describe_resource(s, r);
  appendf(s, ",\"vfmt\":%d,\"mip\":%d,\"slice\":%d}", vfmt, mip, slice);
  r->Release();
}
void describe_srv(std::string& s, ID3D11ShaderResourceView* v) {
  D3D11_SHADER_RESOURCE_VIEW_DESC d;
  v->GetDesc(&d);
  int mip = d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D ? int(d.Texture2D.MostDetailedMip) : -1;
  describe_view(s, v, d.Format, mip, -1);
}
void describe_uav(std::string& s, ID3D11UnorderedAccessView* v) {
  D3D11_UNORDERED_ACCESS_VIEW_DESC d;
  v->GetDesc(&d);
  int mip = d.ViewDimension == D3D11_UAV_DIMENSION_TEXTURE2D ? int(d.Texture2D.MipSlice) : -1;
  describe_view(s, v, d.Format, mip, -1);
}
void describe_rtv(std::string& s, ID3D11RenderTargetView* v) {
  D3D11_RENDER_TARGET_VIEW_DESC d;
  v->GetDesc(&d);
  int mip = -1, slice = -1;
  if (d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D) mip = d.Texture2D.MipSlice;
  if (d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY) {
    mip = d.Texture2DArray.MipSlice;
    slice = d.Texture2DArray.FirstArraySlice;
  }
  describe_view(s, v, d.Format, mip, slice);
}
void describe_dsv(std::string& s, ID3D11DepthStencilView* v) {
  D3D11_DEPTH_STENCIL_VIEW_DESC d;
  v->GetDesc(&d);
  int mip = d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D ? int(d.Texture2D.MipSlice) : -1;
  describe_view(s, v, d.Format, mip, d.Flags);  // "slice" carries the read-only flags here
}

uint64_t note_shader(std::string& s, const char* key, ID3D11DeviceChild* sh) {
  if (!sh) return 0;
  uint64_t h = shader_hash(sh);
  appendf(s, ",\"%s\":\"%s\"", key, hex64(h).c_str());
  g_used.insert(h);
  return h;
}

bool watched(uint64_t hash) {
  if (!hash) return false;
  std::string h = hex64(hash);
  for (auto& w : g_watch)
    if (!w.empty() && h.compare(0, w.size(), w) == 0) return true;
  return false;
}

std::vector<std::string>& stream_for(ID3D11DeviceContext* ctx) {
  return ctx == g_immediate ? g_events : g_deferred[ctx];
}

// Contents of a constant buffer: the shadow if it was written while shadowing, else (immediate
// context only) a staging read-back.
bool read_cb(ID3D11DeviceContext* ctx, ID3D11Buffer* b, std::vector<uint8_t>& out, uint32_t& version) {
  auto it = g_cbs.find(b);
  if (it != g_cbs.end()) {
    out = it->second.bytes;
    version = it->second.version;
    return true;
  }
  if (ctx != g_immediate) return false;
  D3D11_BUFFER_DESC d;
  b->GetDesc(&d);
  ID3D11Device* dev = nullptr;
  ctx->GetDevice(&dev);
  D3D11_BUFFER_DESC sd{};
  sd.ByteWidth = d.ByteWidth;
  sd.Usage = D3D11_USAGE_STAGING;
  sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ID3D11Buffer* staging = nullptr;
  bool ok = false;
  if (SUCCEEDED(dev->CreateBuffer(&sd, nullptr, &staging))) {
    t_internal = true;
    orig<void WINAPI(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*)>(ctx, Context_CopyResource)(ctx, staging, b);
    D3D11_MAPPED_SUBRESOURCE m{};
    using MapFn = HRESULT WINAPI(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
    if (SUCCEEDED(orig<MapFn>(ctx, Context_Map)(ctx, staging, 0, D3D11_MAP_READ, 0, &m))) {
      out.assign(static_cast<uint8_t*>(m.pData), static_cast<uint8_t*>(m.pData) + d.ByteWidth);
      orig<void WINAPI(ID3D11DeviceContext*, ID3D11Resource*, UINT)>(ctx, Context_Unmap)(ctx, staging, 0);
      ok = true;
    }
    t_internal = false;
    staging->Release();
  }
  dev->Release();
  // Remember it: static buffers are read back once per capture.
  if (ok) g_cbs[b] = {out, 0};
  version = 0;
  return ok;
}

enum class Stage { vs, ps, cs };

#ifdef GASLIGHT_STEREO_CAMERA_PROBE
void describe_stereo_camera(std::string& s, const uint8_t* bytes, const D3D11_VIEWPORT& vp) {
  using namespace gaslight_stereo;
  if (!lab_active() || vp.TopLeftX || vp.TopLeftY || !(vp.Width >= 1 && vp.Width <= 32768) ||
      !(vp.Height >= 1 && vp.Height <= 32768) || std::floor(vp.Width) != vp.Width ||
      std::floor(vp.Height) != vp.Height)
    return;
  Camera left;
  memcpy(&left, bytes, sizeof left);
  auto right = left;
  if (!reproject(left, unsigned(vp.Width), unsigned(vp.Height), -kProbeHalfSeparation, kProbeConvergence) ||
      !reproject(right, unsigned(vp.Width), unsigned(vp.Height), kProbeHalfSeparation, kProbeConvergence)) {
    s = ",\"stereo_camera_probe\":{\"accepted\":false}";
    return;
  }
  appendf(s, ",\"stereo_camera_probe\":{\"accepted\":true,\"left_eye\":[%.9g,%.9g,%.9g],"
             "\"right_eye\":[%.9g,%.9g,%.9g],\"left_p02\":%.9g,\"right_p02\":%.9g}",
          left[22][0], left[22][1], left[22][2], right[22][0], right[22][1], right[22][2],
          left[10][2], right[10][2]);
}
#endif

void cb_list(std::string& s, ID3D11DeviceContext* ctx, Stage stage, uint64_t shader, bool data,
             [[maybe_unused]] const D3D11_VIEWPORT* viewport = nullptr) {
  const char* key = stage == Stage::vs ? "vscb" : stage == Stage::ps ? "pscb" : "cscb";
  constexpr UINT n = D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;
  ID3D11Buffer* b[n] = {};
  UINT first[n] = {}, num[n] = {};
  ID3D11DeviceContext1* c1 = nullptr;
  if (SUCCEEDED(ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&c1)))) {
    if (stage == Stage::vs) c1->VSGetConstantBuffers1(0, n, b, first, num);
    else if (stage == Stage::ps) c1->PSGetConstantBuffers1(0, n, b, first, num);
    else c1->CSGetConstantBuffers1(0, n, b, first, num);
    c1->Release();
  } else if (stage == Stage::vs) {
    ctx->VSGetConstantBuffers(0, n, b);
  } else if (stage == Stage::ps) {
    ctx->PSGetConstantBuffers(0, n, b);
  } else {
    ctx->CSGetConstantBuffers(0, n, b);
  }
  bool any = false;
  std::string dump;
#ifdef GASLIGHT_STEREO_CAMERA_PROBE
  std::string stereo;
#endif
  for (UINT i = 0; i < n; ++i) {
    if (!b[i]) continue;
    D3D11_BUFFER_DESC d;
    b[i]->GetDesc(&d);
    appendf(s, "%s\"%u\":[\"%p\",%u,%u,%u]", any ? "," : (std::string(",\"") + key + "\":{").c_str(), i,
            static_cast<void*>(b[i]), d.ByteWidth, first[i] * 16, num[i] * 16);
    any = true;
    if (data) {
      std::vector<uint8_t> bytes;
      uint32_t version = 0;
      if (read_cb(ctx, b[i], bytes, version)) {
        std::string sig;
        appendf(sig, "%s:%s:%u:%p:%u:%u", key, hex64(shader).c_str(), i, static_cast<void*>(b[i]), first[i], version);
        if (g_dumped.insert(sig).second) {
          uint32_t off = first[i] * 16, size = num[i] ? num[i] * 16 : uint32_t(bytes.size());
          if (off > bytes.size()) off = uint32_t(bytes.size());
          if (off + size > bytes.size()) size = uint32_t(bytes.size()) - off;
          size = std::min<uint32_t>(size, 64 * 1024);
#ifdef GASLIGHT_STEREO_CAMERA_PROBE
          if (viewport && stage == Stage::ps && i == 2 && !off && size == sizeof(gaslight_stereo::Camera) &&
              d.ByteWidth == sizeof(gaslight_stereo::Camera) && gaslight_stereo::observed_motion_shader(shader))
            describe_stereo_camera(stereo, bytes.data(), *viewport);
#endif
          appendf(dump, "%s\"%u\":[", dump.empty() ? "" : ",", i);
          for (uint32_t k = 0; k + 4 <= size; k += 4) {
            float f;
            memcpy(&f, bytes.data() + off + k, 4);
            if (k) dump += ",";
            if (std::isfinite(f)) appendf(dump, "%.9g", f);
            else dump += "null";
          }
          dump += "]";
        }
      }
    }
    b[i]->Release();
  }
  if (any) s += "}";
  if (!dump.empty()) s += std::string(",\"") + key + "d\":{" + dump + "}";
#ifdef GASLIGHT_STEREO_CAMERA_PROBE
  s += stereo;
#endif
}

template <typename T, typename Fn>
void view_list(std::string& s, const char* key, Fn getter, UINT count) {
  std::vector<T*> v(count, nullptr);
  getter(0, count, v.data());
  bool first = true;
  for (UINT i = 0; i < count; ++i) {
    if (!v[i]) continue;
    appendf(s, "%s\"%u\":", first ? (std::string(",\"") + key + "\":{").c_str() : ",", i);
    first = false;
    if constexpr (std::is_same_v<T, ID3D11ShaderResourceView>) describe_srv(s, v[i]);
    else describe_uav(s, v[i]);
    v[i]->Release();
  }
  if (!first) s += "}";
}

void record_draw(ID3D11DeviceContext* ctx, const char* op, const std::string& args, bool fullscreen) {
  std::string s;
  appendf(s, "{\"op\":\"%s\",\"args\":[%s]", op, args.c_str());
  std::lock_guard lock(g_mu);
  ID3D11VertexShader* vs = nullptr;
  ID3D11PixelShader* ps = nullptr;
  ctx->VSGetShader(&vs, nullptr, nullptr);
  ctx->PSGetShader(&ps, nullptr, nullptr);
  uint64_t vh = note_shader(s, "vs", vs), ph = note_shader(s, "ps", ps);
  const bool watch_vs = watched(vh), watch_ps = watched(ph);
  const bool watch_draw = watch_vs || watch_ps;
  ID3D11RenderTargetView* rtv[8] = {};
  ID3D11DepthStencilView* dsv = nullptr;
  ctx->OMGetRenderTargets(8, rtv, &dsv);
  bool any = false;
  for (int i = 0; i < 8; ++i) {
    if (!rtv[i]) continue;
    appendf(s, "%s\"%d\":", any ? "," : ",\"rt\":{", i);
    describe_rtv(s, rtv[i]);
    rtv[i]->Release();
    any = true;
  }
  if (any) s += "}";
  if (dsv) {
    s += ",\"ds\":";
    describe_dsv(s, dsv);
    dsv->Release();
    ID3D11DepthStencilState* state = nullptr;
    UINT ref = 0;
    ctx->OMGetDepthStencilState(&state, &ref);
    if (state) {
      D3D11_DEPTH_STENCIL_DESC d;
      state->GetDesc(&d);
      appendf(s, ",\"depth\":[%d,%d,%d,%d]", int(d.DepthEnable), int(d.DepthWriteMask), int(d.DepthFunc),
              int(d.StencilEnable));
      if (watch_draw && d.StencilEnable) {
        appendf(s, ",\"stencil\":{\"ref\":%u,\"read_mask\":%u,\"write_mask\":%u,\"faces\":[", ref,
                unsigned(d.StencilReadMask), unsigned(d.StencilWriteMask));
        for (const auto* face : {&d.FrontFace, &d.BackFace})
          appendf(s, "%s[%d,%d,%d,%d]", face == &d.FrontFace ? "" : ",", int(face->StencilFunc),
                  int(face->StencilFailOp), int(face->StencilDepthFailOp), int(face->StencilPassOp));
        s += "]}";
      }
      state->Release();
    }
  }
  ID3D11BlendState* blend = nullptr;
  ctx->OMGetBlendState(&blend, nullptr, nullptr);
  D3D11_BLEND_DESC b{};
  if (blend) {
    blend->GetDesc(&b);
    auto& r = b.RenderTarget[0];
    appendf(s, ",\"blend0\":[%d,%d,%d,%d,%u]", int(r.BlendEnable), int(r.SrcBlend), int(r.DestBlend), int(r.BlendOp),
            unsigned(r.RenderTargetWriteMask));
  }
  if (watch_draw) {
    s += ",\"rt_write_masks\":[";
    for (unsigned i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
      const unsigned mask = blend ? unsigned(b.RenderTarget[b.IndependentBlendEnable ? i : 0].RenderTargetWriteMask) :
                                    unsigned(D3D11_COLOR_WRITE_ENABLE_ALL);
      appendf(s, "%s%u", i ? "," : "", mask);
    }
    s += "]";
  }
  if (blend)
    blend->Release();
  // Watched shaders expose the complete resource table, including material and motion inputs
  // that can sit above the default capture range.
  view_list<ID3D11ShaderResourceView>(
      s, "srv", [&](UINT a, UINT b, ID3D11ShaderResourceView** v) { ctx->PSGetShaderResources(a, b, v); },
      watch_ps ? D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT : 32);
  view_list<ID3D11ShaderResourceView>(
      s, "vsrv", [&](UINT a, UINT b, ID3D11ShaderResourceView** v) { ctx->VSGetShaderResources(a, b, v); },
      watch_vs ? D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT : 16);
  bool data = g_all_cbs || fullscreen || watch_draw;
  D3D11_VIEWPORT vp[1];
  UINT nvp = 1;
  ctx->RSGetViewports(&nvp, vp);
  cb_list(s, ctx, Stage::ps, ph, data, nvp == 1 ? vp : nullptr);
  cb_list(s, ctx, Stage::vs, vh, data);
  if (nvp) appendf(s, ",\"vp\":[%g,%g,%g,%g,%g,%g]", vp[0].TopLeftX, vp[0].TopLeftY, vp[0].Width, vp[0].Height,
                   vp[0].MinDepth, vp[0].MaxDepth);
  D3D11_RECT sc[1];
  UINT nsc = 1;
  ctx->RSGetScissorRects(&nsc, sc);
  if (nsc) appendf(s, ",\"sc\":[%ld,%ld,%ld,%ld]", sc[0].left, sc[0].top, sc[0].right, sc[0].bottom);
  s += "}";
  if (vs) vs->Release();
  if (ps) ps->Release();
  stream_for(ctx).push_back(std::move(s));
}

void record_dispatch(ID3D11DeviceContext* ctx, const char* op, const std::string& args) {
  std::string s;
  appendf(s, "{\"op\":\"%s\",\"args\":[%s]", op, args.c_str());
  std::lock_guard lock(g_mu);
  ID3D11ComputeShader* cs = nullptr;
  ctx->CSGetShader(&cs, nullptr, nullptr);
  uint64_t h = note_shader(s, "cs", cs);
  view_list<ID3D11ShaderResourceView>(
      s, "srv", [&](UINT a, UINT b, ID3D11ShaderResourceView** v) { ctx->CSGetShaderResources(a, b, v); },
      watched(h) ? D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT : 32);
  view_list<ID3D11UnorderedAccessView>(
      s, "uav", [&](UINT a, UINT b, ID3D11UnorderedAccessView** v) { ctx->CSGetUnorderedAccessViews(a, b, v); }, 8);
  cb_list(s, ctx, Stage::cs, h, true);
  s += "}";
  if (cs) cs->Release();
  stream_for(ctx).push_back(std::move(s));
}

void record(ID3D11DeviceContext* ctx, std::string&& line) {
  std::lock_guard lock(g_mu);
  stream_for(ctx).push_back(std::move(line));
}

using Disassemble = HRESULT(WINAPI*)(const void*, SIZE_T, UINT, const char*, ID3DBlob**);
Disassemble disassembler() {
  static Disassemble fn = [] {
    for (auto dll : {L"d3dcompiler_47.dll", L"d3dcompiler_43.dll"})
      if (HMODULE m = LoadLibraryW(dll))
        if (auto p = reinterpret_cast<Disassemble>(GetProcAddress(m, "D3DDisassemble"))) return p;
    return Disassemble(nullptr);
  }();
  return fn;
}

// Under g_shaders_mu: <dir>\<hash>.<kind>.dxbc, and .asm where the compiler can disassemble it.
void write_shader(const std::wstring& dir, uint64_t hash, const Shader& shader) {
  const std::string base = hex64(hash) + "." + shader.kind;
  const std::wstring path = dir + L"\\" + std::wstring(base.begin(), base.end());
  if (FILE* f = _wfopen((path + L".dxbc").c_str(), L"wb")) {
    fwrite(shader.bytecode.data(), 1, shader.bytecode.size(), f);
    fclose(f);
  }
  ID3DBlob* blob = nullptr;
  if (auto dis = disassembler();
      dis && SUCCEEDED(dis(shader.bytecode.data(), shader.bytecode.size(), 0, nullptr, &blob)) && blob) {
    if (FILE* f = _wfopen((path + L".asm").c_str(), L"wb")) {
      fwrite(blob->GetBufferPointer(), 1, blob->GetBufferSize() ? blob->GetBufferSize() - 1 : 0, f);
      fclose(f);
    }
    blob->Release();
  }
}

void finish() {
  std::unique_lock lock(g_mu);
  std::wstring dir = g_dir, sdir = dir + L"\\shaders";
  CreateDirectoryW(sdir.c_str(), nullptr);
  if (FILE* f = _wfopen((dir + L"\\events.jsonl").c_str(), L"wb")) {
    for (auto& e : g_events) {
      fwrite(e.data(), 1, e.size(), f);
      fputc('\n', f);
    }
    fclose(f);
  }
  std::set<uint64_t> used;
  used.swap(g_used);
  size_t events = g_events.size();
  g_events.clear();
  g_cbs.clear();
  lock.unlock();
  std::shared_lock slock(g_shaders_mu);
  for (uint64_t h : used) {
    auto it = g_shaders.find(h);
    if (it == g_shaders.end()) continue;
    write_shader(sdir, h, it->second);
  }
  ACO_LOG("capture %d written: %zu events, %zu shaders", g_index, events, used.size());
}

std::string args_of(std::initializer_list<long long> v) {
  std::string s;
  for (auto x : v) appendf(s, "%s%lld", s.empty() ? "" : ",", x);
  return s;
}

// ---- context hooks ----

#define CTX_ORIG(fn, slot) orig<decltype(fn)>(ctx, slot)
#ifdef ANVIL11_STEREO_REPLAY
#define RECORD_REPLAY(call) do { if (ACO_REC_WANT(ctx)) aco::rec_##call; } while (false)
#else
#define RECORD_REPLAY(call) do {} while (false)
#endif

namespace hdr_hud = anvil11::hdr::hud;

bool observe_hud_draw(ID3D11DeviceContext* context) {
  return hdr_hud::observing() && !hdr_hud::watched_by_binds(context) && !internal() && game_context(context);
}

bool observe_hud(ID3D11DeviceContext* context) {
  return hdr_hud::observing() && !internal() && game_context(context);
}

void watch_hud_draw(ID3D11DeviceContext* context) {
  if (observe_hud_draw(context)) hdr_hud::before_draw(context);
}

// `draw` issues only the original call: the HUD mirror repeats it on its output-size target.
template <class Draw>
void watch_hud_draw(ID3D11DeviceContext* context, Draw draw) {
  if (observe_hud_draw(context))
    hdr_hud::before_draw(context, [](void* again) { (*static_cast<Draw*>(again))(); }, &draw);
}

void WINAPI hk_Draw(ID3D11DeviceContext* ctx, UINT n, UINT start) {
  if (!game_context(ctx)) return CTX_ORIG(hk_Draw, Context_Draw)(ctx, n, start);
  watch_hud_draw(ctx, [=] { CTX_ORIG(hk_Draw, Context_Draw)(ctx, n, start); });
  RECORD_REPLAY(draw(n, start));
#ifdef ANVIL11_STEREO_REPLAY
  if (n <= 6) stereo::drawn(ctx);
#endif
  if (capturing() && !internal()) record_draw(ctx, "Draw", args_of({n, start}), n <= 6);
  if (!anvil11::hdr::before_draw(ctx, n, start) && !sr::draw(ctx, n, start))
    CTX_ORIG(hk_Draw, Context_Draw)(ctx, n, start);
#ifdef ANVIL11_STEREO_REPLAY
  if (n <= 6) stereo::after_draw(ctx);
#endif
}
void WINAPI hk_DrawIndexed(ID3D11DeviceContext* ctx, UINT n, UINT start, INT base) {
  watch_hud_draw(ctx, [=] { CTX_ORIG(hk_DrawIndexed, Context_DrawIndexed)(ctx, n, start, base); });
  RECORD_REPLAY(draw_indexed(n, start, base));
  if (capturing_context(ctx)) record_draw(ctx, "DrawIndexed", args_of({n, start, base}), false);
  CTX_ORIG(hk_DrawIndexed, Context_DrawIndexed)(ctx, n, start, base);
}
void WINAPI hk_DrawInstanced(ID3D11DeviceContext* ctx, UINT n, UINT inst, UINT sv, UINT si) {
  watch_hud_draw(ctx, [=] { CTX_ORIG(hk_DrawInstanced, Context_DrawInstanced)(ctx, n, inst, sv, si); });
  RECORD_REPLAY(draw_instanced(n, inst, sv, si));
  if (capturing_context(ctx)) record_draw(ctx, "DrawInstanced", args_of({n, inst, sv, si}), false);
  CTX_ORIG(hk_DrawInstanced, Context_DrawInstanced)(ctx, n, inst, sv, si);
}
void WINAPI hk_DrawIndexedInstanced(ID3D11DeviceContext* ctx, UINT n, UINT inst, UINT si, INT bv, UINT sinst) {
  watch_hud_draw(ctx, [=] { CTX_ORIG(hk_DrawIndexedInstanced, Context_DrawIndexedInstanced)(ctx, n, inst, si, bv, sinst); });
  RECORD_REPLAY(draw_indexed_instanced(n, inst, si, bv, sinst));
  if (capturing_context(ctx)) record_draw(ctx, "DrawIndexedInstanced", args_of({n, inst, si, bv, sinst}), false);
  CTX_ORIG(hk_DrawIndexedInstanced, Context_DrawIndexedInstanced)(ctx, n, inst, si, bv, sinst);
}
void WINAPI hk_DrawAuto(ID3D11DeviceContext* ctx) {
  watch_hud_draw(ctx);
  CTX_ORIG(hk_DrawAuto, Context_DrawAuto)(ctx);
}
void WINAPI hk_DrawIndexedInstancedIndirect(ID3D11DeviceContext* ctx, ID3D11Buffer* b, UINT off) {
  if (!game_context(ctx))
    return CTX_ORIG(hk_DrawIndexedInstancedIndirect, Context_DrawIndexedInstancedIndirect)(ctx, b, off);
#ifdef ANVIL11_STEREO_REPLAY
  const bool record = ACO_REC_WANT(ctx);
  const auto hud = stereo::begin_hud_draw(ctx, record);
  if (record) aco::rec_draw_indexed_instanced_indirect(b, off);
#endif
  if (capturing() && !internal()) record_draw(ctx, "DrawIndexedInstancedIndirect", args_of({off}), false);
  auto draw = [&] { CTX_ORIG(hk_DrawIndexedInstancedIndirect, Context_DrawIndexedInstancedIndirect)(ctx, b, off); };
  if (observe_hud_draw(ctx)) {
    D3D11_BUFFER_DESC args{};
    if (b) b->GetDesc(&args);
    const bool valid = !(off % 4) && off <= args.ByteWidth && args.ByteWidth - off >= 5 * sizeof(UINT) &&
                       (args.MiscFlags & D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS);
    const auto again = [](void* args) { (*static_cast<decltype(draw)*>(args))(); };
    hdr_hud::before_draw(ctx, valid ? +again : nullptr, &draw);
  }
  draw();
#ifdef ANVIL11_STEREO_REPLAY
  stereo::end_hud_draw(hud, record);
#endif
}
void WINAPI hk_DrawInstancedIndirect(ID3D11DeviceContext* ctx, ID3D11Buffer* b, UINT off) {
  watch_hud_draw(ctx);
  RECORD_REPLAY(draw_instanced_indirect(b, off));
  if (capturing_context(ctx)) record_draw(ctx, "DrawInstancedIndirect", args_of({off}), false);
  CTX_ORIG(hk_DrawInstancedIndirect, Context_DrawInstancedIndirect)(ctx, b, off);
}
void WINAPI hk_Dispatch(ID3D11DeviceContext* ctx, UINT x, UINT y, UINT z) {
  RECORD_REPLAY(dispatch(x, y, z));
  if (capturing_context(ctx)) record_dispatch(ctx, "Dispatch", args_of({x, y, z}));
  CTX_ORIG(hk_Dispatch, Context_Dispatch)(ctx, x, y, z);
}
void WINAPI hk_DispatchIndirect(ID3D11DeviceContext* ctx, ID3D11Buffer* b, UINT off) {
  RECORD_REPLAY(dispatch_indirect(b, off));
  if (capturing_context(ctx)) record_dispatch(ctx, "DispatchIndirect", args_of({off}));
  CTX_ORIG(hk_DispatchIndirect, Context_DispatchIndirect)(ctx, b, off);
}
void WINAPI hk_ClearRTV(ID3D11DeviceContext* ctx, ID3D11RenderTargetView* v, const FLOAT c[4]) {
  if (observe_hud(ctx)) hdr_hud::clear_color(ctx, v, c);
  RECORD_REPLAY(clear_rtv(v, c));
  if (capturing_context(ctx) && v) {
    std::string s;
    appendf(s, "{\"op\":\"ClearRTV\",\"color\":[%g,%g,%g,%g],\"view\":", c[0], c[1], c[2], c[3]);
    describe_rtv(s, v);
    record(ctx, s + "}");
  }
  CTX_ORIG(hk_ClearRTV, Context_ClearRenderTargetView)(ctx, sr::clear_rtv(ctx, v), c);
}
void WINAPI hk_ClearDSV(ID3D11DeviceContext* ctx, ID3D11DepthStencilView* v, UINT f, FLOAT d, UINT8 st) {
  if (observe_hud(ctx)) hdr_hud::clear_depth(ctx, v, f, d, st);
  RECORD_REPLAY(clear_dsv(v, f, d, st));
  if (capturing_context(ctx) && v) {
    std::string s;
    appendf(s, "{\"op\":\"ClearDSV\",\"flags\":%u,\"depth\":%g,\"stencil\":%u,\"view\":", f, d, st);
    describe_dsv(s, v);
    record(ctx, s + "}");
  }
  CTX_ORIG(hk_ClearDSV, Context_ClearDepthStencilView)(ctx, sr::clear_dsv(ctx, v), f, d, st);
}
void WINAPI hk_ClearUAVf(ID3D11DeviceContext* ctx, ID3D11UnorderedAccessView* v, const FLOAT c[4]) {
  RECORD_REPLAY(clear_uav_float(v, c));
  if (capturing_context(ctx) && v) {
    std::string s = "{\"op\":\"ClearUAVFloat\",\"view\":";
    describe_uav(s, v);
    record(ctx, s + "}");
  }
  CTX_ORIG(hk_ClearUAVf, Context_ClearUnorderedAccessViewFloat)(ctx, v, c);
}
void WINAPI hk_ClearUAVu(ID3D11DeviceContext* ctx, ID3D11UnorderedAccessView* v, const UINT c[4]) {
  RECORD_REPLAY(clear_uav_uint(v, c));
  if (capturing_context(ctx) && v) {
    std::string s = "{\"op\":\"ClearUAVUint\",\"view\":";
    describe_uav(s, v);
    record(ctx, s + "}");
  }
  CTX_ORIG(hk_ClearUAVu, Context_ClearUnorderedAccessViewUint)(ctx, v, c);
}
void WINAPI hk_CopyResource(ID3D11DeviceContext* ctx, ID3D11Resource* dst, ID3D11Resource* src) {
  hdr_hud::buffer_written(dst);
  if (observe_hud(ctx)) hdr_hud::foreign_write(ctx, dst);
  if (!internal() && game_context(ctx)) sr::invalidate_hdr_camera(ctx, dst);
  RECORD_REPLAY(copy_resource(dst, src));
  if (capturing_context(ctx)) {
    std::string s = "{\"op\":\"CopyResource\",\"dst\":{";
    describe_resource(s, dst);
    s += "},\"src\":{";
    describe_resource(s, src);
    record(ctx, s + "}}");
  }
  CTX_ORIG(hk_CopyResource, Context_CopyResource)(ctx, dst, src);
}
void WINAPI hk_CopySubresourceRegion(ID3D11DeviceContext* ctx, ID3D11Resource* dst, UINT dsub, UINT x, UINT y, UINT z,
                                     ID3D11Resource* src, UINT ssub, const D3D11_BOX* box) {
  hdr_hud::buffer_written(dst);
  if (observe_hud(ctx)) hdr_hud::foreign_write(ctx, dst);
  if (!internal() && game_context(ctx)) sr::invalidate_hdr_camera(ctx, dst);
  RECORD_REPLAY(copy_subresource(dst, dsub, x, y, z, src, ssub, box));
  if (capturing_context(ctx)) {
    std::string s;
    appendf(s, "{\"op\":\"CopySubresourceRegion\",\"dsub\":%u,\"ssub\":%u,\"at\":[%u,%u,%u],\"dst\":{", dsub, ssub, x, y, z);
    describe_resource(s, dst);
    s += "},\"src\":{";
    describe_resource(s, src);
    s += "}";
    if (box) appendf(s, ",\"box\":[%u,%u,%u,%u]", box->left, box->top, box->right, box->bottom);
    record(ctx, s + "}");
  }
  CTX_ORIG(hk_CopySubresourceRegion, Context_CopySubresourceRegion)(ctx, dst, dsub, x, y, z, src, ssub, box);
}
void WINAPI hk_ResolveSubresource(ID3D11DeviceContext* ctx, ID3D11Resource* dst, UINT dsub, ID3D11Resource* src,
                                  UINT ssub, DXGI_FORMAT fmt) {
  if (observe_hud(ctx)) hdr_hud::foreign_write(ctx, dst);
#ifdef ANVIL11_STEREO_REPLAY
  if (ACO_REC_WANT(ctx)) {
    Microsoft::WRL::ComPtr<ID3D11Resource> target = dst, source = src;
    aco::rec_push([target, dsub, source, ssub, fmt](ID3D11DeviceContext* replay) {
      replay->ResolveSubresource(target.Get(), dsub, source.Get(), ssub, fmt);
    }, aco::RecKind::Copy);
  }
#endif
  if (capturing_context(ctx)) {
    std::string s;
    appendf(s, "{\"op\":\"CopyResolve\",\"fmt\":%d,\"dst\":{", int(fmt));
    describe_resource(s, dst);
    s += "},\"src\":{";
    describe_resource(s, src);
    record(ctx, s + "}}");
  }
  CTX_ORIG(hk_ResolveSubresource, Context_ResolveSubresource)(ctx, dst, dsub, src, ssub, fmt);
}

bool is_cb(ID3D11Resource* r) {
  D3D11_RESOURCE_DIMENSION dim;
  r->GetType(&dim);
  if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) return false;
  D3D11_BUFFER_DESC d;
  static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
  return d.BindFlags & D3D11_BIND_CONSTANT_BUFFER;
}

// Lab: how long the game's threads ask for query results ([debug] waits=1).
HRESULT WINAPI hk_GetData(ID3D11DeviceContext* ctx, ID3D11Asynchronous* query, void* data, UINT size, UINT flags) {
  const auto get = CTX_ORIG(hk_GetData, Context_GetData);
  if (!aco::waits::on() || internal()) return get(ctx, query, data, size, flags);
  HRESULT hr;
  {
    const aco::waits::Scope timer(aco::waits::Site::query);
    hr = get(ctx, query, data, size, flags);
  }
  aco::waits::polled(query, hr != S_FALSE);
  return hr;
}

HRESULT WINAPI hk_Map(ID3D11DeviceContext* ctx, ID3D11Resource* r, UINT sub, D3D11_MAP type, UINT flags,
                      D3D11_MAPPED_SUBRESOURCE* m) {
  const auto map = CTX_ORIG(hk_Map, Context_Map);
  HRESULT hr;
  if ((type == D3D11_MAP_READ || type == D3D11_MAP_READ_WRITE) && !internal()) {
    const aco::waits::Scope timer(aco::waits::Site::readback);
    hr = map(ctx, r, sub, type, flags, m);
  } else {
    hr = map(ctx, r, sub, type, flags, m);
  }
  if (!game_context(ctx)) return hr;
#ifdef ANVIL11_STEREO_REPLAY
  if (SUCCEEDED(hr) && m) {
    if (ACO_REC_WANT(ctx)) aco::rec_map(r, sub, type, flags, m, false);
    stereo::mapped(ctx, r, sub, type, m->pData);
  }
#endif
  if (type != D3D11_MAP_READ) hdr_hud::buffer_written(r);
  if (SUCCEEDED(hr) && sub == 0) sr::after_map(ctx, r, type, m);
  if (g_shadow.load(std::memory_order_relaxed) && !internal() && SUCCEEDED(hr) && m && type != D3D11_MAP_READ &&
      is_cb(r)) {
    std::lock_guard lock(g_mu);
    g_maps[{ctx, r}] = m->pData;
  }
  return hr;
}
void WINAPI hk_Unmap(ID3D11DeviceContext* ctx, ID3D11Resource* r, UINT sub) {
  if (!game_context(ctx)) return CTX_ORIG(hk_Unmap, Context_Unmap)(ctx, r, sub);
  [[maybe_unused]] const float camera_zoom = sub == 0 ? sr::before_unmap(ctx, r) : 0.0f;
  if (g_shadow.load(std::memory_order_relaxed) && !internal()) {
    std::lock_guard lock(g_mu);
    auto it = g_maps.find({ctx, r});
    if (it != g_maps.end()) {
      D3D11_BUFFER_DESC d;
      static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
      auto& cb = g_cbs[static_cast<ID3D11Buffer*>(r)];
      cb.bytes.assign(static_cast<uint8_t*>(it->second), static_cast<uint8_t*>(it->second) + d.ByteWidth);
      cb.version++;
      g_maps.erase(it);
    }
  }
#ifdef ANVIL11_STEREO_REPLAY
  stereo::unmapped(ctx, r, sub, camera_zoom);
  if (ctx == aco::g_rec_imm && !aco::g_rec_replaying) aco::rec_unmap(r, sub, false, nullptr);
#endif
  CTX_ORIG(hk_Unmap, Context_Unmap)(ctx, r, sub);
#ifdef ANVIL11_STEREO_REPLAY
  stereo::camera_uploaded(ctx, r, sub);
#endif
}
void WINAPI hk_UpdateSubresource(ID3D11DeviceContext* ctx, ID3D11Resource* r, UINT sub, const D3D11_BOX* box,
                                 const void* data, UINT pitch, UINT depth) {
  if (!game_context(ctx)) return CTX_ORIG(hk_UpdateSubresource, Context_UpdateSubresource)(ctx, r, sub, box, data, pitch, depth);
  hdr_hud::buffer_written(r);
  alignas(16) unsigned char scratch[1024];
  float camera_zoom = 0.0f;
  if (sub == 0) data = sr::filter_update(ctx, r, box, data, scratch, sizeof(scratch), camera_zoom);
  if (g_shadow.load(std::memory_order_relaxed) && !internal() && data && !box && is_cb(r)) {
    D3D11_BUFFER_DESC d;
    static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
    std::lock_guard lock(g_mu);
    auto& cb = g_cbs[static_cast<ID3D11Buffer*>(r)];
    cb.bytes.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + d.ByteWidth);
    cb.version++;
  }
  RECORD_REPLAY(update(r, sub, box, data, pitch, depth, 0, false));
#ifdef ANVIL11_STEREO_REPLAY
  stereo::updated(ctx, r, sub, box, data, camera_zoom);
#endif
  CTX_ORIG(hk_UpdateSubresource, Context_UpdateSubresource)(ctx, r, sub, box, data, pitch, depth);
#ifdef ANVIL11_STEREO_REPLAY
  stereo::camera_uploaded(ctx, r, sub);
#endif
}

template<class T>
void watch_extended_write(ID3D11DeviceContext1* ctx, T* target) {
  constexpr bool writes_resource = std::is_base_of_v<ID3D11Resource, T>;
  if constexpr (writes_resource) hdr_hud::buffer_written(target);
  const bool hud = hdr_hud::observing(), camera = writes_resource && sr::observing_hdr_camera();
  if ((!hud && !camera) || internal()) return;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> base;
  if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&base))) || !game_context(base.Get())) return;
  if (hud) hdr_hud::foreign_write(base.Get(), target);
  if constexpr (writes_resource)
    if (camera) sr::invalidate_hdr_camera(base.Get(), target);
}

void WINAPI hk_CopySubresourceRegion1(ID3D11DeviceContext1* ctx, ID3D11Resource* dst, UINT ds, UINT x, UINT y, UINT z,
                                      ID3D11Resource* src, UINT ss, const D3D11_BOX* box, UINT flags) {
  watch_extended_write(ctx, dst);
  CTX_ORIG(hk_CopySubresourceRegion1, Context1_CopySubresourceRegion1)(ctx, dst, ds, x, y, z, src, ss, box, flags);
}
void WINAPI hk_UpdateSubresource1(ID3D11DeviceContext1* ctx, ID3D11Resource* dst, UINT subresource, const D3D11_BOX* box,
                                   const void* data, UINT pitch, UINT depth, UINT flags) {
  watch_extended_write(ctx, dst);
  CTX_ORIG(hk_UpdateSubresource1, Context1_UpdateSubresource1)(ctx, dst, subresource, box, data, pitch, depth, flags);
}
void WINAPI hk_ClearView(ID3D11DeviceContext1* ctx, ID3D11View* view, const FLOAT color[4], const D3D11_RECT* rects, UINT n) {
  watch_extended_write(ctx, view);
  CTX_ORIG(hk_ClearView, Context1_ClearView)(ctx, view, color, rects, n);
}
void WINAPI hk_DiscardResource(ID3D11DeviceContext1* ctx, ID3D11Resource* resource) {
  watch_extended_write(ctx, resource);
  CTX_ORIG(hk_DiscardResource, Context1_DiscardResource)(ctx, resource);
}
void WINAPI hk_DiscardView(ID3D11DeviceContext1* ctx, ID3D11View* view) {
  watch_extended_write(ctx, view);
  CTX_ORIG(hk_DiscardView, Context1_DiscardView)(ctx, view);
}
void WINAPI hk_DiscardView1(ID3D11DeviceContext1* ctx, ID3D11View* view, const D3D11_RECT* rects, UINT n) {
  watch_extended_write(ctx, view);
  CTX_ORIG(hk_DiscardView1, Context1_DiscardView1)(ctx, view, rects, n);
}

HRESULT WINAPI hk_FinishCommandList(ID3D11DeviceContext* ctx, BOOL restore, ID3D11CommandList** out) {
  HRESULT hr = CTX_ORIG(hk_FinishCommandList, Context_FinishCommandList)(ctx, restore, out);
  if (!game_context(ctx)) return hr;
  if (hdr_hud::observing() && !internal()) hdr_hud::finish_deferred(ctx, SUCCEEDED(hr) && out ? *out : nullptr);
  sr::finished_list(ctx, SUCCEEDED(hr) && out ? *out : nullptr);
#ifdef ANVIL11_STEREO_REPLAY
  stereo::finish_list(ctx, SUCCEEDED(hr) && out ? *out : nullptr);
#endif
  std::lock_guard lock(g_mu);
  auto it = g_deferred.find(ctx);
  if (it != g_deferred.end()) {
    if (SUCCEEDED(hr) && out && *out && !it->second.empty()) {
      auto& dst = g_lists[*out];
      dst.insert(dst.end(), std::make_move_iterator(it->second.begin()), std::make_move_iterator(it->second.end()));
    }
    g_deferred.erase(it);
  }
  return hr;
}
void WINAPI hk_ExecuteCommandList(ID3D11DeviceContext* ctx, ID3D11CommandList* cl, BOOL restore) {
  if (ctx != g_immediate.load()) return CTX_ORIG(hk_ExecuteCommandList, Context_ExecuteCommandList)(ctx, cl, restore);
  hdr_hud::buffer_written(nullptr);
  if (hdr_hud::observing() && !internal()) hdr_hud::execute_deferred(ctx, cl);
  RECORD_REPLAY(execute(cl, restore));
#ifdef ANVIL11_STEREO_REPLAY
  stereo::before_list(ctx, cl);
#endif
  sr::executing_list(ctx, cl);
  {
    std::lock_guard lock(g_mu);
    auto it = g_lists.find(cl);
    if (capturing()) {
      std::string s;
      appendf(s, "{\"op\":\"ExecuteCommandList\",\"cl\":\"%p\",\"n\":%zu}", static_cast<void*>(cl),
              it == g_lists.end() ? size_t(0) : it->second.size());
      auto& out = stream_for(ctx);
      out.push_back(std::move(s));
      if (it != g_lists.end())
        for (auto& e : it->second) out.push_back("{\"in_cl\":1," + e.substr(1));
    }
    if (it != g_lists.end()) g_lists.erase(it);
  }
  CTX_ORIG(hk_ExecuteCommandList, Context_ExecuteCommandList)(ctx, cl, restore);
  sr::executed_list(ctx, cl);
}

#ifdef ANVIL11_STEREO_REPLAY
void WINAPI hk_PSSetShader(ID3D11DeviceContext* ctx, ID3D11PixelShader* shader,
                          ID3D11ClassInstance* const* classes, UINT count) {
  RECORD_REPLAY(ps_set_shader(shader, classes, count));
  CTX_ORIG(hk_PSSetShader, Context_PSSetShader)(ctx, shader, classes, count);
}

void WINAPI hk_CSSetShader(ID3D11DeviceContext* ctx, ID3D11ComputeShader* shader,
                          ID3D11ClassInstance* const* classes, UINT count) {
  RECORD_REPLAY(cs_set_shader(shader, classes, count));
  CTX_ORIG(hk_CSSetShader, Context_CSSetShader)(ctx, shader, classes, count);
}

#endif

void hook_context(ID3D11DeviceContext* ctx) {
#ifdef ANVIL11_STEREO_REPLAY
  hook_vtable(ctx, Context_PSSetShader, reinterpret_cast<void*>(hk_PSSetShader));
  hook_vtable(ctx, Context_CSSetShader, reinterpret_cast<void*>(hk_CSSetShader));
#endif
  hook_vtable(ctx, Context_Draw, reinterpret_cast<void*>(hk_Draw));
  hook_vtable(ctx, Context_DrawIndexed, reinterpret_cast<void*>(hk_DrawIndexed));
  hook_vtable(ctx, Context_DrawInstanced, reinterpret_cast<void*>(hk_DrawInstanced));
  hook_vtable(ctx, Context_DrawIndexedInstanced, reinterpret_cast<void*>(hk_DrawIndexedInstanced));
  hook_vtable(ctx, Context_DrawAuto, reinterpret_cast<void*>(hk_DrawAuto));
  hook_vtable(ctx, Context_DrawIndexedInstancedIndirect, reinterpret_cast<void*>(hk_DrawIndexedInstancedIndirect));
  hook_vtable(ctx, Context_DrawInstancedIndirect, reinterpret_cast<void*>(hk_DrawInstancedIndirect));
  hook_vtable(ctx, Context_Dispatch, reinterpret_cast<void*>(hk_Dispatch));
  hook_vtable(ctx, Context_DispatchIndirect, reinterpret_cast<void*>(hk_DispatchIndirect));
  hook_vtable(ctx, Context_ClearRenderTargetView, reinterpret_cast<void*>(hk_ClearRTV));
  hook_vtable(ctx, Context_ClearDepthStencilView, reinterpret_cast<void*>(hk_ClearDSV));
  hook_vtable(ctx, Context_ClearUnorderedAccessViewFloat, reinterpret_cast<void*>(hk_ClearUAVf));
  hook_vtable(ctx, Context_ClearUnorderedAccessViewUint, reinterpret_cast<void*>(hk_ClearUAVu));
  hook_vtable(ctx, Context_CopyResource, reinterpret_cast<void*>(hk_CopyResource));
  hook_vtable(ctx, Context_CopySubresourceRegion, reinterpret_cast<void*>(hk_CopySubresourceRegion));
  hook_vtable(ctx, Context_ResolveSubresource, reinterpret_cast<void*>(hk_ResolveSubresource));
  hook_vtable(ctx, Context_Map, reinterpret_cast<void*>(hk_Map));
  if (aco::lab_active()) hook_vtable(ctx, Context_GetData, reinterpret_cast<void*>(hk_GetData));
  hook_vtable(ctx, Context_Unmap, reinterpret_cast<void*>(hk_Unmap));
  hook_vtable(ctx, Context_UpdateSubresource, reinterpret_cast<void*>(hk_UpdateSubresource));
  hook_vtable(ctx, Context_ExecuteCommandList, reinterpret_cast<void*>(hk_ExecuteCommandList));
  Microsoft::WRL::ComPtr<ID3D11DeviceContext1> extended;
  if (SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&extended)))) {
    hook_vtable(extended.Get(), Context1_CopySubresourceRegion1, reinterpret_cast<void*>(hk_CopySubresourceRegion1));
    hook_vtable(extended.Get(), Context1_UpdateSubresource1, reinterpret_cast<void*>(hk_UpdateSubresource1));
    hook_vtable(extended.Get(), Context1_ClearView, reinterpret_cast<void*>(hk_ClearView));
    hook_vtable(extended.Get(), Context1_DiscardResource, reinterpret_cast<void*>(hk_DiscardResource));
    hook_vtable(extended.Get(), Context1_DiscardView, reinterpret_cast<void*>(hk_DiscardView));
    hook_vtable(extended.Get(), Context1_DiscardView1, reinterpret_cast<void*>(hk_DiscardView1));
  }
}

// ---- device hooks ----

uint64_t remember(ID3D11DeviceChild* shader, const char* kind, const void* bytes, SIZE_T size) {
  if (!shader || !bytes || size < 20 || memcmp(bytes, "DXBC", 4)) return 0;
  uint64_t h;
  memcpy(&h, static_cast<const uint8_t*>(bytes) + 4, sizeof(h));
  shader->SetPrivateData(kHashTag, sizeof(h), &h);
  if (!g_save_bytecode) return h;
  std::unique_lock lock(g_shaders_mu);
  auto [it, inserted] = g_shaders.try_emplace(h);
  if (inserted) {
    it->second.kind = kind;
    it->second.bytecode.assign(static_cast<const uint8_t*>(bytes), static_cast<const uint8_t*>(bytes) + size);
  }
  return h;
}

template <typename T, const size_t& slot>
HRESULT WINAPI hk_CreateShader(ID3D11Device* dev, const void* bytes, SIZE_T size, ID3D11ClassLinkage* link, T** out) {
  HRESULT hr = orig<decltype(hk_CreateShader<T, slot>)>(dev, slot)(dev, bytes, size, link, out);
  if (SUCCEEDED(hr) && out && *out) {
    const char* kind = std::is_same_v<T, ID3D11VertexShader> ? "vs" : std::is_same_v<T, ID3D11PixelShader> ? "ps" : "cs";
    const uint64_t h = remember(*out, kind, bytes, size);
    if constexpr (std::is_same_v<T, ID3D11PixelShader>) {
      if (h) {
        sr::pixel_shader_created(*out, h);
        anvil11::hdr::shader_created(dev, *out, bytes, size, h);
      }
    }
    if constexpr (std::is_same_v<T, ID3D11ComputeShader>) {
      if (h) sr::compute_shader_created(h);
    }
  }
  return hr;
}

// Only on a recording context's own vtable: SR owns these slots on the immediate context's.
void WINAPI hk_BindTargets(ID3D11DeviceContext* ctx, UINT n, ID3D11RenderTargetView* const* views, ID3D11DepthStencilView* depth) {
  if (observe_hud(ctx)) hdr_hud::bind_targets(ctx, n, views, depth);
  CTX_ORIG(hk_BindTargets, Context_OMSetRenderTargets)(ctx, n, views, depth);
}
void WINAPI hk_BindTargetsAndUavs(ID3D11DeviceContext* ctx, UINT n, ID3D11RenderTargetView* const* views,
                                  ID3D11DepthStencilView* depth, UINT slot, UINT count,
                                  ID3D11UnorderedAccessView* const* uavs, const UINT* counters) {
  if (n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL && observe_hud(ctx)) hdr_hud::bind_targets(ctx, n, views, depth);
  CTX_ORIG(hk_BindTargetsAndUavs, Context_OMSetRenderTargetsAndUnorderedAccessViews)
  (ctx, n, views, depth, slot, count, uavs, counters);
}

HRESULT WINAPI hk_CreateDeferredContext(ID3D11Device* dev, UINT flags, ID3D11DeviceContext** out) {
  HRESULT hr = orig<decltype(hk_CreateDeferredContext)>(dev, Device_CreateDeferredContext)(dev, flags, out);
  if (SUCCEEDED(hr) && out && *out) {
    tag_context(*out, dev);
    hook_context(*out);
#ifdef ANVIL11_STEREO_REPLAY
    aco::rec_install_cb_hooks(*out);
#endif
    hook_vtable(*out, Context_FinishCommandList, reinterpret_cast<void*>(hk_FinishCommandList));
    // The game makes these before our own setup has seen the immediate context.
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> immediate;
    dev->GetImmediateContext(&immediate);
    if (immediate && *reinterpret_cast<void**>(immediate.Get()) != *reinterpret_cast<void**>(*out)) {
      hook_vtable(*out, Context_OMSetRenderTargets, reinterpret_cast<void*>(hk_BindTargets));
      hook_vtable(*out, Context_OMSetRenderTargetsAndUnorderedAccessViews, reinterpret_cast<void*>(hk_BindTargetsAndUavs));
      hdr_hud::watch_binds();
    }
    static std::atomic<int> n{0};
    ACO_LOG("deferred context %d created", ++n);
  }
  return hr;
}

// The render-target and depth inventory: every texture the game can draw into, as it is made.
HRESULT WINAPI hk_CreateTexture2D(ID3D11Device* dev, const D3D11_TEXTURE2D_DESC* d, const D3D11_SUBRESOURCE_DATA* init,
                                  ID3D11Texture2D** out) {
  HRESULT hr = orig<decltype(hk_CreateTexture2D)>(dev, Device_CreateTexture2D)(dev, d, init, out);
  if (SUCCEEDED(hr) && d && out && *out &&
      (d->BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_UNORDERED_ACCESS)))
    ACO_LOG("target %p: %ux%u fmt=%d samples=%u mips=%u array=%u bind=0x%x", static_cast<void*>(*out), d->Width,
            d->Height, d->Format, d->SampleDesc.Count, d->MipLevels, d->ArraySize, d->BindFlags);
  return hr;
}

}  // namespace

std::string hex64(uint64_t v) {
  char buf[17];
  snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(v));
  return buf;
}

uint64_t shader_hash(ID3D11DeviceChild* shader) {
  uint64_t h = 0;
  UINT size = sizeof(h);
  if (!shader || FAILED(shader->GetPrivateData(kHashTag, &size, &h))) return 0;
  return h;
}

std::string shaders(const std::string& kind, const std::string& prefix) {
  const std::wstring dir = aco::out_dir() + L"\\shaders";
  CreateDirectoryW(dir.c_str(), nullptr);
  std::shared_lock lock(g_shaders_mu);
  unsigned written = 0;
  for (const auto& [hash, shader] : g_shaders)
    if (kind == shader.kind && hex64(hash).starts_with(prefix)) write_shader(dir, hash, shader), ++written;
  return std::to_string(written) + " of " + std::to_string(g_shaders.size()) + " shaders written to shaders\\ in the run folder";
}

void configure(bool save_bytecode) { g_save_bytecode = save_bytecode; }

void observe_device(ID3D11Device* dev) {
  hook_vtable(dev, Device_CreateVertexShader,
              reinterpret_cast<void*>(hk_CreateShader<ID3D11VertexShader, Device_CreateVertexShader>));
  hook_vtable(dev, Device_CreatePixelShader,
              reinterpret_cast<void*>(hk_CreateShader<ID3D11PixelShader, Device_CreatePixelShader>));
  hook_vtable(dev, Device_CreateComputeShader,
              reinterpret_cast<void*>(hk_CreateShader<ID3D11ComputeShader, Device_CreateComputeShader>));
  hook_vtable(dev, Device_CreateDeferredContext, reinterpret_cast<void*>(hk_CreateDeferredContext));
  hook_vtable(dev, Device_CreateTexture2D, reinterpret_cast<void*>(hk_CreateTexture2D));
}

void install(ID3D11Device* dev) {
  observe_device(dev);
  ID3D11DeviceContext* ctx = nullptr;
  dev->GetImmediateContext(&ctx);
  g_immediate.store(ctx, std::memory_order_relaxed);
  hook_context(ctx);
#ifdef ANVIL11_STEREO_REPLAY
  stereo::install(ctx);
#endif
  g_owner_device.store(dev, std::memory_order_release);
  ctx->Release();
}

std::string arm(int frames, bool all_cbs) {
  if (frames < 1 || frames > 16) frames = 2;
  if (capturing() || g_pending.load()) return "busy";
  g_pending_all = all_cbs;
  g_pending = frames;
  return "armed";
}

void on_present() {
  uint64_t frame = g_frame.fetch_add(1) + 1;
  int left = g_left.load();
  if (left > 0) {
    record(g_immediate, "{\"op\":\"Present\",\"frame\":" + std::to_string(frame) + "}");
    if (left == 1) {
      g_left = 0;
      g_shadow = false;
      finish();
    } else {
      g_left = left - 1;
    }
    return;
  }
  if (g_shadow.load()) {  // the shadow frame is over: record from here
    std::lock_guard lock(g_mu);
    g_events.clear();
    int n = g_pending.exchange(0);
    g_left = n + 1;  // +1: the first recorded frame begins mid-way for deferred lists
    ACO_LOG("capture %d recording %d frames from frame %llu", g_index, n, (unsigned long long)frame);
    return;
  }
  if (frame % 30 == 0) {
    std::wstring trig = out_dir() + L"\\capture";
    if (GetFileAttributesW(trig.c_str()) != INVALID_FILE_ATTRIBUTES) {
      int n = 2;
      bool all = false;
      if (FILE* f = _wfopen(trig.c_str(), L"r")) {
        char line[64]{}, word[16]{};
        if (fgets(line, sizeof(line), f)) {
          int k = sscanf(line, "%d %15s", &n, word);
          if (k < 1) n = 2;
          all = k == 2 && !strcmp(word, "all");
        }
        fclose(f);
      }
      DeleteFileW(trig.c_str());
      arm(n, all);
    }
  }
  if (g_pending.load() > 0) {
    std::lock_guard lock(g_mu);
    wchar_t name[32];
    swprintf(name, 32, L"\\cap-%03d", ++g_index);
    g_dir = out_dir() + name;
    CreateDirectoryW(g_dir.c_str(), nullptr);
    g_watch.clear();
    if (FILE* f = _wfopen((out_dir() + L"\\cbwatch.txt").c_str(), L"r")) {
      char line[64];
      while (fgets(line, sizeof(line), f)) {
        std::string w(line);
        while (!w.empty() && (w.back() == '\n' || w.back() == '\r' || w.back() == ' ')) w.pop_back();
        if (!w.empty()) g_watch.push_back(w);
      }
      fclose(f);
    }
    g_all_cbs = g_pending_all.load();
    g_cbs.clear();
    g_maps.clear();
    g_events.clear();
    g_deferred.clear();
    g_lists.clear();
    g_used.clear();
    g_dumped.clear();
    g_shadow = true;  // one frame of shadowing first
    ACO_LOG("capture %d armed at frame %llu (%zu cbwatch prefixes%s)", g_index, (unsigned long long)frame,
            g_watch.size(), g_all_cbs ? ", all constant buffers" : "");
  }
}

}  // namespace anvil11::trace

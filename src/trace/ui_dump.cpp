#include "trace/ui_dump.h"

#include <windows.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "core/lab.h"
#include "core/log.h"
#include "world/marker_targets.h"

namespace aco {
std::atomic<bool> g_ui_dump{false};
namespace {
using Microsoft::WRL::ComPtr;
constexpr UINT kBytes = 8 << 20, kVertex = 16;
constexpr UINT kUnknown = 1536;  // vertices kept for a draw whose count only the GPU knows
constexpr UINT kFirstSlot = 69, kSlots = 5;
constexpr int kMinEvery = 4, kSettle = 3;  // presents until the frame's command lists have certainly run
constexpr int kLongAgo = 1 << 20;

struct Texture { UINT w = 0, h = 0, fmt = 0; const void* p = nullptr; };
struct Draw {
  const void* ctx = nullptr;
  std::string op, args;
  uint64_t vs = 0, ps = 0;
  ShaderClass cls = ShaderClass::None;
  Texture tex[kSlots], rt;
  UINT at = 0, vertices = 0, stride = kVertex;
  bool streamed = false;
  int result = -1;  // MarkerDraw, or -1: the markers weren't asked
  MarkerNote note;
};
std::mutex g_mutex;  // everything below that isn't atomic
ComPtr<ID3D11Device> g_dev;
ComPtr<ID3D11Buffer> g_out, g_read;
ComPtr<ID3D11Texture2D> g_picture;
struct Stream { ComPtr<ID3D11GeometryShader> gs; UINT stride = kVertex; };
std::map<uint64_t, Stream> g_streams;  // by vertex shader
std::vector<Draw> g_draws;
std::set<const void*> g_contexts;  // that have drawn UI in this frame
std::set<uint64_t> g_ui_vs;
UINT g_at = 0;
MarkerTarget g_targets[kMaxMarkerSamples];
size_t g_target_count = 0;
int g_index = 0;
std::atomic<int> g_want{0}, g_every{kMinEvery};
std::atomic<int> g_age{-1};  // presents since the frame began, -1 between frames
int g_since = kLongAgo;      // presents since the last one began (the render thread's)

Texture describe(ID3D11View* view) {
  if (!view) return {};
  ComPtr<ID3D11Resource> resource;
  ComPtr<ID3D11Texture2D> texture;
  view->GetResource(&resource);
  if (FAILED(resource.As(&texture))) return {};
  D3D11_TEXTURE2D_DESC d{};
  texture->GetDesc(&d);
  return {d.Width, d.Height, UINT(d.Format), texture.Get()};
}

bool is_ui(ShaderClass c) {
  return c == ShaderClass::UiSprite || c == ShaderClass::UiPlain || c == ShaderClass::UiRichText || c == ShaderClass::UiTourIntro;
}

// A text's vertices come with their place in the text (TEXCOORD1), from which the markers find its origin.
const Stream& stream_of(ID3D11VertexShader* vs, uint64_t hash, bool text) {
  auto [it, fresh] = g_streams.try_emplace(hash);
  const ShaderInfo* info = fresh ? shader_info(vs) : nullptr;
  if (info) {
    const D3D11_SO_DECLARATION_ENTRY entries[]{{0, "SV_Position", 0, 0, 4, 0}, {0, "TEXCOORD", 1, 0, 3, 0}, {0, nullptr, 0, 0, 1, 0}};
    for (const UINT n : {text ? 3u : 1u, 1u}) {
      it->second.stride = n == 1 ? kVertex : 2 * kVertex;
      if (SUCCEEDED(g_dev->CreateGeometryShaderWithStreamOutput(info->bytecode.data(), info->bytecode.size(), entries, n,
                                                                &it->second.stride, 1, D3D11_SO_NO_RASTERIZED_STREAM, nullptr,
                                                                &it->second.gs)))
        break;
    }
  }
  return it->second;
}

// Vertices of a draw of a triangle list, 0 for anything else: `args` as core/ctxhooks writes them.
UINT vertices_of(D3D11_PRIMITIVE_TOPOLOGY topology, const char* op, const char* args) {
  UINT n = 0, instances = 1;
  if (topology != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST) return 0;
  if (strstr(op, "Indirect")) return kUnknown;
  if (sscanf(args, "%u,%u", &n, &instances) < 1) return 0;
  return strstr(op, "Instanced") ? n * instances : n;
}

void write_json(const std::wstring& path, const float* vertices) {
  FILE* f = _wfopen(path.c_str(), L"wb");
  if (!f) return;
  std::map<const void*, int> contexts;
  auto texture = [&](const Texture& t) {
    if (t.w) fprintf(f, "\"%ux%u:%u@%p\"", t.w, t.h, t.fmt, t.p);
    else fputs("null", f);
  };
  fputs("{\"draws\":[", f);
  for (size_t i = 0; i < g_draws.size(); ++i) {
    const Draw& d = g_draws[i];
    const int ctx = contexts.try_emplace(d.ctx, int(contexts.size())).first->second;
    std::string args = d.args;
    std::replace(args.begin(), args.end(), '"', ' ');
    fprintf(f, "%s\n{\"ctx\":%d,\"op\":\"%s\",\"args\":\"%s\",\"vs\":\"%s\",\"ps\":\"%s\",\"class\":\"%s\",\"tex\":[", i ? "," : "",
            ctx, d.op.c_str(), args.c_str(), hex64(d.vs).c_str(), hex64(d.ps).c_str(), shader_class_name(d.cls));
    for (UINT k = 0; k < kSlots; ++k) {
      if (k) fputc(',', f);
      texture(d.tex[k]);
    }
    fputs("],\"rt\":", f);
    texture(d.rt);
    if (d.result >= 0) {
      const auto& s = d.note.step;
      fprintf(f, ",\"marker\":{\"moved\":%s,\"role\":%d,\"record\":%d,\"read\":%d,\"skip\":%s}", d.result ? "true" : "false",
              d.note.role, int(s.record), int(s.read), s.skip ? "true" : "false");
    }
    fputs(",\"tri\":[", f);  // [left, bottom, right, top, w] of each triangle with an area, in the view's -1..1
    bool first = true, has_origin = false;
    const char* plane = "";
    float origin[2]{};
    for (UINT t = 0; d.streamed && t + 3 <= d.vertices; t += 3) {
      const UINT step = d.stride / 4;
      const float* p = vertices + d.at / 4 + t * step;
      if (p[0] == 0 && p[1] == 0 && p[3] == 0) break;  // not written
      float x[3], y[3];
      bool sound = true;
      for (int k = 0; k < 3; ++k) {
        x[k] = p[step * k] / p[step * k + 3], y[k] = p[step * k + 1] / p[step * k + 3];
        sound = sound && std::isfinite(x[k]) && std::isfinite(y[k]);
      }
      if (!sound || std::abs((x[1] - x[0]) * (y[2] - y[0]) - (y[1] - y[0]) * (x[2] - x[0])) < 1e-9f) continue;
      fprintf(f, "%s[%.5f,%.5f,%.5f,%.5f,%.4f]", first ? "" : ",", std::min({x[0], x[1], x[2]}), std::min({y[0], y[1], y[2]}),
              std::max({x[0], x[1], x[2]}), std::max({y[0], y[1], y[2]}), p[3]);
      if (first && step > 4) {  // the first letter's: where the text's origin stands, as in the marker shader
        const float *a = p + 4, *b = a + step, *c = b + step;
        float uu = 0, vv = 0, uv = 0, qu = 0, qv = 0;
        for (int k = 0; k < 3; ++k) {
          const float u = b[k] - a[k], v = c[k] - a[k];
          uu += u * u, vv += v * v, uv += u * v, qu -= a[k] * u, qv -= a[k] * v;
        }
        if (const float det = uu * vv - uv * uv; det > 1e-6f * uu * vv) {
          const float m = (qu * vv - qv * uv) / det, n = (qv * uu - qu * uv) / det;
          origin[0] = x[0] + m * (x[1] - x[0]) + n * (x[2] - x[0]), origin[1] = y[0] + m * (y[1] - y[0]) + n * (y[2] - y[0]);
          has_origin = std::isfinite(origin[0]) && std::isfinite(origin[1]);
          // Which of its coordinates the text is laid out in: the letter's area is largest there.
          const float u[3]{b[0] - a[0], b[1] - a[1], b[2] - a[2]}, v[3]{c[0] - a[0], c[1] - a[1], c[2] - a[2]};
          const float xy = std::abs(u[0] * v[1] - u[1] * v[0]), xz = std::abs(u[0] * v[2] - u[2] * v[0]), yz = std::abs(u[1] * v[2] - u[2] * v[1]);
          plane = xy >= xz && xy >= yz ? "xy" : xz >= yz ? "xz" : "yz";
        }
      }
      first = false;
    }
    fputs("]", f);
    if (has_origin) fprintf(f, ",\"origin\":[%.5f,%.5f],\"plane\":\"%s\"", origin[0], origin[1], plane);
    fputs("}", f);
  }
  fputs("\n],\"targets\":[", f);
  for (size_t i = 0; i < g_target_count; ++i)
    fprintf(f, "%s[%.2f,%.2f,%.2f]", i ? "," : "", g_targets[i].x, g_targets[i].y, g_targets[i].z);
  fputs("]}\n", f);
  fclose(f);
}

void write_picture(ID3D11DeviceContext* ctx, const std::wstring& path) {
  if (!g_picture) return;
  D3D11_TEXTURE2D_DESC d{};
  D3D11_MAPPED_SUBRESOURCE m{};
  g_picture->GetDesc(&d);
  if (FAILED(ctx->Map(g_picture.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
  const bool bgr = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
  std::vector<unsigned char> rgb(size_t(d.Width) * d.Height * 3);
  auto* to = rgb.data();
  for (UINT y = 0; y < d.Height; ++y) {
    auto* from = static_cast<const unsigned char*>(m.pData) + size_t(y) * m.RowPitch;
    for (UINT x = 0; x < d.Width; ++x, from += 4, to += 3) to[0] = from[bgr ? 2 : 0], to[1] = from[1], to[2] = from[bgr ? 0 : 2];
  }
  ctx->Unmap(g_picture.Get(), 0);
  if (FILE* f = _wfopen(path.c_str(), L"wb")) {
    fprintf(f, "P6\n%u %u\n255\n", d.Width, d.Height);
    fwrite(rgb.data(), 1, rgb.size(), f);
    fclose(f);
  }
}

void keep_picture(ID3D11DeviceContext* ctx, IDXGISwapChain* sc) {
  g_picture.Reset();
  ComPtr<ID3D11Texture2D> shown;
  if (!sc || FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&shown)))) return;
  D3D11_TEXTURE2D_DESC d{};
  shown->GetDesc(&d);
  if (d.SampleDesc.Count != 1 || (d.Format != DXGI_FORMAT_R8G8B8A8_UNORM && d.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
                                  d.Format != DXGI_FORMAT_B8G8R8A8_UNORM && d.Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB))
    return;
  d.Usage = D3D11_USAGE_STAGING;
  d.BindFlags = d.MiscFlags = 0;
  d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  d.MipLevels = d.ArraySize = 1;
  if (SUCCEEDED(g_dev->CreateTexture2D(&d, nullptr, &g_picture))) ctx->CopyResource(g_picture.Get(), shown.Get());
}

bool create_buffers() {
  if (g_out && g_read) return true;
  D3D11_BUFFER_DESC b{};
  b.ByteWidth = kBytes;
  b.BindFlags = D3D11_BIND_STREAM_OUTPUT;
  if (FAILED(g_dev->CreateBuffer(&b, nullptr, &g_out))) return false;
  b.BindFlags = 0;
  b.Usage = D3D11_USAGE_STAGING;
  b.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  return SUCCEEDED(g_dev->CreateBuffer(&b, nullptr, &g_read));
}
}  // namespace

void ui_dump_init(ID3D11Device* dev) {
  if (!lab_active()) return;
  {
    std::lock_guard lock(g_mutex);
    if (g_dev) return;
    g_dev = dev;
  }
  lab_verb("uidump", [](const std::vector<std::string>& a, bool& ok) -> std::string {
    if (!a.empty()) {
      const int frames = atoi(a[0].c_str()), every = a.size() > 1 ? atoi(a[1].c_str()) : kMinEvery;
      if (frames < 0 || frames > 1000 || every < kMinEvery) return lab_error(ok, "uidump FRAMES (0..1000) [EVERY (4 or more)]");
      g_every = every;
      g_want = frames;
    }
    std::lock_guard lock(g_mutex);
    return "{\"left\":" + std::to_string(g_want.load() + (g_age.load() >= 0)) + ",\"written\":" + std::to_string(g_index) + "}";
  });
}

int ui_dump_begin(ID3D11DeviceContext* ctx, const char* op, const char* args, ShaderClass c, bool* stream) {
  ComPtr<ID3D11VertexShader> vs;
  ComPtr<ID3D11PixelShader> ps;
  ComPtr<ID3D11GeometryShader> gs;
  ctx->VSGetShader(&vs, nullptr, nullptr);
  if (!vs) return -1;
  Draw d;
  d.vs = shader_hash(vs.Get());
  std::lock_guard lock(g_mutex);
  if (!ui_dumping()) return -1;
  if (is_ui(c)) g_ui_vs.insert(d.vs);
  if (g_ui_vs.count(d.vs)) g_contexts.insert(ctx);
  if (!g_contexts.count(ctx) || g_draws.size() >= 4000) return -1;
  ctx->PSGetShader(&ps, nullptr, nullptr);
  ctx->GSGetShader(&gs, nullptr, nullptr);
  d.ctx = ctx, d.op = op, d.args = args, d.ps = shader_hash(ps.Get()), d.cls = c;
  ID3D11ShaderResourceView* views[kSlots]{};
  ctx->PSGetShaderResources(kFirstSlot, kSlots, views);
  for (UINT i = 0; i < kSlots; ++i) {
    d.tex[i] = describe(views[i]);
    if (views[i]) views[i]->Release();
  }
  ComPtr<ID3D11RenderTargetView> rt;
  ctx->OMGetRenderTargets(1, &rt, nullptr);
  d.rt = describe(rt.Get());
  ID3D11Buffer* bound[4]{};
  ctx->SOGetTargets(4, bound);
  bool taken = gs != nullptr;
  for (auto* b : bound)
    if (b) taken = true, b->Release();
  D3D11_PRIMITIVE_TOPOLOGY topology{};
  ctx->IAGetPrimitiveTopology(&topology);
  const UINT vertices = vertices_of(topology, op, args);
  const Stream none, &stream_out = taken || !vertices ? none : stream_of(vs.Get(), d.vs, c == ShaderClass::UiRichText);
  ID3D11GeometryShader* copy = vertices > (kBytes - g_at) / stream_out.stride ? nullptr : stream_out.gs.Get();
  if (copy) {
    d.at = g_at, d.vertices = vertices, d.streamed = *stream = true;
    d.stride = stream_out.stride;
    g_at += vertices * d.stride;
    ctx->SOSetTargets(1, g_out.GetAddressOf(), &d.at);
    ctx->GSSetShader(copy, nullptr, 0);
    // A stream-output shader made from a vertex shader takes points in DXVK: the list's vertices, one by one.
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
  }
  g_draws.push_back(std::move(d));
  return int(g_draws.size()) - 1;
}

void ui_dump_end(ID3D11DeviceContext* ctx) {
  ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ctx->SOSetTargets(0, nullptr, nullptr);
  ctx->GSSetShader(nullptr, nullptr, 0);
}

void ui_dump_marker(int draw, MarkerDraw result, const MarkerNote& note) {
  std::lock_guard lock(g_mutex);
  if (draw < 0 || size_t(draw) >= g_draws.size()) return;
  g_draws[draw].result = int(result);
  g_draws[draw].note = note;
}

void ui_dump_on_present(IDXGISwapChain* sc) {
  if (g_since < kLongAgo) ++g_since;
  if (g_want <= 0 && g_age < 0) return;
  std::lock_guard lock(g_mutex);
  if (!g_dev) return;
  ComPtr<ID3D11DeviceContext> ctx;
  g_dev->GetImmediateContext(&ctx);
  if (g_age < 0) {  // the next frame is written
    if (g_since < g_every) return;
    if (!create_buffers()) {
      ACO_LOG("uidump: no buffers");
      g_want = 0;
      return;
    }
    static const std::vector<char> zeros(kBytes);
    ctx->UpdateSubresource(g_out.Get(), 0, nullptr, zeros.data(), 0, 0);
    g_draws.clear();
    g_contexts.clear();
    g_at = 0, g_since = 0;
    --g_want;
    g_age = 0;
    g_ui_dump = true;
    return;
  }
  if (g_age++ == 0) {
    g_ui_dump = false;
    keep_picture(ctx.Get(), sc);
    g_target_count = marker_targets_read(g_targets, kMaxMarkerSamples);
  }
  if (g_age < kSettle) return;
  ctx->CopyResource(g_read.Get(), g_out.Get());
  const std::wstring dir = out_dir() + L"\\uidump";
  CreateDirectoryW(dir.c_str(), nullptr);
  wchar_t name[32];
  swprintf(name, 32, L"\\%04d", g_index);
  write_picture(ctx.Get(), dir + name + L".ppm");
  D3D11_MAPPED_SUBRESOURCE m{};
  if (SUCCEEDED(ctx->Map(g_read.Get(), 0, D3D11_MAP_READ, 0, &m))) {  // last: a frame with its .json is complete
    write_json(dir + name + L".json", static_cast<const float*>(m.pData));
    ctx->Unmap(g_read.Get(), 0);
  }
  ++g_index;
  g_age = -1;
}

}  // namespace aco

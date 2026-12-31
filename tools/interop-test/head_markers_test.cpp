// The marker geometry shader (src/stereo/markers.cpp) under the head window, against exact projections
// of a made-up scene, and the level badge with its number with and without it. Build and run: tools/interop-test/head_markers_test.sh
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <windows.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "head/window.h"
#include "stereo/marker_label.h"

using Microsoft::WRL::ComPtr;
using namespace aco::head;
struct F4 { float x, y, z, w; };
struct Targets { UINT count, pad[3]; F4 points[192], drawn[192]; };
struct Camera { F4 z, w, scale, lens, part, move; };
struct Vert { F4 p; };

ComPtr<ID3D11Device> dev;
ComPtr<ID3D11DeviceContext> ctx;
std::string source;
int bad = 0, checks = 0;
constexpr float kNear = .1f;
constexpr UINT W = 960, H = 540;

ComPtr<ID3DBlob> compile(const std::string& s, const char* target) {
  ComPtr<ID3DBlob> code, err;
  if (FAILED(D3DCompile(s.data(), s.size(), "t", nullptr, nullptr, "main", target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err))) {
    std::printf("compile: %s\n", err ? (char*)err->GetBufferPointer() : "?");
    std::exit(1);
  }
  return code;
}

struct Pipe {
  ComPtr<ID3D11GeometryShader> gs;
  ComPtr<ID3D11VertexShader> vs;
  ComPtr<ID3D11InputLayout> il;
} head_pipe, plain_pipe;

Pipe pipe(bool head) {
  Pipe p;
  auto g = compile(std::string(head ? "#define HEAD\n" : "") + "#define PLAIN\n" + source, "gs_5_0");
  const D3D11_SO_DECLARATION_ENTRY e{0, "SV_Position", 0, 0, 4, 0};
  const UINT stride = 16;
  dev->CreateGeometryShaderWithStreamOutput(g->GetBufferPointer(), g->GetBufferSize(), &e, 1, &stride, 1,
                                            D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &p.gs);
  auto v = compile(R"(struct V{float4 p:SV_Position;float4 uv:TEXCOORD0;float4 a:TEXCOORD1;float4 b:TEXCOORD2;
    float4 c:TEXCOORD3;float4 d:TEXCOORD4;uint i:InstanceID;};
    V main(float4 p:POSITION){V v=(V)0;v.p=p;return v;})", "vs_5_0");
  dev->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &p.vs);
  const D3D11_INPUT_ELEMENT_DESC d{"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
  dev->CreateInputLayout(&d, 1, v->GetBufferPointer(), v->GetBufferSize(), &p.il);
  if (!p.gs || !p.vs || !p.il) std::puts("pipeline"), std::exit(1);
  return p;
}

template <class T> ComPtr<ID3D11Buffer> buffer(const T* data, UINT bytes, UINT bind, D3D11_USAGE u = D3D11_USAGE_DEFAULT, UINT cpu = 0) {
  D3D11_BUFFER_DESC d{(bytes + 15) & ~15u, u, bind, cpu, 0, 0};
  D3D11_SUBRESOURCE_DATA s{data, 0, 0};
  ComPtr<ID3D11Buffer> b;
  dev->CreateBuffer(&d, data ? &s : nullptr, &b);
  return b;
}
ComPtr<ID3D11ShaderResourceView> texture(const std::vector<float>& px) {
  D3D11_TEXTURE2D_DESC d{W, H, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0};
  D3D11_SUBRESOURCE_DATA s{px.data(), W * 4, 0};
  ComPtr<ID3D11Texture2D> t;
  ComPtr<ID3D11ShaderResourceView> v;
  dev->CreateTexture2D(&d, &s, &t);
  dev->CreateShaderResourceView(t.Get(), nullptr, &v);
  return v;
}

std::vector<Vert> run(const Pipe& p, const std::vector<Vert>& in, const Targets& t, const Camera& c, ID3D11ShaderResourceView* depth) {
  const UINT n = UINT(in.size()), bytes = n * 16;
  auto vb = buffer(in.data(), bytes, D3D11_BIND_VERTEX_BUFFER), out = buffer<Vert>(nullptr, bytes, D3D11_BIND_STREAM_OUTPUT);
  auto read = buffer<Vert>(nullptr, bytes, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
  ComPtr<ID3D11Buffer> cb[2] = {buffer(&t, sizeof(t), D3D11_BIND_CONSTANT_BUFFER), buffer(&c, sizeof(c), D3D11_BIND_CONSTANT_BUFFER)};
  ID3D11Buffer* cbs[2] = {cb[0].Get(), cb[1].Get()};
  const UINT stride = 16, zero = 0;
  ctx->IASetInputLayout(p.il.Get());
  ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &zero);
  ctx->VSSetShader(p.vs.Get(), nullptr, 0);
  ctx->GSSetShader(p.gs.Get(), nullptr, 0);
  ctx->GSSetConstantBuffers(12, 2, cbs);
  ID3D11ShaderResourceView* views[4] = {nullptr, nullptr, nullptr, depth};
  ctx->GSSetShaderResources(124, 4, views);
  ctx->SOSetTargets(1, out.GetAddressOf(), &zero);
  ctx->Draw(n, 0);
  ctx->SOSetTargets(0, nullptr, nullptr);
  ctx->CopyResource(read.Get(), out.Get());
  D3D11_MAPPED_SUBRESOURCE m{};
  std::vector<Vert> r(n);
  if (SUCCEEDED(ctx->Map(read.Get(), 0, D3D11_MAP_READ, 0, &m))) std::memcpy(r.data(), m.pData, bytes), ctx->Unmap(read.Get(), 0);
  return r;
}

const Lens lens{.7404f, .4165f};
// The game's camera is the origin: x right, y up, z ahead. A wall, the ground, and the character.
struct Scene { float wall = 30, character = 1e9f, cx = 0, cw = .35f; };
float hit(const Scene& s, Vec3 o, Vec3 d) {  // distance ahead along a ray with d.z = 1
  float best = s.wall - o.z;
  if (d.y < 0) best = std::min(best, (-1.6f - o.y) / d.y);
  const float t = s.character - o.z;
  if (t > 0 && std::fabs(o.x + d.x * t - s.cx) < s.cw && std::fabs(o.y + d.y * t + .8f) < .9f) best = std::min(best, t);
  return best;
}

struct View {
  Window w;
  Part part;
  float p0, p5, a, b;
  Vec3 at;  // the camera between the eyes
  explicit View(const Setup& s, Vec3 head) : w(look_through(s, lens, {{head.x - .0315f, head.y, head.z}, {head.x + .0315f, head.y, head.z}, true})), part(part_of(w, lens)) {
    p0 = 2 / (w.right - w.left), p5 = 2 / (w.top - w.bottom);
    a = -(w.right + w.left) / (w.right - w.left), b = -(w.top + w.bottom) / (w.top - w.bottom);
    at = {w.offset.x, w.offset.y, -w.offset.z};
  }
  // Clip position of a world point; eye 0 is the camera between them.
  F4 clip(Vec3 q, int eye) const {
    const float d = q.z - at.z, dv = eye * w.separation;
    return {p0 * (q.x - at.x - dv) + (a + p0 * dv / w.convergence) * d, p5 * (q.y - at.y) + b * d, kNear, d};
  }
  std::vector<float> depth(const Scene& s, int eye) const {
    std::vector<float> px(W * H);
    const float dv = eye * w.separation;
    for (UINT y = 0; y < H; ++y)
      for (UINT x = 0; x < W; ++x) {
        const float nx = (x + .5f) / W * 2 - 1, ny = 1 - (y + .5f) / H * 2;
        const Vec3 d{(nx - a - p0 * dv / w.convergence) / p0, (ny - b) / p5, 1};
        px[y * W + x] = kNear / hit(s, {at.x + dv, at.y, at.z}, d);
      }
    return px;
  }
  Camera camera(int eye, int mode, bool sight) const {  // mode 1: drawn by the moved camera, 2: flat
    const float shift = p0 * eye * w.separation;
    return {{0, 0, 0, -1}, {0, 0, 1 / kNear, 0},
            {mode == 1 ? shift : .01f * eye, shift, 1 / w.convergence, mode == 1 ? 1.f : sight ? 2.f : 0.f},
            {p0, p5, a, b}, {part.w, part.h, float(sight), float(mode)}, {w.offset.x, w.offset.y, w.offset.z, 0}};
  }
};
F4 ndc(F4 c) { return {c.x / c.w, c.y / c.w, 0, 0}; }
F4 centre(const std::vector<Vert>& v) {
  float lx = 1e9f, hx = -1e9f, ly = 1e9f, hy = -1e9f;
  for (auto& q : v) {
    const F4 n = ndc(q.p);
    lx = std::min(lx, n.x), hx = std::max(hx, n.x), ly = std::min(ly, n.y), hy = std::max(hy, n.y);
  }
  return {(lx + hx) / 2, (ly + hy) / 2, hx - lx, hy - ly};
}
void expect(const char* what, F4 got, F4 want, float tolerance) {
  ++checks;
  const float e = std::fmax(std::fabs(got.x - want.x), std::fabs(got.y - want.y));
  if (!(e < tolerance)) ++bad, std::printf("FAIL %s: %.4f %.4f, want %.4f %.4f\n", what, got.x, got.y, want.x, want.y);
}

// The badge and its number as the mod draws them: the badge's quad records its depth, the number reads it.
struct BadgePipe {
  ComPtr<ID3D11GeometryShader> badge, number;
  ComPtr<ID3D11VertexShader> plain, rich;
  ComPtr<ID3D11InputLayout> il;
  ComPtr<ID3D11Buffer> anchors;
  ComPtr<ID3D11ShaderResourceView> view;
};
BadgePipe badge_pipe() {
  BadgePipe p;
  const D3D11_SO_DECLARATION_ENTRY both[] = {{0, "TEXCOORD", 6, 0, 4, 0}, {0, "SV_Position", 0, 0, 4, 1}};
  const UINT strides[] = {16, 16};
  auto g = compile("#define HEAD\n#define LOGO\n#define PLAIN\n" + source, "gs_5_0");
  dev->CreateGeometryShaderWithStreamOutput(g->GetBufferPointer(), g->GetBufferSize(), both, 2, strides, 2,
                                            D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &p.badge);
  const D3D11_SO_DECLARATION_ENTRY position{0, "SV_Position", 0, 0, 4, 0};
  g = compile("#define HEAD\n#define RICH\n#define LEVEL\n" + source, "gs_5_0");
  dev->CreateGeometryShaderWithStreamOutput(g->GetBufferPointer(), g->GetBufferSize(), &position, 1, strides, 1,
                                            D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &p.number);
  auto v = compile(R"(struct V{float4 p:SV_Position;float4 uv:TEXCOORD0;float4 a:TEXCOORD1;float4 b:TEXCOORD2;
    float4 c:TEXCOORD3;float4 d:TEXCOORD4;uint i:InstanceID;};
    V main(float4 p:POSITION){V v=(V)0;v.p=p;return v;})", "vs_5_0");
  dev->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &p.plain);
  v = compile(R"(struct V{float4 p:SV_Position;float4 uv:TEXCOORD0;float4 local:TEXCOORD1;float4 color:COLOR0;
    float4 a:TEXCOORD2;float4 b:TEXCOORD3;float4 c:TEXCOORD4;float4 d:TEXCOORD5;uint i:InstanceID;};
    V main(float4 p:POSITION){V v=(V)0;v.p=p;return v;})", "vs_5_0");
  dev->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &p.rich);
  const D3D11_INPUT_ELEMENT_DESC d{"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
  dev->CreateInputLayout(&d, 1, v->GetBufferPointer(), v->GetBufferSize(), &p.il);
  const std::vector<Vert> zeros(1536);
  p.anchors = buffer(zeros.data(), 1536 * 16, D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_SHADER_RESOURCE);
  D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
  sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER, sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT, sv.Buffer.NumElements = 1536;
  dev->CreateShaderResourceView(p.anchors.Get(), &sv, &p.view);
  if (!p.badge || !p.number || !p.plain || !p.rich || !p.il || !p.view) std::puts("badge pipeline"), std::exit(1);
  return p;
}
void run_badge(const BadgePipe& p, const std::vector<Vert>& badge, const std::vector<Vert>& number, const Targets& t,
               const Camera& c, ID3D11ShaderResourceView* depth, std::vector<Vert>* badge_out, std::vector<Vert>* number_out) {
  ComPtr<ID3D11Buffer> cb[2] = {buffer(&t, sizeof(t), D3D11_BIND_CONSTANT_BUFFER), buffer(&c, sizeof(c), D3D11_BIND_CONSTANT_BUFFER)};
  ID3D11Buffer* cbs[2] = {cb[0].Get(), cb[1].Get()};
  const std::vector<Vert> zeros(1536);
  ctx->UpdateSubresource(p.anchors.Get(), 0, nullptr, zeros.data(), 0, 0);
  const UINT stride = 16, zero[2]{};
  ctx->IASetInputLayout(p.il.Get());
  ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ctx->GSSetConstantBuffers(12, 2, cbs);
  for (const bool text : {false, true}) {
    const auto& in = text ? number : badge;
    const UINT n = UINT(in.size()), bytes = n * 16;
    auto vb = buffer(in.data(), bytes, D3D11_BIND_VERTEX_BUFFER), out = buffer<Vert>(nullptr, bytes, D3D11_BIND_STREAM_OUTPUT);
    auto read = buffer<Vert>(nullptr, bytes, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
    ID3D11ShaderResourceView* views[4] = {nullptr, nullptr, text ? p.view.Get() : nullptr, depth};
    ID3D11Buffer* so[2] = {text ? out.Get() : p.anchors.Get(), text ? nullptr : out.Get()};
    ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, zero);
    ctx->VSSetShader(text ? p.rich.Get() : p.plain.Get(), nullptr, 0);
    ctx->GSSetShader(text ? p.number.Get() : p.badge.Get(), nullptr, 0);
    ctx->SOSetTargets(2, so, zero);
    ctx->GSSetShaderResources(124, 4, views);
    ctx->Draw(n, 0);
    ctx->SOSetTargets(0, nullptr, nullptr);
    ctx->CopyResource(read.Get(), out.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    auto& r = text ? *number_out : *badge_out;
    r.assign(n, {});
    if (SUCCEEDED(ctx->Map(read.Get(), 0, D3D11_MAP_READ, 0, &m))) std::memcpy(r.data(), m.pData, bytes), ctx->Unmap(read.Get(), 0);
    ID3D11ShaderResourceView* none[4]{};
    ctx->GSSetShaderResources(124, 4, none);
  }
}

// A pass of world UI draws, each through the shader and anchors its role gets from MarkerGroup.
struct UiDraw { aco::MarkerRole role; bool sprite; std::vector<Vert> in, out; };
struct UiPipe {
  struct Shader { ComPtr<ID3D11GeometryShader> gs; bool records; };
  Shader badge, number, plain_icon, icon, text, word;
  ComPtr<ID3D11VertexShader> plain_vs, rich_vs, sprite_vs;
  ComPtr<ID3D11Buffer> anchors[3];  // the badge's, the last icon's, the letters of the text being drawn
  ComPtr<ID3D11ShaderResourceView> views[3];
};
UiPipe ui_pipe(const BadgePipe& b) {
  UiPipe p;
  auto make = [](const char* defines, bool records) {
    const D3D11_SO_DECLARATION_ENTRY both[] = {{0, "TEXCOORD", 6, 0, 4, 0}, {0, "SV_Position", 0, 0, 4, 1}};
    const D3D11_SO_DECLARATION_ENTRY position{0, "SV_Position", 0, 0, 4, 0};
    const UINT strides[] = {16, 16};
    auto g = compile(std::string("#define HEAD\n") + defines + source, "gs_5_0");
    UiPipe::Shader s{nullptr, records};
    dev->CreateGeometryShaderWithStreamOutput(g->GetBufferPointer(), g->GetBufferSize(), records ? both : &position, records ? 2 : 1,
                                              strides, records ? 2 : 1, D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &s.gs);
    if (!s.gs) std::puts("ui pipeline"), std::exit(1);
    return s;
  };
  p.badge = make("#define LOGO\n#define PLAIN\n", true), p.number = make("#define RICH\n#define LEVEL\n", false);
  p.plain_icon = make("#define LOGO\n#define ICON\n#define PLAIN\n", true), p.icon = make("#define LOGO\n#define ICON\n", true);
  p.text = make("#define TEXT\n", false);
  {
    const D3D11_SO_DECLARATION_ENTRY box{0, "TEXCOORD", 6, 0, 4, 0};
    const UINT stride = 16;
    auto g = compile("#define HEAD\n#define WORD\n" + source, "gs_5_0");
    dev->CreateGeometryShaderWithStreamOutput(g->GetBufferPointer(), g->GetBufferSize(), &box, 1, &stride, 1, D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &p.word.gs);
    if (!p.word.gs) std::puts("word pipeline"), std::exit(1);
  }
  p.plain_vs = b.plain, p.rich_vs = b.rich;
  auto v = compile(R"(struct V{float4 p:SV_Position;float4 uv:TEXCOORD0;float4 color:COLOR0;float4 a:TEXCOORD1;
    float4 b:TEXCOORD2;float4 c:TEXCOORD3;float4 d:TEXCOORD4;uint i:InstanceID;};
    V main(float4 p:POSITION){V v=(V)0;v.p=p;return v;})", "vs_5_0");
  dev->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &p.sprite_vs);
  const std::vector<Vert> zeros(1536);
  D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
  sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER, sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT, sv.Buffer.NumElements = 1536;
  for (int i = 0; i < 3; ++i) {
    p.anchors[i] = buffer(zeros.data(), 1536 * 16, D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_SHADER_RESOURCE);
    dev->CreateShaderResourceView(p.anchors[i].Get(), &sv, &p.views[i]);
  }
  return p;
}
void run_ui(const UiPipe& p, const BadgePipe& b, std::vector<UiDraw>& draws, const Targets& t, const Camera& c,
            ID3D11ShaderResourceView* depth, bool hud = false) {
  using Role = aco::MarkerRole;
  using Anchor = aco::MarkerGroup::Anchor;
  ComPtr<ID3D11Buffer> cb[2] = {buffer(&t, sizeof(t), D3D11_BIND_CONSTANT_BUFFER), buffer(&c, sizeof(c), D3D11_BIND_CONSTANT_BUFFER)};
  ID3D11Buffer* cbs[2] = {cb[0].Get(), cb[1].Get()};
  const std::vector<Vert> zeros(1536);
  const UINT stride = 16, zero[2]{};
  ctx->IASetInputLayout(b.il.Get());
  ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ctx->GSSetConstantBuffers(12, 2, cbs);
  aco::MarkerGroup group;
  for (auto& d : draws) {
    const auto step = hud ? group.next_hud(d.role) : group.next(d.role);
    d.out = d.in;
    if (step.skip) continue;
    const auto& s = d.role == Role::Badge ? p.badge : d.role == Role::Label || d.role == Role::Level ? p.number : d.role == Role::Text ? p.text
                    : d.sprite ? p.icon : p.plain_icon;
    ++checks;
    if (s.records != (step.record != Anchor::None)) ++bad, std::puts("FAIL ui draw records");
    const int to = step.record == Anchor::Icon;
    if (s.records) ctx->UpdateSubresource(p.anchors[to].Get(), 0, nullptr, zeros.data(), 0, 0);
    const UINT n = UINT(d.in.size()), bytes = n * 16;
    auto vb = buffer(d.in.data(), bytes, D3D11_BIND_VERTEX_BUFFER), out = buffer<Vert>(nullptr, bytes, D3D11_BIND_STREAM_OUTPUT);
    auto read = buffer<Vert>(nullptr, bytes, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
    ID3D11ShaderResourceView* views[4] = {nullptr, nullptr, step.read == Anchor::None ? nullptr : p.views[step.read == Anchor::Icon].Get(), depth};
    ID3D11Buffer* so[2] = {s.records ? p.anchors[to].Get() : out.Get(), s.records ? out.Get() : nullptr};
    ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, zero);
    ctx->VSSetShader(d.role == Role::Label || d.role == Role::Level ? p.rich_vs.Get() : d.role == Role::Text || d.sprite ? p.sprite_vs.Get() : p.plain_vs.Get(), nullptr, 0);
    if (d.role == Role::Text) {  // first the letters' places, then the text
      ctx->UpdateSubresource(p.anchors[2].Get(), 0, nullptr, zeros.data(), 0, 0);
      ctx->GSSetShader(p.word.gs.Get(), nullptr, 0);
      ctx->SOSetTargets(1, p.anchors[2].GetAddressOf(), zero);
      ctx->Draw(n, 0);
      ctx->SOSetTargets(0, nullptr, nullptr);
      views[0] = p.views[2].Get();
    }
    ctx->GSSetShader(s.gs.Get(), nullptr, 0);
    ctx->SOSetTargets(2, so, zero);
    ctx->GSSetShaderResources(124, 4, views);
    ctx->Draw(n, 0);
    ctx->SOSetTargets(0, nullptr, nullptr);
    ctx->CopyResource(read.Get(), out.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(ctx->Map(read.Get(), 0, D3D11_MAP_READ, 0, &m))) std::memcpy(d.out.data(), m.pData, bytes), ctx->Unmap(read.Get(), 0);
    ID3D11ShaderResourceView* none[4]{};
    ctx->GSSetShaderResources(124, 4, none);
  }
}

// A square icon the game placed 2.27 m ahead on its own line to `q`, as one triangle whose box is it.
std::vector<Vec3> icon(Vec3 q, float half) {
  const float t = 2.27f / q.z;
  const Vec3 c{q.x * t, q.y * t, 2.27f};
  return {{c.x - half, c.y - half, c.z}, {c.x + half, c.y - half, c.z}, {c.x - half, c.y + half, c.z}};
}

int main(int argc, char** argv) {
  std::ifstream f(argc > 1 ? argv[1] : "src/stereo/markers.cpp", std::ios::binary);
  std::stringstream ss;
  ss << f.rdbuf();
  source = ss.str();
  const size_t a = source.find("R\"("), b = source.find(")\"", a);
  if (a == std::string::npos || b == std::string::npos) return std::puts("no shader source"), 1;
  source = source.substr(a + 3, b - a - 3);
  if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx)))
    return std::puts("no D3D11 device"), 1;
  head_pipe = pipe(true), plain_pipe = pipe(false);

  Setup mini, life;
  mini.depth = life.depth = .38f;
  life.life_size = true;
  for (const Setup& s : {mini, life})
    for (Vec3 head : {Vec3{0, 0, .6f}, Vec3{.12f, .03f, .6f}, Vec3{-.15f, 0, .6f}, Vec3{.05f, -.06f, .42f}, Vec3{0, .1f, .75f}}) {
      const View v(s, head);
      for (int eye : {-1, 1}) {
        Scene open;
        auto depth = texture(v.depth(open, eye));
        // An icon on a tracked target, among others.
        const Vec3 targets[] = {{3, 1.2f, 25}, {-1.5f, .5f, 9}, {.8f, 0, 14}};
        Targets t{};
        for (Vec3 q : targets) {
          const F4 c = v.clip(q, 0);
          t.points[t.count] = {q.x / q.z / lens.x, q.y / q.z / lens.y, 1 / c.w, 0};
          t.drawn[t.count++] = ndc(c);
        }
        char name[96];
        auto say = [&](const char* what) {
          std::snprintf(name, sizeof(name), "%s, %s, head %.2f %.2f %.2f, eye %d", what, s.life_size ? "life" : "miniature", head.x, head.y, head.z, eye);
          return name;
        };
        for (Vec3 q : targets) {
          std::vector<Vert> in;
          for (Vec3 c : icon(q, .05f)) in.push_back({v.clip(c, eye)});
          const F4 got = centre(run(head_pipe, in, t, v.camera(eye, 1, false), depth.Get()));
          expect(say("tracked icon"), got, ndc(v.clip(q, eye)), .001f);
          expect(say("icon size"), {got.z, got.w, 0, 0}, {.1f / 2.27f / lens.x, .1f / 2.27f / lens.y, 0, 0}, .001f);
        }
        // An unknown target on the wall: found along the game's line of sight.
        const Vec3 q{4, 2, open.wall};
        std::vector<Vert> in;
        for (Vec3 c : icon(q, .05f)) in.push_back({v.clip(c, eye)});
        expect(say("untracked icon"), centre(run(head_pipe, in, Targets{}, v.camera(eye, 1, false), depth.Get())), ndc(v.clip(q, eye)), .004f);
        // The crosshair: flat HUD at the game's centre, on a wall, and past a character beside the line.
        const float flat = .01f * eye * (1 / v.w.convergence - 1);
        const std::vector<Vert> cross{{{-.02f + flat, -.02f, 0, 1}}, {{.02f + flat, -.02f, 0, 1}}, {{-.02f + flat, .02f, 0, 1}}};
        for (float wall : {6.f, 30.f, 400.f}) {
          Scene world{.wall = wall, .character = 4, .cx = -.75f};
          auto d = texture(v.depth(world, eye));
          const Vec3 aim{0, 0, wall};
          expect(say(wall < 10 ? "crosshair 6 m" : wall < 100 ? "crosshair 30 m" : "crosshair 400 m"),
                 centre(run(head_pipe, cross, t, v.camera(eye, 2, true), d.Get())), ndc(v.clip(aim, eye)), .006f);
        }
      }
    }
  // Origins binds an enemy's level badge with whatever texture the previous UI draw left in the next
  // slot. These are what UI draws bound there in captures r36 to r42; 64x64 BC3 is what an edge arrow
  // left under a badge in combat (instance pharos-head, r37).
  auto texture_desc = [](UINT w, UINT h, DXGI_FORMAT fmt) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w, d.Height = h, d.Format = fmt;
    return d;
  };
  auto rule = [](const char* what, bool ok) { ++checks; if (!ok) ++bad, std::printf("FAIL %s\n", what); };
  const auto art = texture_desc(128, 128, DXGI_FORMAT_BC3_UNORM), none = D3D11_TEXTURE2D_DESC{};
  const bool level_badge = aco::marker_badge(true, art);
  rule("badge", level_badge && !aco::marker_badge(false, art) && !aco::marker_badge(true, texture_desc(64, 64, DXGI_FORMAT_BC3_UNORM)));
  for (const auto& left : {none, texture_desc(16, 16, DXGI_FORMAT_BC1_UNORM), texture_desc(128, 128, DXGI_FORMAT_BC1_UNORM),
                           texture_desc(512, 512, DXGI_FORMAT_BC1_UNORM), texture_desc(4, 256, DXGI_FORMAT_BC3_UNORM),
                           texture_desc(64, 8, DXGI_FORMAT_BC4_UNORM), texture_desc(64, 64, DXGI_FORMAT_BC3_UNORM),
                           texture_desc(512, 512, DXGI_FORMAT_BC4_UNORM)}) {
    char what[64];
    std::snprintf(what, sizeof(what), "badge over a leftover %ux%u", left.Width, left.Height);
    rule(what, aco::marker_leads_text(level_badge, false, left));
    // Sprites do sample it: only the logo's own mask makes one a label's background.
    rule("sprite mask", aco::marker_leads_text(false, true, left) == (left.Width == 128) && !aco::marker_leads_text(false, false, left));
  }
  // The badge and its number (one or two digits), drawn on the game's icon plane towards an enemy that
  // is near, far or behind a wall: they move as one in both eyes.
  const BadgePipe badges = badge_pipe();
  constexpr float kBadgePlane = 2.63f;  // where the number skipped by the mod sat in the player's screenshot
  auto quad = [&](std::vector<Vert>& out, auto clip, Vec3 c, float x, float half) {
    const Vec3 q[4] = {{c.x + x - half, c.y - half, c.z}, {c.x + x + half, c.y - half, c.z},
                       {c.x + x - half, c.y + half, c.z}, {c.x + x + half, c.y + half, c.z}};
    for (int k : {0, 1, 2, 2, 1, 3}) out.push_back({clip(q[k])});
  };
  auto check_badge = [&](const char* what, auto clip, Vec3 q, const Targets& t, const Camera& c, ID3D11ShaderResourceView* d) {
    const float s = kBadgePlane / q.z;
    const Vec3 at{q.x * s, q.y * s, kBadgePlane};
    std::vector<Vert> badge, one, two, out, text;
    for (int layer = 0; layer < 2; ++layer) quad(badge, clip, at, 0, .04f);
    quad(one, clip, at, 0, .012f);
    quad(two, clip, at, -.012f, .012f), quad(two, clip, at, .012f, .012f);
    for (const auto* number : {&one, &two}) {
      run_badge(badges, badge, *number, t, c, d, &out, &text);
      expect(what, centre(text), centre(out), .0005f);
    }
    return F4{centre(out).x, centre(one).x, 0, 0};  // the badge, and its number left where the game drew it
  };
  constexpr float kEye = .0325f, kConvergence = 4;
  for (const Vec3 q : {Vec3{0, 1.2f, 3}, Vec3{-.6f, 1, 5}, Vec3{0, 3.3f, 14}, Vec3{4, 2, 25}, Vec3{-20, 5, 80}})
    for (const float wall : {6.5f, 200.f}) {
      F4 seen[2];
      for (int eye : {-1, 1}) {
        const float dv = eye * kEye, p0 = 1 / lens.x, p5 = 1 / lens.y;
        auto clip = [&](Vec3 v) { return F4{p0 * (v.x - dv) + p0 * dv / kConvergence * v.z, p5 * v.y, kNear, v.z}; };
        const std::vector<float> flat(W * H, kNear / wall);
        Targets t{};
        t.count = 1, t.points[0] = {q.x / q.z * p0, q.y / q.z * p5, 1 / q.z, 0};
        const Camera c{{0, 0, 0, -1}, {0, 0, 1 / kNear, 0}, {p0 * dv, p0 * dv, 1 / kConvergence, 1}, {}, {}, {}};
        char what[96];
        std::snprintf(what, sizeof(what), "number in badge, enemy %.0f m, wall %.1f m, eye %d", q.z, wall, eye);
        seen[eye > 0] = check_badge(what, clip, q, t, c, texture(flat).Get());
      }
      // The player's screenshot: an enemy behind a wall. Skipped, the number was 9.5 px (of 1920) off, inwards.
      if (q.x == 0 && q.z == 14 && wall < 10)
        for (int e = 0; e < 2; ++e)
          expect("skipped number as reported", {(seen[e].y - seen[e].x) * 960, 0, 0, 0}, {e ? -9.45f : 9.45f, 0, 0, 0}, 1.5f);
    }
  for (const Setup& s : {mini, life})
    for (Vec3 head : {Vec3{0, 0, .6f}, Vec3{.12f, .03f, .6f}, Vec3{-.15f, 0, .6f}}) {
      const View v(s, head);
      for (int eye : {-1, 1})
        for (const Vec3 q : {Vec3{.8f, 0, 14}, Vec3{-1.5f, .5f, 9}}) {
          Targets t{};
          const F4 c = v.clip(q, 0);
          t.count = 1, t.points[0] = {q.x / q.z / lens.x, q.y / q.z / lens.y, 1 / c.w, 0}, t.drawn[0] = ndc(c);
          check_badge("number in badge, head window", [&](Vec3 p) { return v.clip(p, eye); }, q, t, v.camera(eye, 1, false),
                      texture(v.depth({}, eye)).Get());
        }
    }
  // An enemy's whole widget as the game draws it (capture r37): badge, number, icon, health bar, key
  // plate, "Assassinate". An alerted enemy has a "!" after the icon (dump r20 on pharos-hang). A depth edge runs through the lettering. Everything moves by the badge's shift.
  const UiPipe ui = ui_pipe(badges);
  using Role = aco::MarkerRole;
  auto moved = [](const UiDraw& d, float* lo, float* hi) {
    *lo = 1e9f, *hi = -1e9f;
    for (size_t i = 0; i < std::min<size_t>(d.in.size(), d.role == Role::Text ? 66 : 6); ++i) {
      const float x = d.out[i].p.x / d.out[i].p.w - d.in[i].p.x / d.in[i].p.w;
      *lo = std::fmin(*lo, x), *hi = std::fmax(*hi, x);
    }
  };
  // Parts lie at the offsets measured in the game, in NDC from the badge: x of 960 px, y of 1080.
  auto part = [&](Role role, bool sprite, auto clip, Vec3 at, float x, float y, float half, int glyphs = 1) {
    UiDraw d{role, sprite, {}, {}};
    const float ux = at.z * lens.x, uy = at.z * lens.y;
    for (int g = 0; g < glyphs; ++g) quad(d.in, clip, {at.x, at.y + y * uy, at.z}, (x + g * .013f) * ux, half * ux);
    // The game draws an icon as two triangles and 62 empty ones at its corner.
    if (role == Role::Icon || role == Role::Badge)
      for (const Vert corner = d.in[2]; d.in.size() < 64 * 3;) d.in.push_back(corner);
    return d;
  };
  auto widget = [&](std::vector<UiDraw>& to, auto clip, Vec3 q, bool prompt, bool alert = false) {
    const float s = kBadgePlane / q.z;
    const Vec3 at{q.x * s, q.y * s, kBadgePlane};
    for (int layer = 0; layer < 2; ++layer) to.push_back(part(Role::Badge, false, clip, at, 0, 0, .02f));
    to.push_back(part(Role::Level, false, clip, at, 0, 0, .005f));
    to.push_back(part(Role::Icon, false, clip, at, 0, 0, .01f));
    if (alert) to.push_back(part(Role::Level, false, clip, at, 0, 0, .009f));
    for (int bar = 0; bar < 5; ++bar) to.push_back(part(Role::Icon, true, clip, at, 0, -.05f, .03f));
    if (!prompt) return;
    to.push_back(part(Role::Icon, false, clip, at, .0125f, .045f, .01f));
    to.push_back(part(Role::Text, false, clip, at, .03f, .045f, .006f, 11));
  };
  auto together = [&](const char* what, const std::vector<UiDraw>& draws, size_t first, size_t last) {
    float lo, hi, a, b;
    moved(draws[first], &lo, &hi);
    for (size_t i = first + 1; i < last; ++i) moved(draws[i], &a, &b), lo = std::fmin(lo, a), hi = std::fmax(hi, b);
    expect(what, {hi - lo, 0, 0, 0}, {}, .0002f);
    return lo;
  };
  for (const Vec3 q : {Vec3{0, 1.2f, 6}, Vec3{-.6f, 1, 9}, Vec3{2, 2, 25}})
    for (int eye : {-1, 1}) {
      const float dv = eye * kEye, p0 = 1 / lens.x, p5 = 1 / lens.y;
      auto clip = [&](Vec3 v) { return F4{p0 * (v.x - dv) + p0 * dv / kConvergence * v.z, p5 * v.y, kNear, v.z}; };
      const Camera c{{0, 0, 0, -1}, {0, 0, 1 / kNear, 0}, {p0 * dv, p0 * dv, 1 / kConvergence, 1}, {}, {}, {}};
      const float x = q.x / q.z * p0, y = q.y / q.z * p5;
      std::vector<float> edge(W * H, kNear / 200);  // 3 m away from the middle of the lettering on, and left of the badge's middle
      for (int i = 0; i < W * H; ++i)
        if (const float at = (i % W + .5f) / W * 2 - 1; at > x + .09f || at < x - .01f) edge[i] = kNear / 3;
      auto depth = texture(edge);
      Targets t{};
      t.count = 1, t.points[0] = {x, y, 1 / q.z, 0};
      std::vector<UiDraw> draws;
      widget(draws, clip, q, true);
      run_ui(ui, badges, draws, t, c, depth.Get());
      const float own = together("enemy widget moves as one", draws, 0, draws.size());
      expect("at the enemy's depth", {own, 0, 0, 0}, {p0 * dv * (1 / kBadgePlane - 1 / q.z), 0, 0, 0}, .0005f);
      std::vector<UiDraw> alerted;  // two of them close together, as in the dump
      widget(alerted, clip, q, false, true);
      const size_t one = alerted.size();
      widget(alerted, clip, {q.x + .02f * q.z, q.y, q.z}, false, true);
      run_ui(ui, badges, alerted, t, c, depth.Get());
      expect("at the enemy's depth, alerted", {together("alerted enemy moves as one", alerted, 0, one), 0, 0, 0}, {own, 0, 0, 0}, .0002f);
      together("the other alerted enemy", alerted, one, alerted.size());
      // Without a badge ("Loot"): the text keeps its key plate's depth.
      std::vector<UiDraw> loot(draws.end() - 2, draws.end());
      run_ui(ui, badges, loot, t, c, depth.Get());
      together("prompt without a badge", loot, 0, 2);
      // A marker's distance stands under its icon; its frame comes last (dump r21 on pharos-hang).
      const float m = kBadgePlane / q.z;
      const Vec3 spot{q.x * m, q.y * m, kBadgePlane};
      std::vector<UiDraw> marker{part(Role::Icon, false, clip, spot, 0, 0, .03f), part(Role::Text, false, clip, spot, -.02f, -.06f, .006f, 4),
                                 part(Role::Icon, true, clip, spot, 0, 0, .022f)};
      run_ui(ui, badges, marker, t, c, depth.Get());
      together("a marker and its distance", marker, 0, 3);
      // A second enemy's widget beside and half over the first: each keeps its own depth.
      const Vec3 near_q{(q.x / q.z + .04f * lens.x) * 4, q.y / q.z * 4, 4};
      t.count = 2, t.points[1] = {near_q.x / near_q.z * p0, near_q.y / near_q.z * p5, 1 / near_q.z, 0};
      auto open = texture(std::vector<float>(W * H, kNear / 200));
      std::vector<UiDraw> pair;
      widget(pair, clip, q, true);
      const size_t half = pair.size();
      widget(pair, clip, near_q, true);
      run_ui(ui, badges, pair, t, c, open.Get());
      const float first = together("first of two enemies", pair, 0, half), second = together("second of two enemies", pair, half, pair.size());
      expect("two enemies, two depths", {second - first, 0, 0, 0}, {p0 * dv * (1 / q.z - 1 / near_q.z), 0, 0, 0}, .001f);
      // Another icon after the badge, away from it, moves as it does alone.
      const float s = kBadgePlane / q.z;
      const Vec3 at{q.x * s, q.y * s, kBadgePlane};
      std::vector<UiDraw> alone{part(Role::Icon, true, clip, at, .25f, .1f, .02f)}, after;
      widget(after, clip, q, false);
      after.push_back(alone[0]);
      run_ui(ui, badges, alone, t, c, depth.Get()), run_ui(ui, badges, after, t, c, depth.Get());
      expect("unrelated icon", ndc(after.back().out[0].p), ndc(alone[0].out[0].p), 1e-6f);
    }
  for (Vec3 head : {Vec3{0, 0, .6f}, Vec3{.12f, .03f, .6f}, Vec3{-.15f, 0, .6f}}) {
    const View v(mini, head);
    for (int eye : {-1, 1}) {
      const Vec3 q{.8f, 0, 14};
      Targets t{};
      const F4 c = v.clip(q, 0);
      t.count = 1, t.points[0] = {q.x / q.z / lens.x, q.y / q.z / lens.y, 1 / c.w, 0}, t.drawn[0] = ndc(c);
      std::vector<UiDraw> draws;
      widget(draws, [&](Vec3 p) { return v.clip(p, eye); }, q, true);
      run_ui(ui, badges, draws, t, v.camera(eye, 1, false), texture(v.depth({}, eye)).Get());
      together("enemy widget, head window", draws, 0, draws.size());
    }
  }
  // A quest's distance, whichever is drawn first: one piece with its icon if the target is known, and with an unknown one the
  // whole word on the glass where the game put it. Without the window, and with it where the person sat on 30 December (a word fell
  // apart, its letters far below the icon); the depth edge runs through the letters.
  for (int sat = -1; sat < 5; ++sat) {
    const Vec3 heads[]{{0, 0, .6f}, {.06f, .065f, .77f}, {.165f, .06f, .81f}, {-.15f, 0, .5f}, {.12f, -.05f, .9f}};
    const View v(mini, heads[std::max(sat, 0)]);
    for (int eye : {-1, 1})
      for (const Vec3 q : {Vec3{20, 3, 569}, Vec3{-6, .5f, 40}, Vec3{.3f, .2f, 7}}) {
        const float dv = eye * kEye, p0 = 1 / lens.x, p5 = 1 / lens.y;
        auto clip = [&](Vec3 p) {
          return sat >= 0 ? v.clip(p, eye) : F4{p0 * (p.x - dv) + p0 * dv / kConvergence * p.z, p5 * p.y, kNear, p.z};
        };
        const Camera c = sat >= 0 ? v.camera(eye, 1, false) : Camera{{0, 0, 0, -1}, {0, 0, 1 / kNear, 0}, {p0 * dv, p0 * dv, 1 / kConvergence, 1}, {}, {}, {}};
        const F4 middle = sat >= 0 ? v.clip(q, 0) : F4{q.x * p0, q.y * p5, kNear, q.z};
        Targets known{};
        known.count = 1, known.points[0] = {q.x / q.z / lens.x, q.y / q.z / lens.y, 1 / middle.w, 0}, known.drawn[0] = ndc(middle);
        std::vector<float> px(W * H, kNear / 300);
        const float s = 2.27f / q.z;
        const Vec3 at{q.x * s, q.y * s, 2.27f};
        const F4 place = ndc(clip(at));
        for (int i = 0; i < W * H; ++i)
          if ((i % W + .5f) / W * 2 - 1 > place.x && 1 - (i / W + .5f) / H * 2 < place.y - .02f) px[i] = kNear / 2.5f;  // under the icon
        auto edge = texture(px);
        const UiDraw icon = part(Role::Icon, false, clip, at, 0, 0, .03f), text = part(Role::Text, false, clip, at, -.017f, -.058f, .006f, 4),
                     frame = part(Role::Icon, true, clip, at, 0, 0, .022f), other = part(Role::Icon, true, clip, at, .3f, .2f, .02f);
        auto spread = [&](const UiDraw& a) {  // of the vertices, how far each letter leaves its place in the word
          float worst = 0;
          const float k = (a.out[1].p.x / a.out[1].p.w - a.out[0].p.x / a.out[0].p.w) / (a.in[1].p.x / a.in[1].p.w - a.in[0].p.x / a.in[0].p.w);
          for (size_t i = 6; i < a.in.size(); ++i) {
            const F4 o = ndc(a.out[i].p), o0 = ndc(a.out[0].p), n = ndc(a.in[i].p), n0 = ndc(a.in[0].p);
            worst = std::fmax(worst, std::fmax(std::fabs(o.x - o0.x - k * (n.x - n0.x)), std::fabs(o.y - o0.y - k * (n.y - n0.y))));
          }
          return worst;
        };
        auto under = [&](const UiDraw& t, const UiDraw& i) {  // the text's middle from its icon's, in the game's view
          auto box = [&](const UiDraw& d, size_t n) { std::vector<Vert> o(d.out.begin(), d.out.begin() + n); return centre(o); };
          const F4 a = box(t, t.out.size()), b = box(i, 6), a0 = centre(t.in), b0 = centre({i.in.begin(), i.in.begin() + 6});
          const float k = sat >= 0 ? (i.out[1].p.x / i.out[1].p.w - i.out[0].p.x / i.out[0].p.w) / (i.in[1].p.x / i.in[1].p.w - i.in[0].p.x / i.in[0].p.w) : 1;
          return F4{a.x - b.x - k * (a0.x - b0.x), a.y - b.y - k * (a0.y - b0.y), 0, 0};
        };
        std::vector<std::vector<UiDraw>> orders{{icon, text, frame}, {text, icon, frame}, {other, text, icon}, {text, frame}};
        char what[128];
        for (size_t o = 0; o < orders.size(); ++o) {
          auto& d = orders[o];
          run_ui(ui, badges, d, known, c, edge.Get());
          std::snprintf(what, sizeof what, "distance order %zu, sat %d, eye %d, %.0f m", o, sat, eye, q.z);
          const size_t word = o == 0 || o == 2 ? 1 : 0;
          expect(what, {spread(d[word]), 0, 0, 0}, {}, .0002f);
          expect(what, under(d[word], d[o == 0 ? 0 : o == 2 ? 2 : 1]), {}, .002f);
        }
        std::vector<UiDraw> lone{text};
        run_ui(ui, badges, lone, Targets{}, c, edge.Get());
        std::snprintf(what, sizeof what, "text alone lies on the glass, sat %d, eye %d", sat, eye);
        expect(what, {spread(lone[0]), 0, 0, 0}, {}, .0002f);
        // Where the game draws it in 2D.
        const Vec3 mid{at.x + (-.017f + .0195f) * at.z * lens.x, at.y - .058f * at.z * lens.y, at.z};
        const F4 flat{mid.x / mid.z / lens.x, mid.y / mid.z / lens.y, 0, 0};
        const F4 got = centre(lone[0].out);
        expect(what, {got.x, got.y, 0, 0}, flat, .0005f);
      }
  }
  // Without the head window nothing changes but the last bit of rounding.
  std::srand(1);
  auto rnd = [](float l, float h) { return l + (h - l) * std::rand() / RAND_MAX; };
  const View v(mini, {0, 0, .6f});
  auto depth = texture(v.depth({}, 1));
  for (int i = 0; i < 400; ++i) {
    Camera c = v.camera(i & 1 ? 1 : -1, 1, false);
    c.scale.w = float(i % 5 + 1);
    c.lens = c.part = c.move = {};
    Targets t{};
    for (t.count = 0; t.count < 20; ++t.count) t.points[t.count] = {rnd(-1, 1), rnd(-1, 1), rnd(0, .4f), rnd(0, .1f)};
    const F4 at = t.points[i % 20];
    std::vector<Vert> in;
    const float w = rnd(1, 10);
    for (int k = 0; k < 3; ++k) in.push_back({{(at.x + rnd(-.05f, .05f)) * w, (at.y + rnd(-.05f, .05f)) * w, 0, w}});
    auto a1 = run(head_pipe, in, t, c, depth.Get()), b1 = run(plain_pipe, in, t, c, depth.Get());
    float worst = 0;
    for (size_t k = 0; k < a1.size(); ++k)
      worst = std::fmax(worst, std::fmax(std::fabs(a1[k].p.x - b1[k].p.x), std::fabs(a1[k].p.y - b1[k].p.y)) / w);
    ++checks;
    if (worst > 1e-6f) ++bad, std::printf("FAIL off differs (%d) by %g\n", i, worst);
  }
  // Origins' flat HUD over a depth edge: nothing leaves its plane, whatever the game draws and in whatever order. Places
  // are from a player's screenshot (156 m and 490 m) and a live dump (4810 m), in NDC.
  for (int eye : {-1, 1}) {
    const float p0 = 1 / lens.x, dv = eye * kEye;
    std::vector<float> edge(W * H, kNear / 200);
    for (int i = 0; i < W * H; ++i)
      if (const float at = (i % W + .5f) / W * 2 - 1; at > .335f || (at > -.79f && at < 0)) edge[i] = kNear / 2;
    auto split = texture(edge);
    const Camera flat{{0, 0, 0, -1}, {0, 0, 1 / kNear, 0}, {0, p0 * dv, 1 / kConvergence, 0}, {}, {}, {}};
    Targets t{};
    t.count = 2, t.points[0] = {-3, .3f, 1 / 40.f, 0}, t.points[1] = {1.4f, 3.2f, 1 / 156.f, 0};  // both off the screen
    auto hud = [](Role role, bool sprite, float x, float y, float half, int glyphs = 1) {
      UiDraw d{role, sprite, {}, {}};
      for (int g = 0; g < glyphs; ++g)
        for (int k : {0, 1, 2, 2, 1, 3})
          d.in.push_back({{(x + g * .011f + (k & 1 ? half : -half)) * 2.5f, (y + (k & 2 ? half : -half)) * 2.5f, 0, 2.5f}});
      return d;
    };
    const UiDraw arrow = hud(Role::Ordinary, true, .322f, .851f, .03f), frame = hud(Role::Bracket, true, .32f, .776f, .03f),
                 disc = hud(Role::Icon, false, .306f, .776f, .016f), range = hud(Role::Ordinary, true, .287f, .707f, .006f, 5);
    const UiDraw quest_arrow = hud(Role::Ordinary, true, -.797f, -.085f, .03f), quest = hud(Role::Bracket, true, -.786f, -.083f, .016f),
                 quest_range = hud(Role::Ordinary, true, -.741f, -.083f, .006f, 5);
    std::vector<std::vector<UiDraw>> huds{
        {arrow, frame, disc, range}, {arrow, disc, frame, range}, {disc, frame, arrow, range}, {arrow, range, frame, disc},
        {quest_arrow, quest, quest_range}, {quest_arrow, quest_range, quest},
        {arrow, frame, quest_arrow, disc, quest, range, quest_range},  // two markers, drawn mixed
        // Compass range, tick and icon, a completed quest's name, the adrenaline bar, the level badge.
        {arrow, range, hud(Role::Ordinary, true, -.207f, .82f, .006f, 4), hud(Role::Icon, true, -.222f, .82f, .01f), hud(Role::Icon, false, -.203f, .88f, .02f)},
        {quest_arrow, hud(Role::Ordinary, true, -.8f, .1f, .012f, 14), hud(Role::Ordinary, true, 0, -.867f, .1f, 3), hud(Role::Bracket, true, -.13f, -.82f, .03f)},
        {hud(Role::Logo, true, .943f, .868f, .02f), hud(Role::Badge, false, .943f, .868f, .02f), hud(Role::Label, false, .938f, .875f, .006f, 2)}};
    for (auto& draws : huds) {
      run_ui(ui, badges, draws, t, flat, split.Get(), true);
      for (const auto& d : draws) {
        float lo, hi;
        moved(d, &lo, &hi);
        expect("stays on the HUD", {lo, hi, 0, 0}, {}, 1e-6f);
      }
    }
  }
  aco::MarkerGroup empty;
  rule("a \"!\" without a badge stays", empty.next(Role::Level).skip && (empty.next(Role::Icon), empty.next(Role::Level).skip));
  empty.next(Role::Badge), empty.next(Role::Icon);
  rule("a distance after a badge's icon stays", empty.next(Role::Label).skip);
  rule("the crosshair still leaves the HUD", !aco::MarkerGroup::next_hud(Role::Reticle).skip);
  std::printf("%s: %d of %d checks failed\n", bad ? "FAILED" : "ok", bad, checks);
  return bad != 0;
}

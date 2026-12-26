// The marker geometry shader (src/stereo/markers.cpp) under the head window, against exact projections
// of a made-up scene. Build and run: tools/interop-test/head_markers_test.sh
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
  // Without the head window nothing changes but the last bit of rounding.
  std::srand(1);
  auto rnd = [](float l, float h) { return l + (h - l) * std::rand() / RAND_MAX; };
  const View v(mini, {0, 0, .6f});
  auto depth = texture(v.depth({}, 1));
  for (int i = 0; i < 400; ++i) {
    Camera c = v.camera(i & 1 ? 1 : -1, 1, false);
    c.scale.w = float(i % 7 - 1);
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
  std::printf("%s: %d of %d checks failed\n", bad ? "FAILED" : "ok", bad, checks);
  return bad != 0;
}

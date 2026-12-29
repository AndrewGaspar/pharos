// Odyssey's markers: which part of a label takes whose depth (OdysseyGroup, stereo/marker_label.h) with the real shader
// (src/stereo/markers.cpp, CHAIN), on made-up scenes with depth edges through the lettering, and on UI draws recorded in the
// game if a file of them is given (tools/interop-test/odyssey_markers_test.sh writes it from marker-look's frames).
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "stereo/marker_label.h"

using Microsoft::WRL::ComPtr;
using aco::MarkerRole;
using aco::OdysseyGroup;
using Anchor = aco::MarkerGroup::Anchor;
struct F4 { float x, y, z, w; };
struct Vert { F4 p; float local[3]; };
struct Targets { UINT count = 0, pad[3]{}; F4 points[192]{}, drawn[192]{}; };
struct Camera { F4 z, w, scale, lens, part, move; };
ComPtr<ID3D11Device> dev;
ComPtr<ID3D11DeviceContext> ctx;
int bad = 0, checks = 0;
bool upright = true;  // Odyssey lays its texts out in x and z (vertex shaders 09703824, d0a1f529: the atlas scale comes from local.xz)
float origin = 0;  // where a text's origin lies in it, 0 left to 1 right: the recording doesn't say
constexpr float kNear = .1f, kM00 = 1.206f, kEye = .0325f, kPlane = .25f;  // 1 / convergence
constexpr UINT W = 960, H = 540, kAnchors = 1536;

void check(const char* what, bool ok, float value = 0) {
  ++checks;
  if (!ok && ++bad < 40) std::printf("FAIL %s (%g)\n", what, value);
}
ComPtr<ID3DBlob> compile(const std::string& s, const char* target) {
  ComPtr<ID3DBlob> code, err;
  if (FAILED(D3DCompile(s.data(), s.size(), "t", nullptr, nullptr, "main", target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err)))
    std::printf("compile: %s\n", err ? (char*)err->GetBufferPointer() : "?"), std::exit(1);
  return code;
}
ComPtr<ID3D11Buffer> buffer(const void* data, UINT bytes, UINT bind, D3D11_USAGE u = D3D11_USAGE_DEFAULT, UINT cpu = 0) {
  D3D11_BUFFER_DESC d{(bytes + 15) & ~15u, u, bind, cpu, 0, 0};
  std::vector<char> room(d.ByteWidth);
  if (data) std::memcpy(room.data(), data, bytes);
  D3D11_SUBRESOURCE_DATA s{room.data(), 0, 0};
  ComPtr<ID3D11Buffer> b;
  dev->CreateBuffer(&d, u == D3D11_USAGE_STAGING ? nullptr : &s, &b);
  return b;
}

enum Kind { kSprite, kTwoColors, kRich };
struct Pipe { ComPtr<ID3D11VertexShader> vs; ComPtr<ID3D11GeometryShader> alone, leads; };
Pipe pipes[3];
ComPtr<ID3D11InputLayout> layout;
ComPtr<ID3D11Buffer> anchors[2];
ComPtr<ID3D11ShaderResourceView> anchor_views[2];

void make_pipes(const std::string& source) {
  const char* defines[] = {"", "#define TWO_COLORS\n", "#define RICH\n"};
  const char* fields[] = {"float4 uv:TEXCOORD0;float4 color:COLOR0;float4 a:TEXCOORD1;float4 b:TEXCOORD2;float4 c:TEXCOORD3;float4 d:TEXCOORD4;",
                          "float4 uv:TEXCOORD0;float4 color:COLOR0;float4 second:COLOR1;float4 a:TEXCOORD1;float4 b:TEXCOORD2;float4 c:TEXCOORD3;float4 d:TEXCOORD4;",
                          "float4 uv:TEXCOORD0;float4 local:TEXCOORD1;float4 color:COLOR0;float4 a:TEXCOORD2;float4 b:TEXCOORD3;float4 c:TEXCOORD4;float4 d:TEXCOORD5;"};
  for (int k = 0; k < 3; ++k) {
    auto v = compile(std::string("struct V{float4 p:SV_Position;") + fields[k] + "uint i:InstanceID;};V main(float4 p:POSITION,float3 l:LOCAL){V v=(V)0;v.p=p;" +
                         (k == kRich ? "v.local.xyz=l;" : "") + "return v;}", "vs_5_0");
    dev->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &pipes[k].vs);
    if (!k) {
      const D3D11_INPUT_ELEMENT_DESC d[] = {{"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
                                            {"LOCAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0}};
      dev->CreateInputLayout(d, 2, v->GetBufferPointer(), v->GetBufferSize(), &layout);
    }
    for (const bool leads : {false, true}) {
      const D3D11_SO_DECLARATION_ENTRY both[] = {{0, "TEXCOORD", 6, 0, 4, 0}, {0, "SV_Position", 0, 0, 4, 1}}, position{0, "SV_Position", 0, 0, 4, 0};
      const UINT strides[] = {16, 16};
      auto g = compile(std::string("#define CHAIN\n") + (leads ? "#define LOGO\n" : "") + defines[k] + source, "gs_5_0");
      dev->CreateGeometryShaderWithStreamOutput(g->GetBufferPointer(), g->GetBufferSize(), leads ? both : &position, leads ? 2 : 1, strides,
                                                leads ? 2 : 1, D3D11_SO_NO_RASTERIZED_STREAM, nullptr, leads ? &pipes[k].leads : &pipes[k].alone);
    }
    if (!pipes[k].vs || !pipes[k].alone || !pipes[k].leads) std::puts("pipeline"), std::exit(1);
  }
  D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
  sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER, sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT, sv.Buffer.NumElements = kAnchors;
  for (int i = 0; i < 2; ++i) {
    anchors[i] = buffer(nullptr, kAnchors * 16, D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_SHADER_RESOURCE);
    dev->CreateShaderResourceView(anchors[i].Get(), &sv, &anchor_views[i]);
  }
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

struct Box { float l, b, r, t; };
struct Draw {
  Kind kind;
  MarkerRole role;
  std::vector<Box> boxes;  // one a triangle, as the dump has them, in the view between the eyes
  float w = 2.1f;
  int group = 0;           // what must move as one
  bool screen = false;     // the flat HUD camera
  std::vector<float> dx{};  // how far each triangle was moved, in NDC
  float at[2] = {NAN, NAN};  // a recorded text's own origin
};

// `apart`: as before the groups: every part on its own, and a text in the world not moved at all.
void run(std::vector<Draw>& draws, const Targets& t, int eye, ID3D11ShaderResourceView* depth, bool apart = false) {
  OdysseyGroup group;
  bool screen = false;
  auto targets = buffer(&t, sizeof(t), D3D11_BIND_CONSTANT_BUFFER);
  const UINT stride = sizeof(Vert), zero[2]{};
  const std::vector<F4> empty(kAnchors);
  ctx->IASetInputLayout(layout.Get());
  ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  for (auto& d : draws) {
    if (d.screen != screen) group = {}, screen = d.screen;
    auto step = group.next(d.role, d.screen);
    d.dx.assign(d.boxes.size(), 0);
    if (step.skip || (d.boxes.empty() && d.kind == kRich) || (apart && step.mode == OdysseyGroup::kText)) continue;
    if (apart) step.read = Anchor::None;
    const float shift = kM00 * kEye * eye;
    const Camera c{{0, 0, 0, -1}, {0, 0, 1 / kNear, 0}, {d.screen ? 0 : shift, shift, kPlane, step.mode}, {}, {0, 0, step.mode == 2 ? 1.f : 0.f, 0}, {}};
    auto camera = buffer(&c, sizeof(c), D3D11_BIND_CONSTANT_BUFFER);
    ID3D11Buffer* cbs[2] = {targets.Get(), camera.Get()};
    std::vector<Vert> in;
    const float native = d.screen ? 0 : shift * (kPlane - 1 / d.w);
    float oy = d.boxes.empty() ? 0 : d.boxes[0].b;
    float left = 1e9f, right = -1e9f;
    for (const Box& b : d.boxes) left = std::min(left, b.l), right = std::max(right, b.r);
    const bool known = d.at[0] == d.at[0];
    const float ox = known ? d.at[0] : left + (right - left) * origin;
    if (known) oy = d.at[1];
    for (const Box& b : d.boxes) {
      float at[3][2] = {{b.l, b.b}, {b.r, b.b}, {b.l, b.t}};
      // The two halves of a sprite under a tilted camera have different bounds and share the diagonal.
      if (const Box &p = d.boxes[0], &q = d.boxes.back(); d.kind != kRich && d.boxes.size() == 2 && p.b != q.b) {
        const float lean = (q.b - p.b) * (p.t - p.b) / (p.r - p.l) * H * H / W / W;  // what a turn moves the upper corners by
        const float half[3][2] = {{p.r, q.b}, {p.l, p.t}, {&b == &p ? p.l + lean : q.r - lean, &b == &p ? p.b : q.t}};
        std::memcpy(at, half, sizeof(at));
      }
      for (auto& q : at) in.push_back({{(q[0] + native) * d.w, q[1] * d.w, 0, d.w}, {(q[0] - ox) * 40, upright ? 0 : (q[1] - oy) * 20, upright ? (q[1] - oy) * 20 : 0}});
    }
    // The game draws an icon as two triangles and many empty ones at its corner.
    // A piece of a health bar without a width is nothing but empty ones.
    if (d.kind != kRich)
      for (const Vert corner = in.empty() ? Vert{{0, 0, 0, d.w}, {}} : in[1]; in.size() < 64 * 3;) in.push_back(corner);
    const UINT n = UINT(in.size()), bytes = n * 16;
    const bool leads = step.record != Anchor::None;
    const int to = step.record == Anchor::Icon;
    if (leads) ctx->UpdateSubresource(anchors[to].Get(), 0, nullptr, empty.data(), 0, 0);
    auto vb = buffer(in.data(), n * stride, D3D11_BIND_VERTEX_BUFFER), out = buffer(nullptr, bytes, D3D11_BIND_STREAM_OUTPUT);
    auto read = buffer(nullptr, bytes, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
    ID3D11ShaderResourceView* views[3] = {nullptr, step.read == Anchor::None ? nullptr : anchor_views[step.read == Anchor::Icon].Get(), depth};
    ID3D11Buffer* so[2] = {leads ? anchors[to].Get() : out.Get(), leads ? out.Get() : nullptr};
    ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, zero);
    ctx->VSSetShader(pipes[d.kind].vs.Get(), nullptr, 0);
    ctx->GSSetShader((leads ? pipes[d.kind].leads : pipes[d.kind].alone).Get(), nullptr, 0);
    ctx->GSSetConstantBuffers(12, 2, cbs);
    ctx->GSSetShaderResources(125, 3, views);
    ctx->SOSetTargets(2, so, zero);
    ctx->Draw(n, 0);
    ctx->SOSetTargets(0, nullptr, nullptr);
    ID3D11ShaderResourceView* none[3]{};
    ctx->GSSetShaderResources(125, 3, none);
    ctx->CopyResource(read.Get(), out.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(read.Get(), 0, D3D11_MAP_READ, 0, &m))) std::puts("map"), std::exit(1);
    const F4* p = static_cast<const F4*>(m.pData);
    for (size_t i = 0; i < d.boxes.size(); ++i) d.dx[i] = p[3 * i].w ? p[3 * i].x / p[3 * i].w - in[3 * i].p.x / d.w : 1e3f;
    ctx->Unmap(read.Get(), 0);
  }
}
// How far apart the parts of a group end up, and where the first one goes.
float spread(const std::vector<Draw>& draws, int group, float* first = nullptr) {
  float lo = 1e9f, hi = -1e9f;
  bool any = false;
  for (auto& d : draws)
    if (d.group == group)
      for (float x : d.dx) {
        if (!any && first) *first = x;
        any = true, lo = std::min(lo, x), hi = std::max(hi, x);
      }
  return any ? hi - lo : 0;
}
constexpr float kPixel = 2.f / 1920;

std::vector<Box> quad(float x, float y, float hx, float hy) { return {{x - hx, y - hy, x + hx, y + hy}, {x - hx, y - hy, x + hx, y + hy}}; }
std::vector<Box> text(float x, float y, int letters, float step = .014f) {  // around x
  std::vector<Box> r;
  for (int i = 0; i < letters; ++i)
    for (const Box& b : quad(x + (i - (letters - 1) / 2.f) * step, y, step * .45f, .019f)) r.push_back(b);
  return r;
}
// The sizes and places of the recording (aegis-entry r2). `health` shortens the bar's filling.
MarkerRole role_of(Kind kind, const std::string& atlas, const std::string& mask, bool shape = false);
void enemy(std::vector<Draw>& to, int group, float x, float y, float w, float health = 1, bool bar = true, bool alert = false,
           bool named = false, bool burning = false) {
  const float under = named ? .116f : .063f;
  if (bar) {
    to.push_back({kSprite, MarkerRole::Bar, quad(x, y - under, .0444f, .0062f), w, group});
    to.push_back({kSprite, MarkerRole::Bar, quad(x - .0435f * (1 - health), y - under, .0435f * health, .0047f), w, group});
    to.push_back({kSprite, MarkerRole::Bar, {}, w, group});  // a piece without a width: one was in every bar of the recording at the fort (r5)
    if (health < 1) to.push_back({kSprite, role_of(kSprite, "16x16:71", "128x16:80"), quad(x + .0435f * health, y - under, .0435f * (1 - health), .0047f), w, group});  // the red end (r4)
    to.push_back({kSprite, MarkerRole::Bar, quad(x, y - under, .0488f, .0115f), w, group});
  }
  // Recorded at the fort (r5): a captain's name between bar and shield; a burning soldier has a flame instead of the shield.
  if (named) to.push_back({kRich, MarkerRole::Label, text(x + .003f, y - .077f, 8, .0085f), w, group});
  if (burning) {
    for (int i = 0; i < 5; ++i) to.push_back({kTwoColors, MarkerRole::Icon, i == 1 ? quad(x, y - .019f, .0415f, .074f) : quad(x, y - .019f, .018f, .032f), w, group});
    // The countdown ring around it is a mesh of thin pieces; then a sign above.
    std::vector<Box> ring;
    for (int i = 0; i < 360; ++i) {
      const float at = i * 6.2831853f / 360, cx = x + .02f * std::cos(at), cy = y - .019f + .036f * std::sin(at);
      ring.push_back({cx - .0006f, cy - .004f, cx + .0006f, cy + .004f});
    }
    to.push_back({kTwoColors, MarkerRole::Ring, ring, w, group});
    to.push_back({kTwoColors, MarkerRole::Icon, quad(x, y + .048f, .02f, .034f), w, group});
    return;
  }
  for (int i = 0; i < 2; ++i) to.push_back({kTwoColors, MarkerRole::Badge, quad(x, y, .0283f, .0504f), w, group});
  to.push_back({kRich, MarkerRole::Label, text(x, y - .005f, 2, .0125f), w, group});
  if (named) to.push_back({kTwoColors, MarkerRole::Icon, quad(x, y + .098f, .02f, .035f), w, group});  // the sign above a shield
  if (!alert) return;
  to.push_back({kTwoColors, MarkerRole::Icon, quad(x, y, .02f, .03f), w, group});
  to.push_back({kRich, MarkerRole::Label, text(x, y, 1, .02f), w, group});
}

MarkerRole role_of(Kind kind, const std::string& atlas, const std::string& mask, bool shape) {
  auto desc = [](const std::string& s) {
    D3D11_TEXTURE2D_DESC d{};
    unsigned f = 0;
    if (std::sscanf(s.c_str(), "%ux%u:%u", &d.Width, &d.Height, &f) == 3) d.Format = DXGI_FORMAT(f);
    return d;
  };
  if (shape) return aco::odyssey_shape(desc(atlas), desc(mask));
  return kind == kRich ? MarkerRole::Label : aco::odyssey_art(kind == kTwoColors, desc(atlas), desc(mask));
}

int main(int argc, char** argv) {
  std::ifstream f(argv[1], std::ios::binary);
  std::stringstream ss;
  ss << f.rdbuf();
  std::string source = ss.str();
  const size_t a = source.find("R\"("), b = source.find(")\"", a);
  if (a == std::string::npos || b == std::string::npos) return std::puts("no shader source"), 1;
  source = source.substr(a + 3, b - a - 3);
  if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx)))
    return std::puts("no D3D11 device"), 1;
  make_pipes(source);

  // The art as recorded.
  check("bar", role_of(kSprite, "128x128:77", "256x256:98") == MarkerRole::Bar && role_of(kSprite, "4x256:77", "256x256:98") == MarkerRole::Bar &&
                   role_of(kSprite, "128x128:77", "512x512:80") == MarkerRole::Bar &&
                   role_of(kSprite, "16x16:71", "128x16:80") == MarkerRole::Bar);
  check("shield or dot", role_of(kTwoColors, "4x4:91", "128x128:98") == MarkerRole::Badge);
  check("spread bars", role_of(kTwoColors, "4x4:91", "32x16:77") == MarkerRole::Reticle);
  check("quest icon", role_of(kTwoColors, "4x4:91", "64x64:98") == MarkerRole::Icon);
  check("pointer", role_of(kSprite, "128x128:77", "16x16:71") == MarkerRole::Ordinary && role_of(kSprite, "64x64:98", "16x16:71") == MarkerRole::Bracket);
  check("countdown ring", role_of(kTwoColors, "512x64:98", "16x16:71", true) == MarkerRole::Ring);
  check("the fought enemy's dot", role_of(kTwoColors, "4x4:91", "32x32:98", true) == MarkerRole::Dot);
  check("other shapes", role_of(kTwoColors, "1024x1024:98", "128x128:98", true) == MarkerRole::Ordinary && role_of(kTwoColors, "1024x128:95", "16x16:71", true) == MarkerRole::Ordinary);
  check("location icon", role_of(kSprite, "64x64:98", "128x128:71") == MarkerRole::Logo);

  auto edge = [](float at, float before, float after) {
    std::vector<float> px(W * H);
    for (UINT i = 0; i < W * H; ++i) px[i] = kNear / ((i % W + .5f) / W * 2 - 1 < at ? before : after);
    return texture(px);
  };
  // Labels far away: the game keeps them at one size on the screen (recorded at w 2.1 and 3.8). A surface ends between the bar and the shield.
  for (int eye : {-1, 1})
    for (float w : {2.1f, 3.1f, 3.8f, 6.f, 9.5f})
      for (float cut : {-.055f, -.03f, .01f}) {
        const float x = .1f, y = .24f;
        std::vector<float> px(W * H);
        for (UINT i = 0; i < W * H; ++i) px[i] = kNear / (1 - (i / W + .5f) / H * 2 < y + cut ? 12 : 60);
        auto depth = texture(px);
        for (int look : {0, 1, 2}) {
          std::vector<Draw> label;
          enemy(label, 0, x, y, w, .6f, true, !look, look == 1, look == 2);
          run(label, {}, eye, depth.Get());
          check(look == 1 ? "a captain's label moves as one, far" : look ? "a burning one's label moves as one, far" : "a far enemy's label moves as one",
                spread(label, 0) < kPixel / 50, spread(label, 0) / kPixel);
        }
      }
  // A camera that tilts, as in a killing blow (recorded at the fort, r6): surfaces end at any height through the first part.
  for (int eye : {-1, 1})
    for (int row = 0; row < 24; ++row) {
      const float x = .37f, y = .33f, cut = y - .075f + row * 2.f / H / 2;
      std::vector<float> px(W * H);
      for (UINT i = 0; i < W * H; ++i) px[i] = kNear / (1 - (i / W + .5f) / H * 2 < cut ? 3 : 60);
      std::vector<Draw> label;
      enemy(label, 0, x, y, 1.97f, .6f, true, false, false, row & 1);
      for (auto& d : label)
        if (d.kind != kRich && d.boxes.size() == 2) d.boxes[1].b += .01f, d.boxes[1].t += .01f;
      run(label, {}, eye, texture(px).Get());
      check("a label under a tilted camera moves as one", spread(label, 0) < kPixel / 50, spread(label, 0) / kPixel);
    }
  int torn_before = 0, looks = 0;
  for (int at_origin : {0, 1, 2})
  for (int eye : {-1, 1})
    for (float x : {-.6f, -.05f, 0.f, .03f, .5f})
      for (float y : {-.3f, .06f, .4f})
        for (float cut : {-.04f, -.01f, .004f, .02f, .045f}) {
          origin = at_origin / 2.f, upright = at_origin != 1;
          auto depth = edge(x + cut, 3, 60);
          const float shift = kM00 * kEye * eye;
          Targets t;
          // An enemy: whole, wounded, without a bar, alerted; two side by side at different distances.
          for (const float health : {1.f, .4f, .05f}) {
            std::vector<Draw> one;
            enemy(one, 0, x, y, 2.1f, health, true, health == .4f);
            run(one, t, eye, depth.Get(), true);
            torn_before += spread(one, 0) > kPixel / 2, ++looks;
            run(one, t, eye, depth.Get());
            float at;
            const float d = spread(one, 0, &at);
            check("enemy's label moves as one", d < kPixel / 50, d / kPixel);
            const float near_x = shift * (1 / 2.1f - 1 / 3.f), far_x = shift * (1 / 2.1f - 1 / 60.f);
            check("at a depth of the scene", std::min(std::fabs(at - near_x), std::fabs(at - far_x)) < kPixel, at / kPixel);
          }
          for (const bool named : {true, false}) {
            std::vector<Draw> one;
            enemy(one, 0, x, y, 2.1f, .4f, true, false, named, !named);
            run(one, t, eye, depth.Get());
            check(named ? "a captain's label moves as one" : "a burning one's label moves as one", spread(one, 0) < kPixel / 50, spread(one, 0) / kPixel);
          }
          std::vector<Draw> two;
          enemy(two, 0, x, y, 2.1f, 1, true, true), enemy(two, 1, x + .05f, y + .02f, 1.8f, .5f, true, true), enemy(two, 2, x - .08f, y, 2.3f, 1, false, true);
          run(two, t, eye, depth.Get());
          for (int g : {0, 1, 2}) check("one of three enemies", spread(two, g) < kPixel / 50, spread(two, g) / kPixel);
          // A quest marker: its distance first, then its icon, and the other way round. Damage numbers stay.
          t.count = 2, t.points[0] = {x, y, 1 / 6500.f, 0}, t.points[1] = {x + .3f, y - .2f, 1 / 20.f, .05f};
          for (const bool text_first : {true, false}) {
            std::vector<Draw> quest;
            const Draw range{kRich, MarkerRole::Label, text(x - .0015f, y - .045f, 5), 1.69f, 0}, icon{kTwoColors, MarkerRole::Icon, quad(x, y, .02f, .035f), 1.69f, 0};
            if (text_first) quest = {range, icon};
            else quest = {icon, range};
            enemy(quest, 1, x + .02f, y - .05f, 2.1f);
            quest.push_back({kRich, MarkerRole::Label, text(x - .4f, y + .3f, 5, .05f), 2.6f, 2});
            run(quest, t, eye, depth.Get());
            check("a marker and its distance", spread(quest, 0) < kPixel / 50, spread(quest, 0) / kPixel);
            check("an enemy after a marker", spread(quest, 1) < kPixel / 50, spread(quest, 1) / kPixel);
            float at = 1;
            check("a number at no target stays", spread(quest, 2, &at) < 1e-6f && std::fabs(at) < 1e-6f, at);
          }
          // The distance's letters reach over the edge of what a target may stand from its text, and over another target: they decide as one.
          for (const float beside : {-.05f, -.03f, 0.f, .03f, .05f}) {
            Targets u;
            u.count = 2, u.points[0] = {x + beside, y + .05f, 1 / 6500.f, 0}, u.points[1] = {x - beside / 2, y + .04f, 1 / 12.f, 0};
            std::vector<Draw> range{{kRich, MarkerRole::Label, text(x, y, 6), 1.69f, 0}};
            run(range, u, eye, depth.Get());
            check("a distance between targets is whole", spread(range, 0) < kPixel / 50, spread(range, 0) / kPixel);
          }
          // The map: shields and towns' levels thousands of metres away, over targets.
          std::vector<Draw> map{{kRich, MarkerRole::Label, text(x, y, 2), 4987, 0}, {kTwoColors, MarkerRole::Reticle, quad(x + .03f, y, .016f, .03f), 4987, 0}};
          run(map, t, eye, depth.Get());
          float moved = 1;
          check("the map's levels stay", spread(map, 0, &moved) < 1e-6f && std::fabs(moved) < 1e-6f, moved);
        }
  std::printf("as before: %d of %d labels torn\n", torn_before, looks);
  // The flat HUD: texts over targets stay whole and flat unless their icon moves; a pointer's parts go together.
  for (int at_origin : {0, 1, 2})
  for (int eye : {-1, 1})
    for (float off = -.08f; off < .081f; off += .01f) {
      origin = at_origin / 2.f;
      auto depth = edge(off, 2, 80);
      Targets t;
      t.count = 3, t.points[0] = {.3f + off, .2f, 1 / 30.f, 0}, t.points[1] = {-.3f, -.1f + off, 1 / 300.f, 0}, t.points[2] = {off, -.83f, 1 / 5.f, 0};
      auto hud = [](Kind k, MarkerRole r, std::vector<Box> b, int g) { return Draw{k, r, std::move(b), 2.5f, g, true}; };
      std::vector<Draw> draws{
          hud(kTwoColors, MarkerRole::Icon, quad(.3f, .2f, .05f, .08f), 9), hud(kRich, MarkerRole::Label, text(.3f, .1f, 30), 9),  // a menu
          hud(kTwoColors, MarkerRole::Icon, quad(0, -.83f, .2f, .03f), 9), hud(kTwoColors, MarkerRole::Badge, quad(-.59f, -.82f, .04f, .07f), 9),
          hud(kSprite, MarkerRole::Ordinary, quad(.31f, .128f + .07f, .055f, .097f), 1), hud(kSprite, MarkerRole::Bracket, quad(.3f, .125f + .07f, .02f, .035f), 1),
          hud(kRich, MarkerRole::Label, text(.23f, .128f + .07f, 5), 1),
          hud(kTwoColors, MarkerRole::Icon, quad(-.3f, -.1f, .01f, .02f), 9), hud(kRich, MarkerRole::Label, text(-.3f, -.1f, 14), 9)};
      run(draws, t, eye, depth.Get());
      float at = 1;
      check("the HUD stays", spread(draws, 9, &at) < 1e-6f && std::fabs(at) < 1e-6f, at);
      check("a tracked thing's arrow, icon and distance", spread(draws, 1, &at) < kPixel / 50, spread(draws, 1) / kPixel);
      if (std::fabs(off) < .04f) check("and they move", std::fabs(at) > kPixel, at);
      // The bow's sight: dot and spread bars at the depth in the middle, whatever was drawn before.
      std::vector<Draw> bow;
      enemy(bow, 0, 0, .02f, 2.1f);
      bow.push_back(hud(kTwoColors, MarkerRole::Reticle, quad(-.03f, 0, .015f, .01f), 1)), bow.push_back(hud(kTwoColors, MarkerRole::Reticle, quad(.03f, 0, .015f, .01f), 1));
      bow.push_back(hud(kTwoColors, MarkerRole::Badge, quad(0, 0, .01f, .02f), 1));
      run(bow, t, eye, depth.Get());
      const float aim = off > .001f ? 2.f : 80.f, want = kM00 * kEye * eye * (kPlane - 1 / aim);
      check("the sight moves as one", spread(bow, 1, &at) < kPixel / 50, spread(bow, 1) / kPixel);
      if (std::fabs(off) > .005f) check("to the depth in the middle", std::fabs(at - want) < kPixel / 10, (at - want) / kPixel);
      check("under an enemy's label", spread(bow, 0) < kPixel / 50, spread(bow, 0) / kPixel);
    }

  if (argc > 2) {  // frame / draw kind w screen atlas mask origin (99 99: not recorded) n [l b r t]...
    std::ifstream rec(argv[2]);
    std::map<std::string, int> seen;
    std::string word;
    std::vector<Draw> frame;
    int frames = 0, enemies = 0, before = 0, markers = 0, markers_before = 0, texts = 0, torn = 0, torn_texts = 0;
    int rings = 0, rings_off = 0, dots = 0, dots_off = 0;
    auto finish = [&] {
      if (frame.empty()) return;
      ++frames;
      std::srand(frames);
      int group = 0, shield = 0;
      // What belongs together, from where the draws are: a label's parts around a shield, a marker's icon and distance, a text by itself.
      for (auto& d : frame) d.group = ++group;
      for (auto& d : frame)
        if (d.role == MarkerRole::Badge && !d.screen) shield = d.group;
      auto mid = [](const Draw& d) { if (d.boxes.empty()) return F4{9, 9, 0, 0}; Box m = d.boxes[0]; for (auto& q : d.boxes) m = {std::min(m.l, q.l), std::min(m.b, q.b), std::max(m.r, q.r), std::max(m.t, q.t)}; return F4{(m.l + m.r) / 2, (m.b + m.t) / 2, 0, 0}; };
      // Two enemies can stand so close that only the order tells their labels apart: each begins with its bar.
      std::vector<int> label(frame.size());
      for (size_t i = 0, n = 0; i < frame.size(); ++i) {
        if (frame[i].role == MarkerRole::Bar && !frame[i].screen && (!i || frame[i - 1].role != MarkerRole::Bar)) ++n;
        label[i] = int(n);
      }
      int quest = 0;
      for (auto& d : frame)
        if (!d.screen && d.kind == kTwoColors && d.role == MarkerRole::Icon && d.w < 10) quest = d.group;
      for (int lead : {shield, quest}) {
        if (!lead) continue;
        const Draw s = frame[lead - 1];
        for (auto& d : frame)
          if (!d.screen && label[&d - &frame[0]] == label[lead - 1] && (lead == shield || d.group != shield) && (lead == shield || d.role != MarkerRole::Badge) && std::fabs(d.w / s.w - 1) < .002f && std::fabs(mid(d).x - mid(s).x) < .08f && std::fabs(mid(d).y - mid(s).y) < .15f) d.group = lead;
      }
      for (int look = 0; look < 6; ++look) {
        const int eye = look & 1 ? 1 : -1;
        origin = look / 2 / 2.f;
        const F4 m = shield ? mid(frame[shield - 1]) : F4{};
        const float edge_at = shield ? m.x + (look / 2 - 1) * .03f : .1f * look - .3f;
        auto depth = edge(edge_at, 3, 40);
        Targets t;  // some at random, and one where the quest is
        for (; t.count < 40; ++t.count) t.points[t.count] = {2.f * std::rand() / RAND_MAX - 1, 2.f * std::rand() / RAND_MAX - 1, .1f * std::rand() / RAND_MAX, 0};
        if (quest) t.points[t.count++] = {mid(frame[quest - 1]).x, mid(frame[quest - 1]).y - .01f, 1 / 6537.f, 0};
        if (shield || quest) {
          run(frame, t, eye, depth.Get(), true);
          if (shield) before += spread(frame, shield) > kPixel / 2;
          if (quest) markers_before += spread(frame, quest) > kPixel / 2;
        }
        run(frame, t, eye, depth.Get());
        if (shield) ++enemies, torn += spread(frame, shield) > kPixel / 10;
        for (size_t i = 1; i < frame.size(); ++i) {
          const Draw &d = frame[i], *flame = nullptr;
          if (d.role == MarkerRole::Dot && !d.screen) {
            const F4 at = mid(d);
            const float want = kM00 * kEye * eye * (1 / d.w - 1 / ((at.x < edge_at) ? 3.f : 40.f));
            ++dots, dots_off += std::fabs(at.x - edge_at) > .03f && std::fabs(d.dx[0] - want) > kPixel;
          }
          if (d.role != MarkerRole::Ring || d.screen) continue;
          for (size_t j = 0; j < i; ++j)
            if (frame[j].role == MarkerRole::Icon && !frame[j].screen && !frame[j].dx.empty()) flame = &frame[j];
          float off = 0;
          for (float x : d.dx) off = std::max(off, flame ? std::fabs(x - flame->dx[0]) : 1e3f);
          ++rings, rings_off += off > kPixel / 10;
        }
        if (quest) ++markers, check("recorded marker", spread(frame, quest) < kPixel / 10, spread(frame, quest) / kPixel);
        for (auto& d : frame)
          if (d.kind == kRich) {
            float at = 0;
            ++texts;
            torn_texts += spread(frame, d.group, &at) > kPixel / 10;
          }
      }
      frame.clear();
    };
    while (rec >> word) {
      if (word == "frame") { finish(); continue; }
      int kind, screen, n;
      std::string atlas, mask;
      Draw d{};
      rec >> kind >> d.w >> screen >> atlas >> mask >> d.at[0] >> d.at[1] >> n;
      if (d.at[0] > 90) d.at[0] = NAN;
      const bool shape = kind == 3;
      d.kind = shape ? kTwoColors : Kind(kind), d.screen = screen, d.role = role_of(d.kind, atlas, mask, shape), d.boxes.resize(n);
      for (auto& q : d.boxes) rec >> q.l >> q.b >> q.r >> q.t;
      if (shape && d.role == MarkerRole::Ordinary) continue;  // a panel or a menu, which the game draws itself
      std::erase_if(d.boxes, [](const Box& q) { return (q.r - q.l) * (q.t - q.b) < 2e-9f; });  // the shader drops them, they draw nothing
      frame.push_back(d);
    }
    finish();
    std::printf("recording: %d frames, as before %d of %d enemy labels and %d of %d markers torn; %d texts\n", frames, before, enemies,
                markers_before, markers, texts);
    // In a fast turn the game draws a bar and the name over it with different cameras, for a frame: 1 of 1,129 at the fort (r5).
    std::printf("now %d enemy labels and %d texts torn\n", torn, torn_texts);
    std::printf("%d of %d countdown rings off their flame, %d of %d dots off the enemy\n", rings_off, rings, dots_off, dots);
    check("recorded rings", !rings_off, float(rings_off));
    check("recorded dots", !dots_off, float(dots_off));
    check("recorded enemies", torn <= enemies / 200, float(torn));
    check("recorded texts are whole", torn_texts <= texts / 2000, float(torn_texts));
    check("a recording", frames > 0);
  }
  std::printf("%s: %d of %d checks failed\n", bad ? "FAILED" : "ok", bad, checks);
  return bad != 0;
}

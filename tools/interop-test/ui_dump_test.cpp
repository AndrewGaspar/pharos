// The lab's UI draw dump (src/trace/ui_dump.cpp) on a real D3D11 device: the triangles it writes, draws by shaders nothing
// knows, and that the game's own draw and state stay as they were. Build and run: tools/interop-test/ui_dump_test.sh
#include <d3d11.h>
#include <d3dcompiler.h>
#include <windows.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>

#include "core/lab.h"
#include "core/log.h"
#include "trace/ui_dump.h"
#include "world/marker_targets.h"

using Microsoft::WRL::ComPtr;
using namespace aco;
std::map<ID3D11DeviceChild*, ShaderInfo> shaders;
LabVerb verb;
int bad = 0, checks = 0;

namespace aco {
bool lab_active() { return true; }
void lab_verb(const std::string&, LabVerb fn) { verb = fn; }
std::string lab_error(bool& ok, const std::string& m) { ok = false; return m; }
const std::wstring& out_dir() { static const std::wstring d = L"."; return d; }
void logf(const char* f, ...) { va_list a; va_start(a, f); vprintf(f, a); va_end(a); puts(""); }
uint64_t shader_hash(ID3D11DeviceChild* s) { auto i = shaders.find(s); return i == shaders.end() ? 0 : i->second.hash; }
const ShaderInfo* shader_info(ID3D11DeviceChild* s) { auto i = shaders.find(s); return i == shaders.end() ? nullptr : &i->second; }
std::string hex64(uint64_t v) { char b[20]; snprintf(b, 20, "%016llx", (unsigned long long)v); return b; }
size_t marker_targets_read(MarkerTarget* out, size_t) { return out[0] = {1, 2, 3}, out[1] = {-4, 5, 6}, 2; }
const char* shader_class_name(ShaderClass c) { return c == ShaderClass::UiPlain ? "UI sprite" : "none"; }
}  // namespace aco

void check(bool ok, const char* what) { ++checks; if (!ok) ++bad, printf("FAILED: %s\n", what); }
ComPtr<ID3DBlob> compile(const char* s, const char* target) {
  ComPtr<ID3DBlob> code, err;
  if (FAILED(D3DCompile(s, strlen(s), "t", nullptr, nullptr, "main", target, 0, 0, &code, &err))) {
    printf("compile: %s\n", err ? (char*)err->GetBufferPointer() : "?");
    exit(1);
  }
  return code;
}
std::string read(const char* name) {  // lavapipe's zeros may be negative
  std::ifstream f(name, std::ios::binary);
  std::stringstream s;
  s << f.rdbuf();
  std::string r = s.str();
  for (size_t at; (at = r.find("-0.00000")) != std::string::npos;) r.erase(at, 1);
  return r;
}
size_t count(const std::string& s, const std::string& what) {
  size_t n = 0;
  for (size_t at = 0; (at = s.find(what, at)) != std::string::npos; ++at) ++n;
  return n;
}

int main() {
  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> imm, ctx;
  if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &imm))) {
    puts("no device");
    return 1;
  }
  dev->CreateDeferredContext(0, &ctx);  // the game records its UI on deferred contexts
  auto vertex = [&](const char* s, uint64_t hash) {
    auto b = compile(s, "vs_5_0");
    ComPtr<ID3D11VertexShader> v;
    dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &v);
    auto* p = static_cast<const uint8_t*>(b->GetBufferPointer());
    shaders[v.Get()] = {hash, ShaderKind::VS, ShaderClass::None, {p, p + b->GetBufferSize()}};
    return v;
  };
  // A quad per instance with w=4, the position first as in the game's UI, and one with the position after other outputs.
  auto ui = vertex(R"(struct O{float4 p:SV_Position;float4 uv:TEXCOORD0;};
    O main(uint v:SV_VertexID,uint i:SV_InstanceID){O o;float2 c=float2(v==1||v==2||v==4,v==2||v==4||v==5);
    o.p=float4(float2(-.5+.5*i,-.25)+c*.25,.5,1)*4;o.uv=0;return o;})", 0x1111);
  auto odd = vertex(R"(struct O{float4 uv:TEXCOORD0;float4 col:COLOR0;float4 p:SV_Position;};
    O main(uint v:SV_VertexID){O o;float2 c=float2(v==1||v==2||v==4,v==2||v==4||v==5);
    o.p=float4(float2(.5,.5)+c*.25,.5,1)*2;o.uv=0;o.col=1;return o;})", 0x2222);
  // A text of one letter whose place in the text says that the origin stands at (-0.4, 0.1).
  auto rich = vertex(R"(struct O{float4 p:SV_Position;float4 uv:TEXCOORD0;float4 local:TEXCOORD1;};
    O main(uint v:SV_VertexID){O o;float2 c=float2(v==1||v==2||v==4,v==2||v==4||v==5);
    float2 at=float2(-.25,.25)+c*.25;o.p=float4(at,.5,1)*3;o.uv=0;float2 l=(at-float2(-.4,.1))*float2(30,-20);o.local=float4(l.x,0,l.y,8);return o;})", 0x4444);
  auto pb = compile("float4 main(float4 p:SV_Position):SV_Target{return 1;}", "ps_5_0");
  ComPtr<ID3D11PixelShader> ps;
  dev->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), nullptr, &ps);
  shaders[ps.Get()] = {0x3333, ShaderKind::PS, ShaderClass::None, {}};
  D3D11_TEXTURE2D_DESC t{64, 64, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
  ComPtr<ID3D11Texture2D> target, back;
  dev->CreateTexture2D(&t, nullptr, &target);
  t.Usage = D3D11_USAGE_STAGING, t.BindFlags = 0, t.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  dev->CreateTexture2D(&t, nullptr, &back);
  ComPtr<ID3D11RenderTargetView> rtv;
  dev->CreateRenderTargetView(target.Get(), nullptr, &rtv);
  D3D11_TEXTURE2D_DESC a{128, 128, 1, 1, DXGI_FORMAT_BC3_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
  ComPtr<ID3D11Texture2D> art;
  ComPtr<ID3D11ShaderResourceView> srv;
  dev->CreateTexture2D(&a, nullptr, &art);
  dev->CreateShaderResourceView(art.Get(), nullptr, &srv);
  const uint32_t indirect[] = {6, 1, 0, 0};
  D3D11_BUFFER_DESC ib{16, D3D11_USAGE_DEFAULT, 0, 0, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, 0};
  D3D11_SUBRESOURCE_DATA id{indirect, 0, 0};
  ComPtr<ID3D11Buffer> args;
  dev->CreateBuffer(&ib, &id, &args);
  ID3D11RasterizerState* none = nullptr;
  D3D11_RASTERIZER_DESC rd{D3D11_FILL_SOLID, D3D11_CULL_NONE, FALSE, 0, 0, 0, TRUE, FALSE, FALSE, FALSE};
  dev->CreateRasterizerState(&rd, &none);

  auto draw = [&](const char* op, const char* text, ShaderClass c, auto&& issue) {  // as core/ctxhooks
    const int n = ui_dumping() ? ui_dump_draw(ctx.Get(), op, text, c, issue) : -1;
    ComPtr<ID3D11GeometryShader> gs;
    ComPtr<ID3D11Buffer> so;
    ctx->GSGetShader(&gs, nullptr, nullptr);
    ctx->SOGetTargets(1, &so);
    D3D11_PRIMITIVE_TOPOLOGY topology{};
    ctx->IAGetPrimitiveTopology(&topology);
    check(!gs && !so && topology == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST, "the draw's state is as it was");
    issue();
    return n;
  };
  auto frame = [&] {
    const float black[4]{};
    D3D11_VIEWPORT vp{0, 0, 64, 64, 0, 1};
    ctx->ClearRenderTargetView(rtv.Get(), black);
    ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(none);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->PSSetShader(ps.Get(), nullptr, 0);
    ctx->PSSetShaderResources(70, 1, srv.GetAddressOf());
    ctx->VSSetShader(odd.Get(), nullptr, 0);
    check(draw("Draw", "6,0", ShaderClass::None, [&] { ctx->Draw(6, 0); }) == -1, "a draw before any UI isn't written");
    ctx->VSSetShader(ui.Get(), nullptr, 0);
    const int badge = draw("DrawInstanced", "6,2,0,0", ShaderClass::UiPlain, [&] { ctx->DrawInstanced(6, 2, 0, 0); });
    if (badge >= 0) ui_dump_marker(badge, MarkerDraw::RecordLogo, {int(MarkerRole::Badge), {MarkerGroup::Anchor::Label, {}, false}});
    draw("DrawInstancedIndirect", "\"0\",0", ShaderClass::UiPlain, [&] { ctx->DrawInstancedIndirect(args.Get(), 0); });
    ctx->VSSetShader(odd.Get(), nullptr, 0);
    draw("Draw", "6,0", ShaderClass::None, [&] { ctx->Draw(6, 0); });
    ctx->VSSetShader(rich.Get(), nullptr, 0);
    draw("Draw", "6,0", ShaderClass::UiRichText, [&] { ctx->Draw(6, 0); });
    ComPtr<ID3D11CommandList> list;
    ctx->FinishCommandList(FALSE, &list);
    imm->ExecuteCommandList(list.Get(), FALSE);
    imm->ExecuteCommandList(list.Get(), FALSE);  // once for each eye
    ui_dump_on_present(nullptr);
  };
  auto lit = [&] {
    imm->CopyResource(back.Get(), target.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    imm->Map(back.Get(), 0, D3D11_MAP_READ, 0, &m);
    int n = 0;
    for (int y = 0; y < 64; ++y)
      for (int x = 0; x < 64; ++x) n += static_cast<uint8_t*>(m.pData)[y * m.RowPitch + 4 * x] == 255;
    imm->Unmap(back.Get(), 0);
    return n;
  };

  ui_dump_init(dev.Get());
  check(bool(verb), "the verb is there");
  bool ok = true;
  check(verb({}, ok) == "{\"left\":0,\"written\":0}" && ok, "nothing is asked");
  verb({"5", "2"}, ok);
  check(!ok, "every 2 presents is refused");
  frame();
  check(!ui_dumping() && lit() == 4 * 64, "without a dump: four quads of 8x8");
  ok = true;
  verb({"2", "6"}, ok);
  int recorded = 0;
  for (int i = 0; i < 16; ++i) {
    recorded += ui_dumping();
    frame();
    check(lit() == 4 * 64, "the picture is the game's");
  }
  check(ok && recorded == 2, "two frames are written");
  check(verb({}, ok) == "{\"left\":0,\"written\":2}", "and the verb says so");
  for (const char* name : {"uidump/0000.json", "uidump/0001.json"}) {
    const std::string j = read(name);
    check(count(j, "\"vs\"") == 4, "four draws");
    check(count(j, "\"role\":3,\"record\":1,\"read\":0,\"skip\":false") == 1 && count(j, "\"marker\"") == 1, "what the marker did");
    check(count(j, "null,\"128x128:77@") == 4, "the texture");
    check(count(j, "[-0.50000,-0.25000,-0.25000,0.00000,4.0000]") == 4, "the first quad, in both UI draws");
    check(count(j, "[0.00000,-0.25000,0.25000,0.00000,4.0000]") == 2, "the second instance, in one");
    check(count(j, "[0.50000,0.50000,0.75000,0.75000,2.0000]") == 2, "a draw by a shader nothing knows");
    check(count(j, "[-0.25000,0.25000,0.00000,0.50000,3.0000]],\"origin\":[-0.40000,0.10000],\"plane\":\"xz\"}") == 1 && count(j, "origin") == 1, "a text's origin");
    check(count(j, "],\"targets\":[[1.00,2.00,3.00],[-4.00,5.00,6.00]]}") == 1, "the game's markers");
    check(count(j, ".0000]") == 10, "and no other triangle");
  }
  printf("%d checks, %d failed\n", checks, bad);
  return bad != 0;
}

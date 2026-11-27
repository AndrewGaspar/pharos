// Offline D3D11 fixture. Pass the local march, far march, and native composite CS bytecode from a frame trace.
#include "rig/clouds.h"
#include "rig/capture.h"
#include <wrl/client.h>
#include <array>
#include <vector>
#include <fstream>
#include <cstdlib>
#include <string>
using namespace aco;
namespace cloud = aco::rig::clouds;
const rig::View* aco::rig::replay_view() { return nullptr; }
using Microsoft::WRL::ComPtr;
#define REQUIRE(x)                                                 \
  do {                                                             \
    if (!(x)) {                                                    \
      fprintf(stderr, "fixture failed at %d: %s\n", __LINE__, #x); \
      exit(1);                                                     \
    }                                                              \
  } while (0)
using U = uint32_t;
using F4 = std::array<float, 4>;
ComPtr<ID3D11Device> dev;
ComPtr<ID3D11DeviceContext> ctx;
ComPtr<ID3D11ComputeShader> shader(const char* path) {
  std::ifstream f(path, std::ios::binary);
  std::vector<char> data((std::istreambuf_iterator<char>(f)), {});
  REQUIRE(data.size() > 2000);
  ComPtr<ID3D11ComputeShader> cs;
  REQUIRE(SUCCEEDED(dev->CreateComputeShader(data.data(), data.size(), nullptr, &cs)));
  return cs;
}
ComPtr<ID3D11Buffer> buf(const void* v, U bytes, U bind) {
  D3D11_BUFFER_DESC d{};
  d.ByteWidth = bytes;
  d.BindFlags = bind;
  D3D11_SUBRESOURCE_DATA s{v, 0, 0};
  ComPtr<ID3D11Buffer> b;
  REQUIRE(SUCCEEDED(dev->CreateBuffer(&d, &s, &b)));
  return b;
}
void bind_constant(U slot, const void* data, U size) {
  auto b = buf(data, size, D3D11_BIND_CONSTANT_BUFFER);
  ctx->CSSetConstantBuffers(slot, 1, b.GetAddressOf());
}
void volume(U slot, F4 value) {
  D3D11_TEXTURE3D_DESC d{};
  d.Width = d.Height = d.Depth = d.MipLevels = 1;
  d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
  d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA s{value.data(), 16, 16};
  ComPtr<ID3D11Texture3D> t;
  ComPtr<ID3D11ShaderResourceView> v;
  REQUIRE(SUCCEEDED(dev->CreateTexture3D(&d, &s, &t)));
  REQUIRE(SUCCEEDED(dev->CreateShaderResourceView(t.Get(), nullptr, &v)));
  ctx->CSSetShaderResources(slot, 1, v.GetAddressOf());
}
void plane(U slot, U pixel) {
  D3D11_TEXTURE2D_DESC d{};
  d.Width = d.Height = d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
  d.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
  d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA s{&pixel, 4, 0};
  ComPtr<ID3D11Texture2D> t;
  ComPtr<ID3D11ShaderResourceView> v;
  REQUIRE(SUCCEEDED(dev->CreateTexture2D(&d, &s, &t)));
  REQUIRE(SUCCEEDED(dev->CreateShaderResourceView(t.Get(), nullptr, &v)));
  ctx->CSSetShaderResources(slot, 1, v.GetAddressOf());
}
U dispatch(ID3D11ComputeShader* shader) {
  D3D11_TEXTURE2D_DESC d{};
  d.Width = d.Height = 32;
  d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
  d.Format = DXGI_FORMAT_R32_UINT;
  d.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
  ComPtr<ID3D11Texture2D> t, cpu;
  ComPtr<ID3D11UnorderedAccessView> uav;
  REQUIRE(SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &t)));
  REQUIRE(SUCCEEDED(dev->CreateUnorderedAccessView(t.Get(), nullptr, &uav)));
  d.Usage = D3D11_USAGE_STAGING;
  d.BindFlags = 0;
  d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  REQUIRE(SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &cpu)));
  const U sentinel[4] = {0x67676767U};
  ctx->ClearUnorderedAccessViewUint(uav.Get(), sentinel);
  ctx->CSSetUnorderedAccessViews(2, 1, uav.GetAddressOf(), nullptr);
  ctx->CSSetShader(shader, nullptr, 0);
  ctx->Dispatch(1, 1, 1);
  ID3D11UnorderedAccessView* none = nullptr;
  ctx->CSSetUnorderedAccessViews(2, 1, &none, nullptr);
  ctx->CopyResource(cpu.Get(), t.Get());
  D3D11_MAPPED_SUBRESOURCE m{};
  REQUIRE(SUCCEEDED(ctx->Map(cpu.Get(), 0, D3D11_MAP_READ, 0, &m)));
  U result;
  memcpy(&result, m.pData, 4);
  ctx->Unmap(cpu.Get(), 0);
  REQUIRE(result != sentinel[0]);
  return result;
}
int main(int argc, char** argv) {
  REQUIRE(argc == 4);
  REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                      &dev, nullptr, &ctx)));
  auto local = shader(argv[1]), farcs = shader(argv[2]), combine = shader(argv[3]);
  for (U slot : {2, 9, 10}) {
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = 100;
    ComPtr<ID3D11SamplerState> sampler;
    REQUIRE(SUCCEEDED(dev->CreateSamplerState(&sd, &sampler)));
    ctx->CSSetSamplers(slot, 1, sampler.GetAddressOf());
  }
  U list[32]{};
  auto b = buf(list, sizeof(list), D3D11_BIND_SHADER_RESOURCE);
  D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
  desc.Format = DXGI_FORMAT_R32_UINT;
  desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
  desc.Buffer.NumElements = 32;
  ComPtr<ID3D11ShaderResourceView> srv;
  REQUIRE(SUCCEEDED(dev->CreateShaderResourceView(b.Get(), &desc, &srv)));
  for (U slot : {101, 105}) ctx->CSSetShaderResources(slot, 1, srv.GetAddressOf());
  volume(86, {.9, .9, .9, .9});
  volume(90, {.5, .5, .5, .5});
  volume(91, {.8, .5, 0, 0});
  volume(103, {0, 1, 1, 1});
  F4 pass[128]{};
  pass[0][2] = 208.55f;
  bind_constant(1, pass, sizeof(pass));
  F4 weather[64]{};
  weather[7][2] = 1;
  weather[24] = {50, 50, 50, 0};
  bind_constant(5, weather, sizeof(weather));
  std::array<F4, 290> local_cb{};
  local_cb[0] = {.5f, 0, 1, 0};
  local_cb[1] = {0, 200, 0, 0};
  U camera_width = 8;
  memcpy(&local_cb[1][2], &camera_width, 4);
  local_cb[7] = {0, .01f, 0, 0};
  local_cb[8] = {-.005f, 0, .00866f, 0};
  local_cb[9] = {.8660254f, 0, .5f, 29750};
  auto far_cb = local_cb;
  far_cb[1][0] = 200;
  far_cb[1][1] = 28000;
  const auto pristine = local_cb;
  rig::View view{};
  view.pose.q.w = 1;
  view.sx = view.sy = 1;
  auto raw = [](auto& cb) { return reinterpret_cast<uint8_t*>(cb.data()); };
  auto march = [&](ID3D11ComputeShader* cs, auto& data) {
    bind_constant(6, data.data(), sizeof(data));
    return dispatch(cs);
  };
  auto stock = march(local.Get(), local_cb), native_far = march(farcs.Get(), far_cb);
  cloud::set_session(true);
  auto local_input = cloud::source(ctx.Get(), cloud::Pass::Local);
  cloud::Field optical{0, cloud::Pass::Local, local_input};
  cloud::Field composition{0, cloud::Pass::Composite, {}};
  cloud::begin_view(true);
  cloud::project(optical, raw(local_cb), view);
  REQUIRE(cloud::finish_view() && local_cb == pristine);
  auto remote = cloud::source(ctx.Get(), cloud::Pass::Far);
  cloud::record_far(remote, raw(far_cb), sizeof(far_cb));
  cloud::begin_view(false);
  cloud::project(optical, raw(local_cb), view);
  REQUIRE(local_cb == pristine && !cloud::finish_view());
  // A good producer alone is incomplete; an out-of-order compositor must leave its checked field untouched.
  auto partial = local_cb;
  cloud::begin_view(true);
  cloud::project(optical, raw(partial), view);
  REQUIRE(cloud::finish_view() && partial[1][1] == 28000);
  std::array<F4, 778> untouched{};
  uint32_t height = 5;
  memcpy(&untouched[777][0], &height, 4);
  auto reject_order = untouched;
  cloud::begin_view(true);
  cloud::project(composition, raw(reject_order), view);
  REQUIRE(cloud::finish_view() && reject_order == untouched);
  cloud::begin_view(true);
  cloud::project(optical, raw(local_cb), view);
  auto direct = march(local.Get(), local_cb);
  U neutral = 1023u << 20;
  fprintf(stderr, "stock=%08x native_far=%08x extended=%08x\n", stock, native_far, direct);
  REQUIRE((stock & 0x3fffffff) == neutral && ((native_far >> 20) & 1023) < 300 && (native_far & 1023) &&
          ((native_far >> 10) & 1023));
  REQUIRE((direct & 0x3fffffff) == (native_far & 0x3fffffff));
  std::array<F4, 778> composite{};
  composite[3][3] = 1;
  composite[768][3] = .866f;
  composite[770][3] = .5f;
  composite[771][3] = 1;
  composite[774][2] = composite[774][3] = .5f;
  composite[775][2] = composite[775][3] = .5f;
  U native_height = 4;
  memcpy(&composite[777][0], &native_height, 4);
  plane(100, stock);
  plane(99, native_far);
  auto native_blend = march(combine.Get(), composite);
  cloud::project(composition, raw(composite), view);
  REQUIRE(!cloud::finish_view());
  plane(100, direct);
  plane(99, neutral);
  auto direct_blend = march(combine.Get(), composite);
  plane(100, stock);
  auto clear = march(combine.Get(), composite);
  fprintf(stderr, "native_composite=%08x direct_composite=%08x clear=%08x\n", native_blend, direct_blend, clear);
  REQUIRE(((native_blend >> 20) & 1023) < 300 && (native_blend & 0xfffff) > 0);
  REQUIRE(native_blend == direct_blend && clear == neutral);
  // Removing far without extending the genuine native march leaves this distant positive clear.
  auto reject = [&](const cloud::Source& source) {
    auto cb = pristine;
    cloud::begin_view(true);
    cloud::project({0, cloud::Pass::Local, source}, raw(cb), view);
    REQUIRE(cloud::finish_view() && cb == pristine);
  };
  auto corrupt = far_cb;
  corrupt[9][3] = 0;
  remote = cloud::source(ctx.Get(), cloud::Pass::Far);
  cloud::record_far(remote, raw(corrupt), sizeof(corrupt));
  reject(local_input);
  remote = cloud::source(ctx.Get(), cloud::Pass::Far);
  cloud::record_far(remote, raw(far_cb), sizeof(far_cb));
  volume(103, {0, 1, .5, 1});
  reject(cloud::source(ctx.Get(), cloud::Pass::Local));
  for (unsigned i = 0; i < 3; ++i) cloud::next_present();
  reject(local_input);
  cloud::set_session(false);
  cloud::set_session(true);
  cloud::record_far(remote, raw(far_cb), sizeof(far_cb));
  reject(cloud::source(ctx.Get(), cloud::Pass::Local));
  const char* tokens[] = {"PHAROS_DIRECT_CLOUDS_1",          "PHAROS_DIRECT_CLOUDS_1 views 1",
                          "PHAROS_DIRECT_CLOUDS_1 views 3",  "PHAROS_DIRECT_CLOUDS_1 views 1 extra",
                          "PHAROS_DIRECT_CLOUDS_1 views -1", "wrong"};
  for (unsigned i = 0; i < sizeof(tokens) / sizeof(tokens[0]); ++i) {
    FILE* f = tmpfile();
    REQUIRE(f);
    fputs(tokens[i], f);
    rewind(f);
    cloud::Selection sel;
    bool ok = cloud::read_selection(f, 3, sel);
    fclose(f);
    REQUIRE(ok == (i < 2));
    if (ok) REQUIRE(sel.includes(1) && sel.includes(0) == (i == 0) && sel.includes(2) == (i == 0));
  }
  fprintf(stderr, "passed native distant scattering, clear and guarded session/marker controls\n");
}

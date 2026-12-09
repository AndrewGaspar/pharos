// Use an exact retail tone-map prefix and archived SDR witnesses in a private D3D11 fixture.
#include "ports/anvil11_hdr_compose.h"
#include "ports/anvil11_hdr_scene.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

namespace {
using Microsoft::WRL::ComPtr;
using namespace anvil11::hdr;

void require(bool okay, const char* what) {
  if (okay) return;
  std::fprintf(stderr, "FAIL: %s\n", what);
  std::exit(1);
}

constexpr char kFixtureShader[] = R"(
struct Vertex { float4 xy : SV_Position; float2 uv : TEXCOORD0; };
Vertex fullScreenVS(uint i : SV_VertexID) {
  Vertex v;
  v.uv = float2((i << 1) & 2, i & 2);
  v.xy = float4(v.uv * float2(2,-2) + float2(-1,1), 0, 1);
  return v;
}
Texture2D<float4> Source : register(t0);
float4 exactCopy(float4 p : SV_Position) : SV_Target { return Source.Load(int3(int2(p.xy),0)); }
)";

class Fixture {
 public:
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<ID3D11VertexShader> triangle;

  Fixture() {
    require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                       &device, nullptr, &context)), "D3D11 fixture device");
    const auto code = compile(kFixtureShader, "fullScreenVS", "vs_5_0");
    require(SUCCEEDED(device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &triangle)),
            "fixture vertex shader");
    context->VSSetShader(triangle.Get(), nullptr, 0);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  }

  static ComPtr<ID3DBlob> compile(const char* source, const char* entry, const char* target) {
    ComPtr<ID3DBlob> bytecode, diagnostic;
    const HRESULT hr = D3DCompile(source, std::strlen(source), nullptr, nullptr, nullptr, entry, target, 0, 0,
                                  &bytecode, &diagnostic);
    if (FAILED(hr) && diagnostic)
      std::fprintf(stderr, "%s\n", static_cast<const char*>(diagnostic->GetBufferPointer()));
    require(SUCCEEDED(hr), entry);
    return bytecode;
  }

  ComPtr<ID3D11PixelShader> pixel(const void* code, size_t size) const {
    ComPtr<ID3D11PixelShader> program;
    require(SUCCEEDED(device->CreatePixelShader(code, size, nullptr, &program)), "create pixel shader");
    return program;
  }

  ComPtr<ID3D11PixelShader> pixel(const char* source, const char* entry) const {
    const auto blob = compile(source, entry, "ps_5_0");
    return pixel(blob->GetBufferPointer(), blob->GetBufferSize());
  }

  ComPtr<ID3D11Texture2D> image(DXGI_FORMAT format, UINT w, UINT h, UINT binds, UINT samples = 1,
                              const void* data = nullptr, UINT pitch = 0) const {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = w;
    desc.Height = h;
    desc.ArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = samples;
    desc.Format = format;
    desc.BindFlags = binds;
    if (!binds) {
      desc.Usage = D3D11_USAGE_STAGING;
      desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    }
    ComPtr<ID3D11Texture2D> texture;
    const D3D11_SUBRESOURCE_DATA init{data, pitch, 0};
    const HRESULT hr = device->CreateTexture2D(&desc, data ? &init : nullptr, &texture);
    if (FAILED(hr)) std::fprintf(stderr, "%ux%u, format %u, binds %x, samples %u: %#lx\n",
                                 w, h, unsigned(format), binds, samples, hr);
    require(SUCCEEDED(hr), "fixture texture");
    return texture;
  }

  void texture(UINT slot, ID3D11Texture2D* image) const {
    ComPtr<ID3D11ShaderResourceView> view;
    require(SUCCEEDED(device->CreateShaderResourceView(image, nullptr, &view)), "fixture texture view");
    context->PSSetShaderResources(slot, 1, view.GetAddressOf());
  }

  void cb(UINT slot, const void* data, UINT size) const {
    D3D11_BUFFER_DESC desc{size, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    D3D11_SUBRESOURCE_DATA initial{data, 0, 0};
    ComPtr<ID3D11Buffer> buffer;
    require(SUCCEEDED(device->CreateBuffer(&desc, &initial, &buffer)), "fixture constant buffer");
    context->PSSetConstantBuffers(slot, 1, buffer.GetAddressOf());
  }

  void draw(ID3D11PixelShader* shader, ID3D11Texture2D* target, UINT w, UINT h) const {
    ComPtr<ID3D11RenderTargetView> view;
    require(SUCCEEDED(device->CreateRenderTargetView(target, nullptr, &view)), "fixture render-target view");
    const D3D11_VIEWPORT viewport{0, 0, float(w), float(h), 0, 1};
    context->RSSetViewports(1, &viewport);
    context->OMSetRenderTargets(1, view.GetAddressOf(), nullptr);
    context->PSSetShader(shader, nullptr, 0);
    context->Draw(3, 0);
    context->OMSetRenderTargets(0, nullptr, nullptr);
  }

  void read(ID3D11Texture2D* source, UINT w, UINT h, std::ofstream& file) const {
    auto staged = image(DXGI_FORMAT_R16G16B16A16_FLOAT, w, h, 0);
    context->CopyResource(staged.Get(), source);
    D3D11_MAPPED_SUBRESOURCE data{};
    require(SUCCEEDED(context->Map(staged.Get(), 0, D3D11_MAP_READ, 0, &data)), "fixture FP16 readback");
    for (UINT y = 0; y < h; ++y)
      file.write(static_cast<const char*>(data.pData) + y * data.RowPitch, w * 8);
    context->Unmap(staged.Get(), 0);
    require(bool(file), "write FP16 readback");
  }
};

void check_receipts(const FrameReceipt& world) {
  require(frame_path(world, true) == FramePath::hdr_world, "complete graph reaches HDR");
  auto test = world;
  test.movie = world.key;
  require(frame_path(test, true) == FramePath::sdr_paper_white, "current-frame movie blocks scene lift");
  --test.movie.frame;
  require(frame_path(test, true) == FramePath::hdr_world, "previous-frame movie does not block the new frame");
  test = world;
  --test.grade.key.frame;
  require(frame_path(test, true) == FramePath::sdr_paper_white, "stale grade takes the SDR paper-white path");
  test = world;
  ++test.hud.key.generation;
  require(frame_path(test, true) == FramePath::sdr_paper_white, "old swapchain generation cannot supply HUD");
  test = world;
  test.grade_copy.source = world.hud.source;
  require(frame_path(test, true) == FramePath::sdr_paper_white, "broken resource identity blocks scene lift");
  test = world;
  ++test.final_copy.target;
  require(frame_path(test, true) == FramePath::stock, "unverified completed buffer follows stock");
  require(frame_path(world, false) == FramePath::stock, "unvalidated HDR output follows stock");
}

template <class T>
uintptr_t address(const ComPtr<T>& texture) { return reinterpret_cast<uintptr_t>(texture.Get()); }
}  // namespace

int main(int argc, char** argv) {
  require(argc == 4, "usage: anvil11_hdr_compose_test PACKED_WITNESS UNITY_DXBC FLOAT16_OUTPUT");
  std::ifstream input(argv[1], std::ios::binary);
  std::array<UINT, 2> size{};
  input.read(reinterpret_cast<char*>(size.data()), sizeof(size));
  const auto [w, h] = size;
  require(input && w && h && w <= 4096 && h <= 2160, "fixture dimensions");
  std::vector<uint8_t> ramp(size_t(w) * h * 8);
  input.read(reinterpret_cast<char*>(ramp.data()), ramp.size());
  std::array<std::vector<uint8_t>, 4> stock;
  for (auto& layer : stock) {
    layer.resize(size_t(w) * h * 4);
    input.read(reinterpret_cast<char*>(layer.data()), layer.size());
  }
  require(bool(input), "all fixture layers");

  Fixture gpu;
  constexpr auto kFP16 = DXGI_FORMAT_R16G16B16A16_FLOAT, kRGBA = DXGI_FORMAT_R8G8B8A8_UNORM;
  constexpr UINT kSRV = D3D11_BIND_SHADER_RESOURCE, kRT = D3D11_BIND_RENDER_TARGET;
  auto radiance = gpu.image(kFP16, w, h, kSRV, 1, ramp.data(), w * 8);
  const float gain = 1;
  const uint64_t no_bloom = 0;
  auto exposure = gpu.image(DXGI_FORMAT_R32_FLOAT, 1, 1, kSRV, 1, &gain, sizeof(gain));
  auto bloom = gpu.image(kFP16, 1, 1, kSRV, 1, &no_bloom, sizeof(no_bloom));
  auto linear = gpu.image(kFP16, w, h, kSRV | kRT);
  std::ifstream found(argv[2], std::ios::binary);
  require(bool(found), "open original tone-map program");
  const std::vector<uint8_t> original{std::istreambuf_iterator<char>(found), {}};
  std::vector<uint8_t> tap;
  require(linear_tap_shader(original.data(), original.size(), tap), "exact native shader prefix");
  const auto tonemap = gpu.pixel(tap.data(), tap.size());
  float pass[36][4]{}, film[11][4]{};
  pass[35][1] = 1;
  gpu.cb(2, pass, sizeof(pass));
  gpu.cb(5, film, sizeof(film));
  gpu.texture(0, radiance.Get());
  gpu.texture(1, exposure.Get());
  gpu.texture(2, bloom.Get());
  D3D11_SAMPLER_DESC desc{};
  desc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
  desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  desc.MaxLOD = D3D11_FLOAT32_MAX;
  ComPtr<ID3D11SamplerState> sampler;
  require(SUCCEEDED(gpu.device->CreateSamplerState(&desc, &sampler)), "fixture point sampler");
  ID3D11SamplerState* samplers[]{sampler.Get(), sampler.Get(), sampler.Get()};
  gpu.context->PSSetSamplers(0, 3, samplers);
  gpu.draw(tonemap.Get(), linear.Get(), w, h);

  auto graded = gpu.image(kRGBA, w, h, kSRV, 1, stock[0].data(), w * 4);
  auto resolved_hud = gpu.image(kRGBA, w, h, kSRV, 1, stock[1].data(), w * 4);
  UINT quality = 0;
  UINT samples = 2;
  gpu.device->CheckMultisampleQualityLevels(kRGBA, samples, &quality);
  if (!quality) {
    samples = 4;
    gpu.device->CheckMultisampleQualityLevels(kRGBA, samples, &quality);
  }
  require(quality != 0, "multisample support for the archived HUD fixture");
  auto hud = gpu.image(kRGBA, w, h, kSRV | kRT, samples);
  auto complete = gpu.image(kRGBA, w, h, kSRV, 1, stock[2].data(), w * 4);
  auto movie = gpu.image(kRGBA, w, h, kSRV, 1, stock[3].data(), w * 4);
  // The archive stores resolved HUD values. Seed identical values into the
  // samples so the two-sample average is exercised without inventing coverage.
  const auto fill = gpu.pixel(kFixtureShader, "exactCopy");
  gpu.texture(0, resolved_hud.Get());
  gpu.draw(fill.Get(), hud.Get(), w, h);

  const FrameKey key{1, 4221};
  auto tone = gpu.image(kRGBA, w, h, kSRV);
  FrameReceipt frame{key, {}, address(complete), address(linear),
                     {key, address(radiance), address(tone)}, {key, address(tone), address(graded)},
                     {key, address(graded), address(tone)}, {key, address(hud), address(tone)},
                     {key, address(tone), address(complete)}};
  check_receipts(frame);
  const auto world_program = gpu.pixel(kComposeShader, "composeWorld");
  const auto sdr_program = gpu.pixel(kComposeShader, "paperWhiteOnly");
  constexpr float output_parameters[]{203, 1000, 4, 12};
  gpu.cb(0, output_parameters, sizeof(output_parameters));
  gpu.texture(0, linear.Get());
  gpu.texture(1, graded.Get());
  gpu.texture(2, hud.Get());
  gpu.texture(3, complete.Get());
  auto carrier = gpu.image(kFP16, w, h, kRT);
  std::ofstream measured(argv[3], std::ios::binary);
  gpu.read(linear.Get(), w, h, measured);
  auto render = [&](const FrameReceipt& receipt) {
    const auto path = frame_path(receipt, true);
    require(path != FramePath::stock, "fixture has a complete SDR image");
    gpu.draw(path == FramePath::hdr_world ? world_program.Get() : sdr_program.Get(), carrier.Get(), w, h);
    gpu.read(carrier.Get(), w, h, measured);
  };
  render(frame);
  --frame.grade.key.frame;
  render(frame);
  ++frame.grade.key.frame;
  frame.movie = key;
  frame.final_copy.target = frame.game_buffer = address(movie);
  gpu.texture(3, movie.Get());
  render(frame);
  std::printf("%ux%u DXBC tap, world compose (MSAA %u), stale-grade fallback and movie written as FP16\n", w, h, samples);
}

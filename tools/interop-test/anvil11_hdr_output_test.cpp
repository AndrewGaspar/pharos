// Exercise the scRGB sink's strict display/texture gates and an isolated FP16 GPU copy.
// x86_64-w64-mingw32-g++ -std=c++20 -O2 -static -Isrc tools/interop-test/anvil11_hdr_output_test.cpp
//   src/ports/anvil11_hdr_{output,scene}.cpp src/world/lodpatch.cpp
//   -ld3d11 -ld3dcompiler -ldxguid -o anvil11_hdr_output_test.exe
#include "ports/anvil11_hdr_output.h"
#include "ports/anvil11_hdr_scene.h"

#include <d3dcompiler.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <vector>

namespace {
using Microsoft::WRL::ComPtr;
using namespace anvil11::hdr;

void require(bool okay, const char* what) {
  if (okay) return;
  std::fprintf(stderr, "FAIL: %s\n", what);
  std::exit(1);
}

using Pixel = std::array<std::uint16_t, 4>;
constexpr Pixel kSamples[] = {
    {0, 0, 0, 0x3c00},               // black
    {0x3c00, 0x3c00, 0x3c00, 0x3c00},  // 80 nits
    {0x4100, 0x4100, 0x4100, 0x3c00},  // 200 nits
    {0x4a40, 0x4a40, 0x4a40, 0x3c00},  // 1,000 nits
    {0xb400, 0x4000, 0x4800, 0x3c00},  // extended Rec.709 gamut
};

D3D11_TEXTURE2D_DESC texture_desc() {
  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = std::size(kSamples);
  desc.Height = desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
  desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  return desc;
}

void policy() {
  DXGI_OUTPUT_DESC1 hdr{};
  hdr.AttachedToDesktop = TRUE;
  hdr.Monitor = reinterpret_cast<HMONITOR>(1);
  hdr.BitsPerColor = 10;
  hdr.ColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
  hdr.MaxLuminance = 1000;
  require(active_hdr_display(hdr), "active HDR positive control");
  auto invalid = hdr;
  invalid.ColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
  require(!active_hdr_display(invalid), "reject SDR even with ten-bit desktop");
  invalid = hdr;
  invalid.ColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
  require(!active_hdr_display(invalid), "scRGB swapchain space does not establish HDR output");
  invalid = hdr;
  invalid.AttachedToDesktop = FALSE;
  require(!active_hdr_display(invalid), "reject detached output");
  invalid = hdr;
  invalid.MaxLuminance = std::numeric_limits<float>::quiet_NaN();
  require(!active_hdr_display(invalid), "reject nonfinite luminance");

  auto format = texture_desc();
  require(scrgb_buffer(format, format.Width, format.Height), "accept full-resolution FP16");
  require(!scrgb_buffer(format, format.Width + 1, format.Height), "reject stale extent");
  format.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  require(!scrgb_buffer(format, format.Width, format.Height), "reject SDR back buffer");
  format = texture_desc();
  format.SampleDesc.Count = 2;
  require(!scrgb_buffer(format, format.Width, format.Height), "reject MSAA source");

  Output output{hdr.Monitor, 4, 1, hdr.MaxLuminance};
  require(enable_scrgb(nullptr, nullptr, output) == E_POINTER && !output.monitor, "failure clears previous receipt");
}

void exact_copy() {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                      &device, nullptr, &context)), "D3D11 device");

  auto desc = texture_desc();
  const D3D11_SUBRESOURCE_DATA data{kSamples, sizeof(kSamples), 0};
  ComPtr<ID3D11Texture2D> image, target, stage;
  require(SUCCEEDED(device->CreateTexture2D(&desc, &data, &image)), "source texture");
  desc.BindFlags = D3D11_BIND_RENDER_TARGET;
  require(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &target)), "carrier texture");
  desc.BindFlags = 0;
  desc.Usage = D3D11_USAGE_STAGING;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  require(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &stage)), "staging texture");

  // This isolated copy uses a synthetic receipt. It tests bytes, not an HDR display.
  const Output accepted{reinterpret_cast<HMONITOR>(1), desc.Width, desc.Height, 1000};
  require(!copy_scrgb(context.Get(), image.Get(), target.Get(), {}), "copy rejects missing receipt");
  require(copy_scrgb(context.Get(), image.Get(), target.Get(), accepted), "qualified copy");
  context->CopyResource(stage.Get(), target.Get());
  D3D11_MAPPED_SUBRESOURCE pixels{};
  require(SUCCEEDED(context->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &pixels)), "readback");
  require(std::memcmp(pixels.pData, kSamples, sizeof(kSamples)) == 0, "all FP16 channels survive byte for byte");
  context->Unmap(stage.Get(), 0);
}

void sdr_display_control() {
  ComPtr<ID3D11Device> device;
  require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                     &device, nullptr, nullptr)), "SDR control device");
  ComPtr<IDXGIDevice> dxgi;
  ComPtr<IDXGIAdapter> adapter;
  ComPtr<IDXGIFactory2> factory;
  require(SUCCEEDED(device.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
          SUCCEEDED(adapter->GetParent(IID_PPV_ARGS(&factory))), "SDR control factory");
  const HWND window = CreateWindowExW(0, L"STATIC", L"HDR transport negative control", WS_OVERLAPPEDWINDOW,
                                      0, 0, 320, 240, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  require(window != nullptr, "SDR control HWND");
  ShowWindow(window, SW_SHOW);
  DXGI_SWAP_CHAIN_DESC1 desc{};
  desc.Width = 320;
  desc.Height = 240;
  desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  desc.SampleDesc.Count = 1;
  desc.BufferCount = 2;
  desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  ComPtr<IDXGISwapChain1> candidate;
  const auto fp16 = factory->CreateSwapChainForHwnd(device.Get(), window, &desc, nullptr, nullptr, &candidate);
  if (SUCCEEDED(fp16)) {
    ComPtr<ID3D11Texture2D> physical;
    require(SUCCEEDED(candidate->GetBuffer(0, IID_PPV_ARGS(&physical))), "SDR control FP16 carrier");
    Output rejected;
    const auto capability = enable_scrgb(candidate.Get(), physical.Get(), rejected);
    require(FAILED(capability) && !rejected.monitor, "an actual SDR display rejects FP16 HDR enable");
    std::printf("actual software SDR output rejected the FP16 carrier (0x%08lx)\n", capability);
    physical.Reset();
    candidate.Reset();
  } else {
    std::printf("software display rejected provisional FP16 flip creation (0x%08lx)\n", fp16);
  }
  desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.BufferCount = 1;
  desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
  ComPtr<IDXGISwapChain1> stock;
  require(SUCCEEDED(factory->CreateSwapChainForHwnd(device.Get(), window, &desc, nullptr, nullptr, &stock)),
          "stock SDR chain remains usable");
  ComPtr<ID3D11Texture2D> physical;
  require(SUCCEEDED(stock->GetBuffer(0, IID_PPV_ARGS(&physical))) && SUCCEEDED(stock->Present(0, 0)),
          "stock SDR first Present");
  D3D11_TEXTURE2D_DESC actual{};
  physical->GetDesc(&actual);
  require(actual.Format == DXGI_FORMAT_R8G8B8A8_UNORM, "stock SDR format 28");
  std::puts("stock RGBA8 chain presented normally");
  physical.Reset();
  stock.Reset();
  DestroyWindow(window);
}

void exact_tap(const char* path, bool syndicate) {
  std::ifstream file(path, std::ios::binary);
  require(bool(file), "read retail shader fixture");
  std::vector<uint8_t> original{std::istreambuf_iterator<char>(file), {}}, sidecar;
  require(linear_tap_shader(original.data(), original.size(), sidecar), "accept exact retail shader");
  original.back() ^= 1;
  std::vector<uint8_t> rejected;
  require(!linear_tap_shader(original.data(), original.size(), rejected), "reject changed DXBC body");

  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                     &device, nullptr, &context)), "tap D3D11 device");
  ComPtr<ID3D11PixelShader> ps;
  require(SUCCEEDED(device->CreatePixelShader(sidecar.data(), sidecar.size(), nullptr, &ps)), "create exact prefix tap");
  constexpr char vs_source[] = R"(
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V main(uint i : SV_VertexID) {
  V v;
  v.pos = float4(float2((i << 1) & 2, i & 2) * float2(2,-2) + float2(-1,1), 0, 1);
  v.uv = float2(.25,.5);
  return v;
}
)";
  ComPtr<ID3DBlob> bytecode;
  require(SUCCEEDED(D3DCompile(vs_source, sizeof(vs_source), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0,
                              &bytecode, nullptr)), "compile fixture VS");
  ComPtr<ID3D11VertexShader> vs;
  require(SUCCEEDED(device->CreateVertexShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(), nullptr, &vs)),
          "create fixture VS");

  auto input = [&](DXGI_FORMAT format, UINT width, UINT pitch, const void* initial) {
    auto desc = texture_desc();
    desc.Width = width;
    desc.Format = format;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA data{initial, pitch, 0};
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11ShaderResourceView> view;
    require(SUCCEEDED(device->CreateTexture2D(&desc, &data, &texture)), "create tap texture");
    require(SUCCEEDED(device->CreateShaderResourceView(texture.Get(), nullptr, &view)), "create tap texture view");
    return view;
  };
  const Pixel scene{0x4200, 0x4400, 0x4500, 0x3c00}, bloom{0x3c00, 0x4000, 0x4200, 0x3800};
  const float exposure = 2;
  const float adjustment[]{1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
  auto scene_view = input(DXGI_FORMAT_R16G16B16A16_FLOAT, 1, sizeof(scene), scene.data());
  auto exposure_view = input(DXGI_FORMAT_R32_FLOAT, 1, sizeof(exposure), &exposure);
  auto bloom_view = input(DXGI_FORMAT_R16G16B16A16_FLOAT, 1, sizeof(bloom), bloom.data());
  auto adjustment_view = input(DXGI_FORMAT_R32_FLOAT, 11, sizeof(adjustment), adjustment);
  ID3D11ShaderResourceView* views[]{scene_view.Get(), exposure_view.Get(), bloom_view.Get()};
  context->PSSetShaderResources(0, 3, views);
  context->PSSetShaderResources(10, 1, adjustment_view.GetAddressOf());
  const float adaptation[]{0, 0, 0, 0, 0, 13, 0, 0, 0};
  D3D11_BUFFER_DESC structured_desc{};
  structured_desc.ByteWidth = structured_desc.StructureByteStride = sizeof(adaptation);
  structured_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  structured_desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
  const D3D11_SUBRESOURCE_DATA structured_data{adaptation, 0, 0};
  ComPtr<ID3D11Buffer> structured;
  ComPtr<ID3D11ShaderResourceView> adaptation_view;
  D3D11_SHADER_RESOURCE_VIEW_DESC structured_view{};
  structured_view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
  structured_view.Buffer.NumElements = 1;
  require(SUCCEEDED(device->CreateBuffer(&structured_desc, &structured_data, &structured)) &&
          SUCCEEDED(device->CreateShaderResourceView(structured.Get(), &structured_view, &adaptation_view)),
          "structured adaptation");
  context->PSSetShaderResources(5, 1, adaptation_view.GetAddressOf());

  auto constants = [&](UINT slot, UINT bytes, const void* data) {
    const D3D11_BUFFER_DESC desc{bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    const D3D11_SUBRESOURCE_DATA initial{data, 0, 0};
    ComPtr<ID3D11Buffer> buffer;
    require(SUCCEEDED(device->CreateBuffer(&desc, &initial, &buffer)), "tap constant buffer");
    context->PSSetConstantBuffers(slot, 1, buffer.GetAddressOf());
  };
  float pass[36][4]{};
  pass[35][1] = 0.5f;
  constants(2, sizeof(pass), pass);
  float film[13][4]{};
  film[1][0] = 1;
  film[1][1] = 10;  // grain must not drive the HDR tap
  film[syndicate ? 11 : 10][0] = 2;
  film[12][0] = 1;
  constants(5, syndicate ? sizeof(film) : 176, film);

  D3D11_SAMPLER_DESC sampling{};
  sampling.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
  sampling.AddressU = sampling.AddressV = sampling.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampling.MaxLOD = D3D11_FLOAT32_MAX;
  ComPtr<ID3D11SamplerState> sampler;
  require(SUCCEEDED(device->CreateSamplerState(&sampling, &sampler)), "tap sampler");
  ID3D11SamplerState* samplers[]{sampler.Get(), sampler.Get(), sampler.Get()};
  context->PSSetSamplers(0, 3, samplers);
  context->PSSetSamplers(12, 1, sampler.GetAddressOf());

  auto dest = texture_desc();
  dest.Width = 1;
  dest.BindFlags = D3D11_BIND_RENDER_TARGET;
  ComPtr<ID3D11Texture2D> target, staged;
  ComPtr<ID3D11RenderTargetView> rtv;
  require(SUCCEEDED(device->CreateTexture2D(&dest, nullptr, &target)) &&
          SUCCEEDED(device->CreateRenderTargetView(target.Get(), nullptr, &rtv)), "tap target");
  dest.BindFlags = 0;
  dest.Usage = D3D11_USAGE_STAGING;
  dest.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  require(SUCCEEDED(device->CreateTexture2D(&dest, nullptr, &staged)), "tap readback staging");
  const D3D11_VIEWPORT viewport{0, 0, 1, 1, 0, 1};
  context->RSSetViewports(1, &viewport);
  context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  context->VSSetShader(vs.Get(), nullptr, 0);
  context->PSSetShader(ps.Get(), nullptr, 0);
  context->Draw(3, 0);
  context->OMSetRenderTargets(0, nullptr, nullptr);
  context->CopyResource(staged.Get(), target.Get());
  D3D11_MAPPED_SUBRESOURCE pixels{};
  require(SUCCEEDED(context->Map(staged.Get(), 0, D3D11_MAP_READ, 0, &pixels)), "tap readback");
  const Pixel actual = *static_cast<const Pixel*>(pixels.pData);
  context->Unmap(staged.Get(), 0);

  // Exposure × global scale × local adjustment (Syndicate only), plus bloom,
  // followed by division by 2 and the exact vignette factor 15/16.
  const Pixel expected = syndicate ? Pixel{0x4290, 0x44b0, 0x4618, 0x3c00} : Pixel{0x3f80, 0x41a0, 0x4380, 0x3c00};
  for (size_t i = 0; i < actual.size(); ++i)
    require(std::abs(int(actual[i]) - int(expected[i])) <= 1, "match linear exposure and bloom");
  std::printf("%s retail prefix: scRGB-independent linear RGBA half %04x %04x %04x %04x\n",
              syndicate ? "Syndicate" : "Unity", actual[0], actual[1], actual[2], actual[3]);
}
}  // namespace

int main(int argc, char** argv) {
  policy();
  std::puts("scRGB display and resource guards passed");
  if (argc == 2 && std::strcmp(argv[1], "--copy") == 0) {
    exact_copy();
    std::puts("FP16 copy preserved all 20 channels, including 1,000 nits and negative wide-gamut values");
  }
  if (argc == 4 && std::strcmp(argv[1], "--tap") == 0) {
    exact_tap(argv[2], false);
    exact_tap(argv[3], true);
  }
  if (argc == 2 && std::strcmp(argv[1], "--display") == 0) sdr_display_control();
}

#include "ports/anvil11_hdr_output.h"

#include <wrl/client.h>

#include <cmath>

namespace anvil11::hdr {
namespace {

using Microsoft::WRL::ComPtr;
constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr DXGI_COLOR_SPACE_TYPE kSpace = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;

bool flip(const DXGI_SWAP_CHAIN_DESC1& desc) {
  return desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD || desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
}

}  // namespace

bool active_hdr_display(const DXGI_OUTPUT_DESC1& display) {
  return display.AttachedToDesktop && display.Monitor && display.BitsPerColor >= 10 &&
         display.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 &&
         std::isfinite(display.MaxLuminance) && display.MaxLuminance > 80.0f;
}

bool query_hdr_display(IDXGIOutput* output, DXGI_OUTPUT_DESC1& display) {
  ComPtr<IDXGIOutput6> actual;
  display = {};
  return output && SUCCEEDED(output->QueryInterface(IID_PPV_ARGS(&actual))) &&
         SUCCEEDED(actual->GetDesc1(&display)) && active_hdr_display(display);
}

bool scrgb_buffer(const D3D11_TEXTURE2D_DESC& buffer, UINT width, UINT height) {
  return width && height && buffer.Width == width && buffer.Height == height && buffer.Format == kFormat &&
         buffer.SampleDesc.Count == 1 && buffer.SampleDesc.Quality == 0 && buffer.MipLevels == 1 &&
         buffer.ArraySize == 1 && buffer.Usage == D3D11_USAGE_DEFAULT;
}

HRESULT enable_scrgb(IDXGISwapChain* physical, ID3D11Texture2D* buffer, Output& output, Negotiation* report) {
  output = {};
  Negotiation scratch;
  auto& record = report ? *report : scratch;
  record = {};
  if (!physical || !buffer) return E_POINTER;
  ComPtr<IDXGISwapChain3> chain;
  HRESULT hr = physical->QueryInterface(IID_PPV_ARGS(&chain));
  if (FAILED(hr)) return hr;
  DXGI_SWAP_CHAIN_DESC1 desc{};
  if (FAILED(hr = chain->GetDesc1(&desc))) return hr;
  D3D11_TEXTURE2D_DESC surface{};
  buffer->GetDesc(&surface);
  ComPtr<ID3D11Device> owner, buffer_device;
  if (FAILED(hr = chain->GetDevice(IID_PPV_ARGS(&owner)))) return hr;
  buffer->GetDevice(&buffer_device);
  if (!flip(desc) || desc.Format != kFormat || owner != buffer_device ||
      !(surface.BindFlags & D3D11_BIND_RENDER_TARGET) || !scrgb_buffer(surface, desc.Width, desc.Height))
    return DXGI_ERROR_UNSUPPORTED;

  ComPtr<IDXGIOutput> containing;
  if (FAILED(record.containing = chain->GetContainingOutput(&containing))) return record.containing;
  ComPtr<IDXGIOutput6> adapter_output;
  if (FAILED(record.describe = containing.As(&adapter_output))) return record.describe;
  DXGI_OUTPUT_DESC1 display{};
  if (FAILED(record.describe = adapter_output->GetDesc1(&display))) return record.describe;
  record.display_space = display.ColorSpace;
  record.bits = display.BitsPerColor;
  record.max_nits = display.MaxLuminance;
  if (!active_hdr_display(display)) return DXGI_ERROR_UNSUPPORTED;

  if (FAILED(record.check = chain->CheckColorSpaceSupport(kSpace, &record.support))) return record.check;
  if (!(record.support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)) return DXGI_ERROR_UNSUPPORTED;
  if (FAILED(record.set = chain->SetColorSpace1(kSpace))) return record.set;
  output = {display.Monitor, surface.Width, surface.Height, display.MaxLuminance};
  return S_OK;
}

bool copy_scrgb(ID3D11DeviceContext* context, ID3D11Texture2D* image, ID3D11Texture2D* buffer, const Output& output) {
  if (!output.monitor || !context || !image || !buffer || image == buffer ||
      context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
    return false;
  D3D11_TEXTURE2D_DESC source{}, destination{};
  image->GetDesc(&source);
  buffer->GetDesc(&destination);
  if (!scrgb_buffer(source, output.width, output.height) || !scrgb_buffer(destination, output.width, output.height))
    return false;
  ComPtr<ID3D11Device> device, source_device, destination_device;
  context->GetDevice(&device);
  image->GetDevice(&source_device);
  buffer->GetDevice(&destination_device);
  if (device != source_device || device != destination_device) return false;
  context->CopyResource(buffer, image);
  return true;
}

}  // namespace anvil11::hdr

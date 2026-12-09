#include "ports/anvil11_hdr_stereo.h"

#include "ports/anvil11_stereo.h"

#include <cmath>
#include <cstring>
#include <new>
#include <utility>

namespace anvil11::hdr {
namespace {

using Microsoft::WRL::ComPtr;
constexpr size_t kPixelBytes = 8;
// Readbacks are discretionary. Bound the diagnostic allocation without
// imposing a separate limit on the actual bit-copy path.
constexpr uint64_t kCaptureBytes = 128ull * 1024 * 1024;

bool owned_fp16(ID3D11Device* owner, ID3D11Texture2D* image, UINT width, UINT height) {
  if (!image) return false;
  D3D11_TEXTURE2D_DESC desc{};
  image->GetDesc(&desc);
  ComPtr<ID3D11Device> device;
  image->GetDevice(&device);
  return device.Get() == owner && scrgb_buffer(desc, width, height);
}

bool witnessed(const StereoEyeImage& image, StereoStamp stamp, OpticalEye eye, FramePath path) {
  return image.stamp == stamp && image.eye == eye && image.native.key == stamp.carrier &&
         frame_path(image.native, true) == path;
}

bool same_epoch(StereoStamp a, StereoStamp b) {
  return a.chain == b.chain && a.carrier.generation == b.carrier.generation;
}

bool stage(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* src,
           ComPtr<ID3D11Texture2D>& out) {
  D3D11_TEXTURE2D_DESC d{};
  src->GetDesc(&d);
  d.Usage = D3D11_USAGE_STAGING;
  d.BindFlags = d.MiscFlags = 0;
  d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  if (FAILED(device->CreateTexture2D(&d, nullptr, &out))) return false;
  context->CopyResource(out.Get(), src);
  return true;
}

bool read(ID3D11DeviceContext* context, ID3D11Texture2D* src, std::vector<uint8_t>& pixels) {
  D3D11_TEXTURE2D_DESC d{};
  src->GetDesc(&d);
  const size_t row_bytes = size_t(d.Width) * kPixelBytes;
  pixels.resize(row_bytes * d.Height);
  D3D11_MAPPED_SUBRESOURCE mapped{};
  if (FAILED(context->Map(src, 0, D3D11_MAP_READ, 0, &mapped))) return false;
  const bool valid = mapped.pData && mapped.RowPitch >= row_bytes;
  if (valid) {
    const auto* rows = static_cast<const uint8_t*>(mapped.pData);
    for (UINT y = 0; y != d.Height; ++y)
      std::memcpy(pixels.data() + y * row_bytes, rows + size_t(y) * mapped.RowPitch, row_bytes);
  }
  context->Unmap(src, 0);
  return valid;
}

}  // namespace

bool StereoPair::prepare(bool opted_in, ID3D11DeviceContext* context, ID3D11Texture2D* physical,
                         const Output& output, StereoStamp stamp, StereoContent content, const StereoEyeImage& left,
                         const StereoEyeImage* right, bool swapped, bool capture) {
  const bool unfinished = pending_.has_value();
  invalidate();
  if (unfinished || !opted_in || !context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE ||
      !stamp.chain || !stamp.carrier.generation || !stamp.carrier.frame || !output.monitor ||
      !std::isfinite(output.max_nits) || output.max_nits <= 80 || (output.width & 1))
    return false;
  if (same_epoch(stamp, last_presented_) &&
      (stamp.carrier.frame <= last_presented_.carrier.frame || stamp.render_serial <= last_presented_.render_serial))
    return false;
  const bool world = content == StereoContent::world;
  const auto path = world ? FramePath::hdr_world : FramePath::sdr_paper_white;
  if (!witnessed(left, stamp, OpticalEye::left, path)) return false;
  if (world) {
    if (!right || !witnessed(*right, stamp, OpticalEye::right, path) || left.image == right->image)
      return false;
  } else if (content != StereoContent::flat_paper_white || right) {
    return false;
  }

  ComPtr<ID3D11Device> device, chain_device;
  context->GetDevice(&device);
  if (FAILED(stamp.chain->GetDevice(IID_PPV_ARGS(&chain_device))) || device != chain_device) return false;
  auto* second = world ? right->image : left.image;
  const UINT width = output.width / 2, height = output.height;
  if (physical == left.image || physical == second ||
      !owned_fp16(device.Get(), physical, output.width, height) ||
      !owned_fp16(device.Get(), left.image, width, height) || !owned_fp16(device.Get(), second, width, height))
    return false;
  D3D11_TEXTURE2D_DESC target{};
  physical->GetDesc(&target);
  if (!(target.BindFlags & D3D11_BIND_RENDER_TARGET)) return false;

  stereo::copy_full_pair(context, physical, width, left.image, second, swapped);
  if (FAILED(device->GetDeviceRemovedReason())) return false;
  auto& pending = pending_.emplace();
  pending.context = context;
  pending.record = {stamp, content, 0, width, height, swapped, left.native.movie == stamp.carrier, capture, std::nullopt};
  if (capture && uint64_t(output.width) * height * kPixelBytes * 2 <= kCaptureBytes &&
      (!stage(device.Get(), context, left.image, pending.staging[0]) ||
       !stage(device.Get(), context, second, pending.staging[1]) ||
       !stage(device.Get(), context, physical, pending.staging[2])))
    pending.staging = {};
  return true;
}

std::optional<StereoPresent> StereoPair::submitted(ID3D11DeviceContext* context, StereoStamp stamp, uint64_t present_seq,
                                                  UINT flags, bool full_image, HRESULT result) {
  auto pending = std::move(pending_);
  invalidate();
  if (!pending || pending->context != context || pending->record.stamp != stamp || !present_seq ||
      (flags & DXGI_PRESENT_TEST) || !full_image || result != S_OK ||
      (same_epoch(stamp, last_presented_) && present_seq <= last_present_seq_))
    return std::nullopt;
  auto& record = pending->record;
  record.present_seq = present_seq;
  last_presented_ = stamp;
  last_present_seq_ = present_seq;
  if (pending->staging[0]) {
    try {
      std::array<std::vector<uint8_t>, 3> pixels;
      if (read(context, pending->staging[0].Get(), pixels[0]) && read(context, pending->staging[1].Get(), pixels[1]) &&
          read(context, pending->staging[2].Get(), pixels[2]))
        record.images = std::move(pixels);
    } catch (const std::bad_alloc&) {
      // Dropping an optional capture leaves the actual presentation receipt intact.
    }
  }
  return std::move(record);
}

void StereoPair::invalidate() { pending_.reset(); }

}  // namespace anvil11::hdr

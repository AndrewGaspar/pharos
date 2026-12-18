// FSR 3.1 upscaler on D3D11: a D3D11 implementation of the FidelityFX SDK's backend interface
// (FfxInterface), written for Pharos from the interface's contract in ffx_interface.h, and the
// per-eye FSR contexts driven through the SDK's own host code (ffx_fsr3upscaler.cpp, unmodified).
//
// D3D11 does the work a D3D12/Vulkan backend has to do by hand: resource state transitions and UAV
// barriers between dispatches are implicit, so FFX_GPU_JOB_BARRIER is a no-op, and constant data is
// uploaded with Map(WRITE_DISCARD) per dispatch. Everything runs on the immediate context the caller
// hands in, under the caller's private device context state.
#include "fsr/fsr.h"
#include "core/ctxgate.h"

#include <windows.h>
#include <d3d11_1.h>
#include <wrl/client.h>

#include <bit>  // std::popcount, which the SDK headers use without including it
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-variable"  // ffx_types.h's s_FfxViewDescInit
#include <FidelityFX/host/ffx_fsr3upscaler.h>
#include <FidelityFX/host/ffx_frameinterpolation.h>
#include <FidelityFX/host/ffx_message.h>
#include <FidelityFX/host/ffx_opticalflow.h>
#pragma GCC diagnostic pop

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core/log.h"
#include "fsr/hlsl.h"
#include "fsr/shaders.h"

using Microsoft::WRL::ComPtr;

// The SDK's message hooks (ffx_message.cpp isn't built: it needs MSVC's swprintf_s). Used only by
// FFX_FSR3UPSCALER_ENABLE_DEBUG_CHECKING, which Pharos doesn't set.
namespace {
ffxMessageCallback g_ffx_message = nullptr;
}
extern "C" {
void ffxSetPrintMessageCallback(ffxMessageCallback callback, uint32_t) { g_ffx_message = callback; }
void ffxPrintMessage(uint32_t type, const wchar_t* message) {
  if (g_ffx_message) g_ffx_message(type, message);
  else ACO_LOG("fsr: sdk %s: %ls", type == FFX_MESSAGE_TYPE_ERROR ? "error" : "warning", message);
}
}

namespace aco::fsr {

namespace {

constexpr uint32_t kAmd = 0x1002;

DXGI_FORMAT dxgi_format(FfxSurfaceFormat f) {
  switch (f) {
    case FFX_SURFACE_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_TYPELESS;
    case FFX_SURFACE_FORMAT_R32G32B32A32_UINT: return DXGI_FORMAT_R32G32B32A32_UINT;
    case FFX_SURFACE_FORMAT_R32G32B32A32_FLOAT: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case FFX_SURFACE_FORMAT_R32G32B32_FLOAT: return DXGI_FORMAT_R32G32B32_FLOAT;
    case FFX_SURFACE_FORMAT_R32G32_FLOAT: return DXGI_FORMAT_R32G32_FLOAT;
    case FFX_SURFACE_FORMAT_R8_UINT: return DXGI_FORMAT_R8_UINT;
    case FFX_SURFACE_FORMAT_R32_UINT: return DXGI_FORMAT_R32_UINT;
    case FFX_SURFACE_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case FFX_SURFACE_FORMAT_R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case FFX_SURFACE_FORMAT_R8G8B8A8_SNORM: return DXGI_FORMAT_R8G8B8A8_SNORM;
    case FFX_SURFACE_FORMAT_R8G8B8A8_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case FFX_SURFACE_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case FFX_SURFACE_FORMAT_B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case FFX_SURFACE_FORMAT_B8G8R8A8_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    case FFX_SURFACE_FORMAT_R11G11B10_FLOAT: return DXGI_FORMAT_R11G11B10_FLOAT;
    case FFX_SURFACE_FORMAT_R10G10B10A2_UNORM: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case FFX_SURFACE_FORMAT_R16G16_FLOAT: return DXGI_FORMAT_R16G16_FLOAT;
    case FFX_SURFACE_FORMAT_R16G16_UINT: return DXGI_FORMAT_R16G16_UINT;
    case FFX_SURFACE_FORMAT_R16G16_SINT: return DXGI_FORMAT_R16G16_SINT;
    case FFX_SURFACE_FORMAT_R16_FLOAT: return DXGI_FORMAT_R16_FLOAT;
    case FFX_SURFACE_FORMAT_R16_UINT: return DXGI_FORMAT_R16_UINT;
    case FFX_SURFACE_FORMAT_R16_UNORM: return DXGI_FORMAT_R16_UNORM;
    case FFX_SURFACE_FORMAT_R16_SNORM: return DXGI_FORMAT_R16_SNORM;
    case FFX_SURFACE_FORMAT_R8_UNORM: return DXGI_FORMAT_R8_UNORM;
    case FFX_SURFACE_FORMAT_R8G8_UNORM: return DXGI_FORMAT_R8G8_UNORM;
    case FFX_SURFACE_FORMAT_R8G8_UINT: return DXGI_FORMAT_R8G8_UINT;
    case FFX_SURFACE_FORMAT_R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case FFX_SURFACE_FORMAT_R9G9B9E5_SHAREDEXP: return DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
    case FFX_SURFACE_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    case FFX_SURFACE_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_TYPELESS;
    case FFX_SURFACE_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    case FFX_SURFACE_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_TYPELESS;
    case FFX_SURFACE_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_TYPELESS;
    case FFX_SURFACE_FORMAT_R8_TYPELESS: return DXGI_FORMAT_R8_TYPELESS;
    case FFX_SURFACE_FORMAT_R8G8_TYPELESS: return DXGI_FORMAT_R8G8_TYPELESS;
    case FFX_SURFACE_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_TYPELESS;
    default: return DXGI_FORMAT_UNKNOWN;
  }
}

uint32_t bytes_per_pixel(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT: return 16;
    case DXGI_FORMAT_R32G32B32_FLOAT: return 12;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R32G32_FLOAT: return 8;
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT: return 1;
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT: return 2;
    default: return 4;
  }
}

// The SDK's description of a texture the caller made (formats Pharos hands it).
FfxSurfaceFormat ffx_format(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: return FFX_SURFACE_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return FFX_SURFACE_FORMAT_R8G8B8A8_SRGB;
    case DXGI_FORMAT_B8G8R8A8_UNORM: return FFX_SURFACE_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return FFX_SURFACE_FORMAT_B8G8R8A8_SRGB;
    case DXGI_FORMAT_R10G10B10A2_UNORM: return FFX_SURFACE_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R11G11B10_FLOAT: return FFX_SURFACE_FORMAT_R11G11B10_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R16G16_FLOAT: return FFX_SURFACE_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_FLOAT: return FFX_SURFACE_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R32_FLOAT: return FFX_SURFACE_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_FLOAT: return FFX_SURFACE_FORMAT_R16_FLOAT;
    case DXGI_FORMAT_R8_UNORM: return FFX_SURFACE_FORMAT_R8_UNORM;
    default: return FFX_SURFACE_FORMAT_UNKNOWN;
  }
}

// Formats cleared with ClearUnorderedAccessViewUint (the clear value's raw bits, as FFX means them).
bool is_uint(DXGI_FORMAT f) {
  return f == DXGI_FORMAT_R32_UINT || f == DXGI_FORMAT_R8_UINT || f == DXGI_FORMAT_R16_UINT || f == DXGI_FORMAT_R16G16_UINT ||
         f == DXGI_FORMAT_R8G8_UINT || f == DXGI_FORMAT_R32G32B32A32_UINT || f == DXGI_FORMAT_R16G16_SINT ||
         f == DXGI_FORMAT_R32G32_UINT || f == DXGI_FORMAT_R32_SINT;
}

// A resource as FSR sees it: an internal texture (all mips: one SRV, one UAV per mip) or structured
// buffer (one SRV, one UAV), or an app resource registered for one dispatch (its views as the caller
// made them).
struct Res {
  ComPtr<ID3D11Resource> res;
  ComPtr<ID3D11ShaderResourceView> srv;
  std::vector<ComPtr<ID3D11UnorderedAccessView>> uav;
  FfxResourceDescription desc{};
  bool uint_format = false;
  bool external = false;
};

// A scheduled job, compacted (FfxGpuJobDescription is ~50 KB).
struct Job {
  FfxGpuJobType type{};
  const Shader* shader = nullptr;
  uint32_t dims[3] = {};
  struct Srv { uint32_t slot; int32_t res; };
  struct Uav { uint32_t slot; int32_t res; uint32_t mip; };
  struct Cb { uint32_t slot, n; uint32_t data[64]; };
  std::vector<Srv> srv;
  std::vector<Uav> uav;
  std::vector<Cb> cb;
  float color[4] = {};
  int32_t target = -1, src = -1, dst = -1;
};

struct Backend {
  ID3D11Device* dev = nullptr;
  uint32_t vendor = 0;
  bool fp16 = false;
  bool lut = false;  // report AMD's 32..64 lanes, so the SDK picks its Lanczos LUT permutations
  std::vector<Res> res;
  std::vector<Job> jobs;
  ComPtr<ID3D11Buffer> cbuf[FFX_MAX_NUM_CONST_BUFFERS];
  ComPtr<ID3D11SamplerState> point, linear;
  std::vector<uint32_t> staged[8];
  int stage_next = 0;
  bool logged_job_error = false;
};

Backend* be(FfxInterface* i) { return static_cast<Backend*>(i->scratchBuffer); }

// A structured buffer (FidelityFX's counters: size bytes of stride-sized elements), zeroed.
bool make_buffer(ID3D11Device* dev, const FfxResourceDescription& d, Res& out) {
  const UINT stride = std::max(4u, d.stride), size = std::max(stride, d.size);
  D3D11_BUFFER_DESC b{};
  b.ByteWidth = size;
  b.Usage = D3D11_USAGE_DEFAULT;
  b.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
  b.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
  b.StructureByteStride = stride;
  std::vector<uint8_t> zero(size, 0);
  D3D11_SUBRESOURCE_DATA sd{zero.data(), 0, 0};
  ComPtr<ID3D11Buffer> buf;
  if (FAILED(dev->CreateBuffer(&b, &sd, &buf))) return false;
  D3D11_SHADER_RESOURCE_VIEW_DESC s{};
  s.Format = DXGI_FORMAT_UNKNOWN;
  s.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
  s.Buffer.FirstElement = 0;
  s.Buffer.NumElements = size / stride;
  D3D11_UNORDERED_ACCESS_VIEW_DESC u{};
  u.Format = DXGI_FORMAT_UNKNOWN;
  u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
  u.Buffer.NumElements = size / stride;
  ComPtr<ID3D11UnorderedAccessView> uav;
  if (FAILED(dev->CreateShaderResourceView(buf.Get(), &s, &out.srv)) || FAILED(dev->CreateUnorderedAccessView(buf.Get(), &u, &uav)))
    return false;
  out.res = buf;
  out.uav.push_back(uav);
  out.desc = d;
  out.uint_format = true;
  return true;
}

bool make_texture(ID3D11Device* dev, const FfxResourceDescription& d, const FfxResourceInitData* init, Res& out) {
  if (d.type == FFX_RESOURCE_TYPE_BUFFER) return make_buffer(dev, d, out);
  const DXGI_FORMAT fmt = dxgi_format(d.format);
  if (fmt == DXGI_FORMAT_UNKNOWN || d.type != FFX_RESOURCE_TYPE_TEXTURE2D) return false;
  D3D11_TEXTURE2D_DESC t{};
  t.Width = std::max(1u, d.width);
  t.Height = std::max(1u, d.height);
  t.MipLevels = d.mipCount;  // 0 = full chain, as in FFX
  t.ArraySize = 1;
  t.Format = fmt;
  t.SampleDesc.Count = 1;
  t.Usage = D3D11_USAGE_DEFAULT;
  t.BindFlags = D3D11_BIND_SHADER_RESOURCE | ((d.usage & FFX_RESOURCE_USAGE_UAV) ? D3D11_BIND_UNORDERED_ACCESS : 0);
  std::vector<uint8_t> fill;
  D3D11_SUBRESOURCE_DATA sd{};
  const uint32_t bpp = bytes_per_pixel(fmt);
  if (init && t.MipLevels == 1 && (init->type == FFX_RESOURCE_INIT_DATA_TYPE_BUFFER || init->type == FFX_RESOURCE_INIT_DATA_TYPE_VALUE)) {
    fill.assign(size_t(t.Width) * t.Height * bpp, init->type == FFX_RESOURCE_INIT_DATA_TYPE_VALUE ? init->value : 0);
    if (init->type == FFX_RESOURCE_INIT_DATA_TYPE_BUFFER && init->buffer)
      memcpy(fill.data(), init->buffer, std::min(fill.size(), init->size));
    sd.pSysMem = fill.data();
    sd.SysMemPitch = t.Width * bpp;
  }
  ComPtr<ID3D11Texture2D> tex;
  if (FAILED(dev->CreateTexture2D(&t, sd.pSysMem ? &sd : nullptr, &tex))) return false;
  tex->GetDesc(&t);
  out.res = tex;
  out.desc = d;
  out.desc.mipCount = t.MipLevels;
  out.uint_format = is_uint(fmt);
  if (FAILED(dev->CreateShaderResourceView(tex.Get(), nullptr, &out.srv))) return false;
  if (t.BindFlags & D3D11_BIND_UNORDERED_ACCESS) {
    for (UINT mip = 0; mip < t.MipLevels; ++mip) {
      D3D11_UNORDERED_ACCESS_VIEW_DESC u{};
      u.Format = fmt;
      u.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
      u.Texture2D.MipSlice = mip;
      ComPtr<ID3D11UnorderedAccessView> v;
      if (FAILED(dev->CreateUnorderedAccessView(tex.Get(), &u, &v))) return false;
      out.uav.push_back(v);
    }
  }
  return true;
}

// ---- FfxInterface ---------------------------------------------------------------------------------

FfxVersionNumber get_sdk_version(FfxInterface*) { return FFX_SDK_MAKE_VERSION(1, 1, 4); }

FfxErrorCode get_memory_usage(FfxInterface*, FfxUInt32, FfxEffectMemoryUsage* out) {
  if (out) *out = {};
  return FFX_OK;
}

FfxErrorCode create_backend_context(FfxInterface*, FfxEffect, FfxEffectBindlessConfig*, FfxUInt32* id) {
  *id = 0;
  return FFX_OK;
}

FfxErrorCode get_caps(FfxInterface* i, FfxDeviceCapabilities* caps) {
  Backend* b = be(i);
  *caps = {};
  caps->maximumSupportedShaderModel = FFX_SHADER_MODEL_5_1;  // no wave intrinsics, no 16-bit types: cs_5_0
  // The SDK picks its Lanczos LUT for 32..64-lane devices (AMD's wave32/wave64); others compute it.
  caps->waveLaneCountMin = 32;
  caps->waveLaneCountMax = b->lut ? 64 : 32;
  caps->fp16Supported = b->fp16;
  return FFX_OK;
}

FfxErrorCode destroy_backend_context(FfxInterface* i, FfxUInt32) {
  Backend* b = be(i);
  b->res.clear();
  b->jobs.clear();
  return FFX_OK;
}

FfxErrorCode create_resource(FfxInterface* i, const FfxCreateResourceDescription* d, FfxUInt32, FfxResourceInternal* out) {
  Backend* b = be(i);
  Res r;
  if (!make_texture(b->dev, d->resourceDescription, &d->initData, r)) {
    ACO_LOG("fsr: creating %ls (%ux%u format %d) failed", d->name ? d->name : L"?", d->resourceDescription.width,
            d->resourceDescription.height, d->resourceDescription.format);
    return FFX_ERROR_BACKEND_API_ERROR;
  }
  out->internalIndex = static_cast<int32_t>(b->res.size());
  b->res.push_back(std::move(r));
  return FFX_OK;
}

// App resources: FfxResource::resource points at a Res made by evaluate() (its views and description).
FfxErrorCode register_resource(FfxInterface* i, const FfxResource* in, FfxUInt32, FfxResourceInternal* out) {
  Backend* b = be(i);
  Res r;
  if (in->resource) r = *static_cast<const Res*>(in->resource);
  r.desc = in->description;
  r.external = true;
  out->internalIndex = static_cast<int32_t>(b->res.size());
  b->res.push_back(std::move(r));
  return FFX_OK;
}

FfxResource get_resource(FfxInterface* i, FfxResourceInternal r) {
  Backend* b = be(i);
  FfxResource out{};
  if (r.internalIndex >= 0 && size_t(r.internalIndex) < b->res.size()) {
    out.resource = &b->res[r.internalIndex];
    out.description = b->res[r.internalIndex].desc;
  }
  out.state = FFX_RESOURCE_STATE_UNORDERED_ACCESS;
  return out;
}

FfxErrorCode unregister_resources(FfxInterface* i, FfxCommandList, FfxUInt32) {
  Backend* b = be(i);
  while (!b->res.empty() && b->res.back().external) b->res.pop_back();
  return FFX_OK;
}

FfxErrorCode register_static_resource(FfxInterface*, const FfxStaticResourceDescription*, FfxUInt32) { return FFX_OK; }

FfxResourceDescription get_resource_description(FfxInterface* i, FfxResourceInternal r) {
  Backend* b = be(i);
  if (r.internalIndex >= 0 && size_t(r.internalIndex) < b->res.size()) return b->res[r.internalIndex].desc;
  return {};
}

FfxErrorCode destroy_resource(FfxInterface* i, FfxResourceInternal r, FfxUInt32) {
  Backend* b = be(i);
  if (r.internalIndex >= 0 && size_t(r.internalIndex) < b->res.size()) b->res[r.internalIndex] = Res{};
  return FFX_OK;
}

FfxErrorCode map_resource(FfxInterface*, FfxResourceInternal, void**) { return FFX_ERROR_BACKEND_API_ERROR; }
FfxErrorCode unmap_resource(FfxInterface*, FfxResourceInternal) { return FFX_ERROR_BACKEND_API_ERROR; }

FfxErrorCode stage_constants(FfxInterface* i, void* data, FfxUInt32 size, FfxConstantBuffer* cb) {
  Backend* b = be(i);
  auto& slot = b->staged[b->stage_next];
  b->stage_next = (b->stage_next + 1) % 8;
  slot.assign((size + 3) / 4, 0);
  memcpy(slot.data(), data, size);
  cb->data = slot.data();
  cb->num32BitEntries = static_cast<uint32_t>(slot.size());
  return FFX_OK;
}

void copy_name(wchar_t (&dst)[FFX_RESOURCE_NAME_SIZE], const std::wstring& src) {
  wcsncpy(dst, src.c_str(), FFX_RESOURCE_NAME_SIZE - 1);
  dst[FFX_RESOURCE_NAME_SIZE - 1] = 0;
}

// Pharos's effect numbering (shaders.h) for the SDK's.
uint32_t effect_of(FfxEffect e) {
  return e == FFX_EFFECT_FRAMEINTERPOLATION ? kFrameInterpolation : e == FFX_EFFECT_OPTICALFLOW ? kOpticalFlow : kUpscaler;
}

// Passes Pharos never dispatches: the debug views, and the upscaler's reactive mask generators (they
// need an opaque-only colour). Their pipelines stay empty.
bool unused_pass(uint32_t effect, FfxPass pass) {
  if (effect == kUpscaler)
    return pass == FFX_FSR3UPSCALER_PASS_DEBUG_VIEW || pass == FFX_FSR3UPSCALER_PASS_GENERATE_REACTIVE ||
           pass == FFX_FSR3UPSCALER_PASS_TCR_AUTOGENERATE;
  if (effect == kFrameInterpolation) return pass == FFX_FRAMEINTERPOLATION_PASS_DEBUG_VIEW;
  return false;
}

void copy_bindings(FfxResourceBinding* dst, uint32_t& count, const std::vector<Binding>& src) {
  count = static_cast<uint32_t>(src.size());
  for (size_t k = 0; k < src.size(); ++k) {
    dst[k].slotIndex = src[k].slot;
    copy_name(dst[k].name, src[k].name);
  }
}

FfxErrorCode create_pipeline(FfxInterface* i, FfxEffect effect, FfxPass pass, uint32_t flags,
                             const FfxPipelineDescription* d, FfxUInt32, FfxPipelineState* out) {
  Backend* b = be(i);
  memset(out, 0, sizeof(*out));
  wcsncpy(out->name, d->name, FFX_RESOURCE_NAME_SIZE - 1);
  out->passId = pass;
  const uint32_t fx = effect_of(effect);
  if (unused_pass(fx, pass)) return FFX_OK;
  const Shader* s = shaders_get_sync(b->dev, {uint32_t(pass), flags, fx});
  if (!s) return FFX_ERROR_BACKEND_API_ERROR;
  if (s->srv.size() + s->srv_buffer.size() > FFX_MAX_NUM_SRVS || s->uav.size() + s->uav_buffer.size() > FFX_MAX_NUM_UAVS ||
      s->cb.size() > FFX_MAX_NUM_CONST_BUFFERS)
    return FFX_ERROR_BACKEND_API_ERROR;
  out->pipeline = const_cast<Shader*>(s);
  out->srvTextureCount = static_cast<uint32_t>(s->srv.size());
  for (size_t k = 0; k < s->srv.size(); ++k) {
    out->srvTextureBindings[k].slotIndex = s->srv[k].slot;
    copy_name(out->srvTextureBindings[k].name, s->srv[k].name);
  }
  out->uavTextureCount = static_cast<uint32_t>(s->uav.size());
  for (size_t k = 0; k < s->uav.size(); ++k) {
    out->uavTextureBindings[k].slotIndex = s->uav[k].slot;
    copy_name(out->uavTextureBindings[k].name, s->uav[k].name);
  }
  out->constCount = static_cast<uint32_t>(s->cb.size());
  for (size_t k = 0; k < s->cb.size(); ++k) {
    out->constantBufferBindings[k].slotIndex = s->cb[k].slot;
    copy_name(out->constantBufferBindings[k].name, s->cb[k].name);
  }
  copy_bindings(out->srvBufferBindings, out->srvBufferCount, s->srv_buffer);
  copy_bindings(out->uavBufferBindings, out->uavBufferCount, s->uav_buffer);
  return FFX_OK;
}

FfxErrorCode destroy_pipeline(FfxInterface*, FfxPipelineState*, FfxUInt32) { return FFX_OK; }  // shaders live in the cache

FfxErrorCode schedule_job(FfxInterface* i, const FfxGpuJobDescription* d) {
  Backend* b = be(i);
  Job j;
  j.type = d->jobType;
  switch (d->jobType) {
    case FFX_GPU_JOB_CLEAR_FLOAT:
      memcpy(j.color, d->clearJobDescriptor.color, sizeof(j.color));
      j.target = d->clearJobDescriptor.target.internalIndex;
      break;
    case FFX_GPU_JOB_COPY:
      j.src = d->copyJobDescriptor.src.internalIndex;
      j.dst = d->copyJobDescriptor.dst.internalIndex;
      break;
    case FFX_GPU_JOB_COMPUTE: {
      const FfxComputeJobDescription& c = d->computeJobDescriptor;
      j.shader = static_cast<const Shader*>(c.pipeline.pipeline);
      if (!j.shader) return FFX_OK;
      memcpy(j.dims, c.dimensions, sizeof(j.dims));
      for (uint32_t k = 0; k < c.pipeline.srvTextureCount; ++k)
        j.srv.push_back({c.pipeline.srvTextureBindings[k].slotIndex, c.srvTextures[k].resource.internalIndex});
      for (uint32_t k = 0; k < c.pipeline.uavTextureCount; ++k)
        j.uav.push_back({c.pipeline.uavTextureBindings[k].slotIndex, c.uavTextures[k].resource.internalIndex, c.uavTextures[k].mip});
      for (uint32_t k = 0; k < c.pipeline.srvBufferCount; ++k)
        j.srv.push_back({c.pipeline.srvBufferBindings[k].slotIndex, c.srvBuffers[k].resource.internalIndex});
      for (uint32_t k = 0; k < c.pipeline.uavBufferCount; ++k)
        j.uav.push_back({c.pipeline.uavBufferBindings[k].slotIndex, c.uavBuffers[k].resource.internalIndex, 0});
      for (uint32_t k = 0; k < c.pipeline.constCount; ++k) {
        Job::Cb cb{c.pipeline.constantBufferBindings[k].slotIndex, std::min<uint32_t>(c.cbs[k].num32BitEntries, 64), {}};
        if (c.cbs[k].data) memcpy(cb.data, c.cbs[k].data, cb.n * 4);
        j.cb.push_back(cb);
      }
      break;
    }
    default: return FFX_OK;  // barriers are implicit in D3D11; discards are optional
  }
  b->jobs.push_back(std::move(j));
  return FFX_OK;
}

const Res* res_at(Backend* b, int32_t index) {
  return index >= 0 && size_t(index) < b->res.size() ? &b->res[index] : nullptr;
}

void clear(Backend* b, ID3D11DeviceContext* ctx, const Job& j) {
  const Res* r = res_at(b, j.target);
  if (!r) return;
  for (const auto& uav : r->uav) {
    if (r->uint_format) {
      const UINT v[4] = {UINT(j.color[0]), UINT(j.color[1]), UINT(j.color[2]), UINT(j.color[3])};
      ctx->ClearUnorderedAccessViewUint(uav.Get(), v);
    } else {
      ctx->ClearUnorderedAccessViewFloat(uav.Get(), j.color);
    }
  }
}

void dispatch(Backend* b, ID3D11DeviceContext* ctx, const Job& j) {
  ctx->CSSetShader(j.shader->cs, nullptr, 0);
  ID3D11SamplerState* samplers[2] = {b->point.Get(), b->linear.Get()};
  ctx->CSSetSamplers(0, 2, samplers);
  UINT max_srv = 0, max_uav = 0;
  for (const auto& s : j.srv) {
    const Res* r = res_at(b, s.res);
    ID3D11ShaderResourceView* v = r ? r->srv.Get() : nullptr;
    ctx->CSSetShaderResources(s.slot, 1, &v);
    max_srv = std::max(max_srv, s.slot + 1);
  }
  for (const auto& u : j.uav) {
    const Res* r = res_at(b, u.res);
    ID3D11UnorderedAccessView* v = r && u.mip < r->uav.size() ? r->uav[u.mip].Get() : nullptr;
    ctx->CSSetUnorderedAccessViews(u.slot, 1, &v, nullptr);
    max_uav = std::max(max_uav, u.slot + 1);
  }
  for (const auto& c : j.cb) {
    if (c.slot >= FFX_MAX_NUM_CONST_BUFFERS) continue;
    ID3D11Buffer* buf = b->cbuf[c.slot].Get();
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx->Map(buf, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
      memcpy(m.pData, c.data, c.n * 4);
      ctx->Unmap(buf, 0);
    }
    ctx->CSSetConstantBuffers(c.slot, 1, &buf);
  }
  ctx->Dispatch(j.dims[0], j.dims[1], j.dims[2]);
  // Unbind, so the next pass can take these resources the other way round.
  ID3D11ShaderResourceView* null_srv[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
  ID3D11UnorderedAccessView* null_uav[D3D11_1_UAV_SLOT_COUNT] = {};
  if (max_srv) ctx->CSSetShaderResources(0, max_srv, null_srv);
  if (max_uav) ctx->CSSetUnorderedAccessViews(0, max_uav, null_uav, nullptr);
}

FfxErrorCode execute_jobs(FfxInterface* i, FfxCommandList list, FfxUInt32) {
  Backend* b = be(i);
  auto* ctx = static_cast<ID3D11DeviceContext*>(list);
  for (const Job& j : b->jobs) {
    switch (j.type) {
      case FFX_GPU_JOB_CLEAR_FLOAT: clear(b, ctx, j); break;
      case FFX_GPU_JOB_COMPUTE: dispatch(b, ctx, j); break;
      case FFX_GPU_JOB_COPY: {
        const Res* s = res_at(b, j.src);
        const Res* d = res_at(b, j.dst);
        if (s && d && s->res && d->res) ctx->CopyResource(d->res.Get(), s->res.Get());
        break;
      }
      default: break;
    }
  }
  b->jobs.clear();
  return FFX_OK;
}

FfxErrorCode permutation_blob(FfxEffect, FfxPass, FfxBindStage, uint32_t, FfxShaderBlob*) {
  return FFX_ERROR_BACKEND_API_ERROR;  // pipelines come from create_pipeline, never from blobs
}

bool init_backend(Backend& b, ID3D11Device* dev, uint32_t vendor, bool fp16, FfxInterface& iface) {
  b.dev = dev;
  b.vendor = vendor;
  b.fp16 = fp16;
  b.lut = vendor == kAmd;
  for (auto& cb : b.cbuf) {
    D3D11_BUFFER_DESC d{};
    d.ByteWidth = 256;
    d.Usage = D3D11_USAGE_DYNAMIC;
    d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(dev->CreateBuffer(&d, nullptr, &cb))) return false;
  }
  D3D11_SAMPLER_DESC s{};
  s.AddressU = s.AddressV = s.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  s.MaxLOD = D3D11_FLOAT32_MAX;
  s.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
  if (FAILED(dev->CreateSamplerState(&s, &b.point))) return false;
  s.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  if (FAILED(dev->CreateSamplerState(&s, &b.linear))) return false;
  iface = {};
  iface.fpGetSDKVersion = get_sdk_version;
  iface.fpGetEffectGpuMemoryUsage = get_memory_usage;
  iface.fpCreateBackendContext = create_backend_context;
  iface.fpGetDeviceCapabilities = get_caps;
  iface.fpDestroyBackendContext = destroy_backend_context;
  iface.fpCreateResource = create_resource;
  iface.fpRegisterResource = register_resource;
  iface.fpGetResource = get_resource;
  iface.fpUnregisterResources = unregister_resources;
  iface.fpRegisterStaticResource = register_static_resource;
  iface.fpGetResourceDescription = get_resource_description;
  iface.fpDestroyResource = destroy_resource;
  iface.fpMapResource = map_resource;
  iface.fpUnmapResource = unmap_resource;
  iface.fpStageConstantBufferDataFunc = stage_constants;
  iface.fpCreatePipeline = create_pipeline;
  iface.fpDestroyPipeline = destroy_pipeline;
  iface.fpScheduleGpuJob = schedule_job;
  iface.fpExecuteGpuJobs = execute_jobs;
  iface.fpGetPermutationBlobByIndex = permutation_blob;
  iface.scratchBuffer = &b;
  iface.scratchBufferSize = sizeof(b);
  iface.device = dev;
  return true;
}

// ---- Contexts -------------------------------------------------------------------------------------

struct Eye {
  FfxFsr3UpscalerContext ctx;  // 512 KB of opaque state: Eyes live on the heap
  bool live = false;
  Backend backend;
  FfxInterface iface{};
  uint32_t out_w = 0, out_h = 0;
  Res dilated_depth, dilated_mv, reconstructed_depth;
  bool failed = false;  // creation failed at this size: don't retry every frame
  bool infinite = true;  // the far plane the context was created for (DEPTH_INFINITE)
  bool lut = false;      // created with the Lanczos LUT permutations
};

struct State {
  ID3D11Device* dev = nullptr;
  uint32_t vendor = 0;
  bool fp16 = false;
  std::atomic<bool> started{false};
  std::unique_ptr<Eye> eye[2];
} S;

void on_message(FfxMsgType type, const wchar_t* message) {
  static std::atomic<int> n{0};
  if (n++ < 20) ACO_LOG("fsr: sdk %s: %ls", type == FFX_MESSAGE_TYPE_ERROR ? "error" : "warning", message);
}

void destroy(Eye& e) {
  if (e.live) ffxFsr3UpscalerContextDestroy(&e.ctx);
  e.live = false;
  e.dilated_depth = e.dilated_mv = e.reconstructed_depth = Res{};
}

bool create(Eye& e, int index, uint32_t out_w, uint32_t out_h, bool infinite, bool lut) {
  destroy(e);
  e.out_w = out_w;
  e.out_h = out_h;
  e.infinite = infinite;
  e.lut = lut;
  e.failed = true;
  if (!init_backend(e.backend, S.dev, S.vendor, S.fp16, e.iface)) {
    ACO_LOG("fsr: backend objects for eye %d failed", index);
    return false;
  }
  e.backend.lut = lut;
  FfxFsr3UpscalerContextDescription d{};
  // Reversed-Z, with the camera's far plane (Inputs::far_z; 0 = infinite, then DEPTH_INFINITE);
  // motion vectors at render resolution, without jitter; LDR (tonemapped) colour. The render may be any
  // size up to the output (render_scale changes live).
  d.flags = FFX_FSR3UPSCALER_ENABLE_DEPTH_INVERTED | (infinite ? FFX_FSR3UPSCALER_ENABLE_DEPTH_INFINITE : 0);
  d.maxRenderSize = {out_w, out_h};
  d.maxUpscaleSize = {out_w, out_h};
  d.fpMessage = on_message;
  d.backendInterface = e.iface;
  LARGE_INTEGER t0, t1, f;
  QueryPerformanceCounter(&t0);
  FfxErrorCode r = ffxFsr3UpscalerContextCreate(&e.ctx, &d);
  QueryPerformanceCounter(&t1);
  QueryPerformanceFrequency(&f);
  if (r != FFX_OK) {
    ACO_LOG("fsr: context (eye %d) for %ux%u failed: 0x%08x", index, out_w, out_h, unsigned(r));
    return false;
  }
  e.live = true;
  FfxFsr3UpscalerSharedResourceDescriptions shared{};
  ffxFsr3UpscalerGetSharedResourceDescriptions(&e.ctx, &shared);
  if (!make_texture(S.dev, shared.dilatedDepth.resourceDescription, nullptr, e.dilated_depth) ||
      !make_texture(S.dev, shared.dilatedMotionVectors.resourceDescription, nullptr, e.dilated_mv) ||
      !make_texture(S.dev, shared.reconstructedPrevNearestDepth.resourceDescription, nullptr, e.reconstructed_depth)) {
    ACO_LOG("fsr: shared resources (eye %d) failed", index);
    destroy(e);
    return false;
  }
  e.failed = false;
  ACO_LOG("fsr: context (eye %d) up to %ux%u, %zu textures, fp16=%d lut=%d far plane %s, created in %.1f ms", index,
          out_w, out_h, e.backend.res.size(), S.fp16, e.lut, infinite ? "infinite" : "finite",
          1000.0 * double(t1.QuadPart - t0.QuadPart) / double(f.QuadPart));
  return true;
}

// The app resources of one dispatch, described for the SDK.
FfxResource view_resource(Res& holder, ID3D11ShaderResourceView* srv, ID3D11UnorderedAccessView* uav, const wchar_t* name) {
  FfxResource out{};
  if (!srv && !uav) return out;
  holder = Res{};
  holder.srv = srv;
  if (uav) holder.uav.push_back(uav);
  ComPtr<ID3D11Resource> r;
  if (srv) srv->GetResource(&r);
  else uav->GetResource(&r);
  holder.res = r;
  ComPtr<ID3D11Texture2D> t;
  D3D11_TEXTURE2D_DESC td{};
  if (r && SUCCEEDED(r.As(&t))) t->GetDesc(&td);
  out.resource = &holder;
  out.description.type = FFX_RESOURCE_TYPE_TEXTURE2D;
  out.description.format = ffx_format(td.Format);
  out.description.width = td.Width;
  out.description.height = td.Height;
  out.description.depth = 1;
  out.description.mipCount = 1;
  out.state = uav ? FFX_RESOURCE_STATE_UNORDERED_ACCESS : FFX_RESOURCE_STATE_COMPUTE_READ;
  wcsncpy(out.name, name, FFX_RESOURCE_NAME_SIZE - 1);
  return out;
}

FfxResource own_resource(Res& r, const wchar_t* name) {
  FfxResource out{};
  out.resource = &r;
  out.description = r.desc;
  out.state = FFX_RESOURCE_STATE_UNORDERED_ACCESS;
  wcsncpy(out.name, name, FFX_RESOURCE_NAME_SIZE - 1);
  return out;
}

}  // namespace

void start(ID3D11Device* dev, uint32_t vendor, int fp16) {
  if (S.started.exchange(true)) return;
  S.dev = dev;
  S.vendor = vendor;
  D3D11_FEATURE_DATA_SHADER_MIN_PRECISION_SUPPORT mp{};
  const bool min16 = SUCCEEDED(dev->CheckFeatureSupport(D3D11_FEATURE_SHADER_MIN_PRECISION_SUPPORT, &mp, sizeof(mp))) &&
                     (mp.AllOtherShaderStagesMinPrecision & D3D11_SHADER_MIN_PRECISION_16_BIT);
  S.fp16 = fp16 < 0 ? min16 : fp16 > 0;
  ACO_LOG("fsr: FidelityFX FSR %d.%d.%d upscaler on D3D11, vendor %04x; loading its shaders (fp16=%d: device min16 %s)",
          FFX_FSR3UPSCALER_VERSION_MAJOR, FFX_FSR3UPSCALER_VERSION_MINOR, FFX_FSR3UPSCALER_VERSION_PATCH, vendor, S.fp16,
          min16 ? "yes" : "no");
  shaders_set_amd(vendor == kAmd);
  shaders_request(dev, hlsl::upscaler_keys(vendor == kAmd, S.fp16));  // the SDK picks the LUT on AMD
}

Status status() {
  if (!S.started.load()) return Status::off;
  if (!shaders_settled(kUpscaler)) return Status::compiling;
  return shaders_any_failed(kUpscaler) ? Status::failed : Status::ready;
}

// Once per process with the LUT permutations: reads the Lanczos LUT back and checks it against
// lanczos2(x) * 32767 at x = 2i/127 (what the SDK means to write). A MinGW build of the SDK's host code
// without <math.h>'s float abs() wrote 1.0 for every x < 1 (CMakeLists.txt; docs/FSR.md).
void log_lut(Backend& b, ID3D11DeviceContext* ctx) {
  static bool done = false;
  if (done) return;
  for (const Res& r : b.res) {
    if (r.desc.format != FFX_SURFACE_FORMAT_R16_SNORM || r.desc.width != 128 || r.desc.height != 1 || !r.res) continue;
    done = true;
    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(r.res.As(&tex))) return;
    D3D11_TEXTURE2D_DESC t{};
    tex->GetDesc(&t);
    t.Usage = D3D11_USAGE_STAGING;
    t.BindFlags = 0;
    t.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    t.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(b.dev->CreateTexture2D(&t, nullptr, &staging))) return;
    ctx->CopyResource(staging.Get(), tex.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
    const int16_t* v = static_cast<const int16_t*>(m.pData);
    int worst = 0, at = 0;
    for (int i = 0; i < 128; ++i) {
      const double x = 2.0 * i / 127.0, px = 3.14159265358979 * x;
      const double y = x < 1e-6 ? 1.0 : (std::sin(px) / px) * (std::sin(0.5 * px) / (0.5 * px));
      const int d = std::abs(int(v[i]) - int(std::lround(y * 32767.0)));
      if (d > worst) worst = d, at = i;
    }
    ACO_LOG("fsr: Lanczos LUT read back: %s (largest error %d/32767 at x=%.3f; [32]=%d [64]=%d [96]=%d)",
            worst <= 2 ? "ok" : "WRONG", worst, 2.0 * at / 127.0, v[32], v[64], v[96]);
    ctx->Unmap(staging.Get(), 0);
    return;
  }
}

bool evaluate(ID3D11DeviceContext* ctx, int index, const Inputs& in) {
  if (status() != Status::ready || index < 0 || index > 1) return false;
  if (!in.color || !in.depth || !in.mv || !in.output || !in.render_w || !in.render_h) return false;
  if (in.render_w > in.out_w || in.render_h > in.out_h) {
    static bool logged = false;
    if (!logged) {
      logged = true;
      ACO_LOG("fsr: render %ux%u is larger than the output %ux%u; FSR doesn't downscale", in.render_w, in.render_h, in.out_w,
              in.out_h);
    }
    return false;
  }
  auto& slot = S.eye[index];
  if (!slot) slot = std::make_unique<Eye>();
  Eye& e = *slot;
  bool fresh = false;
  const bool infinite = !(in.far_z > in.near_z);
  const bool lut = in.lut < 0 ? S.vendor == kAmd : in.lut > 0;
  if (!e.live || e.out_w != in.out_w || e.out_h != in.out_h || e.infinite != infinite || e.lut != lut) {
    if (e.failed && e.out_w == in.out_w && e.out_h == in.out_h && e.infinite == infinite && e.lut == lut) return false;
    if (!create(e, index, in.out_w, in.out_h, infinite, lut)) return false;
    fresh = true;
  }
  Res color, depth, mv, reactive, output;
  FfxFsr3UpscalerDispatchDescription d{};
  d.commandList = ctx;
  d.color = view_resource(color, in.color, nullptr, L"Pharos color");
  d.depth = view_resource(depth, in.depth, nullptr, L"Pharos depth");
  d.motionVectors = view_resource(mv, in.mv, nullptr, L"Pharos motion");
  d.reactive = view_resource(reactive, in.reactive, nullptr, L"Pharos reactive");
  d.output = view_resource(output, nullptr, in.output, L"Pharos output");
  d.dilatedDepth = own_resource(e.dilated_depth, L"FSR3UPSCALER_DilatedDepth");
  d.dilatedMotionVectors = own_resource(e.dilated_mv, L"FSR3UPSCALER_DilatedVelocity");
  d.reconstructedPrevNearestDepth = own_resource(e.reconstructed_depth, L"FSR3UPSCALER_ReconstructedPrevNearestDepth");
  d.jitterOffset = {in.jitter_x, in.jitter_y};
  d.motionVectorScale = {in.mv_scale_x, in.mv_scale_y};
  d.renderSize = {in.render_w, in.render_h};
  d.upscaleSize = {in.out_w, in.out_h};
  d.enableSharpening = in.sharpness > 0.0f;
  d.sharpness = std::clamp(in.sharpness, 0.0f, 1.0f);
  d.frameTimeDelta = in.dt_ms;
  d.preExposure = 1.0f;
  d.reset = in.reset || fresh;
  d.cameraNear = in.near_z;
  d.cameraFar = infinite ? 1e5f : in.far_z;  // unused with DEPTH_INFINITE
  d.cameraFovAngleVertical = in.fov_y;
  d.viewSpaceToMetersFactor = 1.0f;  // the engine's units are metres
  const FfxErrorCode r = ffxFsr3UpscalerContextDispatch(&e.ctx, &d);
  if (r != FFX_OK) {
    static std::atomic<int> n{0};
    if (n++ < 5) ACO_LOG("fsr: dispatch (eye %d) failed: 0x%08x", index, unsigned(r));
    return false;
  }
  if (e.lut) log_lut(e.backend, ctx);
  return true;
}

void release() {
  for (auto& e : S.eye)
    if (e) destroy(*e), e->failed = false;
}


// ---- Frame generation: FSR 3.1 frame interpolation + optical flow ---------------------------------
// The SDK's frame interpolation and optical flow host code (unmodified) on the same D3D11 backend, run
// "interpolation only" (as ffx_fsr3.cpp does with FFX_FSR3_ENABLE_INTERPOLATION_ONLY): Pharos calls
// the prepare step itself with the frame's depth and motion, so frame generation doesn't depend on
// which upscaler produced the frame. Presenting and pacing are fg_d3d12.cpp's (DLSS-G's present
// thread and pacer); only the evaluation differs. Mono, one generated frame per real frame (2x).

namespace {

// Timestamps around the three steps (prepare | optical flow | interpolate), read back a few frames
// later without stalling.
struct FgTimer {
  static constexpr int kRing = 6;
  ComPtr<ID3D11Query> disjoint[kRing], ts[kRing][4];
  bool pending[kRing] = {};
  int next = 0;
  double prepare_ms = 0, flow_ms = 0, interpolate_ms = 0;
  uint32_t n = 0;

  void init(ID3D11Device* dev) {
    D3D11_QUERY_DESC d = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, t = {D3D11_QUERY_TIMESTAMP, 0};
    for (int i = 0; i < kRing; ++i) {
      dev->CreateQuery(&d, &disjoint[i]);
      for (auto& q : ts[i]) dev->CreateQuery(&t, &q);
    }
  }
  void collect(ID3D11DeviceContext* c) {
    for (int i = 0; i < kRing; ++i) {
      if (!pending[i]) continue;
      D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
      UINT64 v[4];
      if (c->GetData(disjoint[i].Get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
      bool all = true;
      for (int k = 0; k < 4 && all; ++k)
        all = c->GetData(ts[i][k].Get(), &v[k], sizeof(v[k]), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
      if (!all) continue;
      pending[i] = false;
      if (dj.Disjoint || !dj.Frequency || v[3] < v[0]) continue;
      const double f = 1000.0 / double(dj.Frequency);
      prepare_ms += double(v[1] - v[0]) * f;
      flow_ms += double(v[2] - v[1]) * f;
      interpolate_ms += double(v[3] - v[2]) * f;
      ++n;
    }
  }
  int start(ID3D11DeviceContext* c) {
    if (!disjoint[0]) return -1;
    collect(c);
    const int i = next;
    if (pending[i]) return -1;
    next = (next + 1) % kRing;
    c->Begin(disjoint[i].Get());
    c->End(ts[i][0].Get());
    return i;
  }
  void mark(ID3D11DeviceContext* c, int i, int k) {
    if (i >= 0) c->End(ts[i][k].Get());
  }
  void stop(ID3D11DeviceContext* c, int i) {
    if (i < 0) return;
    c->End(ts[i][3].Get());
    c->End(disjoint[i].Get());
    pending[i] = true;
  }
};

struct FgContext {
  FfxFrameInterpolationContext fi;  // opaque SDK state: FgContext lives on the heap
  FfxOpticalflowContext of;
  bool fi_live = false, of_live = false;
  Backend fi_backend, of_backend;
  FfxInterface fi_iface{}, of_iface{};
  uint32_t w = 0, h = 0;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
  Res flow_vector, flow_scd, dilated_depth, dilated_mv, reconstructed_depth;
  bool failed = false;
  bool infinite = true;  // the far plane the contexts were created for (DEPTH_INFINITE)
};

struct FgState {
  ID3D11Device* dev = nullptr;
  uint32_t vendor = 0;
  bool fp16 = false;
  std::atomic<bool> started{false};
  std::unique_ptr<FgContext> ctx;
  ComPtr<ID3DDeviceContextState> own_state;
  bool state_tried = false;
  // The caller's textures, described once (a set's textures live as long as the set).
  std::map<ID3D11Texture2D*, Res> views;
  FgTimer timer;
  bool timer_init = false;
  uint64_t dispatches = 0;
} G;

void fg_destroy(FgContext& c) {
  if (c.fi_live) ffxFrameInterpolationContextDestroy(&c.fi);
  if (c.of_live) ffxOpticalflowContextDestroy(&c.of);
  c.fi_live = c.of_live = false;
  c.flow_vector = c.flow_scd = c.dilated_depth = c.dilated_mv = c.reconstructed_depth = Res{};
}

bool fg_create(FgContext& c, uint32_t w, uint32_t h, DXGI_FORMAT format, bool infinite) {
  fg_destroy(c);
  c.w = w;
  c.h = h;
  c.format = format;
  c.infinite = infinite;
  c.failed = true;
  const FfxSurfaceFormat ffx_fmt = ffx_format(format);
  if (ffx_fmt == FFX_SURFACE_FORMAT_UNKNOWN) {
    ACO_LOG("fsr-fg: backbuffer format %d isn't supported", int(format));
    return false;
  }
  if (!init_backend(c.of_backend, G.dev, G.vendor, G.fp16, c.of_iface) ||
      !init_backend(c.fi_backend, G.dev, G.vendor, G.fp16, c.fi_iface)) {
    ACO_LOG("fsr-fg: backend objects failed");
    return false;
  }
  LARGE_INTEGER t0, t1, f;
  QueryPerformanceCounter(&t0);
  FfxOpticalflowContextDescription od{};
  od.backendInterface = c.of_iface;
  od.resolution = {w, h};
  FfxErrorCode r = ffxOpticalflowContextCreate(&c.of, &od);
  if (r != FFX_OK) {
    ACO_LOG("fsr-fg: optical flow context for %ux%u failed: 0x%08x", w, h, unsigned(r));
    return false;
  }
  c.of_live = true;
  FfxFrameInterpolationContextDescription fd{};
  // Reversed-Z, an infinite far plane unless FgFrame::far_z gives one; motion vectors at render resolution,
  // without jitter; SDR colour.
  fd.flags = FFX_FRAMEINTERPOLATION_ENABLE_DEPTH_INVERTED | (infinite ? FFX_FRAMEINTERPOLATION_ENABLE_DEPTH_INFINITE : 0);
  fd.maxRenderSize = {w, h};
  fd.displaySize = {w, h};
  fd.backBufferFormat = ffx_fmt;
  fd.previousInterpolationSourceFormat = ffx_fmt;
  fd.backendInterface = c.fi_iface;
  r = ffxFrameInterpolationContextCreate(&c.fi, &fd);
  if (r != FFX_OK) {
    ACO_LOG("fsr-fg: frame interpolation context for %ux%u failed: 0x%08x", w, h, unsigned(r));
    fg_destroy(c);
    return false;
  }
  c.fi_live = true;
  QueryPerformanceCounter(&t1);
  QueryPerformanceFrequency(&f);
  FfxOpticalflowSharedResourceDescriptions ofs{};
  FfxFrameInterpolationSharedResourceDescriptions fis{};
  if (ffxOpticalflowGetSharedResourceDescriptions(&c.of, &ofs) != FFX_OK ||
      ffxFrameInterpolationGetSharedResourceDescriptions(&c.fi, &fis) != FFX_OK ||
      !make_texture(G.dev, ofs.opticalFlowVector.resourceDescription, nullptr, c.flow_vector) ||
      !make_texture(G.dev, ofs.opticalFlowSCD.resourceDescription, nullptr, c.flow_scd) ||
      !make_texture(G.dev, fis.dilatedDepth.resourceDescription, nullptr, c.dilated_depth) ||
      !make_texture(G.dev, fis.dilatedMotionVectors.resourceDescription, nullptr, c.dilated_mv) ||
      !make_texture(G.dev, fis.reconstructedPrevNearestDepth.resourceDescription, nullptr, c.reconstructed_depth)) {
    ACO_LOG("fsr-fg: shared resources failed");
    fg_destroy(c);
    return false;
  }
  c.failed = false;
  ACO_LOG("fsr-fg: contexts %ux%u format %d: optical flow %zu textures, interpolation %zu; fp16=%d; created in %.1f ms", w,
          h, int(format), c.of_backend.res.size(), c.fi_backend.res.size(), G.fp16,
          1000.0 * double(t1.QuadPart - t0.QuadPart) / double(f.QuadPart));
  return true;
}

// A caller texture as an FfxResource (views made once per texture).
FfxResource fg_texture(ID3D11Texture2D* t, const wchar_t* name) {
  FfxResource out{};
  if (!t) return out;
  auto [it, inserted] = G.views.try_emplace(t);
  Res& r = it->second;
  D3D11_TEXTURE2D_DESC td{};
  t->GetDesc(&td);
  if (inserted) {
    r.res = t;
    D3D11_SHADER_RESOURCE_VIEW_DESC s{};
    s.Format = td.Format;
    s.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    s.Texture2D.MipLevels = 1;
    G.dev->CreateShaderResourceView(t, &s, &r.srv);
    if (td.BindFlags & D3D11_BIND_UNORDERED_ACCESS) {
      D3D11_UNORDERED_ACCESS_VIEW_DESC u{};
      u.Format = td.Format;
      u.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
      ComPtr<ID3D11UnorderedAccessView> v;
      if (SUCCEEDED(G.dev->CreateUnorderedAccessView(t, &u, &v))) r.uav.push_back(v);
    }
    r.desc.type = FFX_RESOURCE_TYPE_TEXTURE2D;
    r.desc.format = ffx_format(td.Format);
    r.desc.width = td.Width;
    r.desc.height = td.Height;
    r.desc.depth = 1;
    r.desc.mipCount = 1;
    r.desc.usage = r.uav.empty() ? FFX_RESOURCE_USAGE_READ_ONLY : FFX_RESOURCE_USAGE_UAV;
  }
  out.resource = &r;
  out.description = r.desc;
  out.state = r.uav.empty() ? FFX_RESOURCE_STATE_COMPUTE_READ : FFX_RESOURCE_STATE_UNORDERED_ACCESS;
  wcsncpy(out.name, name, FFX_RESOURCE_NAME_SIZE - 1);
  return out;
}

}  // namespace

void fg_start(ID3D11Device* dev, uint32_t vendor, int fp16) {
  if (G.started.exchange(true)) return;
  G.dev = dev;
  G.vendor = vendor;
  D3D11_FEATURE_DATA_SHADER_MIN_PRECISION_SUPPORT mp{};
  const bool min16 = SUCCEEDED(dev->CheckFeatureSupport(D3D11_FEATURE_SHADER_MIN_PRECISION_SUPPORT, &mp, sizeof(mp))) &&
                     (mp.AllOtherShaderStagesMinPrecision & D3D11_SHADER_MIN_PRECISION_16_BIT);
  G.fp16 = fp16 < 0 ? min16 : fp16 > 0;
  ACO_LOG("fsr-fg: FidelityFX frame interpolation %d.%d.%d + optical flow %d.%d.%d on D3D11, vendor %04x; loading "
          "their shaders (fp16=%d)", FFX_FRAMEINTERPOLATION_VERSION_MAJOR, FFX_FRAMEINTERPOLATION_VERSION_MINOR,
          FFX_FRAMEINTERPOLATION_VERSION_PATCH, FFX_OPTICALFLOW_VERSION_MAJOR, FFX_OPTICALFLOW_VERSION_MINOR,
          FFX_OPTICALFLOW_VERSION_PATCH, vendor, G.fp16);
  shaders_set_amd(vendor == kAmd);
  shaders_request(dev, hlsl::fg_keys(G.fp16));
}

Status fg_status() {
  if (!G.started.load()) return Status::off;
  if (!shaders_settled(kFrameInterpolation) || !shaders_settled(kOpticalFlow)) return Status::compiling;
  return shaders_any_failed(kFrameInterpolation) || shaders_any_failed(kOpticalFlow) ? Status::failed : Status::ready;
}

bool fg_dispatch(ID3D11DeviceContext* ctx, const FgFrame& in) {
  if (fg_status() != Status::ready || !in.color || !in.depth || !in.mv || !in.output || !in.render_w || !in.render_h)
    return false;
  D3D11_TEXTURE2D_DESC cd{};
  in.color->GetDesc(&cd);
  if (!G.ctx) G.ctx = std::make_unique<FgContext>();
  FgContext& c = *G.ctx;
  bool fresh = false;
  const bool infinite = !(in.far_z > in.near_z);
  if (!c.fi_live || c.w != cd.Width || c.h != cd.Height || c.format != cd.Format || c.infinite != infinite) {
    if (c.failed && c.w == cd.Width && c.h == cd.Height && c.format == cd.Format && c.infinite == infinite) return false;
    G.views.clear();
    if (!fg_create(c, cd.Width, cd.Height, cd.Format, infinite)) return false;
    fresh = true;
  }
  if (!G.state_tried) {
    G.state_tried = true;
    ComPtr<ID3D11Device1> dev1;
    const D3D_FEATURE_LEVEL fl = G.dev->GetFeatureLevel();
    if (SUCCEEDED(G.dev->QueryInterface(IID_PPV_ARGS(&dev1))))
      dev1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr, &G.own_state);
    if (!G.own_state) ACO_LOG("fsr-fg: no private device context state; frame generation off");
  }
  ComPtr<ID3D11DeviceContext1> ctx1;
  if (!G.own_state || FAILED(ctx->QueryInterface(IID_PPV_ARGS(&ctx1)))) return false;
  if (!G.timer_init) {
    G.timer_init = true;
    G.timer.init(G.dev);
  }
  const bool reset = in.reset || fresh;
  // DXVK's SwapDeviceContextState doesn't take the context's multithread lock (the present thread
  // uses the same immediate context), so hold it for the whole evaluation, as the upscaler does.
  ComPtr<ID3D10Multithread> mt;
  if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&mt)))) mt.Reset();
  // Where the CPU time goes when an evaluation is slow (logged below; a stall diagnostic).
  LARGE_INTEGER qf, q[7];
  QueryPerformanceFrequency(&qf);
  QueryPerformanceCounter(&q[0]);
  if (mt) mt->Enter();
  // Holding the context lock: the present thread's gate must not hold us (it would wait for this lock
  // while each of our context calls waits out the gate's 20 ms deadline: seconds per frame on the Deck).
  ++g_ctx_gate_exempt;
  QueryPerformanceCounter(&q[1]);
  ComPtr<ID3DDeviceContextState> prev;
  ctx1->SwapDeviceContextState(G.own_state.Get(), &prev);
  const int t = G.timer.start(ctx);
  QueryPerformanceCounter(&q[2]);

  FfxResource depth = fg_texture(in.depth, L"Pharos depth"), mv = fg_texture(in.mv, L"Pharos motion");
  FfxResource color = fg_texture(in.color, L"Pharos backbuffer"), output = fg_texture(in.output, L"Pharos generated");
  FfxResource hudless = in.hudless ? fg_texture(in.hudless, L"Pharos HUD-less") : FfxResource{};
  auto own = [](Res& r, const wchar_t* name) { return own_resource(r, name); };
  FfxFrameInterpolationPrepareDescription p{};
  p.commandList = ctx;
  p.renderSize = {in.render_w, in.render_h};
  p.jitterOffset = {in.jitter_x, in.jitter_y};
  p.motionVectorScale = {in.mv_scale_x, in.mv_scale_y};
  p.frameTimeDelta = in.dt_ms;
  p.cameraNear = in.near_z;
  p.cameraFar = infinite ? 1e5f : in.far_z;  // unused with DEPTH_INFINITE
  p.viewSpaceToMetersFactor = 1.0f;
  p.cameraFovAngleVertical = in.fov_y;
  p.depth = depth;
  p.motionVectors = mv;
  p.frameID = in.frame_id;
  p.dilatedDepth = own(c.dilated_depth, L"FISHARED_DilatedDepth");
  p.dilatedMotionVectors = own(c.dilated_mv, L"FISHARED_DilatedVelocity");
  p.reconstructedPrevDepth = own(c.reconstructed_depth, L"FISHARED_ReconstructedPrevNearestDepth");
  memcpy(&p.cameraPosition, in.cam_pos, sizeof(in.cam_pos));
  memcpy(&p.cameraUp, in.cam_up, sizeof(in.cam_up));
  memcpy(&p.cameraRight, in.cam_right, sizeof(in.cam_right));
  memcpy(&p.cameraForward, in.cam_fwd, sizeof(in.cam_fwd));
  FfxErrorCode r = ffxFrameInterpolationPrepare(&c.fi, &p);
  G.timer.mark(ctx, t, 1);
  QueryPerformanceCounter(&q[3]);

  FfxOpticalflowDispatchDescription o{};
  o.commandList = ctx;
  o.color = hudless.resource ? hudless : color;
  o.opticalFlowVector = own(c.flow_vector, L"OF_Vector");
  o.opticalFlowSCD = own(c.flow_scd, L"OF_SCD");
  o.reset = reset;
  o.backbufferTransferFunction = FFX_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
  o.minMaxLuminance = {0.0f, 1.0f};
  if (r == FFX_OK) r = ffxOpticalflowContextDispatch(&c.of, &o);
  G.timer.mark(ctx, t, 2);
  QueryPerformanceCounter(&q[4]);

  FfxFrameInterpolationDispatchDescription d{};
  d.commandList = ctx;
  d.displaySize = {c.w, c.h};
  d.renderSize = p.renderSize;
  d.currentBackBuffer = color;
  d.currentBackBuffer_HUDLess = hudless;
  d.output = output;
  d.interpolationRect = {0, 0, int(c.w), int(c.h)};
  d.opticalFlowVector = o.opticalFlowVector;
  d.opticalFlowSceneChangeDetection = o.opticalFlowSCD;
  d.opticalFlowBufferSize = {c.flow_vector.desc.width, c.flow_vector.desc.height};
  d.opticalFlowScale = {1.0f / float(c.w), 1.0f / float(c.h)};
  d.opticalFlowBlockSize = 8;
  d.cameraNear = p.cameraNear;
  d.cameraFar = p.cameraFar;
  d.cameraFovAngleVertical = p.cameraFovAngleVertical;
  d.viewSpaceToMetersFactor = p.viewSpaceToMetersFactor;
  d.frameTimeDelta = in.dt_ms;
  d.reset = reset;
  d.backBufferTransferFunction = FFX_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
  d.minMaxLuminance[0] = 0.0f;
  d.minMaxLuminance[1] = 1.0f;
  d.frameID = in.frame_id;
  d.dilatedDepth = p.dilatedDepth;
  d.dilatedMotionVectors = p.dilatedMotionVectors;
  d.reconstructedPrevDepth = p.reconstructedPrevDepth;
  // Diagnostic: PHAROS_FSR_FG_DEBUG=<FfxFrameInterpolationDispatchFlags> in the environment draws the
  // SDK's debug overlays into generated frames (2: reset (red) and scene change (blue) bands at the top).
  static const uint32_t debug_flags = [] {
    char v[8] = {};
    return GetEnvironmentVariableA("PHAROS_FSR_FG_DEBUG", v, sizeof v) ? uint32_t(atoi(v)) : 0u;
  }();
  d.flags = debug_flags;
  if (r == FFX_OK) r = ffxFrameInterpolationDispatch(&c.fi, &d);
  G.timer.stop(ctx, t);
  QueryPerformanceCounter(&q[5]);

  ctx1->SwapDeviceContextState(prev.Get(), nullptr);
  --g_ctx_gate_exempt;
  if (mt) mt->Leave();
  QueryPerformanceCounter(&q[6]);
  const auto ms = [&](int a, int b) { return 1000.0 * double(q[b].QuadPart - q[a].QuadPart) / double(qf.QuadPart); };
  if (ms(0, 6) > 50.0) {
    static std::atomic<int> slow{0};
    if (slow++ < 40)
      ACO_LOG("fsr-fg: slow evaluation %.1f ms: lock %.1f, state %.1f, prepare %.1f, optical flow %.1f, interpolation %.1f, "
              "restore %.1f", ms(0, 6), ms(0, 1), ms(1, 2), ms(2, 3), ms(3, 4), ms(4, 5), ms(5, 6));
  }
  if (r != FFX_OK) {
    static std::atomic<int> n{0};
    if (n++ < 5) ACO_LOG("fsr-fg: dispatch failed: 0x%08x", unsigned(r));
    return false;
  }
  if (G.dispatches++ == 0)
    ACO_LOG("fsr-fg: first generated frame: %ux%u from render %ux%u, hudless=%d, mv scale %.0f,%.0f, near %.3f fov %.1f deg",
            c.w, c.h, in.render_w, in.render_h, in.hudless != nullptr, in.mv_scale_x, in.mv_scale_y, in.near_z,
            in.fov_y * 57.2958f);
  return true;
}

bool fg_gpu_ms(double* prepare, double* flow, double* interpolate, uint32_t* n) {
  if (!G.timer.n) return false;
  *prepare = G.timer.prepare_ms / G.timer.n;
  *flow = G.timer.flow_ms / G.timer.n;
  *interpolate = G.timer.interpolate_ms / G.timer.n;
  *n = G.timer.n;
  G.timer.prepare_ms = G.timer.flow_ms = G.timer.interpolate_ms = 0;
  G.timer.n = 0;
  return true;
}

void fg_release() {
  if (G.ctx) {
    fg_destroy(*G.ctx);
    G.ctx->failed = false;
  }
  G.views.clear();
}

}  // namespace aco::fsr

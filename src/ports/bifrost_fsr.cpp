#include "ports/bifrost_fsr.h"

#include <ffx_api/ffx_api.h>
#include <ffx_api/ffx_framegeneration.h>
#include <ffx_api/ffx_upscale.h>
#include <ffx_api/dx12/ffx_api_dx12.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>

#include "core/log.h"

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace bifrost::fsr {
namespace {
struct Api {
  PfnFfxCreateContext create{};
  PfnFfxDestroyContext destroy{};
  PfnFfxConfigure configure{};
  PfnFfxQuery query{};
  PfnFfxDispatch dispatch{};
};
const Api* api() {
  static Api a;
  static bool ok = false;
  static std::once_flag once;
  std::call_once(once, [] {
    wchar_t file[MAX_PATH]{};
    GetModuleFileNameW(reinterpret_cast<HMODULE>(&__ImageBase), file, MAX_PATH);
    std::wstring path(file);
    path = path.substr(0, path.find_last_of(L"\\/") + 1) + L"amd_fidelityfx_dx12.dll";
    HMODULE dll = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!dll) {
      ACO_LOG("Bifrost: FSR unavailable: %ls not loaded (error %lu)", path.c_str(), GetLastError());
      return;
    }
    a.create = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(dll, "ffxCreateContext"));
    a.destroy = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(dll, "ffxDestroyContext"));
    a.configure = reinterpret_cast<PfnFfxConfigure>(GetProcAddress(dll, "ffxConfigure"));
    a.query = reinterpret_cast<PfnFfxQuery>(GetProcAddress(dll, "ffxQuery"));
    a.dispatch = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(dll, "ffxDispatch"));
    ok = a.create && a.destroy && a.configure && a.query && a.dispatch;
    ACO_LOG("Bifrost: FSR: %ls %s", path.c_str(), ok ? "loaded (FidelityFX API, DX12 backend)" : "lacks the FidelityFX API");
  });
  return ok ? &a : nullptr;
}
void message(uint32_t type, const wchar_t* text) {
  static std::atomic<unsigned> count{0};
  if (count.fetch_add(1) < 64)
    ACO_LOG("Bifrost: FSR %s: %ls", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", text ? text : L"");
}
uint32_t state_of(D3D12_RESOURCE_STATES s) {
  if (s == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) return FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
  if (s == D3D12_RESOURCE_STATE_COPY_SOURCE) return FFX_API_RESOURCE_STATE_COPY_SRC;
  if (s == D3D12_RESOURCE_STATE_COPY_DEST) return FFX_API_RESOURCE_STATE_COPY_DEST;
  if (s == D3D12_RESOURCE_STATE_RENDER_TARGET) return FFX_API_RESOURCE_STATE_RENDER_TARGET;
  if (s == D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) return FFX_API_RESOURCE_STATE_PIXEL_READ;
  if (s == (D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
    return FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ;
  return FFX_API_RESOURCE_STATE_COMPUTE_READ;
}
FfxApiResource resource(ID3D12Resource* r, D3D12_RESOURCE_STATES s) { return ffxApiGetResourceDX12(r, state_of(s)); }
const char* provider_version(ffxContext* context) {
  ffxQueryGetProviderVersion q{};
  q.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
  return api()->query(context, &q.header) == FFX_API_RETURN_OK && q.versionName ? q.versionName : "?";
}
double ms_since(std::chrono::steady_clock::time_point t) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}
}  // namespace

bool available() { return api() != nullptr; }

bool frame_format_supported(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
      return true;
    default:
      return false;
  }
}

bool Upscale::create(ID3D12Device* device, UINT width, UINT height) {
  release();
  const Api* a = api();
  if (!a) return false;
  const auto start = std::chrono::steady_clock::now();
  ffxCreateBackendDX12Desc backend{};
  backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
  backend.device = device;
  ffxCreateContextDescUpscale d{};
  d.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
  d.header.pNext = &backend.header;
  // Bifrost's inputs (bifrost_scene.cpp): reversed-Z device depth with an infinite far plane, motion
  // vectors at render resolution without jitter, tonemapped LDR colour (as given to DLSS).
  d.flags = FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_DEPTH_INFINITE;
  d.maxRenderSize = {width, height};
  d.maxUpscaleSize = {width, height};
  d.fpMessage = message;
  ffxContext ctx{};
  const auto r = a->create(&ctx, &d.header, nullptr);
  if (r != FFX_API_RETURN_OK) {
    ACO_LOG("Bifrost: FSR upscaler context %ux%u failed: %u", width, height, r);
    return false;
  }
  context = ctx;
  out_w = width;
  out_h = height;
  provider = provider_version(&context);
  ACO_LOG("Bifrost: FSR upscaler %s context for %ux%u created in %.0f ms", provider, width, height, ms_since(start));
  return true;
}

bool Upscale::dispatch(ID3D12GraphicsCommandList* list, const UpscaleInputs& in) {
  if (!context) return false;
  ffxDispatchDescUpscale d{};
  d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
  d.commandList = list;
  d.color = resource(in.color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  d.depth = resource(in.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  d.motionVectors = resource(in.motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  d.output = resource(in.output, in.output_state);
  d.jitterOffset = {in.jitter[0], in.jitter[1]};
  d.motionVectorScale = {float(in.render_width), float(in.render_height)};
  d.renderSize = {in.render_width, in.render_height};
  d.upscaleSize = {out_w, out_h};
  d.enableSharpening = in.sharpness > 0.0f;
  d.sharpness = in.sharpness;
  d.frameTimeDelta = in.ms;
  d.preExposure = 1.0f;
  d.reset = in.reset;
  d.cameraNear = in.near_z;
  d.cameraFar = in.far_z;
  d.cameraFovAngleVertical = in.fov;
  d.viewSpaceToMetersFactor = 1.0f;
  const auto r = api()->dispatch(&context, &d.header);
  static std::atomic<unsigned> failures{0};
  if (r != FFX_API_RETURN_OK && failures.fetch_add(1) < 8) ACO_LOG("Bifrost: FSR upscale dispatch failed: %u", r);
  return r == FFX_API_RETURN_OK;
}

void Upscale::release() {
  if (context) api()->destroy(&context, nullptr);
  context = nullptr;
  out_w = out_h = 0;
}

bool FrameGen::create(ID3D12Device* device, UINT width, UINT height, UINT render_width, UINT render_height,
                      DXGI_FORMAT format) {
  release();
  const Api* a = api();
  if (!a) return false;
  const auto start = std::chrono::steady_clock::now();
  ffxCreateBackendDX12Desc backend{};
  backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
  backend.device = device;
  ffxCreateContextDescFrameGeneration d{};
  d.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
  d.header.pNext = &backend.header;
  d.flags = FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED | FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE;
  d.displaySize = {width, height};
  d.maxRenderSize = {std::max(width, render_width), std::max(height, render_height)};
  d.backBufferFormat = ffxApiGetSurfaceFormatDX12(format);
  ffxContext ctx{};
  const auto r = a->create(&ctx, &d.header, nullptr);
  if (r != FFX_API_RETURN_OK) {
    ACO_LOG("Bifrost: FSR frame generation context %ux%u format %u failed: %u", width, height, UINT(format), r);
    return false;
  }
  context = ctx;
  provider = provider_version(&context);
  ffxConfigureDescGlobalDebug1 debug{};
  debug.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG1;
  debug.fpMessage = message;
  debug.debugLevel = FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_WARNINGS;
  a->configure(&context, &debug.header);
  ACO_LOG("Bifrost: FSR frame generation %s context %ux%u (render up to %ux%u) format %u created in %.0f ms", provider,
          width, height, render_width, render_height, UINT(format), ms_since(start));
  return true;
}

bool FrameGen::dispatch(ID3D12GraphicsCommandList* list, const FrameInputs& in) {
  if (!context) return false;
  const Api* a = api();
  static std::atomic<unsigned> failures{0};
  ffxConfigureDescFrameGeneration c{};
  c.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
  c.frameGenerationEnabled = true;
  c.HUDLessColor = in.hudless ? resource(in.hudless, in.hudless_state) : FfxApiResource{};
  // Bifrost presents (bifrost_pacer.cpp): no FidelityFX swapchain.
  c.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
  c.frameID = in.frame;
  auto r = a->configure(&context, &c.header);
  if (r != FFX_API_RETURN_OK) {
    if (failures.fetch_add(1) < 8) ACO_LOG("Bifrost: FSR frame generation configure failed: %u", r);
    return false;
  }
  ffxDispatchDescFrameGenerationPrepare p{};
  p.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE;
  p.frameID = in.frame;
  p.commandList = list;
  p.renderSize = {in.render_width, in.render_height};
  p.jitterOffset = {in.jitter[0], in.jitter[1]};
  p.motionVectorScale = {float(in.render_width), float(in.render_height)};
  p.frameTimeDelta = in.ms;
  p.cameraNear = in.near_z;
  p.cameraFar = in.far_z;
  p.cameraFovAngleVertical = in.fov;
  p.viewSpaceToMetersFactor = 1.0f;
  p.depth = resource(in.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  p.motionVectors = resource(in.motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  r = a->dispatch(&context, &p.header);
  if (r != FFX_API_RETURN_OK) {
    if (failures.fetch_add(1) < 8) ACO_LOG("Bifrost: FSR frame generation prepare failed: %u", r);
    return false;
  }
  ffxDispatchDescFrameGeneration d{};
  d.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
  d.commandList = list;
  d.presentColor = resource(in.real, in.real_state);
  d.outputs[0] = resource(in.output, in.output_state);
  d.numGeneratedFrames = 1;
  d.reset = in.reset;
  d.backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
  d.minMaxLuminance[0] = 0.0f;
  d.minMaxLuminance[1] = 1.0f;
  d.frameID = in.frame;
  r = a->dispatch(&context, &d.header);
  if (r != FFX_API_RETURN_OK) {
    if (failures.fetch_add(1) < 8) ACO_LOG("Bifrost: FSR frame generation dispatch failed: %u", r);
    return false;
  }
  return true;
}

void FrameGen::release() {
  if (context) api()->destroy(&context, nullptr);
  context = nullptr;
}
}  // namespace bifrost::fsr

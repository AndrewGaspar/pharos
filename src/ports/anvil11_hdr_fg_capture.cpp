#include "ports/anvil11_hdr_fg_capture.h"

#include <dxgi1_4.h>
#include <wrl/client.h>

#include <array>
#include <mutex>
#include <string>
#include <utility>

#include "core/hook.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/vtidx.h"
#include "fg/color.h"
#include "ports/anvil11_hdr_fg_files.h"
#include "ports/anvil11_hdr_runtime.h"
#include "ports/anvil11_sr.h"

namespace anvil11::hdr_fg_capture {
using Microsoft::WRL::ComPtr;
std::atomic<bool> active{false};

namespace {
struct Shot {
  Leg leg{};
  ComPtr<ID3D11Texture2D> staging;
  std::string hash;
};

std::mutex mutex;
Group group;
std::array<Shot, 7> shots;
ComPtr<ID3D11DeviceContext> context;
IDXGISwapChain* owner = nullptr;  // Identity only, never retain a swapchain buffer.
uint64_t request = 0, sequence = 0, deadline = 0, staged = 0;
unsigned width = 0, height = 0, polls = 0, written = 0;
bool reading = false, copying = false;
std::string state = "idle", detail, folder;
std::wstring directory;
constexpr uint64_t kByteBudget = 224ull * 1024 * 1024;

void stop(const char* next, const char* why) {
  active.store(false, std::memory_order_release);
  state = next;
  detail = why;
  shots = {};
  context.Reset();
  owner = nullptr;
  staged = 0;
  reading = copying = false;
}

void read_one() {
  sr::InternalScope internal;
  auto& shot = shots[written];
  D3D11_MAPPED_SUBRESOURCE mapped{};
  const auto hr = context->Map(shot.staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
  if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return;
  if (FAILED(hr)) return stop("failed", "staging map failed");
  const bool ok = write_frame(directory, written, mapped.pData, mapped.RowPitch, width, height, shot.hash);
  context->Unmap(shot.staging.Get(), 0);
  shot.staging.Reset();
  if (!ok) return stop("failed", "could not save raw capture");
  if (++written == group.size) {
    if (!save_manifest(directory, group, shots)) return stop("failed", "could not commit group manifest");
    stop("saved", "");
  }
}

std::string status() {
  return "{\"state\":" + aco::json_str(state) + ",\"reason\":" + aco::json_str(detail) +
         ",\"request\":" + std::to_string(request) + ",\"directory\":" + aco::json_str(folder) +
         ",\"legs\":" + std::to_string(group.size) + ",\"written\":" + std::to_string(written) + "}";
}
}  // namespace

void register_lab() {
  if (!aco::lab_active()) return;
  aco::lab_verb("fg-hdr-capture", [](const std::vector<std::string>& args, bool& ok) {
    std::lock_guard lock(mutex);
    if (active.load() && GetTickCount64() >= deadline) stop("failed", "capture timed out");
    if (args.empty() || (args.size() == 1 && args[0] == "status")) return status();
    if (args.size() != 1) return aco::lab_error(ok, "usage: fg-hdr-capture [arm|status|cancel]");
    if (args[0] == "cancel") {
      if (active.load()) stop("cancelled", "");
      return status();
    }
    if (args[0] != "arm") return aco::lab_error(ok, "usage: fg-hdr-capture [arm|status|cancel]");
    if (active.load()) return aco::lab_error(ok, "a capture is already active");
    ++request;
    group = {};
    sequence = polls = written = 0;
    folder = "fg-hdr-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(request);
    directory = aco::out_dir() + L"\\" + std::wstring(folder.begin(), folder.end());
    detail.clear();
    state = "armed";
    deadline = GetTickCount64() + 20000;
    active.store(true, std::memory_order_release);
    return status();
  });
}

void poll() {
  if (!active.load(std::memory_order_acquire)) return;
  std::lock_guard lock(mutex);
  if (!active.load()) return;
  if (++polls > 240 || GetTickCount64() >= deadline)
    return stop("failed", reading ? "readback timed out" : "no complete qualifying mono scRGB FG interval");
  if (reading) read_one();
}

uint64_t other_present() {
  if (!active.load(std::memory_order_acquire)) return 0;
  std::lock_guard lock(mutex);
  if (!active.load() || reading) return 0;
  if (group.size || staged) {
    stop("failed", "presentation interrupted");
    return 0;
  }
  staged = request;
  copying = false;
  return request;
}

uint64_t before(IDXGISwapChain* chain, ID3D11Texture2D* submitted, uint64_t serial,
                unsigned index, unsigned multiplier) {
  if (!active.load(std::memory_order_acquire)) return 0;
  std::lock_guard lock(mutex);
  if (!active.load() || reading) return 0;
  if (staged) {
    stop("failed", "overlapping Presents");
    return 0;
  }
  hdr::HudPath hud;
  const auto frame = hdr::prepared_world(chain, hud);
  const Leg leg{serial, frame.generation, frame.frame, sequence + 1, index, multiplier, hud};
  const auto decision = group.next(leg);
  if (decision == Decision::skip) {
    staged = request;
    copying = false;
    return request;
  }
  if (decision == Decision::reject || (owner && owner != chain)) {
    stop("failed", "discontinuous FG group or HDR carrier");
    return 0;
  }
  using GetBuffer = HRESULT STDMETHODCALLTYPE(IDXGISwapChain*, UINT, REFIID, void**);
  ComPtr<ID3D11Texture2D> physical;
  if (FAILED(aco::orig<GetBuffer>(chain, aco::vt::SwapChain_GetBuffer)(chain, 0, IID_PPV_ARGS(&physical))) ||
      physical.Get() != submitted) {
    stop("failed", "submitted image differs from physical buffer zero");
    return 0;
  }
  D3D11_TEXTURE2D_DESC d{};
  physical->GetDesc(&d);
  if (d.Format != DXGI_FORMAT_R16G16B16A16_FLOAT || d.SampleDesc.Count != 1 || d.ArraySize != 1 ||
      d.MipLevels != 1 || !d.Width || !d.Height ||
      aco::fg_color::space(chain, d.Format) != DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) {
    stop("failed", "physical buffer is not single-sample scRGB");
    return 0;
  }
  if (group.size && (d.Width != width || d.Height != height)) {
    stop("failed", "physical dimensions changed");
    return 0;
  }
  // The next frame may change multiplier. Check its full group budget on G1.
  const auto bytes = uint64_t(d.Width) * d.Height * 8;
  if (bytes > kByteBudget / (group.size ? multiplier + 1 : 3)) {
    stop("failed", "frame group exceeds 224 MiB readback budget");
    return 0;
  }
  owner = chain;
  width = d.Width;
  height = d.Height;
  ComPtr<ID3D11Device> device;
  physical->GetDevice(&device);
  if (!context) device->GetImmediateContext(&context);
  auto& shot = shots[group.size];
  d.Usage = D3D11_USAGE_STAGING;
  d.BindFlags = d.MiscFlags = 0;
  d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  if (FAILED(device->CreateTexture2D(&d, nullptr, &shot.staging))) {
    stop("failed", "could not allocate staging texture");
    return 0;
  }
  sr::InternalScope internal;
  context->CopyResource(shot.staging.Get(), physical.Get());
  shot.leg = leg;
  copying = true;
  staged = request;
  return request;
}

void after(uint64_t ticket, HRESULT result) {
  if (!ticket) return;
  std::lock_guard lock(mutex);
  if (staged != ticket || !active.load()) return;
  staged = 0;
  if (result != S_OK) {
    if (group.size || copying) stop("failed", "physical Present did not return S_OK");
    return;
  }
  ++sequence;  // Counts every observed S_OK on the rendering chain since arming, including unlabelled submissions.
  if (!std::exchange(copying, false)) return;
  auto& leg = shots[group.size].leg;
  const bool finish = group.next(leg) == Decision::finish;
  group.accepted(leg);
  state = "recording";
  if (!finish) return;
  if (!CreateDirectoryW(directory.c_str(), nullptr)) return stop("failed", "could not create unique capture directory");
  reading = true;
  state = "reading";
  polls = 0;
  deadline = GetTickCount64() + 20000;
}
}  // namespace anvil11::hdr_fg_capture

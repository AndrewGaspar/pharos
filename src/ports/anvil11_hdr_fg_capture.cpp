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
std::atomic<bool> active{false}, pq_active{false};
std::atomic<uint64_t> chart_request{0};

namespace {
struct Shot {
  Leg leg{};
  ComPtr<ID3D11Texture2D> staging;
  std::string hash;
};

// Two endpoint packets (linear scene, both actual PQ inputs) and up to five native PQ outputs.
struct Surface {
  ComPtr<ID3D11Texture2D> staging;
  uint64_t serial = 0;
  unsigned width = 0, height = 0;
};
std::array<Surface, 11> boundary;
bool pq = false, charted = false;
unsigned boundary_written = 0;
std::string boundary_rows;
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
  pq_active.store(false, std::memory_order_release);
  chart_request.store(0, std::memory_order_release);
  boundary = {};
  state = next;
  detail = why;
  shots = {};
  context.Reset();
  owner = nullptr;
  staged = 0;
  reading = copying = false;
}

bool stage(Surface& out, uint64_t serial, ID3D11Texture2D* src, DXGI_FORMAT format,
           unsigned w, unsigned h) {
  if (!src || !w || !h) return false;
  D3D11_TEXTURE2D_DESC d{};
  src->GetDesc(&d);
  if (d.Format != format || d.Width != w || d.Height != h || d.SampleDesc.Count != 1 ||
      d.ArraySize != 1 || d.MipLevels != 1) return false;
  ComPtr<ID3D11Device> device;
  src->GetDevice(&device);
  ComPtr<ID3D11DeviceContext> immediate;
  device->GetImmediateContext(&immediate);
  if (context && context.Get() != immediate.Get()) return false;
  d.Usage = D3D11_USAGE_STAGING;
  d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  d.MiscFlags = d.BindFlags = 0;
  out = {};
  if (FAILED(device->CreateTexture2D(&d, nullptr, &out.staging))) return false;
  sr::InternalScope scope;
  immediate->CopyResource(out.staging.Get(), src);
  context = immediate;
  out.serial = serial;
  out.width = w;
  out.height = h;
  return true;
}

void finish_files() {
  if (!save_manifest(directory, group, shots)) return stop("failed", "could not commit physical manifest");
  stop("saved", "");
}

void read_boundary() {
  const unsigned i = boundary_written;
  auto& image = boundary[i];
  const bool input = i < 6, linear = input && i % 3 == 0;
  const unsigned leg = input ? (i < 3 ? 0 : group.size - 1) : i - 5;
  const char* role = input ? (linear ? "linear_world" : i % 3 == 1 ? "ngx_backbuffer" : "ngx_hudless") : "ngx_output";
  const unsigned bpp = linear ? 8 : 4;
  D3D11_MAPPED_SUBRESOURCE m{};
  const auto hr = context->Map(image.staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
  if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return;
  if (FAILED(hr)) return stop("failed", "PQ boundary readback failed");
  const auto name = std::to_string(leg) + "-" + role + ".raw";
  const auto path = directory + L"\\" + std::wstring(name.begin(), name.end());
  FILE* f = _wfopen(path.c_str(), L"wb");
  std::string sha;
  const bool saved = f && write_pixels(f, m.pData, m.RowPitch, width, height, sha, bpp);
  const bool closed = f && fclose(f) == 0;
  context->Unmap(image.staging.Get(), 0);
  image.staging.Reset();
  if (!saved || !closed) return stop("failed", "could not save PQ boundary");
  const auto& stamp = shots[leg].leg;
  if (i) boundary_rows += ',';
  boundary_rows += "{\"leg\":" + std::to_string(leg) + ",\"serial\":" + std::to_string(stamp.serial) +
      ",\"present_seq\":" + std::to_string(stamp.sequence) + ",\"index\":" + std::to_string(stamp.index) +
      ",\"role\":\"" + role + "\",\"dxgi_format\":" + std::to_string(linear ? 10 : 24) +
      ",\"file\":\"" + name + "\",\"sha256\":\"" + sha + "\"}";
  if (++boundary_written != 6 + group.multiplier - 1) return;
  const auto meta = "{\"version\":1,\"width\":" + std::to_string(width) + ",\"height\":" + std::to_string(height) +
      ",\"epoch\":" + std::to_string(group.anchor.epoch) + ",\"chart\":" + (charted ? "true" : "false") +
      ",\"ngx_color_buffers_hdr\":1,\"surfaces\":[" + boundary_rows + "]}\n";
  if (!text_file(directory + L"\\boundary.json", meta)) return stop("failed", "could not save boundary manifest");
  finish_files();
}

void read_one() {
  sr::InternalScope internal;
  if (written == group.size) return read_boundary();
  auto& shot = shots[written];
  D3D11_MAPPED_SUBRESOURCE mapped{};
  const auto hr = context->Map(shot.staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
  if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return;
  if (FAILED(hr)) return stop("failed", "staging map failed");
  const bool ok = write_frame(directory, written, mapped.pData, mapped.RowPitch, width, height, shot.hash);
  context->Unmap(shot.staging.Get(), 0);
  shot.staging.Reset();
  if (!ok) return stop("failed", "could not save raw capture");
  if (++written == group.size && !pq) finish_files();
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
    if (args.size() != 1) return aco::lab_error(ok, "usage: fg-hdr-capture [arm|arm-pq|arm-pq-chart|status|cancel]");
    if (args[0] == "cancel") {
      if (active.load()) stop("cancelled", "");
      return status();
    }
    if (args[0] != "arm" && args[0] != "arm-pq" && args[0] != "arm-pq-chart") return aco::lab_error(ok, "usage: fg-hdr-capture [arm|arm-pq|arm-pq-chart|status|cancel]");
    if (active.load()) return aco::lab_error(ok, "a capture is already active");
    ++request;
    group = {};
    pq = args[0] != "arm";
    charted = args[0] == "arm-pq-chart";
    boundary_written = 0;
    boundary_rows.clear();
    pq_active.store(pq, std::memory_order_release);
    chart_request.store(charted ? request : 0, std::memory_order_release);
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

void pq_inputs(uint64_t serial, uint64_t chart, unsigned multiplier, ID3D11Texture2D* linear,
               ID3D11Texture2D* backbuffer, ID3D11Texture2D* hudless) {
  std::lock_guard lock(mutex);
  if (!pq_active.load() || !active.load() || !linear || chart != (charted ? request : 0)) return;
  if (!serial || multiplier < 2 || multiplier > 6 || (group.size && serial != group.anchor.serial + 1))
    return stop("failed", "nonconsecutive NGX evaluation");
  D3D11_TEXTURE2D_DESC d{};
  linear->GetDesc(&d);
  const uint64_t bytes_per_pixel = 8 * (multiplier + 1) + 2 * (8 + 4 + 4) + 4 * (multiplier - 1);
  if (uint64_t(d.Width) * d.Height > kByteBudget / bytes_per_pixel)
    return stop("failed", "physical plus PQ group exceeds 224 MiB");
  const unsigned base = group.size ? 3 : 0;
  if (!stage(boundary[base], serial, linear, DXGI_FORMAT_R16G16B16A16_FLOAT, d.Width, d.Height) ||
      !stage(boundary[base+1], serial, backbuffer, DXGI_FORMAT_R10G10B10A2_UNORM, d.Width, d.Height) ||
      !stage(boundary[base+2], serial, hudless, DXGI_FORMAT_R10G10B10A2_UNORM, d.Width, d.Height))
    stop("failed", "pre-evaluation input resource rejected");
}

void pq_generated(uint64_t serial, unsigned index, ID3D11Texture2D* output) {
  std::lock_guard lock(mutex);
  if (!pq_active.load() || !group.size) return;  // No generated image precedes the captured anchor.
  if (serial != group.anchor.serial + 1 || !index || index > 5 || group.size != index ||
      !stage(boundary[6+index-1], serial, output, DXGI_FORMAT_R10G10B10A2_UNORM, width, height))
    stop("failed", "post-fence generated resource rejected");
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
  // A request armed between evaluation and Present starts at the next complete input packet.
  if (decision == Decision::skip || (pq && !group.size && !index && boundary[0].serial != serial)) {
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
  if (pq) {
    const unsigned first = index ? 6 + index - 1 : group.size ? 3 : 0;
    const unsigned count = index ? 1 : 3;
    for (unsigned i = first; i < first + count; ++i) {
      const auto& b = boundary[i];
      if (!b.staging || b.serial != serial || b.width != d.Width || b.height != d.Height) {
        stop("failed", "missing matching pre-evaluation or pre-decode surface");
        return 0;
      }
    }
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
  pq_active.store(false, std::memory_order_release);
  chart_request.store(0, std::memory_order_release);
  reading = true;
  state = "reading";
  polls = 0;
  deadline = GetTickCount64() + 20000;
}
}  // namespace anvil11::hdr_fg_capture

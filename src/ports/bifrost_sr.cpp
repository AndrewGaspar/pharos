#include "ports/bifrost_dual.h"
#include "ports/bifrost_sr.h"

#include <nvsdk_ngx_defs.h>
#include <atomic>
#include <chrono>
#include <mutex>

#include "core/hook.h"
#include "core/log.h"
#include "dlss/ngx.h"
#include "dlss/sr_settings.h"
#include "fg/camera.h"
#include "ports/bifrost_backend.h"
#include "ports/bifrost_fsr.h"
#include "ports/bifrost_scene.h"
#include "ports/bifrost_eye.h"

using Microsoft::WRL::ComPtr;
using namespace aco;
namespace port {
extern const size_t execute;
}
namespace bifrost {
namespace {
constexpr GUID key(unsigned n) {
  return {0xa61c4df1, 0x4690, 0x4206, {0x83, 0x61, 0x36, 0x30, 0x4e, 0xc8, 0x10, BYTE(n)}};
}
constexpr GUID output_key = key(1), display_buffer_key = key(2), queue_key = key(3), display_key = key(4),
               right_key = key(5), enabled_key = key(6);
constexpr auto read_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
struct Size {
  UINT width{}, height{};
  bool operator==(const Size&) const = default;
};
std::mutex surfaces;
std::atomic<UINT> requested_preset{13};
template <class T>
ComPtr<T> associated(ID3D12Object* obj, REFGUID id) {
  ComPtr<T> out;
  UINT n = sizeof(void*);
  obj->GetPrivateData(id, &n, out.GetAddressOf());
  return out;
}
HRESULT make_buffer(ID3D12Device* dev, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state, ID3D12Resource** out,
                    UINT64 bytes = 16) {
  D3D12_HEAP_PROPERTIES hp{type};
  hp.CreationNodeMask = hp.VisibleNodeMask = 1;
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  d.Width = bytes;
  d.Height = 1;
  d.MipLevels = d.DepthOrArraySize = d.SampleDesc.Count = 1;
  d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  return dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(out));
}
template <class Fn>
Fn proc(const char* name) {
  auto h = ngx::core_module();
  return h ? reinterpret_cast<Fn>(GetProcAddress(h, name)) : nullptr;
}
class Upscaler final : public IUnknown {
 public:
  explicit Upscaler(ID3D12CommandQueue* q) : queue(q) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (id != __uuidof(IUnknown)) return E_NOINTERFACE;
    *out = static_cast<IUnknown*>(this);
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    const auto n = --refs;
    if (!n) delete this;
    return n;
  }
  bool eval(const Scene& scene) {
    dual::Internal internal;
    if (!scene.output || !scene.color || !scene.motion || !scene.depth) return false;
    std::lock_guard guard(lock);
    // [upscaler] backend, resolved per frame (bifrost_backend.cpp): switching recreates the history.
    const Backend backend = upscaler_backend();
    if (backend == Backend::none || !open_common()) return false;
    if (backend != current) switch_backend(backend);
    auto output = scene.output->GetDesc();
    Size render{scene.info.width, scene.info.height}, target{UINT(output.Width), output.Height};
    if (backend == Backend::dlss) {
      if (!open_ngx()) {
        if (!ngx_failed) {
          ngx_failed = true;
          set_ngx_state(0, ngx_fg_state());
          ACO_LOG("Bifrost: SR: no upscale output (NGX unavailable); backend=auto falls back to FSR");
        }
        return false;
      }
      const UINT preset = requested_preset.load(std::memory_order_relaxed);
      if (!feature || render != input_size || target != output_size || preset != feature_preset) {
        // A refused size (for example a render larger than the display, Resolution Scale above 100%)
        // is not retried every frame: the game's own image shows until the sizes or preset change.
        if (refused && render == refused_input && target == refused_output && preset == refused_preset) return false;
        refused = false;
        if (!create_feature(render, target, preset)) {
          if (ngx_refused) {
            refused = true;
            refused_input = render;
            refused_output = target;
            refused_preset = preset;
          }
          return false;
        }
      }
    } else if (!fsr_up.ready(target.width, target.height) || render != input_size) {
      if (refused && render == refused_input && target == refused_output) return false;
      refused = false;
      // FSR's context is made for the display size (maxRenderSize too): a render-size change only
      // resets the history. A render larger than the display is refused, as NGX refuses it.
      const bool fits = render.width <= target.width && render.height <= target.height;
      if (!fits || (!fsr_up.ready(target.width, target.height) && !create_fsr(target))) {
        if (!fits)
          ACO_LOG("Bifrost: FSR: render %ux%u is larger than the display %ux%u; the game's image shows", render.width,
                  render.height, target.width, target.height);
        refused = true;
        refused_input = render;
        refused_output = target;
        return false;
      }
      input_size = render;
      output_size = target;
      reset_next = true;
    }
    auto* slot = begin();
    if (!slot) return false;
    auto* cl = slot->list.Get();
    const auto index = UINT(slot - slots);
    cl->EndQuery(stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * index);
    if (active) set_valid(cl, active.Get(), false);
    transition(cl, scene.output.Get(), read_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const auto now = std::chrono::steady_clock::now();
    float ms = std::chrono::duration<float, std::milli>(now - previous).count();
    bool reset = reset_next || ms > 250.f;
    previous = now;
    bool evaluated = false;
    NVSDK_NGX_Result r = NVSDK_NGX_Result_Success;
    if (backend == Backend::dlss) {
    ngx::Params p(raw);
    p.reset();
    p.set(NVSDK_NGX_Parameter_Color, scene.color.Get());
    p.set(NVSDK_NGX_Parameter_Depth, scene.depth.Get());
    p.set(NVSDK_NGX_Parameter_MotionVectors, scene.motion.Get());
    p.set(NVSDK_NGX_Parameter_Output, scene.output.Get());
    p.set(NVSDK_NGX_Parameter_MV_Scale_X, float(render.width));
    p.set(NVSDK_NGX_Parameter_MV_Scale_Y, float(render.height));
    p.set(NVSDK_NGX_Parameter_Jitter_Offset_X, scene.info.jitter[0]);
    p.set(NVSDK_NGX_Parameter_Jitter_Offset_Y, scene.info.jitter[1]);
    p.set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, render.width);
    p.set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, render.height);
    p.set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.f);
    p.set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.f);
    p.set(NVSDK_NGX_Parameter_Reset, int(reset));
    p.set(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, reset ? 16.667f : ms);
    r = evaluate(cl, feature, p.get(), nullptr);
    evaluated = NVSDK_NGX_SUCCEED(r);
    } else {
      // The camera FSR's disocclusion test uses: near plane and vertical FOV from the engine's
      // matrices (fg/camera.cpp, as DLSS-G gets them).
      const auto camera = camera_from(scene.info.camera, true);
      fsr::UpscaleInputs in;
      in.color = scene.color.Get();
      in.depth = scene.depth.Get();
      in.motion = scene.motion.Get();
      in.output = scene.output.Get();
      in.output_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      in.render_width = render.width;
      in.render_height = render.height;
      in.jitter[0] = scene.info.jitter[0];
      in.jitter[1] = scene.info.jitter[1];
      in.near_z = camera.ok ? camera.near_z : 0.1f;
      in.far_z = camera.ok ? camera.far_z : 1e5f;
      in.fov = camera.ok ? camera.fov : 1.0f;
      in.ms = reset ? 16.667f : ms;
      in.sharpness = fsr_sharpness();
      in.reset = reset;
      evaluated = fsr_up.dispatch(cl, in);
      if (!camera_logged) {
        camera_logged = true;
        ACO_LOG("Bifrost: FSR camera: near %.3f far %.1f fov %.3f rad (%s)", in.near_z, in.far_z, in.fov,
                camera.ok ? "engine matrices" : "defaults: no camera");
      }
    }
    reset_next = !evaluated;
    auto next = display_buffer(scene.output.Get());
    if (next && !reset_next) {
      D3D12_RESOURCE_DESC d = scene.output->GetDesc();
      ComPtr<ID3D12Device> dev;
      scene.output->GetDevice(IID_PPV_ARGS(&dev));
      D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
      src.pResource = scene.output.Get();
      src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      dst.pResource = next.Get();
      dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      dev->GetCopyableFootprints(&d, 0, 1, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, &dst.PlacedFootprint, nullptr,
                                 nullptr, nullptr);
      transition(cl, scene.output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      transition(cl, next.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
      cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
      cl->CopyBufferRegion(next.Get(), 0, values.Get(), 8, 8);
      transition(cl, next.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      transition(cl, scene.output.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, read_state);
    } else {
      transition(cl, scene.output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, read_state);
      if (next) set_valid(cl, next.Get(), false);
    }
    slot->scene = scene;
    slot->previous_display = active;
    cl->EndQuery(stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * index + 1);
    cl->ResolveQueryData(stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * index, 2, stamp_buffer.Get(),
                         sizeof(UINT64) * 2 * index);
    const bool submitted = submit(*slot);
    if (submitted) {
      active = next;
      slot->timed = true;
    }
    if (++evaluations <= 3 || evaluations % 300 == 0)
      ACO_LOG("Bifrost: SR eval #%u [%s] %ux%u -> %ux%u %s, jitter %.3f %.3f reset %d", evaluations,
              backend_name(backend), render.width, render.height, target.width, target.height,
              backend == Backend::dlss ? ngx::result_str(r) : evaluated ? "ok" : "failed", scene.info.jitter[0],
              scene.info.jitter[1], reset);
    report(backend, render, target);
    return submitted && next && !reset_next;
  }
  void invalidate() {
    std::lock_guard guard(lock);
    reset_next = true;
  }
  void finish() {
    std::lock_guard guard(lock);
    dual::Internal internal;
    if (!active) return;
    auto* slot = begin();
    if (!slot) return;
    set_valid(slot->list.Get(), active.Get(), false);
    slot->previous_display = active;
    if (submit(*slot)) active.Reset();
  }

 private:
  struct Slot {
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12CommandAllocator> allocator;
    UINT64 done{};
    Scene scene;
    ComPtr<ID3D12Resource> previous_display;
    bool timed{};
  };
  Slot slots[8];
  // GPU time of each evaluation (timestamps around it on the game queue), reported every 5 s.
  ComPtr<ID3D12QueryHeap> stamps;
  ComPtr<ID3D12Resource> stamp_buffer;
  UINT64* stamp_values{};
  double ticks_per_ms{}, gpu_ms{};
  unsigned gpu_frames{};
  std::chrono::steady_clock::time_point report_at{};
  void report(Backend backend, Size render, Size target) {
    const auto now = std::chrono::steady_clock::now();
    if (report_at.time_since_epoch().count() == 0) report_at = now;
    if (now - report_at < std::chrono::seconds(5)) return;
    if (gpu_frames)
      ACO_LOG("Bifrost: SR gpu %.3f ms per frame [%s%s%s] over %u frames, render %ux%u -> %ux%u", gpu_ms / gpu_frames,
              backend_name(backend), backend == Backend::fsr ? " " : "", backend == Backend::fsr ? fsr_up.version() : "",
              gpu_frames, render.width, render.height, target.width, target.height);
    gpu_ms = 0;
    gpu_frames = 0;
    report_at = now;
  }
  unsigned pos{};
  bool wait(UINT64 v) {
    if (!v || !fence) return true;
    const auto done = fence->GetCompletedValue();
    return done != UINT64_MAX && (done >= v || SUCCEEDED(fence->SetEventOnCompletion(v, nullptr)));
  }
  ~Upscaler() {
    wait(last);
    if (feature) release(feature);
    if (raw) destroy(raw);
    fsr_up.release();
  }
  Slot* begin() {
    auto& s = slots[++pos % std::size(slots)];
    if (!wait(s.done)) return nullptr;
    if (s.timed && stamp_values && ticks_per_ms > 0) {
      const auto i = &s - slots;
      const UINT64 a = stamp_values[2 * i], b = stamp_values[2 * i + 1];
      if (b > a) {
        gpu_ms += double(b - a) / ticks_per_ms;
        ++gpu_frames;
      }
    }
    s.timed = false;
    s.scene = {};
    s.previous_display.Reset();
    if (FAILED(s.allocator->Reset()) || FAILED(s.list->Reset(s.allocator.Get(), nullptr))) return nullptr;
    return &s;
  }
  bool submit(Slot& s) {
    if (FAILED(s.list->Close())) return false;
    ID3D12CommandList* lists[]{s.list.Get()};
    orig<void WINAPI(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*)>(queue, port::execute)(queue, 1, lists);
    if (FAILED(queue->Signal(fence.Get(), last + 1))) return false;
    s.done = ++last;
    return true;
  }
  void set_valid(ID3D12GraphicsCommandList* list, ID3D12Resource* pred, bool enabled) {
    transition(list, pred, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyBufferRegion(pred, 0, values.Get(), enabled ? 8 : 0, 8);
    transition(list, pred, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  }
  // Command lists, fence, the validity flag values and the timestamps: shared by both backends.
  bool open_common() {
    if (fence) return true;
    ComPtr<ID3D12Device> dev;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&dev)))) return false;
    ComPtr<ID3D12Fence> f;
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f))) ||
        FAILED(make_buffer(dev.Get(), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
                           values.ReleaseAndGetAddressOf())))
      return false;
    UINT64* data{};
    D3D12_RANGE empty{};
    if (FAILED(values->Map(0, &empty, reinterpret_cast<void**>(&data)))) return false;
    data[0] = 0;
    data[1] = 1;
    values->Unmap(0, nullptr);
    for (auto& s : slots) {
      if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator))) ||
          FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.allocator.Get(), nullptr,
                                        IID_PPV_ARGS(&s.list))) ||
          FAILED(s.list->Close()))
        return false;
    }
    D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, UINT(2 * std::size(slots)), 0};
    UINT64 frequency = 0;
    if (FAILED(dev->CreateQueryHeap(&qd, IID_PPV_ARGS(&stamps))) ||
        FAILED(make_buffer(dev.Get(), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                           stamp_buffer.ReleaseAndGetAddressOf(), sizeof(UINT64) * 2 * std::size(slots))) ||
        FAILED(stamp_buffer->Map(0, nullptr, reinterpret_cast<void**>(&stamp_values))) ||
        FAILED(queue->GetTimestampFrequency(&frequency)))
      return false;
    ticks_per_ms = double(frequency) / 1000.0;
    fence = f;
    return true;
  }
  bool open_ngx() {
    if (raw) return true;
    if (ngx_failed) return false;
    auto alloc = proc<NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter**)>("NVSDK_NGX_D3D12_AllocateParameters");
    create = proc<decltype(create)>("NVSDK_NGX_D3D12_CreateFeature");
    evaluate = proc<decltype(evaluate)>("NVSDK_NGX_D3D12_EvaluateFeature");
    release = proc<decltype(release)>("NVSDK_NGX_D3D12_ReleaseFeature");
    destroy = proc<decltype(destroy)>("NVSDK_NGX_D3D12_DestroyParameters");
    if (!create || !evaluate || !release || !destroy || !alloc) return false;
    return NVSDK_NGX_SUCCEED(alloc(&raw)) && raw;
  }
  void switch_backend(Backend next) {
    wait(last);
    if (feature) {
      release(feature);
      feature = nullptr;
    }
    fsr_up.release();
    input_size = output_size = {};
    feature_preset = 0;
    refused = false;
    reset_next = true;
    current = next;
  }
  bool create_fsr(Size out) {
    if (!wait(last)) return false;
    ComPtr<ID3D12Device> dev;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&dev)))) return false;
    return fsr_up.create(dev.Get(), out.width, out.height);
  }
  bool create_feature(Size render, Size out, UINT preset) {
    ngx_refused = false;
    if (!wait(last)) return false;
    if (feature) {
      release(feature);
      feature = nullptr;
    }
    auto* slot = begin();
    if (!slot) return false;
    ngx::Params p(raw);
    p.reset();
    p.set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
    p.set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
    p.set(NVSDK_NGX_Parameter_Width, render.width);
    p.set(NVSDK_NGX_Parameter_Height, render.height);
    p.set(NVSDK_NGX_Parameter_OutWidth, out.width);
    p.set(NVSDK_NGX_Parameter_OutHeight, out.height);
    p.set(NVSDK_NGX_Parameter_PerfQualityValue, ngx::perf_quality_for(float(render.width) / out.width));
    p.set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags,
          int(NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_DepthInverted));
    ngx::set_sr_preset(p, preset);
    auto r = create(slot->list.Get(), NVSDK_NGX_Feature_SuperSampling, p.get(), &feature);
    ACO_LOG("Bifrost: SR create %ux%u -> %ux%u preset %u: %s", render.width, render.height, out.width, out.height,
            preset, ngx::result_str(r));
    ngx_refused = NVSDK_NGX_FAILED(r);
    if (ngx_refused) {
      feature = nullptr;
      slot->list->Close();
      return false;
    }
    if (!submit(*slot)) return false;
    feature_preset = preset;
    input_size = render;
    output_size = out;
    reset_next = true;
    return true;
  }
  ID3D12CommandQueue* queue;
  std::mutex lock;
  std::atomic<ULONG> refs{1};
  Size input_size{}, output_size{};
  UINT feature_preset{};
  bool refused = false, ngx_refused = false;
  Size refused_input{}, refused_output{};
  UINT refused_preset{};
  NVSDK_NGX_Result (*create)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**){};
  NVSDK_NGX_Result (*evaluate)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*,
                               void*){};
  NVSDK_NGX_Result (*release)(NVSDK_NGX_Handle*){};
  NVSDK_NGX_Result (*destroy)(NVSDK_NGX_Parameter*){};
  NVSDK_NGX_Parameter* raw{};
  NVSDK_NGX_Handle* feature{};
  ComPtr<ID3D12Fence> fence;
  UINT64 last{};
  ComPtr<ID3D12Resource> values, active;
  bool reset_next = true;
  std::chrono::steady_clock::time_point previous{};
  unsigned evaluations{};
  Backend current = Backend::none;
  bool ngx_failed = false, camera_logged = false;
  fsr::Upscale fsr_up;
};
}  // namespace
void display_size(ID3D12Device* dev, UINT width, UINT height) {
  Size s{width, height};
  dev->SetPrivateData(display_key, sizeof(s), &s);
}
void enable_sr(ID3D12CommandQueue* q, bool enabled) {
  BOOL value = enabled;
  q->SetPrivateData(enabled_key, sizeof(value), &value);
  ComPtr<ID3D12Device> dev;
  if (SUCCEEDED(q->GetDevice(IID_PPV_ARGS(&dev)))) dev->SetPrivateData(enabled_key, sizeof(value), &value);
  for (const auto& tag : {queue_key, right_key}) {
    auto sr = associated<IUnknown>(q, tag);
    if (sr) static_cast<Upscaler*>(sr.Get())->invalidate();
  }
}
void attach_sr(ID3D12CommandQueue* q, UINT width, UINT height) {
  ComPtr<ID3D12Device> dev;
  if (FAILED(q->GetDevice(IID_PPV_ARGS(&dev)))) return;
  display_size(dev.Get(), width, height);
  for (int i = 0; i < ((eye::alternating() || dual::enabled()) ? 2 : 1); ++i) {
    auto* sr = new Upscaler(q);
    q->SetPrivateDataInterface(i ? right_key : queue_key, sr);
    sr->Release();
  }
}
void sr_preset(const std::wstring& value) {
  requested_preset = ngx::preset_value(value);
}
void prepare_output(ID3D12Resource* native, Scene& scene) {
  if (!native) return;
  ComPtr<ID3D12Device> dev;
  if (FAILED(native->GetDevice(IID_PPV_ARGS(&dev)))) return;
  BOOL enabled = FALSE;
  UINT n = sizeof(enabled);
  if (FAILED(dev->GetPrivateData(enabled_key, &n, &enabled)) || !enabled) return;
  Size size{};
  n = sizeof(size);
  if (FAILED(dev->GetPrivateData(display_key, &n, &size)) || !size.width || !size.height) return;
  std::lock_guard guard(surfaces);
  auto output = output_for(native);
  if (output) {
    auto d = output->GetDesc();
    if (d.Width == size.width && d.Height == size.height) {
      scene.output = output;
      return;
    }
  }
  retire(output);  // with its display buffer: lists in flight may still draw from both
  if (FAILED(make_texture(dev.Get(), size.width, size.height, DXGI_FORMAT_R8G8B8A8_UNORM,
                          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, read_state, output.ReleaseAndGetAddressOf())))
    return;
  const UINT64 pitch = (UINT64(size.width) * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) &
                       ~UINT64(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
  const UINT64 bytes = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT + pitch * size.height;
  ComPtr<ID3D12Resource> buffer;
  if (FAILED(make_buffer(dev.Get(), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                         buffer.GetAddressOf(), bytes)))
    return;
  if (SUCCEEDED(output->SetPrivateDataInterface(display_buffer_key, buffer.Get())) &&
      SUCCEEDED(native->SetPrivateDataInterface(output_key, output.Get())))
    scene.output = output;
}
ComPtr<ID3D12Resource> output_for(ID3D12Resource* native) { return associated<ID3D12Resource>(native, output_key); }
ComPtr<ID3D12Resource> display_buffer(ID3D12Resource* output) {
  return associated<ID3D12Resource>(output, display_buffer_key);
}
bool upscale(ID3D12CommandQueue* queue, const Scene& scene) {
  BOOL enabled = FALSE;
  UINT n = sizeof(enabled);
  if (FAILED(queue->GetPrivateData(enabled_key, &n, &enabled)) || !enabled) return false;
  auto sr =
      associated<IUnknown>(queue, (eye::alternating() || dual::enabled()) && scene.info.eye ? right_key : queue_key);
  return sr && static_cast<Upscaler*>(sr.Get())->eval(scene);
}
void finish_sr_frame(ID3D12CommandQueue* queue) {
  auto sr = associated<IUnknown>(queue, queue_key);
  if (sr) static_cast<Upscaler*>(sr.Get())->finish();
  if (eye::alternating() || dual::enabled()) {
    auto right = associated<IUnknown>(queue, right_key);
    if (right) static_cast<Upscaler*>(right.Get())->finish();
  }
}
}  // namespace bifrost

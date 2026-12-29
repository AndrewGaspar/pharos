#if defined(PORT_MIRAGE)
#include "ports/fanous_lab.h"
#endif
#include "ports/bifrost_timing.h"
#include "ports/bifrost_present.h"

#include <dxgi1_4.h>
#include <nvsdk_ngx_defs_dlssg.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <array>
#include <algorithm>
#include <memory>
#include <utility>
#include <thread>
#include <mutex>

#include "core/hook.h"
#include "core/function_key.h"
#include "core/hyprland.h"
#include "core/frame_metrics.h"
#include "core/quiver.h"
#include "core/quiver_mod.h"
#include "ports/bifrost_resources.h"
#include "world/marker_targets.h"
#if defined(PORT_MIRAGE)
#include "ports/fanous_window.h"
#endif
#include "stereo/system_cursor.h"
#include "ports/bifrost_wide.h"
#include "core/vtidx.h"
#include "dlss/ngx.h"
#include "fg/camera.h"
#include "fg/color_space.h"
#include "ports/bifrost_scene.h"
#include "ports/bifrost_backend.h"
#include "ports/bifrost_fsr.h"
#include "ports/bifrost_guides.h"
#include "ports/bifrost_pacer.h"
#include "ports/bifrost_rate.h"
#include "ports/bifrost_scale.h"
#include "ports/bifrost_trace.h"
#include "ports/bifrost_replay.h"
#include "ports/bifrost_eye.h"
#include "ports/bifrost_dual.h"
#include "ports/bifrost_lists.h"
#include <vector>
#include "ports/bifrost_stereo.h"
#include "ports/bifrost_sr.h"
#include "ports/bifrost_verify.h"
#include "ports/common.h"

using Microsoft::WRL::ComPtr;
using namespace aco;
extern "C" IMAGE_DOS_HEADER __ImageBase;
namespace port {
extern const size_t execute, resize1, current_index;
}
namespace bifrost {
namespace {
const GUID session_tag{0x4266010b, 0xa117, 0x43a1, {0xb9, 0x41, 0xad, 0x64, 0x23, 0x04, 0x31, 0xc9}};
const GUID eye_tag{0x276e3ecd, 0x1f80, 0x4042, {0xb4, 0x73, 0xda, 0xf3, 0x0c, 0x40, 0xdf, 0x22}};
const GUID frame_tag{0x4266010b, 0xa117, 0x43a1, {0xb9, 0x41, 0xad, 0x64, 0x23, 0x04, 0x31, 0xca}};
const GUID composite_tag{0x4266010b, 0xa117, 0x43a1, {0xb9, 0x41, 0xad, 0x64, 0x23, 0x04, 0x31, 0xcb}};
const GUID pair_tag{0x4266010b, 0xa117, 0x43a1, {0xb9, 0x41, 0xad, 0x64, 0x23, 0x04, 0x31, 0xcc}};
struct Pair {
  UINT64 left_serial{}, right_scene{}, right_target{};
};
struct Composite {
  UINT64 scene, target;
};
std::mutex handoff;
const std::wstring& ini_file() {
  static const auto ini = [] {
    wchar_t file[MAX_PATH]{};
    GetModuleFileNameW(reinterpret_cast<HMODULE>(&__ImageBase), file, MAX_PATH);
    std::wstring path(file);
    return path.substr(0, path.find_last_of(L"\\/") + 1) + PORT_WNAME L".ini";
  }();
  return ini;
}
// Preserve submission ordering when an engine batch is split around TAA.
std::recursive_mutex submissions;
struct Extent {
  UINT width{}, height{};
};
struct FeatureDesc {
  UINT width{}, height{}, render_width{}, render_height{};
  DXGI_FORMAT format{};
  unsigned eyes = 1;
  bool hdr10 = false;
  bool operator==(const FeatureDesc&) const = default;
};
using CreateFeature = NVSDK_NGX_Result (*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*,
                                           NVSDK_NGX_Handle**);
using Parameters = NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter**);
using Destroy = NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter*);
using ReleaseFeature = NVSDK_NGX_Result (*)(NVSDK_NGX_Handle*);
template <class Fn>
Fn ngx_proc(const char* name) {
  const auto dll = ngx::core_module();
  return dll ? reinterpret_cast<Fn>(GetProcAddress(dll, name)) : nullptr;
}

// Reloads change the effective switch only when its configured value changes.
struct Toggle {
  bool value{}, configured{}, down{};
  int key{};
  void read(const wchar_t* section, const wchar_t* default_key, bool initial) {
#if defined(PORT_MIRAGE)
    constexpr UINT missing = 0;  // without an ini nothing is on
#else
    constexpr UINT missing = 1;
#endif
    bool next = option(section, L"enabled", missing) != 0;
    if (initial || configured != next) value = next;
    configured = next;
    auto name = option_text(section, L"toggle_key", default_key);
    key = aco::function_key(std::wstring_view(name));
  }
  void poll() {
    bool pressed = key && (GetAsyncKeyState(key) & 0x8000);
    if (pressed && !down) value = !value;
    down = pressed;
  }
};

thread_local bool in_present = false;
// The swapchain's own Present, outside Bifrost's hook (any thread).
HRESULT real_present(IDXGISwapChain* chain, UINT interval, UINT flags);

// Owned by the swapchain. Holding its queue and device does not keep the
// swapchain alive.
class Session final : public IUnknown {
 public:
  Session(ID3D12CommandQueue* q, std::unique_ptr<Pacer> paced) : pacer(std::move(paced)), queue(q) {
    fg_switch.read(L"fg", L"F9", true);
    sr_switch.read(L"upscaler", L"F10", true);
    enable_sr(q, sr_switch.value);
    hudless = option(L"fg", L"hudless", 1) && !option(L"upscaler", L"compare", 0);
    verify = GetPrivateProfileIntW(L"fg", L"verify", 0, ini_file().c_str()) != 0;
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != __uuidof(IUnknown)) return E_NOINTERFACE;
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
  template <class Resize>
  HRESULT resize(IDXGISwapChain* chain, Resize&& resize_buffers) {
    std::lock_guard guard(lock);
    const int64_t start = now_us();
    ComPtr<ID3D12Device> owner;
    queue->GetDevice(IID_PPV_ARGS(&owner));
    const auto removed = [&] { return owner ? owner->GetDeviceRemovedReason() : S_OK; };
    // Our lists on the game's queue read the pacer's buffers, so they come first. A game may take a failure here for a lost card
    // and quit, so this waits long, and fails only when nothing can be released safely.
    if (!drain(true) || !stereo.drain() || (pacer && !pacer->release_buffers())) {
      ACO_LOG("Bifrost: RESIZE REFUSED after %lld ms: the GPU isn't done with the old buffers. The game gets DXGI_ERROR_DEVICE_RESET "
              "(the device says 0x%08lx)", (now_us() - start) / 1000, removed());
      return DXGI_ERROR_DEVICE_RESET;
    }
    const int64_t waited = now_us() - start;
    HRESULT hr = resize_buffers();
    {
      DXGI_SWAP_CHAIN_DESC d{};
      chain->GetDesc(&d);
      ACO_LOG("Bifrost: swapchain resized to %ux%u, format %d: 0x%08lx, %lld ms after waiting %lld ms%s", d.BufferDesc.Width, d.BufferDesc.Height,
              int(d.BufferDesc.Format), hr, (now_us() - start - waited) / 1000, waited / 1000, FAILED(removed()) ? "; the device is lost" : "");
    }
    if (SUCCEEDED(hr)) {
      DXGI_SWAP_CHAIN_DESC d{};
      ComPtr<ID3D12Device> dev;
      if (SUCCEEDED(chain->GetDesc(&d)) &&
          SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&dev))))
        display_size(dev.Get(), d.BufferDesc.Width, d.BufferDesc.Height);
      reset_history = true;
      stereo.invalidate();
      // GetBuffer of the present thread's swapchain comes back here, and the lock is held.
      dual::backbuffers(chain, queue.Get(), !pacer ? dual::GetBackbuffer{} : [&](UINT i, ID3D12Resource** out) {
        return pacer->get_buffer(chain, i, IID_PPV_ARGS(out));
      });
      frame_metrics_swapchain();
      refresh_checked = false;
      period = {};
      next_flip = {};
    }
    return hr;
  }
  Pacer* pacing() const { return pacer.get(); }
  HRESULT buffer(IDXGISwapChain* chain, UINT index, REFIID iid, void** out) {
    std::lock_guard guard(lock);
    return pacer->get_buffer(chain, index, iid, out);
  }
  // Fullscreen flip-model chains expose the current physical buffer to D3D12.
  // Queue both copies around the extra flip so the second present carries the untouched real frame.
  template <class Flip>
  HRESULT present(IDXGISwapChain* chain, UINT interval, UINT flags, Flip&& show) {
    std::lock_guard guard(lock);
    if (flags & DXGI_PRESENT_TEST) return show();
    clock_present(queue.Get());
    timing::frame();
    timing::Scope timed(timing::Site::present);
    const int64_t arrive = now_us();
    // Every present made on this thread, for Quiver's HUD (core/frame_metrics.h); the present
    // thread reports its own (Pacer::show).
    FrameKind kind = FrameKind::alone;
    auto flip = [&] {
      const int64_t call = now_us();
      const HRESULT hr = [&] {
        timing::Scope timed_flip(timing::Site::flip);
        return show();
      }();
      frame_metrics_present(kind, arrive, call, now_us());
      return hr;
    };
    if (!pacer && (flags & (DXGI_PRESENT_DO_NOT_WAIT | DXGI_PRESENT_RESTART))) return flip();
    if (pacer)
      pacer->trace_poll();
    else
      trace::poll([this] { drain(); }, nullptr);
    replay::present();
    hud_capture_present();
    finish_sr_frame(queue.Get());
    controls();
    if (dual::enabled()) marker_targets_frame(track_markers);
    if (pacer) return paced(chain, interval, flags, arrive);
    if ((!fg_switch.value || eye::enabled()) && !eye::alternating() && !dual::enabled()) {
      const int event = trace::begin('N', 0, arrive, 0, 1, 0, 0);
      const int64_t call = now_us();
      const auto hr = flip();
      trace::end(event, call, now_us());
      return hr;
    }
    Scene scene;
    Pair pair{};
    {
      std::lock_guard handoff_guard(handoff);
      if (dual::enabled()) {
        UINT n = sizeof(pair);
        queue->GetPrivateData(pair_tag, &n, &pair);
      }
      scene = recorded_scene(queue.Get());
    }
    if (dual::enabled()) {
      bool fresh = dual::healthy() && pair.left_serial && pair.left_serial == scene.info.serial && scene.info.serial != seen;
      if (!stereo.present(chain, queue.Get(), -1, fresh ? pair.right_target : 0)) stereo_system_cursor(nullptr);
      seen = scene.info.serial;
      note_pairs(chain, {});
      return flip();
    }
    if (eye::alternating()) {
      bool fresh = scene.info.serial && scene.info.serial != seen;
      if (!stereo.present(chain, queue.Get(), fresh ? scene.info.eye : -1)) stereo_system_cursor(nullptr);
      seen = scene.info.serial;
      if (fresh) {
        int next = 1 - scene.info.eye;
        queue->SetPrivateData(eye_tag, sizeof(next), &next);
      }
      return flip();
    }
    if (!scene.info.serial || scene.info.serial == seen || !scene.motion || !scene.depth) {
      reset_history = true;
      rate.cancel();
      return flip();
    }
    seen = scene.info.serial;
    ComPtr<IDXGISwapChain3> sc;
    ComPtr<ID3D12Resource> bb;
    if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&sc))) ||
        FAILED(sc->GetBuffer(sc->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb))))
      return flip();
    auto bd = bb->GetDesc();
    FeatureDesc wanted{UINT(bd.Width), bd.Height, scene.info.width, scene.info.height, bd.Format};
    const Backend backend = fg_backend();
    if (backend == Backend::none) return flip();
    if (wanted != last || backend != fg_kind) prepare(wanted, backend);
    if (!fg_ready(1) || !sets[0].real[0] || !sets[0].generated[0][0] || !begin()) return flip();
    auto camera = camera_from(scene.info.camera, true);
    if (!camera.ok) {
      list->Close();
      reset_history = true;
      return flip();
    }
    const bool check = verify && !reset_history && (frame_id % 60 == 0) && verifier.begin(list.Get(), sets[0].real[0].Get());
    transition(list.Get(), bb.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(list.Get(), sets[0].real[0].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
               D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyResource(sets[0].real[0].Get(), bb.Get());
    transition(list.Get(), sets[0].real[0].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(list.Get(), bb.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    ngx::Params p(raw_params[0]);
    const bool use_hudless = hudless && scene.output && scene.output->GetDesc().Format == bd.Format;
    ++frame_id;
    begin_fg(p, sets[0].real[0].Get(), scene, camera, wanted, use_hudless);
    rate.frame(period.count() ? 1e9 / double(period.count()) : 0, std::exchange(own_wait, {}));
    const UINT generated_count = rate.count() - 1;
    if (fg_kind == Backend::dlss) p.set(NVSDK_NGX_DLSSG_Parameter_MultiFrameCount, generated_count);
    const bool insert = !reset_history;
    bool flipped = false;
    for (unsigned i = 1; i <= generated_count; ++i) {
      const char* result = "";
      const bool ok = evaluate_fg(p, 0, i, sets[0].real[0].Get(), sets[0].generated[0][0].Get(), scene, camera, wanted,
                                  use_hudless, result);
      if (i == 1 && (frame_id <= 3 || frame_id % 300 == 0))
        ACO_LOG(
            "Bifrost: FG evaluate #%u [%s] %s (%ux), jitter %.3f %.3f, camera %.2f %.2f %.2f, real %u generated %u, "
            "HUD-less %d",
            frame_id, backend_name(fg_kind), result, generated_count + 1, scene.info.jitter[0], scene.info.jitter[1],
            camera.pos[0], camera.pos[1], camera.pos[2], real_presents, generated_presents, use_hudless);
      if (!ok) {
        list->Close();
        reset_history = true;
        if (!flipped) return flip();
        if (!begin()) return DXGI_ERROR_DEVICE_RESET;
        break;
      }
      bool sample = check && i == 1 + frame_id / 60 % generated_count;
      if (sample) verifier.finish(list.Get(), sets[0].generated[0][0].Get(), sets[0].real[0].Get());
      if (insert) copy_to_buffer(bb.Get(), sets[0].generated[0][0].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      if (!submit()) return DXGI_ERROR_DEVICE_RESET;
      slots[current].scene[0] = scene;
      if (sample && wait_for(submitted)) verifier.report(i, generated_count + 1);
      reset_history = false;
      if (insert) {
        pace(chain);
        const int event = trace::begin('G', frame_id, arrive, int(i), int(generated_count + 1), period.count() / 1000, 0);
        const int64_t call = now_us();
        kind = FrameKind::generated;
        auto extra = flip();
        kind = FrameKind::alone;
        trace::end(event, call, now_us());
        if (extra != S_OK) {
          reset_history = true;
          return extra;
        }
        ++generated_presents;
        flipped = true;
        bb.Reset();
        if (FAILED(sc->GetBuffer(sc->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb)))) return DXGI_ERROR_DEVICE_RESET;
      }
      if ((insert || i < generated_count) && !begin()) return DXGI_ERROR_DEVICE_RESET;
    }
    if (flipped) {
      copy_to_buffer(bb.Get(), sets[0].real[0].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      if (!submit()) return DXGI_ERROR_DEVICE_RESET;
    }
    pace(chain);
    ++real_presents;
    const int event = trace::begin('R', frame_id, arrive, 0, int(generated_count + 1), period.count() / 1000, 0);
    const int64_t call = now_us();
    kind = flipped ? FrameKind::real : FrameKind::alone;
    const auto hr = flip();
    trace::end(event, call, now_us());
    return hr;
  }

 private:
  // Present thread (Pacer): the game's frame is in Bifrost's backbuffer; its generated frames and
  // the real one are presented by the pacer while this thread returns to the game.
  HRESULT paced(IDXGISwapChain* chain, UINT interval, UINT flags, int64_t arrive) {
    dual::Internal internal;
    HRESULT hr = S_OK;
    const Frame frame = collect(chain);
    const bool generated = fg_switch.value && !(flags & (DXGI_PRESENT_DO_NOT_WAIT | DXGI_PRESENT_RESTART)) &&
                           generate(chain, interval, flags, arrive, frame, hr);
    if (!generated) {
      rate.cancel();
      continued = false;
      hr = pacer->present_now(chain, interval, flags, arrive, frame.pair ? frame.image[1] : nullptr,
                              dual::enabled() ? &frame.display : nullptr);
      // 3D: a single frame that wasn't drawn for both eyes, or whose inputs are missing, is shown alone. The cap stays for
      // up to 30 of them, so that one repeated pair doesn't disturb the cadence (as in Origins).
      if (fg_switch.value && dual::enabled() && last_release && ++missed <= 30)
        hold_to_cap(target_rate(chain));
      else
        last_release = 0;
      own_wait = {};
    }
    pacer->advance(chain);
    if (dual::enabled()) note_pairs(chain, frame);
    return hr;
  }
  // The frame to present: the finished pictures, and per eye what the generator needs.
  struct Frame {
    Scene eyes[2];
    ID3D12Resource* image[2]{};
    bool pair{};    // both eyes were drawn; else image[0] is shown to both (menus, loading) or it is 2D
    bool inputs{};  // every eye has motion, depth and a camera of this frame
    EyePack::Display display{};
  };
  Frame collect(IDXGISwapChain* chain) {
    Frame f;
    Scene scene;
    Pair pair{};
    {
      std::lock_guard handoff_guard(handoff);
      if (dual::enabled()) {
        UINT n = sizeof(pair);
        queue->GetPrivateData(pair_tag, &n, &pair);
      }
      scene = recorded_scene(queue.Get());
    }
    guides::Eye given[2];
    if (guides::wanted()) guides::take(given);
    const bool fresh = scene.info.serial && scene.info.serial != seen;
    f.image[0] = pacer->game_buffer();
    if (dual::enabled() && f.image[0]) {
      auto* right = dual::other(f.image[0]);
      f.pair = dual::healthy() && fresh && pair.left_serial == scene.info.serial && right != f.image[0] &&
               reinterpret_cast<UINT64>(right) == pair.right_target;
      if (f.pair) f.image[1] = right;
      f.display = pack.display(chain, f.image[0]->GetDesc().Height, colour_of(chain, f.image[0]->GetDesc().Format) == Colour::hdr10);
    }
    if (!guides::supported) {
      f.inputs = fresh && scene.motion && scene.depth;
      f.eyes[0] = scene;
    } else if (fresh && scene.info.camera.valid && (f.pair || !dual::enabled())) {
      f.inputs = given[0].call && (!f.pair || given[1].call == given[0].call);
      for (int i = 0; i < (f.pair ? 2 : 1) && f.inputs; ++i) {
        auto& eye = f.eyes[i];
        eye.info = scene.info;
        eye.info.width = given[i].width;
        eye.info.height = given[i].height;
        std::copy(std::begin(given[i].jitter), std::end(given[i].jitter), eye.info.jitter);
        eye.info.motion_jittered = given[i].motion_jittered;
        eye.info.depth_inverted = given[i].depth_inverted;
        eye.motion = given[i].motion;
        eye.depth = given[i].depth;
        eye.output = given[i].picture;
        eye::move_camera(eye.info, i);
        if (given[i].reset) reset_history = true;  // the game says so: a cut, a teleport
      }
    }
    if (f.inputs || !guides::supported || !fg_switch.value) starved = 0;  // nothing is captured while it is off
    else if (fresh) ++starved;
    if (f.inputs || dual::enabled()) seen = scene.info.serial;
    return f;
  }
  // Holds the game to target / multiplier real frames per second, so that all presents fit the target.
  void hold_to_cap(double target) {
    const double cap = limit ? rate.cap(target) : 0;
    const int64_t now = now_us();
    if (cap > 0 && last_release) {
      const int64_t next = last_release + int64_t(1e6 / cap);
      if (next > now && next - now < 100000) {
        wait_until(next);
        const int64_t waited = now_us() - now;
        own_wait += std::chrono::microseconds(waited);
        pacer->game_waited(waited);
      }
    }
    last_release = now_us();
  }
  bool generate(IDXGISwapChain* chain, UINT interval, UINT flags, int64_t arrive, const Frame& frame, HRESULT& hr) {
    auto* proxy = frame.image[0];
    if (!frame.inputs || !proxy) {
      reset_history = true;
      return false;
    }
    const Scene& scene = frame.eyes[0];
    const unsigned eyes = frame.pair ? 2 : 1;
    const auto bd = proxy->GetDesc();
    const Colour colour = colour_of(chain, bd.Format);
    FeatureDesc wanted{UINT(bd.Width), bd.Height, scene.info.width, scene.info.height, bd.Format, eyes, colour == Colour::hdr10};
    // [fg] backend, resolved per frame (bifrost_backend.cpp): a change recreates the feature.
    const Backend kind = fg_backend();
    if (kind == Backend::none || colour == Colour::other || (kind != Backend::dlss && (eyes == 2 || wanted.hdr10))) {
      if (kind != Backend::none && colour != Colour::sdr && !std::exchange(format_refused, true))
        ACO_LOG("Bifrost: frame generation is off in HDR: %s", colour == Colour::other ? "scRGB" : "only DLSS runs there");
      reset_history = true;
      return false;
    }
    if (wanted != last || kind != fg_kind) {
      // The present queue may still read the sets that prepare() releases.
      if (!pacer->settle()) {
        reset_history = true;
        return false;
      }
      prepare(wanted, kind);
    }
    if (!fg_ready(eyes) || !sets[1].real[eyes - 1] || !begin()) return false;
    CamOut camera[2];
    for (unsigned e = 0; e < eyes; ++e) {
      camera[e] = camera_from(frame.eyes[e].info.camera, true);
      if (camera[e].ok) continue;
      list->Close();
      reset_history = true;
      return false;
    }
    const int s = int(fg_frames & 1);
    auto& set = sets[s];
    // The job that read this set two frames ago has presented; its copies precede the evaluation.
    // Waiting here is the GPU (or the display) not keeping up with the game, so unlike the limiter it
    // stays in the frame's work for count=auto.
    if (!pacer->join(1)) {  // a job that reads this set hasn't run yet, so guard_set can't know when it is free
      list->Close();
      reset_history = true;
      return false;
    }
    pacer->guard_set(s);
    const bool check = verify && eyes == 1 && !reset_history && (frame_id % 60 == 0) && pacer->join(0) &&
                       verifier.begin(list.Get(), sets[1 - s].real[0].Get());
    const int stamp = pacer->stamp_slot();
    pacer->stamp(list.Get(), stamp, 0);
    Pacer::Job job;
    ngx::Params p[2]{ngx::Params(raw_params[0]), ngx::Params(raw_params[1])};
    bool use_hudless[2]{};
    ++frame_id;
    for (unsigned e = 0; e < eyes; ++e) {
      auto* real = set.real[e].Get();
      transition(list.Get(), frame.image[e], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
      transition(list.Get(), real, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
      list->CopyResource(real, frame.image[e]);
      transition(list.Get(), real, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      transition(list.Get(), frame.image[e], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
      const auto& output = frame.eyes[e].output;
      if (hudless && output) {
        const auto od = output->GetDesc();
        use_hudless[e] = od.Format == bd.Format && od.Width == bd.Width && od.Height == bd.Height;
      }
      job.real[e] = real;
    }
    // Both eyes with the interface in the picture, or both without: never one of each.
    if (eyes == 2) use_hudless[0] = use_hudless[1] = use_hudless[0] && use_hudless[1];
    for (unsigned e = 0; e < eyes; ++e) begin_fg(p[e], job.real[e], frame.eyes[e], camera[e], wanted, use_hudless[e]);
    const double target = target_rate(chain);
    rate.frame(target, std::exchange(own_wait, {}));
    const UINT multiplier = rate.count(), generated_count = multiplier - 1;
    if (fg_kind == Backend::dlss)
      for (unsigned e = 0; e < eyes; ++e) p[e].set(NVSDK_NGX_DLSSG_Parameter_MultiFrameCount, generated_count);
    job.chain = chain;
    job.interval = interval;
    job.flags = flags;
    job.fence = fence.Get();
    job.pair = dual::enabled();
    job.display = frame.display;
    job.multiplier = multiplier;
    job.set = s;
    job.stamp = stamp;
    job.arrive = arrive;
    job.frame = ++fg_frames;
    job.continued = continued;
    unsigned done = 0;
    for (unsigned i = 1; i <= generated_count; ++i) {
      const char* result = "";
      bool ok = true;
      // One command list for both eyes: a pair has the same place between the same two frames, or isn't shown.
      for (unsigned e = 0; e < eyes && ok; ++e) {
        auto* out = set.generated[i - 1][e].Get();
        ok = evaluate_fg(p[e], e, i, job.real[e], out, frame.eyes[e], camera[e], wanted, use_hudless[e], result);
        job.generated[i - 1][e] = out;
        if (i == 1 && (frame_id <= 3 || frame_id % 300 == 0))
          ACO_LOG(
              "Bifrost: FG evaluate #%u%s [%s] %s (%ux), jitter %.3f %.3f, camera %.2f %.2f %.2f, real %u generated %u, "
              "HUD-less %d%s",
              frame_id, eyes == 1 ? "" : e ? " right" : " left", backend_name(fg_kind), result, multiplier,
              frame.eyes[e].info.jitter[0], frame.eyes[e].info.jitter[1], camera[e].pos[0], camera[e].pos[1],
              camera[e].pos[2], real_presents, generated_presents, use_hudless[e], reset_history ? ", history restarted" : "");
      }
      if (!ok) {
        list->Close();
        reset_history = true;
        if (i == 1) return false;
        break;
      }
      if (i == 1) pacer->stamp(list.Get(), stamp, 1);
      const bool sample = check && i == 1 + frame_id / 60 % generated_count;
      if (sample) verifier.finish(list.Get(), set.generated[i - 1][0].Get(), set.real[0].Get());
      if (!submit()) {
        hr = DXGI_ERROR_DEVICE_RESET;
        return true;
      }
      slots[current].scene[0] = frame.eyes[0];
      slots[current].scene[1] = frame.eyes[1];
      job.ready[i - 1] = submitted;
      ++done;
      if (sample && wait_for(submitted)) verifier.report(i, generated_count + 1);
      if (i < generated_count && !begin()) {
        hr = DXGI_ERROR_DEVICE_RESET;
        return true;
      }
    }
    job.real_ready = job.ready[0];
    // The evaluation after a reset only starts DLSS-G's history: show the real frame alone.
    job.generated_count = reset_history ? 0 : done;
    // An evaluation that failed partway leaves the history open, so the next frame starts it again.
    reset_history = done < generated_count;
    generated_presents += job.generated_count;
    ++real_presents;
    pacer->enqueue(job);
    continued = true;
    missed = 0;
    hr = pacer->status();
    hold_to_cap(target);
    return true;
  }
  // What the generator is given: SDR, or HDR10 as it is. DLSS-G takes HDR only in PQ, so scRGB would have to be converted;
  // Mirage writes that only with a frame generator of its own.
  enum class Colour { sdr, hdr10, other };
  static Colour colour_of(IDXGISwapChain* chain, DXGI_FORMAT format) {
    const auto space = aco::fg_color::space(chain, format);
    if (!aco::fg_color::is_hdr(space)) return Colour::sdr;
    return aco::fg_color::supported(space, format) && !aco::fg_color::needs_pq(space, format) ? Colour::hdr10 : Colour::other;
  }
  // The line Quiver shows for "Frame Generation in 3D", as Origins has it (stereo.cpp): on, or why not. At most 48
  // bytes for Quiver; the log can say more. Valhalla has no frame generation in 3D and says nothing.
  void note_pairs(IDXGISwapChain* chain, const Frame& frame) {
    if (!guides::supported) return;
    const char *shown = "on", *logged = "on";
    if (!pacer || !guides::wanted()) {
      const bool thread = option(L"fg", L"present_thread", 1) != 0;
      shown = !fg_switch.value ? "off" : thread ? "off: restart the game to turn it on" : "off: turn Present thread on";
      logged = !fg_switch.value ? "off" : thread ? "off: it starts the next time the game does" : "off: it needs [fg] present_thread=1";
    } else if (!fg_switch.value) {
      shown = logged = "off";
    } else if (fg_backend() == Backend::fsr) {
      shown = "off: set Frame generator to DLSS";
      logged = "off: the FSR generator doesn't run in 3D";
    } else if (fg_backend() == Backend::none) {
      shown = logged = "off: DLSS Frame Generation isn't available";
    } else if (frame.image[0] && colour_of(chain, frame.image[0]->GetDesc().Format) == Colour::other) {
      shown = "off: not with this kind of HDR";
      logged = "off: the game's HDR picture is in scRGB, not HDR10";
    } else if (starved >= 60) {
      shown = "off: set the game's upscaler to DLSS";
      logged = "off: it needs the motion and depth of the game's own DLSS, and the game isn't using that";
    } else if (last.eyes == 2 && !fg_ready(2)) {
      shown = logged = "off: DLSS Frame Generation didn't start";
    }
    if (pairs_note == logged) return;
    pairs_note = logged;
    ACO_LOG("Bifrost: Frame Generation in 3D: %s", logged);
    quiver_readout(quiver_sdk(), "fg.stereo", shown);
  }
  // Presents per second to aim for: [fg] target_hz, else the display's refresh.
  double target_rate(IDXGISwapChain* chain) {
    if (!refresh_checked) {
      refresh_checked = true;
      display_hz = target_hz ? target_hz : refresh_rate(chain);
      ACO_LOG("Bifrost: frame generation targets %u presents per second", display_hz);
    }
    return display_hz;
  }
  static UINT refresh_rate(IDXGISwapChain* chain) {
    ComPtr<IDXGIOutput> output;
    DXGI_OUTPUT_DESC output_desc{};
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (SUCCEEDED(chain->GetContainingOutput(&output)) && SUCCEEDED(output->GetDesc(&output_desc)) &&
        EnumDisplaySettingsW(output_desc.DeviceName, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1 &&
        mode.dmDisplayFrequency <= 1000)
      return mode.dmDisplayFrequency;
    return 0;
  }
  using Clock = std::chrono::steady_clock;
  bool fg_ready(unsigned eyes) const {
    return fg_kind == Backend::dlss ? features[eyes - 1] != nullptr : fg_kind == Backend::fsr && fsr_fg.ready();
  }
  // Per real frame and eye, before the evaluations: DLSS-G's parameters, or FSR's frame interval. frame_id is DLSS-G's
  // frame ID, the same for both eyes, and FSR's: one per real frame; a gap resets its history.
  void begin_fg(ngx::Params& p, ID3D12Resource* real, const Scene& scene, CamOut& camera, const FeatureDesc& wanted,
                bool use_hudless) {
    if (fg_kind == Backend::dlss) {
      fg_params(p, real, scene, camera, wanted, use_hudless);
      return;
    }
    const auto now = Clock::now();
    fsr_ms = fsr_previous.time_since_epoch().count()
                 ? std::chrono::duration<float, std::milli>(now - fsr_previous).count()
                 : 16.667f;
    if (reset_history || fsr_ms > 250.f) fsr_ms = 16.667f;
    fsr_previous = now;
  }
  // One generated frame (DLSS-G's MultiFrameIndex i, or FSR 3.1's single interpolated frame) into out.
  bool evaluate_fg(ngx::Params& p, unsigned eye, unsigned i, ID3D12Resource* real, ID3D12Resource* out, const Scene& scene,
                   const CamOut& camera, const FeatureDesc& wanted, bool use_hudless, const char*& text) {
    if (fg_kind == Backend::dlss) {
      p.set(NVSDK_NGX_DLSSG_Parameter_MultiFrameIndex, i);
      p.set(NVSDK_NGX_DLSSG_Parameter_OutputInterpolated, out);
      const auto r = evaluate(list.Get(), features[eye], p.get(), nullptr);
      text = ngx::result_str(r);
      return NVSDK_NGX_SUCCEED(r);
    }
    fsr::FrameInputs in;
    in.real = real;
    in.real_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    in.hudless = use_hudless ? scene.output.Get() : nullptr;
    in.hudless_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    in.depth = scene.depth.Get();
    in.motion = scene.motion.Get();
    in.output = out;
    in.output_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    in.render_width = wanted.render_width;
    in.render_height = wanted.render_height;
    in.jitter[0] = scene.info.jitter[0];
    in.jitter[1] = scene.info.jitter[1];
    in.near_z = camera.near_z;
    in.far_z = camera.far_z;
    in.fov = camera.fov;
    in.ms = fsr_ms;
    in.reset = reset_history;
    in.frame = frame_id;
    const bool ok = fsr_fg.dispatch(list.Get(), in);
    text = ok ? "ok" : "failed";
    return ok;
  }
  void fg_params(ngx::Params& p, ID3D12Resource* real, const Scene& scene, CamOut& camera,
                 const FeatureDesc& wanted, bool use_hudless) {
    p.reset();
    p.set(NVSDK_NGX_DLSSG_Parameter_Backbuffer, real);
    if (use_hudless) {
      p.set(NVSDK_NGX_DLSSG_Parameter_HUDLess, scene.output.Get());
      p.set(NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectWidth, wanted.width);
      p.set(NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectHeight, wanted.height);
    }
    p.set(NVSDK_NGX_DLSSG_Parameter_Depth, scene.depth.Get());
    p.set(NVSDK_NGX_DLSSG_Parameter_MVecs, scene.motion.Get());
    p.set(NVSDK_NGX_DLSSG_Parameter_ClipToCameraView, static_cast<void*>(camera.clip_to_view));
    p.set(NVSDK_NGX_DLSSG_Parameter_CameraViewToClip, static_cast<void*>(camera.view_to_clip));
    p.set(NVSDK_NGX_DLSSG_Parameter_ClipToPrevClip, static_cast<void*>(camera.clip_to_prev));
    p.set(NVSDK_NGX_DLSSG_Parameter_PrevClipToClip, static_cast<void*>(camera.prev_to_clip));
    static float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    p.set(NVSDK_NGX_DLSSG_Parameter_ClipToLensClip, static_cast<void*>(identity));
    set_camera_basis(p, camera);
    p.set(NVSDK_NGX_DLSSG_Parameter_MvecScaleX, float(wanted.render_width));
    p.set(NVSDK_NGX_DLSSG_Parameter_MvecScaleY, float(wanted.render_height));
    p.set(NVSDK_NGX_DLSSG_Parameter_JitterOffsetX, scene.info.jitter[0]);
    p.set(NVSDK_NGX_DLSSG_Parameter_JitterOffsetY, scene.info.jitter[1]);
    p.set(NVSDK_NGX_DLSSG_Parameter_MvecInvalidValue, 1.17549435e-38f);
    if (scene.info.motion_jittered) p.set(NVSDK_NGX_DLSSG_Parameter_MvecJittered, 1u);
    p.set(NVSDK_NGX_DLSSG_Parameter_LinearizedDepth_Scale, 1.0f);
    p.set(NVSDK_NGX_DLSSG_Parameter_LinearizedDepth_NearFarPartition, 600.0f);
    p.set(NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID, frame_id);
    p.set(NVSDK_NGX_DLSSG_Parameter_ColorBuffersHDR, unsigned(wanted.hdr10));
    p.set(NVSDK_NGX_DLSSG_Parameter_DepthInverted, unsigned(scene.info.depth_inverted));
    p.set(NVSDK_NGX_DLSSG_Parameter_CameraMotionIncluded, 1u);
    p.set(NVSDK_NGX_DLSSG_Parameter_Reset, unsigned(reset_history));
    p.set(NVSDK_NGX_DLSSG_Parameter_MVecsSubrectWidth, wanted.render_width);
    p.set(NVSDK_NGX_DLSSG_Parameter_MVecsSubrectHeight, wanted.render_height);
    p.set(NVSDK_NGX_DLSSG_Parameter_DepthSubrectWidth, wanted.render_width);
    p.set(NVSDK_NGX_DLSSG_Parameter_DepthSubrectHeight, wanted.render_height);
    p.set(NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectWidth, wanted.width);
    p.set(NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectHeight, wanted.height);
    p.set(NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectWidth, wanted.width);
    p.set(NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectHeight, wanted.height);
  }
  void controls() {
    const bool old_fg = fg_switch.value, old_sr = sr_switch.value;
    auto now = GetTickCount64();
    if (now >= next_poll) {
      next_poll = now + 1000;
      fg_switch.read(L"fg", L"F9", false);
      sr_switch.read(L"upscaler", L"F10", false);
      sr_preset(option_text(L"upscaler", L"preset", L"M"));
      read_backend_options();
      scale_poll();
      if (dual::enabled()) track_markers = option(L"stereo", L"markers", 1) != 0;
      UINT target = option(L"fg", L"target_hz", 0);
      if (!target) target = option(L"fg", L"present_hz", 0);
      if (target != target_hz) {
        target_hz = target;
        refresh_checked = false;
        next_flip = {};
        period = {};
        rate.cancel();
      }
      hudless = option(L"fg", L"hudless", 1) && !option(L"upscaler", L"compare", 0);
      limit = option(L"fg", L"limit", 1) != 0;
      verify = option(L"fg", L"verify", 0) != 0;
      if (driver_limit) configure_rate();
    }
    scale_guard();
    if (!eye::enabled() || (guides::supported && dual::enabled())) fg_switch.poll();
    guides::run(fg_switch.value);
    sr_switch.poll();
    if (sr_switch.value != old_sr) {
      enable_sr(queue.Get(), sr_switch.value);
      ACO_LOG("Bifrost: super resolution %s", sr_switch.value ? "on" : "off");
    }
    if (fg_switch.value != old_fg) {
      rate.cancel();
      next_flip = {};
      ACO_LOG("Bifrost: frame generation %s", fg_switch.value ? "on" : "off");
    }
    if (fg_switch.value != old_fg || sr_switch.value != old_sr) reset_history = true;
  }
  void pace(IDXGISwapChain* chain) {
    if (!refresh_checked) {
      refresh_checked = true;
      UINT hz = target_hz;
      if (!hz) {
        ComPtr<IDXGIOutput> output;
        DXGI_OUTPUT_DESC output_desc{};
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        if (SUCCEEDED(chain->GetContainingOutput(&output)) && SUCCEEDED(output->GetDesc(&output_desc)) &&
            EnumDisplaySettingsW(output_desc.DeviceName, ENUM_CURRENT_SETTINGS, &mode))
          hz = mode.dmDisplayFrequency;
      }
      if (hz > 1 && hz <= 1000) period = std::chrono::nanoseconds(1000000000ull / hz);
      ACO_LOG("Bifrost: display cadence %u Hz", hz);
    }
    if (!period.count()) return;
    auto now = Clock::now();
    if (next_flip > now) {
      const auto before = now;
      std::this_thread::sleep_until(next_flip);
      now = Clock::now();
      own_wait += now - before;
    }
    next_flip = (now > next_flip + period ? now : next_flip) + period;
  }
  void prepare(const FeatureDesc& wanted, Backend kind) {
    last = wanted;
    if (!open_commands(kind)) return;
    if (!drain()) return;
    reset_history = true;
    for (auto& set : sets) set = {};
    for (auto& feature : features)
      if (feature) release(std::exchange(feature, nullptr));
    fsr_fg.release();
    fg_kind = kind;
    configure_rate();
    if (pacer) pacer->backend_label(kind == Backend::fsr ? "FSR FG" : wanted.eyes == 2 ? "DLSS-G for both eyes" : "DLSS-G");
    if (kind == Backend::fsr && !fsr::frame_format_supported(wanted.format)) {
      if (!format_refused) ACO_LOG("Bifrost: FSR frame generation: back buffer format %u is not an SDR format it takes "
                                   "(HDR); frames present normally", UINT(wanted.format));
      format_refused = true;
      return;
    }
    ComPtr<ID3D12Device> dev;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&dev)))) return;
    const unsigned set_count = pacer ? 2 : 1, outputs = pacer ? rate.capacity() - 1 : 1;
    for (unsigned k = 0; k < set_count; ++k) {
      for (unsigned e = 0; e < wanted.eyes; ++e) {
        if (FAILED(make_texture(dev.Get(), wanted.width, wanted.height, wanted.format, D3D12_RESOURCE_FLAG_NONE,
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, sets[k].real[e].GetAddressOf())))
          return;
        for (unsigned i = 0; i < outputs; ++i)
          if (FAILED(make_texture(dev.Get(), wanted.width, wanted.height, wanted.format,
                                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                  sets[k].generated[i][e].GetAddressOf())))
            return;
      }
    }
    if (kind == Backend::fsr) {
      // The FidelityFX context makes its pipelines here (DXIL through vkd3d-proton), on this thread.
      fsr_fg.create(dev.Get(), wanted.width, wanted.height, wanted.render_width, wanted.render_height, wanted.format);
      fsr_previous = {};
      return;
    }
    if (!begin()) return;
    // One generator per eye, each with its own history.
    NVSDK_NGX_Result result{};
    for (unsigned e = 0; e < wanted.eyes; ++e) {
      result = create_fg(wanted, e);
      if (NVSDK_NGX_FAILED(result)) break;
    }
    const auto closed = list->Close();
    if (SUCCEEDED(closed) && NVSDK_NGX_SUCCEED(result)) {
      ID3D12CommandList* commands[]{list.Get()};
      queue->ExecuteCommandLists(1, commands);
      signal();
    }
    ACO_LOG(
        "Bifrost: native FG create %ux%u -> %ux%u format %u%s on the "
        "presenting graphics queue%s: %s, list 0x%08lx",
        wanted.render_width, wanted.render_height, wanted.width, wanted.height, UINT(wanted.format),
        wanted.hdr10 ? " (HDR10)" : "", wanted.eyes == 2 ? ", one per eye" : "", ngx::result_str(result), closed);
  }
  NVSDK_NGX_Result create_fg(const FeatureDesc& wanted, unsigned eye) {
    ngx::Params p(raw_params[eye]);
    p.reset();
    p.set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
    p.set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
    p.set(NVSDK_NGX_Parameter_Width, wanted.width);
    p.set(NVSDK_NGX_Parameter_Height, wanted.height);
    p.set(NVSDK_NGX_DLSSG_Parameter_Width, wanted.width);
    p.set(NVSDK_NGX_DLSSG_Parameter_Height, wanted.height);
    p.set(NVSDK_NGX_DLSSG_Parameter_InternalWidth, wanted.render_width);
    p.set(NVSDK_NGX_DLSSG_Parameter_InternalHeight, wanted.render_height);
    p.set(NVSDK_NGX_DLSSG_Parameter_BackbufferFormat, UINT(wanted.format));
    p.set(NVSDK_NGX_DLSSG_Parameter_MultiFrameCount, rate.capacity() - 1);
    p.set(NVSDK_NGX_DLSSG_Parameter_DynamicResolution, 0u);
    return create(list.Get(), NVSDK_NGX_Feature_FrameGeneration, p.get(), &features[eye]);
  }

 private:
  ~Session() {
    drain();  // our lists on the game's queue read the pacer's buffers
    pacer.reset();
    for (auto* feature : features)
      if (feature) release(feature);
    for (auto* params : raw_params)
      if (params) destroy(params);
    fsr_fg.release();
  }
  // The command lists and fence (both backends), then NGX's entry points for DLSS-G. FSR 3.1 frame
  // interpolation makes one frame per real frame: its multiplier is at most 2.
  bool open_commands(Backend kind) {
    if (!fence) {
      ComPtr<ID3D12Device> dev;
      ComPtr<ID3D12Fence> f;
      if (FAILED(queue->GetDevice(IID_PPV_ARGS(&dev))) ||
          FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f))))
        return false;
      for (auto& slot : slots) {
        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator))) ||
            FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator.Get(), nullptr,
                                          IID_PPV_ARGS(&slot.commands))) ||
            FAILED(slot.commands->Close()))
          return false;
      }
      fence = f;
    }
    if (kind == Backend::fsr) {
      driver_limit = 2;
      return true;
    }
    if (raw_params[0]) {
      driver_limit = ngx_limit;
      return true;
    }
    evaluate = ngx_proc<decltype(evaluate)>("NVSDK_NGX_D3D12_EvaluateFeature");
    create = ngx_proc<CreateFeature>("NVSDK_NGX_D3D12_CreateFeature");
    release = ngx_proc<ReleaseFeature>("NVSDK_NGX_D3D12_ReleaseFeature");
    destroy = ngx_proc<Destroy>("NVSDK_NGX_D3D12_DestroyParameters");
    const auto alloc = ngx_proc<Parameters>("NVSDK_NGX_D3D12_AllocateParameters");
    if (!alloc || !create || !release || !destroy || !evaluate) {
      ACO_LOG("Bifrost: DLSS Frame Generation unavailable (no D3D12 NGX)");
      set_ngx_state(ngx_sr_state(), 0);
      return false;
    }
    auto caps = ngx_proc<Parameters>("NVSDK_NGX_D3D12_GetCapabilityParameters");
    NVSDK_NGX_Parameter* limits{};
    UINT maximum = 1;
    if (caps && NVSDK_NGX_SUCCEED(caps(&limits)) && limits) {
      ngx::Params(limits).get(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, &maximum);
      destroy(limits);
    }
    ngx_limit = driver_limit = std::clamp(maximum, 1u, 5u) + 1;
    for (auto& params : raw_params)
      if (NVSDK_NGX_FAILED(alloc(&params)) || !params) return false;
    return true;
  }
  void configure_rate() {
    bool automatic = option_text(L"fg", L"count", L"2") == L"auto";
    UINT high = std::clamp(automatic ? option(L"fg", L"count_max", 4) : option(L"fg", L"count", 2), 2u, driver_limit);
    UINT low = automatic ? std::clamp(option(L"fg", L"count_min", 2), 2u, high) : high;
    if (low == configured_low && high == rate.capacity()) return;
    if (features[0] && high != rate.capacity()) last = {};
    reset_history = true;
    configured_low = low;
    rate.configure(low, high);
    ACO_LOG("Bifrost: FG multiplier range %u..%u, driver maximum %u", low, high, driver_limit);
  }
  bool begin() {
    current = (current + 1) % slots.size();
    auto& slot = slots[current];
    if (!wait_for(slot.fence_value)) return false;
    for (auto& scene : slot.scene) scene = {};
    list = slot.commands;
    return SUCCEEDED(slot.allocator->Reset()) && SUCCEEDED(list->Reset(slot.allocator.Get(), nullptr));
  }
  bool submit() {
    if (FAILED(list->Close())) return false;
    ID3D12CommandList* batch[] = {list.Get()};
    queue->ExecuteCommandLists(1, batch);
    return signal();
  }
  void copy_to_buffer(ID3D12Resource* bb, ID3D12Resource* src, D3D12_RESOURCE_STATES state) {
    transition(list.Get(), src, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(list.Get(), bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyResource(bb, src);
    transition(list.Get(), bb, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
    transition(list.Get(), src, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
  }
  bool wait_for(UINT64 value) {
    if (!value || !fence) return true;
    auto done = fence->GetCompletedValue();
    return done != UINT64_MAX && (done >= value || SUCCEEDED(fence->SetEventOnCompletion(value, nullptr)));
  }
  // Without a limit, as before: a card that hangs is taken away in the end, and its fences then stand at the maximum.
  bool drain(bool tell = false) {
    if (tell && fence && fence->GetCompletedValue() < submitted) {
      if (const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr); event && SUCCEEDED(fence->SetEventOnCompletion(submitted, event))) {
        if (WaitForSingleObject(event, 2000) == WAIT_OBJECT_0) CloseHandle(event);
        else ACO_LOG("Bifrost: a resize has waited 2 s for the game's queue, and goes on waiting");
      }
    }
    return wait_for(submitted);
  }
  bool signal() {
    if (FAILED(queue->Signal(fence.Get(), submitted + 1))) {
      ACO_LOG("Bifrost: failed to signal the presentation queue fence");
      return false;
    }
    slots[current].fence_value = ++submitted;
    return true;
  }
  NVSDK_NGX_Result (*evaluate)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*,
                               void*){};
  StereoOutput stereo;
  VerifyFrames verifier;
  FrameRate rate;
  UINT target_hz{}, driver_limit{}, configured_low{};
  Toggle fg_switch, sr_switch;
  ULONGLONG next_poll{};
  bool verify{}, hudless{};
  bool track_markers = true;
  bool refresh_checked{};
  std::chrono::nanoseconds period{};
  Clock::time_point next_flip{};
  struct Slot {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> commands;
    Scene scene[2];
    UINT64 fence_value{};
  };
  std::array<Slot, 8> slots;
  size_t current{};
  // Real frame copies and DLSS-G outputs. The legacy path uses set 0 and one output; the present
  // thread alternates sets so the game queue can evaluate the next frame while the previous one is
  // still being presented.
  struct FgSet {
    ComPtr<ID3D12Resource> real[2];  // per eye
    ComPtr<ID3D12Resource> generated[Pacer::max_generated][2];
  };
  std::array<FgSet, 2> sets;
  UINT64 fg_frames{};
  bool continued{}, limit = true;
  int64_t last_release{};
  std::chrono::nanoseconds own_wait{};
  UINT display_hz{};
  bool reset_history = true;
  UINT frame_id{}, real_presents{}, generated_presents{};
  UINT64 seen{};
  std::atomic<ULONG> refs{1};
  std::mutex lock;
  std::unique_ptr<Pacer> pacer;
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> fence;
  UINT64 submitted{};
  NVSDK_NGX_Handle* features[2]{};  // per eye
  NVSDK_NGX_Parameter* raw_params[2]{};
  EyePack pack;  // the present thread draws the pairs; this one reads the options and the pointer for it
  unsigned missed{}, starved{};  // frames in a row: without a generated pair, and drawn without the game's DLSS
  const char* pairs_note{};
  Destroy destroy{};
  CreateFeature create{};
  ReleaseFeature release{};
  FeatureDesc last{};
  Backend fg_kind = Backend::none;
  UINT ngx_limit = 2;
  bool format_refused = false;
  fsr::FrameGen fsr_fg;
  Clock::time_point fsr_previous{};
  float fsr_ms = 16.667f;
};
Session* session_of(IDXGISwapChain* chain, ComPtr<IUnknown>& holder) {
  UINT n = sizeof(void*);
  if (FAILED(chain->GetPrivateData(session_tag, &n, holder.GetAddressOf())) || !holder) return nullptr;
  return static_cast<Session*>(holder.Get());
}
template <class Flip>
HRESULT on_present(IDXGISwapChain* chain, UINT interval, UINT flags, Flip&& flip) {
  // A DXGI implementation may implement Present via Present1 (or vice versa).

  ComPtr<IUnknown> session;
  UINT n = sizeof(void*);
  if (in_present || FAILED(chain->GetPrivateData(session_tag, &n, session.GetAddressOf())) || !session) return flip();
  in_present = true;
  HRESULT hr = static_cast<Session*>(session.Get())->present(chain, interval, flags, flip);
  in_present = false;
  return hr;
}
HRESULT WINAPI present(IDXGISwapChain* chain, UINT interval, UINT flags) {
  return on_present(chain, interval, flags,
                    [&] { return orig<decltype(present)>(chain, vt::SwapChain_Present)(chain, interval, flags); });
}
HRESULT real_present(IDXGISwapChain* chain, UINT interval, UINT flags) {
  const bool outer = in_present;
  in_present = true;
  const HRESULT hr = orig<decltype(present)>(chain, vt::SwapChain_Present)(chain, interval, flags);
  in_present = outer;
  return hr;
}
// With the present thread the game renders into Bifrost's backbuffers (Pacer::get_buffer).
HRESULT WINAPI get_buffer(IDXGISwapChain* chain, UINT index, REFIID iid, void** out) {
  ComPtr<IUnknown> holder;
  Session* session = in_present ? nullptr : session_of(chain, holder);
  if (!session || !session->pacing())
    return orig<decltype(get_buffer)>(chain, vt::SwapChain_GetBuffer)(chain, index, iid, out);
  return session->buffer(chain, index, iid, out);
}
UINT WINAPI current_index(IDXGISwapChain3* chain) {
  ComPtr<IUnknown> holder;
  Session* session = in_present ? nullptr : session_of(chain, holder);
  if (!session || !session->pacing()) return orig<decltype(current_index)>(chain, port::current_index)(chain);
  return session->pacing()->current_index();
}
HRESULT WINAPI present1(IDXGISwapChain1* chain, UINT interval, UINT flags, const DXGI_PRESENT_PARAMETERS* params) {
  if (params && (params->DirtyRectsCount || params->pScrollRect))
    return orig<decltype(present1)>(chain, vt::SwapChain1_Present1)(chain, interval, flags, params);
  return on_present(chain, interval, flags, [&] {
    return orig<decltype(present1)>(chain, vt::SwapChain1_Present1)(chain, interval, flags, params);
  });
}
void WINAPI execute(ID3D12CommandQueue* q, UINT count, ID3D12CommandList* const* lists) {
  const auto original = [](ID3D12CommandQueue* queue, UINT n, ID3D12CommandList* const* batch) {
    timing::Scope timed_submit(timing::Site::submit);
    orig<decltype(execute)>(queue, port::execute)(queue, n, batch);
  };
  timing::Scope timed(timing::Site::execute);
  replay::submitted(q, count, lists);
  BOOL attached = FALSE;
  UINT bytes = sizeof(attached);
  q->GetPrivateData(session_tag, &bytes, &attached);
  std::vector<ID3D12CommandList*> combined, right;
  std::vector<int> which;
  if (dual::game_call()) {
    combined.reserve(2 * count);
    right.reserve(count);
    which.reserve(2 * count);
    for (UINT i = 0; i < count; ++i) {
      combined.push_back(lists[i]);
      which.push_back(0);
      if (auto* other = dual::list(lists[i])) {
        combined.push_back(other);
        right.push_back(other);
        which.push_back(1);
      }
    }
  }
  if (!attached) {
    if (!right.empty())
      original(q, UINT(combined.size()), combined.data());
    else
      original(q, count, lists);
    return;
  }
  std::lock_guard submit_guard(submissions);
  timing::gpu_begin(q);
  int eye_index = 0;
  if (guides::wanted()) {
    if (!eye::enabled())
      for (UINT i = 0; i < count; ++i) read_dispatch_camera(lists[i]);
    if (combined.empty())
      for (UINT i = 0; i < count; ++i) guides::submitted(lists[i]);
    else
      for (auto* list : combined) guides::submitted(list);
  }
  if (eye::enabled()) {
    UINT length = sizeof(eye_index);
    if (!dual::enabled()) q->GetPrivateData(eye_tag, &length, &eye_index);
    for (auto* list : combined) read_dispatch_camera(list);
    Scene camera;
    for (UINT i = 0; i < count && !camera.info.serial; ++i) camera = recorded_scene(lists[i]);
    auto* view = camera.info.camera.valid ? &camera.info : nullptr;
    eye::refresh();
    eye::prepare(count, lists, view, eye_index);
    if (!right.empty()) eye::prepare(UINT(right.size()), right.data(), view, 1);
#if defined(PORT_MIRAGE)
    if (icons::on()) icons::submitted(count, lists, view ? view->world_to_clip : nullptr);
#endif
  }
  if (!right.empty()) {
    count = UINT(combined.size());
    lists = combined.data();
  }
  static std::atomic<unsigned> trace_count{};
  if (trace_count.load(std::memory_order_relaxed) < 24) {
    for (UINT i = 0; i < count; ++i) {
      Composite ui{};
      UINT bytes = sizeof(ui);
      bool composite = SUCCEEDED(lists[i]->GetPrivateData(composite_tag, &bytes, &ui));
      auto scene = recorded_scene(lists[i]);
      if ((composite || scene.info.serial) && trace_count.fetch_add(1) < 24)
        ACO_LOG("Bifrost: queue %p list %p at %u/%u TAA #%llu, composite scene %llx target %llx", q, lists[i], i, count,
                scene.info.serial, ui.scene, ui.target);
    }
  }
  Pair pair{};
  bool paired = !right.empty();
  UINT pair_bytes = sizeof(pair);
  if (paired) q->GetPrivateData(pair_tag, &pair_bytes, &pair);
  UINT start = 0;
  for (UINT i = 0; i < count; ++i) {
    // A complete pair requires both TAA draws and the matching right-eye composite.
    // These may arrive in separate ExecuteCommandLists calls before the flip.
    if (paired && which[i] && pair.right_scene) {
      Composite ui{};
      UINT n = sizeof(ui);
#if defined(PORT_MIRAGE)
      // Mirage sharpens (or upscales) between TAA and the UI, so the UI doesn't read TAA's own output.
      // The right list repeats the left one, so its UI pass after its TAA draw is the matching one.
      const auto matches = [] { return true; };
#else
      const auto matches = [&] { return ui.scene == pair.right_scene; };
#endif
      if (SUCCEEDED(lists[i]->GetPrivateData(composite_tag, &n, &ui)) && matches())
        pair.right_target = ui.target;
    }
    Extent size{};
    UINT bytes = sizeof(size);
    if (FAILED(lists[i]->GetPrivateData(frame_tag, &bytes, &size)) || !size.width) continue;
    auto scene = recorded_scene(lists[i]);
    scene.info.eye = paired ? which[i] : eye_index;
    if (paired) {
      if (!which[i])
        pair = {scene.info.serial, 0, 0};
      else if (i && !which[i-1] && lists[i] == dual::list(lists[i-1]))
        pair.right_scene = scene.info.native;
    }
    original(q, i + 1 - start, lists + start);
    start = i + 1;
    if (scene.output && !upscale(q, scene)) scene.output.Reset();
    std::lock_guard guard(handoff);
    if (right.empty() || !which[i]) forward_scene(q, scene);
  }
  if (start < count) original(q, count - start, lists + start);
  timing::gpu_end(q);
  if (paired) {
    std::lock_guard guard(handoff);
    q->SetPrivateData(pair_tag, sizeof(pair), &pair);
  }
}
thread_local bool in_resize = false;
template <class Fn>
HRESULT on_resize(IDXGISwapChain* chain, Fn&& fn) {
  ComPtr<IUnknown> owner;
  UINT bytes = sizeof(void*);
  if (in_resize || FAILED(chain->GetPrivateData(session_tag, &bytes, owner.GetAddressOf())) || !owner) return fn();
  in_resize = true;
  auto hr = static_cast<Session*>(owner.Get())->resize(chain, fn);
  in_resize = false;
  return hr;
}
HRESULT WINAPI resize(IDXGISwapChain* chain, UINT count, UINT w, UINT h, DXGI_FORMAT format, UINT flags) {
  if (!in_resize) w = wide::resize_width(chain, w);
  return on_resize(chain, [&] {
    return orig<decltype(resize)>(chain, vt::SwapChain_ResizeBuffers)(chain, count, w, h, format, flags);
  });
}
HRESULT WINAPI resize1(IDXGISwapChain3* chain, UINT count, UINT w, UINT h, DXGI_FORMAT format, UINT flags,
                       const UINT* masks, IUnknown* const* queues) {
  if (!in_resize) w = wide::resize_width(chain, w);
  // The swapchain belongs to the present thread's queue: its buffers are made for that queue.
  std::vector<IUnknown*> own;
  ComPtr<IUnknown> holder;
  Session* session = queues ? session_of(chain, holder) : nullptr;
  if (session && session->pacing()) {
    DXGI_SWAP_CHAIN_DESC d{};
    UINT n = count;
    if (!n && SUCCEEDED(chain->GetDesc(&d))) n = d.BufferCount;
    own.assign(n, session->pacing()->queue());
    queues = own.data();
  }
  return on_resize(chain, [&] {
    return orig<decltype(resize1)>(chain, port::resize1)(chain, count, w, h, format, flags, masks, queues);
  });
}
void attach(IUnknown* creator, IDXGISwapChain* chain, std::unique_ptr<Pacer> pacer) {
  ComPtr<ID3D12CommandQueue> queue;
  if (!creator || !chain || FAILED(creator->QueryInterface(IID_PPV_ARGS(&queue))) ||
      queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
    return;
  const bool paced = pacer != nullptr;
  DXGI_SWAP_CHAIN_DESC desc{};
  if (SUCCEEDED(chain->GetDesc(&desc)))
    attach_sr(queue.Get(), desc.BufferDesc.Width, desc.BufferDesc.Height);
  if (!paced) dual::backbuffers(chain, queue.Get());
  auto* session = new Session(queue.Get(), std::move(pacer));
  const auto hr = chain->SetPrivateDataInterface(session_tag, session);
  session->Release();
  if (FAILED(hr)) return;
  const BOOL attached = TRUE;
  queue->SetPrivateData(session_tag, sizeof(attached), &attached);
  hook_vtable(queue.Get(), port::execute, reinterpret_cast<void*>(execute));
  hook_vtable(chain, vt::SwapChain_Present, reinterpret_cast<void*>(present));
  hook_vtable(chain, vt::SwapChain_ResizeBuffers, reinterpret_cast<void*>(resize));
  aco::fg_color::watch(chain);
  ComPtr<IDXGISwapChain3> sc3;
  if (SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&sc3)))) {
    hook_vtable(sc3.Get(), vt::SwapChain_ResizeBuffers, reinterpret_cast<void*>(resize));
    hook_vtable(sc3.Get(), port::resize1, reinterpret_cast<void*>(resize1));
    if (paced) hook_vtable(sc3.Get(), port::current_index, reinterpret_cast<void*>(current_index));
  }
  if (paced) {
    hook_vtable(chain, vt::SwapChain_GetBuffer, reinterpret_cast<void*>(get_buffer));
    if (sc3) hook_vtable(sc3.Get(), vt::SwapChain_GetBuffer, reinterpret_cast<void*>(get_buffer));
    dual::backbuffers(chain, queue.Get());  // of the present thread's buffers, through the hook above
  }
  ComPtr<IDXGISwapChain1> sc1;
  if (SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&sc1)))) {
    hook_vtable(sc1.Get(), vt::SwapChain_Present, reinterpret_cast<void*>(present));
    hook_vtable(sc1.Get(), vt::SwapChain1_Present1, reinterpret_cast<void*>(present1));
  }
  ACO_LOG("Bifrost: attached to the D3D12 swapchain and its graphics queue");
}
thread_local bool creating_swapchain{};
// DXGI may implement the older factory method through the newer one.
// The present thread's queue: same type and priority as the game's, on the same device.
std::unique_ptr<Pacer> make_pacer(IUnknown* device) {
  ComPtr<ID3D12CommandQueue> game, present;
  ComPtr<ID3D12Device> dev;
  if (!Pacer::wanted() || !device || FAILED(device->QueryInterface(IID_PPV_ARGS(&game)))) return nullptr;
  auto desc = game->GetDesc();
  if (desc.Type != D3D12_COMMAND_LIST_TYPE_DIRECT || FAILED(game->GetDevice(IID_PPV_ARGS(&dev))) ||
      FAILED(dev->CreateCommandQueue(&desc, IID_PPV_ARGS(&present))))
    return nullptr;
  present->SetName(L"Bifrost present queue");
  auto pacer = std::make_unique<Pacer>(game.Get(), present.Get(), real_present);
  if (!pacer->ready()) {
    ACO_LOG("Bifrost: present thread unavailable, presenting on the game thread");
    return nullptr;
  }
  return pacer;
}
template<class Desc, class Chain, class Create>
HRESULT create_chain(IUnknown* device, HWND hwnd, Desc* d, UINT* w, Chain** out, Create create) {
  if (creating_swapchain || !d || !out) return create(d, device);
  creating_swapchain = true;
  auto pacer = make_pacer(device);
  IUnknown* owner = pacer ? static_cast<IUnknown*>(pacer->queue()) : device;
  UINT wide_width = wide::requested() ? wide::width(hwnd, *w) : 0;
  HRESULT hr = E_FAIL;
  if (wide_width) {
    auto old = *w;
    *w = wide_width;
    hr = create(d, owner);
    *w = old;
  }
  bool full = SUCCEEDED(hr);
  if (!full) hr = create(d, owner);
  if (FAILED(hr) && pacer) {
    ACO_LOG("Bifrost: swapchain on the present queue failed (0x%08lx), presenting on the game thread", hr);
    pacer.reset();
    hr = create(d, device);
  }
  creating_swapchain = false;
  if (SUCCEEDED(hr) && *out) {
    if (full) wide::attach(*out, hwnd, pacer != nullptr);
#if defined(PORT_MIRAGE)
    if (full) fanous::window::watch(hwnd, *w);
#endif
    attach(device, *out, std::move(pacer));
    // Quiver's SDK (inert outside Quiver): the stereo layout, and every present for its HUD.
    static std::once_flag sdk;
    std::call_once(sdk, [] {
      quiver_init();
      frame_metrics_init();
    });
    frame_metrics_swapchain();
    if (dual::enabled() || eye::alternating()) {
      quiver_stereo_layout(full ? "sbs" : "hsbs");
      hypr_set_window_tag(full ? "stereo-sbs" : "stereo-hsbs");
    }
  }
  return hr;
}
HRESULT WINAPI swap(IDXGIFactory* f, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out) {
  auto fn = orig<decltype(swap)>(f, vt::Factory_CreateSwapChain);
  if (!desc) return fn(f, device, desc, out);
  auto local = *desc;
  return create_chain(device, local.OutputWindow, &local, &local.BufferDesc.Width, out,
                      [&](auto* d, IUnknown* owner) { return fn(f, owner, d, out); });
}
HRESULT WINAPI swap_hwnd(IDXGIFactory2* f, IUnknown* device, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc,
                         const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs, IDXGIOutput* restrict_to, IDXGISwapChain1** out) {
  auto fn = orig<decltype(swap_hwnd)>(f, vt::Factory2_CreateSwapChainForHwnd);
  if (!desc) return fn(f, device, hwnd, desc, fs, restrict_to, out);
  auto local = *desc;
  return create_chain(device, hwnd, &local, &local.Width, out,
                      [&](auto* d, IUnknown* owner) { return fn(f, owner, hwnd, d, fs, restrict_to, out); });
}
}  // namespace
UINT option(const wchar_t* section, const wchar_t* key, UINT fallback) {
  return GetPrivateProfileIntW(section, key, fallback, ini_file().c_str());
}
std::wstring option_text(const wchar_t* section, const wchar_t* key, const wchar_t* fallback) {
  wchar_t text[96]{};
  GetPrivateProfileStringW(section, key, fallback, text, std::size(text), ini_file().c_str());
  return text;
}
void observe_queue(ID3D12CommandQueue* queue) { hook_vtable(queue, port::execute, reinterpret_cast<void*>(execute)); }
void observe_factory(IUnknown* object) {
  ComPtr<IDXGIAdapter> adapter;
  ComPtr<IDXGIFactory> factory;
  if (object && SUCCEEDED(object->QueryInterface(IID_PPV_ARGS(&adapter)))) adapter->GetParent(IID_PPV_ARGS(&factory));
  if (!factory) {
    const auto dll = GetModuleHandleW(L"dxgi.dll");
    auto make =
        dll ? reinterpret_cast<decltype(&CreateDXGIFactory1)>(GetProcAddress(dll, "CreateDXGIFactory1")) : nullptr;
    if (make) make(IID_PPV_ARGS(&factory));
  }
  if (!factory) return;
  hook_vtable(factory.Get(), vt::Factory_CreateSwapChain, reinterpret_cast<void*>(swap));
  ComPtr<IDXGIFactory2> factory2;
  if (SUCCEEDED(factory.As(&factory2))) {
    hook_vtable(factory2.Get(), vt::Factory_CreateSwapChain, reinterpret_cast<void*>(swap));
    hook_vtable(factory2.Get(), vt::Factory2_CreateSwapChainForHwnd, reinterpret_cast<void*>(swap_hwnd));
  }
}
void record_composite(ID3D12GraphicsCommandList* list, UINT64 scene, UINT64 target) {
  Composite ui{scene, target};
  list->SetPrivateData(composite_tag, sizeof(ui), &ui);
}
void record_frame_size(ID3D12GraphicsCommandList* list, UINT width, UINT height) {
  Extent size{width, height};
  list->SetPrivateData(frame_tag, sizeof(size), &size);
}
void clear_frame_size(ID3D12GraphicsCommandList* list) {
  list->SetPrivateData(composite_tag, 0, nullptr);
  list->SetPrivateData(frame_tag, 0, nullptr);
  clear_scene(list);
  guides::clear(list);
}
}  // namespace bifrost

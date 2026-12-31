// DLSS Frame Generation through NGX's D3D12 API on a vkd3d-proton device of our own ([fg] mode=d3d12).
//
// The game renders with D3D11 (DXVK). Each frame we copy the DLSS-G inputs (backbuffer, depth, motion
// vectors) into textures shared between DXVK and vkd3-proton (NT handles), signal a shared fence,
// evaluate DLSS-G on our D3D12 queue (which waits on that fence), and have the D3D11 context wait for
// the D3D12 signal before it copies the generated frame into the swapchain. No CPU waits in the
// steady state. See docs/FRAME_GENERATION.md (D3D12 route) and tools/interop-test/.
//
// [fg] backend=fsr (and auto on other vendors, or when DLSS-G can't start): the same present thread,
// proxy backbuffer, texture sets and pacing, with AMD FSR 3.1 frame interpolation + optical flow
// evaluated on the game's own D3D11 device instead (src/fsr/, docs/FSR.md). No D3D12 device, NGX or
// shared textures then; the generated frame is complete in the immediate context's GPU order, and an
// event query tells the present thread when the GPU has finished it.
#include "fg/fg_d3d12.h"
#include "fg/device_gate.h"
#include "fg/startup_watch.h"
#include "fg/auto_cap.h"
#include "fg/step_down.h"
#include "fg/queue_drain.h"
#include "fg/camera.h"
#include "fg/color.h"
#include "fg/d3d11-region.h"
#include "core/hook.h"
#include "core/vtidx.h"
#ifdef AEGIS_ODYSSEY
#include "core/vswap.h"
#endif

#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_defs_dlssg.h>
#include <nvsdk_ngx_params.h>

#include <atomic>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/config.h"
#include "core/function_key.h"
#include "core/ctxgate.h"
#include "core/log.h"
#include "dlss/ngx.h"
#include "dlss/upscaler.h"
#include "reflex/reflex.h"
#include "core/frame_metrics.h"
#include "core/waits.h"

// FSR 3.1 frame interpolation: every build of this file (Pharos, Aegis, Gaslight and Lumiere).
#define PHAROS_FSR_FG 1
#include "fsr/fsr.h"

// Stereo pairs through the present thread (fg12_present_pair).
#define PHAROS_FG_PAIRS 1
#include "dlss/kernels.h"
#ifndef ANVIL11_FG
#include "stereo/temporal.h"
#endif

#ifdef ANVIL11_FG
#include "ports/anvil11_hdr_fg_capture.h"
#include "ports/anvil11_sr.h"
namespace anvil11::fg {
const aco::Config& settings();
int bootstrap_delay_ms();
}
#endif

namespace aco {

namespace {
using Microsoft::WRL::ComPtr;

#ifdef ANVIL11_FG
std::mutex g_ngx_bootstrap_gate;
std::atomic<uint32_t> g_bootstrap_presents{0};
#endif

const Config& fg_settings() {
#ifdef ANVIL11_FG
  return anvil11::fg::settings();
#else
  return config();
#endif
}

}  // namespace
static void start_fg_device(IDXGISwapChain* sc);
namespace {

void execute_list(ID3D11DeviceContext* ctx, ID3D11CommandList* list) {
  using Execute = void STDMETHODCALLTYPE(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
  orig<Execute>(ctx, vt::Context_ExecuteCommandList)(ctx, list, TRUE);
}

constexpr unsigned long long kAppId = 0x41434f444c5353ull;  // "ACODLSS", as for DLSS-SR
// Multi Frame Generation: up to 5 generated frames per real frame (6x; DLSSG.MultiFrameCountMax is 5
// on an RTX 50 with nvngx_dlssg 310.9.16). Each generated index is its own submission (own fence
// value and timestamps), so the ring holds two frames' worth plus feature creation (stereo pairs: two
// submissions per index).
constexpr int kMaxGen = 5;
#ifdef PHAROS_FG_PAIRS
constexpr int kRing = 4 * kMaxGen + 4;
#else
constexpr int kRing = 2 * kMaxGen + 4;
#endif
const float kIdentity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

int64_t now_us() {
  static LARGE_INTEGER f = [] {
    LARGE_INTEGER v;
    QueryPerformanceFrequency(&v);
    return v;
  }();
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  return c.QuadPart * 1000000 / f.QuadPart;
}

template <typename T>
void safe_release(T*& p) {
  if (p) p->Release();
  p = nullptr;
}

// The core export takes the version before the feature info (unlike the SDK's inline wrapper).
using PFN_Init = NVSDK_NGX_Result(__cdecl*)(unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version,
                                            const NVSDK_NGX_FeatureCommonInfo*);
using PFN_GetParams = NVSDK_NGX_Result(__cdecl*)(NVSDK_NGX_Parameter**);
using PFN_Create = NVSDK_NGX_Result(__cdecl*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*,
                                              NVSDK_NGX_Handle**);
using PFN_Eval = NVSDK_NGX_Result(__cdecl*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*,
                                            const NVSDK_NGX_Parameter*, void*);
using PFN_Release = NVSDK_NGX_Result(__cdecl*)(NVSDK_NGX_Handle*);
using PFN_D3D12CreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);

// A texture created by D3D11 (DXVK) and opened in D3D12 (vkd3d-proton).
struct Shared {
  ID3D11Texture2D* t11 = nullptr;
  ID3D12Resource* t12 = nullptr;
  UINT w = 0, h = 0;
  DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
  bool has_uav = false;
  void release() {
    safe_release(t12);
    safe_release(t11);
    w = h = 0;
    fmt = DXGI_FORMAT_UNKNOWN;
  }
};

// One frame's DLSS-G inputs and outputs. Frames alternate between sets ([fg] sets=2, or 3), so the
// game can copy the next frame's inputs while the present thread still shows this one.
struct Set {
  // When the game presents scRGB, NGX interpolates RGB10/PQ. All decoded
  // outputs of a set share one FP16 scratch, consumed in present order.
  Microsoft::WRL::ComPtr<ID3D11Texture2D> decoded;
  Microsoft::WRL::ComPtr<ID3D11CommandList> encode, encode_world, encode_hudless, decode[kMaxGen], decode_outreal;
  const ID3D11Texture2D* hudless_target = nullptr;  // the texture encode_hudless writes
  Shared color, depth, mv, hudless;
  Shared out[kMaxGen];  // OutputInterpolated of generated index 1..n_gen
  ID3D11Texture2D* real = nullptr;  // D3D11-only copy of the real frame, presented after the generated ones
  FgSceneRegion region;
  UINT64 eval_v = 0;  // D3D12 fence value when the last evaluation using this set is done
  unsigned n_gen = 0;  // generated frames of that evaluation
  // Per generated index: completion value, timestamp ring slot and that slot's end timestamp before
  // the evaluation (the completion check).
  UINT64 gen_v[kMaxGen] = {};
  int gen_slot[kMaxGen] = {};
  UINT64 gen_ts_old[kMaxGen] = {};
  // [fg] backend=fsr: an event query issued after the evaluation (D3D11; the GPU has finished it once
  // GetData returns S_OK).
  Microsoft::WRL::ComPtr<ID3D11Query> fsr_done[kMaxGen];
};

struct Feature {
  ngx::Params create_params, eval_params;
  NVSDK_NGX_Handle* handle = nullptr;
  uint32_t w = 0, h = 0, rw = 0, rh = 0;
  DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
  unsigned count = 0;
  int64_t camera_logged = 0;
};

struct State {
  // [fg] backend resolved to FSR 3.1 (decided once, on the init thread): no D3D12 objects exist.
  bool fsr = false;
  uint32_t vendor = 0;  // PCI vendor of the game's adapter
  // [fg] backend=auto may try DLSS-G: the adapter's vendor is NVIDIA's (Gaslight and Lumiere: physically
  // and as DXGI presents it, anvil11::sr::nvapi_adapter).
  bool nvidia = false;

  ID3D11Device5* dev = nullptr;
  ID3D11DeviceContext4* imm = nullptr;
  ID3D11Fence* fence11 = nullptr;
  ID3D12Device* d12 = nullptr;
  ID3D12CommandQueue* q = nullptr;
  ID3D12Fence* fence12 = nullptr;
  UINT64 fence_value = 0;  // fence11/fence12: signaled by D3D11 only (inputs copied)
  // Signaled by D3D12 only (evaluation done). Two queues must never signal the same fence: with one
  // shared fence for both directions, D3D11's signal for the next frame's inputs (a higher value) could
  // land before D3D12's signal for this frame's evaluation, so "evaluation done" read as complete
  // early (the generated frame was presented before DLSS-G had written it: stale content from two
  // frames back), and the D3D12 signal then moved the timeline backwards.
  ID3D12Fence* done12 = nullptr;
  ID3D11Fence* done11 = nullptr;  // the same fence opened in D3D11 (sync=gpu / feature creation)
  UINT64 done_value = 0;
  // Same values as done12, but a plain (non-shared) D3D12 fence: [fg] done_fence=private makes the CPU
  // waits use it (diagnosing whether the shared fence completes before the GPU work it follows).
  ID3D12Fence* priv12 = nullptr;
  int eval_slot = -1;      // ring slot of the last submission
  UINT64 eval_ts_old = 0;  // that slot's end timestamp before the submission (changes once it has run)
  UINT64 last_v = 0;       // completion value of the last submission
  HANDLE fence_event = nullptr;
  ID3D12CommandAllocator* alloc[kRing] = {};
  UINT64 slot_value[kRing] = {};
  ID3D12GraphicsCommandList* cl = nullptr;
  int ring = 0;
  // GPU time of each evaluation: timestamps around it, resolved into a persistently mapped buffer.
  ID3D12QueryHeap* ts_heap = nullptr;
  ID3D12Resource* ts_buf = nullptr;
  const UINT64* ts_map = nullptr;
  bool ts_written[kRing] = {};
  double ts_freq = 0;

  PFN_GetParams alloc_params = nullptr;
  PFN_Create create = nullptr;
  PFN_Eval evaluate = nullptr;
  PFN_Release release = nullptr;
  Feature mono;
  std::atomic<unsigned> caps_max_gen{1};  // DLSSG.MultiFrameCountMax (generated frames per real frame)

  // Texture sets: cur (this frame), prev (the previous frame; [fg] sync=cpu), oldest ([fg] sets=3: the
  // present thread may run two frames behind before the game has to wait for it). swap_sets() rotates.
  Set sets[3];
  Set* cur = &sets[0];
  Set* prev = &sets[1];
  Set* oldest = &sets[2];
  Shared outreal;
  fg_color::Converter converter;
  DXGI_COLOR_SPACE_TYPE color_space = DXGI_COLOR_SPACE_CUSTOM;
  DXGI_FORMAT swap_fmt = DXGI_FORMAT_UNKNOWN;
  HANDLE game_event = nullptr;  // for CPU waits on the game thread (wait_d3d12 uses fence_event)
  uint32_t tex_w = 0, tex_h = 0;
  DXGI_FORMAT tex_fmt = DXGI_FORMAT_UNKNOWN;
  FgSceneRegion scene_region;

  // [fg] verify=1: periodically read back (previous real, generated, current real) and log how the
  // generated frame differs from its neighbours; also written to out/fgverify/*.ppm.
  ID3D11Texture2D* verify_prev = nullptr;
  uint32_t verify_w = 0, verify_h = 0;
  DXGI_FORMAT verify_fmt = DXGI_FORMAT_UNKNOWN;
  ID3D11Texture2D* stage[3] = {};
  int64_t verify_last = 0;
  int verify_pending = -1;  // presents until the staged copies are read
  int verify_n = 0;

  bool reset = true;
  uint64_t last_input_frame = 0;
  unsigned long long backbuffer_id = 0;
  int64_t last_real_present = 0;
  double frame_interval_us = 0;

  int64_t perf_last = 0;
  uint32_t perf_real = 0, perf_generated = 0, perf_fail = 0, perf_resets = 0, perf_cpu_waits = 0;
  double perf_eval_cpu_ms = 0, perf_gpu_ms = 0;
  uint32_t perf_gpu_n = 0;
} S;

struct StereoState {
  struct Eye {
    Feature feature;
    Set textures;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> composed;
  } eye[2];
  Microsoft::WRL::ComPtr<ID3D11Texture2D> rendered;  // the real pair before any generated Present
  FgSceneRegion scene_region;
  uint64_t last_input_frame = 0;
  int64_t retry_at = 0;
  bool reset = true, active = false, recompose_hud = false;
} Stereo;

// The display's refresh rate: [fg] refresh_hz, or (0) what the swapchain's mode / the display mode
// says (detect_refresh in fg12_present). 0 = unknown.
std::atomic<float> g_display_hz{0};
float display_hz() {
  float c = fg_settings().fg_refresh_hz;
  return c > 0 ? c : g_display_hz.load();
}

// sRGB views can't be UAVs; the shared copies use the UNORM sibling (CopyResource allows it).
DXGI_FORMAT storage_format(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    // Depth: a colour texture of the same size class (D3D11 CopyResource accepts the R32 family).
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    default: return f;
  }
}

// The fence CPU waits use ([fg] done_fence).
ID3D12Fence* wait_fence() { return S.priv12 && fg_settings().fg_done_fence == "private" ? S.priv12 : S.done12; }
bool wait_on(ID3D12Fence* f, UINT64 v, HANDLE event, DWORD timeout_ms);
void wait_d3d12(UINT64 v);

bool make_shared(Shared& s, UINT w, UINT h, DXGI_FORMAT fmt, bool uav) {
  if (s.t11 && s.w == w && s.h == h && s.fmt == fmt && s.has_uav == uav) return true;
  if (s.t12) {  // an evaluation may still use it: the render size can change from one frame to the next
    wait_d3d12(S.done_value);
    if (wait_fence()->GetCompletedValue() < S.done_value) return false;
  }
  s.release();
  D3D11_TEXTURE2D_DESC d{};
  d.Width = w;
  d.Height = h;
  d.MipLevels = 1;
  d.ArraySize = 1;
  d.Format = fmt;
  d.SampleDesc.Count = 1;
  d.Usage = D3D11_USAGE_DEFAULT;
  d.BindFlags = D3D11_BIND_SHADER_RESOURCE | (uav ? D3D11_BIND_UNORDERED_ACCESS : 0);
  // FSR evaluates on this device: plain textures, nothing to share.
  d.MiscFlags = S.fsr ? 0 : D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
  HRESULT hr = S.dev->CreateTexture2D(&d, nullptr, &s.t11);
  if (FAILED(hr)) {
    ACO_LOG("fg12: CreateTexture2D(shared %ux%u fmt %d) -> 0x%08lx", w, h, fmt, hr);
    return false;
  }
  if (S.fsr) {
    s.w = w;
    s.h = h;
    s.fmt = fmt;
    s.has_uav = uav;
    return true;
  }
  IDXGIResource1* r1 = nullptr;
  HANDLE handle = nullptr;
  if (SUCCEEDED(s.t11->QueryInterface(__uuidof(IDXGIResource1), reinterpret_cast<void**>(&r1)))) {
    hr = r1->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &handle);
    r1->Release();
  }
  if (!handle || FAILED(hr)) {
    ACO_LOG("fg12: CreateSharedHandle -> 0x%08lx", hr);
    s.release();
    return false;
  }
  hr = S.d12->OpenSharedHandle(handle, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&s.t12));
  CloseHandle(handle);
  if (FAILED(hr)) {
    ACO_LOG("fg12: OpenSharedHandle(texture) -> 0x%08lx", hr);
    s.release();
    return false;
  }
  s.w = w;
  s.h = h;
  s.fmt = fmt;
  s.has_uav = uav;
  return true;
}

void wait_d3d12(UINT64 v) {
  if (!wait_on(wait_fence(), v, S.fence_event, 2000)) ACO_LOG("fg12: D3D12 fence wait for %llu timed out", (unsigned long long)v);
}

// Runs `record` on our D3D12 queue after the D3D11 work submitted so far (`after_d3d11`; later
// submissions of the same frame follow on the same queue anyway), then makes the D3D11 context wait
// for it. `cpu_wait` blocks until the GPU is done (feature creation).
template <typename F>
bool submit(F&& record, bool cpu_wait, bool after_d3d11 = true) {
  int slot = S.ring;
  S.ring = (S.ring + 1) % kRing;
  if (wait_fence()->GetCompletedValue() < S.slot_value[slot]) {
    ++S.perf_cpu_waits;
    wait_d3d12(S.slot_value[slot]);
    // The GPU still runs the list of this allocator: a reset would take its memory away. No generated frame this time.
    if (wait_fence()->GetCompletedValue() < S.slot_value[slot]) return false;
  }
  if (S.ts_written[slot] && S.ts_map) {
    UINT64 t0 = S.ts_map[slot * 2], t1 = S.ts_map[slot * 2 + 1];
    if (t1 > t0 && S.ts_freq > 0) {
      S.perf_gpu_ms += (t1 - t0) * 1000.0 / S.ts_freq;
      ++S.perf_gpu_n;
    }
    S.ts_written[slot] = false;
  }
  S.alloc[slot]->Reset();
  S.cl->Reset(S.alloc[slot], nullptr);
  if (S.ts_heap) S.cl->EndQuery(S.ts_heap, D3D12_QUERY_TYPE_TIMESTAMP, slot * 2);
  bool ok = record(S.cl);
  if (S.ts_heap) {
    S.cl->EndQuery(S.ts_heap, D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
    S.cl->ResolveQueryData(S.ts_heap, D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2, S.ts_buf, slot * 2 * sizeof(UINT64));
    S.ts_written[slot] = true;
  }
  if (FAILED(S.cl->Close())) return false;
  S.eval_slot = S.ts_written[slot] ? slot : -1;
  S.eval_ts_old = S.ts_map ? S.ts_map[slot * 2 + 1] : 0;

  // D3D11 -> D3D12: everything the context has recorded so far (our input copies) first.
  if (after_d3d11) {
    UINT64 v_in = ++S.fence_value;
    S.imm->Signal(S.fence11, v_in);
    S.imm->Flush();
    S.q->Wait(S.fence12, v_in);
  }
  ID3D12CommandList* lists[] = {S.cl};
  S.q->ExecuteCommandLists(1, lists);
  UINT64 v_out = ++S.done_value;
  S.q->Signal(S.done12, v_out);
  if (S.priv12) S.q->Signal(S.priv12, v_out);
  S.slot_value[slot] = v_out;
  S.last_v = v_out;
  // D3D12 -> D3D11. sync=gpu: later context work waits on the GPU (vkd3d-proton resolves the D3D12
  // side's wait on the shared fence on the CPU, so this stalls the D3D11 queue on a CPU round trip).
  // sync=cpu: whoever copies the output out first waits on the CPU (wait_eval).
  if ((cpu_wait || fg_settings().fg_sync == "gpu") && S.done11) S.imm->Wait(S.done11, v_out);
  if (cpu_wait) wait_d3d12(v_out);
  return ok;
}

// CPU wait for a D3D12 fence value with a caller-owned event; false on timeout.
// The event alone is never trusted: a wait that timed out leaves its SetEventOnCompletion registered,
// and when that fires later it would wake the *next* wait early - from then on every wait returned one
// evaluation too soon and generated frames showed the texture's previous contents (seen on the user's
// machine after a period of heavy GPU contention). So: clear stale signals first, and only return true
// once the fence value itself has been reached.
bool wait_on(ID3D12Fence* f, UINT64 v, HANDLE event, DWORD timeout_ms) {
  if (!v || f->GetCompletedValue() >= v) return true;
  const waits::Scope timer(waits::Site::evaluation);
  int64_t deadline = now_us() + int64_t(timeout_ms) * 1000;
  ResetEvent(event);
  f->SetEventOnCompletion(v, event);
  for (;;) {
    if (f->GetCompletedValue() >= v) return true;
    int64_t left = deadline - now_us();
    if (left <= 0) return false;
    WaitForSingleObject(event, static_cast<DWORD>((left + 999) / 1000));
  }
}

bool wait_eval(UINT64 v, HANDLE event, DWORD timeout_ms) { return wait_on(wait_fence(), v, event, timeout_ms); }

void swap_sets() {
  if (fg_settings().fg_sets >= 3) {
    // (cur, prev, oldest) -> (oldest, cur, prev): the oldest set becomes current.
    Set* c = S.cur;
    S.cur = S.oldest;
    S.oldest = S.prev;
    S.prev = c;
    return;
  }
  std::swap(S.cur, S.prev);
}

bool init(ID3D11Device* dev) {
#ifdef ANVIL11_FG
  ACO_LOG("fg12: initialising from qualified scene color, motion and depth");
#endif
  HRESULT hr = dev->QueryInterface(__uuidof(ID3D11Device5), reinterpret_cast<void**>(&S.dev));
  ID3D11DeviceContext* ctx = nullptr;
  dev->GetImmediateContext(&ctx);
  if (FAILED(hr) || !ctx || FAILED(ctx->QueryInterface(__uuidof(ID3D11DeviceContext4), reinterpret_cast<void**>(&S.imm)))) {
    ACO_LOG("fg12: no ID3D11Device5/ID3D11DeviceContext4");
    safe_release(ctx);
    return false;
  }
  ctx->Release();
  {
    IDXGIDevice* dxgi_dev = nullptr;
    IDXGIAdapter* adapter = nullptr;
    DXGI_ADAPTER_DESC ad{};
    if (SUCCEEDED(S.dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi_dev)))) {
      if (SUCCEEDED(dxgi_dev->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&ad))) S.vendor = ad.VendorId;
      safe_release(adapter);
      dxgi_dev->Release();
    }
  }
#ifdef ANVIL11_FG
  // The shared Anvil ports decide by the physical adapter (a game profile can present AMD as NVIDIA) and
  // by what DXGI presents (an NVIDIA GPU shows as AMD while NVAPI is off): docs/FSR.md.
  S.nvidia = anvil11::sr::nvapi_adapter();
  if (anvil11::sr::selected_adapter_vendor() == 0x1002) S.vendor = 0x1002;  // FSR's AMD shader choices
#else
  S.nvidia = S.vendor == 0x10de;
#endif
#ifdef PHAROS_FSR_FG
  // [fg] backend: fsr, or auto on an adapter that isn't NVIDIA's -> FSR 3.1, nothing below.
  if (const std::string& b = fg_settings().fg_backend; b == "fsr" || (b != "dlss" && !S.nvidia)) return false;
#endif

  // vkd3d-proton's descriptor-heap mode: in its default descriptor-buffer mode two of DLSS-G's raw
  // buffer UAVs have no CUDA descriptor (NvAPI_D3D12_GetCudaIndependentDescriptorObject fails).
  // vkd3d reads VKD3D_CONFIG when it creates its instance, i.e. at our D3D12CreateDevice.
  if (fg_settings().fg12_descriptor_heap) {
    wchar_t cur[512] = {};
    DWORD n = GetEnvironmentVariableW(L"VKD3D_CONFIG", cur, 512);
    std::wstring v = n ? std::wstring(cur) + L",descriptor_heap" : L"descriptor_heap";
    SetEnvironmentVariableW(L"VKD3D_CONFIG", v.c_str());
  }
  HMODULE d3d12 = LoadLibraryW(L"d3d12.dll");
  auto create_device = d3d12 ? reinterpret_cast<PFN_D3D12CreateDevice>(GetProcAddress(d3d12, "D3D12CreateDevice")) : nullptr;
  if (!create_device) {
    ACO_LOG("fg12: d3d12.dll / D3D12CreateDevice unavailable");
    return false;
  }
  IDXGIDevice* dxgi_dev = nullptr;
  IDXGIAdapter* adapter = nullptr;
  if (SUCCEEDED(S.dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi_dev)))) {
    dxgi_dev->GetAdapter(&adapter);
    dxgi_dev->Release();
  }
#ifdef ANVIL11_FG
  ACO_LOG("fg12: D3D12 loaded, creating the device on the game's adapter");
#endif
  int64_t t0 = now_us();
  hr = create_device(adapter, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&S.d12));
  safe_release(adapter);
  ACO_LOG("fg12: D3D12CreateDevice -> 0x%08lx (%.0f ms)", hr, (now_us() - t0) / 1000.0);
  if (FAILED(hr)) return false;

  D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
  qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
  if (FAILED(S.d12->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&S.q)))) return false;
  for (auto& a : S.alloc)
    if (FAILED(S.d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                             reinterpret_cast<void**>(&a))))
      return false;
  if (FAILED(S.d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, S.alloc[0], nullptr,
                                      __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&S.cl))))
    return false;
  S.cl->Close();

  // The shared fence: created by D3D11, opened by D3D12.
  HANDLE fh = nullptr;
  hr = S.dev->CreateFence(0, D3D11_FENCE_FLAG_SHARED, __uuidof(ID3D11Fence), reinterpret_cast<void**>(&S.fence11));
  if (SUCCEEDED(hr)) hr = S.fence11->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &fh);
  if (SUCCEEDED(hr)) hr = S.d12->OpenSharedHandle(fh, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&S.fence12));
  if (fh) CloseHandle(fh);
  if (FAILED(hr)) {
    ACO_LOG("fg12: shared fence -> 0x%08lx", hr);
    return false;
  }
  // The completion fence: created by D3D12, also opened in D3D11 (only needed for GPU-side waits).
  hr = S.d12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&S.done12));
  if (FAILED(hr)) {
    ACO_LOG("fg12: completion fence -> 0x%08lx", hr);
    return false;
  }
  fh = nullptr;
  if (SUCCEEDED(S.d12->CreateSharedHandle(S.done12, nullptr, GENERIC_ALL, nullptr, &fh)) && fh) {
    if (FAILED(S.dev->OpenSharedFence(fh, __uuidof(ID3D11Fence), reinterpret_cast<void**>(&S.done11)))) S.done11 = nullptr;
    CloseHandle(fh);
  }
  ACO_LOG("fg12: fences: inputs (D3D11 -> D3D12) shared, completion (D3D12) %s in D3D11",
          S.done11 ? "also opened" : "NOT opened (sync=gpu unavailable)");
  if (FAILED(S.d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&S.priv12))))
    S.priv12 = nullptr;
  S.fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  S.game_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

  D3D12_QUERY_HEAP_DESC qh{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kRing * 2, 0};
  UINT64 freq = 0;
  if (SUCCEEDED(S.d12->CreateQueryHeap(&qh, __uuidof(ID3D12QueryHeap), reinterpret_cast<void**>(&S.ts_heap))) &&
      SUCCEEDED(S.q->GetTimestampFrequency(&freq))) {
    S.ts_freq = double(freq);
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = kRing * 2 * sizeof(UINT64);
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* m = nullptr;
    if (SUCCEEDED(S.d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                 __uuidof(ID3D12Resource), reinterpret_cast<void**>(&S.ts_buf))) &&
        SUCCEEDED(S.ts_buf->Map(0, nullptr, &m)))
      S.ts_map = static_cast<const UINT64*>(m);
  }
  if (!S.ts_map) safe_release(S.ts_heap);

  HMODULE ngx = ngx::core_module();
  if (!ngx) return false;
  auto init_fn = reinterpret_cast<PFN_Init>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_Init"));
  auto caps_fn = reinterpret_cast<PFN_GetParams>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_GetCapabilityParameters"));
  S.alloc_params = reinterpret_cast<PFN_GetParams>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_AllocateParameters"));
  S.create = reinterpret_cast<PFN_Create>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_CreateFeature"));
  S.evaluate = reinterpret_cast<PFN_Eval>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_EvaluateFeature"));
  S.release = reinterpret_cast<PFN_Release>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_ReleaseFeature"));
  if (!init_fn || !caps_fn || !S.alloc_params || !S.create || !S.evaluate || !S.release) {
    ACO_LOG("fg12: NGX D3D12 entry points missing");
    return false;
  }
  std::wstring dir = module_dir();
  const wchar_t* paths[] = {dir.c_str()};
  NVSDK_NGX_FeatureCommonInfo common{};
  common.PathListInfo.Path = paths;
  common.PathListInfo.Length = 1;
#ifdef PHAROS_NEURAL  // if DLSS 5 is refused, NGX's own words
  common.LoggingInfo.LoggingCallback = [](const char* text, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature) { ACO_LOG("ngx| %.*s", int(strcspn(text, "\r\n")), text); };
  common.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;
#endif
  t0 = now_us();
  NVSDK_NGX_Result r = init_fn(kAppId, dir.c_str(), S.d12, NVSDK_NGX_Version_API, &common);
  ACO_LOG("fg12: NVSDK_NGX_D3D12_Init -> %s (%.1f s)", ngx::result_str(r), (now_us() - t0) / 1e6);
  if (NVSDK_NGX_FAILED(r)) return false;
  NVSDK_NGX_Parameter* caps_raw = nullptr;
  caps_fn(&caps_raw);
  ngx::Params caps(caps_raw);
  int avail = -1;
  if (caps) caps.get(NVSDK_NGX_Parameter_FrameGeneration_Available, &avail);
  unsigned max_gen = 0;
  if (caps) caps.get(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, &max_gen);
  S.caps_max_gen = std::max(1u, std::min<unsigned>(max_gen, kMaxGen));
  ACO_LOG("fg12: FrameGeneration available=%d, MultiFrameCountMax=%u (up to %ux)", avail, max_gen, S.caps_max_gen + 1);
  if (avail != 1) return false;
  return true;
}

#ifdef PHAROS_FSR_FG
// [fg] backend=fsr: compile FSR's frame interpolation and optical flow passes (this is the init thread)
// and use them from now on. One log line says why FSR and not DLSS-G.
bool init_fsr() {
  const std::string& b = fg_settings().fg_backend;
  const char* why = b == "fsr" ? "[fg] backend=fsr" : !S.nvidia ? "auto: the adapter isn't NVIDIA's"
                                                                : "auto: DLSS Frame Generation unavailable";
  S.fsr = true;
  S.caps_max_gen = 1;  // 2x
  if (!S.fence_event) S.fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!S.game_event) S.game_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  const std::string& fp16 = fg_settings().fsr_fp16;
  const int64_t t0 = now_us();
  fsr::fg_start(S.dev, S.vendor, fp16 == "on" ? 1 : fp16 == "off" ? 0 : -1);
  while (fsr::fg_status() == fsr::Status::compiling) Sleep(20);
  const bool ok = fsr::fg_status() == fsr::Status::ready;
  ACO_LOG("fg12: Frame Generation backend FSR 3.1 frame interpolation (%s, vendor %04x): %s after %.1f s", why, S.vendor,
          ok ? "shaders ready" : "shaders FAILED, presenting normally", (now_us() - t0) / 1e6);
  if (!ok) S.fsr = false;
  return ok;
}
#endif

bool feature_params(Feature& feature) {
  if (feature.create_params && feature.eval_params) return true;
  NVSDK_NGX_Parameter* p = nullptr;
  S.alloc_params(&p);
  feature.create_params = ngx::Params(p);
  p = nullptr;
  S.alloc_params(&p);
  feature.eval_params = ngx::Params(p);
  return feature.create_params && feature.eval_params;
}

bool ensure_feature(Feature& feature, uint32_t w, uint32_t h, uint32_t rw, uint32_t rh, DXGI_FORMAT fmt,
                    unsigned count, bool& reset) {
  if (!feature_params(feature)) return false;
  if (feature.handle && feature.w == w && feature.h == h && feature.rw == rw && feature.rh == rh && feature.fmt == fmt &&
      feature.count == count)
    return true;
  if (feature.handle) {
    wait_d3d12(S.done_value);
    if (wait_fence()->GetCompletedValue() < S.done_value) return false;
    S.release(feature.handle);
    feature.handle = nullptr;
  }
  ngx::Params& p = feature.create_params;
  p.reset();
  p.set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
  p.set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
  p.set(NVSDK_NGX_Parameter_Width, w);
  p.set(NVSDK_NGX_Parameter_Height, h);
  p.set(NVSDK_NGX_DLSSG_Parameter_Width, w);
  p.set(NVSDK_NGX_DLSSG_Parameter_Height, h);
  p.set(NVSDK_NGX_DLSSG_Parameter_BackbufferFormat, static_cast<unsigned int>(fmt));
  p.set(NVSDK_NGX_DLSSG_Parameter_MultiFrameCount, count);
  p.set(NVSDK_NGX_DLSSG_Parameter_InternalWidth, rw);
  p.set(NVSDK_NGX_DLSSG_Parameter_InternalHeight, rh);
  p.set(NVSDK_NGX_DLSSG_Parameter_DynamicResolution, 0u);
  for (const auto& kv : fg_settings().fg_create_extra) p.set(kv.first.c_str(), kv.second);
  NVSDK_NGX_Result r = NVSDK_NGX_Result_Fail;
  const std::lock_guard devices(device_gate());  // creating the feature compiles kernels too
  int64_t t0 = now_us();
  submit([&](ID3D12GraphicsCommandList* cl) {
    r = S.create(cl, NVSDK_NGX_Feature_FrameGeneration, p.get(), &feature.handle);
    return !NVSDK_NGX_FAILED(r);
  }, true);
  ACO_LOG("fg12: CreateFeature(FrameGeneration %ux%u, render %ux%u, format %d, count %u) -> %s (%.0f ms)", w, h, rw,
          rh, fmt, count, ngx::result_str(r), (now_us() - t0) / 1000.0);
  if (NVSDK_NGX_FAILED(r)) {
    feature.handle = nullptr;
    return false;
  }
  feature.w = w;
  feature.h = h;
  feature.rw = rw;
  feature.rh = rh;
  feature.fmt = fmt;
  feature.count = count;
  reset = true;
  return true;
}

// Backbuffer-sized textures of every set: the real-frame copy, the colour input and `n_out` generated
// outputs (more are created when the multiplier grows, the surplus released when it shrinks). The
// game thread waits for the sets' evaluations (join + set fences) before calling this with a new
// n_out, and outputs above the new count are no longer read by any queued job.
bool ensure_textures(const D3D11_TEXTURE2D_DESC& bb, unsigned n_out, bool convert, FgSceneRegion region) {
  DXGI_FORMAT f = convert ? DXGI_FORMAT_R10G10B10A2_UNORM : storage_format(bb.Format);
  static unsigned have_out = 0;
  bool same = S.tex_w == bb.Width && S.tex_h == bb.Height && S.tex_fmt == f && S.swap_fmt == bb.Format &&
              S.scene_region == region;
  if (same && have_out == n_out) return true;
  if (!same) {
    for (Set& s : S.sets) {
      safe_release(s.real);
      s.decoded.Reset();
      s.encode.Reset();
      s.encode_world.Reset();
      s.encode_hudless.Reset();
      s.decode_outreal.Reset();
      for (auto& pass : s.decode) pass.Reset();
    }
    for (auto*& stage : S.stage) safe_release(stage);
    safe_release(S.verify_prev);
    S.verify_pending = -1;
    S.tex_w = S.tex_h = 0;
    have_out = 0;
  }
  D3D11_TEXTURE2D_DESC d{};
  d.Width = bb.Width;
  d.Height = bb.Height;
  d.MipLevels = 1;
  d.ArraySize = 1;
  d.Format = bb.Format;
  d.SampleDesc.Count = 1;
  d.Usage = D3D11_USAGE_DEFAULT;
  d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  const auto scene = region.resolved(bb.Width, bb.Height);
  if (!make_shared(S.outreal, scene.width, scene.height, f, true)) return false;
  for (Set& s : S.sets) {
    s.region = region;
    if (!s.real && FAILED(S.dev->CreateTexture2D(&d, nullptr, &s.real))) return false;
    if (!make_shared(s.color, scene.width, scene.height, f, convert)) return false;
    if (convert) {
      auto decoded = d;
      decoded.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
      if ((!s.decoded && FAILED(S.dev->CreateTexture2D(&decoded, nullptr, &s.decoded))) ||
          (!s.encode && !S.converter.record(S.dev, s.real, s.color.t11, true, &s.encode)) ||
          (!s.decode_outreal && !S.converter.record(S.dev, S.outreal.t11, s.decoded.Get(), false, &s.decode_outreal)))
        return false;
    }
    for (unsigned k = 0; k < unsigned(kMaxGen); ++k) {
      if (k >= n_out) {
        s.decode[k].Reset();
        s.out[k].release();
      } else if (!make_shared(s.out[k], scene.width, scene.height, f, true) ||
                 (convert && !s.decode[k] && !S.converter.record(S.dev, s.out[k].t11, s.decoded.Get(), false,
                                                                &s.decode[k]))) return false;
    }
  }
  S.swap_fmt = bb.Format;
  S.tex_w = bb.Width;
  S.tex_h = bb.Height;
  S.tex_fmt = f;
  S.scene_region = region;
  have_out = n_out;
  ACO_LOG("fg12: shared textures %ux%u format %d (backbuffer format %d), %u generated output(s) per set",
          scene.width, scene.height, f, bb.Format, n_out);
  return true;
}

// A shared copy of a game texture (same size, colour-compatible format).
bool copy_in(Shared& s, ID3D11Resource* src) {
  ID3D11Texture2D* t = nullptr;
  if (!src || FAILED(src->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t)))) return false;
  D3D11_TEXTURE2D_DESC d;
  t->GetDesc(&d);
  t->Release();
  DXGI_FORMAT f = storage_format(d.Format);
  if (f != s.fmt || d.Width != s.w || d.Height != s.h) {
    if (f == DXGI_FORMAT_R24G8_TYPELESS || f == DXGI_FORMAT_D24_UNORM_S8_UINT || f == DXGI_FORMAT_R32G8X24_TYPELESS ||
        d.SampleDesc.Count != 1) {
      static bool logged = false;
      if (!logged) ACO_LOG("fg12: input format %d (samples %u) can't be copied into a shared texture", d.Format, d.SampleDesc.Count);
      logged = true;
      return false;
    }
    if (!make_shared(s, d.Width, d.Height, f, false)) return false;
    ACO_LOG("fg12: shared input %ux%u format %d (source format %d)", d.Width, d.Height, f, d.Format);
  }
  S.imm->CopyResource(s.t11, src);
  return true;
}

void gen_fail(const char* why) {
  static int n = 0;
  if (n++ < 10) ACO_LOG("fg12: generate failed: %s", why);
}

// Evaluates DLSS-G for the current set: n_gen generated frames (MultiFrameCount = n_gen, index 1..n_gen,
// each its own submission so the present thread can show index 1 while the others are still being
// generated) on a feature created for feat_gen (>= n_gen; the count may change per frame without
// re-creating the feature, checked with tools/interop-test/dlssg_d3d12_test.cpp).
struct Interpolation {
  unsigned count, capacity;
  unsigned long long frame_id;
};

#ifdef PHAROS_FSR_FG
// [fg] backend=fsr: one generated frame (2x) from the set's copies of the real frame, its depth and
// motion, on the immediate context. Same inputs as DLSS-G gets (camera from the engine, motion vectors
// scaled to render pixels, jitter in pixels).
bool generate_fsr(const FgInputs& in, Set& st, const Interpolation& interpolation, bool& reset, bool hudless) {
  const Config& cfg = fg_settings();
  st.n_gen = 0;
  st.eval_v = 0;
  st.gen_v[0] = 0;
  st.gen_slot[0] = -1;
  st.gen_ts_old[0] = 0;
  const CamOut cam = camera_from(in.cam, cfg.fg_camera_unjitter);
  fsr::FgFrame f;
  f.color = st.color.t11;
  f.hudless = hudless ? st.hudless.t11 : nullptr;
  f.depth = st.depth.t11;
  f.mv = st.mv.t11;
  f.output = st.out[0].t11;
  f.render_w = in.render_w;
  f.render_h = in.render_h;
  f.jitter_x = in.jitter_x;
  f.jitter_y = in.jitter_y;
  // Our motion vectors are UV units, prev - cur: FSR takes them scaled to render pixels.
  f.mv_scale_x = cfg.fg_mv_scale * float(in.render_w);
  f.mv_scale_y = cfg.fg_mv_scale * float(in.render_h);
  f.dt_ms = S.frame_interval_us > 0 ? float(S.frame_interval_us / 1000.0) : 16.7f;
  if (cam.ok) {
    f.near_z = cam.near_z;
    f.fov_y = cam.fov;
    // Finite far planes: AnvilNext 2.0's (1200-3500), and Origins' (about 60 km in the world, 8 km on the
    // world map, see evaluate_fsr in dlss/upscaler.cpp).
    if (cam.far_z < 1e6f && cam.far_z > cam.near_z) f.far_z = cam.far_z;
    for (int i = 0; i < 3; ++i) {
      f.cam_pos[i] = cam.pos[i];
      f.cam_up[i] = cam.up[i];
      f.cam_right[i] = cam.right[i];
      f.cam_fwd[i] = cam.fwd[i];
    }
  } else {
    f.near_z = 0.1f;
    f.fov_y = 0.789f;  // the engine's 45.2 degrees (docs/FRAME_GENERATION.md, Camera)
  }
  f.reset = reset;
  f.frame_id = interpolation.frame_id;
  if (reset) ++S.perf_resets;
  const int64_t t0 = now_us();
  const bool ok = fsr::fg_dispatch(S.imm, f);
  if (ok) {
    if (!st.fsr_done[0]) {
      D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
      S.dev->CreateQuery(&qd, &st.fsr_done[0]);
    }
    if (st.fsr_done[0]) S.imm->End(st.fsr_done[0].Get());
    st.n_gen = 1;
    reset = false;
  }
  S.perf_eval_cpu_ms += (now_us() - t0) / 1000.0;
  static int logged = 0;
  if (logged < 3 || (!ok && logged < 20)) {
    ++logged;
    ACO_LOG("fg12: FSR evaluate -> %s (reset=%d, render %ux%u, jitter %.3f,%.3f, hudless %d, camera %s)", ok ? "ok" : "failed",
            int(f.reset), in.render_w, in.render_h, in.jitter_x, in.jitter_y, int(hudless), cam.ok ? "engine" : "default");
  }
  if (!ok) gen_fail("FSR evaluation");
  return ok;
}

// The present thread / inline path: wait (CPU) until the GPU has finished FSR's generated frame.
bool fsr_wait(ID3D11Query* q, DWORD timeout_ms) {
  if (!q) return true;
  const waits::Scope timer(waits::Site::evaluation);
  const int64_t deadline = now_us() + int64_t(timeout_ms) * 1000;
  // Sleep(1) between polls, not a spin: on the Steam Deck CPU and GPU share 15 W, and this wait is
  // often 20-40 ms per frame there (a busy core here takes power from the GPU that is being waited on).
  for (UINT flags = 0, n = 0;; flags = D3D11_ASYNC_GETDATA_DONOTFLUSH, ++n) {  // the first call flushes
    if (S.imm->GetData(q, nullptr, 0, flags) == S_OK) return true;
    if (now_us() >= deadline) return false;
    Sleep(n < 4 ? 0 : 1);
  }
}
#endif

// The evaluation half: DLSS-G on the set's copies of the inputs, already recorded on the immediate
// context. after_d3d11: the queue first waits for that context's work so far (false when an earlier
// submission of the same frame already did).
bool evaluate(const FgInputs& in, Set& st, Feature& feature, const Interpolation& interpolation, bool& reset,
              bool hudless, bool hdr, bool after_d3d11 = true, [[maybe_unused]] bool hdr_world = false,
              [[maybe_unused]] uint64_t serial = 0, [[maybe_unused]] uint64_t chart = 0) {
  const Config& cfg = fg_settings();
  const unsigned n_gen = interpolation.count;
  const UINT width = st.color.w, height = st.color.h;
  const DXGI_FORMAT format = st.color.fmt;
  if (!ensure_feature(feature, width, height, in.render_w, in.render_h, format, interpolation.capacity, reset)) { gen_fail("feature"); return false; }

  ngx::Params& p = feature.eval_params;
  p.reset();
  p.set(NVSDK_NGX_DLSSG_Parameter_Backbuffer, st.color.t12);
  p.set(NVSDK_NGX_DLSSG_Parameter_Depth, st.depth.t12);
  p.set(NVSDK_NGX_DLSSG_Parameter_MVecs, st.mv.t12);
  if (hudless) {
    p.set(NVSDK_NGX_DLSSG_Parameter_HUDLess, st.hudless.t12);
    p.set(NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectWidth, width);
    p.set(NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectHeight, height);
  }
  if (&feature == &S.mono && (cfg.fg_show == "outreal" || cfg.fg_show == "compare")) {
    p.set(NVSDK_NGX_DLSSG_Parameter_OutputReal, S.outreal.t12);
    p.set(NVSDK_NGX_DLSSG_Parameter_OutputRealSubrectWidth, width);
    p.set(NVSDK_NGX_DLSSG_Parameter_OutputRealSubrectHeight, height);
  }
  // Camera: the engine's matrices ([fg] camera=engine) or identity + a synthetic basis.
  static CamOut cam;
  cam = cfg.fg_camera == "engine" ? camera_from(in.cam, cfg.fg_camera_unjitter) : CamOut{};
  if (cam.ok) {
    p.set(NVSDK_NGX_DLSSG_Parameter_CameraViewToClip, static_cast<void*>(cam.view_to_clip));
    p.set(NVSDK_NGX_DLSSG_Parameter_ClipToCameraView, static_cast<void*>(cam.clip_to_view));
    p.set(NVSDK_NGX_DLSSG_Parameter_ClipToPrevClip, static_cast<void*>(cam.clip_to_prev));
    p.set(NVSDK_NGX_DLSSG_Parameter_PrevClipToClip, static_cast<void*>(cam.prev_to_clip));
    p.set(NVSDK_NGX_DLSSG_Parameter_ClipToLensClip, const_cast<void*>(static_cast<const void*>(kIdentity)));
  } else {
    for (const char* m : {NVSDK_NGX_DLSSG_Parameter_CameraViewToClip, NVSDK_NGX_DLSSG_Parameter_ClipToCameraView,
                          NVSDK_NGX_DLSSG_Parameter_ClipToLensClip, NVSDK_NGX_DLSSG_Parameter_ClipToPrevClip,
                          NVSDK_NGX_DLSSG_Parameter_PrevClipToClip})
      p.set(m, const_cast<void*>(static_cast<const void*>(kIdentity)));
    // A valid (if synthetic) camera frame: an all-zero basis is "not a valid frame" for DLSS-G.
    cam.pos[0] = cam.pos[1] = cam.pos[2] = 0;
    cam.up[0] = 0, cam.up[1] = 1, cam.up[2] = 0;
    cam.right[0] = 1, cam.right[1] = 0, cam.right[2] = 0;
    cam.fwd[0] = 0, cam.fwd[1] = 0, cam.fwd[2] = 1;
    cam.near_z = 0.1f, cam.far_z = 100000.0f, cam.fov = 1.0f, cam.aspect = float(width) / float(height);
  }
  {
    if (cfg.fg_camera == "engine" && now_us() - feature.camera_logged > 10000000) {
      feature.camera_logged = now_us();
      ACO_LOG("fg12: camera %s: pos %.2f %.2f %.2f fwd %.3f %.3f %.3f near %.3f far %.0f fov %.1f deg aspect %.3f; "
              "projection jitter %.3f,%.3f px vs engine jitter %.3f,%.3f px; clip->prev diag %.4f %.4f t %.5f %.5f",
              cam.ok ? "engine" : (in.cam.valid ? "INVALID" : "not read yet"), cam.pos[0], cam.pos[1], cam.pos[2],
              cam.fwd[0], cam.fwd[1], cam.fwd[2], cam.near_z, cam.far_z, cam.fov * 57.2958f, cam.aspect,
              cam.jit_ndc[0] * in.render_w / 2, -cam.jit_ndc[1] * in.render_h / 2, in.jitter_x, in.jitter_y,
              cam.clip_to_prev[0], cam.clip_to_prev[5], cam.clip_to_prev[12], cam.clip_to_prev[13]);
    }
  }
  // Our motion vectors are in UV units (1 = full screen); [fg] mv_units=px scales them to render pixels.
  const bool mv_px = cfg.fg_mv_units == "px";
  p.set(NVSDK_NGX_DLSSG_Parameter_MvecScaleX, cfg.fg_mv_scale * (mv_px ? float(in.render_w) : 1.0f));
  p.set(NVSDK_NGX_DLSSG_Parameter_MvecScaleY, cfg.fg_mv_scale * (mv_px ? float(in.render_h) : 1.0f));
  p.set(NVSDK_NGX_DLSSG_Parameter_JitterOffsetX, in.jitter_x);
  p.set(NVSDK_NGX_DLSSG_Parameter_JitterOffsetY, in.jitter_y);
  set_camera_basis(p, cam);
  // Invalid-MV marker: not 0 (that would mark every static pixel invalid); Streamline uses FLT_MIN.
  p.set(NVSDK_NGX_DLSSG_Parameter_MvecInvalidValue, 1.17549435e-38f);
  p.set(NVSDK_NGX_DLSSG_Parameter_LinearizedDepth_Scale, 1.0f);
  p.set(NVSDK_NGX_DLSSG_Parameter_LinearizedDepth_NearFarPartition, 600.0f);
  p.set(NVSDK_NGX_DLSSG_Parameter_AutomodeOverrideReset, 0u);
  p.set(NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID, interpolation.frame_id);
  if (float hz = display_hz(); hz > 0) p.set("DLSSG.RefreshRate", hz);
  p.set(NVSDK_NGX_DLSSG_Parameter_ColorBuffersHDR, unsigned(hdr));
  p.set(NVSDK_NGX_DLSSG_Parameter_DepthInverted, 1u);
  p.set(NVSDK_NGX_DLSSG_Parameter_CameraMotionIncluded, 1u);
  p.set(NVSDK_NGX_DLSSG_Parameter_Reset, reset ? 1u : 0u);
  if (reset) ++S.perf_resets;
  p.set(NVSDK_NGX_DLSSG_Parameter_NotRenderingGameFrames, 0u);
  p.set(NVSDK_NGX_DLSSG_Parameter_OrthoProjection, 0u);
  p.set(NVSDK_NGX_DLSSG_Parameter_MvecDilated, 0u);
  p.set(NVSDK_NGX_DLSSG_Parameter_MenuDetectionEnabled, 0u);
  p.set(NVSDK_NGX_DLSSG_Parameter_MinRelativeLinearDepthObjectSeparation, 40.0f);
  p.set(NVSDK_NGX_DLSSG_Parameter_MVecsSubrectWidth, in.render_w);
  p.set(NVSDK_NGX_DLSSG_Parameter_MVecsSubrectHeight, in.render_h);
  p.set(NVSDK_NGX_DLSSG_Parameter_DepthSubrectWidth, in.render_w);
  p.set(NVSDK_NGX_DLSSG_Parameter_DepthSubrectHeight, in.render_h);
  p.set(NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectWidth, width);
  p.set(NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectHeight, height);
  p.set(NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectWidth, width);
  p.set(NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectHeight, height);
  for (const auto& kv : cfg.fg_extra) p.set(kv.first.c_str(), kv.second);

  NVSDK_NGX_Result r = NVSDK_NGX_Result_Fail;
  int64_t t0 = now_us();
  // [fg] skip (bisecting): d3d12 = no D3D12 submission/fences at all, eval = submit without DLSS-G.
  if (cfg.fg_skip == "d3d12") {
    st.n_gen = n_gen;
    return true;
  }
  const bool skip_eval = cfg.fg_skip == "eval";
#ifdef ANVIL11_FG
  if (hdr_world && !reset && !skip_eval && !cfg.fg_verify && cfg.fg_extra.empty() &&
      anvil11::hdr_fg_capture::pq_active.load(std::memory_order_acquire))
    anvil11::hdr_fg_capture::pq_inputs(serial, chart, n_gen + 1, in.hudless, st.color.t11, st.hudless.t11);
#endif
  bool ok = true;
  for (unsigned i = 1; ok && i <= n_gen; ++i) {
    ok = submit([&](ID3D12GraphicsCommandList* cl) {
      if (skip_eval) {
        r = NVSDK_NGX_Result_Success;
        return true;
      }
      p.set(NVSDK_NGX_DLSSG_Parameter_MultiFrameCount, n_gen);
      p.set(NVSDK_NGX_DLSSG_Parameter_MultiFrameIndex, i);
      p.set(NVSDK_NGX_DLSSG_Parameter_OutputInterpolated, st.out[i - 1].t12);
      r = S.evaluate(cl, feature.handle, p.get(), nullptr);
      if (NVSDK_NGX_FAILED(r)) {
        static int n = 0;
        if (n++ < 5) ACO_LOG("fg12: Evaluate(index %u of %u) -> %s", i, n_gen, ngx::result_str(r));
        return false;
      }
      return true;
    }, false, after_d3d11 && i == 1);
    st.gen_v[i - 1] = S.last_v;
    st.gen_slot[i - 1] = S.eval_slot;
    st.gen_ts_old[i - 1] = S.eval_ts_old;
    if (ok) st.n_gen = i;
  }
  st.eval_v = S.last_v;
  S.perf_eval_cpu_ms += (now_us() - t0) / 1000.0;
  static int logged = 0;
  if (logged < 3 || (!ok && logged < 20)) {
    ++logged;
    ACO_LOG("fg12: Evaluate x%u -> %s (reset=%d, render %ux%u, jitter %.3f,%.3f, hudless %d)", n_gen, ngx::result_str(r),
            reset, in.render_w, in.render_h, in.jitter_x, in.jitter_y, hudless);
  }
  reset = false;
  return ok;
}

bool generate(const FgInputs& in, ID3D11Texture2D* bb, Set& st, Feature& feature, const Interpolation& interpolation,
              bool& reset, bool scene_local = false, bool hdr_world = false,
              [[maybe_unused]] uint64_t serial = 0, [[maybe_unused]] uint64_t chart = 0) {
  const Config& cfg = fg_settings();
  const UINT width = st.color.w, height = st.color.h;
  const DXGI_FORMAT format = st.color.fmt;
  st.n_gen = 0;
  if (hdr_world) {
    // st.real is the immutable, post-HUD scRGB restore image. Use the isolated FP16 scratch
    // before NGX and reuse it for decoding after the completion fence.
    if (!st.decoded || !in.hudless) return false;
    if (!st.encode_world && !S.converter.record(S.dev, st.decoded.Get(), st.color.t11, true, &st.encode_world))
      return false;
    S.imm->CopyResource(st.decoded.Get(), in.hudless);
    execute_list(S.imm, st.encode_world.Get());
  } else if (st.encode) execute_list(S.imm, st.encode.Get()); // st.real already holds bb
  else if (!scene_local && st.region != FgSceneRegion{}) copy_scene_region(S.imm, st.color.t11, bb, st.region);
  else S.imm->CopyResource(st.color.t11, bb);
  if (!copy_in(st.depth, in.depth) || !copy_in(st.mv, in.mv)) { gen_fail("inputs"); return false; }
  // The ordinary upscaler supplies SDR. Only an explicit physical scRGB producer can supply
  // pre-HUD HDR: either as both inputs (hdr_world: NGX never sees the HUD, the caller draws it), or as
  // the HUD-less image of a finished frame, encoded like that frame (hudless_scrgb).
  bool hdr = &feature == &S.mono && fg_color::is_hdr(S.color_space);
  const bool hudless_hdr = hdr && in.hudless_scrgb && st.encode && st.decoded;
  bool hudless = (!hdr || hudless_hdr) && cfg.fg_hudless && in.hudless;
  if (hdr_world) {
    hudless = hdr && cfg.fg_hudless && copy_in(st.hudless, st.color.t11);
    if (!hudless) return false;
  } else if (hudless && hudless_hdr) {
    D3D11_TEXTURE2D_DESC hd;
    in.hudless->GetDesc(&hd);
    hudless = hd.Width == width && hd.Height == height && hd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT &&
              make_shared(st.hudless, width, height, format, true);
    if (hudless && (!st.encode_hudless || st.hudless_target != st.hudless.t11)) {
      st.encode_hudless.Reset();
      hudless = S.converter.record(S.dev, st.decoded.Get(), st.hudless.t11, true, &st.encode_hudless);
      st.hudless_target = st.hudless.t11;
    }
    if (hudless) {
      // The set's FP16 scratch is free here: its generated frames were shown before it was reused.
      S.imm->CopyResource(st.decoded.Get(), in.hudless);
      execute_list(S.imm, st.encode_hudless.Get());
    }
  } else if (hudless) {
    D3D11_TEXTURE2D_DESC hd;
    in.hudless->GetDesc(&hd);
    // Only a HUD-less image that matches the backbuffer (size and format) is meaningful to DLSS-G.
    hudless = hd.Width == width && hd.Height == height && storage_format(hd.Format) == format &&
              copy_in(st.hudless, in.hudless);
  }
#ifdef ANVIL11_FG
  if (cfg.fg_hudless && !hudless) { gen_fail("HUD-less input"); return false; }
#endif
#ifdef PHAROS_FSR_FG
  if (S.fsr) return generate_fsr(in, st, interpolation, reset, hudless);
#endif
  return evaluate(in, st, feature, interpolation, reset, hudless, hdr, true, hdr_world, serial, chart);
}

void perf_report() {
  int64_t now = now_us();
  if (!S.perf_last) S.perf_last = now;
  double secs = (now - S.perf_last) / 1e6;
  if (secs < 2.0) return;
#ifdef PHAROS_FSR_FG
  double prepare = 0, flow = 0, interpolate = 0;
  uint32_t n = 0;
  if (S.fsr && fsr::fg_gpu_ms(&prepare, &flow, &interpolate, &n)) {
    ACO_LOG("perf: fsr-fg gpu %.3f ms per generated frame = prepare %.3f + optical flow %.3f + interpolation %.3f (%u frames)",
            prepare + flow + interpolate, prepare, flow, interpolate, n);
    S.perf_gpu_ms += (prepare + flow + interpolate) * n;
    S.perf_gpu_n += n;
  }
#endif
  // GPU: per real frame (all of its generated frames) and per generated frame (one evaluation).
  ACO_LOG("perf: fg real %.1f fps + generated %.1f fps = %.1f presents/s (fail %u, resets %u, cpu waits %u), eval CPU "
          "%.2f ms GPU %.3f ms/frame (%.3f ms per generated frame, x%.2f) [%s]",
          S.perf_real / secs, S.perf_generated / secs, (S.perf_real + S.perf_generated) / secs, S.perf_fail,
          S.perf_resets, S.perf_cpu_waits, S.perf_real ? S.perf_eval_cpu_ms / S.perf_real : 0.0,
          S.perf_real ? S.perf_gpu_ms / S.perf_real : 0.0, S.perf_gpu_n ? S.perf_gpu_ms / S.perf_gpu_n : 0.0,
          S.perf_real ? 1.0 + double(S.perf_generated) / S.perf_real : 0.0, S.fsr ? "fsr" : "d3d12");
  S.perf_last = now;
  S.perf_real = S.perf_generated = S.perf_fail = S.perf_resets = S.perf_cpu_waits = 0;
  S.perf_eval_cpu_ms = S.perf_gpu_ms = 0;
  S.perf_gpu_n = 0;
}

// A GPU timestamp of our D3D12 queue in now_us() time (ID3D12CommandQueue::GetClockCalibration,
// refreshed every second). Present thread only.
bool gpu_to_us(UINT64 ts, int64_t* out) {
  static UINT64 cal_gpu = 0, cal_cpu = 0;
  static int64_t cal_at = 0;
  static LARGE_INTEGER qf = [] {
    LARGE_INTEGER v;
    QueryPerformanceFrequency(&v);
    return v;
  }();
  if (!S.q || S.ts_freq <= 0 || !ts) return false;
  int64_t now = now_us();
  if (!cal_at || now - cal_at > 1000000) {
    UINT64 g = 0, c = 0;
    if (FAILED(S.q->GetClockCalibration(&g, &c)) || !g || !c) return false;
    cal_gpu = g, cal_cpu = c, cal_at = now;
  }
  double cpu_us = double(cal_cpu) * 1e6 / double(qf.QuadPart);
  *out = int64_t(cpu_us + (double(int64_t(ts - cal_gpu)) * 1e6 / S.ts_freq));
  return true;
}

void wait_until(int64_t t_us) {
  const waits::Scope timer(waits::Site::pacing);
  for (;;) {
    int64_t left = t_us - now_us();
    if (left <= 0) return;
    if (left > 2000) Sleep(static_cast<DWORD>((left - 1500) / 1000));
    else YieldProcessor();
  }
}

bool verify_textures(ID3D11Texture2D* real) {
  D3D11_TEXTURE2D_DESC d{};
  real->GetDesc(&d);
  if (d.Width != S.verify_w || d.Height != S.verify_h || storage_format(d.Format) != S.verify_fmt) {
    safe_release(S.verify_prev);
    for (auto*& stage : S.stage) safe_release(stage);
    S.verify_pending = -1;
    S.verify_w = d.Width;
    S.verify_h = d.Height;
    S.verify_fmt = storage_format(d.Format);
  }
  if (S.verify_prev && S.stage[0]) return true;
  d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  if (!S.verify_prev && FAILED(S.dev->CreateTexture2D(&d, nullptr, &S.verify_prev))) return false;
  d.Usage = D3D11_USAGE_STAGING;
  d.BindFlags = 0;
  d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  for (auto& s : S.stage)
    if (!s && FAILED(S.dev->CreateTexture2D(&d, nullptr, &s))) return false;
  return true;
}

void verify_read() {
  if (fg_color::needs_pq(S.color_space, S.swap_fmt)) {
    // Compare linear light after decoding exactly the generated image sent to the swapchain.
    // These are paired samples, unlike snapshots of the compositor at arbitrary times.
    double peak[3]{}, average[3]{};
    for (int i = 0; i < 3; ++i) {
      D3D11_MAPPED_SUBRESOURCE m{};
      if (FAILED(S.imm->Map(S.stage[i], 0, D3D11_MAP_READ, 0, &m))) return;
      for (UINT y = 0; y < S.verify_h; ++y) {
        const auto* row = reinterpret_cast<const uint16_t*>(static_cast<const BYTE*>(m.pData) + size_t(y) * m.RowPitch);
        for (UINT x = 0; x < S.verify_w; ++x) {
          const auto* pixel = row + x * 4;
          auto half = [](uint16_t value) {
            int exp = (value >> 10) & 31, fraction = value & 1023;
            double v = exp == 31 ? 0.0 : std::ldexp(exp ? 1024 + fraction : fraction, (exp ? exp : 1) - 25);
            return value & 0x8000 ? -v : v;
          };
          double nits = 80.0 * (.2126*half(pixel[0]) + .7152*half(pixel[1]) + .0722*half(pixel[2]));
          peak[i] = std::max(peak[i], nits);
          average[i] += nits;
        }
      }
      S.imm->Unmap(S.stage[i], 0);
      average[i] /= double(S.verify_w) * S.verify_h;
    }
    ACO_LOG("fg12 verify scRGB nits (previous/generated/current): peak %.1f/%.1f/%.1f average %.2f/%.2f/%.2f",
            peak[0], peak[1], peak[2], average[0], average[1], average[2]);
    return;
  }
  // The legacy PPM and MAD diagnostic reads only byte-packed SDR.
  if (S.verify_fmt != DXGI_FORMAT_B8G8R8A8_UNORM && S.verify_fmt != DXGI_FORMAT_R8G8B8A8_UNORM) return;
  std::vector<std::vector<uint8_t>> img(3);
  for (int i = 0; i < 3; ++i) {
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(S.imm->Map(S.stage[i], 0, D3D11_MAP_READ, 0, &m))) return;
    img[i].resize(size_t(S.verify_w) * S.verify_h * 3);
    for (uint32_t y = 0; y < S.verify_h; ++y) {
      const uint8_t* row = static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch;
      for (uint32_t x = 0; x < S.verify_w; ++x) {
        uint8_t* o = &img[i][(size_t(y) * S.verify_w + x) * 3];
        bool bgra = S.verify_fmt == DXGI_FORMAT_B8G8R8A8_UNORM;
        o[0] = row[x * 4 + (bgra ? 2 : 0)];
        o[1] = row[x * 4 + 1];
        o[2] = row[x * 4 + (bgra ? 0 : 2)];
      }
    }
    S.imm->Unmap(S.stage[i], 0);
  }
  // Mean absolute difference (0..255) of each pair, and the share of pixels where the generated
  // frame is between its neighbours (per channel, with some slack) while they differ.
  auto mad = [&](int a, int b) {
    double s = 0;
    for (size_t k = 0; k < img[a].size(); ++k) s += std::abs(int(img[a][k]) - int(img[b][k]));
    return s / img[a].size();
  };
  size_t moving = 0, between = 0;
  for (size_t k = 0; k < img[0].size(); ++k) {
    int p = img[0][k], g = img[1][k], c = img[2][k];
    if (std::abs(p - c) < 24) continue;
    ++moving;
    if (g >= std::min(p, c) - 4 && g <= std::max(p, c) + 4 && std::abs(g - p) > 2 && std::abs(g - c) > 2) ++between;
  }
  ACO_LOG("fg12 verify #%d: |gen-prev| %.2f  |gen-cur| %.2f  |prev-cur| %.2f  (moving %.1f%% of samples, generated "
          "strictly between neighbours in %.1f%% of those)",
          S.verify_n, mad(1, 0), mad(1, 2), mad(0, 2), 100.0 * moving / img[0].size(),
          moving ? 100.0 * between / moving : 0.0);
  std::wstring dir = out_dir() + L"\\fgverify";
  CreateDirectoryW(dir.c_str(), nullptr);
  const char* names[3] = {"prev", "gen", "cur"};
  for (int i = 0; i < 3; ++i) {
    wchar_t path[MAX_PATH];
    swprintf(path, MAX_PATH, L"%ls\\%02d_%hs.ppm", dir.c_str(), S.verify_n % 10, names[i]);
    if (FILE* f = _wfopen(path, L"wb")) {
      fprintf(f, "P6\n%u %u\n255\n", S.verify_w, S.verify_h);
      fwrite(img[i].data(), 1, img[i].size(), f);
      fclose(f);
    }
  }
  ++S.verify_n;
}

// Select the NGX output only when it is about to be consumed, after its fence.
ID3D11Texture2D* display_output(const Set& st, unsigned k, bool outreal) {
  auto* pass = outreal ? st.decode_outreal.Get() : st.decode[k].Get();
  if (!pass) return outreal ? S.outreal.t11 : st.out[k].t11;
  execute_list(S.imm, pass);
  return st.decoded.Get();
}

void fill(ID3D11Texture2D* dst, bool generated_slot, const std::string& show, const Set& st, unsigned k) {
  if (show == "compare" || show == "compare_gen") {
    D3D11_BOX left{0, 0, 0, S.tex_w / 2, S.tex_h, 1};
    S.imm->CopySubresourceRegion(dst, 0, 0, 0, 0, st.real, 0, &left);
    auto* right = display_output(st, k, show == "compare");
    S.imm->CopySubresourceRegion(dst, 0, S.tex_w / 2, 0, 0, right, 0, &left);
    return;
  }
  bool use_output = show == "outreal" || (generated_slot ? show != "real" : show == "generated");
  if (use_output && st.region != FgSceneRegion{}) {
    place_scene_region(S.imm, dst, st.real, display_output(st, k, show == "outreal"), st.region);
    return;
  }
  S.imm->CopyResource(dst, use_output ? display_output(st, k, show == "outreal") : st.real);
}

// ---- Stereo pairs ---------------------------------------------------------------------------------
// Side-by-side 3D (stereo/stereo.cpp): both eyes of one frame, interpolated separately (own motion,
// depth, camera, HUD-less image and history each) and shown as one packed frame, so an eye pair always
// comes from the same rendered frame or the same interpolation index.
struct PairSet {
  Set eye[2];  // [left, right]; `real` is unused, the packed frame is below
  ComPtr<ID3D11Texture2D> real;
  bool wide = true, swap = false;
  unsigned eyes = 2;
  // Half side by side: squeezes eye pair k into the shared `packed` texture (recorded for one swap
  // setting; the present thread must not touch the context's own bindings, a command list doesn't).
  ComPtr<ID3D11CommandList> pack[kMaxGen];
  bool pack_swap = false;
};

#ifdef PHAROS_FG_PAIRS
struct PairState {
  PairSet sets[3];
  unsigned cur = 0;
  Feature feature[2];
  ComPtr<ID3D11Texture2D> packed;
  ComPtr<ID3D11ComputeShader> squeeze;
  ComPtr<ID3D11DeviceContext> recording;
  // What the sets were made for.
  D3D11_TEXTURE2D_DESC frame{}, image{};
  unsigned count = 0;
  bool wide = true, ready = false;
  int64_t retry_at = 0;

  bool active = false;  // the last present was a pair's
  bool reset = true;
  unsigned eyes = 2;
  uint64_t last_input_frame = 0;
  unsigned gap = 0;  // presents since the last generated pair
} Pairs;

// The squeeze of stereo.cpp's compositor: two neighbouring pixels averaged into one.
constexpr char kSqueezeHlsl[] = R"(
Texture2D<float4> L : register(t0);
Texture2D<float4> R : register(t1);
RWTexture2D<float4> O : register(u0);
[numthreads(8, 8, 1)]
void main(uint2 id : SV_DispatchThreadID) {
    uint w, h;
    O.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    uint half_w = w / 2;
    bool right = id.x >= half_w;
    uint x = (right ? id.x - half_w : id.x) * 2;
    int3 a = int3(x, id.y, 0), b = int3(min(x + 1, w - 1), id.y, 0);
    O[id] = (right ? R.Load(a) + R.Load(b) : L.Load(a) + L.Load(b)) * 0.5;
}
)";

bool record_squeeze(ID3D11Texture2D* left, ID3D11Texture2D* right, ID3D11CommandList** list) {
  if (!Pairs.squeeze) Pairs.squeeze.Attach(kernels::compile(S.dev, kSqueezeHlsl, sizeof(kSqueezeHlsl) - 1, "fg_pair_squeeze"));
  if (!Pairs.squeeze || (!Pairs.recording && FAILED(S.dev->CreateDeferredContext(0, &Pairs.recording)))) return false;
  ComPtr<ID3D11ShaderResourceView> in[2];
  ComPtr<ID3D11UnorderedAccessView> out;
  if (FAILED(S.dev->CreateShaderResourceView(left, nullptr, &in[0])) || FAILED(S.dev->CreateShaderResourceView(right, nullptr, &in[1])) ||
      FAILED(S.dev->CreateUnorderedAccessView(Pairs.packed.Get(), nullptr, &out)))
    return false;
  auto* ctx = Pairs.recording.Get();
  ID3D11ShaderResourceView* views[] = {in[0].Get(), in[1].Get()};
  ctx->CSSetShader(Pairs.squeeze.Get(), nullptr, 0);
  ctx->CSSetShaderResources(0, 2, views);
  ctx->CSSetUnorderedAccessViews(0, 1, out.GetAddressOf(), nullptr);
  ctx->Dispatch((Pairs.frame.Width + 7) / 8, (Pairs.frame.Height + 7) / 8, 1);
  using Finish = HRESULT STDMETHODCALLTYPE(ID3D11DeviceContext*, BOOL, ID3D11CommandList**);
  return SUCCEEDED(orig<Finish>(ctx, vt::Context_FinishCommandList)(ctx, FALSE, list));
}

void fill_pair(ID3D11Texture2D* dst, bool generated_slot, const std::string& show, const PairSet& pair, unsigned k) {
  if (generated_slot ? show == "real" : show != "generated") {
    S.imm->CopyResource(dst, pair.real.Get());
    return;
  }
  if (!pair.wide) {
    execute_list(S.imm, pair.pack[k].Get());
    S.imm->CopyResource(dst, Pairs.packed.Get());
    return;
  }
  const Set& left = pair.eye[pair.eyes == 2 && pair.swap ? 1 : 0];
  const Set& right = pair.eye[pair.eyes == 2 && !pair.swap ? 1 : 0];
  S.imm->CopySubresourceRegion(dst, 0, 0, 0, 0, left.out[k].t11, 0, nullptr);
  S.imm->CopySubresourceRegion(dst, 0, left.out[k].w, 0, 0, right.out[k].t11, 0, nullptr);
}
#endif

// ---- Present trace (`touch <out>/fgtrace-start`) -------------------------------------------------------
// For frame-pacing analysis: the next [fg] trace_presents presents get timestamps (game Present
// arrival, our Present call and its return, QPC us) and the first [fg] trace_shots of them a copy
// of a horizontal band of exactly what was presented, in present order. Written to
// <out>/fgtrace/{presents.csv,bands.bin} once complete; tools/fg-pacing analyses them.
struct TraceEv {
  int64_t arrive, call, ret;
  uint64_t frame;
  char kind;  // N normal (FG off / not ready), G generated, R real
  int32_t half_us, interval_us, shot;
  int32_t gi, gn;  // generated frame index (1..gn-1; 0 for R/N) and the job's multiplier
};
struct Tracer {
  std::mutex m;
  std::atomic<bool> active{false};
  bool complete = false;
  std::vector<TraceEv> ev;
  size_t max_ev = 0;
  std::vector<ID3D11Texture2D*> stage;
  size_t shots = 0;
  UINT w = 0, h = 0, y0 = 0;
  DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
  int64_t last_check = 0;
} T;

// Game thread: start a trace when <out>/fgtrace appears; write it out once complete.
void trace_poll(ID3D11Texture2D* bb);

// Before a Present: claims an event slot and copies the band of `bb` (what is about to be presented).
int trace_begin(char kind, uint64_t frame, int64_t arrive, int64_t half_us, ID3D11Texture2D* bb,
                ID3D11DeviceContext* ctx, int gi = 0, int gn = 1) {
  if (!T.active.load(std::memory_order_relaxed)) return -1;
  std::lock_guard<std::mutex> lk(T.m);
  if (T.complete || T.ev.size() >= T.max_ev) return -1;
  TraceEv e{arrive, now_us(), 0, frame, kind, int32_t(half_us), int32_t(S.frame_interval_us), -1, gi, gn};
  if (T.shots < T.stage.size() && bb) {
    D3D11_BOX box{0, T.y0, 0, T.w, T.y0 + T.h, 1};
    ctx->CopySubresourceRegion(T.stage[T.shots], 0, 0, 0, 0, bb, 0, &box);
    e.shot = int32_t(T.shots++);
    e.call = now_us();
  }
  T.ev.push_back(e);
  return int(T.ev.size() - 1);
}

void trace_end(int idx, bool displayed = true) {
  if (idx < 0) return;
  std::lock_guard<std::mutex> lk(T.m);
  auto& event = T.ev[size_t(idx)];
  event.ret = now_us();
  if (!displayed) event.kind = 'D';  // the Present call did not display this frame
  if (T.ev.size() >= T.max_ev) T.complete = true;
}

// ---- Present thread and proxy backbuffer ([fg] present_thread=1) ---------------------------------
// The game renders into a backbuffer of ours (GetBuffer returns it); the swapchain's own backbuffer
// is only written right before each real Present, here or on the present thread. That lets the
// present thread show the real frame half a frame after the generated one while the game already
// renders the next frame, without the game overwriting the swapchain image in between. The D3D11
// immediate context is shared by both threads, so it runs with multithread protection.
HANDLE g_exc_file = INVALID_HANDLE_VALUE;  // see exception_logger
DWORD g_present_tid = 0;

struct Presenter {
  ID3D11DeviceContext* ctx = nullptr;  // immediate context, for plain presents before FG is ready
  std::mutex m;
  std::condition_variable cv;
  bool job = false, busy = false;
  IDXGISwapChain* sc = nullptr;
  PFN_RealPresent present = nullptr;
  UINT sync = 0, flags = 0;
  int64_t half_interval_us = 0;
  std::string show;
  bool gate = true;  // [fg] present_gate
  std::atomic<HRESULT> hr{S_OK};
  std::atomic<int> init_state{0};  // 0 not started, 1 running, 2 ready, 3 failed
  int64_t arrive_us = 0;  // when the game's Present reached us
  UINT64 wait_value = 0;  // the generated frame is ready when the D3D12 fence reaches this
  ID3D11Texture2D* gen_tex = nullptr;   // this job's textures (one of the two sets)
  ID3D11Texture2D* real_tex = nullptr;
  std::atomic<uint32_t> gen_dropped{0};  // generated frame not ready in time: real frame only
  // The fence said "done" but the evaluation's end timestamp hadn't been written yet (the fence
  // completed before the GPU work it follows); and how often [fg] ts_guard then timed out.
  std::atomic<uint32_t> gen_early{0}, gen_early_timeout{0}, gen_checked{0};
  double perf_join_ms = 0;
  uint32_t perf_join_n = 0;
  // Present-thread timing: when the generated / real present calls were made after the game's
  // Present arrived (extra display latency of the real frame). Both: the start of the call.
  std::atomic<int64_t> delay_gen_us{0}, delay_real_us{0};
  std::atomic<uint32_t> delay_n{0};
  // Per-job CPU time of the present thread's steps: pick-up after enqueue, copy into the swapchain
  // backbuffer (includes waiting for the D3D11 context lock), the real IDXGISwapChain::Present call,
  // the pacing wait - for the generated (g) and real (r) present.
  std::atomic<int64_t> seg_us[6] = {};  // pickup, fill_g, present_g, wait, fill_r, present_r
  int64_t last_real_call = 0;  // present thread: when the last real Present was called
  std::atomic<int64_t> ready_lag_sum{0};  // [fg] auto_cap inputs
  std::atomic<uint32_t> ready_lag_n{0};
  // Where that lag comes from (first generated frame, GPU timestamps mapped to QPC): game's Present ->
  // DLSS-G starts on the GPU (game GPU work, input copies, vkd3d's CPU-side resolution of the shared
  // fence wait, GPU scheduling) | its GPU duration | GPU end -> present thread awake (fence event).
  std::atomic<int64_t> lag_start_sum{0}, lag_gpu_sum{0}, lag_wake_sum{0};
  std::atomic<uint32_t> lag_split_n{0};
  std::atomic<int64_t> gpu_lag_sum{0};  // game Present -> DLSS-G GPU end (auto cap with [fg] auto_cap_lag_from=gpu)
  std::atomic<uint32_t> gpu_lag_n{0};
  uint32_t cap_join_n = 0;
  std::atomic<int64_t> cap_present_us{0};  // time in the Present calls, for the cap
  std::atomic<uint32_t> cap_present_n{0};
  // Distances between consecutive presents since the last report, by their calls and by their returns.
  std::mutex gaps_m;
  std::vector<int64_t> call_gaps, ret_gaps;
} P;

// Present thread, after each present.
void note_gap(int64_t call, int64_t ret) {
  static int64_t last_call = 0, last_ret = 0;
  std::lock_guard<std::mutex> lk(P.gaps_m);
  if (last_call && P.call_gaps.size() < 4096) {
    P.call_gaps.push_back(call - last_call);
    P.ret_gaps.push_back(ret - last_ret);
  }
  last_call = call;
  last_ret = ret;
}

// A probe may ask for its own identically sized back buffer before the first
// Present. DXGI owns each proxy through private interface data on that chain.
constexpr GUID kProxyTexture = {0x8416721a, 0x803e, 0x4787, {0x82,0x58,0xa5,0x02,0xc6,0xae,0x0f,0x58}};
constexpr GUID kProxyMode = {0x104b1d67, 0xf3a0, 0x4812, {0xb5,0xc6,0x0b,0x15,0x59,0x91,0x3e,0xd6}};
ComPtr<ID3D11Texture2D> proxy_backbuffer(IDXGISwapChain* sc) {
  ComPtr<ID3D11Texture2D> bb;
  UINT size = sizeof(ID3D11Texture2D*);
  sc->GetPrivateData(kProxyTexture, &size, bb.GetAddressOf());
  return bb;
}

ID3D11Texture2D* real_backbuffer(IDXGISwapChain* sc) {
  ID3D11Texture2D* bb = nullptr;
  auto real = reinterpret_cast<PFN_GetBuffer>(original(sc, vt::SwapChain_GetBuffer));
  HRESULT hr = real(sc, 0, IID_PPV_ARGS(&bb));
  return SUCCEEDED(hr) ? bb : nullptr;
}

// One frame's presents (its generated frames in order, then the real one) for the present thread.
struct Job {
  IDXGISwapChain* sc = nullptr;
  PFN_RealPresent present = nullptr;
  UINT sync = 0, flags = 0;
  // Pacing step: consecutive presents this far apart (real-frame interval / multiplier; with 2x half
  // an interval). 0 = no pacing.
  int64_t half_us = 0;
  int64_t arrive_us = 0;    // when the game's Present reached us
  unsigned n_gen = 0;       // generated frames (multiplier - 1)
  // Per generated index: the frame is ready when the D3D12 fence reaches wait_value; its texture;
  // ring slot of its evaluation (timestamp check, -1 = none) and that slot's end timestamp before it.
  UINT64 wait_value[kMaxGen] = {};
  ID3D11Query* fsr_done[kMaxGen] = {};  // [fg] backend=fsr: the evaluation's event query (the set owns it)
  const Set* set = nullptr;
  const PairSet* pair = nullptr;  // both eyes' images, shown packed; set = the eye evaluated last
  int ts_slot[kMaxGen] = {};
  UINT64 ts_old[kMaxGen] = {};
  std::string show;
  bool gate = true;
  bool skip_gen = false;    // superseded before it started: present only the real frame
  uint64_t frame = 0;       // BackbufferFrameID of this job's evaluation (trace)
  int pace = 0;             // [fg] pace: 0 ready, 1 smooth, 2 arrival, 3 content
  double relax = 0.5;       // [fg] pace_relax
  int64_t dt_us = 0;        // game's frame interval before this frame (pace=content)
};
std::deque<Job> g_jobs;  // guarded by P.m
int g_active = 0;        // jobs being processed (0/1), guarded by P.m

// Waits until generated frame k of the job is done on the GPU (fence, then the end-timestamp check).
bool job_gen_ready(const Job& j, unsigned k, HANDLE event) {
#ifdef PHAROS_FSR_FG
  if (S.fsr) return fsr_wait(j.fsr_done[k], 100);
#endif
  if (!wait_eval(j.wait_value[k], event, 100)) return false;
  if (j.ts_slot[k] >= 0 && S.ts_map) {
    // The evaluation's command list ends by resolving its end timestamp into this slot: until the
    // value changes, the GPU hasn't finished it, whatever the fence says.
    const volatile UINT64* end = &S.ts_map[j.ts_slot[k] * 2 + 1];
    ++P.gen_checked;
    if (*end == j.ts_old[k]) {
      ++P.gen_early;
      if (fg_settings().fg_ts_guard) {
        int64_t deadline = now_us() + 50000;
        while (*end == j.ts_old[k] && now_us() < deadline) Sleep(0);
        if (*end == j.ts_old[k]) ++P.gen_early_timeout;
      }
    }
  }
  return true;
}

void fill_job(ID3D11Texture2D* dst, bool generated_slot, const Job& j, unsigned k) {
#ifdef PHAROS_FG_PAIRS
  if (j.pair) return fill_pair(dst, generated_slot, j.show, *j.pair, k);
#endif
  fill(dst, generated_slot, j.show, *j.set, k);
}

void present_loop() {
  g_present_tid = GetCurrentThreadId();
  g_ctx_gate_exempt = 1;
#ifndef ANVIL11_FG
  TemporalPresentScope compositor;  // our copies aren't the game's histories (stereo/temporal.h)
#endif
#ifdef ANVIL11_FG
  anvil11::sr::InternalScope internal;  // the port's context hooks watch the game's calls only
#endif
  HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  int64_t lag_us = 0, lag_c = 0;  // pace=arrival / pace=content lags
  QueueDrain drain;
  bool leave_out = false;  // [fg] drain_queue: the next job's generated frames
  for (;;) {
    std::unique_lock<std::mutex> lk(P.m);
    P.cv.wait(lk, [] { return !g_jobs.empty(); });
    Job j = g_jobs.front();
    g_jobs.pop_front();
    g_active = 1;
    lk.unlock();

    HRESULT hr = S_OK;
    const bool drained = leave_out && !j.skip_gen;
    leave_out = false;
    const unsigned n = j.skip_gen || drained ? 0 : j.n_gen;
    const int64_t mult = int64_t(j.n_gen) + 1;
    const int64_t step = j.half_us;
    if (j.skip_gen || drained) P.gen_dropped += j.n_gen;
    // Timeline of this job: pickup .. first generated present call (t_first), copies / Presents of the
    // generated frames, waits between them, the real frame's copy and Present.
    int64_t t_first = 0, first_call = 0, t_gen_ret = 0, prev_call = 0, prev_ret = 0;
    int64_t copy_g = 0, pres_g = 0, real_target = 0, shortest = INT64_MAX;
    unsigned shown = 0;
    int64_t dt = 0;
    for (unsigned k = 0; k < n; ++k) {
      if (!job_gen_ready(j, k, event)) {
        P.gen_dropped += n - k;  // the rest would only be later
        break;
      }
      const int64_t t_ready = now_us();
      if (k == 0) {  // auto cap: how long after the game's Present DLSS-G was done
        P.ready_lag_sum += t_ready - j.arrive_us;
        ++P.ready_lag_n;
        int64_t g0 = 0, g1 = 0;
        if (j.ts_slot[0] >= 0 && gpu_to_us(S.ts_map[j.ts_slot[0] * 2], &g0) &&
            gpu_to_us(S.ts_map[j.ts_slot[0] * 2 + 1], &g1) && g1 >= g0 && g1 <= t_ready + 2000) {
          P.lag_start_sum += g0 - j.arrive_us;
          P.lag_gpu_sum += g1 - g0;
          P.lag_wake_sum += t_ready - g1;
          ++P.lag_split_n;
          P.gpu_lag_sum += g1 - j.arrive_us;
          ++P.gpu_lag_n;
        }
      }
      // Pacing ([fg] pace). The first generated frame - ready: as soon as DLSS-G is done. smooth: not
      // sooner than one step after the previous real present, minus a share ([fg] pace_relax) of how
      // early DLSS-G finished relative to that, so a delay never sticks. arrival: at a fixed lag after
      // the game's Present (lag = recent maximum of DLSS-G ready - arrival), i.e. locked to the game's
      // own frame cadence. content: every present on the game's own timeline, a fixed lag L after it:
      // the real frame at arrive(N) + L, generated frame k (content k/mult of the way from N-1 to N) at
      // arrive(N) + L - dt (mult - k) / mult, with dt the *actual* interval since the previous game
      // frame. Later generated frames: one step after the previous present's call (ready: its return).
      if (step > 0) {
        int64_t target = 0;
        if (j.pace == 3) {
          if (k == 0) {
            dt = j.dt_us > 0 ? j.dt_us : mult * step;
            dt = dt < 3000 ? 3000 : dt > 50000 ? 50000 : dt;
            int64_t need = (t_ready - j.arrive_us) + dt * (mult - 1) / mult;  // smallest L that has it ready in time
            lag_c = need > lag_c ? need : lag_c - (lag_c - need) / 64;
            real_target = j.arrive_us + lag_c;
          }
          target = real_target - dt * (mult - 1 - int64_t(k)) / mult;
          if (target > t_ready && target - t_ready < 100000) wait_until(target);
        } else {
          if (k == 0) {
            int64_t ready_lag = t_ready - j.arrive_us;
            lag_us = ready_lag > lag_us ? ready_lag : lag_us - (lag_us - ready_lag) / 64;
            if (j.pace == 1 && P.last_real_call)
              target = P.last_real_call + step - int64_t(j.relax * double(P.last_real_call + step - t_ready));
            else if (j.pace == 2)
              target = j.arrive_us + lag_us;
          } else {
            target = (j.pace ? prev_call : prev_ret) + step;
          }
          if (target > t_ready && target - t_ready < 2 * step) wait_until(target);
        }
      }
      ID3D11Texture2D* bb = real_backbuffer(j.sc);
      if (!bb) break;
      int64_t c0 = now_us();
      if (j.gate) g_ctx_gate.fetch_add(1);
      fill_job(bb, true, j, k);
      int ti = trace_begin('G', j.frame, j.arrive_us, step, bb, S.imm, int(k) + 1, int(mult));
      bb->Release();
      int64_t c1 = now_us();
      hr = j.present(j.sc, j.sync, j.flags);
      trace_end(ti);
      if (j.gate) g_ctx_gate.fetch_sub(1);
      prev_ret = now_us();
      frame_metrics_present(FrameKind::generated, j.arrive_us, c1, prev_ret);
      note_gap(c1, prev_ret);
      shortest = std::min(shortest, prev_ret - c1);
      prev_call = c1;
      if (!shown) t_first = c0, first_call = c1, t_gen_ret = prev_ret;
      copy_g += c1 - c0;
      pres_g += prev_ret - c1;
      ++shown;
    }
    const int64_t t_wait = now_us();
    // The real frame one step after the last generated one: measured from when its Present was called
    // (pace=smooth/arrival) - a Present that blocks must not push the real frame later (pace=ready,
    // the original: from when it returned).
    if (shown && step > 0) {
      if (j.pace == 3 && real_target > 0) {
        if (real_target - now_us() < 100000) wait_until(real_target);
      } else {
        wait_until((j.pace ? prev_call : prev_ret) + step);
      }
    } else if (drained && step > 0 && P.last_real_call) {
      wait_until(P.last_real_call + mult * step);  // the real frame keeps its place
    }
    int64_t t_real = now_us(), t4 = t_real;
    if (j.show == "skip_present2") {
      // bisecting: no real present
    } else if (ID3D11Texture2D* bb = real_backbuffer(j.sc)) {
      if (j.gate) g_ctx_gate.fetch_add(1);
      fill_job(bb, false, j, 0);
      int ti = trace_begin('R', j.frame, j.arrive_us, step, bb, S.imm, 0, int(mult));
      bb->Release();
      t4 = now_us();
      P.last_real_call = t4;
      HRESULT h2 = j.present(j.sc, j.sync, j.flags);
      trace_end(ti);
      const int64_t ret = now_us();
      frame_metrics_present(shown ? FrameKind::real : FrameKind::alone, j.arrive_us, t4, ret);
      note_gap(t4, ret);
      shortest = std::min(shortest, ret - t4);
      if (j.gate) g_ctx_gate.fetch_sub(1);
      if (SUCCEEDED(hr)) hr = h2;
    }
    int64_t t5 = now_us();
    if (shown && step > 0 && fg_settings().fg_drain_queue && drain.update(t5, shortest)) {
      leave_out = true;
      ACO_LOG("fg12: every Present blocked for a second (now %.2f ms): leaving out a generated frame; not again for %.0f s",
              shortest / 1000.0, (drain.until - t5) / 1e6);
    }
    if (!shown) t_first = t_gen_ret = t_wait, first_call = t4;
    // Waits between presents: from the first generated present's return to the real present, minus
    // the later generated presents' own copy/Present time.
    int64_t between = t_real - t_gen_ret;
    if (shown > 1) between -= (copy_g + pres_g) * int64_t(shown - 1) / int64_t(shown);
    if (t5 - j.arrive_us > 200000) {  // a stall diagnostic: which step held this job
      static std::atomic<int> slow{0};
      if (slow++ < 40)
        ACO_LOG("fg12: slow present job %.1f ms: pickup %.1f | copy %.1f, Present %.1f (generated) | wait %.1f | copy %.1f, "
                "Present %.1f (real)", (t5 - j.arrive_us) / 1000.0, (t_first - j.arrive_us) / 1000.0, copy_g / 1000.0,
                pres_g / 1000.0, between / 1000.0, (t4 - t_real) / 1000.0, (t5 - t4) / 1000.0);
    }
    P.seg_us[0] += t_first - j.arrive_us;
    P.seg_us[1] += copy_g;
    P.seg_us[2] += pres_g;
    P.seg_us[3] += between;
    P.seg_us[4] += t4 - t_real;
    P.seg_us[5] += t5 - t4;
    P.cap_present_us += pres_g + (t5 - t4);
    P.cap_present_n += shown + 1;
    P.delay_gen_us += first_call - j.arrive_us;
    P.delay_real_us += t4 - j.arrive_us;
    ++P.delay_n;
    P.hr = hr;
    lk.lock();
    g_active = 0;
    P.cv.notify_all();
  }
}

// Waits (deadline 500 ms) until at most `outstanding` jobs are queued or running. Game-thread waits
// are summed in g_join_us (taken out of the real-frame interval: they are our back-pressure, not the
// game's cadence).
int64_t g_join_us = 0;  // game thread
bool join(size_t outstanding = 0) {
  std::unique_lock<std::mutex> lk(P.m);
  auto ok = [outstanding] { return g_jobs.size() + size_t(g_active) <= outstanding; };
  if (ok()) return true;
  const waits::Scope timer(waits::Site::queue);
  int64_t t0 = now_us();
  bool joined = P.cv.wait_for(lk, std::chrono::milliseconds(500), ok);
  int64_t waited = now_us() - t0;
  if (GetCurrentThreadId() != g_present_tid) g_join_us += waited;
  P.perf_join_ms += waited / 1000.0;
  ++P.perf_join_n;
  ++P.cap_join_n;
  return joined;
}

// ---- Frame-rate cap and multiplier ([fg] auto_cap, count, target_hz) ------------------------------
// auto_cap: a real-frame-rate cap with headroom, found by feedback. Without headroom the GPU queue
// fills (DLSS-G runs on a second device the game's Reflex doesn't account for), DLSS-G finishes ~2
// frames after the game's Present, the present thread falls behind and the game blocks on it at
// irregular times: uneven game frame times = uneven motion, and ~10 ms more latency. With headroom
// DLSS-G is done well within a frame. Every second: if DLSS-G (the first generated frame) finished
// later than auto_cap_lag of a frame interval after the game's Present on average, or the game had to
// wait for the present thread, the headroom cap drops 4 %; if it finished within auto_cap_lag - 0.15
// and the game never waited, it rises 1 % (4 % when far below the target), or straight towards the rate
// that fits when the limiter leaves clear room (auto_cap.h). Starts 2 s after FG starts, at 90 % of the
// rate then.
//
// Refresh target (Multi Frame Generation): presents = real fps x multiplier should not exceed the
// display's refresh ([fg] target_hz, default the detected refresh), so the cap is also at most
// target / multiplier (e.g. 165 Hz: 82.5 real fps at 2x, 55 at 3x, 41.25 at 4x), or 2.5 % less once
// the display has held Presents back at that rate. With VRR that gives one present per refresh at an
// even cadence. The headroom cap only rises while it is the binding
// one (otherwise it would climb unchecked while the refresh cap holds the rate).
//
// count=auto (dynamic multiplier): the multiplier is the smallest in [count_min, count_max] at which
// the refresh target fits under the headroom cap. One step up when the headroom cap stays below
// target / multiplier (2 s); one step down when the frame's own work (frame interval minus the time
// the limiter / Reflex slept) and DLSS-G's lag predict headroom for target / (multiplier - 1)
// (3 s, 15 % margin). A step down that has to be undone within 6 s blocks further steps down for
// 10 s, doubling up to 60 s.
std::atomic<float> g_auto_cap{0};
std::atomic<bool> g_fg_generating{false};  // fg12_generating()
std::atomic<int> g_mult{2};

// Presents per second to aim for: [fg] target_hz, else the display's refresh.
float target_hz() {
  const Config& cfg = fg_settings();
  return cfg.fg_target_hz > 0 ? cfg.fg_target_hz : display_hz();
}

// Multiplier range: fixed count = [count, count]; auto = [count_min, count_max]; both within what
// DLSS-G supports (MultiFrameCountMax + 1).
void mult_range(int& lo, int& hi) {
  const Config& cfg = fg_settings();
  int caps = int(S.caps_max_gen) + 1;
  if (cfg.fg_count > 0) {
    lo = hi = std::max(2, std::min(cfg.fg_count, caps));
    return;
  }
  hi = std::max(2, std::min(cfg.fg_count_max, caps));
  lo = std::max(2, std::min(cfg.fg_count_min, hi));
}

struct Pacer {
  int64_t last = 0, since = 0;
  uint32_t frames = 0;
  uint64_t wait0 = 0;    // reflex_wait_us() at the last update
  HeadroomCap headroom;
  int mult = 0;
  int up_n = 0, down_n = 0;
  StepDown way_down;
} PC;

void pacing_update(bool fg_active) {
  const Config& cfg = fg_settings();
  int64_t now = now_us();
  ++PC.frames;
  int lo, hi;
  mult_range(lo, hi);
  if (PC.mult < lo || PC.mult > hi) PC.mult = cfg.fg_count > 0 ? hi : lo;
  g_mult = PC.mult;
  g_fg_generating = fg_active;
  if (!fg_active) {
    g_auto_cap = 0;
    PC.last = PC.since = 0;
    PC.headroom = {};
    PC.up_n = PC.down_n = 0;
    return;
  }
  if (!PC.since) PC.since = now;
  if (now - PC.since < 2000000) return;  // let FG settle (and loading end) first
  if (!PC.last) {
    PC.last = now;
    PC.frames = 0;
    PC.wait0 = reflex_wait_us();
    P.ready_lag_sum = 0;
    P.ready_lag_n = 0;
    P.gpu_lag_sum = 0;
    P.gpu_lag_n = 0;
    P.cap_join_n = 0;
    P.cap_present_us = 0;
    P.cap_present_n = 0;
    return;
  }
  if (now - PC.last < 1000000) return;
  double secs = (now - PC.last) / 1e6;
  double fps = PC.frames / secs;
  uint32_t n = P.ready_lag_n.exchange(0);
  double lag_ready = n ? double(P.ready_lag_sum.exchange(0)) / n : 0;
  uint32_t gn = P.gpu_lag_n.exchange(0);
  double lag_gpu = gn ? double(P.gpu_lag_sum.exchange(0)) / gn : 0;
  // [fg] auto_cap_lag_from: ready = when the present thread had the first generated frame (includes
  // waiting for the previous job and the fence wake-up), gpu = when DLSS-G finished on the GPU.
  double lag = cfg.fg_auto_cap_lag_from == "gpu" && gn ? lag_gpu : lag_ready;
  uint32_t pn = P.cap_present_n.exchange(0);
  double blocked = pn ? double(P.cap_present_us.exchange(0)) / pn : 0;
  uint32_t waits = P.cap_join_n;
  P.cap_join_n = 0;
  uint64_t w = reflex_wait_us();
  double slack = PC.frames ? double(w - PC.wait0) / PC.frames : 0;  // limiter / Reflex sleep per frame, us
  PC.wait0 = w;
  PC.frames = 0;
  PC.last = now;
  double interval = fps > 1 ? 1e6 / fps : 0;
  double ratio = interval > 0 ? lag / interval : 0;
  const float target = target_hz();
  const float lim = cfg.reflex_fps_limit;  // an explicit limit overrides the automatic cap
  const bool overloaded = ratio > cfg.fg_auto_cap_lag || waits > fps * 0.02;
  const int old_mult = PC.mult;
  float cap = 0;
  if (cfg.fg_auto_cap && lim <= 0) {
    auto refresh_cap = [&](int m) { return target > 0 ? target / float(m) : 1e9f; };
    float cur_cap = g_auto_cap.load();
    float r = refresh_cap(PC.mult);
    float& head = PC.headroom.head;
    const AutoCapWindow window{now, fps, interval, slack, lag, lag_gpu, waits, blocked, cur_cap, r, cfg.fg_auto_cap_lag};
    PC.headroom.update(window);
    // (30 fps as before, lower only where the refresh target at the highest multiplier needs it)
    float flo = cfg.fg_auto_cap_min > 0 ? cfg.fg_auto_cap_min : std::min(30.0f, target > 0 ? target / float(hi) * 0.75f : 30.0f);
    float fhi = cfg.fg_auto_cap_max > 0 ? cfg.fg_auto_cap_max : 240.0f;
    head = std::max(flo, std::min(fhi, head));
    const bool hitch = HeadroomCap::hitch(window);  // no multiplier change on it
    if (lo < hi && target > 0 && !hitch) {
      // Up: the headroom cap can't hold target / multiplier (presents > 10 % short of the target;
      // within that a lower multiplier at the headroom cap is the better trade: fewer generated
      // frames, less latency).
      if (head < r * 0.9f && !PC.headroom.rising && PC.mult < hi) {
        if (++PC.up_n >= 2) {
          PC.way_down.up(now);
          ++PC.mult;
        }
      } else {
        PC.up_n = 0;
      }
      // Down: the frame's own work and DLSS-G's lag leave headroom for target / (multiplier - 1).
      bool down = false;
      if (PC.mult == old_mult && PC.mult > lo && !overloaded && PC.way_down.open(now) && interval > 0) {
        double work = interval - slack;
        double need = target / double(PC.mult - 1);
        double ratio_next = ratio * PC.mult / (PC.mult - 1);
        down = work > 0 && 1e6 / work * 0.85 >= need && ratio_next < cfg.fg_auto_cap_lag - 0.15;
      }
      PC.down_n = down ? PC.down_n + 1 : 0;
      if (PC.down_n >= 3) {
        --PC.mult;
        PC.way_down.down(now);
        head = std::max(head, refresh_cap(PC.mult));
      }
      if (PC.mult != old_mult) PC.up_n = PC.down_n = 0;
      PC.way_down.window(now);
    }
    cap = std::min(head, PC.headroom.limit(refresh_cap(PC.mult)));
  } else if (lo < hi && target > 0) {
    // Dynamic multiplier without the automatic cap: from the real rate (an explicit fps_limit, or
    // what the game reaches), presents at or just below the target.
    double base = lim > 0 ? lim : fps;
    int want = base > 0 ? int(std::floor(target / base + 0.1)) : lo;
    want = std::max(lo, std::min(hi, want));
    PC.down_n = want != PC.mult ? PC.down_n + 1 : 0;
    if (PC.down_n >= 3) PC.mult = want, PC.down_n = 0;
  }
  if (PC.mult < old_mult && !(cfg.fg_auto_cap && lim <= 0)) PC.way_down.down(now);
  g_mult = PC.mult;
  static float logged = 0;
  static int logged_mult = 0;
  if (std::fabs(cap - logged) > 1.0f || PC.mult != logged_mult) {
    ACO_LOG("fg12: auto cap %.1f fps, %dx (real %.1f fps, DLSS-G done %.1f ms = %.2f frames after the game's Present, game "
            "waited %u times, limiter/Reflex sleep %.1f ms/frame, headroom cap %.1f, target %.0f Hz; lag ready %.1f / GPU end %.1f ms, Present %.2f ms%s)",
            cap, PC.mult, fps, lag / 1000.0, ratio, waits, slack / 1000.0, PC.headroom.head, target, lag_ready / 1000.0, lag_gpu / 1000.0,
            blocked / 1000.0, PC.headroom.display_bound ? ", held back by the display" : "");
    logged = cap;
    logged_mult = PC.mult;
  }
  g_auto_cap = cap;
}

// st: this frame's set; with a pair, the set of the eye evaluated last (its fence values cover both).
void enqueue(IDXGISwapChain* sc, PFN_RealPresent present, UINT sync, UINT flags, int64_t step, const std::string& show,
             int64_t arrive, const Set& st, const PairSet* pair = nullptr) {
  static std::thread thread(present_loop);
  Job j;
  j.sc = sc;
  j.present = present;
  j.sync = sync;
  j.flags = flags;
  j.half_us = step;
  j.arrive_us = arrive;
  j.n_gen = st.n_gen;
  for (unsigned k = 0; k < st.n_gen; ++k) {
    j.wait_value[k] = fg_settings().fg_sync == "gpu" ? 0 : st.gen_v[k];
    j.fsr_done[k] = st.fsr_done[k].Get();
    j.ts_slot[k] = st.gen_slot[k];
    j.ts_old[k] = st.gen_ts_old[k];
  }
  j.set = &st;
  j.pair = pair;
  j.show = fg_settings().fg_skip == "present2" ? std::string("skip_present2") : show;
  j.gate = fg_settings().fg_present_gate;
  j.frame = S.backbuffer_id;
  const std::string& pm = fg_settings().fg_pace;
  j.pace = pm == "smooth" ? 1 : pm == "arrival" ? 2 : pm == "content" ? 3 : 0;
  static int64_t prev_arrive = 0;
  j.dt_us = prev_arrive ? arrive - prev_arrive : 0;
  prev_arrive = arrive;
  j.relax = fg_settings().fg_pace_relax;
  std::lock_guard<std::mutex> lk(P.m);
  // A job that hasn't started yet is late: its generated frames would only delay the real ones.
  for (Job& q : g_jobs) {
    q.skip_gen = true;
    q.half_us = 0;
  }
  g_jobs.push_back(j);
  P.cv.notify_all();
}

// Debug: first-chance fatal-looking exceptions to out/fg12_exceptions.txt (lock-free writes), as
// the game's own crash handler exits silently.
// (declared above)

LONG CALLBACK exception_logger(EXCEPTION_POINTERS* ep) {
  DWORD code = ep->ExceptionRecord->ExceptionCode;
  if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_STACK_OVERFLOW && code != 0xE06D7363u &&
      code != 0xC0000409u && code != EXCEPTION_ILLEGAL_INSTRUCTION && code != EXCEPTION_INT_DIVIDE_BY_ZERO &&
      code != 0x40000015u)
    return EXCEPTION_CONTINUE_SEARCH;
  static LONG n = 0;
  if (InterlockedIncrement(&n) > 50 || g_exc_file == INVALID_HANDLE_VALUE) return EXCEPTION_CONTINUE_SEARCH;
  void* addr = ep->ExceptionRecord->ExceptionAddress;
  HMODULE mod = nullptr;
  char name[MAX_PATH] = "?";
  if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         static_cast<LPCSTR>(addr), &mod))
    GetModuleFileNameA(mod, name, MAX_PATH);
  char line[768];
  int len = snprintf(line, sizeof(line), "%lld tid %lu%s code 0x%08lx at %p (%s+0x%llx) info %llx %llx\n",
                     static_cast<long long>(now_us()), GetCurrentThreadId(),
                     GetCurrentThreadId() == g_present_tid ? " [present thread]" : "", code, addr, name,
                     static_cast<unsigned long long>(static_cast<char*>(addr) - reinterpret_cast<char*>(mod)),
                     static_cast<unsigned long long>(ep->ExceptionRecord->NumberParameters > 0 ? ep->ExceptionRecord->ExceptionInformation[0] : 0),
                     static_cast<unsigned long long>(ep->ExceptionRecord->NumberParameters > 1 ? ep->ExceptionRecord->ExceptionInformation[1] : 0));
  DWORD w;
  if (len > 0) WriteFile(g_exc_file, line, static_cast<DWORD>(len), &w, nullptr);
  return EXCEPTION_CONTINUE_SEARCH;
}

void enable_multithread(ID3D11Device* dev) {
  g_exc_file = CreateFileW((out_dir() + L"\\fg12_exceptions.txt").c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  AddVectoredExceptionHandler(1, exception_logger);
  ID3D11DeviceContext* ctx = nullptr;
  dev->GetImmediateContext(&ctx);
  bool ok = false;
  ID3D11Multithread* mt = nullptr;
  ID3D10Multithread* mt10 = nullptr;
  if (ctx && SUCCEEDED(ctx->QueryInterface(__uuidof(ID3D11Multithread), reinterpret_cast<void**>(&mt)))) {
    mt->SetMultithreadProtected(TRUE);
    ok = mt->GetMultithreadProtected();
    mt->Release();
  } else if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(&mt10)))) {
    mt10->SetMultithreadProtected(TRUE);
    ok = mt10->GetMultithreadProtected();
    mt10->Release();
  }
  P.ctx = ctx;  // keeps the reference
  g_ctx_gate_imm = ctx;
  ACO_LOG("fg12: D3D11 multithread protection %s", ok ? "on" : "UNAVAILABLE");
}

void perf_join_report() {
  static int64_t last = 0;
  int64_t now = now_us();
  if (!last) last = now;
  if (now - last < 2000000) return;
  uint32_t n = P.delay_n.exchange(0);
  int64_t dg = P.delay_gen_us.exchange(0), dr = P.delay_real_us.exchange(0);
  ACO_LOG("perf: fg12 present thread: game waited for it %u times (%.2f ms avg); after the game's Present: generated "
          "presented +%.2f ms, real +%.2f ms; generated frames dropped %u",
          P.perf_join_n, P.perf_join_n ? P.perf_join_ms / P.perf_join_n : 0.0, n ? dg / 1000.0 / n : 0.0,
          n ? dr / 1000.0 / n : 0.0, P.gen_dropped.exchange(0));
  ACO_LOG("perf: fg12 completion check: %u of %u generated frames were about to be presented before DLSS-G's end "
          "timestamp (guard timeouts %u) [done_fence=%s ts_guard=%d]",
          P.gen_early.exchange(0), P.gen_checked.exchange(0), P.gen_early_timeout.exchange(0),
          S.priv12 && fg_settings().fg_done_fence == "private" ? "private" : "shared", fg_settings().fg_ts_guard ? 1 : 0);
  double s[6];
  for (int i = 0; i < 6; ++i) s[i] = n ? P.seg_us[i].exchange(0) / 1000.0 / n : 0.0;
  ACO_LOG("perf: fg12 present thread steps (ms/job): pickup %.2f | copy %.2f, Present %.2f (generated) | wait %.2f | "
          "copy %.2f, Present %.2f (real)", s[0], s[1], s[2], s[3], s[4], s[5]);
  uint32_t ln = P.lag_split_n.exchange(0);
  double l0 = P.lag_start_sum.exchange(0), l1 = P.lag_gpu_sum.exchange(0), l2 = P.lag_wake_sum.exchange(0);
  if (ln)
    ACO_LOG("perf: fg12 DLSS-G lag split (first generated frame, ms after the game's Present): GPU start +%.2f, GPU "
            "duration %.2f, present thread awake %.2f after the GPU end (%u frames, multiplier %dx)",
            l0 / 1000.0 / ln, l1 / 1000.0 / ln, l2 / 1000.0 / ln, ln, g_mult.load());
  std::vector<int64_t> calls, rets;
  {
    std::lock_guard<std::mutex> lk(P.gaps_m);
    calls.swap(P.call_gaps);
    rets.swap(P.ret_gaps);
  }
  if (const size_t m = calls.size()) {
    std::sort(calls.begin(), calls.end());
    std::sort(rets.begin(), rets.end());
    ACO_LOG("perf: fg12 gaps between presents (ms, shortest / median / longest): calls %.2f / %.2f / %.2f, returns "
            "%.2f / %.2f / %.2f; %d of %d returns closer than 5.5 (DXVK hands them to Vulkan later, on its own thread)",
            calls[0] / 1000.0, calls[m / 2] / 1000.0, calls[m - 1] / 1000.0, rets[0] / 1000.0, rets[m / 2] / 1000.0,
            rets[m - 1] / 1000.0, int(std::lower_bound(rets.begin(), rets.end(), 5500) - rets.begin()), int(m));
  }
  P.perf_join_ms = 0;
  P.perf_join_n = 0;
  last = now;
}

void trace_poll(ID3D11Texture2D* bb) {
  const Config& cfg = fg_settings();
  int64_t now = now_us();
  if (!T.active) {
    if (now - T.last_check < 250000) return;
    T.last_check = now;
    std::wstring trigger = out_dir() + L"\\fgtrace-start";
    if (GetFileAttributesW(trigger.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    DeleteFileW(trigger.c_str());
    D3D11_TEXTURE2D_DESC d;
    bb->GetDesc(&d);
    std::lock_guard<std::mutex> lk(T.m);
    T.w = d.Width;
    T.h = std::min<UINT>(d.Height / 16, 128);
    T.y0 = d.Height * 9 / 32;  // above the player character in third person, below most of the sky
    T.fmt = d.Format;
    d.Height = T.h;
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    for (int i = 0; i < cfg.fg_trace_shots; ++i) {
      ID3D11Texture2D* t = nullptr;
      if (FAILED(S.dev ? S.dev->CreateTexture2D(&d, nullptr, &t) : E_FAIL)) break;
      T.stage.push_back(t);
    }
    T.ev.clear();
    T.ev.reserve(size_t(std::max(cfg.fg_trace_presents, 1)));
    T.max_ev = size_t(std::max(cfg.fg_trace_presents, 1));
    T.shots = 0;
    T.complete = false;
    T.active = true;
    ACO_LOG("fg12: trace started (%zu presents, %zu band shots %ux%u at y=%u)", T.max_ev, T.stage.size(), T.w, T.h, T.y0);
    return;
  }
  {
    std::lock_guard<std::mutex> lk(T.m);
    if (!T.complete) return;
  }
  join(0);
  std::wstring dir = out_dir() + L"\\fgtrace";
  CreateDirectoryW(dir.c_str(), nullptr);
  if (FILE* f = _wfopen((dir + L"\\presents.csv").c_str(), L"w")) {
    fprintf(f, "kind,frame,arrive_us,call_us,ret_us,half_us,interval_us,shot,gi,gn\n");
    for (const TraceEv& e : T.ev)
      fprintf(f, "%c,%llu,%lld,%lld,%lld,%d,%d,%d,%d,%d\n", e.kind, static_cast<unsigned long long>(e.frame),
              static_cast<long long>(e.arrive), static_cast<long long>(e.call), static_cast<long long>(e.ret), e.half_us,
              e.interval_us, e.shot, e.gi, e.gn);
    fclose(f);
  }
  if (FILE* f = _wfopen((dir + L"\\bands.bin").c_str(), L"wb")) {
    // Header: magic, width, height, count, bgra flag; then count * width * height * 4 bytes.
    bool bgra = T.fmt == DXGI_FORMAT_B8G8R8A8_UNORM || T.fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                T.fmt == DXGI_FORMAT_B8G8R8A8_TYPELESS;
    uint32_t hdr[5] = {0x42474641u, T.w, T.h, uint32_t(T.shots), bgra ? 1u : 0u};
    fwrite(hdr, sizeof(hdr), 1, f);
    std::vector<uint8_t> row(size_t(T.w) * 4);
    for (size_t i = 0; i < T.shots; ++i) {
      D3D11_MAPPED_SUBRESOURCE m{};
      if (FAILED(S.imm->Map(T.stage[i], 0, D3D11_MAP_READ, 0, &m))) {
        std::fill(row.begin(), row.end(), 0);
        for (UINT y = 0; y < T.h; ++y) fwrite(row.data(), 1, row.size(), f);
        continue;
      }
      for (UINT y = 0; y < T.h; ++y) fwrite(static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch, 1, row.size(), f);
      S.imm->Unmap(T.stage[i], 0);
    }
    fclose(f);
  }
  ACO_LOG("fg12: trace written (%zu presents, %zu shots) to out/fgtrace", T.ev.size(), T.shots);
  std::lock_guard<std::mutex> lk(T.m);
  for (auto*& t : T.stage) safe_release(t);
  T.stage.clear();
  T.active = false;
  T.complete = false;
}

} // namespace

bool fg12_proxy_on(IDXGISwapChain* sc) { return proxy_backbuffer(sc).Get() != nullptr; }
ID3D11Texture2D* fg12_proxy_texture(IDXGISwapChain* sc) { return proxy_backbuffer(sc).Detach(); }

// Also preserve a splash/auxiliary chain that requested a proxy before the
// game renderer was identified, and Present1, which has no FG presenter.
void fg12_copy_proxy(IDXGISwapChain* sc) {
  auto proxy = proxy_backbuffer(sc);
  if (!proxy) return;
  ComPtr<ID3D11Texture2D> bb;
  bb.Attach(real_backbuffer(sc));
  if (!bb) return;
  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> ctx;
  proxy->GetDevice(&dev);
  dev->GetImmediateContext(&ctx);
  ctx->CopyResource(bb.Get(), proxy.Get());
}

HRESULT fg12_get_buffer(IDXGISwapChain* sc, UINT index, const _GUID& riid, void** out, PFN_GetBuffer real,
                       bool eligible) {
  if (index != 0 || !out) return real(sc, index, riid, out);
  static std::mutex buffers;
  std::lock_guard lock(buffers);
  auto proxy = proxy_backbuffer(sc);
  if (proxy) return proxy->QueryInterface(riid, out);
  if (!eligible) return real(sc, index, riid, out);
  BOOL enabled = FALSE;
  UINT size = sizeof(enabled);
  if (FAILED(sc->GetPrivateData(kProxyMode, &size, &enabled))) {
    enabled = fg_settings().fg_mode == "d3d12" && fg_settings().fg_present_thread;
    sc->SetPrivateData(kProxyMode, sizeof(enabled), &enabled);
  }
  if (!enabled) return real(sc, index, riid, out);
  ComPtr<ID3D11Texture2D> swap_bb;
  HRESULT hr = real(sc, index, IID_PPV_ARGS(&swap_bb));
  if (FAILED(hr)) return hr;
  D3D11_TEXTURE2D_DESC d;
  swap_bb->GetDesc(&d);
  ComPtr<ID3D11Device> dev;
  swap_bb->GetDevice(&dev);
  d.MiscFlags = 0;
  d.CPUAccessFlags = 0;
  d.Usage = D3D11_USAGE_DEFAULT;
  hr = dev->CreateTexture2D(&d, nullptr, &proxy);
  ACO_LOG("fg12: proxy backbuffer %ux%u format %d bind 0x%x -> 0x%08lx", d.Width, d.Height, d.Format, d.BindFlags, hr);
  if (FAILED(hr) || FAILED(sc->SetPrivateDataInterface(kProxyTexture, proxy.Get())))
    return real(sc, index, riid, out);
  return proxy->QueryInterface(riid, out);
}

ID3D11Texture2D* fg12_ensure_proxy(IDXGISwapChain* sc) {
  ComPtr<ID3D11Texture2D> bb;
  bb.Attach(real_backbuffer(sc));
  if (!bb) return nullptr;
  D3D11_TEXTURE2D_DESC want{}, have{};
  bb->GetDesc(&want);
  auto proxy = proxy_backbuffer(sc);
  if (proxy) {
    proxy->GetDesc(&have);
    if (have.Width == want.Width && have.Height == want.Height && have.Format == want.Format) return proxy.Detach();
    fg12_drop_proxy(sc);
    proxy.Reset();
  }
  want.MiscFlags = want.CPUAccessFlags = 0;
  want.Usage = D3D11_USAGE_DEFAULT;
  ComPtr<ID3D11Device> dev;
  bb->GetDevice(&dev);
  if (FAILED(dev->CreateTexture2D(&want, nullptr, &proxy)) ||
      FAILED(sc->SetPrivateDataInterface(kProxyTexture, proxy.Get())))
    return nullptr;
  if (!P.ctx) enable_multithread(dev.Get());
  ACO_LOG("fg12: %ux%u format %d frames go through the present thread", want.Width, want.Height, want.Format);
  return proxy.Detach();
}

void fg12_flush_proxy(IDXGISwapChain* sc) {
  if (!fg12_proxy_on(sc)) return;
  if (P.ctx) join();
  fg12_copy_proxy(sc);
}

void fg12_drop_proxy(IDXGISwapChain* sc) {
  if (!fg12_proxy_on(sc)) return;
  if (P.ctx) join();
  sc->SetPrivateDataInterface(kProxyTexture, nullptr);
}

bool fg12_on_present_thread() { return g_present_tid && GetCurrentThreadId() == g_present_tid; }

void fg12_before_resize(IDXGISwapChain* sc) {
  if (fg12_proxy_on(sc) && P.ctx) join();
}

void fg12_after_resize(IDXGISwapChain* sc) {
  sc->SetPrivateDataInterface(kProxyTexture, nullptr);
}

float fg12_auto_cap() { return g_auto_cap.load(); }
bool fg12_generating() { return g_fg_generating.load(); }

bool fg12_supported(uint32_t vendor) {
  const Config& cfg = fg_settings();
  if (cfg.fg_mode != "d3d12") return false;
#ifdef PHAROS_FSR_FG
  if (cfg.fg_backend != "dlss") return true;  // FSR 3.1 runs on any D3D11 device
#endif
  return vendor == 0x10de;
}

#ifdef PHAROS_NEURAL
void fg12_start_device(IDXGISwapChain* sc) {
  static int presents = 0;  // as for generated frames: not among the game's own first steps
  if (P.init_state == 0 && ++presents >= 300) start_fg_device(sc);
}
int fg12_device(ID3D12Device** out) {
  const int state = P.init_state;
  if (state == 2 && S.fsr) return 3;  // FSR generates on Direct3D 11
  if (state == 2) *out = S.d12;
  return state;
}
#endif

#ifdef ANVIL11_FG
std::mutex& fg12_ngx_bootstrap_gate() { return g_ngx_bootstrap_gate; }
bool fg12_bootstrapping() { return P.init_state.load() == 1; }
bool fg12_started() { return P.init_state.load() == 2; }
bool fg12_bootstrap_failed() { return P.init_state.load() == 3; }
void fg12_start(IDXGISwapChain* sc) { start_fg_device(sc); }
void fg12_note_bootstrap_present() {
  if (!fg12_bootstrapping()) return;
  startup_watch_present();
  const auto count = ++g_bootstrap_presents;
  if (count == 1 || count % 300 == 0)
    ACO_LOG("fg12: waiting for bootstrap, %u real Presents completed", count);
}
#endif

void fg12_break_history() {
  S.reset = true;
  Stereo.reset = true;
#ifdef PHAROS_FG_PAIRS
  Pairs.reset = true;
#endif
  S.last_real_present = 0;
  S.frame_interval_us = 0;
  pacing_update(false);
}

// The display's refresh rate for [fg] refresh_hz=0 / target_hz=0: the swapchain's fullscreen mode, else
// the current display mode of the output the swapchain is on (under Wine: the X/Xwayland mode).
// Re-checked every 10 s (mode switches).
static void detect_refresh(IDXGISwapChain* sc) {
  static int64_t last = 0;
  int64_t now = now_us();
  if (last && now - last < 10000000) return;
  last = now;
  float sc_hz = 0, mode_hz = 0;
  DXGI_SWAP_CHAIN_DESC d{};
  BOOL fullscreen = FALSE;
  if (SUCCEEDED(sc->GetDesc(&d)) && d.BufferDesc.RefreshRate.Denominator)
    sc_hz = float(d.BufferDesc.RefreshRate.Numerator) / float(d.BufferDesc.RefreshRate.Denominator);
  sc->GetFullscreenState(&fullscreen, nullptr);
  IDXGIOutput* out = nullptr;
  if (SUCCEEDED(sc->GetContainingOutput(&out)) && out) {
    DXGI_OUTPUT_DESC od{};
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (SUCCEEDED(out->GetDesc(&od)) && GetMonitorInfoW(od.Monitor, &mi) &&
        EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1)
      mode_hz = float(dm.dmDisplayFrequency);
    out->Release();
  }
  if (mode_hz <= 0) {
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1)
      mode_hz = float(dm.dmDisplayFrequency);
  }
  float hz = fullscreen && sc_hz > 1 ? sc_hz : mode_hz > 0 ? mode_hz : sc_hz > 1 ? sc_hz : 0;
  if (std::fabs(hz - g_display_hz.load()) > 0.5f) {
    ACO_LOG("fg12: display refresh %.2f Hz (swapchain mode %.2f Hz, %s; display mode %.0f Hz); [fg] refresh_hz=%.0f "
            "target_hz=%.0f -> target %.0f presents/s", hz, sc_hz, fullscreen ? "fullscreen" : "windowed", mode_hz,
            fg_settings().fg_refresh_hz, fg_settings().fg_target_hz, fg_settings().fg_target_hz > 0 ? fg_settings().fg_target_hz :
            fg_settings().fg_refresh_hz > 0 ? fg_settings().fg_refresh_hz : hz);
    g_display_hz = hz;
  }
}

// Runtime Frame Generation on/off ([fg] toggle_key, default F9; initial state [fg] enabled). The
// D3D12 device, NGX and the present thread stay alive while off; frames then go out like mode=off.
bool g_fg_on = true;
void update_toggle() {
  const Config& cfg = fg_settings();
  static bool init = false, last_cfg = true, key_was_down = false;
  if (!init || cfg.fg_enabled != last_cfg) {  // start-up, or [fg] enabled changed in the live ini
    if (init) ACO_LOG("fg12: [fg] enabled=%d in the ini -> Frame Generation %s", cfg.fg_enabled, cfg.fg_enabled ? "on" : "off");
    init = true;
    last_cfg = cfg.fg_enabled;
    g_fg_on = cfg.fg_enabled;
    S.reset = true;
  }
  if (int vk = function_key(std::string_view(cfg.fg_toggle_key))) {
    bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
    if (down && !key_was_down) {
      g_fg_on = !g_fg_on;
      S.reset = true;  // first evaluation after re-enabling: no stale history
      S.last_real_present = 0;
      ACO_LOG("fg12: hotkey %s -> Frame Generation %s", cfg.fg_toggle_key.c_str(), g_fg_on ? "on" : "off");
    }
    key_was_down = down;
  }
}

// Configure each color/size/count combination once. A temporary allocation failure
// can recover without relaunching. A shader compile failure waits for a mode change.
static bool prepare_output(IDXGISwapChain* sc, const D3D11_TEXTURE2D_DESC& bd, FgSceneRegion region,
                           UINT count, bool proxy, int64_t now) {
  struct Output {
    UINT w, h, count;
    DXGI_FORMAT format;
    DXGI_COLOR_SPACE_TYPE cs;
    FgSceneRegion region;
    bool operator==(const Output&) const = default;
  };
  static Output last{};
  static bool ready = false;
  static int64_t next_try = 0;
  Output current{bd.Width, bd.Height, count, bd.Format, fg_color::space(sc, bd.Format), region};
  if (last != current) {
    if (last.cs != current.cs || last.format != current.format) {
      ACO_LOG("fg12: DXGI color space %u format %u, DLSS-G %s", unsigned(current.cs), unsigned(bd.Format),
              fg_color::needs_pq(current.cs, bd.Format) ? "HDR10 (scRGB conversion)" :
              !fg_color::supported(current.cs, bd.Format) ? "unavailable for this color encoding" :
              fg_color::is_hdr(current.cs) ? "native HDR10" : "SDR");
      S.converter.retry_shader();
    }
    last = current;
    S.color_space = current.cs;
    S.reset = true;
    ready = false;
    next_try = 0;
  }
  if (ready) return true;
  bool convert = fg_color::needs_pq(current.cs, bd.Format);
  if (!fg_color::supported(current.cs, bd.Format) || (convert && S.converter.compiler_failed()) || now < next_try)
    return false;
  if (S.fsr && fg_color::is_hdr(current.cs)) {  // FSR here is wired for SDR (sRGB) back buffers only
    static bool logged = false;
    if (!logged) ACO_LOG("fg12: FSR frame generation runs on SDR back buffers; HDR (color space %u) presents normally",
                         unsigned(current.cs));
    logged = true;
    return false;
  }
  // Old command lists and texture sets may still be in use by a queued present or GPU evaluation.
  if (proxy && !join(0)) return false;
  if (S.done12) {
    wait_d3d12(S.done_value);
    if (wait_fence()->GetCompletedValue() < S.done_value) return false;
  }
  ready = ensure_textures(bd, count, convert, region);
  if (!ready) {
    if (!next_try) ACO_LOG("fg12: texture or color-conversion setup failed; presenting real frames");
    next_try = now + 2000000;
  }
  return ready;
}

static void update_frame_latency(IDXGISwapChain* sc) {
  // Diagnostics: DXVK makes each Present wait until the present this many presents back is done.
  static int64_t last = 0;
  if (now_us() - last > 10000000) {
    last = now_us();
    IDXGIDevice1* d1 = nullptr;
    UINT lat = 0;
    if (SUCCEEDED(sc->GetDevice(__uuidof(IDXGIDevice1), reinterpret_cast<void**>(&d1)))) {
      d1->GetMaximumFrameLatency(&lat);
      d1->Release();
    }
    int want = fg_settings().fg_frame_latency;
    if (want > 0 && fg_settings().fg_mode == "d3d12" && lat != UINT(want) &&
        SUCCEEDED(sc->GetDevice(__uuidof(IDXGIDevice1), reinterpret_cast<void**>(&d1)))) {
      d1->SetMaximumFrameLatency(want);
      d1->Release();
      ACO_LOG("fg12: maximum frame latency %u -> %d", lat, want);
    }
    ACO_LOG("fg12: game's maximum frame latency %u", lat);
  }
}

static void start_fg_device(IDXGISwapChain* sc) {
  if (P.init_state != 0) return;
  ID3D11Device* dev = nullptr;
  if (FAILED(sc->GetDevice(IID_PPV_ARGS(&dev)))) return;
#ifdef ANVIL11_FG
  const int delay_ms = anvil11::fg::bootstrap_delay_ms();
  g_bootstrap_presents = 0;
  ACO_LOG("fg12: pausing D3D11 NGX calls during bootstrap; keeping the native Present path");
#else
  constexpr int delay_ms = 0;
#endif
  P.init_state = 1;
  std::thread([dev, delay_ms] {
#ifdef ANVIL11_FG
    std::unique_lock bootstrap(g_ngx_bootstrap_gate);
#endif
    int64_t t0 = now_us();
    startup_watch_begin();
    if (delay_ms > 0) {
      ACO_LOG("fg12: lab holding the bootstrap gate for %d ms", delay_ms);
      Sleep(DWORD(delay_ms));
    }
    bool ok;
    {
      const std::lock_guard devices(device_gate());  // no other device may be created meanwhile
      ok = init(dev);
    }
#ifdef PHAROS_FSR_FG
    // FSR 3.1 when [fg] backend asks for it (or auto off NVIDIA: init stopped before D3D12), and as
    // auto's fallback when DLSS-G can't start (D3D12, NGX or the feature unavailable).
    if (!ok && S.dev && fg_settings().fg_backend != "dlss") ok = init_fsr();
#endif
    startup_watch_end();
#ifdef ANVIL11_FG
    // The real-frame HDR compositor may resume NGX as soon as it sees state 2 or 3.
    bootstrap.unlock();
#endif
    dev->Release();
    ACO_LOG("fg12: %s (init thread, %.2f s)", ok ? "ready" : "unavailable, presenting normally", (now_us() - t0) / 1e6);
    P.init_state = ok ? 2 : 3;
#ifdef ANVIL11_FG
    ACO_LOG("fg12: bootstrap completed after %u real Presents on the native path", g_bootstrap_presents.load());
#endif
  }).detach();
}

static void record_cadence(int64_t arrive, int64_t joined) {
  // Exclude present-thread queue waits from render time. A single hitch has limited weight.
  static int64_t joined_prev = 0;
  if (S.last_real_present) {
    double dt = double(arrive - S.last_real_present - joined_prev);
    if (dt < 1000) dt = 1000;
    if (S.frame_interval_us > 0 && dt > 2.5 * S.frame_interval_us) dt = 2.5 * S.frame_interval_us;
    S.frame_interval_us = S.frame_interval_us > 0 ? S.frame_interval_us * 0.9 + dt * 0.1 : std::min(dt, 50000.0);
  }
  S.last_real_present = arrive;
  joined_prev = joined;
  pacing_update(true);
  ++S.perf_real;
  perf_report();
}

// Observe only the inline mono adapter's physical Presents. The common SDR tracer,
// the stereo backend and the Pharos/Aegis presenter keep their own accounting.
static HRESULT mono_present_leg(PFN_RealPresent real, IDXGISwapChain* sc, UINT sync, UINT flags,
                                [[maybe_unused]] ID3D11Texture2D* dst, [[maybe_unused]] uint64_t serial,
                                [[maybe_unused]] unsigned index, [[maybe_unused]] unsigned multiplier) {
#ifdef ANVIL11_FG
  if (anvil11::hdr_fg_capture::active.load(std::memory_order_acquire)) {
    const auto ticket = anvil11::hdr_fg_capture::before(sc, dst, serial, index, multiplier);
    const auto hr = real(sc, sync, flags);
    anvil11::hdr_fg_capture::after(ticket, hr);
    return hr;
  }
#endif
  return real(sc, sync, flags);
}

bool fg12_present(IDXGISwapChain* sc, UINT sync, UINT flags, PFN_RealPresent real, HRESULT* hr, uint64_t frames, const FgInputs* external,
                  const FgHdrOverlay* hdr_overlay) {
  const Config& cfg = fg_settings();
  if (Stereo.active) {
    Stereo.active = false;
    fg12_break_history();
  }
#ifdef PHAROS_FG_PAIRS
  if (Pairs.active) {  // 3D was switched off on a swapchain of the game's own width
    Pairs.active = false;
    fg12_break_history();
  }
#endif
  if (external && P.init_state == 1) return false;  // pass the real frame through while the worker runs
  if (P.init_state == 1) startup_watch_present();
  update_frame_latency(sc);
  auto proxy_bb = proxy_backbuffer(sc);
  const bool proxy = proxy_bb.Get() != nullptr;
  if (hdr_overlay && (!external || !hdr_overlay->generation || !hdr_overlay->compose || proxy ||
                      !cfg.fg_hudless || cfg.fg_show != "both" || cfg.fg_sync != "cpu")) {
    fg12_break_history();
    return false;
  }
  if (proxy && !P.ctx) {
    ComPtr<ID3D11Device> dev;
    proxy_bb->GetDevice(&dev);
    enable_multithread(dev.Get());
  }
  int64_t arrive = now_us();
  const int64_t join_at_arrive = g_join_us;
  // The previous frame's presents may still be running (they use the other texture set); the one
  // before must be done before we reuse its set.
  if (proxy) join(cfg.fg_sync == "gpu" ? 0 : cfg.fg_sets >= 3 ? 2 : 1);

  // NGX/D3D12 initialisation runs on its own thread; presents stay normal until it is ready.
  update_toggle();
  const bool qualified_external = external && external->mv && external->depth &&
                                  (!cfg.fg_hudless || external->hudless) && external->cam.valid;
  // The inline ports start D3D12 only with complete scene inputs. Once ready, keep
  // handling the intervals in which those inputs are absent.
  const bool want_init = cfg.fg_mode == "d3d12" && frames >= 300 &&
                         (!external || qualified_external || P.init_state != 0);
  // Aegis's portrait dialogue: the game renders a 16:9 frame of which a crop is presented
  // (core/vswap.h); its motion and depth don't match the presented frame, so no generation.
#ifdef AEGIS_ODYSSEY
  const bool want = want_init && g_fg_on && !vswap_active();
#else
  const bool want = want_init && g_fg_on;
#endif
  if (!want) S.reset = true;
  if (want_init) start_fg_device(sc);
  if (external && P.init_state == 1) return false;
  bool done = false;
  bool generated = false;
  FgInputs in{};
  bool have_in = false;
  if (want && P.init_state == 2) {
    if (external) {
      in = *external;
      have_in = qualified_external;
    }
#ifndef ANVIL11_FG
    else {
      have_in = upscaler_fg_inputs(&in);
    }
#endif
    if (!have_in) {  // no matched scene inputs (menus, loading): present normally
      S.reset = true;
      static int64_t last = 0;
      if (now_us() - last > 5000000) {
        last = now_us();
        ACO_LOG("fg12: no matched scene inputs this frame - presenting normally");
      }
    }
  }
  ID3D11Texture2D* bb = proxy ? proxy_bb.Detach() : real_backbuffer(sc);
  const bool inline_trace = external && P.init_state == 2;
  if (bb && (proxy || inline_trace)) trace_poll(bb);
  if (have_in && bb) {
    detect_refresh(sc);
    if (in.frame != S.last_input_frame + 1) S.reset = true;
    S.last_input_frame = in.frame;
    D3D11_TEXTURE2D_DESC bd;
    bb->GetDesc(&bd);
    const bool fitted = in.scene_region != FgSceneRegion{};
    const bool hdr_supported = !hdr_overlay || (!fitted && bd.SampleDesc.Count == 1 &&
        fg_color::needs_pq(fg_color::space(sc, bd.Format), bd.Format));
    const bool fit_supported = !fitted || (external && in.scene_region.fits(bd.Width, bd.Height) &&
                                         bd.SampleDesc.Count == 1 && bd.MipLevels == 1 && bd.ArraySize == 1 &&
                                         fg_color::space(sc, bd.Format) == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    // Multiplier of this frame (fixed [fg] count, or the dynamic choice) and the generated frames the
    // feature and texture sets are made for (count_max with count=auto, so the multiplier can change
    // per frame without re-creating anything).
    int lo, hi;
    mult_range(lo, hi);
    const unsigned n_gen = unsigned(std::max(lo, std::min(hi, g_mult.load())) - 1);
    const unsigned feat_gen = unsigned(hi - 1);
    if (!fit_supported || !hdr_supported) S.reset = true;
    if (fit_supported && hdr_supported && prepare_output(sc, bd, in.scene_region, feat_gen, proxy, arrive)) {
      bool reusable = true;
      bool verify = cfg.fg_verify && !fitted && verify_textures(S.cur->real);
      if (verify && S.verify_pending > 0 && --S.verify_pending == 0) verify_read();
      if (cfg.fg_sync != "gpu") {
        // Frames alternate between two texture sets; the one we're about to overwrite was last read
        // and written by the evaluation two frames ago (normally long done).
        swap_sets();
        if (!S.fsr && wait_fence()->GetCompletedValue() < S.cur->eval_v) {
          ++S.perf_cpu_waits;
          reusable = wait_eval(S.cur->eval_v, S.game_event, 200) || !external;
        }
      }
      Set& st = *S.cur;
      ID3D11Texture2D* prev_real = cfg.fg_sync != "gpu" ? S.prev->real : nullptr;  // previous real frame
      if (reusable) S.imm->CopyResource(st.real, bb);
#ifdef ANVIL11_FG
      // Seed fresh temporal history on both sides of the bounded synthetic chart trial.
      static uint64_t previous_chart = 0;
      const uint64_t chart = hdr_overlay ? hdr_overlay->diagnostic_chart : 0;
      if (chart != previous_chart) { S.reset = true; previous_chart = chart; }
#else
      constexpr uint64_t chart = 0;
#endif
      const bool warming_up = external && S.reset;
      if (reusable && generate(in, bb, st, S.mono, {n_gen, feat_gen, ++S.backbuffer_id},
                               S.reset, false, hdr_overlay != nullptr, frames, chart)) {
        if (warming_up) st.n_gen = 0;
        if (verify && S.verify_pending <= 0 && now_us() - S.verify_last > 2000000 && st.n_gen) {
          // The generated frame closest to the midpoint.
          S.verify_last = now_us();
          S.imm->CopyResource(S.stage[0], prev_real ? prev_real : st.real);
          wait_eval(st.eval_v, S.game_event, 200);
          S.imm->CopyResource(S.stage[1], display_output(st, st.n_gen / 2, false));
          S.imm->CopyResource(S.stage[2], st.real);
          S.verify_pending = 4;
        }
        // Pacing step: presents one interval / multiplier apart (2x: half an interval). The interval
        // counts at most 50 ms (never hold a real frame more than 25 ms at 2x).
        const int64_t mult = int64_t(st.n_gen) + 1;
        int64_t step = cfg.fg_pacing && S.frame_interval_us > 0
                           ? static_cast<int64_t>(std::min(S.frame_interval_us, 50000.0) / double(mult))
                           : 0;
        unsigned shown = st.n_gen;
        if (external && !st.n_gen) {
          // The first frame after a gap seeds DLSS-G. The backbuffer remains the game's frame.
          shown = 0;
        } else if (proxy && fg_settings().fg_present_thread == 1) {
          // All presents (generated now, then one step apart, real last) on the present thread.
          enqueue(sc, real, sync, flags, step, cfg.fg_show, arrive, st);
          *hr = P.hr;
        } else {
          if (proxy) join(0);
          ComPtr<ID3D11Texture2D> physical;
          ID3D11Texture2D* dst = proxy ? real_backbuffer(sc) : bb;
          if (dst) {
            shown = 0;
            for (unsigned k = 0; k < st.n_gen; ++k) {
#ifdef PHAROS_FSR_FG
              if (S.fsr) fsr_wait(st.fsr_done[k].Get(), 200);
#endif
              if (cfg.fg_sync != "gpu" && !wait_eval(st.gen_v[k], S.game_event, 200) && external) {
                S.reset = true;
                break;
              }
              if (external && k == 0) {
                P.ready_lag_sum += now_us() - arrive;
                ++P.ready_lag_n;
              }
              if (k && step > 0) wait_until(now_us() + step);
              if (hdr_overlay) {
                physical.Attach(real_backbuffer(sc));
                if (!physical) { S.reset = true; break; }
                dst = physical.Get();
#ifdef ANVIL11_FG
                if (anvil11::hdr_fg_capture::pq_active.load(std::memory_order_acquire))
                  anvil11::hdr_fg_capture::pq_generated(frames, k + 1, st.out[k].t11);
#endif
                if (!hdr_overlay->compose(sc, hdr_overlay->generation, in.frame, dst, display_output(st, k, false))) {
                  S.reset = true;
                  break;
                }
              } else {
                fill(dst, true, cfg.fg_show, st, k);
              }
              const int ti = inline_trace ? trace_begin('G', frames, arrive, step, dst, S.imm, k + 1, int(mult)) : -1;
              const int64_t call = now_us();
              *hr = mono_present_leg(real, sc, sync, flags, dst, frames, k + 1, unsigned(mult));
              trace_end(ti, *hr == S_OK);
              if (*hr == S_OK) {
                frame_metrics_present(FrameKind::generated, arrive, call, now_us());
                ++shown;
              } else if (external) {
                S.reset = true;
                break;
              }
            }
            if (shown && step > 0) wait_until(now_us() + step);
            if (hdr_overlay) {
              physical.Attach(real_backbuffer(sc));
              if (physical) dst = physical.Get();
              else { dst = bb; S.reset = true; }
            }
            fill(dst, false, cfg.fg_show, st, 0);
            // G uses the requested interpolation denominator. The real row records the multiplier
            // actually shown so a fence timeout or skipped Present cannot look like a complete set.
            const int ti = inline_trace
                               ? trace_begin(shown ? 'R' : 'N', frames, arrive, step, dst, S.imm, 0, int(shown + 1))
                               : -1;
            const int64_t call = now_us();
            *hr = mono_present_leg(real, sc, sync, flags, dst, frames, 0, shown + 1);
            trace_end(ti, *hr == S_OK);
            if (*hr == S_OK) frame_metrics_present(shown ? FrameKind::real : FrameKind::alone, arrive, call, now_us());
            if (proxy) dst->Release();
          }
        }
        if (external && shown < st.n_gen) {
          ++S.perf_fail;
          if (S.perf_fail == 1)
            ACO_LOG("fg12: incomplete inline batch (displayed %u of %u generated); restoring the real frame", shown,
                    st.n_gen);
        }
        generated = shown != 0;
        S.perf_generated += shown;
        done = !external || st.n_gen != 0;
      } else {
        if (external) S.reset = true;
        ++S.perf_fail;
      }
    }
  }
  if (have_in && !external) {
    safe_release(in.mv);
    safe_release(in.depth);
    safe_release(in.hudless);
  }
  if (!done && bb && inline_trace && T.active) {
    const int ti = trace_begin('N', frames, arrive, 0, bb, S.imm);
    const int64_t call = now_us();
    *hr = real(sc, sync, flags);
    trace_end(ti, *hr == S_OK);
    if (*hr == S_OK) frame_metrics_present(FrameKind::alone, arrive, call, now_us());
    done = true;
  }
  if (!done && proxy && bb) {
    // A normal present of the game's frame (after any queued FG presents).
    join(0);
    int ti = -1;
    if (ID3D11Texture2D* swap_bb = real_backbuffer(sc)) {
      P.ctx->CopyResource(swap_bb, bb);
      ti = trace_begin('N', frames, arrive, 0, swap_bb, P.ctx);
      swap_bb->Release();
    }
    const int64_t call = now_us();
    *hr = real(sc, sync, flags);
    trace_end(ti);
    frame_metrics_present(FrameKind::alone, arrive, call, now_us());
    done = true;
  }
  safe_release(bb);
  if (!generated) {
    // No Frame Generation for this frame (toggled off, menus, loading): the next FG frame's interval
    // must not span the gap. (It did: after e.g. 30 s with FG off the EMA jumped to ~3 s, the real
    // present then waited half of that and the game, blocked in join, ran at 2 fps for half a minute
    // while the EMA decayed - also after every menu or loading screen.)
    S.last_real_present = 0;
    pacing_update(false);
    return done;
  }

  record_cadence(arrive, g_join_us - join_at_arrive);
  if (proxy) perf_join_report();
  return true;
}

namespace {
bool eye_texture(ID3D11Resource* resource, DXGI_FORMAT format, UINT width, UINT height, UINT samples = 1) {
  ComPtr<ID3D11Texture2D> texture;
  if (!resource || FAILED(resource->QueryInterface(IID_PPV_ARGS(&texture)))) return false;
  D3D11_TEXTURE2D_DESC desc{};
  texture->GetDesc(&desc);
  return desc.Format == format && desc.Width == width && desc.Height == height && desc.SampleDesc.Count == samples &&
         desc.ArraySize == 1 && desc.MipLevels == 1;
}

bool stereo_sources(const FgStereoInputs& inputs, D3D11_TEXTURE2D_DESC& color, bool hudless) {
  if (!inputs.compose || !inputs.color[0] || !inputs.color[1] || inputs.color[0] == inputs.color[1] ||
      inputs.eye[0].frame != inputs.eye[1].frame || inputs.eye[0].mv == inputs.eye[1].mv ||
      inputs.eye[0].depth == inputs.eye[1].depth || inputs.eye[0].render_w != inputs.eye[1].render_w ||
      inputs.eye[0].render_h != inputs.eye[1].render_h ||
      (hudless && inputs.eye[0].hudless == inputs.eye[1].hudless))
    return false;
  inputs.color[0]->GetDesc(&color);
  const bool sdr = color.Format == DXGI_FORMAT_R8G8B8A8_UNORM || color.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
  if (!sdr || color.SampleDesc.Count != 1 || color.ArraySize != 1 || color.MipLevels != 1)
    return false;
  const auto scene = matched_fg_scene_region(inputs.eye[0].scene_region, inputs.eye[1].scene_region,
                                             color.Width, color.Height);
  if (!scene) return false;
  for (unsigned i = 0; i < 2; ++i) {
    const auto& in = inputs.eye[i];
    if (!camera_from(in.cam, false).ok || !eye_texture(inputs.color[i], color.Format, color.Width, color.Height) ||
        !eye_texture(in.depth, DXGI_FORMAT_R32_FLOAT, in.render_w, in.render_h) ||
        !eye_texture(in.mv, DXGI_FORMAT_R16G16_FLOAT, in.render_w, in.render_h) ||
        (hudless && !eye_texture(in.hudless, color.Format, scene->width, scene->height)))
      return false;
  }
  return true;
}

bool stereo_resources(D3D11_TEXTURE2D_DESC eye, D3D11_TEXTURE2D_DESC output, FgSceneRegion region, unsigned count) {
  const UINT64 last = std::max(Stereo.eye[0].textures.eval_v, Stereo.eye[1].textures.eval_v);
  if (!wait_eval(last, S.game_event, 200)) return false;
  const auto scene = region.resolved(eye.Width, eye.Height);
  eye.MiscFlags = eye.CPUAccessFlags = 0;
  eye.Usage = D3D11_USAGE_DEFAULT;
  eye.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  for (auto& stream : Stereo.eye) {
    auto& st = stream.textures;
    st.region = region;
    if (region != FgSceneRegion{} && !eye_texture(stream.composed.Get(), eye.Format, eye.Width, eye.Height) &&
        FAILED(S.dev->CreateTexture2D(&eye, nullptr, stream.composed.ReleaseAndGetAddressOf()))) return false;
    if (region == FgSceneRegion{}) stream.composed.Reset();
    if (!make_shared(st.color, scene.width, scene.height, eye.Format, false)) return false;
    for (unsigned j = 0; j < count; ++j)
      if (!make_shared(st.out[j], scene.width, scene.height, eye.Format, true)) return false;
    for (unsigned j = count; j < unsigned(kMaxGen); ++j) st.out[j].release();
  }
  if (!eye_texture(Stereo.rendered.Get(), output.Format, output.Width, output.Height)) {
    Stereo.rendered.Reset();
    output.MiscFlags = output.BindFlags = output.CPUAccessFlags = 0;
    output.Usage = D3D11_USAGE_DEFAULT;
    if (FAILED(S.dev->CreateTexture2D(&output, nullptr, &Stereo.rendered))) return false;
  }
  return true;
}

bool stereo_device(const FgStereoInputs& inputs, ID3D11Texture2D* target) {
  for (unsigned i = 0; i < 2; ++i) {
    for (auto* resource : {static_cast<ID3D11Resource*>(inputs.color[i]), inputs.eye[i].depth,
                           static_cast<ID3D11Resource*>(inputs.eye[i].mv),
                           static_cast<ID3D11Resource*>(inputs.eye[i].hudless),
                           static_cast<ID3D11Resource*>(inputs.overlay[i])}) {
      if (!resource) continue;
      ComPtr<ID3D11Device> device;
      resource->GetDevice(&device);
      if (device.Get() != static_cast<ID3D11Device*>(S.dev)) return false;
    }
  }
  ComPtr<ID3D11Device> device;
  target->GetDevice(&device);
  return device.Get() == static_cast<ID3D11Device*>(S.dev);
}
}  // namespace

bool fg12_present_stereo(IDXGISwapChain* sc, UINT sync, UINT flags, PFN_RealPresent real, HRESULT* hr, uint64_t frames,
                         const FgStereoInputs& inputs) {
  const Config& cfg = fg_settings();
  if (S.fsr) {  // stereo frame generation is DLSS-G only
    static bool logged = false;
    if (!logged) ACO_LOG("fg12: stereo frame generation is DLSS-G only: FSR 3.1 leaves stereo frames to present normally");
    logged = true;
    return false;
  }
  if (!Stereo.active) {
    Stereo.active = true;
    fg12_break_history();
  }
  auto fallback = [] {
    fg12_break_history();
    return false;
  };
  update_toggle();
  D3D11_TEXTURE2D_DESC eye_desc{};
  if (!g_fg_on || cfg.fg_mode != "d3d12" || cfg.fg_present_thread != 0 || !cfg.fg_skip.empty() ||
      (flags & (DXGI_PRESENT_TEST | DXGI_PRESENT_DO_NOT_WAIT | DXGI_PRESENT_RESTART)) ||
      frames < 300 || !stereo_sources(inputs, eye_desc, cfg.fg_hudless))
    return fallback();
  start_fg_device(sc);
  if (P.init_state != 2) return fallback();
  ComPtr<ID3D11Texture2D> output;
  output.Attach(real_backbuffer(sc));
  if (!output) return fallback();
  D3D11_TEXTURE2D_DESC bd{};
  output->GetDesc(&bd);
  if (bd.Format != eye_desc.Format || bd.SampleDesc.Count != 1 || bd.ArraySize != 1 || bd.MipLevels != 1 ||
      fg_color::space(sc, bd.Format) != DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ||
      !stereo_device(inputs, output.Get()))
    return fallback();

  const int64_t arrive = now_us();
  detect_refresh(sc);
  trace_poll(output.Get());
  int lo, hi;
  mult_range(lo, hi);
  const unsigned n_gen = unsigned(std::clamp(g_mult.load(), lo, hi) - 1);
  const unsigned feat_gen = unsigned(hi - 1);
  const auto region = inputs.eye[0].scene_region;
  const auto scene = region.resolved(eye_desc.Width, eye_desc.Height);
  const bool recompose = cfg.fg_hudless && inputs.draw_overlay &&
                         inputs.overlay[0] != inputs.overlay[1] &&
                         eye_texture(inputs.overlay[0], DXGI_FORMAT_R8G8B8A8_UNORM, scene.width, scene.height, 2) &&
                         eye_texture(inputs.overlay[1], DXGI_FORMAT_R8G8B8A8_UNORM, scene.width, scene.height, 2);
  if (arrive < Stereo.retry_at) return fallback();
  if (!stereo_resources(eye_desc, bd, region, feat_gen)) {
    Stereo.retry_at = arrive + 2000000;
    return fallback();
  }
  if (Stereo.recompose_hud != recompose) {
    static unsigned hud_notices = 0;
    if (hud_notices++ < 8)
      ACO_LOG("fg12: stereo native HUD recomposition %s", recompose ? "on" : "off");
  }
  Stereo.reset |= inputs.eye[0].frame != Stereo.last_input_frame + 1 || Stereo.scene_region != region ||
                  Stereo.recompose_hud != recompose;
  Stereo.last_input_frame = inputs.eye[0].frame;
  Stereo.scene_region = region;
  Stereo.recompose_hud = recompose;
  const Interpolation interp{n_gen, feat_gen, ++S.backbuffer_id};
  for (unsigned i = 0; i < 2; ++i) {
    const auto& input = inputs.eye[i];
    if (!ensure_feature(Stereo.eye[i].feature, scene.width, scene.height, input.render_w, input.render_h,
                        eye_desc.Format, feat_gen, Stereo.reset))
      return fallback();
  }
  const bool warming_up = Stereo.reset;
  for (unsigned i = 0; i < 2; ++i) {
    auto& eye = Stereo.eye[i];
    bool reset = Stereo.reset;
    auto* backbuffer = recompose ? inputs.eye[i].hudless : inputs.color[i];
    if (!generate(inputs.eye[i], backbuffer, eye.textures, eye.feature, interp, reset, recompose)) return fallback();
  }
  Stereo.reset = false;
  if (warming_up) {
    // The seeded stereo pair still presents a real frame. Its arrival supplies the cadence
    // sample for the first generated batch after a history reset.
    S.last_real_present = arrive;
    static unsigned logged = 0;
    if (logged++ < 6)
      ACO_LOG("fg12: stereo histories seeded together (eye %ux%u, %u generated per eye)",
              scene.width, scene.height, n_gen);
    return false;
  }

  if (S.frame_interval_us <= 0 && S.last_real_present)
    S.frame_interval_us = std::clamp(double(arrive - S.last_real_present), 1000.0, 50000.0);
  const int64_t step = cfg.fg_pacing && S.frame_interval_us > 0
                           ? int64_t(std::min(S.frame_interval_us, 50000.0) / double(n_gen + 1))
                           : 0;
  S.imm->CopyResource(Stereo.rendered.Get(), output.Get());
  unsigned shown = 0;
  for (unsigned i = 0; i < n_gen; ++i) {
    auto& left = Stereo.eye[0].textures;
    auto& right = Stereo.eye[1].textures;
    if (!wait_eval(std::max(left.gen_v[i], right.gen_v[i]), S.game_event, 200)) break;
    if (i == 0) {
      P.ready_lag_sum += now_us() - arrive;
      ++P.ready_lag_n;
    } else if (step > 0) {
      wait_until(now_us() + step);
    }
    ID3D11Texture2D* colors[] = {left.out[i].t11, right.out[i].t11};
    ComPtr<ID3D11Texture2D> composited[2];
    if (recompose) {
      if (!inputs.draw_overlay(0, colors[0], inputs.overlay[0], composited[0].GetAddressOf()) ||
          !inputs.draw_overlay(1, colors[1], inputs.overlay[1], composited[1].GetAddressOf()))
        break;
      colors[0] = composited[0].Get();
      colors[1] = composited[1].Get();
    }
    if (region != FgSceneRegion{}) {
      for (unsigned eye = 0; eye < 2; ++eye) {
        auto* full = Stereo.eye[eye].composed.Get();
        place_scene_region(S.imm, full, inputs.color[eye], colors[eye], region);
        colors[eye] = full;
      }
    }
    if (!inputs.compose(output.Get(), colors[0], colors[1])) break;
    const int ti = trace_begin('G', frames, arrive, step, output.Get(), S.imm, i + 1, n_gen + 1);
    const int64_t call = now_us();
    *hr = real(sc, sync, flags);
    trace_end(ti, *hr == S_OK);
    if (*hr != S_OK) break;
    frame_metrics_present(FrameKind::generated, arrive, call, now_us());
    ++shown;
  }
  if (shown && step > 0) wait_until(now_us() + step);
  S.imm->CopyResource(output.Get(), Stereo.rendered.Get());
  const int ti = trace_begin(shown ? 'R' : 'N', frames, arrive, step, output.Get(), S.imm, 0, shown + 1);
  const int64_t call = now_us();
  *hr = real(sc, sync, flags);
  trace_end(ti, *hr == S_OK);
  if (*hr == S_OK) frame_metrics_present(shown ? FrameKind::real : FrameKind::alone, arrive, call, now_us());
  S.perf_generated += shown;
  if (shown != n_gen || *hr != S_OK) {
    ++S.perf_fail;
    if (S.perf_fail == 1)
      ACO_LOG("fg12: incomplete stereo batch (displayed %u of %u eye pairs); restoring the real pair", shown, n_gen);
    fg12_break_history();
  } else {
    static bool logged = false;
    if (!logged) {
      ACO_LOG("fg12: presented %u generated stereo pair(s) followed by the rendered pair", shown);
      logged = true;
    }
    record_cadence(arrive, 0);
  }
  return true;
}

#ifdef ANVIL11_FG
bool fg12_stereo_matched(const FgStereoInputs& inputs) {
  D3D11_TEXTURE2D_DESC color{};
  return stereo_sources(inputs, color, fg_settings().fg_hudless);
}
#endif

#ifdef PHAROS_FG_PAIRS
#ifndef ANVIL11_FG
const FgNote* fg12_pairs_blocked(IDXGISwapChain* sc) {
  static constexpr FgNote off = "switched off";
  static constexpr FgNote gpu{"off: it needs an NVIDIA GPU", "off: in 3D it needs DLSS Frame Generation, so an NVIDIA GPU"};
  static constexpr FgNote fsr{"off: set Frame generator to DLSS or Automatic",
                              "off: FSR 3.1 doesn't generate frames in 3D; set the frame generator to DLSS or Automatic"};
  static constexpr FgNote failed{"off: DLSS Frame Generation couldn't start",
                                 "off: DLSS Frame Generation couldn't start, and FSR 3.1 doesn't work in 3D"};
  static constexpr FgNote thread{"off: turn Present thread on, restart the game",
                                 "off: in 3D it needs the present thread ([fg] present_thread)"};
  static constexpr FgNote hdr{"off: turn the game's HDR off", "off: in 3D it needs the game's HDR off"};
  const Config& cfg = fg_settings();
  update_toggle();
  if (cfg.fg_mode != "d3d12" || !g_fg_on) return &off;
  static UINT vendor = [&] {
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC d{};
    if (SUCCEEDED(sc->GetDevice(IID_PPV_ARGS(&dxgi))) && SUCCEEDED(dxgi->GetAdapter(&adapter))) adapter->GetDesc(&d);
    return d.VendorId;
  }();
  if (vendor != 0x10de) return &gpu;
  if (cfg.fg_backend == "fsr") return &fsr;
  if (P.init_state == 3 || S.fsr) return &failed;
  if (cfg.fg_present_thread == 0) return &thread;
  DXGI_SWAP_CHAIN_DESC d{};
  if (FAILED(sc->GetDesc(&d)) || fg_color::space(sc, d.BufferDesc.Format) != DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ||
      (storage_format(d.BufferDesc.Format) != DXGI_FORMAT_R8G8B8A8_UNORM && storage_format(d.BufferDesc.Format) != DXGI_FORMAT_B8G8R8A8_UNORM))
    return &hdr;
  return nullptr;
}
#endif

namespace {
// Textures of every pair set for this frame layout. The queued presents and evaluations end first.
bool prepare_pairs(const D3D11_TEXTURE2D_DESC& frame, const D3D11_TEXTURE2D_DESC& image, unsigned count, bool wide, int64_t now) {
  auto same = [](const D3D11_TEXTURE2D_DESC& a, const D3D11_TEXTURE2D_DESC& b) {
    return a.Width == b.Width && a.Height == b.Height && a.Format == b.Format;
  };
  if (!same(frame, Pairs.frame) || !same(image, Pairs.image) || count != Pairs.count || wide != Pairs.wide) {
    Pairs.frame = frame;
    Pairs.image = image;
    Pairs.count = count;
    Pairs.wide = wide;
    Pairs.ready = false;
    Pairs.retry_at = 0;
  }
  if (Pairs.ready) return true;
  if (now < Pairs.retry_at) return false;
  Pairs.reset = true;
  if (!join(0)) return false;
  wait_d3d12(S.done_value);
  if (wait_fence()->GetCompletedValue() < S.done_value) return false;
  Pairs.retry_at = now + 2000000;
  D3D11_TEXTURE2D_DESC d{};
  d.Width = frame.Width;
  d.Height = frame.Height;
  d.MipLevels = d.ArraySize = 1;
  d.Format = frame.Format;
  d.SampleDesc.Count = 1;
  d.Usage = D3D11_USAGE_DEFAULT;
  d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  const DXGI_FORMAT f = storage_format(image.Format);
  for (PairSet& set : Pairs.sets) {
    if (FAILED(S.dev->CreateTexture2D(&d, nullptr, set.real.ReleaseAndGetAddressOf()))) return false;
    for (Set& eye : set.eye) {
      if (!make_shared(eye.color, image.Width, image.Height, f, false)) return false;
      for (unsigned k = 0; k < unsigned(kMaxGen); ++k) {
        if (k >= count) eye.out[k].release();
        else if (!make_shared(eye.out[k], image.Width, image.Height, f, true)) return false;
      }
    }
    for (auto& pack : set.pack) pack.Reset();
  }
  Pairs.packed.Reset();
  if (!wide) {
    d.Format = storage_format(frame.Format);
    d.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    if (FAILED(S.dev->CreateTexture2D(&d, nullptr, &Pairs.packed))) return false;
  }
  Pairs.ready = true;
  ACO_LOG("fg12: stereo pairs: eyes %ux%u in a %ux%u frame (%s), %u generated per set", image.Width, image.Height, frame.Width,
          frame.Height, wide ? "full side by side" : "half side by side", count);
  return true;
}

// Copies one frame's inputs into the next set and evaluates each eye. Null: nothing usable was made.
PairSet* generate_pair(const FgPair& pair, ID3D11Texture2D* frame, unsigned n_gen, unsigned feat_gen) {
  const Config& cfg = fg_settings();
  Pairs.cur = (Pairs.cur + 1) % (cfg.fg_sets >= 3 ? 3 : 2);
  PairSet& set = Pairs.sets[Pairs.cur];
  const UINT64 busy = std::max(set.eye[0].eval_v, set.eye[1].eval_v);
  if (wait_fence()->GetCompletedValue() < busy) {
    ++S.perf_cpu_waits;
    if (!wait_eval(busy, S.game_event, 200)) return nullptr;
  }
  set.wide = pair.wide;
  set.swap = pair.swap;
  set.eyes = pair.eyes;
  // Every copy first, then the evaluations: one hand-over from D3D11 to D3D12 for both eyes.
  S.imm->CopyResource(set.real.Get(), frame);
  bool hudless[2] = {};
  for (unsigned e = 0; e < pair.eyes; ++e) {
    const FgInputs& in = pair.eye[e];
    Set& st = set.eye[e];
    st.n_gen = 0;
    S.imm->CopyResource(st.color.t11, pair.color[e]);
    if (!copy_in(st.depth, in.depth) || !copy_in(st.mv, in.mv)) return gen_fail("inputs"), nullptr;
    if (cfg.fg_hudless && in.hudless) {
      D3D11_TEXTURE2D_DESC d;
      in.hudless->GetDesc(&d);
      hudless[e] = d.Width == st.color.w && d.Height == st.color.h && storage_format(d.Format) == st.color.fmt &&
                   copy_in(st.hudless, in.hudless);
    }
  }
  // Both features exist before either is evaluated: a new one resets both histories together.
  for (unsigned e = 0; e < pair.eyes; ++e)
    if (!ensure_feature(Pairs.feature[e], set.eye[e].color.w, set.eye[e].color.h, pair.eye[e].render_w, pair.eye[e].render_h,
                        set.eye[e].color.fmt, feat_gen, Pairs.reset))
      return gen_fail("feature"), nullptr;
  const Interpolation interpolation{n_gen, feat_gen, ++S.backbuffer_id};
  for (unsigned e = 0; e < pair.eyes; ++e) {
    bool reset = Pairs.reset;
    if (!evaluate(pair.eye[e], set.eye[e], Pairs.feature[e], interpolation, reset, hudless[e], false, e == 0)) return nullptr;
  }
  if (!set.wide && (!set.pack[0] || set.pack_swap != set.swap || !set.pack[n_gen - 1])) {
    set.pack_swap = set.swap;
    for (unsigned k = 0; k < unsigned(kMaxGen); ++k) {
      set.pack[k].Reset();
      if (k < feat_gen && !record_squeeze(set.eye[set.swap ? 1 : 0].out[k].t11, set.eye[set.swap ? 0 : 1].out[k].t11, &set.pack[k]))
        return nullptr;
    }
  }
  return &set;
}
}  // namespace

bool fg12_present_pair(IDXGISwapChain* sc, UINT sync, UINT flags, PFN_RealPresent real, HRESULT* hr, uint64_t frames,
                       const FgPair& pair) {
  auto frame = proxy_backbuffer(sc);
  if (!frame) return false;
  const Config& cfg = fg_settings();
#ifdef ANVIL11_FG
  anvil11::sr::InternalScope compositor;
#else
  TemporalPresentScope compositor;
#endif
  update_frame_latency(sc);
  if (!P.ctx) {
    ComPtr<ID3D11Device> dev;
    frame->GetDevice(&dev);
    enable_multithread(dev.Get());
  }
  if (!Pairs.active) {
    Pairs.active = true;
    fg12_break_history();
  }
  const int64_t arrive = now_us(), join_at_arrive = g_join_us;
  join(cfg.fg_sets >= 3 ? 2 : 1);  // earlier pairs still being shown use the other sets

  const bool want = pair.wanted && frames >= 300 && cfg.fg_skip.empty();
  // As early as with a flat picture, also while it doesn't run in 3D: else the library loads when 3D ends or Frame Generation is
  // switched on during play, and a DLSS that is made anew meanwhile stands still for the load, 6.8 s in r35.
  if (cfg.fg_mode == "d3d12" && frames >= 300 && cfg.fg_skip.empty()) start_fg_device(sc);
  trace_poll(frame.Get());
  bool warming_up = false;
  PairSet* set = nullptr;
  if (want && P.init_state == 2 && !S.fsr && pair.matched) {
    detect_refresh(sc);
    const uint64_t input = pair.eye[0].frame;
    if (input != Pairs.last_input_frame + 1 || pair.eyes != Pairs.eyes) Pairs.reset = true;
    Pairs.last_input_frame = input;
    Pairs.eyes = pair.eyes;
    D3D11_TEXTURE2D_DESC fd, id;
    frame->GetDesc(&fd);
    pair.color[0]->GetDesc(&id);
    int lo, hi;
    mult_range(lo, hi);
    const unsigned n_gen = unsigned(std::clamp(g_mult.load(), lo, hi) - 1);
    if (prepare_pairs(fd, id, unsigned(hi - 1), pair.wide, arrive)) {
      ID3D11Texture2D* before = Pairs.sets[Pairs.cur].real.Get();  // the previous real pair
      const bool verify = cfg.fg_verify && verify_textures(before);
      if (verify && S.verify_pending > 0 && --S.verify_pending == 0) verify_read();
      set = generate_pair(pair, frame.Get(), n_gen, unsigned(hi - 1));
      if (!set) ++S.perf_fail;
      // The first pair after a gap only seeds the two histories.
      warming_up = set && Pairs.reset;
      Pairs.reset = !set;
      if (set && !warming_up && verify && S.verify_pending <= 0 && now_us() - S.verify_last > 2000000) {
        S.verify_last = now_us();
        S.imm->CopyResource(S.stage[0], before);
        wait_eval(set->eye[pair.eyes - 1].eval_v, S.game_event, 200);
        fill_pair(S.stage[1], true, "both", *set, n_gen / 2);
        S.imm->CopyResource(S.stage[2], set->real.Get());
        S.verify_pending = 4;
      }
    }
  } else {
    Pairs.reset = true;
  }

  if (set && !warming_up) {
    const Set& last = set->eye[pair.eyes - 1];
    if (S.frame_interval_us <= 0 && S.last_real_present)
      S.frame_interval_us = std::clamp(double(arrive - S.last_real_present), 1000.0, 50000.0);
    const int64_t step = cfg.fg_pacing && S.frame_interval_us > 0
                             ? int64_t(std::min(S.frame_interval_us, 50000.0) / double(last.n_gen + 1))
                             : 0;
    enqueue(sc, real, sync, flags, step, cfg.fg_show, arrive, last, set);
    if (cfg.fg_present_thread == 2) join(0);  // comparison: the game waits for its presents
    *hr = P.hr;
    Pairs.gap = 0;
    S.perf_generated += last.n_gen;
    static bool logged = false;
    if (!logged) ACO_LOG("fg12: presenting generated stereo pairs");
    logged = true;
    record_cadence(arrive, g_join_us - join_at_arrive);
    perf_join_report();
    return true;
  }

  // The rendered pair alone, after the queued ones. That wait is ours, not a sign of overload: it must
  // lower neither the automatic cap nor the measured frame rate.
  const uint32_t cap_waits = P.cap_join_n;
  const int64_t join_before = g_join_us;
  join(0);
  P.cap_join_n = cap_waits;
  int ti = -1;
  if (ID3D11Texture2D* swap_bb = real_backbuffer(sc)) {
    P.ctx->CopyResource(swap_bb, frame.Get());
    ti = trace_begin('N', frames, arrive, 0, swap_bb, P.ctx);
    swap_bb->Release();
  }
  const int64_t call = now_us();
  *hr = real(sc, sync, flags);
  trace_end(ti);
  frame_metrics_present(FrameKind::alone, arrive, call, now_us());
  // A frame or two that couldn't be drawn for both eyes (streaming) keeps the frame-rate cap and the
  // cadence; without this the cap would go for the two seconds pacing_update takes to settle.
  constexpr unsigned kShortGap = 30;
  if (want && P.init_state == 2 && (warming_up || Pairs.gap++ < kShortGap)) {
    S.last_real_present = arrive + (g_join_us - join_before);
  } else {
    S.last_real_present = 0;
    pacing_update(false);
  }
  return true;
}
#endif

} // namespace aco

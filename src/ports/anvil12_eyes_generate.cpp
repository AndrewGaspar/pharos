// Frame generation in 3D (docs/STEREO_PLAN.md, "Frame generation in 3D"): NVIDIA's DLSS-G once for each eye, each with its own history, and a present
// thread of our own (anvil12_eyes_present.cpp). The game's own generator is kept off meanwhile (anvil12_eyes_framegen.cpp).
//   guides   motion and depth, copied on both eyes' lists right after their DLSS
//   camera   from the main view's constants, moved to each eye
//   picture  the finished one, with both eyes side by side and the HUD in it: each half goes to its eye's generator, squeezed as the display gets it.
//            With [fg] hudless=1 the generator gets the picture without the HUD (anvil12_eyes_hud.cpp), and we put the HUD over what it makes
// If anything of this can't work, 3D goes on without generated frames, and the player is told.
#include "ports/anvil12_eyes_present.h"

#include <nvsdk_ngx_defs_dlssg.h>

#include <algorithm>
#include <cmath>
#include <utility>

#include "core/kept.h"
#include "core/log.h"
#include "dlss/ngx.h"
#include "ports/anvil12_eyes_auto.h"
#include "ports/anvil12_eyes_gpu.h"

namespace anvil12::eyes::generate {
namespace {
using D = ID3D12Device;
using L = ID3D12GraphicsCommandList;
using Q = ID3D12CommandQueue;

std::atomic<bool> g_on{};
std::atomic<unsigned> g_multiplier{}, g_low{2}, g_high{2}, g_hz{}, g_limit{};
std::atomic<bool> g_automatic{}, g_hudless{}, g_nearer{};
std::atomic<Q*> g_begins{};  // the queue whose next list begins a frame that is to be timed
std::mutex g_status_lock;
std::string g_status = "off";

// ---------------------------------------------------------------- guides
// Motion as parts of the picture, towards the frame before. What the shift brings in from outside is black, far away and stands still.
// `step`: how much further this eye's picture is shifted than the frame before was, as with a lens that zooms. Its motion then points back by that much more.
constexpr char convert_code[] = R"(
Texture2D<float4> motionIn : register(t0);
Texture2D<float4> depthIn : register(t1);
RWTexture2D<float2> motionOut : register(u0);
RWTexture2D<float> depthOut : register(u1);
cbuffer Constants : register(b0) {
  uint2 size; uint2 motionSize;
  float2 scale; uint2 motionBase;
  uint2 depthBase; int from; float away;
  float step;
}
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  int2 at = int2(id.xy) + int2(from, 0);
  if (at.x < 0 || at.x >= int(size.x)) { motionOut[id.xy] = 0; depthOut[id.xy] = away; return; }
  uint2 p = uint2(at), m = all(motionSize == size) ? p : min(uint2((p + .5) * float2(motionSize) / float2(size)), motionSize - 1);
  motionOut[id.xy] = motionIn.Load(int3(motionBase + m, 0)).xy * scale + float2(step, 0);
  depthOut[id.xy] = depthIn.Load(int3(depthBase + p, 0)).x;
})";
struct Constants {
  UINT size[2], motion_size[2];
  float scale[2];
  UINT motion_base[2], depth_base[2];
  int from;
  float away, step;
};
struct Guides {  // a set for each frame that isn't generated from yet: the game can have sent the next one by then, and on another queue than the swapchain's
  UINT width{}, height{};
  ComPtr<ID3D12Resource> motion[2], depth[2];
};
using M = std::array<double, 16>;  // row vectors: a place times the matrix
struct View {
  M now{}, before{}, lens{};  // camera to world, this frame's and the last one's; camera to clip space, without jitter
};
struct Turn {  // of the views that one frame's two lists use. They aren't written anew before the GPU is done with them
  std::shared_ptr<Guides> guides;
  std::shared_ptr<std::atomic<bool>> sent;
  UINT64 number{}, value{};  // value: of the session's `fence`, once its picture was presented
  ComPtr<ID3D12Fence> fence;
  float jitter[2]{};
  bool reset{}, jittered{}, inverted{};
  // As the frame was drawn: with the next one these can be others.
  unsigned moves{};
  int by{}, by_before{};  // of this frame and of the one before, whether that one had a turn or not
  UINT across{};
  double aside{};
  // As the lists were sent. By the time the picture is presented, from another thread perhaps, the game can have begun the next frame.
  bool ready{}, viewed{}, taken{};
  bool unused{};  // sent for the left eye alone: no picture is made from it
  std::shared_ptr<hud::Clean> clean;  // null: the HUD's pass didn't run, or `twice`
  bool twice{};
  unsigned frame{};
  DWORD thread{};
  Q* queue{};
  View view;
};
constexpr UINT turns = 8, views = 8, most_sets = 6;
struct Converter {
  ComPtr<ID3D12RootSignature> root;
  ComPtr<ID3D12PipelineState> state;
  ComPtr<ID3D12DescriptorHeap> heap;
  bool tried{};
  std::vector<std::shared_ptr<Guides>> sets;  // those that nobody else holds are free
  Turn all[turns];
  struct {
    ComPtr<ID3D12Fence> fence;
    UINT64 value{};
  } ran[turns];  // one for each turn, on the queue that its lists were sent to. It outlives what the turn holds
  UINT64 number{};
  int by{};  // of the last frame
};
std::mutex g_guides_lock;
auto& g_converter = aco::kept<Converter>();
unsigned g_twice{};  // rises while the game sends DLSS more than once between two presents. With g_guides_lock

bool open_converter() {
  auto& c = g_converter;
  if (std::exchange(c.tried, true)) return c.heap != nullptr;
  auto* dev = g_device.Get();
  const D3D12_DESCRIPTOR_HEAP_DESC h{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, turns * views, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  return (c.root = compute_root(2, 2, sizeof(Constants) / 4)) && (c.state = compute_pipeline(convert_code, "motion and depth", c.root.Get())) && SUCCEEDED(real<&D::CreateDescriptorHeap>(dev, &h, IID_PPV_ARGS(&c.heap)));
}
bool passed(ID3D12Fence* fence, UINT64 value) {
  const UINT64 now = fence ? fence->GetCompletedValue() : 0;
  return value && now != ~0ull && now >= value;
}
// The card is done with a turn's lists, and with ours that read what they made. Each by its own fence: DLSS can run on another queue than the swapchain's, and
// another swapchain brings another session, whose fence begins at 0.
bool finished(const Turn& t) {
  const auto& ran = g_converter.ran[&t - g_converter.all];
  return t.ready && passed(ran.fence.Get(), ran.value) && (t.unused || passed(t.fence.Get(), t.value));
}
Turn* free_turn() {
  for (auto& t : g_converter.all) {
    const bool dropped = t.sent && !*t.sent && t.sent.use_count() == 1;  // its list was begun again without being sent
    if (!t.sent || dropped || finished(t)) return &t;
  }
  return nullptr;
}

// ---------------------------------------------------------------- camera
M times(const M& a, const M& b) {
  M m{};
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 4; ++c)
      for (int i = 0; i < 4; ++i) m[r * 4 + c] += a[r * 4 + i] * b[i * 4 + c];
  return m;
}
bool invert(M a, M& b) {
  b = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  for (int c = 0; c < 4; ++c) {
    int best = c;
    for (int r = c; r < 4; ++r)
      if (std::abs(a[r * 4 + c]) > std::abs(a[best * 4 + c])) best = r;
    for (int i = 0; i < 4; ++i) std::swap(a[c * 4 + i], a[best * 4 + i]), std::swap(b[c * 4 + i], b[best * 4 + i]);
    const double by = a[c * 4 + c];
    if (!(std::abs(by) > 1e-12)) return false;
    for (int i = 0; i < 4; ++i) a[c * 4 + i] /= by, b[c * 4 + i] /= by;
    for (int r = 0; r < 4; ++r)
      if (const double k = a[r * 4 + c]; r != c)
        for (int i = 0; i < 4; ++i) a[r * 4 + i] -= k * a[c * 4 + i], b[r * 4 + i] -= k * b[c * 4 + i];
  }
  return true;
}
std::mutex g_camera_lock;
View g_view;
bool g_viewed{};

struct Told {  // what the generator is told of one eye's camera. The matrices have to live as long as the call
  float to_clip[16], from_clip[16], to_before[16], from_before[16], place[3], up[3], right[3], ahead[3], near_plane, far_plane, tall, shape;
};
// The camera stands `aside` metres to the right of the game's, and its picture is moved to the right by `shift`, a part of the picture's width; the frame before by `shift_before`.
bool tell(const View& v, const M& lens_before, double aside, double shift, double shift_before, bool inverted, Told& out) {
  const auto placed = [&](M m) {
    for (int i = 0; i < 3; ++i) m[12 + i] += m[i] * aside;
    return m;
  };
  const auto by = [](double part) { return M{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 2 * part, 0, 0, 1}; };
  const M now = placed(v.now), before = placed(v.before), to_clip = times(v.lens, by(shift));
  M from_clip, world_to_before, from_before;
  if (!invert(to_clip, from_clip) || !invert(before, world_to_before)) return false;
  const M to_before = times(times(from_clip, times(now, world_to_before)), times(lens_before, by(shift_before)));
  if (!invert(to_before, from_before)) return false;
  for (int i = 0; i < 16; ++i) out.to_clip[i] = float(to_clip[i]), out.from_clip[i] = float(from_clip[i]), out.to_before[i] = float(to_before[i]), out.from_before[i] = float(from_before[i]);
  const double w = v.lens[11];  // 1: the camera looks along its third axis; -1: against it
  for (int i = 0; i < 3; ++i) out.place[i] = float(now[12 + i]), out.right[i] = float(now[i]), out.up[i] = float(now[4 + i]), out.ahead[i] = float(now[8 + i] * w);
  // Depth is (deep * z + near_by) / (w * z).
  const auto distance = [&](double depth) { const double d = depth * w - v.lens[10]; return std::abs(d) > 1e-9 ? v.lens[14] / d * w : 1e5; };
  out.near_plane = float(std::clamp(distance(inverted ? 1 : 0), 1e-3, 1e5)), out.far_plane = float(std::clamp(distance(inverted ? 0 : 1), 1., 1e5));
  out.tall = float(2 * std::atan(1 / std::abs(v.lens[5]))), out.shape = float(std::abs(v.lens[5] / v.lens[0]));
  return std::all_of(out.to_before, out.to_before + 16, [](float x) { return std::isfinite(x); });
}

// ---------------------------------------------------------------- the HUD
// What the generator made of the picture without the HUD gets the HUD of a drawn picture. That one is `drawn`: the finished picture, so where the HUD covers
// all it stays to the bit. Where there is none, the generated picture stays to the bit. Between the two only the change of the scene behind is added.
// What the game drew after its HUD's pass, and our pointer, is in `drawn` alone: there `drawn` differs from what that pass left (`layer`), and is shown as it is.
constexpr char overlay_code[] = R"(
Texture2D<float4> generated : register(t0);
Texture2D<float4> without : register(t1);
Texture2D<float4> layer : register(t2);
Texture2D<float4> drawn : register(t3);
RWTexture2D<float4> result : register(u0);
cbuffer Constants : register(b0) { uint blind; }
float most(float3 v) { return max(v.x, max(v.y, v.z)) * 255; }
[numthreads(8, 8, 1)] void main(uint2 at : SV_DispatchThreadID) {
  int3 p = int3(at, 0);
  float4 g = generated.Load(p), w = without.Load(p), l = layer.Load(p), d = drawn.Load(p);
  float later = blind ? 0 : most(abs(d.rgb - l.rgb));  // two roundings can make 1
  if (l.a == 0 && later < 1.6 && most(abs(d.rgb - w.rgb)) < 1.6) { result[at] = g; return; }
  float3 over = d.rgb + (1 - l.a) * (g.rgb - w.rgb);
  result[at] = float4(lerp(saturate(over), d.rgb, saturate((later - 1.6) / 12)), d.a);
})";
constexpr UINT overlay_views = 5;
struct Overlay {
  ComPtr<ID3D12RootSignature> root;
  ComPtr<ID3D12PipelineState> state;
  ComPtr<ID3D12DescriptorHeap> heap;
  bool tried{};
  bool open(UINT places) {
    if (std::exchange(tried, true)) return heap != nullptr;
    const D3D12_DESCRIPTOR_HEAP_DESC h{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, places * overlay_views, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    return (root = compute_root(4, 1, 1)) && (state = compute_pipeline(overlay_code, "the HUD over generated pictures", root.Get())) && SUCCEEDED(real<&D::CreateDescriptorHeap>(g_device.Get(), &h, IID_PPV_ARGS(&heap)));
  }
};

// ---------------------------------------------------------------- the generators
struct Shape {
  UINT width{}, height{};  // of one eye
  DXGI_FORMAT format{};
  UINT guide_width{}, guide_height{};
  UINT more{};  // the most pictures between two that it is made for. Fewer can be asked for in each frame, and the history goes on
  bool operator==(const Shape&) const = default;
};
struct Session {
  IDXGISwapChain* chain{};
  ComPtr<Q> queue;  // the game's
  std::unique_ptr<Presenter> presenter;
  struct Slot {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<L> list;
    std::shared_ptr<Guides> guides;
    std::shared_ptr<hud::Clean> clean[2];  // the last frame's and this one's
    UINT64 value{};
    void let_go() { guides.reset(), clean[0].reset(), clean[1].reset(); }
  };
  std::array<Slot, 3 * Presenter::most + 1> slots;  // one for each generated pair: three frames at the most pictures
  size_t slot{};
  ComPtr<ID3D12Fence> fence;
  UINT64 value{};
  struct Set {
    ComPtr<ID3D12Resource> drawn[2], made[Presenter::most][2];  // of the picture's left and right half
  };
  std::array<Set, 2> sets;
  // The way without the HUD: the generator's own pictures, before the HUD goes over them, for both eyes; and the drawn picture before this one.
  ComPtr<ID3D12Resource> bare[2];
  std::shared_ptr<hud::Clean> clean_before;
  bool hudless{}, no_overlay{};
  unsigned caught{}, settling{};  // frames in a row that have a picture without the HUD; how many of the first ones are left, in which it is taken up at once
  static Overlay& overlay() { static auto& o = aco::kept<Overlay>(); return o; }
  NVSDK_NGX_Handle* features[2]{};  // of the left and the right eye
  NVSDK_NGX_Parameter* params[2]{};
  Shape shape;
  unsigned limit{};  // pictures between two, as NVIDIA's library says
  bool exact{};      // it wants to be made for just the number that it is asked for
  unsigned shows{1};  // pictures for each of the game's, with the drawn one: the last frame's
  Automatic automatic;
  int64_t waited{};  // microseconds that the game was held since its last present, by the display and by us
  int slot_of_marks{-1};
  bool timed{};      // the last frame's: its marks on the card tell how long the game's work took
  const char* failed{};
  // What the history hangs on.
  bool continued{}, swapped{}, broken{};
  unsigned moves{}, starved{}, begun{};
  int shift{};
  M lens_before{};
  UINT64 frames{}, taken{};
  UINT id{};
  int64_t released{};
  unsigned why_for{};
  std::string why, said;

  bool reached(UINT64 v, DWORD ms) {
    const auto end = GetTickCount64() + ms;
    for (;;) {
      if (const UINT64 now = fence->GetCompletedValue(); now != ~0ull && now >= v) return true;
      if (FAILED(g_device->GetDeviceRemovedReason()) || GetTickCount64() >= end) return false;
      Sleep(1);
    }
  }
  bool open() {
    if (FAILED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return false;
    for (auto& s : slots)
      if (FAILED(real<&D::CreateCommandAllocator>(g_device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator))) ||
          FAILED(real<&D::CreateCommandList>(g_device.Get(), 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, s.allocator.Get(), nullptr, IID_PPV_ARGS(&s.list))) || FAILED(real<&L::Close>(s.list.Get())))
        return false;
    return true;
  }
  L* begin() {
    auto& s = slots[slot = (slot + 1) % slots.size()];
    if (!reached(s.value, 2000) || FAILED(real<&ID3D12CommandAllocator::Reset>(s.allocator.Get())) || FAILED(real<&L::Reset>(s.list.Get(), s.allocator.Get(), nullptr))) return nullptr;
    s.let_go();
    return s.list.Get();
  }
  UINT64 submit() {  // 0: it failed
    auto& s = slots[slot];
    if (FAILED(real<&L::Close>(s.list.Get()))) return 0;
    ID3D12CommandList* one[] = {s.list.Get()};
    real<&Q::ExecuteCommandLists>(queue.Get(), 1u, one);
    return FAILED(queue->Signal(fence.Get(), value + 1)) ? 0 : s.value = ++value;
  }
  // False: the card isn't done, and nothing was given back.
  bool give_back() {
    if (!presenter->settle() || !reached(value, 3000)) return false;
    if (const auto* ngx = dlss::calls()) {
      Gate gate;
      const auto mine = dlss::turn();
      for (auto& f : features)
        if (f) ngx->release(std::exchange(f, nullptr));
      for (auto& p : params)
        if (p) ngx->destroy(std::exchange(p, nullptr));
    }
    for (auto& s : slots) s.let_go();
    sets = {}, shape = {}, continued = false;
    bare[0].Reset(), bare[1].Reset(), clean_before.reset(), hudless = false;
    return true;
  }
  void fail(const char* player, const char* why) {
    failed = player, continued = false, broken = true;
    ACO_LOG("eyes: frame %u: frame generation for both eyes has failed: %s. 3D goes on without it", g_frame.load(), why);
  }

  bool prepare(const Shape& wanted) {
    if (wanted == shape && !broken) return true;
    if (!give_back()) return false;
    broken = false;
    const auto* ngx = dlss::calls();
    if (!ngx) return fail("off: DLSS Frame Generation isn't available", "no NGX here"), false;
    Gate gate;
    const auto mine = dlss::turn();
    for (auto& p : params)
      if (NVSDK_NGX_FAILED(ngx->allocate(&p)) || !p) return fail("off: DLSS Frame Generation didn't start", "no parameters"), false;
    for (auto& s : sets)
      for (int half = 0; half < 2; ++half) {
        bool all = (s.drawn[half] = texture(wanted.width, wanted.height, wanted.format, false, Presenter::drawn_rest)) != nullptr;
        for (UINT k = 0; k < wanted.more && all; ++k) all = (s.made[k][half] = texture(wanted.width, wanted.height, wanted.format, true, writes)) != nullptr;
        if (!all) return sets = {}, fail("off: too little memory for generated frames", "no memory for the pictures"), false;
      }
    auto* list = begin();
    if (!list) return false;
    NVSDK_NGX_Result result{};
    for (int eye = 0; eye < 2 && !NVSDK_NGX_FAILED(result); ++eye) {
      aco::ngx::Params p(params[eye]);
      p.reset();
      p.set(NVSDK_NGX_Parameter_CreationNodeMask, 1u), p.set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
      p.set(NVSDK_NGX_Parameter_Width, wanted.width), p.set(NVSDK_NGX_Parameter_Height, wanted.height);
      p.set(NVSDK_NGX_DLSSG_Parameter_Width, wanted.width), p.set(NVSDK_NGX_DLSSG_Parameter_Height, wanted.height);
      p.set(NVSDK_NGX_DLSSG_Parameter_InternalWidth, wanted.guide_width), p.set(NVSDK_NGX_DLSSG_Parameter_InternalHeight, wanted.guide_height);
      p.set(NVSDK_NGX_DLSSG_Parameter_BackbufferFormat, UINT(wanted.format));
      p.set(NVSDK_NGX_DLSSG_Parameter_MultiFrameCount, wanted.more), p.set(NVSDK_NGX_DLSSG_Parameter_DynamicResolution, 0u);
      result = ngx->create(list, NVSDK_NGX_Feature_FrameGeneration, params[eye], &features[eye]);
      if (!NVSDK_NGX_FAILED(result) && !features[eye]) result = NVSDK_NGX_Result_Fail;
    }
    const bool sent = submit() != 0;  // also if only one was made: what it recorded has to run before it is given back
    ACO_LOG("eyes: frame %u: frame generation for both eyes, %ux%u each, motion and depth %ux%u, format %d, up to %u pictures between two: %s", g_frame.load(), wanted.width, wanted.height,
            wanted.guide_width, wanted.guide_height, int(wanted.format), wanted.more, aco::ngx::result_str(result));
    if (NVSDK_NGX_FAILED(result) || !sent) {
      fail("off: DLSS Frame Generation didn't start", "NVIDIA's generator can't be made");
      give_back();
      return false;
    }
    shape = wanted;
    return true;
  }
  unsigned most() {  // pictures between two
    if (limit) return limit;
    const auto* ngx = dlss::calls();
    if (!ngx) return 1;
    NVSDK_NGX_Parameter* p{};
    unsigned n{};
    Gate gate;
    const auto mine = dlss::turn();
    if (ngx->limits && !NVSDK_NGX_FAILED(ngx->limits(&p)) && p) aco::ngx::Params(p).get(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, &n), ngx->destroy(p);
    limit = std::clamp(n, 1u, Presenter::most);
    ACO_LOG("eyes: NVIDIA's generator makes up to %u pictures between two here", n);
    return limit;
  }

  void parameters(int eye, ID3D12Resource* drawn, const Turn& t, Told& told, unsigned more, bool reset) {
    aco::ngx::Params p(params[eye]);
    static float same[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    const auto three = [&](const char* x, const char* y, const char* z, const float (&v)[3]) { p.set(x, v[0]), p.set(y, v[1]), p.set(z, v[2]); };
    p.reset();
    p.set(NVSDK_NGX_DLSSG_Parameter_Backbuffer, drawn);
    p.set(NVSDK_NGX_DLSSG_Parameter_Depth, t.guides->depth[eye].Get()), p.set(NVSDK_NGX_DLSSG_Parameter_MVecs, t.guides->motion[eye].Get());
    p.set(NVSDK_NGX_DLSSG_Parameter_MultiFrameCount, more);
    p.set(NVSDK_NGX_DLSSG_Parameter_CameraViewToClip, static_cast<void*>(told.to_clip)), p.set(NVSDK_NGX_DLSSG_Parameter_ClipToCameraView, static_cast<void*>(told.from_clip));
    p.set(NVSDK_NGX_DLSSG_Parameter_ClipToPrevClip, static_cast<void*>(told.to_before)), p.set(NVSDK_NGX_DLSSG_Parameter_PrevClipToClip, static_cast<void*>(told.from_before));
    p.set(NVSDK_NGX_DLSSG_Parameter_ClipToLensClip, static_cast<void*>(same));
    three(NVSDK_NGX_DLSSG_Parameter_CameraPosX, NVSDK_NGX_DLSSG_Parameter_CameraPosY, NVSDK_NGX_DLSSG_Parameter_CameraPosZ, told.place);
    three(NVSDK_NGX_DLSSG_Parameter_CameraUpX, NVSDK_NGX_DLSSG_Parameter_CameraUpY, NVSDK_NGX_DLSSG_Parameter_CameraUpZ, told.up);
    three(NVSDK_NGX_DLSSG_Parameter_CameraRightX, NVSDK_NGX_DLSSG_Parameter_CameraRightY, NVSDK_NGX_DLSSG_Parameter_CameraRightZ, told.right);
    three(NVSDK_NGX_DLSSG_Parameter_CameraFwdX, NVSDK_NGX_DLSSG_Parameter_CameraFwdY, NVSDK_NGX_DLSSG_Parameter_CameraFwdZ, told.ahead);
    p.set(NVSDK_NGX_DLSSG_Parameter_CameraPinholeOffsetX, 0.f), p.set(NVSDK_NGX_DLSSG_Parameter_CameraPinholeOffsetY, 0.f);
    p.set(NVSDK_NGX_DLSSG_Parameter_CameraNear, told.near_plane), p.set(NVSDK_NGX_DLSSG_Parameter_CameraFar, told.far_plane);
    p.set(NVSDK_NGX_DLSSG_Parameter_CameraFOV, told.tall), p.set(NVSDK_NGX_DLSSG_Parameter_CameraAspectRatio, told.shape);
    p.set(NVSDK_NGX_DLSSG_Parameter_MvecScaleX, float(shape.guide_width)), p.set(NVSDK_NGX_DLSSG_Parameter_MvecScaleY, float(shape.guide_height));
    p.set(NVSDK_NGX_DLSSG_Parameter_JitterOffsetX, t.jitter[0]), p.set(NVSDK_NGX_DLSSG_Parameter_JitterOffsetY, t.jitter[1]);
    p.set(NVSDK_NGX_DLSSG_Parameter_MvecInvalidValue, 1.17549435e-38f);
    if (t.jittered) p.set(NVSDK_NGX_DLSSG_Parameter_MvecJittered, 1u);
    p.set(NVSDK_NGX_DLSSG_Parameter_LinearizedDepth_Scale, 1.f), p.set(NVSDK_NGX_DLSSG_Parameter_LinearizedDepth_NearFarPartition, 600.f);  // as Bifrost and Fanous
    p.set(NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID, id), p.set(NVSDK_NGX_DLSSG_Parameter_ColorBuffersHDR, 0u);
    p.set(NVSDK_NGX_DLSSG_Parameter_DepthInverted, UINT(t.inverted)), p.set(NVSDK_NGX_DLSSG_Parameter_CameraMotionIncluded, 1u), p.set(NVSDK_NGX_DLSSG_Parameter_Reset, UINT(reset));
    for (auto* w : {NVSDK_NGX_DLSSG_Parameter_MVecsSubrectWidth, NVSDK_NGX_DLSSG_Parameter_DepthSubrectWidth}) p.set(w, shape.guide_width);
    for (auto* h : {NVSDK_NGX_DLSSG_Parameter_MVecsSubrectHeight, NVSDK_NGX_DLSSG_Parameter_DepthSubrectHeight}) p.set(h, shape.guide_height);
    for (auto* w : {NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectWidth, NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectWidth}) p.set(w, shape.width);
    for (auto* h : {NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectHeight, NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectHeight}) p.set(h, shape.height);
  }

  // The guides of the picture that is presented. The thread that sent the newest presents: they are this picture's, as in Resynced with its generator off
  // (captured, r5 and r11). Another thread does: the game can have sent the next frame already, so if two frames' are there the older is this one's.
  // `several`: that can't explain it, so they don't belong to this one for certain. The newest, to begin the history with.
  bool take(Turn& out, bool& several) {
    std::lock_guard guard(g_guides_lock);
    const Turn *oldest{}, *newest{};
    unsigned n = 0;
    for (auto& t : g_converter.all)
      if (t.ready && !t.taken) ++n, oldest = !oldest || t.number < oldest->number ? &t : oldest, newest = !newest || t.number > newest->number ? &t : newest;
    const bool own = n && newest->thread == GetCurrentThreadId();
    several = n > (own ? 1 : 2) || (n && g_twice > 2);
    const Turn* best = several || own ? newest : oldest;
    if (!best) return false;
    taken = best->number;
    for (auto& t : g_converter.all) t.taken |= t.ready && t.number <= taken;
    out = *best;
    return true;
  }
  void sent_turns() {  // the fence's next value tells when the GPU has done with this frame's views. After all of the frame's lists
    bool any = false;
    std::lock_guard guard(g_guides_lock);
    const auto over = [&](const Turn& t) { return t.taken && !t.unused && !t.value; };  // one that waits for its present stays
    for (auto& t : g_converter.all) any |= over(t);
    if (any && SUCCEEDED(queue->Signal(fence.Get(), value + 1))) {
      ++value;
      for (auto& t : g_converter.all)
        if (over(t)) t.value = value, t.fence = fence;
    }
    for (auto& t : g_converter.all)
      if (finished(t)) t.guides.reset(), t.clean.reset();
    for (auto& s : slots)  // at 2x they are sixteen frames
      if (passed(fence.Get(), s.value)) s.let_go();
  }

  bool ready_overlay() {
    if (bare[0] && bare[1]) return true;
    const bool ok = overlay().open(UINT(slots.size()) * 2) && (bare[0] = texture(shape.width, shape.height, shape.format, true, writes)) && (bare[1] = texture(shape.width, shape.height, shape.format, true, writes));
    if (!ok) no_overlay = true, bare[0].Reset(), bare[1].Reset(), ACO_LOG("eyes: the HUD can't be put over generated pictures: they move the HUD too");
    return ok;
  }
  // The HUD of `drawn`, which `clean` belongs to, over what the generator has just made of both eyes.
  void cover(L* list, const hud::Clean& clean, ID3D12Resource* const (&drawn)[2], ID3D12Resource* const (&made)[2]) {
    auto& o = overlay();
    auto* dev = g_device.Get();
    const UINT step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    ID3D12DescriptorHeap* heaps[] = {o.heap.Get()};
    change(list, {bare[0].Get(), bare[1].Get()}, writes, readable);
    real<&L::SetDescriptorHeaps>(list, 1u, heaps), real<&L::SetComputeRootSignature>(list, o.root.Get()), real<&L::SetPipelineState>(list, o.state.Get());
    const UINT blind = g_set.fault == Settings::quads;
    real<&L::SetComputeRoot32BitConstants>(list, 1u, 1u, &blind, 0u);
    for (UINT eye = 0; eye < 2; ++eye) {
      const UINT64 at = (UINT64(slot) * 2 + eye) * overlay_views * step;
      const auto cpu = [&](UINT i) { return D3D12_CPU_DESCRIPTOR_HANDLE{SIZE_T(o.heap->GetCPUDescriptorHandleForHeapStart().ptr + at + i * step)}; };
      ID3D12Resource* all[] = {bare[eye].Get(), clean.without[eye].Get(), clean.layer[eye].Get(), drawn[eye]};
      for (UINT i = 0; i < 4; ++i) real<&D::CreateShaderResourceView>(dev, all[i], nullptr, cpu(i));
      real<&D::CreateUnorderedAccessView>(dev, made[eye], nullptr, nullptr, cpu(4));
      real<&L::SetComputeRootDescriptorTable>(list, 0u, D3D12_GPU_DESCRIPTOR_HANDLE{o.heap->GetGPUDescriptorHandleForHeapStart().ptr + at});
      real<&L::Dispatch>(list, (shape.width + 7) / 8, (shape.height + 7) / 8, 1u);
    }
    change(list, {bare[0].Get(), bare[1].Get()}, readable, writes);
  }

  // Null: this frame's pictures are on their way to the present thread. Else why not, for the player; "": only for now.
  const char* generate(UINT sync, UINT flags, unsigned multiplier) {
    Turn t;
    timed = false;
    bool several{};
    const bool guided = take(t, several);
    const auto pair = output::drawn();
    if (!g_on) return "off";
    if (failed) return failed;
    if (!multiplier) return "off: it is off in the game's menu";
    if (pair.frame != g_frame || !pair.both) return "off: both eyes aren't shown now";
    if (!guided || !t.guides) return ++starved < 60 ? "" : "off: set the game's upscaler to DLSS";
    starved = 0;
    if (!t.viewed) return "off: the game's camera isn't known";
    const View& view = t.view;
    auto* picture = presenter->picture();
    if (!picture) return "";
    const auto d = picture->GetDesc();
    if (d.Format != DXGI_FORMAT_R8G8B8A8_UNORM && d.Format != DXGI_FORMAT_B8G8R8A8_UNORM && d.Format != DXGI_FORMAT_R10G10B10A2_UNORM) return "off: not with this kind of HDR";
    const unsigned more = std::min(multiplier - 1, most());
    Shape wanted{UINT(d.Width) / 2, d.Height, d.Format, t.guides->width, t.guides->height, exact ? more : g_automatic ? std::clamp(g_high - 1u, more, most()) : more};
    // It is made anew for more pictures, not for fewer: that would cost the history.
    if (auto larger = wanted; !exact && (larger.more = std::max(shape.more, wanted.more), larger == shape)) wanted = shape;
    if (!prepare(wanted)) return failed ? failed : "";
    const int64_t joining = now_us();
    if (!presenter->join(1)) return "";  // the display doesn't keep up
    waited += now_us() - joining;
    // Another shift alone is no reason: motion and camera say how far the picture has moved, as long as the frame before is the one that the history ends with.
    const char* anew = !continued ? "the first one, or some were left out" : several ? "more than one frame's motion is there" : t.reset ? "DLSS begins anew" : t.moves != moves ? "another distance or other groups"
                       : pair.swapped != swapped ? "the eyes changed sides" : t.by_before != shift ? "the frame before isn't known" : nullptr;
    bool reset = anew;
    // With one way the generator's history has the HUD, with the other it hasn't: it begins anew, and that frame shows the drawn picture alone. A pass
    // that is missing now and then, as in a cutscene, must not do that again and again.
    if (!continued) settling = 4;
    const bool clean = g_hudless && !no_overlay && t.clean && !t.twice && t.clean->width == shape.width && t.clean->height == shape.height && t.clean->format == shape.format;
    if (t.clean && !t.twice && !clean && g_hudless && !no_overlay) EYES_NOTE("the HUD's pass draws another size or format than the window's: generated pictures move the HUD too");
    caught = clean ? caught + 1 : 0;
    const bool way = clean && (hudless || reset || settling || caught >= 10) && ready_overlay();
    if (settling) --settling;
    if (way != hudless) {
      hudless = way, reset = true, anew = anew ? anew : "the HUD";
      static unsigned said;
      if (said++ < 20) ACO_LOG("eyes: frame %u: generated pictures are made %s the HUD", g_frame.load(), way ? "without" : "with");
    }
    moves = t.moves, swapped = pair.swapped, shift = t.by;
    begun = reset ? begun + 1 : 0;
    if (begun == 60) ACO_LOG("eyes: the history has begun anew 60 frames in a row%s: nothing is generated", several ? ", because more than one frame's motion is there at each present" : "");
    static Told told[2];
    const double part = double(t.by) / t.across, part_before = reset ? part : double(t.by_before) / t.across;
    for (int eye = 0; eye < 2; ++eye)
      if (!tell(view, reset ? view.lens : lens_before, eye ? t.aside : 0, eye ? part : -part, eye ? part_before : -part_before, t.inverted, told[eye])) return "";
    lens_before = view.lens;
    const int s = int(frames & 1);
    auto& set = sets[s];
    presenter->guard(s);
    auto* list = begin();
    if (!list) return "";
    const auto hold = [&] {
      slots[slot].guides = t.guides;
      if (hudless) slots[slot].clean[0] = clean_before, slots[slot].clean[1] = t.clean;
    };
    hold();
    Presenter::Job job;
    job.stamp = slot_of_marks;
    presenter->stamp(list, job.stamp, Presenter::begun);
    constexpr auto rest = D3D12_RESOURCE_STATE_PRESENT, from = D3D12_RESOURCE_STATE_COPY_SOURCE, to = D3D12_RESOURCE_STATE_COPY_DEST;
    change(list, {picture}, rest, from), change(list, {set.drawn[0].Get(), set.drawn[1].Get()}, Presenter::drawn_rest, to);
    for (UINT half = 0; half < 2; ++half) {
      const D3D12_TEXTURE_COPY_LOCATION target{set.drawn[half].Get()}, source{picture};
      const D3D12_BOX box{half * shape.width, 0, 0, (half + 1) * shape.width, shape.height, 1};
      real<&L::CopyTextureRegion>(list, &target, 0u, 0u, 0u, &source, &box);
    }
    change(list, {picture}, from, rest), change(list, {set.drawn[0].Get(), set.drawn[1].Get()}, to, Presenter::drawn_rest);
    ++id;
    const auto half_of = [&](int eye) { return pair.swapped ? 1 - eye : eye; };
    for (int eye = 0; eye < 2; ++eye) parameters(eye, hudless ? t.clean->without[eye].Get() : set.drawn[half_of(eye)].Get(), t, told[eye], more, reset);
    const auto* ngx = dlss::calls();
    unsigned done = 0;
    for (unsigned k = 0; k < more; ++k) {
      NVSDK_NGX_Result result{};
      Gate gate;
      const auto mine = dlss::turn();
      for (int eye = 0; eye < 2 && !NVSDK_NGX_FAILED(result); ++eye) {  // both on one list: a pair is shown as a whole or not at all
        aco::ngx::Params p(params[eye]);
        auto* made = hudless ? bare[eye].Get() : set.made[k][half_of(eye)].Get();
        p.set(NVSDK_NGX_DLSSG_Parameter_MultiFrameIndex, k + 1), p.set(NVSDK_NGX_DLSSG_Parameter_OutputInterpolated, made);
        result = ngx->evaluate(list, features[g_set.fault == Settings::history ? 0 : eye], params[eye], nullptr);
      }
      if (hudless && !NVSDK_NGX_FAILED(result)) {
        // Of the two drawn pictures that this one lies between, the newer one's HUD, or the nearer one's. In the middle: the newer.
        const bool older = g_nearer && !reset && clean_before && 2 * (k + 1) < more + 1;
        ID3D12Resource* made[2] = {set.made[k][half_of(0)].Get(), set.made[k][half_of(1)].Get()};
        ID3D12Resource* drawn[2] = {sets[older ? s ^ 1 : s].drawn[half_of(0)].Get(), sets[older ? s ^ 1 : s].drawn[half_of(1)].Get()};
        cover(list, older ? *clean_before : *t.clean, drawn, made);
      }
      if (!k) presenter->stamp(list, job.stamp, Presenter::first);
      if (k + 1 == more) presenter->stamp(list, job.stamp, Presenter::all);
      job.ready[k] = submit();  // a list that was begun has to be sent, also after a failure: it holds the copies
      if (NVSDK_NGX_FAILED(result) && more < shape.more) {  // measured in Origins with 310.9.16: it takes any smaller number. Another library may not
        exact = broken = true;
        ACO_LOG("eyes: frame %u: NVIDIA's generator was made for %u pictures between two and doesn't make %u (%s): from now on it is made anew for each number", g_frame.load(), shape.more, more,
                aco::ngx::result_str(result));
        break;
      }
      if (NVSDK_NGX_FAILED(result)) {
        fail("off: DLSS Frame Generation has stopped", aco::ngx::result_str(result));
        break;
      }
      if (!job.ready[k]) return fail("off: DLSS Frame Generation has stopped", "a list can't be sent"), failed;
      for (int half = 0; half < 2; ++half) job.made[k][half] = set.made[k][half].Get();
      ++done;
      if (k + 1 < more) {
        if (!(list = begin())) break;
        hold();
      }
    }
    if (!value) return failed ? failed : "";
    for (int half = 0; half < 2; ++half) job.real[half] = set.drawn[half].Get();
    job.fence = fence.Get(), job.real_ready = value;
    job.sync = sync, job.flags = flags, job.set = s, job.frame = ++frames, job.continued = continued;
    job.count = reset ? 0 : done, job.multiplier = done + 1;  // after a reset the first ones only begin the history
    if (const double hz = rate(); hz > 0) job.least = int64_t(1e6 * (done + 1) / hz);
    continued = !failed && done == more;
    shows = more + 1;
    // The next list on this queue is the game's next frame: only if it has a single queue for its pictures, and presents from the thread that fills it.
    timed = t.thread == GetCurrentThreadId() && t.queue == queue.Get();
    clean_before = hudless ? t.clean : nullptr;
    presenter->enqueue(job);
    if (frames <= 2 || reset)
      ACO_LOG("eyes: frame %u: generating %u for each frame, from #%llu%s%s%s; jitter %.3f %.3f, moved %d of %u, at %.2f %.2f %.2f", g_frame.load(), more, (unsigned long long)frames, reset ? ", the history begins (" : "", reset ? anew : "", reset ? ")" : "",
              t.jitter[0], t.jitter[1], t.by, t.across, told[0].place[0], told[0].place[1], told[0].place[2]);
    return nullptr;
  }

  double rate() {  // pictures a second that the display shows
    if (g_hz) return g_hz;
    static double hz;
    static ULONGLONG looked;
    if (const auto now = GetTickCount64(); !looked || now - looked > 1000) {
      looked = now;
      double found = aco::shown_display().hz;
      if (found <= 1) {
        ComPtr<IDXGIOutput> out;
        DXGI_OUTPUT_DESC d{};
        DEVMODEW m{};
        m.dmSize = sizeof(m);
        if (SUCCEEDED(chain->GetContainingOutput(&out)) && SUCCEEDED(out->GetDesc(&d)) && EnumDisplaySettingsW(d.DeviceName, ENUM_CURRENT_SETTINGS, &m)) found = m.dmDisplayFrequency;
      }
      if (std::abs(found - hz) > .01) ACO_LOG(found > 1 ? "eyes: the display shows %.2f pictures a second" : "eyes: the display's rate isn't known (%.2f): the game isn't held back", found);
      hz = found > 1 ? found : 0;
    }
    return hz;
  }
  // The game may begin a frame only as often as all pictures fit the display.
  void hold(unsigned multiplier) {
    const double hz = rate();
    if (hz <= 0) return void(g_limit = 0);
    const double frame = 1e6 * multiplier / hz;
    // A little longer than the wait below, so that Reflex's is the one that counts. The automatic choice has to know how long it waits: else we do it.
    g_limit = g_automatic && !framegen::sleep_known() ? 0 : unsigned(std::ceil(frame * 1.005));
    const int64_t now = now_us(), next = released + int64_t(frame);
    if (released && next > now && next - now < 250000) wait_until(next), presenter->held(now_us() - now), waited += now_us() - now;
    released = now_us();
  }
  void tell_status(const char* reason, unsigned shown) {
    if (reason && !*reason) return;  // only for now
    const std::string text = reason ? reason : "on, " + std::to_string(shown) + "x" + (g_automatic ? " (automatic)" : "");
    if (text != why) why = text, why_for = 0;
    if (++why_for != (reason ? 30u : 1u)) return;  // no line for each short pause
    if (text != said) ACO_LOG("eyes: frame %u: frame generation in 3D: %s", g_frame.load(), text.c_str()), said = text;
    std::lock_guard guard(g_status_lock);
    g_status = text;
  }
  unsigned choose() {  // pictures for each of the game's, from the automatic choice
    automatic.configure(g_low, limit ? std::min(g_high.load(), limit + 1) : g_high.load());
    const unsigned before = automatic.count();
    const double hz = rate();
    if (automatic.frame({now_us(), double(std::exchange(waited, 0)), double(framegen::slept()), presenter->busy()}, hz))
      ACO_LOG("eyes: frame %u: %ux instead of %ux: %.1f frames a second were drawn, %.1f are possible, for %.1f pictures", g_frame.load(), automatic.count(), before, automatic.reached(), automatic.possible(), hz);
    return automatic.count();
  }
  HRESULT present(UINT sync, UINT flags) {
    const auto game = framegen::wish();
    g_begins = nullptr;
    slot_of_marks = presenter->stamp_slot();
    const bool self = g_automatic;
    const unsigned asked = self ? choose() : g_multiplier ? g_multiplier.load() : game.on ? game.multiplier : 0, multiplier = asked ? std::clamp(asked, 2u, Presenter::most + 1) : 0;
    static unsigned said_multiplier;
    if (const unsigned now = self ? ~0u : multiplier; std::exchange(said_multiplier, now) != now && now) {
      if (self) ACO_LOG("eyes: %u to %ux are asked for, as many as the display's rate needs", g_low.load(), g_high.load());
      else ACO_LOG("eyes: %ux is asked for, by %s%s", multiplier, g_multiplier ? "the settings" : "the game's menu", !g_multiplier && game.automatic ? ". It leaves that to NVIDIA's; here it stays as it is" : "");
    }
    static bool was_on;
    if (const bool on = g_on; std::exchange(was_on, on) != on && on) failed = nullptr;  // off and on again: another try
    const char* reason = generate(sync, flags, multiplier);
    hud::want(g_hudless && !no_overlay && !(reason && *reason));
    sent_turns();
    HRESULT result;
    if (reason) {
      continued = false, g_limit = 0, released = 0, automatic.pause();
      result = presenter->present_now(sync, flags);
    } else {
      result = presenter->status();
    }
    presenter->advance();
    if (!reason) hold(shows);
    tell_status(reason ? reason : failed ? failed : begun >= 60 ? "off: the frames' motion can't be matched" : nullptr, shows);
    if (self && timed) g_begins = queue.Get();
    return result;
  }
};
std::mutex g_session_lock;
auto& g_session = aco::kept<std::shared_ptr<Session>>();
std::shared_ptr<Session> session(IUnknown* chain) {
  std::lock_guard guard(g_session_lock);
  return g_session && (!chain || static_cast<IUnknown*>(g_session->chain) == chain) ? g_session : nullptr;
}

HRESULT WINAPI get_buffer(IDXGISwapChain* chain, UINT index, REFIID iid, void** out) {
  if (auto s = session(chain)) return s->presenter->get_buffer(index, iid, out);
  return real<&IDXGISwapChain::GetBuffer>(chain, index, iid, out);
}
UINT WINAPI current_index(IDXGISwapChain3* chain) {
  if (auto s = session(chain)) return s->presenter->current_index();
  return real<&IDXGISwapChain3::GetCurrentBackBufferIndex>(chain);
}
// The present thread has to end before the chain does.
ULONG WINAPI release(IUnknown* chain) {
  if (auto s = session(chain)) {
    chain->AddRef();
    if (real<&IUnknown::Release>(chain) == 1) {
      Alone alone(nullptr);
      ACO_LOG("eyes: the swapchain goes: the present thread ends");
      {
        std::lock_guard guard(g_session_lock);
        g_session.reset();
      }
      g_limit = 0, g_begins = nullptr;
      const bool given_back = s->give_back();
      s->presenter.reset();
      if (!given_back) new auto(std::move(s));  // the card is still at work with it
    }
  }
  return real<&IUnknown::Release>(chain);
}
}  // namespace

void want(const Wish& wish) {
  const bool on = wish.on;
  if (g_set.generate && g_on != on) ACO_LOG("eyes: frame generation in 3D is switched %s", on ? "on" : "off");
  g_low = std::clamp(wish.low, 2u, Presenter::most + 1), g_high = std::clamp(wish.high, g_low.load(), Presenter::most + 1), g_automatic = wish.automatic;
  g_on = on, g_multiplier = wish.multiplier, g_hz = std::min(wish.hz, 1000u), g_hudless = on && wish.hudless, g_nearer = wish.nearer;
  if (!g_hudless) hud::want(false);
}
HRESULT chain_made(IUnknown* queue, IDXGISwapChain** out, const std::function<HRESULT(IUnknown*)>& make) {
  static thread_local bool inside;  // one of these calls can go through the other
  if (inside) return make(queue);
  Gate gate;
  inside = true;
  ComPtr<Q> game;
  std::shared_ptr<Session> s;
  if (queue && out && SUCCEEDED(queue->QueryInterface(IID_PPV_ARGS(&game))) && game->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
    if (session(nullptr)) ACO_LOG("eyes: another swapchain while the first is there: no frames are generated for it");
    else if (foreign(game.Get())) ACO_LOG("eyes: the swapchain is on a frame generator's queue: ours stays out of it");
    else {
      Alone alone(nullptr);
      s = std::make_shared<Session>();
      s->queue = game, s->presenter = std::make_unique<Presenter>(game.Get());
      if (!s->presenter->ready() || !s->open()) s.reset(), ACO_LOG("eyes: the present thread can't be made: no frames are generated");
    }
  }
  HRESULT hr = make(s ? s->presenter->queue() : queue);
  ComPtr<IDXGISwapChain3> newer;
  if (s && FAILED(hr)) {
    ACO_LOG("eyes: no swapchain on the present thread's queue (0x%08lx): no frames are generated", hr);
    s.reset(), hr = make(queue);
  }
  inside = false;
  if (FAILED(hr) || !out || !*out) return hr;
  swapchain_made(*out, queue);
  if (!s) return hr;
  if (FAILED((*out)->QueryInterface(IID_PPV_ARGS(&newer)))) return ACO_LOG("eyes: this swapchain is too old for the present thread"), hr;
  s->chain = *out, s->presenter->attach(newer.Get());
  aco::hook_vtable(newer.Get(), slot_of<&IDXGISwapChain::GetBuffer>(), reinterpret_cast<void*>(get_buffer));
  aco::hook_vtable(newer.Get(), slot_of<&IDXGISwapChain3::GetCurrentBackBufferIndex>(), reinterpret_cast<void*>(current_index));
  aco::hook_vtable(newer.Get(), slot_of<&IUnknown::Release>(), reinterpret_cast<void*>(release));
  std::lock_guard guard(g_session_lock);
  g_session = std::move(s);
  ACO_LOG("eyes: the swapchain is shown from a thread and a queue of our own");
  return hr;
}

void camera(const float* block) {
  constexpr auto& at = camera::layout;
  const shapes::Matrix now{block + at.now / 4, true}, before{block + at.before / 4, true}, own{block + at.own / 4, true}, main{block + at.main / 4, true};
  View v;
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 4; ++c) v.now[r * 4 + c] = now(r, c), v.before[r * 4 + c] = before(r, c);
  // The picture is drawn with `own`: its depth counts. Its jitter is told apart, so the middle is left out.
  v.lens[0] = main(0, 0), v.lens[5] = main(1, 1), v.lens[10] = own(2, 2), v.lens[11] = own(2, 3), v.lens[14] = own(3, 2);
  std::lock_guard guard(g_camera_lock);
  g_view = v, g_viewed = true;
}

void begins(Q* queue) {
  if (g_begins.load(std::memory_order_relaxed) != queue || !g_begins.compare_exchange_strong(queue, nullptr)) return;
  std::lock_guard guard(g_session_lock);  // the presenter goes only after the session has been taken from there
  if (g_session && g_session->queue.Get() == queue) g_session->presenter->frame_begins(queue);
}
void sent(Q* queue, bool both) {
  std::scoped_lock guard(g_guides_lock, g_camera_lock);
  for (auto& t : g_converter.all)
    if (t.sent && *t.sent && !t.ready) {
      auto& ran = g_converter.ran[&t - g_converter.all];
      if (SUCCEEDED(queue->Signal(ran.fence.Get(), ran.value + 1))) ++ran.value;
      if (!both) {
        t.ready = t.taken = t.unused = true;
        continue;
      }
      static unsigned last;
      t.viewed = g_viewed, t.view = g_view, t.frame = g_frame, t.thread = GetCurrentThreadId(), t.queue = queue, t.ready = true;
      if (std::exchange(last, t.frame) == t.frame) g_twice = std::min(g_twice + 2, 100u);
      else if (g_twice) --g_twice;
    }
}

// The newest frame whose DLSS was sent: the HUD's pass comes after it, and before the next one's. That needs one queue.
bool caught(Q* queue, const std::shared_ptr<hud::Clean>& clean) {
  const auto s = session(nullptr);
  if (!s || s->queue.Get() != queue) return false;
  std::lock_guard guard(g_guides_lock);
  Turn* newest{};
  for (auto& t : g_converter.all)
    if (t.ready && (!newest || t.number > newest->number)) newest = &t;
  if (!newest || newest->taken || g_frame - newest->frame > 1) return false;
  if (newest->clean || newest->twice) {
    EYES_NOTE("the HUD's pass runs twice in a frame: generated pictures move the HUD too");
    newest->twice = true;  // `clean` stays until the frame is done: its lists run
    return false;
  }
  newest->clean = clean;
  return true;
}

void guides(L* left, L* right, const NVSDK_NGX_Parameter* params, int flags, int by, UINT width, bool reset) {
  if (!g_on) return;
  if (left->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return EYES_NOTE("DLSS runs on another queue than the pictures: no frames are generated");
  aco::ngx::Params p(const_cast<NVSDK_NGX_Parameter*>(params));
  ID3D12Resource *motion[2]{}, *depth[2]{};
  if (!p.get(NVSDK_NGX_Parameter_MotionVectors, &motion[0]) || !motion[0] || !p.get(NVSDK_NGX_Parameter_Depth, &depth[0]) || !depth[0]) return EYES_NOTE("DLSS gets no motion or no depth: no frames are generated");
  motion[1] = twin_of(motion[0]), depth[1] = twin_of(depth[0]);
  if (!motion[1] || !depth[1]) return EYES_NOTE("motion or depth has no copy for the right eye: no frames are generated");
  const auto md = motion[0]->GetDesc(), dd = depth[0]->GetDesc();
  const auto number = [&](const char* name) { UINT v{}; return p.get(name, &v) ? v : 0u; };
  const auto part = [&](const char* name, float other) { float v{}; return p.get(name, &v) && v != 0 ? v : other; };
  Constants c{};
  c.size[0] = number(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width), c.size[1] = number(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height);
  if (!c.size[0] || !c.size[1]) c.size[0] = UINT(dd.Width), c.size[1] = dd.Height;
  ID3D12Resource* output{};
  const bool low = flags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;  // else motion has the size of the result
  if (!low && (!p.get(NVSDK_NGX_Parameter_Output, &output) || !output)) return;
  c.motion_size[0] = low ? c.size[0] : UINT(output->GetDesc().Width), c.motion_size[1] = low ? c.size[1] : output->GetDesc().Height;
  c.motion_base[0] = number(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X), c.motion_base[1] = number(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y);
  c.depth_base[0] = number(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X), c.depth_base[1] = number(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y);
  const float scale[2]{part(NVSDK_NGX_Parameter_MV_Scale_X, 1), part(NVSDK_NGX_Parameter_MV_Scale_Y, 1)};
  for (int i = 0; i < 2; ++i) c.scale[i] = scale[i] / float(c.motion_size[i]);
  const auto plain = [](const D3D12_RESOURCE_DESC& d) { return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.SampleDesc.Count == 1 && !(d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE); };
  const bool usable = plain(md) && plain(dd) && c.motion_base[0] + c.motion_size[0] <= md.Width && c.motion_base[1] + c.motion_size[1] <= md.Height && c.depth_base[0] + c.size[0] <= dd.Width &&
                      c.depth_base[1] + c.size[1] <= dd.Height;
  const bool inverted = flags & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
  c.away = inverted ? 0.f : 1.f;
  const int moved = g_set.fault == Settings::torn ? 0 : int(std::lround(double(by) * c.size[0] / width));  // that fault leaves motion and depth where they were
  static std::atomic<unsigned> logged;
  if (logged < 2 && logged++ < 2)
    ACO_LOG("eyes: motion and depth for generated frames: %ux%u, flags 0x%x, motion %llux%u format %d scale %.4g %.4g, depth %llux%u format %d, moved by %d%s", c.size[0], c.size[1], unsigned(flags),
            (unsigned long long)md.Width, md.Height, int(md.Format), scale[0], scale[1], (unsigned long long)dd.Width, dd.Height, int(dd.Format), moved, usable ? "" : ": not usable");
  if (!usable) return;
  std::lock_guard guard(g_guides_lock);
  auto& all = g_converter;
  const int by_before = std::exchange(all.by, by);
  if (!open_converter()) return EYES_NOTE("motion and depth can't be copied: no frames are generated");
  std::erase_if(all.sets, [&](const auto& g) { return g.use_count() == 1 && (g->width != c.size[0] || g->height != c.size[1]); });
  auto free = std::find_if(all.sets.begin(), all.sets.end(), [&](const auto& g) { return g.use_count() == 1; });
  if (free == all.sets.end()) {
    if (all.sets.size() >= most_sets) return EYES_NOTE("the card is %u frames behind: one goes without generated pictures", most_sets);
    auto g = std::make_shared<Guides>();
    g->width = c.size[0], g->height = c.size[1];
    for (int eye = 0; eye < 2; ++eye) {
      g->motion[eye] = texture(c.size[0], c.size[1], DXGI_FORMAT_R16G16_FLOAT, true, readable), g->depth[eye] = texture(c.size[0], c.size[1], DXGI_FORMAT_R32_FLOAT, true, readable);
      if (!g->motion[eye] || !g->depth[eye]) return EYES_NOTE("no memory for motion and depth: no frames are generated");
    }
    free = all.sets.insert(all.sets.end(), std::move(g));
  }
  auto* t = free_turn();
  if (!t) return EYES_NOTE("the card is %u frames behind: one goes without generated pictures", turns);
  auto& ran = all.ran[t - all.all];
  if (!ran.fence && FAILED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&ran.fence)))) return EYES_NOTE("no fence for motion and depth: no frames are generated");
  *t = {};
  t->guides = *free, t->sent = std::make_shared<std::atomic<bool>>(false), t->number = ++all.number;
  t->jitter[0] = part(NVSDK_NGX_Parameter_Jitter_Offset_X, 0), t->jitter[1] = part(NVSDK_NGX_Parameter_Jitter_Offset_Y, 0);
  t->moves = moves_changed(), t->by = by, t->by_before = by_before, t->across = width, t->aside = moving().distance;
  t->reset = reset, t->jittered = flags & NVSDK_NGX_DLSS_Feature_Flags_MVJittered, t->inverted = inverted;
  auto* dev = g_device.Get();
  const UINT step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV), first = UINT(t - all.all) * views;
  for (int eye = 0; eye < 2; ++eye) {
    auto* list = eye ? right : left;
    const UINT at = (first + UINT(eye) * 4) * step;
    const auto cpu = [&](UINT i) { return D3D12_CPU_DESCRIPTOR_HANDLE{all.heap->GetCPUDescriptorHandleForHeapStart().ptr + at + i * step}; };
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D, v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, v.Texture2D.MipLevels = 1;
    v.Format = read_as(md.Format), real<&D::CreateShaderResourceView>(dev, motion[eye], &v, cpu(0));
    v.Format = read_as(dd.Format), real<&D::CreateShaderResourceView>(dev, depth[eye], &v, cpu(1));
    auto *m = t->guides->motion[eye].Get(), *z = t->guides->depth[eye].Get();
    real<&D::CreateUnorderedAccessView>(dev, m, nullptr, nullptr, cpu(2)), real<&D::CreateUnorderedAccessView>(dev, z, nullptr, nullptr, cpu(3));
    c.step = moved == 0 && g_set.fault == Settings::torn ? 0.f : float(eye ? by_before - by : by - by_before) / float(width);
    c.from = eye ? -moved : moved;  // the left eye's picture goes to the left, so each place shows what was to its right
    ID3D12DescriptorHeap* heaps[] = {all.heap.Get()};
    change(list, {m, z}, readable, writes);
    real<&L::SetDescriptorHeaps>(list, 1u, heaps), real<&L::SetComputeRootSignature>(list, all.root.Get()), real<&L::SetPipelineState>(list, all.state.Get());
    real<&L::SetComputeRootDescriptorTable>(list, 0u, D3D12_GPU_DESCRIPTOR_HANDLE{all.heap->GetGPUDescriptorHandleForHeapStart().ptr + at});
    real<&L::SetComputeRoot32BitConstants>(list, 1u, UINT(sizeof(c) / 4), &c, 0u);
    real<&L::Dispatch>(list, (c.size[0] + 7) / 8, (c.size[1] + 7) / 8, 1u);
    change(list, {m, z}, writes, readable);
  }
  sends_turn(left, t->sent);
}

bool resizing(IDXGISwapChain* chain) {
  const auto s = session(chain);
  if (!s) return true;
  Alone alone(nullptr);
  s->continued = false, s->released = 0;
  return s->presenter->release_buffers();
}
IUnknown* queue_of(IDXGISwapChain* chain) {
  const auto s = session(chain);
  return s ? s->presenter->queue() : nullptr;
}
bool present(IDXGISwapChain* chain, UINT sync, UINT flags, HRESULT& result) {
  if (!g_set.generate) return false;
  const auto s = session(chain);
  if (!s) return false;
  Alone alone(nullptr);
  result = s->present(sync, flags);
  return true;
}
unsigned frame_limit() { return g_limit; }
std::string status() {
  std::lock_guard guard(g_status_lock);
  return g_status;
}
UINT64 needed() {
  const auto s = g_set.generate && g_on ? session(nullptr) : nullptr;
  DXGI_SWAP_CHAIN_DESC d{};
  if (!s || FAILED(s->chain->GetDesc(&d))) return 0;
  const auto game = framegen::wish();
  const UINT more = std::clamp(g_automatic ? g_high.load() : g_multiplier ? g_multiplier.load() : game.on ? game.multiplier : 2u, 2u, (s->limit ? s->limit : Presenter::most) + 1) - 1;
  // Two sets of drawn and generated pictures, of these as many as may be asked for; four of motion and depth of both eyes (at most: they have the size that the game draws), with the HUD apart two more pictures, and about four without it, each with the picture that it was taken from; and NVIDIA's own part: its guide (Streamline 2.11.1) gives 725 MB at 3840x2160, 272 at 1920x1080.
  return UINT64(d.BufferDesc.Width) * d.BufferDesc.Height * (2 * (more + 1) * 4 + 4 * 2 * 8 + 130 + (g_hudless ? 2 * 4 + 4 * 8 : 0));
}
bool settled() {
  const auto s = session(nullptr);
  return !s || s->presenter->settle();
}
void give_back() {
  Alone alone(nullptr);
  g_limit = 0;
  if (const auto s = session(nullptr)) {
    if (!s->give_back()) return ACO_LOG("eyes: what the generated frames need stays: the card isn't done with it");
    s->failed = nullptr;
  }
  std::lock_guard guard(g_guides_lock);  // the GPU is idle, and no list with 3D is left
  for (auto& t : g_converter.all) t = {};
  g_converter.sets.clear(), g_twice = 0;
}
}  // namespace anvil12::eyes::generate

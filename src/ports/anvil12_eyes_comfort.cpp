// Close-ups and long lenses (docs/STEREO_PLAN.md): with stereo.max_crossed above 0, the eyes come closer together where the lens is longer than in play, and closer still
// where something large would stand further in front of the screen than that part of the picture's width. Decided at a cut, and kept until the next one: each change waits
// for the card, begins both eyes' histories anew, and would be seen within a shot.
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>
#include <vector>

#include "core/kept.h"
#include "core/log.h"
#include "dlss/ngx.h"
#include "ports/anvil12_eyes_gpu.h"

namespace anvil12::eyes::comfort {
namespace {
using D = ID3D12Device;
using L = ID3D12GraphicsCommandList;

constexpr double play = 1.667 * 16 / 9;   // the projection's vertical number with the longest lens that is left as it is: 16:9 and 62 degrees across
constexpr double close = 1.75 * 16 / 9;   // from here on what is near counts too
constexpr double jump = 1.25;             // a lens that is so many times longer or shorter than in the frame before is a cut
constexpr double least = .05;             // a smaller change isn't worth a new history
constexpr double part = .05;              // so much of the picture has to be nearer than the nearest thing that counts
constexpr UINT across = 60, down = 18, samples = across * down;
constexpr UINT slots = 64;                // the game never has as many frames on their way, so none is written or read twice at a time
constexpr double far_away = 1e6;           // metres

constexpr char look_code[] = R"(
Texture2D<float4> depth : register(t0);
RWBuffer<float> found : register(u0);
cbuffer Constants : register(b0) { uint2 base; uint2 size; uint first; }
[numthreads(60, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
  found[first + id.y * 60 + id.x] = depth.Load(int3(base + uint2((id.xy + .5) * float2(size) / float2(60, 18)), 0)).x;
})";
struct Constants {
  UINT base[2], size[2], first;
};
struct Slot {
  std::shared_ptr<std::atomic<bool>> sent;
  UINT64 number{};
};
struct Looker {
  bool tried{}, ready{};
  ComPtr<ID3D12RootSignature> root;
  ComPtr<ID3D12PipelineState> state;
  ComPtr<ID3D12DescriptorHeap> heap;
  ComPtr<ID3D12Resource> found, seen;
  const float* values{};
  Slot all[slots];
  UINT64 number{};
};
std::mutex g_lock;
auto& g_looker = aco::kept<Looker>();
std::atomic<double> g_limit{};       // a part of the width; 0: off
UINT64 g_cut{};                      // the first look that shows the new shot, from the game's own reset. With g_lock
int g_reset{};                       // the same, not yet told to limited(): so many more presents it waits for that look to be sent. With g_lock
// Only on the thread that presents:
double g_factor = 1, g_most = std::numeric_limits<double>::infinity();
double g_lens{};
unsigned g_tries{};
ULONGLONG g_playing{};               // since when the lens is one of play while the eyes are closer together than wanted; 0: it isn't so

ComPtr<ID3D12Resource> memory(D3D12_HEAP_TYPE type, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
  const D3D12_HEAP_PROPERTIES where{type};
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, d.Width = UINT64(slots) * samples * 4, d.Height = d.DepthOrArraySize = d.MipLevels = 1, d.SampleDesc.Count = 1, d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, d.Flags = flags;
  ComPtr<ID3D12Resource> r;
  real<&D::CreateCommittedResource>(g_device.Get(), &where, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r));
  return r;
}
bool open() {
  auto& l = g_looker;
  if (std::exchange(l.tried, true)) return l.ready;
  const D3D12_DESCRIPTOR_HEAP_DESC h{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, slots * 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  void* at{};
  l.ready = (l.root = compute_root(1, 1, sizeof(Constants) / 4)) && (l.state = compute_pipeline(look_code, "the nearest thing", l.root.Get())) &&
            SUCCEEDED(real<&D::CreateDescriptorHeap>(g_device.Get(), &h, IID_PPV_ARGS(&l.heap))) &&
            (l.found = memory(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON)) &&
            (l.seen = memory(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST)) && SUCCEEDED(l.seen->Map(0, nullptr, &at));
  l.values = static_cast<const float*>(at);
  return l.ready;
}
// The newest look at the new shot whose list was sent; null: none. The game may have recorded the next frame's already, which nobody has sent. With g_lock.
const Slot* newest() {
  const Slot* best{};
  for (const auto& s : g_looker.all)
    if (s.number && s.number >= g_cut && s.sent && *s.sent && (!best || s.number > best->number)) best = &s;
  return best;
}
std::vector<double> depths(UINT64 look, const camera::Main& c) {  // in metres. With g_lock
  const float* from = g_looker.values + size_t(look % slots) * samples;
  std::vector<double> all(from, from + samples);
  for (auto& d : all) {
    const double z = c.near_by / (d + c.deep);  // clip z = near_by - deep * metres, and clip w = metres
    d = std::isfinite(z) && z > 0 ? std::min(z, far_away) : far_away;
  }
  return all;
}
// Metres to the nearest thing that is large enough; 0: not known. The card is idle, and the gate closed.
double nearest(const camera::Main& c) {
  std::lock_guard guard(g_lock);
  const auto* s = g_looker.ready ? newest() : nullptr;
  if (!s) return 0;
  auto all = depths(s->number, c);
  const auto k = all.begin() + ptrdiff_t(samples * part);
  std::nth_element(all.begin(), k, all.end());
  return *k;
}
}  // namespace

UINT64 newest_look() {
  std::lock_guard guard(g_lock);
  UINT64 best = 0;
  for (const auto& s : g_looker.all)
    if (s.number && s.sent && *s.sent) best = std::max(best, s.number);
  return best;
}
bool nearest_at(UINT64 look, const camera::Main& c, const double (&parts)[3], double (&metres)[3]) {
  std::lock_guard guard(g_lock);
  if (!g_looker.ready || g_looker.all[look % slots].number != look) return false;
  auto all = depths(look, c);
  for (int i = 0; i < 3; ++i) {
    const auto k = all.begin() + ptrdiff_t(samples * parts[i]);
    std::nth_element(all.begin(), k, all.end());
    metres[i] = *k;
  }
  return true;
}
void want(double percent) { g_limit = std::isfinite(percent) ? std::clamp(percent, 0., 100.) / 100 : 0; }

// On the left eye's list, right after its DLSS: the depth is in the state for reading then, and the game sets all that it needs anew.
void look(L* left, const NVSDK_NGX_Parameter* params, bool reset) {
  if (g_limit <= 0 && !worldmap::on() && !glide::counts()) return;
  std::lock_guard guard(g_lock);
  auto& l = g_looker;
  if (reset) g_cut = l.number + 1, g_reset = 3;
  aco::ngx::Params p(const_cast<NVSDK_NGX_Parameter*>(params));
  ID3D12Resource* depth{};
  if (!p.get(NVSDK_NGX_Parameter_Depth, &depth) || !depth) return EYES_NOTE("DLSS gets no depth: close-ups are only told by their lens");
  const auto d = depth->GetDesc();
  const auto number = [&](const char* name) { UINT v{}; return p.get(name, &v) ? v : 0u; };
  Constants c{};
  c.base[0] = number(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X), c.base[1] = number(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y);
  c.size[0] = number(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width), c.size[1] = number(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height);
  if (!c.size[0] || !c.size[1]) c.size[0] = UINT(d.Width), c.size[1] = d.Height;
  if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1 || (d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) || UINT64(c.base[0]) + c.size[0] > d.Width || UINT64(c.base[1]) + c.size[1] > d.Height)
    return EYES_NOTE("DLSS's depth can't be read: close-ups are only told by their lens");
  if (!open()) return EYES_NOTE("no way to read the depth: close-ups are only told by their lens");
  const UINT at = UINT(++l.number % slots), step = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  auto& s = l.all[at];
  s = {std::make_shared<std::atomic<bool>>(false), l.number};
  const auto cpu = [&](UINT i) { return D3D12_CPU_DESCRIPTOR_HANDLE{l.heap->GetCPUDescriptorHandleForHeapStart().ptr + (at * 2 + i) * step}; };
  D3D12_SHADER_RESOURCE_VIEW_DESC v{};
  v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D, v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, v.Texture2D.MipLevels = 1, v.Format = read_as(d.Format);
  real<&D::CreateShaderResourceView>(g_device.Get(), depth, &v, cpu(0));
  D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
  u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER, u.Format = DXGI_FORMAT_R32_FLOAT, u.Buffer.NumElements = slots * samples;
  real<&D::CreateUnorderedAccessView>(g_device.Get(), l.found.Get(), nullptr, &u, cpu(1));
  c.first = at * samples;
  ID3D12DescriptorHeap* heaps[] = {l.heap.Get()};
  real<&L::SetDescriptorHeaps>(left, 1u, heaps), real<&L::SetComputeRootSignature>(left, l.root.Get()), real<&L::SetPipelineState>(left, l.state.Get());
  real<&L::SetComputeRootDescriptorTable>(left, 0u, D3D12_GPU_DESCRIPTOR_HANDLE{l.heap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(at) * 2 * step});
  real<&L::SetComputeRoot32BitConstants>(left, 1u, UINT(sizeof(c) / 4), &c, 0u);
  real<&L::Dispatch>(left, 1u, down, 1u);
  change(left, {l.found.Get()}, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  real<&L::CopyBufferRegion>(left, l.seen.Get(), UINT64(c.first) * 4, l.found.Get(), UINT64(c.first) * 4, UINT64(samples) * 4);
  change(left, {l.found.Get()}, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  sends(left, s.sent);
}

// The newest one that the card is done with. It isn't asked for that: the game never has four frames on their way, and if it had, these would be the numbers of 64 looks ago.
bool seen(std::vector<float>& depth) {
  constexpr UINT64 late = 4;
  std::lock_guard guard(g_lock);
  const auto& l = g_looker;
  if (!l.ready || l.number <= late) return false;
  const auto& s = l.all[(l.number - late) % slots];
  if (s.number != l.number - late || !s.sent || !*s.sent) return false;
  const float* from = l.values + size_t(s.number % slots) * samples;
  depth.assign(from, from + samples);
  return true;
}
// Once a frame, before the distance comes into use: `wanted` metres between the eyes, or fewer. `idle` closes the gate and waits for the card, and says whether it is done.
double limited(double wanted, bool in_use, const std::function<bool()>& idle) {
  constexpr double none = std::numeric_limits<double>::infinity();
  const double limit = g_limit;
  const auto c = main_camera();
  const double before = std::exchange(g_lens, c.known ? c.tall : 0);
  bool cut{};
  {
    // The game's reset is told while the frame is recorded, perhaps before the last one is presented: then lens and depth are still the old shot's.
    std::lock_guard guard(g_lock);
    if (g_reset && (newest() || !--g_reset)) cut = true, g_reset = 0;
  }
  if (limit <= 0) return g_factor = 1, g_most = none, g_tries = 0, g_playing = 0, wanted;
  static double limit_before;
  if (cut || !in_use || std::exchange(limit_before, limit) != limit || (g_lens > 0 && before > 0 && (g_lens > before * jump || before > g_lens * jump))) g_tries = 3;
  const auto now = [&] { return std::min(wanted * g_factor, g_most); };
  // A cutscene can glide into play without a cut, and play would stay almost flat. One step is better than that.
  if (g_lens > 0 && g_lens <= play * 1.05 && now() < wanted * (1 - least)) {
    const auto at = GetTickCount64();
    if (!g_playing) g_playing = at;
    else if (at - g_playing >= 500) g_playing = 0, g_tries = std::max(g_tries, 1u);
  } else g_playing = 0;
  if (!g_tries || g_lens <= 0 || !(wanted > 0)) return now();
  if (!in_use) return now();  // the first frame in 3D counts as a cut
  --g_tries;
  const double factor = std::min(1., play / g_lens), screen = convergence();
  double most = none, z = 0;
  const bool near_counts = g_lens > close;
  if (near_counts) {
    if (!idle()) return now();
    z = nearest(c);
    if (!z && g_tries) return now();  // no look at this shot yet. On the last try the lens alone has to do
    if (z > 0 && (screen <= 0 || z < screen)) most = 2 * limit / (c.across * (1 / z - (screen > 0 ? 1 / screen : 0)));
  }
  const double old = now(), then = std::min(wanted * factor, most);
  const bool same = std::abs(then - old) < least * old;
  if (!same && !near_counts && !idle()) return old;
  g_tries = 0;
  if (same) return old;
  g_factor = factor, g_most = most, g_playing = 0;
  ACO_LOG("eyes: frame %u: another shot, lens %.2f, nearest %.2f m: the eyes are %.1f mm apart instead of %.1f", g_frame.load(), c.across, z, then * 1000, wanted * 1000);
  return then;
}
}  // namespace anvil12::eyes::comfort

// The finished picture without the HUD (docs/STEREO_PLAN.md, "Frame generation in 3D"). Resynced draws its HUD into a picture of its own, and one compute
// pass, ComposeUICompute, puts it over the finished scene while it applies brightness, sharper scaling and the like (captured, r5 and r11). Right after that
// pass, with all that the game has bound for it, it is recorded once more with no HUD: so everything else that it does is in the result, whatever the
// game's settings ask of it. Then both pictures are squeezed as the window's halves will be.
//
// The second time the pass runs with tables of ours: copies of the game's, made from the base's records of its descriptors, with an empty HUD and another
// place to write to. Which pass it is says the list of rows ("watch compose <digest>").
//
// Its place, and what it reads and writes there, is the same in all variants of the shader (from their declarations): t0 the HUD, premultiplied, t1 the
// scene, u0 the result. Anything else than what is expected, and the frame goes without this.
#include <algorithm>
#include <array>

#include "core/kept.h"
#include "ports/anvil12_eyes_gpu.h"

namespace anvil12::eyes::hud {
namespace {
using D = ID3D12Device;
using L = ID3D12GraphicsCommandList;
constexpr UINT places = 128, most_sets = 8, most_rooms = 32;  // descriptors for one eye and one of the two passes; frames; passes that the game's allocators hold

// With the game's own root signature, so that the numbers it has set stay.
constexpr char squeeze_code[] = R"(
Texture2D<float4> hud : register(t0);
Texture2D<float4> scene : register(t1);
Texture2D<float4> both : register(t2);
RWTexture2D<float4> without : register(u0);
RWTexture2D<float4> layer : register(u1);
[numthreads(8, 8, 1)] void main(uint2 at : SV_DispatchThreadID) {
  int3 a = int3(at.x * 2, at.y, 0), b = a + int3(1, 0, 0);
  without[at] = (scene.Load(a) + scene.Load(b)) * .5;
  layer[at] = float4((both.Load(a).rgb + both.Load(b).rgb) * .5, (hud.Load(a).a + hud.Load(b).a) * .5);
})";
struct Room {
  ComPtr<ID3D12DescriptorHeap> heap;
  ComPtr<ID3D12Resource> scene;  // the pass's own result, full width. One for all: each use ends before the next begins
};
struct Shared {
  std::vector<std::shared_ptr<Clean>> sets;  // those that nobody else holds are free
  std::vector<std::shared_ptr<Room>> rooms;
  ComPtr<ID3D12Resource> scene;
  std::vector<std::pair<ComPtr<ID3D12RootSignature>, ComPtr<ID3D12PipelineState>>> squeezers;  // null: it can't be made with this one
};
std::mutex g_lock;
auto& g = aco::kept<Shared>();
std::atomic<bool> g_wanted{}, g_refused{};

struct Place {
  size_t table = ~size_t{};
  UINT at{};
};
Place find(const Root& root, std::vector<ConstantRange> Root::Param::*ranges, UINT base) {
  for (size_t i = 0; i < root.params.size(); ++i)
    for (const auto& r : root.params[i].*ranges)
      if (!r.space && base >= r.base && base - r.base < r.count) return {i, r.offset + (base - r.base)};
  return {};
}
bool flat(const Constants& c, View::Kind kind) {  // a view of a plain texture that is still there
  if (!c.view) return false;
  const auto& v = *reinterpret_cast<const View*>(c.va);
  if (v.kind != kind || !v.res || v.res->gone || v.res->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || v.res->desc.SampleDesc.Count != 1) return false;
  if (!v.described) return true;
  return kind == View::srv ? v.s.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D && !v.s.Texture2D.MostDetailedMip : v.u.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D && !v.u.Texture2D.MipSlice;
}
void see(ID3D12Resource* r, DXGI_FORMAT f, D3D12_CPU_DESCRIPTOR_HANDLE at) {  // null: an empty view
  D3D12_SHADER_RESOURCE_VIEW_DESC v{f, D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, {}};
  v.Texture2D.MipLevels = 1;
  real<&D::CreateShaderResourceView>(g_device.Get(), r, &v, at);
}
void write(ID3D12Resource* r, DXGI_FORMAT f, D3D12_CPU_DESCRIPTOR_HANDLE at) {
  D3D12_UNORDERED_ACCESS_VIEW_DESC v{f, D3D12_UAV_DIMENSION_TEXTURE2D, {}};
  real<&D::CreateUnorderedAccessView>(g_device.Get(), r, nullptr, &v, at);
}
template <class T, class Fits, class Make>
std::shared_ptr<T> free_one(std::vector<std::shared_ptr<T>>& all, size_t most, Fits fits, Make make) {
  std::erase_if(all, [&](const auto& x) { return x.use_count() == 1 && !fits(*x); });
  for (auto& x : all)
    if (x.use_count() == 1) return x;
  if (all.size() >= most) return EYES_NOTE("the card is %zu frames behind: one goes with the HUD in its generated pictures", most), nullptr;
  auto made = std::make_shared<T>();
  if (!make(*made)) return EYES_NOTE("no memory for pictures without the HUD"), nullptr;
  return all.emplace_back(std::move(made));
}
}  // namespace

void want(bool on) { g_wanted = on; }
bool wanted() { return g_wanted.load(std::memory_order_relaxed) && !g_refused.load(std::memory_order_relaxed); }

bool take(const Pass& pass, Caught& out) {
  const auto& root = *pass.root;
  const auto& tables = *pass.tables;
  constexpr auto reads = &Root::Param::reads, writes_to = &Root::Param::writes;
  const Place hud = find(root, reads, 0), scene = find(root, reads, 1), both = find(root, reads, 2), result = find(root, writes_to, 0), second = find(root, writes_to, 1);
  for (const auto& p : {hud, scene, both, result, second})
    if (p.table >= tables.size() || !tables[p.table]) return EYES_NOTE("the HUD's pass has its pictures elsewhere: generated pictures move the HUD too"), false;

  // The game's tables, as they are now.
  struct Table {
    size_t index;
    const Descriptors* heap;
    UINT64 from;
    UINT first;  // among ours
  };
  std::vector<Table> bound;
  UINT all = 0;
  for (size_t i = 0; i < tables.size(); ++i) {
    const auto& p = root.params[i];
    if (!p.count || !tables[i]) continue;
    const auto* h = heap_at_gpu(tables[i]);
    if (!h || h->constants.empty() || p.count > places - all) return EYES_NOTE("the tables of the HUD's pass can't be copied: generated pictures move the HUD too"), false;
    bound.push_back({i, h, (tables[i] - h->gpu) / h->step, all}), all += p.count;
  }
  const auto was = [&](const Table& t, UINT i) { return t.from + i < t.heap->constants.size() ? t.heap->constants[t.from + i] : Constants{}; };
  const auto at = [&](const Place& p) { return was(*std::find_if(bound.begin(), bound.end(), [&](const Table& t) { return t.index == p.table; }), p.at); };
  const Constants layer_view = at(hud), result_view = at(result);
  if (!flat(layer_view, View::srv) || !flat(result_view, View::uav)) return EYES_NOTE("the HUD's pass reads or writes something else than a plain picture: generated pictures move the HUD too"), false;
  const auto *from = reinterpret_cast<const View*>(layer_view.va), *to = reinterpret_cast<const View*>(result_view.va);
  const auto& d = to->res->desc;
  const DXGI_FORMAT format = to->described && to->u.Format != DXGI_FORMAT_UNKNOWN ? to->u.Format : d.Format;
  ID3D12Resource* drawn[2] = {to->res->left, to->res->twin()};
  if (!drawn[1] || d.Width != from->res->desc.Width || d.Height != from->res->desc.Height || (d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) ||
      (format != DXGI_FORMAT_R8G8B8A8_UNORM && format != DXGI_FORMAT_B8G8R8A8_UNORM && format != DXGI_FORMAT_R10G10B10A2_UNORM))
    return EYES_NOTE("the HUD of %llux%u goes over a picture of %llux%u, format %d: not a case for generated pictures without it", (unsigned long long)from->res->desc.Width, from->res->desc.Height,
                     (unsigned long long)d.Width, d.Height, int(format)), false;

  std::lock_guard guard(g_lock);
  const UINT width = UINT(d.Width), height = d.Height, half = width / 2;
  auto squeezer = std::find_if(g.squeezers.begin(), g.squeezers.end(), [&](const auto& s) { return s.first.Get() == root.object; });
  if (squeezer == g.squeezers.end()) {
    g.squeezers.push_back({root.object, compute_pipeline(squeeze_code, "the picture without the HUD", root.object)});
    squeezer = g.squeezers.end() - 1;
    ACO_LOG("eyes: the picture without the HUD is taken from the game's own pass, %ux%u, format %d%s", width, height, int(format), squeezer->second ? "" : ": that can't be done");
  }
  if (!squeezer->second) return false;
  if (!g.scene || g.scene->GetDesc().Width != width || g.scene->GetDesc().Height != height || g.scene->GetDesc().Format != format) g.scene = texture(width, height, format, true, writes);
  if (!g.scene) return EYES_NOTE("no memory for pictures without the HUD"), false;
  auto clean = free_one(g.sets, most_sets, [&](const Clean& c) { return c.width == half && c.height == height && c.format == format; }, [&](Clean& c) {
    c.width = half, c.height = height, c.format = format;
    for (int eye = 0; eye < 2; ++eye)
      if (!(c.without[eye] = texture(half, height, format, true, readable)) || !(c.layer[eye] = texture(half, height, DXGI_FORMAT_R8G8B8A8_UNORM, true, readable))) return false;
    return true;
  });
  auto room = clean ? free_one(g.rooms, most_rooms, [](const Room&) { return true; }, [](Room& r) {
    const D3D12_DESCRIPTOR_HEAP_DESC h{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, places * 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    return SUCCEEDED(real<&D::CreateDescriptorHeap>(g_device.Get(), &h, IID_PPV_ARGS(&r.heap)));
  }) : nullptr;
  if (!room) return false;
  room->scene = g.scene;

  const UINT step = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  const auto cpu = room->heap->GetCPUDescriptorHandleForHeapStart();
  const auto gpu = room->heap->GetGPUDescriptorHandleForHeapStart();
  const auto same = [](const Place& p, const Table& t, UINT i) { return p.table == t.index && p.at == i; };
  for (int eye = 0; eye < 2; ++eye) {
    auto* list = eye ? pass.right : pass.left;
    const UINT part = UINT(eye) * places * 2;
    for (int squeeze = 0; squeeze < 2; ++squeeze)
      for (const auto& t : bound) {
        const auto& p = root.params[t.index];
        const auto each = [&](const std::vector<ConstantRange>& ranges, auto make) {
          for (const auto& r : ranges)
            for (UINT i = r.offset; i < r.offset + r.count; ++i) make(i, D3D12_CPU_DESCRIPTOR_HANDLE{cpu.ptr + SIZE_T(part + UINT(squeeze) * places + t.first + i) * step});
        };
        each(p.constants, [&](UINT i, auto where) { const auto c = was(t, i); remake(c.view ? Constants{} : c, eye, where); });
        each(p.reads, [&](UINT i, auto where) {
          const auto c = was(t, i);
          if (same(hud, t, i) ? !squeeze : !c.view) see(nullptr, DXGI_FORMAT_R8G8B8A8_UNORM, where);
          else if (squeeze && same(scene, t, i)) see(room->scene.Get(), format, where);
          else if (squeeze && same(both, t, i)) see(drawn[eye], format, where);
          else remake(c, eye, where);
        });
        each(p.writes, [&](UINT i, auto where) {
          if (same(result, t, i)) write(squeeze ? clean->without[eye].Get() : room->scene.Get(), format, where);
          else if (squeeze && same(second, t, i)) write(clean->layer[eye].Get(), DXGI_FORMAT_R8G8B8A8_UNORM, where);
          else write(nullptr, DXGI_FORMAT_R8G8B8A8_UNORM, where);
        });
      }
    ID3D12DescriptorHeap* heaps[] = {room->heap.Get(), pass.samplers};
    real<&L::SetDescriptorHeaps>(list, pass.samplers ? 2u : 1u, heaps);
    const auto bind = [&](int squeeze) {
      for (const auto& t : bound) real<&L::SetComputeRootDescriptorTable>(list, UINT(t.index), D3D12_GPU_DESCRIPTOR_HANDLE{gpu.ptr + UINT64(part + UINT(squeeze) * places + t.first) * step});
      for (size_t i = 0; i < tables.size(); ++i)  // those of samplers stay the game's, but have to be set again with the heaps
        if (const auto* h = !root.params[i].count && root.params[i].type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE && tables[i] ? heap_at_gpu(tables[i]) : nullptr; h && h->left == pass.samplers)
          real<&L::SetComputeRootDescriptorTable>(list, UINT(i), D3D12_GPU_DESCRIPTOR_HANDLE{tables[i]});
    };
    bind(0), real<&L::Dispatch>(list, pass.x, pass.y, pass.z);
    change(list, {room->scene.Get(), drawn[eye]}, writes, readable), change(list, {clean->without[eye].Get(), clean->layer[eye].Get()}, readable, writes);
    real<&L::SetPipelineState>(list, squeezer->second.Get());
    bind(1), real<&L::Dispatch>(list, (half + 7) / 8, (height + 7) / 8, 1u);
    change(list, {clean->without[eye].Get(), clean->layer[eye].Get()}, writes, readable), change(list, {room->scene.Get(), drawn[eye]}, readable, writes);
  }
  for (const auto& t : bound)
    for (const auto* ranges : {&root.params[t.index].constants, &root.params[t.index].reads})
      for (const auto& r : *ranges)
        for (UINT i = r.offset; i < r.offset + r.count; ++i) out.seen.push_back({t.heap, t.from + i, was(t, i)});
  const auto& last = *std::find_if(bound.begin(), bound.end(), [&](const Table& t) { return t.index == result.table; });
  out.seen.push_back({last.heap, last.from + result.at, result_view});
  out.clean = std::move(clean), out.room = std::move(room);
  return true;
}

bool holds(const Caught& caught) {
  if (!caught.clean) return false;
  for (const auto& s : caught.seen) {
    const auto now = s.heap->live && s.at < s.heap->constants.size() ? s.heap->constants[s.at] : Constants{};
    if (s.heap->live && now.va == s.was.va && now.size == s.was.size && now.view == s.was.view) continue;
    // Any doubt ends it for this run: what we recorded with isn't what the game's pass runs with.
    if (!g_refused.exchange(true)) ACO_LOG("eyes: the HUD's pass gets a view written anew after it was recorded: from here on generated pictures move the HUD too");
    return false;
  }
  return true;
}
void forget() {
  std::lock_guard guard(g_lock);
  g.sets.clear(), g.rooms.clear(), g.squeezers.clear(), g.scene.Reset();
}
}  // namespace anvil12::eyes::hud

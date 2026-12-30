// The icons of the world map lie on its land ([stereo] markers=, docs/STEREO_PLAN.md, "Design: the land's icons go through a moved viewport"). After DLSS each
// eye's picture is moved to the side for the screen's distance, but the interface is drawn later, so all of it stands at the screen, thousands of metres in front of
// the land that it is about.
//
// Resynced draws the interface with a few indirect calls, one draw for each element. While the map is open such a call is recorded here as several: the menu's
// elements and the land's take turns, in the game's order, and the land's go through a viewport that is moved like the picture. The game's shader cuts elements
// by their own place, not by the pixel's, so its masks move along. Which elements are the land's is decided when the list is submitted, because the game may write
// until then: each of our calls has room for all draws, and those that belong to another one are empty in it.
//
// The map is recognised by its depth and by its interface (anvil12_map_icons.h). In any doubt an element stays where the game draws it.
#include <algorithm>
#include <cstring>
#include <functional>
#include <unordered_map>
#include <utility>

#include "core/kept.h"
#include "core/log.h"
#include "ports/anvil12_eyes_hook.h"

namespace anvil12::eyes::worldmap {
namespace {
using D = ID3D12Device;
constexpr UINT64 most_kept = 1 << 18;  // of one buffer; the interface's have up to 31 KB in a recording
UINT64 most_in_all() { return g_set.fault == Settings::full ? 300 << 10 : 64 << 20; }  // the world's own vertices come by here too
constexpr UINT64 room = UINT64(most_draws) * most_runs * sizeof(Draw);
constexpr size_t most_calls = 128;  // on their way to the card at a time
constexpr UINT most_corners = 1 << 16;

struct Content {  // what a buffer for vertices or indices holds: the game fills it once and uses it for many frames
  std::vector<BYTE> bytes;
  UINT64 from = ~0ull, to = 0;  // what is known of it, in one piece
  unsigned used{};              // the frame in which it was last filled or looked at
};
struct State {
  std::unordered_map<Res*, Content> contents;
  UINT64 bytes{}, most{};  // in them; and the most there ever was
  std::vector<std::shared_ptr<Call>> calls;
  std::vector<float> depth;
  // Since the depth last began to say map:
  bool told{}, like{};  // it was the map's interface, and said so in the log; and in the last submission too
  bool split{};         // its calls came in several submissions
  unsigned unlike{};    // submissions in a row with another interface
  unsigned unknown{}, changes{};  // calls that couldn't be read; how often `like` came back after it had been gone: all of it jumps then
  unsigned last{~0u};   // the frame of the last submission
};
std::mutex g_lock;
auto& g = aco::kept<State>();
std::atomic<bool> g_on{};
std::atomic<float> g_land{};  // metres to it; 0: by the depth the map isn't open
std::atomic<unsigned> g_taken{};  // calls of the game's that were recorded as ours
std::atomic<bool> g_split{};  // State::split, for the threads that record

std::shared_ptr<Call> unused() {
  std::lock_guard guard(g_lock);
  for (auto& c : g.calls)
    if (c.use_count() == 1) return c;  // neither a list nor the allocator that it was recorded with holds it: the card is done
  if (g.calls.size() >= most_calls) return nullptr;
  auto c = std::make_shared<Call>();
  const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_UPLOAD};
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, d.Width = room, d.Height = d.DepthOrArraySize = d.MipLevels = 1, d.SampleDesc.Count = 1, d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  const D3D12_RANGE nothing{};
  void* p{};
  if (FAILED(real<&D::CreateCommittedResource>(g_device.Get(), &where, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&c->buffer))) ||
      FAILED(c->buffer->Map(0, &nothing, &p)))
    return nullptr;
  c->cpu = static_cast<Draw*>(p);
  g.calls.push_back(c);
  return c;
}
void drop(Res* r) {  // with g_lock
  if (const auto i = g.contents.find(r); i != g.contents.end()) g.bytes -= i->second.bytes.size(), g.contents.erase(i);
}
void make_room() {  // for a while: down to three quarters, those first that nobody has filled or looked at for longest. With g_lock
  std::vector<std::pair<unsigned, Res*>> all;
  for (const auto& [r, c] : g.contents) all.push_back({g_frame - c.used, r});
  std::sort(all.begin(), all.end(), std::greater<>());
  for (size_t i = 0; i < all.size() && g.bytes > most_in_all() / 4 * 3; ++i) drop(all[i].second);
}
void read_copy(const Item& i) {  // with g_lock
  if (i.to->gone || i.at > i.to->size || i.bytes > i.to->size - i.at) return;
  if (!g.contents.contains(i.to) && g.bytes + i.to->size > most_in_all()) make_room();
  auto& c = g.contents[i.to];
  if (c.bytes.empty()) c.bytes.resize(i.to->size), g.bytes += i.to->size, g.most = std::max(g.most, g.bytes);
  c.used = g_frame;
  if (!written_by_cpu(i.from, i.first, i.bytes, c.bytes.data() + i.at)) return drop(i.to);  // from somewhere else: it isn't known any more
  if (c.from == ~0ull || i.at > c.to || i.at + i.bytes < c.from) c.from = i.at, c.to = i.at + i.bytes;
  else c.from = std::min(c.from, i.at), c.to = std::max(c.to, i.at + i.bytes);
}
// The bytes that a view shows; none: they aren't known. With g_lock.
std::pair<const BYTE*, size_t> shown(UINT64 va, UINT size, std::vector<BYTE>& now) {
  auto* r = va ? res_at(va) : nullptr;
  if (!r) return {};
  const UINT64 at = va - r->va, end = std::min<UINT64>(at + size, r->size);
  if (r->upload && end - at <= most_kept) {
    now.resize(end - at);
    if (written_by_cpu(r, at, end - at, now.data())) return {now.data(), now.size()};
    return {};
  }
  const auto i = g.contents.find(r);
  if (i == g.contents.end() || i->second.from > at || i->second.to < end) return {};
  i->second.used = g_frame;
  return {i->second.bytes.data() + at, size_t(end - at)};
}
// Where its elements lie in the picture. Empty: something isn't known, or isn't as in the recording. With g_lock.
map_icons::Call boxes(const Call& c, const std::vector<Draw>& draws) {
  float block[16];
  Constants b;
  if (c.heap && c.at < c.heap->constants.size()) b = c.heap->constants[c.at];
  else if (!c.heap) b = {c.at, sizeof(block)};
  auto* memory = b.va && !b.view ? res_at(b.va) : nullptr;
  if (!memory || !written_by_cpu(memory, b.va - memory->va, sizeof(block), block)) return {};
  if (block[3] != 0 || block[7] != 0 || block[15] != 1) return {};  // not flat
  static std::vector<BYTE> own[2];
  const auto v = shown(c.vertices.BufferLocation, c.vertices.SizeInBytes, own[0]), x = shown(c.indices.BufferLocation, c.indices.SizeInBytes, own[1]);
  const UINT stride = c.vertices.StrideInBytes, wide = c.indices.Format == DXGI_FORMAT_R16_UINT ? 2 : 4;
  if (!v.first || !x.first || stride < std::max(8u, c.pipeline->colour + 4)) return {};
  map_icons::Call all;
  for (const auto& d : draws) {
    map_icons::Box box{INFINITY, INFINITY, -INFINITY, -INFINITY, 0};
    if (d.instances > 1 || d.indices > most_corners) return {};
    for (UINT i = 0; d.instances && i < d.indices; ++i) {
      const UINT64 k = (UINT64(d.first) + i) * wide;
      UINT n = 0;
      if (k + wide > x.second) return {};
      memcpy(&n, x.first + k, wide);
      const INT64 place = (INT64(n) + d.base) * INT64(stride);
      if (place < 0 || UINT64(place) + stride > v.second) return {};
      float at[2];
      memcpy(at, v.first + place, 8);
      const float px = (at[0] * block[0] + at[1] * block[4] + block[12] + 1) / 2 * c.width, py = (1 - (at[0] * block[1] + at[1] * block[5] + block[13])) / 2 * c.height;
      if (!std::isfinite(px) || !std::isfinite(py)) return {};
      box.x0 = std::min(box.x0, px), box.x1 = std::max(box.x1, px), box.y0 = std::min(box.y0, py), box.y1 = std::max(box.y1, py);
      box.solid = std::max(box.solid, float(v.first[place + c.pipeline->colour + 3]) / 255);
    }
    all.push_back(box);
  }
  return all;
}
// The draws of a call, each in the one of ours that it belongs to; false: they take turns too often. Ours with an odd number are the land's.
bool deal(const std::vector<Draw>& draws, const std::vector<bool>* land, std::vector<Draw>& out) {
  out.assign(draws.size() * most_runs, Draw{});
  UINT run = 0;
  for (size_t i = 0; i < draws.size(); ++i) {
    if (land && (*land)[i] != bool(run & 1)) ++run;
    if (run >= most_runs) return false;
    out[run * draws.size() + i] = draws[i];
  }
  return true;
}
}  // namespace

void want(bool on) { g_on = on; }
bool on() { return g_on.load(std::memory_order_relaxed); }
void copied(std::vector<Item>& items, ID3D12Resource* to, UINT64 at, ID3D12Resource* from, UINT64 first, UINT64 bytes) {
  auto* d = res_of(to);
  if (bytes == ~0ull && d) bytes = d->size;
  if (!d || d->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !(d->desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) || d->size > most_kept) return;
  items.push_back({d, at, res_of(from), first, bytes, nullptr});
}
// While a call is recorded for both eyes. Null: it goes on as the game has it.
std::shared_ptr<Call> take(std::vector<Item>& items, const interface_::Bound& bound, const Pipeline* pipeline, const Root* root, const std::vector<UINT64>& tables, ID3D12Resource* args, UINT64 args_at,
                           UINT draws, ID3D12Resource* count) {
  const float land = g_land.load(std::memory_order_relaxed);
  if (!on() || land <= 0 || g_split || !args || count || !draws || draws > most_draws || !root || !pipeline->corners || !bound.target) return nullptr;
  const auto& d = bound.target->desc;
  const auto& v = bound.viewport;
  if (bound.viewports != 1 || v.TopLeftX != 0 || v.TopLeftY != 0 || v.Width != float(d.Width) || v.Height != float(d.Height)) return nullptr;
  const auto moved = dlss::moved();
  const auto shift = map_icons::shift_at(int(std::lround(double(moved.by) * double(d.Width) / std::max(1u, moved.width))), convergence(), land);
  if (!shift.left && !shift.right) return nullptr;
  auto* from = res_of(args);
  Draw first{};
  if (!written_by_cpu(from, args_at, sizeof(first), &first)) return EYES_NOTE("the interface's draws lie where the CPU can't read them: the map's icons stay at the screen"), nullptr;
  auto c = unused();
  if (!c) return EYES_NOTE("no memory for the map's icons: they stay at the screen"), nullptr;
  c->pipeline = pipeline, c->heap = nullptr, c->at = 0, c->args = from, c->args_at = args_at, c->draws = draws, c->vertices = bound.vertices, c->indices = bound.indices;
  c->width = float(d.Width), c->height = float(d.Height), c->shift = shift, c->filled = false;
  if (g_set.fault != Settings::leftover) memset(static_cast<void*>(c->cpu), 0, size_t(draws) * most_runs * sizeof(Draw));  // if it's never filled, nothing is drawn, and not something from buffers that are gone
  for (size_t i = 0; i < tables.size() && i < root->params.size(); ++i) {
    const auto& p = root->params[i];
    if (!tables[i]) continue;
    if (p.type == D3D12_ROOT_PARAMETER_TYPE_CBV && !p.base && p.space == 3) c->at = tables[i];
    if (p.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
    if (auto* h = heap_at_gpu(tables[i]))
      for (const auto& r : p.constants)
        if (!r.base && r.space == 3) c->heap = h, c->at = (tables[i] - h->gpu) / h->step + r.offset;
  }
  items.push_back({nullptr, 0, nullptr, 0, 0, c});
  ++g_taken;
  return c;
}
// Just before these lists go to the card, in their order. Not `both`: the right eye's don't, and then the left eye's picture isn't one half of a pair.
void submitted(const std::vector<const std::vector<Item>*>& lists, bool both) {
  if (std::all_of(lists.begin(), lists.end(), [](auto* l) { return l->empty(); })) return;
  _mm_mfence();
  std::lock_guard guard(g_lock);
  static std::vector<Call*> calls;
  static std::vector<std::vector<Draw>> draws;
  static std::vector<map_icons::Call> all;
  static std::vector<Draw> out;
  calls.clear(), draws.clear(), all.clear();
  for (const auto* items : lists)
    for (const auto& i : *items) {
      if (!i.call) {
        if (on()) read_copy(i);  // else the next ones wouldn't be seen, and these bytes would be old when it is switched on again
        continue;
      }
      if (std::exchange(i.call->filled, true)) {  // while the card may still read what it has got the first time
        EYES_NOTE("a list with the map's interface is submitted a second time: it keeps the draws of the first");
        continue;
      }
      auto& now = draws.emplace_back(i.call->draws);
      if (!written_by_cpu(i.call->args, i.call->args_at, now.size() * sizeof(Draw), now.data())) EYES_NOTE("the interface's draws can't be read any more: a frame lacks some of them"), now.assign(now.size(), Draw{});
      calls.push_back(i.call.get());
      all.push_back(both ? boxes(*i.call, now) : map_icons::Call{});
      g.unknown += both && all.back().empty();
    }
  if (calls.empty() || ((!both || !on()) && (g_set.fault == Settings::unfilled || g_set.fault == Settings::leftover))) return;
  const auto land = map_icons::on_land(all, calls[0]->width, calls[0]->height);
  size_t on_it = 0, elements = 0;
  for (size_t i = 0; i < calls.size(); ++i) {
    const bool known = !land.empty() && land[i].size() == draws[i].size();
    if (!deal(draws[i], known ? &land[i] : nullptr, out)) EYES_NOTE("menu and land take turns more than %u times in one call: it stays at the screen", most_runs - 1), deal(draws[i], nullptr, out);
    else if (known) on_it += size_t(std::count(land[i].begin(), land[i].end(), true));
    elements += draws[i].size();
    memcpy(static_cast<void*>(calls[i]->cpu), out.data(), out.size() * sizeof(Draw));
  }
  _mm_sfence();
  if (!both) return;
  const bool like = !land.empty(), again = std::exchange(g.last, g_frame.load()) == g_frame;
  if (again && !(like && g.like) && !std::exchange(g.split, true))
    ACO_LOG("eyes: frame %u: the interface comes in several submissions, so nobody can sort it as a whole: until the map is opened again all of it stays at the screen", g_frame.load());  // or the last of one frame and the first of the next fell into one number
  g.changes += g.told && like && !g.like, g.like = like;
  if (like) {
    g.unlike = 0;
    if (!std::exchange(g.told, true))
      ACO_LOG("eyes: frame %u: the map is open: its land is %.0f m away, and %zu of %zu elements in %zu calls lie on it, %d pixels to the right for the left eye and %d for the right one", g_frame.load(),
              double(g_land.load()), on_it, elements, calls.size(), calls[0]->shift.left, calls[0]->shift.right);
  } else if (++g.unlike == 60)
    ACO_LOG("eyes: frame %u: all there is lies %.0f m away, as on the map, but the interface isn't the map's: %zu calls, %zu of them not known, the first with %zu elements. It stays at the screen",
            g_frame.load(), double(g_land.load()), calls.size(), size_t(std::count_if(all.begin(), all.end(), [](const auto& c) { return c.empty(); })), draws[0].size());
}
void frame() {  // before each present
  const bool wanted = on();
  static unsigned said = ~0u;
  if (const unsigned n = g_taken; g_set.report && g_frame % g_set.report == 0 && std::exchange(said, n) != n)
    ACO_LOG("eyes: frame %u: the world map's icons on its land: %s, %u calls of the interface recorded as ours so far", g_frame.load(), wanted ? "on" : "off", n);
  static bool before;
  if (!std::exchange(before, wanted) && !wanted) return;
  const auto camera = main_camera();  // before the lock: it waits for a submission, and a submission for this lock
  std::lock_guard guard(g_lock);
  if (g_frame % 256 == 0) std::erase_if(g.contents, [](const auto& x) { return x.first->gone.load() && (g.bytes -= x.second.bytes.size(), true); });
  float land = 0;
  if (wanted && camera.known && comfort::seen(g.depth)) {
    for (auto& d : g.depth) d = d > 0 ? float(camera.near_by / (double(d) + camera.deep)) : 0;  // clip z = near_by - deep * metres, and clip w = metres. 0 is what the picture is cleared to: nothing there
    land = map_icons::depth_of_land(g.depth);
  }
  if (land <= 0 && g_land > 0) {
    if (g.told) ACO_LOG("eyes: frame %u: the map is closed; %u times a call of its interface wasn't known, and %u times its interface went away and came back meanwhile. %.1f MB of vertices and indices kept, %.1f at most", g_frame.load(), g.unknown,
                        g.changes, double(g.bytes) / 1048576, double(g.most) / 1048576);
    g.told = g.like = g.split = false, g.unlike = g.unknown = g.changes = 0;
  }
  g_land = land;
  g_split = g.split;
  if (!wanted) g.contents.clear(), g.bytes = 0;  // copies aren't noticed any more
}
void forget() {  // with the card idle
  std::lock_guard guard(g_lock);
  g.calls.clear(), g_land = 0;
}
}  // namespace anvil12::eyes::worldmap

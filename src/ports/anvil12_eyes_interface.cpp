// The game's interface, written down for some frames in a row ([eyes] interface=, any new number), so that a rule for its markers can be tried without the
// game (docs/STEREO_PLAN.md, "Markers at their target's depth"). Lab only: without [eyes] interface_keep=1 at the start nothing here runs.
//
// Resynced draws all of it with a few indirect calls of one shader (the list of rows names it: "watch interface <digest>"). The vertices lie in memory of the
// card, filled from memory that the CPU can read when something in them changes. So each such copy into a buffer for vertices or indices alone is read as its
// list is submitted, and kept as long as the buffer lives: then the contents are known in a frame in which nothing is copied. Nothing is read back from the
// card, and nothing in the picture changes. What isn't known is called unknown.
//
// All is written after the last frame: interface-N/frames.jsonl, a line for each frame, and interface-N/buffers/, a file for each distinct content.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <thread>
#include <unordered_map>

#include "core/kept.h"
#include "core/log.h"
#include "ports/anvil12_eyes_hook.h"

namespace anvil12::eyes::interface_ {
namespace {
constexpr UINT64 most_kept = 1 << 20;  // a captured frame has 960 such buffers up to this size, 4.9 MB together
constexpr size_t most_written = 1 << 30;
constexpr UINT row = 16, element = 5, most_elements = 4096, most_draws = 512;  // of the list: bytes a row, rows an element
std::atomic<bool> g_keep{};
std::atomic<unsigned> g_left{};  // frames still to come; not 0: calls are recorded

struct Content {
  std::vector<BYTE> bytes;
  UINT64 from = ~0ull, to = 0;  // what is known of it, in one piece
  std::string id;               // of this content, once somebody has asked
};
struct Frame {
  unsigned number{};
  double ms{}, distance{}, convergence{};
  std::string main, calls;
  UINT size[2]{};
};
std::mutex g_lock;  // everything below
struct State {
  std::unordered_map<Res*, Content> contents;
  std::map<std::string, std::vector<BYTE>> blobs;
  std::vector<Frame> frames;
  Frame now;
  std::string main;  // the camera that was seen last, and in which frame
  size_t bytes{};    // of all the contents to be written
  unsigned name{}, calls{}, unknown{};
  UINT size[2]{};
};
auto& g = aco::kept<State>();

double ms() {
  LARGE_INTEGER hz, now;
  QueryPerformanceFrequency(&hz), QueryPerformanceCounter(&now);
  return double(now.QuadPart) * 1000 / double(hz.QuadPart);
}
template <class... A>
void add(std::string& to, const char* fmt, A... a) {
  char text[256];
  snprintf(text, sizeof(text), fmt, a...);
  to += text;
}
void numbers(std::string& to, const float* v, UINT n) {
  to += '[';
  for (UINT i = 0; i < n; ++i) std::isfinite(v[i]) ? add(to, i ? ",%.9g" : "%.9g", double(v[i])) : add(to, i ? ",null" : "null");
  to += ']';
}
void read_any(void* to, const char* from, size_t n) {  // read_upload() wants 16-byte places, and a game's copy may begin at any fourth byte
  alignas(16) char edge[16];
  auto* t = static_cast<char*>(to);
  if (const size_t in = UINT64(from) % 16; in && n) {
    const size_t some = std::min(n, 16 - in);
    read_upload(edge, from - in, 16);
    memcpy(t, edge + in, some), t += some, from += some, n -= some;
  }
  const size_t whole = n / 16 * 16;
  read_upload(t, from, whole);
  if (n > whole) read_upload(edge, from + whole, 16), memcpy(t + whole, edge, n - whole);  // the 16 bytes lie in one page, so all can be read
}
bool read(Res* r, UINT64 at, UINT64 n, void* to) {  // what the CPU has written there
  if (!r || r->gone || !r->upload || r->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || at > r->size || n > r->size - at) return false;
  if (r->cpu_right.load(std::memory_order_acquire)) return read_any(to, r->cpu_left + at, n), true;  // mapped by us already
  void* p{};
  if (FAILED(r->left->Map(0, nullptr, &p))) return false;
  read_any(to, static_cast<const char*>(p) + at, n);
  const D3D12_RANGE nothing{};
  r->left->Unmap(0, &nothing);
  return true;
}
std::string keep(const BYTE* p, size_t n) {
  UINT64 h[2] = {0xcbf29ce484222325ull, 0x9e3779b97f4a7c15ull};  // two sums: a name for some hundred contents
  for (size_t i = 0; i < n; ++i) h[0] = (h[0] ^ p[i]) * 0x100000001b3ull, h[1] = (h[1] + p[i]) * 0xff51afd7ed558ccdull, h[1] ^= h[1] >> 29;
  char id[48];
  snprintf(id, sizeof(id), "%016llx%08x-%zu", (unsigned long long)h[0], UINT(h[1]), n);
  if (g.blobs.try_emplace(id, p, p + n).second) g.bytes += n;
  return id;
}
Content* content(Res* r) {
  const auto i = r ? g.contents.find(r) : g.contents.end();
  return i == g.contents.end() ? nullptr : &i->second;
}
// {"buffer":..., "at":...}, or "unknown". `out`: its bytes from there on.
std::string buffer(UINT64 va, UINT size, UINT stride, const char* how, std::pair<const BYTE*, size_t>& out) {
  auto* r = va ? res_at(va) : nullptr;
  if (!r) return "null";
  const UINT64 at = va - r->va, end = std::min<UINT64>(at + size, r->size);
  std::string text;
  if (r->upload && end - at <= most_kept) {
    thread_local std::vector<BYTE> now[3];  // `out` points into it, and a call has three buffers
    auto& b = now[*how == 'i' ? 1 : *how == 'e' ? 2 : 0];
    b.resize(end - at);
    if (read(r, at, end - at, b.data())) {
      out = {b.data(), b.size()};
      add(text, "{\"buffer\":\"%s\",\"at\":0,\"size\":%u,\"%s\":%u,\"resource\":%llu}", keep(b.data(), b.size()).c_str(), UINT(end - at), how, stride, (unsigned long long)r->serial);
      return text;
    }
  }
  auto* c = content(r);
  if (!c || c->from > at || c->to < end) {
    ++g.unknown;
    add(text, "{\"buffer\":\"unknown\",\"known\":%d,\"size\":%u,\"%s\":%u,\"resource\":%llu}", c ? 1 : 0, UINT(end - at), how, stride, (unsigned long long)r->serial);
    return text;
  }
  if (c->id.empty()) c->id = keep(c->bytes.data(), c->bytes.size());
  else if (!g.blobs.contains(c->id)) keep(c->bytes.data(), c->bytes.size());
  out = {c->bytes.data() + at, size_t(end - at)};
  add(text, "{\"buffer\":\"%s\",\"at\":%llu,\"size\":%u,\"%s\":%u,\"resource\":%llu}", c->id.c_str(), (unsigned long long)at, UINT(end - at), how, stride, (unsigned long long)r->serial);
  return text;
}
struct Draw {
  UINT indices, instances, first;
  INT base;
  UINT instance;
};
// The numbers of the elements that each draw uses, in rising order.
std::vector<std::vector<int>> elements(const Call& c, const std::vector<Draw>& draws, std::pair<const BYTE*, size_t> v, std::pair<const BYTE*, size_t> x, std::pair<const BYTE*, size_t> each) {
  std::vector<std::vector<int>> all(draws.size());
  const auto& p = *c.pipeline;
  if (p.element == ~0u || (!p.element_each && !c.vertices.StrideInBytes)) return all;
  const UINT stride = p.element_each ? c.instances.StrideInBytes : c.vertices.StrideInBytes, wide = c.indices.Format == DXGI_FORMAT_R16_UINT ? 2 : 4;
  const auto& from = p.element_each ? each : v;
  for (size_t k = 0; k < draws.size(); ++k) {
    const auto& d = draws[k];
    auto& own = all[k];
    const auto add = [&](INT64 number) {
      const INT64 place = number * stride + p.element;
      UINT n = 0;
      if (place < 0 || UINT64(place) + 4 > from.second) return;
      memcpy(&n, from.first + place, 4);
      if (n < most_elements && (own.empty() || own.back() != int(n))) own.push_back(int(n));
    };
    if (p.element_each)
      for (UINT i = 0; d.indices && i < std::min(d.instances, most_elements); ++i) add(INT64(d.instance) + (p.element_rate ? i / p.element_rate : 0));
    else
      for (UINT i = 0; i < d.indices && (UINT64(d.first) + i + 1) * wide <= x.second; ++i) {
        UINT at = 0;
        memcpy(&at, x.first + (UINT64(d.first) + i) * wide, wide);
        add(INT64(at) + d.base);
      }
    std::sort(own.begin(), own.end()), own.erase(std::unique(own.begin(), own.end()), own.end());
  }
  return all;
}
void write(std::string& to, const Call& c) {
  UINT block[37]{};
  Constants b;
  if (c.heap && c.at < c.heap->constants.size()) b = c.heap->constants[c.at];
  else if (!c.heap) b = {c.at, sizeof(block)};
  auto* memory = b.va && !b.view ? res_at(b.va) : nullptr;
  const bool known = memory && read(memory, b.va - memory->va, sizeof(block), block);
  add(to, "{\"shaders\":\"%s\",", c.pipeline->shaders.c_str());
  to += "\"layout\":" + (c.pipeline->layout.empty() ? "[]" : c.pipeline->layout);
  to += ",\"block\":";
  if (known) {
    float as[37];
    memcpy(as, block, sizeof(as));
    numbers(to, as, 37), to += ",\"bits\":\"";
    for (const UINT x : block) add(to, "%08x", x);
    to += '"';
  } else to += "\"unknown\"", ++g.unknown;
  add(to, ",\"target\":[%u,%u,%u,%llu]", c.target ? UINT(c.target->desc.Width) : 0, c.target ? c.target->desc.Height : 0, UINT(c.format), c.target ? (unsigned long long)c.target->serial : 0);
  const float view[6] = {c.viewport.TopLeftX, c.viewport.TopLeftY, c.viewport.Width, c.viewport.Height, c.viewport.MinDepth, c.viewport.MaxDepth};
  to += ",\"viewport\":", numbers(to, view, 6);
  add(to, ",\"scissor\":[%ld,%ld,%ld,%ld]", c.scissor.left, c.scissor.top, c.scissor.right, c.scissor.bottom);

  UINT n = std::min(c.draws, most_draws);
  if (UINT counted = 0; c.count && read(c.count, c.count_at, 4, &counted)) n = std::min(n, counted);
  else if (c.count) to += ",\"count\":\"unknown\"";
  std::vector<Draw> draws(n);
  if (!c.args) draws[0] = {c.direct[0], c.direct[1], c.direct[2], INT(c.direct[3]), c.direct[4]};
  else if (!read(c.args, c.args_at, n * sizeof(Draw), draws.data())) draws.clear(), ++g.unknown;
  to += ",\"draws\":[";
  for (size_t i = 0; i < draws.size(); ++i) add(to, "%s[%u,%u,%u,%d,%u]", i ? "," : "", draws[i].indices, draws[i].instances, draws[i].first, draws[i].base, draws[i].instance);
  std::pair<const BYTE*, size_t> vertices{}, indices{}, each{};
  to += "],\"vertices\":" + buffer(c.vertices.BufferLocation, c.vertices.SizeInBytes, c.vertices.StrideInBytes, "stride", vertices);
  to += ",\"indices\":" + buffer(c.indices.BufferLocation, c.indices.SizeInBytes, UINT(c.indices.Format), "index_format", indices);
  if (c.pipeline->element_each) to += ",\"instances\":" + buffer(c.instances.BufferLocation, c.instances.SizeInBytes, c.instances.StrideInBytes, "each", each);

  // The list of elements: five rows for each from row 8.y of the block, and for each of its masks from 8.x (none: -1). All numbers are whole ones in there.
  const auto used = elements(c, draws, vertices, indices, each);
  int most = -1;
  to += ",\"elements\":[";
  for (size_t i = 0; i < used.size(); ++i) {
    to += i ? ",[" : "[";
    for (size_t k = 0; k < used[i].size(); ++k) add(to, k ? ",%d" : "%d", used[i][k]), most = std::max(most, used[i][k]);
    to += ']';
  }
  to += ']';
  const int masks_at = known ? int(block[32]) : -1, elements_at = known ? int(block[33]) : -1;
  const View* list = c.list_heap && c.list_at < c.list_heap->constants.size() && c.list_heap->constants[c.list_at].view ? reinterpret_cast<const View*>(c.list_heap->constants[c.list_at].va) : nullptr;
  add(to, ",\"highest\":%d,\"list\":", most);
  std::vector<int> textures;
  const auto rows = [&](int first, int count) -> std::vector<int> {
    std::vector<int> v(size_t(count) * element * 4);
    const auto& s = list->s;
    if (first < 0 || s.ViewDimension != D3D12_SRV_DIMENSION_BUFFER || UINT64(first) + UINT64(count) * element > s.Buffer.NumElements) return {};
    if (!read(list->res, (s.Buffer.FirstElement + UINT(first)) * row, v.size() * 4, v.data())) return {};
    return v;
  };
  if (list && list->described && list->res && most >= 0 && (list->s.Buffer.StructureByteStride == row || !list->s.Buffer.StructureByteStride)) {
    if (const auto v = rows(elements_at, most + 1); !v.empty()) {
      add(to, "{\"buffer\":\"%s\",\"first\":%d,\"elements\":%d", keep(reinterpret_cast<const BYTE*>(v.data()), v.size() * 4).c_str(), elements_at, most + 1);
      int mask = -1;
      for (int i = 0; i <= most; ++i) {
        const int* e = v.data() + size_t(i) * element * 4;
        textures.push_back(e[0]), textures.push_back(e[1]);
        for (int k = 0; k < 8; ++k) {
          const int number = UINT(e[4 + k / 4]) >> k % 4 * 8 & 255;
          if (number == 255) break;
          mask = std::max(mask, number);
        }
      }
      if (const auto m = masks_at >= 0 && mask >= 0 ? rows(masks_at, mask + 1) : std::vector<int>{}; !m.empty()) {
        add(to, ",\"masks\":\"%s\",\"masks_first\":%d,\"mask_count\":%d", keep(reinterpret_cast<const BYTE*>(m.data()), m.size() * 4).c_str(), masks_at, mask + 1);
        for (int i = 0; i <= mask; ++i) textures.push_back(m[size_t(i) * element * 4 + 16]);
      }
      to += '}';
    } else to += "\"unknown\"", ++g.unknown;
  } else to += most < 0 ? "null" : (++g.unknown, "\"unknown\"");

  std::sort(textures.begin(), textures.end());
  textures.erase(std::unique(textures.begin(), textures.end()), textures.end());
  to += ",\"textures\":{";  // number in the shader's table: resource, width, height, format, mips
  bool more = false;
  for (const int t : textures) {
    if (t < 0 || !c.textures_heap || c.textures_at + UINT(t) >= c.textures_heap->constants.size()) continue;
    const auto& d = c.textures_heap->constants[c.textures_at + UINT(t)];
    const auto* v = d.view ? reinterpret_cast<const View*>(d.va) : nullptr;
    if (!v || !v->res) continue;
    const auto& r = *v->res;
    add(to, "%s\"%d\":[%llu,%u,%u,%u,%u]", more ? "," : "", t, (unsigned long long)r.serial, UINT(r.desc.Width), r.desc.Height, UINT(v->described && v->s.Format ? v->s.Format : r.desc.Format), r.desc.MipLevels);
    more = true;
  }
  to += "}}";
}
void finish() {
  const auto folder = aco::out_dir() + L"\\interface-" + std::to_wstring(g.name);
  // On a thread of its own: some hundred files would hold up the game's.
  std::thread([folder, name = g.name, calls = g.calls, unknown = g.unknown, frames = std::move(g.frames), blobs = std::move(g.blobs)] {
    const auto buffers = folder + L"\\buffers";
    CreateDirectoryW(folder.c_str(), nullptr), CreateDirectoryW(buffers.c_str(), nullptr);
    size_t bytes = 0, failed = 0;
    const auto put = [&](const std::wstring& path, const void* p, size_t n) {
      FILE* f = _wfopen(path.c_str(), L"wb");
      const bool done = f && fwrite(p, 1, n, f) == n;
      if (f && fclose(f) == 0 && done) bytes += n;
      else ++failed;
    };
    for (const auto& [id, data] : blobs) put(buffers + L"\\" + std::wstring(id.begin(), id.end()) + L".bin", data.data(), data.size());
    std::string text;
    for (const auto& x : frames) {
      add(text, "{\"frame\":%u,\"ms\":%.3f,\"size\":[%u,%u],\"distance\":%.6g,\"convergence\":%.6g,", x.number, x.ms, x.size[0], x.size[1], x.distance, x.convergence);
      text += x.main.empty() ? "\"main\":null" : x.main;
      text += ",\"calls\":[" + x.calls + "]}\n";
    }
    put(folder + L"\\frames.jsonl", text.data(), text.size());  // last: where it is, all else is
    ACO_LOG("eyes: the interface is written down: %zu frames, %u calls, %zu contents, %.1f MB in interface-%u; %u times something was unknown, %zu files failed", frames.size(), calls, blobs.size(),
            double(bytes) / 1e6, name, unknown, failed);
  }).detach();
  g.frames = {}, g.blobs = {}, g.now = {}, g.bytes = 0;
}
}  // namespace

void start(bool on) {
  g_keep = on;
  if (on) ACO_LOG("eyes: what is copied into buffers for vertices is kept, to write the interface down");
}
bool keeps() { return g_keep.load(std::memory_order_relaxed); }
bool records() { return g_left.load(std::memory_order_relaxed) != 0; }
void ask(unsigned name, unsigned frames) {
  if (!keeps()) return ACO_LOG("eyes: the interface isn't written down: that needs interface_keep=1 from the start");
  std::lock_guard guard(g_lock);
  if (g_left) return ACO_LOG("eyes: the interface is being written down already");
  g.name = name, g.calls = g.unknown = 0, g.now = {}, g.bytes = 0;
  g_left = std::clamp(frames, 1u, 2000u) + 1;  // the frame that is under way isn't whole
  ACO_LOG("eyes: the interface is written down for %u frames from the next one on", g_left - 1);
}
void copied(std::vector<Item>& items, ID3D12Resource* to, UINT64 at, ID3D12Resource* from, UINT64 first, UINT64 bytes) {
  const auto* d = res_of(to);
  if (bytes == ~0ull && d) bytes = d->size;
  if (!d || d->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !(d->desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) || d->size > most_kept) return;
  items.push_back({const_cast<Res*>(d), at, res_of(from), first, bytes, nullptr});
}
void called(std::vector<Item>& items, const Bound& bound, const Pipeline* pipeline, const Root* root, const std::vector<UINT64>& tables, ID3D12Resource* args, UINT64 args_at, UINT draws, ID3D12Resource* count,
            UINT64 count_at, const UINT* direct) {
  auto c = std::make_shared<Call>();
  static_cast<Bound&>(*c) = bound;
  c->pipeline = pipeline, c->draws = draws;
  if (args) c->args = res_of(args), c->args_at = args_at;
  if (count) c->count = res_of(count), c->count_at = count_at;
  if (direct) std::copy_n(direct, 5, c->direct);
  for (size_t i = 0; root && i < tables.size() && i < root->params.size(); ++i) {
    const auto& p = root->params[i];
    if (!tables[i]) continue;
    if (p.type == D3D12_ROOT_PARAMETER_TYPE_CBV && !p.base && p.space == 3) c->at = tables[i];
    if (p.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
    auto* h = heap_at_gpu(tables[i]);
    if (!h) continue;
    const UINT64 first = (tables[i] - h->gpu) / h->step;
    for (const auto& r : p.constants)
      if (!r.base && r.space == 3) c->heap = h, c->at = first + r.offset;
    for (const auto& r : p.reads) {
      if (!r.base && r.space == 3) c->list_heap = h, c->list_at = first + r.offset;
      if (!r.base && r.space == 30) c->textures_heap = h, c->textures_at = first + r.offset;
    }
  }
  items.push_back({nullptr, 0, nullptr, 0, 0, std::move(c)});
}
void submitted(const std::vector<Item>& items) {  // in the order in which they were recorded
  if (items.empty()) return;
  _mm_mfence();
  std::lock_guard guard(g_lock);
  for (const auto& i : items) {
    if (i.call) {
      if (g_left && g.now.number) g.now.calls += g.now.calls.empty() ? "" : ",", write(g.now.calls, *i.call), ++g.calls;
      continue;
    }
    if (i.to->gone || i.at > i.to->size || i.bytes > i.to->size - i.at) continue;
    auto& c = g.contents[i.to];
    c.bytes.resize(i.to->size), c.id.clear();
    if (!read(i.from, i.first, i.bytes, c.bytes.data() + i.at)) {
      g.contents.erase(i.to);  // from somewhere else: what it holds isn't known any more
      continue;
    }
    if (c.from == ~0ull || i.at > c.to || i.at + i.bytes < c.from) c.from = i.at, c.to = i.at + i.bytes;
    else c.from = std::min(c.from, i.at), c.to = std::max(c.to, i.at + i.bytes);
  }
}
void camera(const float* block, UINT count) {  // the main camera's block, as the left eye has it
  std::string text;
  add(text, "\"main_frame\":%u,\"main\":", unsigned(g_frame));
  numbers(text, block, std::min(count, 66 * 4u));
  std::lock_guard guard(g_lock);
  g.main = std::move(text);
}
void frame(UINT width, UINT height) {  // at a present: g_frame has just been counted up
  if (!keeps()) return;
  const float distance = moving().distance, screen = convergence();  // before the lock: these wait for a submission, and a submission waits for this lock in camera()
  std::lock_guard guard(g_lock);
  if (g_frame % 256 == 0) std::erase_if(g.contents, [](const auto& x) { return x.first->gone.load(); });
  if (!g_left) return;
  if (g.now.number) g.now.main = g.main, g.frames.push_back(std::move(g.now));
  g.now = {}, g.now.number = g_frame, g.now.ms = ms(), g.now.size[0] = width, g.now.size[1] = height;
  g.now.distance = distance, g.now.convergence = screen;
  if (g.bytes > most_written && g_left > 1) ACO_LOG("eyes: the interface is written down for %zu frames only: that is a gigabyte", g.frames.size()), g_left = 1;
  if (!--g_left) finish();
}
}  // namespace anvil12::eyes::interface_
namespace anvil12::eyes {
bool written_by_cpu(Res* r, UINT64 at, UINT64 n, void* to) { return interface_::read(r, at, n, to); }
}  // namespace anvil12::eyes

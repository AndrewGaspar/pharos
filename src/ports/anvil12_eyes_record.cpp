// One frame on request ([eyes] record=, any new number): the G-buffer's motion texture of both eyes, compared and saved as it is, and the
// constants that its draws read, as each eye gets them. The motion texture is the second of the five targets that Resynced's G-buffer has
// (captured: formats 28,28,29,28,26). It is copied each time drawing into it ends; of the copies the last one that the frame submits counts.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "core/kept.h"
#include "core/log.h"
#include "ports/anvil12_eyes_hook.h"

namespace anvil12::eyes::record {
namespace {
using D = ID3D12Device;
using L = ID3D12GraphicsCommandList;
using Q = ID3D12CommandQueue;
constexpr DXGI_FORMAT targets[5] = {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R11G11B10_FLOAT};
constexpr size_t most_copies = 24, most_blocks = 96;  // blocks: those that a `look` rule names come on top, as many again. r35 and r36 lost the one they were made for

struct Copy {
  ComPtr<ID3D12Resource> memory;
  const BYTE* mapped{};
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT at{};
  UINT64 size{};
  unsigned frame{}, order{};  // when it was submitted; 0: not yet
};
struct Block {
  UINT64 va;
  std::string text;
};
enum class Phase { idle, recording, waiting };
std::atomic<Phase> g_phase{};
std::atomic<Res*> g_motion{};
std::mutex g_lock;  // everything below
auto& g_copies = aco::kept<std::vector<Copy>>();
auto& g_never_sent = aco::kept<std::vector<Copy>>();  // their lists may still come: this memory stays
Q* g_queue{};       // that the copies were submitted to
bool g_signalled{};
auto& g_fence = aco::kept<ComPtr<ID3D12Fence>>();
struct Mark {
  Q* queue;
  UINT64 value;
};
UINT64 g_value{};
unsigned g_from{}, g_order{};
Moves g_moves;  // of the frame
std::vector<Block> g_blocks;
size_t g_of[2]{};  // of these: the G-buffer's, and those that a `look` rule names
bool g_more{};

struct Vector {
  float x, y;
};
// As UpscalerPreprocessMotion reads it (static): 12 bits for each direction, finer near 0. In parts of the picture.
Vector decoded(const BYTE* p) {
  const float r = p[0] / 255.f, g = p[1] / 255.f, b = p[2] / 255.f, whole = std::floor(g * 15.9375f);
  const auto wide = [](float v) {
    const float x = std::clamp(v / 2047.5f - 1, -1.f, 1.f);
    return std::copysign(.2f * x * x * x * x, x);
  };
  return {wide(r * 4080 + whole), wide((g * 15.9375f - whole) * 4096 + b * 255)};
}
void look(const Copy& c) {
  const auto& f = c.at.Footprint;
  struct Seen {
    UINT n{}, x{}, y{};
    double most{};
    void add(double v, UINT at_x, UINT at_y) {
      if (v > .05) ++n;
      if (v > most) most = v, x = at_x, y = at_y;
    }
  } apart, still[2];
  UINT left = f.Width, top = f.Height, right = 0, bottom = 0, only_right = 0;
  const auto at = [&](int eye, UINT x, UINT y) {
    const auto v = decoded(c.mapped + eye * c.size + UINT64(y) * f.RowPitch + x * 4);
    return Vector{v.x * float(f.Width), v.y * float(f.Height)};
  };
  for (UINT y = 0; y < f.Height; ++y)
    for (UINT x = 0; x < f.Width; ++x) {
      const Vector v[2] = {at(0, x, y), at(1, x, y)};
      for (int eye = 0; eye < 2; ++eye) still[eye].add(std::hypot(v[eye].x, v[eye].y), x, y);
      only_right += std::hypot(v[0].x, v[0].y) < .05 && std::hypot(v[1].x, v[1].y) >= .05;
      const auto before = apart.n;
      apart.add(std::hypot(v[1].x - v[0].x, v[1].y - v[0].y), x, y);
      if (apart.n != before) left = std::min(left, x), right = std::max(right, x), top = std::min(top, y), bottom = std::max(bottom, y);
    }
  const UINT all = f.Width * f.Height;
  if (apart.n) {
    const auto a = at(0, apart.x, apart.y), b = at(1, apart.x, apart.y);
    ACO_LOG("eyes: motion in frame %u: %u of %u pixels differ between the eyes by more than 0.05 pixels, within %u,%u to %u,%u; most at %u,%u by %.2f: left (%.2f, %.2f), right (%.2f, %.2f)",
            c.frame, apart.n, all, left, top, right, bottom, apart.x, apart.y, apart.most, a.x, a.y, b.x, b.y);
  } else {
    ACO_LOG("eyes: motion in frame %u: the same in both eyes, %u pixels", c.frame, all);
  }
  ACO_LOG("eyes: motion that isn't 0: left %u pixels, at most %.2f at %u,%u; right %u pixels, at most %.2f at %u,%u. Pixels that nothing was drawn on hold leftovers", still[0].n, still[0].most,
          still[0].x, still[0].y, still[1].n, still[1].most, still[1].x, still[1].y);
  // The left eye is the measure: with the camera at rest, what stands still in it has to stand still in the right one too.
  ACO_LOG("eyes: still in the left eye, moving in the right: %u pixels, at %.4f m, groups %s", only_right, g_moves.distance, rows::names(g_moves.groups).c_str());
  for (int eye = 0; eye < 2; ++eye) {
    wchar_t name[96];
    swprintf(name, 96, L"\\eyes-%u-motion-%ls-%ux%u.rgba", c.frame, eye ? L"right" : L"left", f.Width, f.Height);
    if (FILE* out = _wfopen((aco::out_dir() + name).c_str(), L"wb")) {
      for (UINT y = 0; y < f.Height; ++y) fwrite(c.mapped + eye * c.size + UINT64(y) * f.RowPitch, 4, f.Width, out);
      fclose(out);
    }
  }
}
void write_blocks() {
  wchar_t name[64];
  swprintf(name, 64, L"\\eyes-%u-blocks.txt", g_from);
  if (g_blocks.empty()) return ACO_LOG("eyes: no block of constants was recorded");
  if (FILE* out = _wfopen((aco::out_dir() + name).c_str(), L"wb")) {
    for (const auto& b : g_blocks) fwrite(b.text.data(), 1, b.text.size(), out);
    fclose(out);
    ACO_LOG("eyes: %zu blocks of constants written to eyes-%u-blocks.txt%s", g_blocks.size(), g_from, g_more ? ": there were more" : "");
  }
}
void finish() {
  const Copy* last{};
  UINT of_frame = 0;
  for (const auto& c : g_copies)
    if (c.order && c.frame == g_from) ++of_frame, last = !last || c.order > last->order ? &c : last;
  if (last) ACO_LOG("eyes: the motion texture was copied %u times in frame %u; the last one counts", of_frame, g_from), look(*last);
  else ACO_LOG("eyes: no motion texture in frame %u: %s", g_from, g_motion ? "nothing was drawn into it" : "no draw had the five targets of the G-buffer");
  write_blocks();
  for (auto& c : g_copies)
    if (!c.order) g_never_sent.push_back(std::move(c));
  g_copies.clear(), g_blocks.clear(), g_of[0] = g_of[1] = 0, g_more = false;
  g_phase = Phase::idle;
}
}  // namespace

bool wanted() { return g_phase.load(std::memory_order_relaxed) == Phase::recording; }
// Lists for a frame can be recorded before the one before it is presented: recording starts a frame early.
bool blocks_now() { return wanted() && g_frame == g_from; }
void ask() {
  std::lock_guard guard(g_lock);
  if (g_phase != Phase::idle) return ACO_LOG("eyes: a frame is being recorded already");
  g_from = g_frame + 1, g_order = 0, g_queue = nullptr, g_signalled = false;
  g_phase = Phase::recording;
}
void frame(Q* queue) {
  if (g_phase.load(std::memory_order_relaxed) == Phase::idle) return;
  std::lock_guard guard(g_lock);
  if (g_phase == Phase::recording) {
    if (g_frame == g_from) {  // it begins now, and what it moves by stays the same until its end
      g_moves = moving();
      ACO_LOG("eyes: frame %u is recorded: %.4f m, groups %s", g_from, g_moves.distance, rows::names(g_moves.groups).c_str());
    }
    if (g_frame <= g_from) return;  // g_frame has just been counted up: that frame's work is submitted
    g_phase = Phase::waiting;
    if (!g_fence && FAILED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence)))) return;
  }
  // Some frames later, so that the lists with a copy have all been submitted; then once the GPU is done with them.
  if (g_frame < g_from + 8 || !g_fence) return;
  if (auto* q = g_queue ? g_queue : queue; q && !g_signalled) g_signalled = SUCCEEDED(q->Signal(g_fence.Get(), ++g_value));
  if (const UINT64 now = g_fence->GetCompletedValue(); g_signalled && now >= g_value && now != ~0ull) finish();
}
bool gbuffer(UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* handles) {
  if (n != std::size(targets)) return false;
  Res* second{};
  for (UINT i = 0; i < n; ++i) {
    const auto* v = view_at(handles[i]);
    if (!v || !v->res || (v->described && v->r.Format ? v->r.Format : v->res->desc.Format) != targets[i]) return false;
    if (i == 1) second = v->res;
  }
  if (g_motion.load(std::memory_order_relaxed) != second) g_motion = second;
  return true;
}
void before(L* left, L* right, UINT n, const D3D12_RESOURCE_BARRIER* b, std::vector<UINT>& copies) {
  auto* r = g_motion.load();
  if (!r || r->gone || !r->written) return;
  const auto ends = [&](const D3D12_RESOURCE_BARRIER& x) {
    return x.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && x.Transition.pResource == r->left && x.Transition.StateBefore == D3D12_RESOURCE_STATE_RENDER_TARGET &&
           !(x.Flags & D3D12_RESOURCE_BARRIER_FLAG_END_ONLY);
  };
  if (std::none_of(b, b + n, ends)) return;
  std::lock_guard guard(g_lock);
  if (g_phase != Phase::recording) return;
  if (g_copies.size() == most_copies) return EYES_NOTE("drawing into the motion texture ends too often: not every copy is made");
  Copy c;
  g_device->GetCopyableFootprints(&r->desc, 0, 1, 0, &c.at, nullptr, nullptr, &c.size);
  c.size = (c.size + 511) & ~511ull;
  const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_READBACK};
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, d.Width = c.size * 2, d.Height = d.DepthOrArraySize = d.MipLevels = 1;
  d.SampleDesc.Count = 1, d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  void* p{};
  if (FAILED(real<&D::CreateCommittedResource>(g_device.Get(), &where, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&c.memory))) ||
      FAILED(c.memory->Map(0, nullptr, &p)))
    return EYES_NOTE("no memory for a copy of the motion texture");
  c.mapped = static_cast<const BYTE*>(p);
  for (int eye = 0; eye < 2; ++eye) {
    auto* list = eye ? right : left;
    auto* from = eye ? r->right.Get() : r->left;
    D3D12_RESOURCE_BARRIER x{};
    x.Transition = {from, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
    real<&L::ResourceBarrier>(list, 1u, &x);
    const D3D12_TEXTURE_COPY_LOCATION source{from, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION to{c.memory.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    to.PlacedFootprint = c.at, to.PlacedFootprint.Offset = eye * c.size;
    real<&L::CopyTextureRegion>(list, &to, 0u, 0u, 0u, &source, nullptr);
    std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
    real<&L::ResourceBarrier>(list, 1u, &x);
  }
  copies.push_back(UINT(g_copies.size()));
  g_copies.push_back(std::move(c));
}
void sent(Q* queue, const std::vector<UINT>& copies) {
  std::lock_guard guard(g_lock);
  if (g_phase == Phase::idle) return;
  g_queue = queue, g_signalled = false;
  for (const UINT i : copies)
    if (i < g_copies.size()) g_copies[i].frame = g_frame, g_copies[i].order = ++g_order;
}
void block(UINT64 va, const char* what, const Pipeline* pipeline, UINT space, const float* left, const float* right, UINT bytes) {
  std::lock_guard guard(g_lock);
  if (std::any_of(g_blocks.begin(), g_blocks.end(), [&](const Block& b) { return b.va == va; })) return;
  auto& n = g_of[!strcmp(what, "look")];
  if (n == (g_set.fault == Settings::few ? 1 : most_blocks)) return void(g_more = true);
  ++n;
  char line[256];
  snprintf(line, sizeof(line), "block %llx b0/space%u %u bytes, %s, first read by %s\n", (unsigned long long)va, space, bytes, what, pipeline ? pipeline->shaders.c_str() : "?");
  Block b{va, line};
  for (UINT row = 0; row < bytes / 16; ++row) {
    float x[2][4];
    memcpy(x[0], left + row * 4, 16), memcpy(x[1], right + row * 4, 16);
    const UINT* bits = reinterpret_cast<const UINT*>(x[0]);
    snprintf(line, sizeof(line), "%4u  %.9g %.9g %.9g %.9g  %08x %08x %08x %08x", row, x[0][0], x[0][1], x[0][2], x[0][3], bits[0], bits[1], bits[2], bits[3]);
    b.text += line;
    if (memcmp(x[0], x[1], 16)) snprintf(line, sizeof(line), "  right: %.9g %.9g %.9g %.9g", x[1][0], x[1][1], x[1][2], x[1][3]), b.text += line;
    b.text += "\n";
  }
  g_blocks.push_back(std::move(b));
}
}  // namespace anvil12::eyes::record

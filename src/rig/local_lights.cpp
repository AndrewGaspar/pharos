#include "rig/local_lights.h"

#include <d3d11_1.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#include "core/shaders.h"
#include "dlss/kernels.h"
#include "rig/capture.h"
#include "rig/local_lights_cs.h"

namespace aco::rig::local_lights {
using Microsoft::WRL::ComPtr;
using Buffer = ComPtr<ID3D11Buffer>;
using Srv = ComPtr<ID3D11ShaderResourceView>;
using Uav = ComPtr<ID3D11UnorderedAccessView>;
std::atomic<bool> requested{false};
bool read_selection(FILE* f, unsigned views, Selection& out) {
  char ver[48]{}, mode[16]{}, ordinal[12]{}, trailing{};
  const int n = fscanf(f, "%47s %15s %11s %c", ver, mode, ordinal, &trailing);
  if (ferror(f) || strcmp(ver, "PHAROS_LOCAL_LIGHTS_1")) return false;
  Selection sel{true, std::nullopt};
  if (n != 1) {
    if (n != 3 || strcmp(mode, "views")) return false;
    unsigned value{};
    const char* end = ordinal + strlen(ordinal);
    auto [next, err] = std::from_chars(ordinal, end, value);
    if (err != std::errc{} || next != end || value >= views) return false;
    sel.view = value;
  }
  out = sel;
  return true;
}
Pass pass(uint64_t hash) {
  switch (hash) {
    case 0xdb32bfef736a3a64ULL:
      return Pass::Slices;
    case 0xc22a912e5a2cd603ULL:
      return Pass::Coarse;
    case 0x31d87bf6cdc86811ULL:
      return Pass::Compact;
    case 0x079206897e92653bULL:
      return Pass::Fine;
    case 0x8426d95568fad918ULL:
      return Pass::Classify;
    default:
      return Pass::None;
  }
}
namespace {
using Groups = std::array<UINT, 3>;
constexpr DXGI_FORMAT formats[] = {DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R16G16_UINT,
                                   DXGI_FORMAT_R16_UINT, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT};
constexpr Pass stages[] = {Pass::Slices, Pass::Coarse, Pass::Compact, Pass::Fine};
constexpr UINT source_sizes[] = {64, 32, 32, 65536};
struct Source {
  Buffer common, partition, lights;
  std::array<Buffer, 3> writes;
  std::array<Buffer, 2> reads;
  Groups groups{};
};
struct Native {
  unsigned count = 0;
  std::array<Source, 4> stages{};
  // Slice masks, coarse masks, high-table, light indices, compact counter, fine masks.
  std::array<Buffer, 6> buffers() const {
    return {stages[0].writes[0], stages[1].writes[0], stages[2].writes[0],
            stages[2].writes[1], stages[2].writes[2], stages[3].writes[0]};
  }
};
struct Consumer {
  std::array<Buffer, 4> srv{};
  Buffer snapshot;
};
struct Transform {
  float axes[3][4]{}, rows[3][4]{};
  float ratio[4]{};
  UINT dispatch[4]{}, limits[4]{}, fine_yz[2]{}, world_words{}, pad{};
};
struct Resources {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11ComputeShader> shader;
  ComPtr<ID3D11CommandList> project;
  std::array<Buffer, 4> inputs{}, outputs{}, constants{};
  std::array<Uav, 4> uavs{};
  Buffer transform, world;
  Srv world_srv;
  std::array<Buffer, 6> backups{};
};
struct State {
  std::mutex mutex, source_lock;
  std::atomic<bool> capturing{false};
  std::shared_ptr<Consumer> consumer;
  // Only ordinary or replayed dispatches on this device's immediate context touch the following fields.
  Native ordinary, frame;
  Resources gpu;
  ComPtr<ID3D11DeviceContext> imm;
  LightingCamera gameplay{};
  bool saved = false, active = false, failed = false;
  unsigned next = 0;
};
std::atomic<std::shared_ptr<State>> session;
thread_local std::shared_ptr<State> frame;
D3D11_BUFFER_DESC describe(ID3D11Buffer* b) {
  D3D11_BUFFER_DESC d{};
  if (b) b->GetDesc(&d);
  return d;
}
Buffer make(ID3D11Device* dev, UINT bytes, UINT bind, const void* initial = nullptr) {
  D3D11_BUFFER_DESC d{};
  d.ByteWidth = bytes;
  d.BindFlags = bind;
  D3D11_SUBRESOURCE_DATA data{};
  data.pSysMem = initial;
  Buffer b;
  if (FAILED(dev->CreateBuffer(&d, initial ? &data : nullptr, &b))) return {};
  return b;
}
bool ensure(Buffer& buffer, ID3D11Device* dev, UINT bytes, UINT bind = 0) {
  if (buffer && describe(buffer.Get()).ByteWidth == bytes) return true;
  buffer = make(dev, bytes, bind);
  return bool(buffer);
}
Buffer underlying(ID3D11View* view) {
  ComPtr<ID3D11Resource> r;
  Buffer b;
  if (view) {
    view->GetResource(&r);
    if (r) r.As(&b);
  }
  return b;
}
UINT stride(DXGI_FORMAT f) {
  return f == DXGI_FORMAT_R16_UINT ? 2 : 4;
}
Buffer input(ID3D11DeviceContext* c, UINT slot, DXGI_FORMAT format) {
  Srv v;
  c->CSGetShaderResources(slot, 1, &v);
  if (!v) return {};
  D3D11_SHADER_RESOURCE_VIEW_DESC d{};
  v->GetDesc(&d);
  if (d.Format != format ||
      (d.ViewDimension != D3D11_SRV_DIMENSION_BUFFER &&
       (d.ViewDimension != D3D11_SRV_DIMENSION_BUFFEREX || d.BufferEx.Flags)) ||
      d.Buffer.FirstElement || !d.Buffer.NumElements)
    return {};
  auto b = underlying(v.Get());
  auto bd = describe(b.Get());
  return b && !bd.MiscFlags && uint64_t(d.Buffer.NumElements) * stride(format) == bd.ByteWidth ? b : Buffer{};
}
Buffer output(ID3D11DeviceContext* c, UINT slot, DXGI_FORMAT format) {
  Uav v;
  c->CSGetUnorderedAccessViews(slot, 1, &v);
  if (!v) return {};
  D3D11_UNORDERED_ACCESS_VIEW_DESC d{};
  v->GetDesc(&d);
  if (d.ViewDimension != D3D11_UAV_DIMENSION_BUFFER || d.Format != format || d.Buffer.Flags || d.Buffer.FirstElement ||
      !d.Buffer.NumElements)
    return {};
  auto b = underlying(v.Get());
  auto bd = describe(b.Get());
  return b && !bd.MiscFlags && bd.Usage == D3D11_USAGE_DEFAULT &&
                 uint64_t(d.Buffer.NumElements) * stride(format) == bd.ByteWidth
             ? b
             : Buffer{};
}
Buffer constant(ID3D11DeviceContext1* c, UINT slot, UINT bytes) {
  Buffer b;
  UINT off = 0, n = 0;
  c->CSGetConstantBuffers1(slot, 1, &b, &off, &n);
  const auto d = describe(b.Get());
  return b && d.ByteWidth == bytes && d.BindFlags == D3D11_BIND_CONSTANT_BUFFER && !off && uint64_t(n) * 16 >= bytes
             ? b
             : Buffer{};
}
bool source(ID3D11DeviceContext* c, unsigned i, Groups groups, Source& s) {
  ComPtr<ID3D11DeviceContext1> ext;
  if (FAILED(c->QueryInterface(IID_PPV_ARGS(&ext)))) return false;
  s.groups = groups;
  s.common = constant(ext.Get(), 5, 64);
  if (!s.common || !groups[0] || !groups[1] || !groups[2] || (i != 3 && (groups[1] != 1 || groups[2] != 1)))
    return false;
  if (i != 2) {
    s.partition = constant(ext.Get(), 7, 32);
    s.lights = constant(ext.Get(), 8, 65536);
    if (!s.partition || !s.lights) return false;
  }
  const unsigned first[] = {0, 1, 2, 5};
  for (unsigned j = 0; j < (i == 2 ? 3u : 1u); ++j) {
    s.writes[j] = output(c, 1 + j, formats[first[i] + j]);
    if (!s.writes[j]) return false;
  }
  if (i) {
    s.reads[0] = input(c, 99, formats[i == 3 ? 2 : i - 1]);
    if (!s.reads[0]) return false;
  }
  if (i == 3) {
    s.reads[1] = input(c, 100, formats[3]);
    if (!s.reads[1]) return false;
  }
  return true;
}
bool linked(const Native& n) {
  const auto& a = n.stages;
  return n.count == 4 && a[1].reads[0] == a[0].writes[0] && a[2].reads[0] == a[1].writes[0] &&
         a[3].reads[0] == a[2].writes[0] && a[3].reads[1] == a[2].writes[1] && a[0].common == a[1].common &&
         a[0].common == a[2].common && a[0].common == a[3].common && a[0].lights == a[1].lights &&
         a[0].lights == a[3].lights && describe(a[2].writes[2].Get()).ByteWidth == 4;
}
void observe_consumer(const std::shared_ptr<State>& state, ID3D11DeviceContext* c) {
  std::array<Buffer, 4> srv = {input(c, 64, formats[2]), input(c, 65, formats[5]), input(c, 66, formats[3]),
                               input(c, 67, DXGI_FORMAT_R32_UINT)};
  if (!srv[0] || !srv[1] || !srv[2] || !srv[3]) return;
  const auto bytes = describe(srv[3].Get()).ByteWidth;
  if (bytes < 8 || bytes > 1u << 20) return;
  std::shared_ptr<Consumer> t;
  {
    std::lock_guard lock(state->mutex);
    t = state->consumer;
  }
  if (!t || t->srv != srv) {
    ComPtr<ID3D11Device> d;
    c->GetDevice(&d);
    auto next = std::make_shared<Consumer>();
    next->srv = srv;
    // A deferred list may be recorded, then discarded. An unsubmitted consumer has no world entries.
    const std::vector<uint32_t> empty(bytes / 4);
    next->snapshot = make(d.Get(), bytes, 0, empty.data());
    if (!next->snapshot) return;
    std::lock_guard lock(state->mutex);
    // A second recording context may already have published the same bindings.
    if (!state->consumer || state->consumer->srv != srv) state->consumer = next;
    t = state->consumer;
  }
  // Record into the same native deferred list as tile classification. The per-frame frozen
  // GPU copy is taken only after the ordinary command stream has completed submission.
  c->CopyResource(t->snapshot.Get(), srv[3].Get());
}
bool prepare_resources(State& s, ID3D11Device* d, UINT world_size) {
  auto& r = s.gpu;
  if (r.device.Get() != d) {
    r = {};
    r.device = d;
  }
  if (!r.shader)
    r.shader.Attach(kernels::compile(d, project_lights, sizeof(project_lights) - 1, "rig_local_lights.hlsl"));
  if (!r.shader) return false;
  if (!r.transform) r.transform = make(d, sizeof(Transform), D3D11_BIND_CONSTANT_BUFFER);
  if (!r.transform) return false;
  for (unsigned i = 0; i < 4; ++i) {
    const UINT bytes = source_sizes[i];
    if (!ensure(r.inputs[i], d, bytes, D3D11_BIND_CONSTANT_BUFFER) ||
        !ensure(r.outputs[i], d, bytes, D3D11_BIND_UNORDERED_ACCESS) ||
        !ensure(r.constants[i], d, bytes, D3D11_BIND_CONSTANT_BUFFER))
      return false;
    if (!r.uavs[i]) {
      D3D11_UNORDERED_ACCESS_VIEW_DESC u{};
      u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
      u.Format = DXGI_FORMAT_R32G32B32A32_UINT;
      u.Buffer.NumElements = bytes / 16;
      if (FAILED(d->CreateUnorderedAccessView(r.outputs[i].Get(), &u, &r.uavs[i]))) return false;
    }
  }
  if (!r.world || describe(r.world.Get()).ByteWidth != world_size) {
    r.project.Reset();
    r.world_srv.Reset();
    r.world = make(d, world_size, D3D11_BIND_SHADER_RESOURCE);
    if (!r.world) return false;
  }
  if (!r.world_srv) {
    D3D11_SHADER_RESOURCE_VIEW_DESC v{};
    v.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    v.Format = DXGI_FORMAT_R32_UINT;
    v.Buffer.NumElements = world_size / 4;
    if (FAILED(d->CreateShaderResourceView(r.world.Get(), &v, &r.world_srv))) return false;
  }
  if (!r.project) {
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(d->CreateDeferredContext(0, &ctx))) return false;
    auto* tr = r.transform.Get();
    ctx->CSSetConstantBuffers(0, 1, &tr);
    ID3D11Buffer* cb[] = {r.inputs[0].Get(), r.inputs[1].Get(), r.inputs[2].Get(), r.inputs[3].Get()};
    ctx->CSSetConstantBuffers(5, 4, cb);
    auto* lights = r.world_srv.Get();
    ctx->CSSetShaderResources(0, 1, &lights);
    ID3D11UnorderedAccessView* write[] = {r.uavs[0].Get(), r.uavs[1].Get(), r.uavs[2].Get(), r.uavs[3].Get()};
    ctx->CSSetUnorderedAccessViews(0, 4, write, nullptr);
    ctx->CSSetShader(r.shader.Get(), nullptr, 0);
    ctx->Dispatch(1, 1, 1);
    ID3D11UnorderedAccessView* none[4]{};
    ctx->CSSetUnorderedAccessViews(0, 4, none, nullptr);
    for (unsigned i = 0; i < 4; ++i) ctx->CopyResource(r.constants[i].Get(), r.outputs[i].Get());
    if (FAILED(ctx->FinishCommandList(FALSE, &r.project))) return false;
  }
  return true;
}
void copy_input(State& s, ID3D11DeviceContext* c, unsigned stage, const Source& pass) {
  ComPtr<ID3D11Device> d;
  c->GetDevice(&d);
  if (s.gpu.device.Get() != d.Get()) {
    s.gpu = {};
    s.gpu.device = d;
  }
  auto capture = [&](unsigned i, ID3D11Buffer* src) {
    if (!ensure(s.gpu.inputs[i], d.Get(), source_sizes[i], D3D11_BIND_CONSTANT_BUFFER)) return false;
    c->CopyResource(s.gpu.inputs[i].Get(), src);
    return true;
  };
  if ((stage == 0 && (!capture(0, pass.common.Get()) || !capture(3, pass.lights.Get()))) ||
      (stage == 1 && !capture(1, pass.partition.Get())) || (stage == 3 && !capture(2, pass.partition.Get())))
    s.ordinary.count = 0;
}
bool transform(const State& s, const View& v, Transform& t) {
  const auto& g = s.gameplay;
  Vec axes[] = {v.pose.q.rotate({1, 0, 0}), v.pose.q.rotate({0, -1, 0}), v.pose.q.rotate({0, 0, 1})};
  Vec game[] = {g.axis[0], g.axis[1], g.axis[2] * -1};
  const float pos[] = {g.position.x, g.position.y, g.position.z};
  if (!v.pose.q.unit() || !std::isfinite(v.pose.p.dot(v.pose.p)) || !std::isfinite(g.position.dot(g.position)))
    return false;
  for (unsigned i = 0; i < 3; ++i) {
    if (std::fabs(game[i].dot(game[i]) - 1) > .003f || !std::isfinite(game[i].dot(game[i])) ||
        std::fabs(game[i].dot(game[(i + 1) % 3])) > .003f)
      return false;
    t.axes[i][0] = game[i].x;
    t.axes[i][1] = game[i].y;
    t.axes[i][2] = game[i].z;
    t.axes[i][3] = pos[i];
    for (unsigned j = 0; j < 3; ++j) t.rows[i][j] = axes[i].dot(game[j]);
    t.rows[i][3] = axes[i].dot(g.position - v.pose.p);
  }
  t.ratio[0] = g.sx / v.sx;
  t.ratio[1] = g.sy / v.sy;
  if (!(t.ratio[0] > .02 && t.ratio[0] < 50 && t.ratio[1] > .02 && t.ratio[1] < 50)) return false;
  for (unsigned i = 0; i < 4; ++i) t.dispatch[i] = s.frame.stages[i].groups[0];
  const auto& fine = s.frame.stages[3].groups;
  t.fine_yz[0] = fine[1];
  t.fine_yz[1] = fine[2];
  t.world_words = describe(s.gpu.world.Get()).ByteWidth / sizeof(uint32_t);
  auto native = s.frame.buffers();
  auto bytes = [&](size_t i) { return describe(native[i].Get()).ByteWidth; };
  t.limits[0] = bytes(0) / 4;
  t.limits[1] = bytes(1) / 4;
  t.limits[2] = bytes(2) / 4;
  // Account conservatively for all active lights entering every coarse tile, including 32-ID packet padding.
  t.limits[3] = std::min(bytes(3) / (32u * 2), bytes(5) / (64u * 4));
  return true;
}
}  // namespace
void set_session(bool enabled) {
  requested.store(false, std::memory_order_release);
  session.store(enabled ? std::make_shared<State>() : nullptr);
  requested.store(enabled, std::memory_order_release);
}
void observe(ID3D11DeviceContext* c, Pass p, UINT x, UINT y, UINT z) {
  if (p == Pass::None || replay_view()) return;
  auto s = session.load();
  if (!s) return;
  if (p == Pass::Classify) {
    observe_consumer(s, c);
    return;
  }
  if (c->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || frame) return;
  std::unique_lock lock(s->source_lock, std::try_to_lock);
  if (!lock.owns_lock() || s->capturing.load()) return;
  auto& n = s->ordinary;
  if (p == Pass::Slices) n = {};
  if (n.count >= 4 || p != stages[n.count]) return;
  Source next;
  if (!source(c, n.count, {x, y, z}, next)) {
    n.count = 0;
    return;
  }
  unsigned i = n.count++;
  n.stages[i] = std::move(next);
  copy_input(*s, c, i, n.stages[i]);
}
Frame::Frame(bool enabled) : enabled_(enabled) {}
bool Frame::begin(ID3D11DeviceContext* ctx) {
  if (!enabled_) return true;
  auto current = session.load();
  if (!current || frame) return false;
  std::unique_lock lock(current->source_lock, std::try_to_lock);
  if (!lock.owns_lock() || current->capturing.exchange(true)) return false;
  frame = std::move(current);
  owner_ = true;
  auto& s = *frame;
  s.imm = ctx;
  s.frame = std::move(s.ordinary);
  s.ordinary = {};
  s.active = false;
  s.saved = false;
  s.failed = false;
  if (!linked(s.frame) || !game_camera(s.gameplay)) return false;
  std::shared_ptr<Consumer> consumer;
  {
    std::lock_guard lock(s.mutex);
    consumer = s.consumer;
  }
  auto buffers = s.frame.buffers();
  if (!consumer || consumer->srv[0] != buffers[2] || consumer->srv[1] != buffers[5] || consumer->srv[2] != buffers[3])
    return false;
  ComPtr<ID3D11Device> device;
  ctx->GetDevice(&device);
  if (s.gpu.device.Get() != device.Get() ||
      !prepare_resources(s, device.Get(), describe(consumer->snapshot.Get()).ByteWidth))
    return false;
  uint64_t bytes = 0;
  for (const auto& res : buffers) bytes += describe(res.Get()).ByteWidth;
  if (bytes > 64u << 20) return false;
  for (unsigned i = 0; i < 6; ++i)
    if (!ensure(s.gpu.backups[i], device.Get(), describe(buffers[i].Get()).ByteWidth)) return false;
  for (unsigned i = 0; i < 6; ++i) ctx->CopyResource(s.gpu.backups[i].Get(), buffers[i].Get());
  ctx->CopyResource(s.gpu.world.Get(), consumer->snapshot.Get());
  s.saved = true;
  return true;
}
Frame::~Frame() {
  if (!owner_) return;
  auto& s = *frame;
  if (s.saved) {
    auto native = s.frame.buffers();
    for (unsigned i = 0; i < 6; ++i) s.imm->CopyResource(native[i].Get(), s.gpu.backups[i].Get());
  }
  s.saved = false;
  s.active = false;
  s.frame = {};
  s.imm.Reset();
  s.capturing.store(false);
  frame.reset();
}
bool Frame::select(const View& v, bool selected) {
  if (!enabled_) return true;
  auto& s = *frame;
  s.active = selected;
  s.next = 0;
  s.failed = false;
  if (!selected) return true;
  Transform t{};
  if (!transform(s, v, t)) return false;
  s.imm->UpdateSubresource(s.gpu.transform.Get(), 0, nullptr, &t, 0, 0);
  // Isolate all helper bindings. The immutable list has one group of 64 threads and
  // four small GPU-to-GPU result copies. The game owns its dispatch and resource order.
  s.imm->ExecuteCommandList(s.gpu.project.Get(), TRUE);
  return true;
}
bool Frame::complete() const {
  return !enabled_ || !frame->active || (!frame->failed && frame->next == 4);
}
bool issue(ID3D11DeviceContext* ctx, Pass p, UINT x, UINT y, UINT z, const std::function<void()>& dispatch) {
  auto s = frame;
  if (!s || !s->active || s->failed || !replay_view() || s->imm.Get() != ctx || s->next >= 4 || p != stages[s->next])
    return false;
  const unsigned i = s->next;
  const auto& expected = s->frame.stages[i];
  Source actual;
  if (!source(ctx, i, {x, y, z}, actual) || actual.groups != expected.groups || actual.common != expected.common ||
      actual.partition != expected.partition || actual.lights != expected.lights || actual.reads != expected.reads ||
      actual.writes != expected.writes) {
    s->failed = true;
    return false;
  }
  ++s->next;
  if (i == 2) {
    dispatch();
    return true;
  }
  auto bind = [&](bool optical) {
    ID3D11Buffer* common = optical ? s->gpu.constants[0].Get() : actual.common.Get();
    ID3D11Buffer* partition = optical ? s->gpu.constants[i == 1 ? 1 : 2].Get() : actual.partition.Get();
    ID3D11Buffer* lights = optical ? s->gpu.constants[3].Get() : actual.lights.Get();
    ctx->CSSetConstantBuffers(5, 1, &common);
    // The depth-slice shader uses only native CB7's Z mapping, which never changes.
    if (i != 0) ctx->CSSetConstantBuffers(7, 1, &partition);
    ctx->CSSetConstantBuffers(8, 1, &lights);
  };
  bind(true);
  dispatch();
  bind(false);
  return true;
}
}  // namespace aco::rig::local_lights

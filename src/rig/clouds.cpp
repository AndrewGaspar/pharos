#include "rig/clouds.h"

#include <d3d11_1.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstring>
#include <mutex>

#include "rig/capture.h"

namespace aco::rig::clouds {
using Microsoft::WRL::ComPtr;

bool read_selection(FILE* stream, unsigned view_count, Selection& out) {
  char version[64]{}, mode[16]{}, index[8]{}, trailing{};
  int n = fscanf(stream, "%63s %15s %7s %c", version, mode, index, &trailing);
  if (ferror(stream) || strcmp(version, "PHAROS_DIRECT_CLOUDS_1")) return false;
  Selection parsed{true, std::nullopt};
  if (n != 1) {
    if (n != 3 || strcmp(mode, "views")) return false;
    unsigned i{};
    const char* end = index + strlen(index);
    auto result = std::from_chars(index, end, i);
    if (result.ec != std::errc() || result.ptr != end || i >= view_count) return false;
    parsed.view = i;
  }
  out = parsed;
  return true;
}

struct Inputs {
  uint64_t session = 0, frame = 0, serial = 0;
  ComPtr<ID3D11Buffer> common;
  UINT first = 0, count = 0;
  std::array<ComPtr<ID3D11Resource>, 4> volumes;
  std::array<D3D11_SHADER_RESOURCE_VIEW_DESC, 4> views{};

  bool matches(const Inputs& other) const {
    if (!session || session != other.session || !common || common.Get() != other.common.Get() || !count ||
        first != other.first || count != other.count)
      return false;
    for (size_t i = 0; i < volumes.size(); ++i) {
      if (!volumes[i] || volumes[i].Get() != other.volumes[i].Get()) return false;
      if (views[i].Format != other.views[i].Format ||
          views[i].Texture3D.MostDetailedMip != other.views[i].Texture3D.MostDetailedMip ||
          views[i].Texture3D.MipLevels != other.views[i].Texture3D.MipLevels)
        return false;
    }
    return true;
  }
};

namespace {
struct Domain {
  float inner, outer, range;
  bool supported() const {
    // Origins' native 29.75 km view limit also bounds worst-case work per optical ray.
    return std::isfinite(inner) && std::isfinite(outer) && inner >= 0 && inner < outer && outer <= 32000 &&
           range >= 29000 && range <= 30000;
  }
};
Domain read_domain(const uint8_t* cb) {
  Domain d{};
  memcpy(&d.inner, cb + 16, sizeof(float));
  memcpy(&d.outer, cb + 20, sizeof(float));
  memcpy(&d.range, cb + 156, sizeof(float));
  return d;
}
struct Donor {
  Source inputs;
  Domain domain{};
};
std::atomic<uint64_t> generation{}, frame{1};
std::mutex donor_lock;
uint64_t sessions{}, far_serial{};
Donor donor;

struct Replay {
  bool active = false, marched = false, composed = false;
  const char* failure = nullptr;
  Donor far_bank;
  uint64_t present{};
};
thread_local Replay replay;

bool current(const Source& s) {
  return s && s->session == generation.load(std::memory_order_acquire) && replay.present >= s->frame &&
         replay.present - s->frame <= 2;
}
Vec load3(const uint8_t* p) {
  Vec v;
  memcpy(&v, p, sizeof(v));
  return v;
}

const char* extend(uint8_t* cb, const View& view, const Source& local) {
  const auto& remote = replay.far_bank;
  if (!current(remote.inputs)) return "direct clouds: missing current far range";
  if (!current(local) || !local->matches(*remote.inputs)) return "direct clouds: weather inputs differ";
  Domain d = read_domain(cb);
  // The native near and far cylinders meet at 7500 m in the harbour. A gap or overlap
  // would change the requested integration domain and requires independent validation.
  if (!d.supported() || !remote.domain.supported() || std::abs(d.range - remote.domain.range) > .01f ||
      std::abs(d.outer - remote.domain.inner) > 1.f || remote.domain.outer < d.outer)
    return "direct clouds: incompatible native integration intervals";

  const auto r = load3(cb + 112), u = load3(cb + 128);
  const float rr = r.dot(r), uu = u.dot(u), ru = r.dot(u), determinant = rr * uu - ru * ru;
  if (!(rr > 1e-6f && uu > 1e-6f && std::isfinite(determinant) && std::abs(ru) < .001f * std::sqrt(rr * uu)))
    return "direct clouds: invalid local sample basis";
  const auto n = r.cross(u) * (1.f / std::sqrt(determinant));
  const auto right = view.pose.q.rotate({2.f / view.sx, 0, 0});
  const auto up = view.pose.q.rotate({0, -2.f / view.sy, 0});
  const auto normal = view.pose.q.rotate({0, 0, -1});
  std::array<Vec, 4> offsets;
  // Each native thread shades four half-resolution pixels. Transform their measured
  // ray offsets from the game's plane basis into the optical one, preserving their phase.
  for (size_t i = 0; i < offsets.size(); ++i) {
    const auto v = load3(cb + 32 + 16 * i);
    if (!(v.dot(v) < .06f)) return "direct clouds: unsupported ray differential";
    const float vr = v.dot(r), vu = v.dot(u);
    offsets[i] =
        right * ((uu * vr - ru * vu) / determinant) + up * ((rr * vu - ru * vr) / determinant) + normal * v.dot(n);
    if (!std::isfinite(offsets[i].dot(offsets[i]))) return "direct clouds: invalid optical sample basis";
  }
  for (size_t i = 0; i < offsets.size(); ++i) memcpy(cb + 32 + 16 * i, &offsets[i], sizeof(Vec));
  memcpy(cb + 20, &remote.domain.outer, sizeof(float));
  return nullptr;
}
}  // namespace

bool requested() { return generation.load(std::memory_order_acquire) != 0; }

void set_session(bool enabled) {
  std::lock_guard lock(donor_lock);
  generation.store(enabled ? ++sessions : 0, std::memory_order_release);
  donor = {};
}
void next_present() {
  if (!generation.load(std::memory_order_acquire)) return;
  const uint64_t now = frame.fetch_add(1, std::memory_order_acq_rel) + 1;
  std::lock_guard lock(donor_lock);
  if (donor.inputs && now - donor.inputs->frame > 2) donor = {};
}
Source source(ID3D11DeviceContext* ctx, Pass pass) {
  const auto session = generation.load(std::memory_order_acquire);
  if (!session || replay_view() || (pass != Pass::Local && pass != Pass::Far)) return {};
  auto s = std::make_shared<Inputs>();
  s->session = session;
  s->frame = frame.load(std::memory_order_acquire);
  if (pass == Pass::Far) {
    std::lock_guard lock(donor_lock);
    if (generation.load(std::memory_order_acquire) != session) return {};
    // A failed source check must invalidate an earlier valid donor. Recordings completing out
    // of order cannot replace the latest producer when record_far runs below.
    s->serial = ++far_serial;
    donor = {};
  }
  ComPtr<ID3D11DeviceContext1> c1;
  if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&c1)))) return s;
  c1->CSGetConstantBuffers1(5, 1, &s->common, &s->first, &s->count);
  constexpr UINT slots[] = {86, 90, 91, 103};
  for (size_t i = 0; i < s->volumes.size(); ++i) {
    ComPtr<ID3D11ShaderResourceView> srv;
    ctx->CSGetShaderResources(slots[i], 1, &srv);
    if (!srv) continue;
    srv->GetDesc(&s->views[i]);
    if (s->views[i].ViewDimension == D3D11_SRV_DIMENSION_TEXTURE3D) srv->GetResource(&s->volumes[i]);
  }
  return s;
}
void record_far(const Source& s, const uint8_t* cb, unsigned size) {
  if (!s || size < 160) return;
  const auto d = read_domain(cb);
  if (!d.supported()) return;
  std::lock_guard lock(donor_lock);
  if (s->session == generation.load(std::memory_order_acquire) && s->serial == far_serial) donor = {s, d};
}
void begin_view(bool selected) {
  replay = {};
  if (!selected) return;
  std::lock_guard lock(donor_lock);
  replay.active = true;
  replay.present = frame.load(std::memory_order_acquire);
  replay.far_bank = donor;
}
void project(const Field& field, uint8_t* cb, const View& view) {
  if (!replay.active || replay.failure) return;
  if (field.pass == Pass::Local) {
    if (replay.marched || replay.composed) {
      replay.failure = "direct clouds: repeated local optical march";
      return;
    }
    replay.failure = extend(cb, view, field.source);
    replay.marched = !replay.failure;
  } else if (field.pass == Pass::Composite) {
    if (!replay.marched || replay.composed) {
      replay.failure = "direct clouds: unexpected optical composite order";
      return;
    }
    uint32_t height{};
    memcpy(&height, cb + 12432, sizeof(height));
    if (height == 0 || height > 128) {
      replay.failure = "direct clouds: invalid native ring height";
      return;
    }
    // The native far branch is neutral (zero scattering, unit transmittance) when
    // no vertical ring tile covers a ray. The local march already includes this interval.
    memset(cb + 12432, 0, sizeof(height));
    replay.composed = true;
  }
}
const char* finish_view() {
  const char* reason = replay.failure;
  if (!reason && replay.active && !(replay.marched && replay.composed))
    reason = "direct clouds: native optical march or composite missing";
  replay = {};
  return reason;
}
}  // namespace aco::rig::clouds

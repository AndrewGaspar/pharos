#include "world/rig_shadow_visibility.h"

#include <windows.h>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstring>
#include <string>

#include "core/log.h"

namespace aco::rig_shadow_visibility {
namespace {
using Address = std::uintptr_t;
using Plane = std::array<float, 4>;
using Volume = std::array<Plane, 6>;
std::atomic<unsigned> passes{}, snapshots{}, applied{}, changed_planes{}, skipped{};

template <typename T>
bool read(Address src, T& out) {
  SIZE_T copied{};
  return src && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(src),
                                  &out, sizeof(out), &copied) && copied == sizeof(out);
}

template <size_t N>
bool matches(Address src, const unsigned char (&bytes)[N]) {
  unsigned char actual[N];
  return read(src, actual) && std::memcmp(actual, bytes, N) == 0;
}

bool supported(Address image) {
  // The enclosing primary job has also checked the PE timestamp, size, job
  // ownership and original job delegate. Confirm the caster-specific contract.
  const unsigned char output_arrays[]{0x4c,0x8d,0x93,0x80,0x16,0,0,0x4c,0x8d,0x8b,0,0x11,0,0,0x4c,
                                       0x89,0x54,0x24,0x20,0x4c,0x8d,0x83,0x80,0x0b,0,0};
  const unsigned char aggregate[]{0x49,0x8d,0x8f,0xc0,0x1e,0,0,0x49,0x8d,0x97,0xc0,0x16,0,0,0xe8,
                                   0x33,0xf7,0xfd,0xff};
  const unsigned char subset_source[]{0x41,0x0f,0x10,0x84,0xff,0xb0,0x19,0,0};
  const unsigned char subset_store[]{0x49,0x8d,0x8f,0x28,0x20,0,0,0x41,0xc1,0xe8,0x11,0x41,0xb9,2,0,0,
                                      0,0xe8,0xd7,0x1c,0xfe,0xff};
  const unsigned char shadow_job[]{0x49,0x8b,7,0x48,0x8d,0x93,0x88,0x18,0,0,0x49,0x8b,0xcf,0xff,0x50,0x10};
  const unsigned char shadow_test[]{0x4c,0x8d,0x43,0x20,0x49,0x8b,0xce,0x48,0x8d,0x53,0x10,0xe8,
                                     0xd0,0x1a,0xff,0xff};
  const unsigned char cell_test[]{0x48,0x8b,0x89,0x40,0x20,0,0,0x4d,0x8b,0xc1,0x48,0x8b,0xd6,0xe8,
                                   0x92,0xdc,0xfe,0xff};
  return matches(image + 0x96e499, output_arrays) && matches(image + 0x96609a, aggregate) &&
         matches(image + 0x966434, subset_source) && matches(image + 0x966473, subset_store) &&
         matches(image + 0xa5d616, shadow_job) && matches(image + 0x95c7f0, shadow_test) &&
         matches(image + 0x96062c, cell_test);
}

struct PlaneList {
  Address data;
  uint32_t packed_size;
};
bool read_list(Address source, PlaneList& out) {
  // Native entries are 12 bytes even on x64.
  return read(source, out.data) && read(source + sizeof(Address), out.packed_size);
}
bool sane_list(const PlaneList& list) {
  const unsigned n = list.packed_size >> 17;
  return n && n <= (list.packed_size & 0x7fff) && list.data && !(list.data & 3);
}

bool writable(Address first, size_t bytes) {
  MEMORY_BASIC_INFORMATION m{};
  if (!VirtualQuery(reinterpret_cast<const void*>(first), &m, sizeof(m)) || m.State != MEM_COMMIT ||
      (m.Protect != PAGE_READWRITE && m.Protect != PAGE_WRITECOPY)) return false;
  const auto offset = first - reinterpret_cast<Address>(m.BaseAddress);
  return offset < m.RegionSize && bytes <= m.RegionSize - offset;
}

void append_plane(std::string& out, const Plane& p) {
  out += '[';
  for (size_t axis = 0; axis < p.size(); ++axis) {
    if (axis) out += ',';
    char buf[32];
    auto r = std::to_chars(buf, buf + sizeof(buf), p[axis]);
    if (std::isfinite(p[axis]) && r.ec == std::errc{}) out.append(buf, r.ptr);
    else out += "null";
  }
  out += ']';
}
void append_volume(std::string& out, const Volume& volume, unsigned count = 6) {
  out += '[';
  for (unsigned i = 0; i < count; ++i) {
    if (i) out += ',';
    append_plane(out, volume[i]);
  }
  out += ']';
}

struct ShadowFrame {
  std::array<Volume, 4> cascade_a{}, cascade_b{};
  Volume aggregate{}, subset{}, effective{};
  Plane camera_position{}, camera_forward{};
  unsigned char sun_traversal{}, cell_subset{};
  unsigned frame{}, count{}, changed{};
  Address plane_data{};
};

bool inspect(Address image, Address view, ShadowFrame& f) {
  Address owner{}, visitor{};
  Volume caster_volume;
  if (!read(view + 0x230, f.sun_traversal) || !read(image + 0x3ce42d4, f.cell_subset) ||
      !read(view + 0x20e8, owner) || owner != view ||
      !read(view + 0x2088, visitor) || visitor != image + 0x971ea0 ||
      !read(image + 0x48bdd38, f.frame) || !read(view + 0x16c0, f.aggregate) ||
      !read(view + 0x80, f.camera_position) || !read(view + 0x60, f.camera_forward) ||
      !read(view + 0x1ec0, caster_volume) || std::memcmp(&f.aggregate, &caster_volume, sizeof(Volume))) return false;
  for (size_t i = 0; i < f.cascade_a.size(); ++i) {
    if (!read(view + 0xb80 + i * 0x160, f.cascade_a[i]) ||
        !read(view + 0x1100 + i * 0x160, f.cascade_b[i])) return false;
  }
  return true;
}

bool inspect_subset(Address view, const float stock[6][4], const float envelope[6][4], ShadowFrame& f) {
  // 0x948160 fills a nested packed array. 0x971c4f picks its first entry.
  // An unexpected list format or any non-stock plane leaves the entire list alone.
  PlaneList outer{}, inner{};
  if (!read_list(view + 0x2040, outer) || !sane_list(outer) ||
      !read_list(outer.data, inner) || !sane_list(inner))
    return false;
  const unsigned count = inner.packed_size >> 17;
  if (count > f.subset.size() || inner.data & 15) return false;
  unsigned used = 0;
  for (unsigned i = 0; i < count; ++i) {
    Plane& p = f.subset[i];
    if (!read(inner.data + i * sizeof(Plane), p)) return false;
    unsigned index = 0;
    while (index < 6 && std::memcmp(p.data(), stock[index], sizeof(Plane))) ++index;
    if (index == 6 || (used & (1u << index)) || std::memcmp(p.data(), envelope[index], sizeof(float) * 3) ||
        !std::isfinite(envelope[index][3]) || !(envelope[index][3] <= p[3])) return false;
    used |= 1u << index;
    f.effective[i] = p;
    f.effective[i][3] = envelope[index][3];
    f.changed += (f.effective[i][3] < p[3]);
  }
  f.plane_data = inner.data;
  f.count = count;
  return true;
}

void log_snapshot(const ShadowFrame& f, bool expand, bool valid, bool wrote) {
  std::string data;
  data.reserve(4000);
  data += "\"camera_position\":";
  append_plane(data, f.camera_position);
  data += ",\"camera_forward\":";
  append_plane(data, f.camera_forward);
  data += ",\"a\":[";
  for (unsigned i = 0; i < 4; ++i) {
    if (i) data += ',';
    append_volume(data, f.cascade_a[i]);
  }
  data += "],\"b\":[";
  for (unsigned i = 0; i < 4; ++i) {
    if (i) data += ',';
    append_volume(data, f.cascade_b[i]);
  }
  data += "],\"aggregate\":";
  append_volume(data, f.aggregate);
  data += ",\"caster_stock\":";
  append_volume(data, f.subset, f.count);
  data += ",\"caster_effective\":";
  append_volume(data, wrote ? f.effective : f.subset, f.count);
  ACO_LOG("rig shadow: {\"version\":1,\"frame\":%u,\"sun_qt\":%u,\"cell_subset\":%u,"
          "\"expand\":%u,\"subset_valid\":%u,\"changed\":%u,%s}",
          f.frame, unsigned(f.sun_traversal), unsigned(f.cell_subset), unsigned(expand),
          unsigned(valid), wrote ? f.changed : 0u, data.c_str());
}
}  // namespace

void on_main(Address image, Address view, const float stock[6][4], const float envelope[6][4], bool expand) {
  ++passes;
  static const bool ready = supported(image);
  ShadowFrame f;
  if (!ready || !inspect(image, view, f)) {
    ++skipped;
    return;
  }
  const bool valid = inspect_subset(view, stock, envelope, f);
  bool wrote = false;
  if (!valid) ++skipped;
  else if (expand && f.changed && (f.sun_traversal || f.cell_subset)) {
    if (writable(f.plane_data, f.count * sizeof(Plane))) {
      // MainSetup precedes both the main typed visits and SunShadowQT; the
      // producer reconstructs this per-view list from stock on every update.
      for (unsigned i = 0; i < f.count; ++i)
        if (f.effective[i][3] < f.subset[i][3])
          std::memcpy(reinterpret_cast<void*>(f.plane_data + sizeof(Plane) * i + 3 * sizeof(float)),
                      &f.effective[i][3], sizeof(float));
      wrote = true;
      ++applied;
      changed_planes.fetch_add(f.changed, std::memory_order_relaxed);
    } else ++skipped;
  }
  log_snapshot(f, expand, valid, wrote);
  ++snapshots;
}

void report() {
  const unsigned n = passes.exchange(0);
  if (n) ACO_LOG("rig shadow: passes=%u snapshots=%u expanded=%u changed_planes=%u skipped=%u",
                 n, snapshots.exchange(0), applied.exchange(0), changed_planes.exchange(0), skipped.exchange(0));
}
}  // namespace aco::rig_shadow_visibility

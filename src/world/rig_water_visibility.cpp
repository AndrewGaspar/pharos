#include "world/rig_water_visibility.h"

#include <windows.h>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>

#include "core/lab.h"
#include "core/log.h"
#include "rig/capture.h"
#include "rig/visibility.h"

namespace aco {
namespace {
using Address = uintptr_t;
using Volume = rig::VisibilityVolume;
using BoxTest = int (*)(const Volume*, const void*, const void*, unsigned char*);
using ShapeTest = int (*)(const Volume*, const void*);
const Address image = reinterpret_cast<Address>(GetModuleHandleW(nullptr));
constexpr Address kWaterPlanes = 0x2270, kBoxTest = 0x91e150, kShapeTest = 0xa143d0;
std::atomic<bool> enabled{};
std::atomic<unsigned> generation{}, plans{}, ownership_skips{}, range_skips{}, lens_skips{};
std::atomic<bool> logged_range{};
std::atomic<uint64_t> box_calls{}, box_outside{}, box_added{}, shape_calls{}, shape_outside{}, shape_added{};
std::mutex install_lock;

template <class T>
bool read(Address address, T& out) {
  SIZE_T size{};
  return address >= 0x10000 && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(address),
           &out, sizeof(out), &size) && size == sizeof(out);
}
Address ptr(Address address) {
  Address value{};
  return read(address, value) ? value : 0;
}
Address managed(Address link) {
  struct Handle { Address object; int32_t flags; uint32_t count; } h{};
  return read(link, h) && h.flags < 0 ? h.object : 0;
}

struct CachedPlan {
  Address manager{};
  uint32_t frame{}, generation{};
  bool valid{};
  Volume stock{};
  alignas(16) rig::VisibilityPlan plan{};
};
static_assert(offsetof(CachedPlan, plan) % 16 == 0 && offsetof(rig::VisibilityPlan, optical) % 16 == 0);
static_assert(sizeof(Volume) == 6 * 16 && alignof(CachedPlan) >= 16);
thread_local CachedPlan cache;

bool populate(CachedPlan& c) {
  // The stock water producer calls the camera selector at a40534. Its return
  // is the selected display descriptor unless one of two overrides is active.
  const Address descriptor = ptr(image + 0x4c23d88);
  const Address selector = ptr(image + 0x4c23ca8);
  uint32_t selection{};
  if (!descriptor || !read(selector + 0x64, selection)) return false;
  if (selection == 1) {
    const Address override_context = ptr(image + 0x4c23bc8);
    if (override_context && ptr(override_context + 0xe0) != descriptor) return false;
  }
  if (selection == 2 && ptr(selector + 0xc8) != descriptor) return false;
  const Address world = managed(ptr(descriptor + 0x258));
  const Address river = ptr(world + 0x1678);
  if (!world || ptr(river) != image + 0x35b6bf0 || managed(ptr(river + 0x30)) != c.manager ||
      ptr(c.manager) != image + 0x35b6b48) return false;

  // a7ed10 and a407da supply the near/far values to the dedicated water
  // projection. Its first and sixth planes are the opposed D3D Z boundaries.
  float near_m{}, override_near{}, far_m{};
  if (!read(descriptor + 0x268, near_m) || !read(descriptor + 0x734, override_near) ||
      !read(descriptor + 0x26c, far_m)) return false;
  if (std::fabs(override_near) > 1.e-5f) near_m = override_near;
  const auto& a = c.stock.planes[0];
  const auto& b = c.stock.planes[5];
  const float dot = a[0]*b[0] + a[1]*b[1] + a[2]*b[2];
  // For opposed outward unit normals this distance is invariant to swapping
  // the near/far planes, including reversed depth projections.
  const float span = -(a[3] + b[3]);
  auto reject_range = [&](int index, float norm) {
    ++range_skips;
    if (!logged_range.exchange(true))
      ACO_LOG("rig water: rejected native range near=%g far=%g plane=%d norm2=%g dot=%g span=%g "
              "first=(%g,%g,%g,%g) last=(%g,%g,%g,%g)", near_m, far_m, index, norm, dot, span,
              a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3]);
    return false;
  };
  int index = 0;
  for (const auto& p : c.stock.planes) {
    const float norm = p[0]*p[0] + p[1]*p[1] + p[2]*p[2];
    if (!(std::fabs(norm - 1.f) < .01f && std::isfinite(p[3]))) return reject_range(index, norm);
    ++index;
  }
  if (!(dot < -.995f && near_m > 0 && far_m > near_m && std::isfinite(far_m) &&
        std::fabs(span - (far_m - near_m)) <= .1f * far_m + 1.f)) {
    return reject_range(-1, 0.f);
  }
  if (!rig::native_visibility_plan(c.stock.planes, near_m, far_m, c.plan)) { ++lens_skips; return false; }
  // The stock shape classifier also handles spheres. It expects unit normals.
  for (unsigned i = 0; i < c.plan.count; ++i) {
    for (auto& p : c.plan.optical[i].planes) {
      const float length = std::sqrt(p[0]*p[0] + p[1]*p[1] + p[2]*p[2]);
      if (!(length > 0 && std::isfinite(length))) { ++lens_skips; return false; }
      for (float& v : p) v /= length;
    }
  }
  ++plans;
  return true;
}

const rig::VisibilityPlan* optical_plan(Address manager, const Volume* stock) {
  // Water visibility is scheduled once per renderer frame (a5cd91). The
  // quadtree walker consumes its own copied volume; the patch classifier
  // consumes the current manager volume. Match each call's actual planes,
  // even if the independent component update ran between these two jobs.
  const auto frame = *reinterpret_cast<volatile const uint32_t*>(image + 0x49af4b8);
  const auto serial = generation.load(std::memory_order_acquire);
  if (cache.manager != manager || cache.frame != frame || cache.generation != serial ||
      std::memcmp(&cache.stock, stock, sizeof(Volume)) != 0) {
    cache.manager = manager;
    cache.frame = frame;
    cache.generation = serial;
    cache.stock = *stock;
    cache.valid = populate(cache);
    if (!cache.valid) ++ownership_skips;
  }
  return cache.valid ? &cache.plan : nullptr;
}

int water_box(const Volume* stock, const void* lo, const void* hi, unsigned char* hint) {
  const auto original = reinterpret_cast<BoxTest>(image + kBoxTest);
  const int result = original(stock, lo, hi, hint);
  if (!enabled.load(std::memory_order_acquire) || !rig::water_visibility_probe()) return result;
  ++box_calls;
  if (result != 2) return result;
  ++box_outside;
  // a3ef40 puts the typed water manager at context+0 and its volume at +0x10.
  const Address manager = *reinterpret_cast<const Address*>(reinterpret_cast<Address>(stock) - 0x10);
  const auto* plan = optical_plan(manager, stock);
  if (plan) for (unsigned i = 0; i < plan->count; ++i) {
    unsigned char optical_hint{};
    const int optical = original(&plan->optical[i], lo, hi, &optical_hint);
    if (optical != 2) { ++box_added; return optical; }
  }
  return result;
}

int water_shape(const Volume* stock, const void* shape) {
  const auto original = reinterpret_cast<ShapeTest>(image + kShapeTest);
  const int result = original(stock, shape);
  if (!enabled.load(std::memory_order_acquire) || !rig::water_visibility_probe()) return result;
  ++shape_calls;
  if (result != 2) return result;
  ++shape_outside;
  const auto* plan = optical_plan(reinterpret_cast<Address>(stock) - kWaterPlanes, stock);
  if (plan) for (unsigned i = 0; i < plan->count; ++i) {
    const int optical = original(&plan->optical[i], shape);
    if (optical != 2) { ++shape_added; return optical; }
  }
  return result;
}

bool supported() {
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
  const auto* pe = reinterpret_cast<const IMAGE_NT_HEADERS*>(image + dos->e_lfanew);
  if (pe->Signature != IMAGE_NT_SIGNATURE || pe->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
      pe->FileHeader.TimeDateStamp != 0x677d66da || pe->OptionalHeader.SizeOfImage != 0xf390000) return false;
  auto bytes = [](Address rva, const auto& expected) {
    return std::memcmp(reinterpret_cast<const void*>(image + rva), expected, sizeof(expected)) == 0;
  };
  const unsigned char box[]{0x44,0x88,0x7d,0x20,0xe8,0x9c,0x34,0xf0,0xff,0x41,0x8b,0x4e,4,0x83,0xf8,2};
  const unsigned char shape[]{0x48,0x8d,0x8e,0x70,0x22,0,0,0xe8,0x9b,0xda,0xfd,0xff,0x4c,0x8d,0x45,0x20};
  const unsigned char context[]{0x48,0x89,0x7d,0xa0};
  const unsigned char copied[]{0x0f,0x10,0x87,0x70,0x22,0,0};
  const unsigned char build[]{0x0f,0x29,0x5d,0x30,0xe8,0x4a,0xa8,0xfe,0xff};
  return bytes(0xa1acab,box) && bytes(0xa36929,shape) && bytes(0xa3efb0,context) &&
         bytes(0xa3ef92,copied) && bytes(0xa4090d,build) &&
         ptr(image + 0x35b6f70) == image + 0xa3c820 && ptr(image + 0x35b6d18) == image + 0xa3cbc0 &&
         *reinterpret_cast<const uint32_t*>(image + 0x3d69cc8 + 0x10) == 0x2410 &&
         *reinterpret_cast<const uint32_t*>(image + 0x3d6af68 + 0x10) == 0x5e0;
}

// These are the two water-only calls above. Both rel32 operands fit within one
// aligned 8-byte word. An atomic exchange leaves adjacent instructions intact.
struct WaterCall { Address site; LONG64 original, replacement{}; bool installed{}; };
std::array<WaterCall, 2> calls{{{0xa1acaf, 0x044e8b41fff0349cLL}, {0xa36930, 0x458d4cfffdda9be8LL}}};

bool prepare_calls() {
  unsigned char* relays = nullptr;
  const Address lower = image > 0x70000000 ? image - 0x70000000 : 0x10000;
  for (Address p = image & ~Address(0xffff); p > lower; p -= 0x10000) {
    relays = static_cast<unsigned char*>(VirtualAlloc(reinterpret_cast<void*>(p), 0x1000,
                                                       MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (relays) break;
  }
  if (!relays) return false;
  const Address targets[]{reinterpret_cast<Address>(water_box), reinterpret_cast<Address>(water_shape)};
  for (size_t i = 0; i < calls.size(); ++i) {
    auto& c = calls[i];
    auto* relay = relays + i * 16;
    const unsigned char jump[]{0xff,0x25,0,0,0,0};
    std::memcpy(relay, jump, sizeof(jump));
    std::memcpy(relay + sizeof(jump), &targets[i], sizeof(Address));
    const Address operand = image + c.site + 1, aligned = operand & ~Address(7);
    LONG64 original{};
    if (!read(aligned, original) || original != c.original) { VirtualFree(relays, 0, MEM_RELEASE); return false; }
    c.replacement = c.original;
    const auto distance = int32_t(reinterpret_cast<intptr_t>(relay) - intptr_t(operand + 4));
    std::memcpy(reinterpret_cast<unsigned char*>(&c.replacement) + (operand - aligned), &distance, sizeof(distance));
  }
  DWORD old{};
  if (!VirtualProtect(relays, 0x1000, PAGE_EXECUTE_READ, &old)) { VirtualFree(relays, 0, MEM_RELEASE); return false; }
  FlushInstructionCache(GetCurrentProcess(), relays, 32);
  // A native worker may already be entering a relay when the call is restored.
  // The one small allocation is kept until process exit and reused on rearm.
  return true;
}

bool set_call(WaterCall& c, bool install) {
  if (c.installed == install) return true;
  auto* word = reinterpret_cast<LONG64*>((image + c.site + 1) & ~Address(7));
  DWORD old{};
  if (!VirtualProtect(word, sizeof(*word), PAGE_EXECUTE_READWRITE, &old)) return false;
  const LONG64 expected = install ? c.original : c.replacement;
  const bool ok = InterlockedCompareExchange64(word, install ? c.replacement : c.original, expected) == expected;
  DWORD ignored{};
  VirtualProtect(word, sizeof(*word), old, &ignored);
  FlushInstructionCache(GetCurrentProcess(), word, sizeof(*word));
  if (ok) c.installed = install;
  return ok;
}
}  // namespace

void rig_water_visibility_on_present() {
  std::lock_guard lock(install_lock);
  const bool request = rig::native_visibility() && rig::water_visibility_probe();
  static bool requested{};
  if (request == requested) {
    if (!request) for (auto& call : calls) set_call(call, false);
    return;
  }
  requested = request;
  if (request) {
    static const bool supported_build = lab_active() && supported() && prepare_calls();
    const bool ready = supported_build && set_call(calls[0], true) && set_call(calls[1], true);
    if (!ready) for (auto& call : calls) set_call(call, false);
    ++generation;
    logged_range.store(false);
    enabled.store(ready, std::memory_order_release);
    ACO_LOG("rig water: selected river classifiers %s", ready ? "armed" : "skipped");
  } else {
    enabled.store(false, std::memory_order_release);
    for (auto& call : calls) set_call(call, false);
    ACO_LOG("rig water: plans=%u skipped=%u range_skips=%u lens_skips=%u boxes=%llu stock_out=%llu "
            "optical_added=%llu shapes=%llu stock_out=%llu optical_added=%llu restored=%d",
            plans.exchange(0), ownership_skips.exchange(0), range_skips.exchange(0), lens_skips.exchange(0),
            (unsigned long long)box_calls.exchange(0), (unsigned long long)box_outside.exchange(0),
            (unsigned long long)box_added.exchange(0), (unsigned long long)shape_calls.exchange(0),
            (unsigned long long)shape_outside.exchange(0), (unsigned long long)shape_added.exchange(0),
            !calls[0].installed && !calls[1].installed);
  }
}
}  // namespace aco

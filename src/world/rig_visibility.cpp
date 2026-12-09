#include "world/rig_visibility.h"

#include <windows.h>

#include <atomic>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>

#include "core/lab.h"
#include "core/log.h"
#include "rig/capture.h"
#include "rig/visibility.h"
#include "world/rig_occlusion.h"
#include "world/rig_shadow_visibility.h"

namespace aco {
namespace {
using Byte = unsigned char;
using Address = uintptr_t;
using RunJob = Address (*)(Address);
const Address image = reinterpret_cast<Address>(GetModuleHandleW(nullptr));
constexpr Address kJobVtable = 0x35997d0, kRun = 0x8cb720, kMainSetup = 0xa5ea60;
constexpr Address kSelectedDescriptor = 0x4c23d88, kMainJob = 0x14b8, kMainPlanes = 0x19b0;
constexpr Address kLeafSlots = 0x1b78;
constexpr std::array<Address, 3> kNativeLeaf{0x968030, 0x9678d0, 0x969710};
std::atomic<unsigned> setups{}, primary_views{}, fresh_planes{}, expanded{};
std::mutex state_lock;
bool active{}, installed{};

bool read(Address address, void* out, size_t size) {
  SIZE_T got{};
  return address && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), out, size, &got) &&
         got == size;
}

template <size_t N>
bool matches(Address rva, const Byte (&signature)[N]) {
  Byte actual[N];
  return read(image + rva, actual, N) && std::memcmp(signature, actual, N) == 0;
}

bool supported() {
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
  const auto* pe = reinterpret_cast<const IMAGE_NT_HEADERS*>(image + dos->e_lfanew);
  if (pe->Signature != IMAGE_NT_SIGNATURE || pe->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
      pe->FileHeader.TimeDateStamp != 0x677d66da || pe->OptionalHeader.SizeOfImage != 0xf390000) return false;
  // Stock Origins 1.62. Job dispatch invokes [job+0x1e0] with its delegate;
  // the bound-call adapter invokes [delegate+8] on the owner at [delegate].
  const Byte invoke[]{0x48,0x8d,0x8b,0xc0,1,0,0,0x48,0x8b,0x11,0x48,0x8b,0x41,0x20,0xff,0xd0};
  const Byte adapter[]{0x48,0x8b,0xc1,0x48,0x8b,0xca,0x48,0xff,0x60,0x08};
  const Byte bind[]{0x48,0x89,0x5d,0x20,0x48,0x8d,0x05,0xd4,0x6e,0xff,0xff};
  const Byte selected[]{0x48,0x89,0x3d,0x5a,0xed,0x91,0x03};
  const Byte main_copy[]{0x48,0x8d,0x97,0xd0,0,0,0,0x48,0x8d,0x8f,0xb0,0x19,0,0,0xe8,0x5c,0x0c,0xfe,0xff};
  const Byte qt_test[]{0x4c,0x8d,0x4e,0x34,0x4c,0x8d,0x46,0x20,0x48,0x8d,0x56,0x10,
                       0x49,0x8d,0x4b,0x50,0xe8,0xc4,0x26,0xfe,0xff};
  return matches(0x8cb744, invoke) && matches(0x15935c0, adapter) && matches(0xa67b81, bind) &&
         matches(0x1305027, selected) && matches(0x964b71, main_copy) && matches(0x93ba77, qt_test);
}

Address field(Address address) { return *reinterpret_cast<const Address*>(address); }

// Perspective only. These are the same near/far inputs chosen at 0xa8f4a0.
// Check the coefficients of the matrix actually built this frame. In particular,
// +0x738 can request one frame with far=near+0.1 and resets during construction.
bool native_range(Address view, Address descriptor, float& near_m, float& far_m) {
  const auto* p = reinterpret_cast<const float*>(view + 0x90);
  if (p[11] != -1.f || p[15] != 0.f) return false;
  auto scalar = [descriptor](size_t offset) { return *reinterpret_cast<const float*>(descriptor + offset); };
  const float override_near = scalar(0x734);
  near_m = std::fabs(override_near) > 1.e-5f ? override_near : scalar(0x268);
  if (!(std::isfinite(near_m) && near_m > 0.f)) return false;
  auto agrees = [](float a, float b) {
    return std::isfinite(a) && std::isfinite(b) &&
           std::fabs(a - b) <= 4.f * std::numeric_limits<float>::epsilon() * std::fabs(b);
  };
  for (float f : {scalar(0x26c), near_m + .1f}) {
    if (!(std::isfinite(f) && f > near_m)) continue;
    float inv = 1.f / (near_m - f);
    if (agrees(p[10], f * inv) && agrees(p[14], (near_m * f) * inv)) {
      far_m = f;
      return true;
    }
  }
  return false;
}

bool leaf_contract_supported() {
  const Byte partial_call[]{0x48,0x8b,0x4c,0x24,0x40,0x44,0x8b,0xc3,0x48,0x8b,0xd6,0x41,0xff,0xd2};
  const Byte inside_call[]{0x41,0xb8,1,0,0,0,0x45,0x85,0xc5,0x74,0x0d,0x41,0xff,0xd6};
  const Byte owner[]{0x48,0x8d,0x05,0xec,0x33,0,0,0x48,0x89,0xbf,0xd8,0x1b,0,0};
  const Byte range[]{0xf3,0x0f,0x10,0xb1,0x68,2,0,0,0x80,0xb9,0x38,7,0,0,0,0xf3,0x0f,0x10,0xb9,0x6c,2,0,0};
  const Byte stamp[]{0x8b,0x05,0x56,0x5c,0xf5,3,0x48,0x8b,0xd3,0x48,0x8b,0xcf,0x89,0x43,0x40};
  return matches(0x93baba, partial_call) && matches(0x93ab80, inside_call) &&
         matches(0x964c3d, owner) && matches(0xa8f4ee, range) && matches(0x9680dc, stamp);
}

struct MainPass {
  Address view{};
  uint32_t frame{};
  alignas(16) rig::VisibilityPlan plan{};
};
static_assert(offsetof(rig::VisibilityPlan, optical) % 16 == 0);
std::atomic<std::shared_ptr<const MainPass>> published;
std::atomic<uint64_t> publication{};
std::atomic<unsigned> range_skips{}, plan_skips{}, slot_skips{}, plans{};
std::atomic<float> last_near{}, last_far{};
std::atomic<uint64_t> gameplay_leaves{}, optical_leaves{}, gap_leaves{};
std::atomic<uint64_t> optical_geometry{}, stamped_before{}, stamped_during{};

void publish(std::shared_ptr<const MainPass> next) {
  published.store(std::move(next), std::memory_order_release);
  publication.fetch_add(1, std::memory_order_release);
}

using VisitLeaf = void (*)(Address view, Address node, unsigned classification, Address context);

// 0x93abc2 and 0x93bb16 mark native dispatch batch boundaries. Both paths load
// the same four-argument callback and per-type context from the main-pass record.
// Cache an immutable plan per worker, outside the per-leaf shared_ptr load/lock.
const MainPass* current_pass() {
  thread_local uint64_t observed{};
  thread_local std::shared_ptr<const MainPass> cached;
  const uint64_t epoch = publication.load(std::memory_order_acquire);
  if (observed != epoch) {
    cached = published.load(std::memory_order_acquire);
    observed = epoch;
  }
  return cached.get();
}

template <size_t Slot>
void visit_leaf(Address view, Address node, unsigned classification, Address context) {
  const MainPass* pass = current_pass();
  bool trace_geometry = false;
  if (pass && pass->view == view) {
    rig::Vec lo, hi;
    std::memcpy(&lo, reinterpret_cast<const void*>(node + 0x10), sizeof(lo));
    std::memcpy(&hi, reinterpret_cast<const void*>(node + 0x20), sizeof(hi));
    switch (pass->plan.classify(lo, hi)) {
      case rig::VisibilityPlan::Hit::Outside:
        gap_leaves.fetch_add(1, std::memory_order_relaxed);
        return;
      case rig::VisibilityPlan::Hit::Gameplay:
        gameplay_leaves.fetch_add(1, std::memory_order_relaxed);
        break;
      case rig::VisibilityPlan::Hit::Optical:
        optical_leaves.fetch_add(1, std::memory_order_relaxed);
        trace_geometry = Slot == 0;
        break;
    }
  }
  auto native = reinterpret_cast<VisitLeaf>(image + kNativeLeaf[Slot]);
  if (trace_geometry) {
    // 0x9680dc..0x9680e8 stamps the native geometry object after its distance
    // and coarse occluder gates. A pre-existing stamp may come from another
    // visit this frame. Neither observation proves that a submesh was drawn.
    const auto frame = *reinterpret_cast<const volatile unsigned*>(image + 0x48bdd38);
    const auto* stamp = reinterpret_cast<const volatile unsigned*>(node + 0x40);
    const bool before = *stamp == frame;
    native(view, node, classification, context);
    optical_geometry.fetch_add(1, std::memory_order_relaxed);
    if (before) stamped_before.fetch_add(1, std::memory_order_relaxed);
    else if (*stamp == frame) stamped_during.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  native(view, node, classification, context);
}

// Called before 0x970e40 creates this pass's node lists. The native setup at
// 0x964c36 installs its original three callbacks each frame, and the same
// pass record owns the lists and counters used by the subsequent workers.
bool install_leaf_filter(Address view) {
  if (field(view + 0x1bd8) != view || *reinterpret_cast<const unsigned*>(view + 0x1960) != 7) return false;
  constexpr VisitLeaf wrappers[]{visit_leaf<0>, visit_leaf<1>, visit_leaf<2>};
  auto* slots = reinterpret_cast<void* volatile*>(view + kLeafSlots);
  for (size_t i = 0; i < kNativeLeaf.size(); ++i) {
    if (field(view + kLeafSlots + i * sizeof(Address)) != image + kNativeLeaf[i] ||
        *reinterpret_cast<const unsigned*>(view + 0x1bb8 + i * sizeof(unsigned)) != 3) return false;
  }
  for (size_t i = 0; i < kNativeLeaf.size(); ++i) {
    void* original = reinterpret_cast<void*>(image + kNativeLeaf[i]);
    if (InterlockedCompareExchangePointer(&slots[i], reinterpret_cast<void*>(wrappers[i]), original) == original)
      continue;
    for (size_t n = 0; n < i; ++n)
      InterlockedCompareExchangePointer(&slots[n], reinterpret_cast<void*>(image + kNativeLeaf[n]),
                                        reinterpret_cast<void*>(wrappers[n]));
    return false;
  }
  return true;
}

bool full_range_pass(Address view, Address descriptor, float planes[6][4]) {
  static const bool valid = leaf_contract_supported();
  if (!valid) {
    ++slot_skips;
    return false;
  }
  float near_m{}, far_m{};
  if (!native_range(view, descriptor, near_m, far_m)) {
    ++range_skips;
    return false;
  }
  last_near.store(near_m, std::memory_order_relaxed);
  last_far.store(far_m, std::memory_order_relaxed);
  auto next = std::make_shared<MainPass>();
  next->view = view;
  next->frame = *reinterpret_cast<const volatile uint32_t*>(image + 0x48bdd38);
  if (!rig::native_visibility_plan(planes, near_m, far_m, next->plan)) {
    ++plan_skips;
    return false;
  }
  if (!install_leaf_filter(view)) {
    ++slot_skips;
    return false;
  }
  if (rig::shadow_visibility_probe())
    rig_shadow_visibility::on_main(image, view, planes, next->plan.bounds, rig::shadow_caster_probe());
  std::memcpy(planes, next->plan.bounds, sizeof(next->plan.bounds));
  publish(std::move(next));
  ++plans;
  return true;
}

bool is_primary(Address descriptor) {
  // The camera system selects its game display descriptor (0x12ded60 ->
  // 0xa7fb00) and publishes it at 0x1305027. Reflection/shadow resources
  // and unrelated view surfaces do not qualify merely by having similar poses.
  Address selected{};
  return read(image + kSelectedDescriptor, &selected, sizeof(selected)) && selected == descriptor;
}

void expand_for_job(Address job) {
  // This is the native worker thread, with a live object of the validated job type.
  if (field(job + 0x1c8) != image + kMainSetup || field(job + 0x1b0) != image + 0x35ba648 ||
      field(job + 0x1e0) != image + 0x15935c0) return;
  ++setups;
  const Address owner = job - kMainJob;
  if (field(job + 0x1c0) != owner) return;
  const Address descriptor = field(owner), view = field(owner + 8);
  // Constructor 0xa7032a fills both owner links and descriptor+0x740. The
  // render view links back to this same descriptor at +0x5398.
  if (!descriptor || !view || !is_primary(descriptor) || field(descriptor + 0x740) != owner ||
      field(descriptor + 0x5c0) != view || field(view + 0x5398) != descriptor) return;
  ++primary_views;
  // 0x964b7f populated the main visibility record from the render frustum.
  // 0x95c450 and 0x93b880 use the six equations for coarse and leaf tests.
  // Require the planes to be fresh. Other workers have their own volume.
  auto* pass = reinterpret_cast<float (*)[4]>(view + kMainPlanes);
  float planes[6][4];
  std::memcpy(planes, reinterpret_cast<const void*>(view + 0xd0), sizeof(planes));
  if (std::memcmp(pass, planes, sizeof(planes)) != 0) return;
  ++fresh_planes;
  if (rig::native_visibility()) {
    if (!full_range_pass(view, descriptor, planes)) {
      publish(nullptr);
      return;
    }
    if (rig::cpu_occlusion_probe()) rig_cpu_occlusion::disable_main_tests(image, view);
  } else if (!rig::expand_main_planes(planes)) {
    return;
  }
  for (int i = 0; i < 6; ++i) pass[i][3] = planes[i][3];
  ++expanded;
}

Address run_job(Address job) {
  if (rig::expanded_main_visibility()) expand_for_job(job);
  return reinterpret_cast<RunJob>(image + kRun)(job);
}

// This slot is in the executable's static vtable data. A job object cannot be
// destroyed underneath the exchange. A concurrent dispatch sees an intact
// function pointer; both handlers implement the native dispatcher ABI.
bool exchange_dispatch(bool enable) {
  auto* slot = reinterpret_cast<void* volatile*>(image + kJobVtable + 0x48);
  void* original = reinterpret_cast<void*>(image + kRun);
  void* replacement = reinterpret_cast<void*>(run_job);
  void* expected = enable ? original : replacement;
  void* next = enable ? replacement : original;
  DWORD previous{};
  if (!VirtualProtect(const_cast<void**>(slot), sizeof(*slot), PAGE_READWRITE, &previous)) return false;
  bool swapped = InterlockedCompareExchangePointer(slot, next, expected) == expected;
  DWORD ignored{};
  VirtualProtect(const_cast<void**>(slot), sizeof(*slot), previous, &ignored);
  return swapped;
}
}  // namespace

bool rig_visibility_splash_plan(uintptr_t view, uintptr_t camera, const float planes[6][4],
                               rig::VisibilityPlan& out) {
  // Sprite simulation precedes the render gather. Use the selected display's current
  // native clip distances and currently published world lenses, independently of its last MainPass.
  float near_m{}, far_m{};
  return rig::splash_visibility() && view && camera && is_primary(camera) &&
         field(camera + 0x5c0) == view && field(view + 0x5398) == camera &&
         native_range(view, camera, near_m, far_m) &&
         rig::native_visibility_plan(planes, near_m, far_m, out);
}

const rig::VisibilityPlan* rig_visibility_primary_plan(uintptr_t view, uint32_t frame) {
  const MainPass* pass = current_pass();
  if (!pass || !view || pass->view != view || pass->frame != frame ||
      !pass->plan.count || pass->plan.count > pass->plan.optical.size()) return nullptr;
  const Address descriptor = field(view + 0x5398);
  if (!descriptor || !is_primary(descriptor) || field(descriptor + 0x5c0) != view ||
      std::memcmp(reinterpret_cast<const void*>(view + 0xd0), pass->plan.gameplay.planes,
                  sizeof(pass->plan.gameplay.planes)) != 0) return nullptr;
  return &pass->plan;
}

void rig_visibility_on_present() {
  bool requested = rig::expanded_main_visibility();
  std::lock_guard lock(state_lock);
  if (requested == active) return;
  active = requested;
  if (active) {
    static const bool valid = lab_active() && supported();
    installed = valid && exchange_dispatch(true);
    ACO_LOG("rig visibility: main visual job %s", installed ? "armed" : "skipped (signature, lab or slot mismatch)");
  } else {
    if (installed && !exchange_dispatch(false))
      ACO_LOG("rig visibility: main visual job slot changed before restore");
    installed = false;
    publish(nullptr);
    ACO_LOG("rig visibility: session setups=%u primary=%u fresh=%u expanded=%u",
            setups.exchange(0), primary_views.exchange(0), fresh_planes.exchange(0), expanded.exchange(0));
    auto count = plans.exchange(0), ranges = range_skips.exchange(0), skipped = plan_skips.exchange(0),
         slots = slot_skips.exchange(0);
    if (count || ranges || skipped || slots) {
      ACO_LOG("rig visibility: native plans=%u range_skip=%u plan_skip=%u slot_skip=%u near_m=%g far_m=%g "
              "gameplay_leaves=%llu optical_only_leaves=%llu gap_leaves=%llu",
              count, ranges, skipped, slots, last_near.exchange(0), last_far.exchange(0),
              (unsigned long long)gameplay_leaves.exchange(0), (unsigned long long)optical_leaves.exchange(0),
              (unsigned long long)gap_leaves.exchange(0));
      ACO_LOG("rig visibility: optical_geometry=%llu already_stamped=%llu newly_stamped=%llu",
              (unsigned long long)optical_geometry.exchange(0), (unsigned long long)stamped_before.exchange(0),
              (unsigned long long)stamped_during.exchange(0));
    }
    rig_cpu_occlusion::report();
    rig_shadow_visibility::report();
  }
}
}  // namespace aco

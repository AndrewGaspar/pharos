#include "world/rig_water_visibility.h"
#include "world/rig_visibility.h"

#include <windows.h>
#include <algorithm>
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

bool supported_image() {
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
  const auto* pe = reinterpret_cast<const IMAGE_NT_HEADERS*>(image + dos->e_lfanew);
  if (pe->Signature != IMAGE_NT_SIGNATURE || pe->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
      pe->FileHeader.TimeDateStamp != 0x677d66da || pe->OptionalHeader.SizeOfImage != 0xf390000) return false;
  return true;
}

template <size_t N>
bool bytes(Address rva, const unsigned char (&expected)[N]) {
  return std::memcmp(reinterpret_cast<const void*>(image + rva), expected, N) == 0;
}

bool supported() {
  if (!supported_image()) return false;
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

// Each classifier call operand fits within one aligned 8-byte word.
struct ClassifierCall { Address site; LONG64 original, replacement{}; bool installed{}; };
std::array<ClassifierCall, 2> calls{{{0xa1acaf, 0x044e8b41fff0349cLL}, {0xa36930, 0x458d4cfffdda9be8LL}}};

template<size_t N>
bool prepare_calls(std::array<ClassifierCall,N>& sites, const std::array<Address,N>& targets) {
  unsigned char* relays = nullptr;
  const Address lower = image > 0x70000000 ? image - 0x70000000 : 0x10000;
  for (Address p = image & ~Address(0xffff); p > lower; p -= 0x10000) {
    relays = static_cast<unsigned char*>(VirtualAlloc(reinterpret_cast<void*>(p), 0x1000,
                                                       MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (relays) break;
  }
  if (!relays) return false;
  for (size_t i = 0; i < sites.size(); ++i) {
    auto& c = sites[i];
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
  FlushInstructionCache(GetCurrentProcess(), relays, N * 16);
  // A native worker may already be entering a relay when the call is restored.
  // The one small allocation is kept until process exit and reused on rearm.
  return true;
}

bool set_call(ClassifierCall& c, bool install) {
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
// VisualTerrainComponent's ordinary display update runs fifteen synchronous
// gathers. Only slot zero may add entries to the component's streaming request
// list (+0x3a8). Preserve the exact stock call for all fourteen auxiliary passes.
constexpr Address kTerrainUpdate = 0xa002b0, kTerrainSlot = 0x35b2f30, kTerrainClass = 0x35b2cb8;
std::array<ClassifierCall,1> terrain_calls{{{0xabe11f, 0x0f02f883ffe6002cLL}}};
std::atomic<bool> terrain_enabled{}, terrain_logged_range{};
bool terrain_slot_installed{};
std::atomic<unsigned> terrain_components{}, terrain_owner_skips{}, terrain_alias_skips{},
    terrain_range_skips{}, terrain_lens_skips{}, terrain_plans{};
std::atomic<uint64_t> terrain_aux{}, terrain_boxes{}, terrain_out{}, terrain_added{};
std::atomic<float> terrain_near{}, terrain_far{};

struct TerrainPass {
  const Volume* primary{};
  alignas(16) rig::VisibilityPlan plan;
};
static_assert(offsetof(TerrainPass, plan) % 16 == 0);
thread_local const TerrainPass* terrain_pass{};

bool terrain_plan(Address self, Address args, TerrainPass& pass) {
  ++terrain_components;
  const Address descriptor = ptr(args);
  const Address view = ptr(descriptor + 0x5c0);
  if (ptr(self) != image + kTerrainClass || !descriptor || descriptor != ptr(image + 0x4c23d88) ||
      !view || ptr(view + 0x5398) != descriptor) { ++terrain_owner_skips; return false; }
  std::array<const Volume*,15> volumes{};
  if (!read(args + 0x30, volumes) || !volumes.front()) { ++terrain_owner_skips; return false; }
  pass.primary = volumes.front();
  if (std::find(volumes.begin()+1, volumes.end(), pass.primary) != volumes.end()) {
    ++terrain_alias_skips; return false;
  }
  Volume stock{};
  float eye[4]{}, config_near{}, override_near{}, config_far{};
  if (!read(reinterpret_cast<Address>(pass.primary), stock) || !read(descriptor + 0x30, eye) ||
      !read(descriptor + 0x268, config_near) || !read(descriptor + 0x734, override_near) ||
      !read(descriptor + 0x26c, config_far)) { ++terrain_owner_skips; return false; }
  if (std::fabs(override_near) > 1.e-5f) config_near = override_near;
  // Use the finite clipping interval of *this terrain pass*. World-space
  // outward Z planes permit either near/far order. The eye has signed
  // distances +near and -far. Cap the optical interval at the display range.
  const auto& a = stock.planes[0];
  const auto& b = stock.planes[5];
  const float dot = a[0]*b[0] + a[1]*b[1] + a[2]*b[2];
  auto distance = [&eye](const float (&p)[4]) {
    return float(double(eye[0])*p[0] + double(eye[1])*p[1] + double(eye[2])*p[2] + p[3]);
  };
  const float first = distance(a), last = distance(b);
  const float near_m = std::max(config_near, std::max(first, last));
  const float far_m = std::min(config_far, -std::min(first, last));
  bool valid = std::isfinite(first) && std::isfinite(last) && dot < -.995f &&
               std::isfinite(config_near) && config_near > 0.f && std::isfinite(config_far) &&
               far_m > near_m;
  for (const auto& v : stock.planes) {
    const float norm = v[0]*v[0] + v[1]*v[1] + v[2]*v[2];
    valid = valid && std::fabs(norm - 1.f) < .01f && std::isfinite(v[3]);
  }
  if (!valid) {
    ++terrain_range_skips;
    if (!terrain_logged_range.exchange(true))
      ACO_LOG("rig terrain tiles: rejected clip configured=%g..%g eye=(%g,%g,%g) "
              "depth planes=(%g,%g,%g,%g)/(%g,%g,%g,%g) signed=%g/%g dot=%g",
              config_near, config_far, eye[0], eye[1], eye[2],
              a[0],a[1],a[2],a[3],b[0],b[1],b[2],b[3],first,last,dot);
    return false;
  }
  if (!rig::native_visibility_plan(stock.planes, near_m, far_m, pass.plan)) {
    ++terrain_lens_skips; return false;
  }
  terrain_near.store(near_m); terrain_far.store(far_m); ++terrain_plans;
  return true;
}

void terrain_update(Address self, Address args) {
  TerrainPass pass;
  const auto* previous = terrain_pass;
  terrain_pass = terrain_enabled.load(std::memory_order_acquire) && rig::terrain_tile_visibility_probe() &&
                 terrain_plan(self, args, pass) ? &pass : nullptr;
  reinterpret_cast<void (*)(Address,Address)>(image + kTerrainUpdate)(self, args);
  terrain_pass = previous;
}

int terrain_box(const Volume* stock, const void* lo, const void* hi, unsigned char* hint) {
  const auto original = reinterpret_cast<BoxTest>(image + kBoxTest);
  const int result = original(stock, lo, hi, hint);
  if (!terrain_enabled.load(std::memory_order_acquire) || !rig::terrain_tile_visibility_probe()) return result;
  const auto* pass = terrain_pass;
  if (!pass || pass->primary != stock) { ++terrain_aux; return result; }
  ++terrain_boxes;
  if (result != 2) return result;
  ++terrain_out;
  for (unsigned i = 0; i < pass->plan.count; ++i) {
    unsigned char optical_hint{};
    const int optical = original(&pass->plan.optical[i], lo, hi, &optical_hint);
    if (optical != 2) { ++terrain_added; return optical; }
  }
  return result;
}

bool terrain_supported() {
  const unsigned char dispatch[]{0x48,0x89,0x54,0x24,0x10,0x53,0x55,0x56,0x41,0x56,0x48,0x81,0xec,0x78,1,0};
  const unsigned char passes[]{0x4d,0x63,0xfd,0x4a,0x8b,0x44,0xf8,0x30};
  const unsigned char streaming[]{0x45,0x85,0xed,0x75,0x19,0x45,0x39,0xae,0x58,1,0,0,0x49,0x8d,0xae,0xa8,3,0,0};
  const unsigned char gather[]{0xe8,0x84,0xde,0x0b,0};
  const unsigned char bounds[]{0x0f,0x29,0x4d,0xa0,0xe8,0x2c,0,0xe6,0xff,0x83,0xf8,2,0x0f,0x84};
  const unsigned char child[]{0xe8,0x43,0xfc,0xff,0xff};
  return supported_image() && ptr(image + kTerrainSlot) == image + kTerrainUpdate &&
         *reinterpret_cast<const uint32_t*>(image + 0x3d5b1a8 + 0x10) == 0x3c0 &&
         bytes(kTerrainUpdate,dispatch) && bytes(0xa005c8,passes) && bytes(0xa00718,streaming) &&
         bytes(0xa007c7,gather) && bytes(0xabe11b,bounds) && bytes(0xabe458,child);
}

bool terrain_slot(bool install) {
  if (terrain_slot_installed == install) return true;
  auto** slot = reinterpret_cast<void**>(image + kTerrainSlot);
  auto* original = reinterpret_cast<void*>(image + kTerrainUpdate);
  auto* hook = reinterpret_cast<void*>(terrain_update);
  auto* expected = install ? original : hook;
  DWORD old{}, ignored{};
  if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &old)) return false;
  const bool ok = InterlockedCompareExchangePointer(slot, install ? hook : original, expected) == expected;
  VirtualProtect(slot, sizeof(*slot), old, &ignored);
  if (ok) terrain_slot_installed = install;
  return ok;
}

void terrain_on_present() {
  const bool request = rig::native_visibility() && rig::terrain_tile_visibility_probe();
  static bool requested{};
  if (request == requested) {
    if (!request) { set_call(terrain_calls[0], false); terrain_slot(false); }
    return;
  }
  requested = request;
  if (request) {
    static const bool supported_build = lab_active() && terrain_supported() &&
        prepare_calls(terrain_calls, std::array<Address,1>{reinterpret_cast<Address>(terrain_box)});
    const bool ready = supported_build && terrain_slot(true) && set_call(terrain_calls[0], true);
    if (!ready) { set_call(terrain_calls[0], false); terrain_slot(false); }
    terrain_logged_range.store(false);
    terrain_enabled.store(ready, std::memory_order_release);
    ACO_LOG("rig terrain tiles: selected terrain gather %s", ready ? "armed" : "skipped");
  } else {
    terrain_enabled.store(false, std::memory_order_release);
    set_call(terrain_calls[0], false);
    terrain_slot(false);
    ACO_LOG("rig terrain tiles: components=%u owner_skips=%u alias_skips=%u range_skips=%u "
            "lens_skips=%u plans=%u last_clip=%g..%g primary=%llu stock_out=%llu optical_added=%llu "
            "other=%llu restored=%d", terrain_components.exchange(0), terrain_owner_skips.exchange(0),
            terrain_alias_skips.exchange(0), terrain_range_skips.exchange(0), terrain_lens_skips.exchange(0),
            terrain_plans.exchange(0), double(terrain_near.load()), double(terrain_far.load()),
            (unsigned long long)terrain_boxes.exchange(0), (unsigned long long)terrain_out.exchange(0),
            (unsigned long long)terrain_added.exchange(0), (unsigned long long)terrain_aux.exchange(0),
            !terrain_calls[0].installed && !terrain_slot_installed);
  }
}
// The mesh and impostor gathers share af3f60. It tests resident child sectors
// against a pass bitmap, distance and finally the view's frustum. Only the last
// test needs the optical union. The other native consumers include shadow passes.
namespace sector {
constexpr Address kMeshGather = 0xb029e0, kImpostorGather = 0xb5c3c0;
constexpr Address kMeshVtable = 0x35c2428, kImpostorVtable = 0x35c2ca8;
using Gather = void (*)(Address, Address, Address, Address, Address, Address, Address);
std::array<ClassifierCall, 1> classifier{{{0xaf4238, static_cast<LONG64>(0xb48b48ffe29f13e8ULL)}}};
std::atomic<unsigned> generation{}, calls{}, additions{};
std::atomic<bool> enabled{};
bool mesh_installed{}, impostor_installed{};

struct Scope {
  Address view{};
  unsigned frame{}, generation{};
};
thread_local const Scope* current{};

template<Address Method, Address Vtable>
void gather(Address proxy, Address context, Address filter, Address variant, Address pass,
            Address metadata, Address output) {
  const auto original = reinterpret_cast<Gather>(image + Method);
  Scope scope{};
  if (enabled.load(std::memory_order_acquire) && rig::sector_visibility()) {
    unsigned cascade{}, role{};
    const Address descriptor = ptr(image + 0x4c23d88);
    const Address view = ptr(context + 0x38);
    const Address record = ptr(metadata) & ~Address(7);
    if (descriptor && view && ptr(descriptor + 0x5c0) == view && ptr(view + 0x5398) == descriptor &&
        ptr(proxy) == image + Vtable && record && ptr(record) && (ptr(record + 8) & ~Address(1)) == proxy &&
        read(context + 0x5e4, cascade) && cascade >= 4 && read(context + 0x4c, role) && (role == 2 || role == 3)) {
      scope.view = view;
      scope.frame = *reinterpret_cast<const volatile unsigned*>(image + 0x48bdd38);
      scope.generation = generation.load(std::memory_order_acquire);
    }
  }
  // A nested auxiliary gather must conceal its caller's otherwise eligible scope.
  const Scope* previous = current;
  current = scope.view ? &scope : nullptr;
  original(proxy, context, filter, variant, pass, metadata, output);
  current = previous;
}

int box(const Volume* stock, const void* lo, const void* hi, unsigned char* hint) {
  const auto original = reinterpret_cast<BoxTest>(image + kBoxTest);
  const int result = original(stock, lo, hi, hint);
  const Scope* scope = current;
  if (result != 2 || !scope || !enabled.load(std::memory_order_acquire) || !rig::sector_visibility() ||
      reinterpret_cast<Address>(stock) != scope->view + 0xd0) return result;
  const auto* plan = rig_visibility_primary_plan(scope->view, scope->frame);
  if (!plan || generation.load(std::memory_order_acquire) != scope->generation) return result;
  calls.fetch_add(1, std::memory_order_relaxed);
  for (unsigned i = 0; i < plan->count; ++i) {
    unsigned char optical_hint{};
    const int optical = original(&plan->optical[i], lo, hi, &optical_hint);
    if ((optical & 1) != 0 && rig::sector_visibility() &&
        generation.load(std::memory_order_acquire) == scope->generation) {
      additions.fetch_add(1, std::memory_order_relaxed);
      return optical;
    }
  }
  return result;
}

bool supported_sector() {
  const unsigned char render_pass[]{0x41,0xb9,0x28,0x18,0,0,0x41,0xba,0x88,0x18,0,0};
  const unsigned char cascade[]{0x8b,0x85,0xe4,5,0,0,0x88,0x8c,0x24,0xd0};
  const unsigned char primary_plane[]{0x48,0x8d,0x82,0xd0,0,0,0,0x48,0x89,0x44,0x24,0x30};
  const unsigned char child_test[]{0x48,0x8b,0xd5,0xe8,0x13,0x9f,0xe2,0xff};
  return supported_image() && bytes(0xaf4056, render_pass) && bytes(0xaf4071, cascade) &&
         bytes(0xaf40ad, primary_plane) && bytes(0xaf4235, child_test) &&
         ptr(image + kMeshVtable + 0x48) == image + kMeshGather &&
         ptr(image + kImpostorVtable + 0x48) == image + kImpostorGather;
}

template<Address Method, Address Vtable>
bool set_gather(bool install, bool& installed) {
  if (installed == install) return true;
  auto** slot = reinterpret_cast<void**>(image + Vtable + 0x48);
  auto* original = reinterpret_cast<void*>(image + Method);
  auto* hook = reinterpret_cast<void*>(gather<Method, Vtable>);
  void* expected = install ? original : hook;
  DWORD old{}, ignored{};
  if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &old)) return false;
  const bool ok = InterlockedCompareExchangePointer(slot, install ? hook : original, expected) == expected;
  VirtualProtect(slot, sizeof(*slot), old, &ignored);
  if (ok) installed = install;
  return ok;
}
void restore() {
  set_call(classifier[0], false);
  set_gather<kMeshGather, kMeshVtable>(false, mesh_installed);
  set_gather<kImpostorGather, kImpostorVtable>(false, impostor_installed);
}
void on_present() {
  static bool requested{};
  const bool request = rig::native_visibility() && rig::sector_visibility();
  if (request == requested) {
    if (!request) restore();
    return;
  }
  requested = request;
  generation.fetch_add(1, std::memory_order_acq_rel);
  if (request) {
    static const bool supported = lab_active() && supported_sector() &&
        prepare_calls(classifier, std::array<Address,1>{reinterpret_cast<Address>(box)});
    const bool ready = supported && set_gather<kMeshGather, kMeshVtable>(true, mesh_installed) &&
        set_gather<kImpostorGather, kImpostorVtable>(true, impostor_installed) && set_call(classifier[0], true);
    if (!ready) restore();
    enabled.store(ready, std::memory_order_release);
    ACO_LOG("rig sectors: selected mesh and impostor gathers %s", ready ? "armed" : "skipped");
  } else {
    enabled.store(false, std::memory_order_release);
    restore();
    ACO_LOG("rig sectors: checked=%u optical_added=%u restored=%d", calls.exchange(0),
            additions.exchange(0), !classifier[0].installed && !mesh_installed && !impostor_installed);
  }
}
}  // namespace sector

// R33 showed the ordinary Splash display builder holding live sprites while its
// last AABB test dropped the completed index list when gameplay faced away.
namespace splash {
constexpr Address kBuild = 0xb51c00, kBuilderVtable = 0x35c33d8;
using Build = unsigned (*)(Address, unsigned, Address, Address, Address, bool, bool, Address, Address);
std::array<ClassifierCall, 2> sites{{{0xb87189, static_cast<LONG64>(0x8b48fffcaa72e820ULL)},
                                     {0xb52279, static_cast<LONG64>(0xf883ffdcbed2e840ULL)}}};
std::atomic<unsigned> generation{}, rechecked{}, added{};
std::atomic<bool> enabled{};
struct Scope { Address camera; unsigned generation; };
thread_local const Scope* current{};

unsigned build(Address emitters, unsigned reserve, Address camera, Address scratch, Address fade,
               bool bounds, bool alpha, Address offset_a, Address offset_b) {
  const Scope scope{camera, generation.load(std::memory_order_acquire)};
  struct RestoreScope {
    const Scope* previous;
    ~RestoreScope() { current = previous; }
  } restore{current};
  // The ordinary b87080 callback supplies receiver+0x4a as its first argument.
  // Other consumers of b51c00 must never inherit this callback's camera.
  current = bounds && enabled.load(std::memory_order_acquire) && rig::splash_visibility() &&
      camera && ptr(emitters - 0x4a) == image + kBuilderVtable ? &scope : nullptr;
  return reinterpret_cast<Build>(image + kBuild)(
      emitters, reserve, camera, scratch, fade, bounds, alpha, offset_a, offset_b);
}

struct PlanCache {
  Address camera{}, view{};
  unsigned frame{}, generation{};
  uint64_t revision{};
  bool valid{};
  alignas(16) rig::VisibilityPlan plan{};
};
thread_local PlanCache plan_cache{};
int box(const Volume* stock, const void* lower, const void* upper, unsigned char* hint) {
  const auto original = reinterpret_cast<BoxTest>(image + kBoxTest);
  const int result = original(stock, lower, upper, hint);
  const Scope* scope = current;
  if (result != 2 || !scope || Address(stock) != scope->camera + 0x460) return result;
  const auto& lo = *static_cast<const rig::Vec*>(lower);
  const auto& hi = *static_cast<const rig::Vec*>(upper);
  // The builder also tests its inverted accumulator when no sprite survived.
  if (!(lo.x <= hi.x && lo.y <= hi.y && lo.z <= hi.z &&
        std::isfinite(lo.x) && std::isfinite(lo.y) && std::isfinite(lo.z) &&
        std::isfinite(hi.x) && std::isfinite(hi.y) && std::isfinite(hi.z))) return result;
  const Address camera = scope->camera;
  if (!rig::splash_visibility() || camera != *reinterpret_cast<const volatile Address*>(image + 0x4c23d88))
    return result;
  const unsigned frame = *reinterpret_cast<const volatile unsigned*>(image + 0x48bdd38);
  const uint64_t revision = rig::visibility_lens_revision();
  auto& cache = plan_cache;
  const Address view = ptr(camera + 0x5c0);
  if (!view || ptr(view + 0x5398) != camera || std::memcmp(stock, reinterpret_cast<const void*>(view + 0xd0), sizeof(Volume)))
    return result;
  if (!cache.valid || cache.frame != frame || cache.camera != camera || cache.view != view ||
      cache.generation != scope->generation || cache.revision != revision ||
      std::memcmp(stock, &cache.plan.gameplay, sizeof(Volume)) != 0) {
    cache.frame = frame;
    cache.camera = camera;
    cache.view = view;
    cache.generation = scope->generation;
    cache.revision = revision;
    cache.valid = rig_visibility_splash_plan(view, camera, stock->planes, cache.plan);
  }
  if (!cache.valid) return result;
  rechecked.fetch_add(1, std::memory_order_relaxed);
  for (unsigned i = 0; i < cache.plan.count; ++i) {
    unsigned char optical_hint{};
    const int optical = original(&cache.plan.optical[i], lower, upper, &optical_hint);
    if ((optical == 1 || optical == 3) && rig::splash_visibility() && enabled.load(std::memory_order_acquire) &&
        generation.load(std::memory_order_acquire) == scope->generation && rig::visibility_lens_revision() == revision &&
        camera == *reinterpret_cast<const volatile Address*>(image + 0x4c23d88)) {
      added.fetch_add(1, std::memory_order_relaxed);
      return optical;
    }
  }
  return result;
}

bool supported_splash() {
  const unsigned char builder[]{0x49,0x8d,0x4e,0x4a,0x48,0x89,0x44,0x24,0x20,0xe8,0x72,0xaa,0xfc,0xff};
  const unsigned char count[]{0x41,0x89,0x46,0x44,0x85,0xc0,0x74,0x25};
  const unsigned char camera_planes[]{0x41,0x0f,0x14,0xdc,0x49,0x8d,0x8e,0x60,4,0,0,0x41,0x0f,0x14,0xd1};
  const unsigned char last_box[]{0x0f,0x29,0x5c,0x24,0x40,0xe8,0xd2,0xbe,0xdc,0xff,0x83,0xf8,2,
                                 0x75,4,0x33,0xc0,0xeb,6,0x48,0x8b,3,0x8b,0x40,8};
  const unsigned char classifier[]{0x48,0x89,0x5c,0x24,8,0x57,0x48,0x83,0xec,0x20,0x0f,0x28,5,0x9f,0xe1,0xc4,2};
  return supported_image() && ptr(image + kBuilderVtable + 0x20) == image + 0xb87080 &&
         bytes(0xb87180, builder) && bytes(0xb871a6, count) && bytes(0xb52230, camera_planes) &&
         bytes(0xb52274, last_box) && bytes(0x91e150, classifier);
}
void restore() {
  set_call(sites[1], false);
  set_call(sites[0], false);
}
void on_present() {
  static bool requested{};
  const bool request = rig::native_visibility() && rig::splash_visibility();
  if (requested == request) {
    if (!request) restore();
    return;
  }
  requested = request;
  generation.fetch_add(1, std::memory_order_acq_rel);
  if (request) {
    static const bool ready = lab_active() && supported_splash() &&
        prepare_calls(sites, std::array<Address,2>{Address(build), Address(box)});
    const bool installed = ready && set_call(sites[0], true) && set_call(sites[1], true);
    if (!installed) restore();
    enabled.store(installed, std::memory_order_release);
    ACO_LOG("rig splash: particle bounds %s", installed ? "armed" : "skipped");
  } else {
    enabled.store(false, std::memory_order_release);
    restore();
    ACO_LOG("rig splash: rechecked=%u optical_added=%u restored=%d", rechecked.exchange(0),
            added.exchange(0), !sites[0].installed && !sites[1].installed);
  }
}
}  // namespace splash

}  // namespace

void rig_water_visibility_on_present() {
  std::lock_guard lock(install_lock);
  terrain_on_present();
  sector::on_present();
  splash::on_present();
  const bool request = rig::native_visibility() && rig::water_visibility_probe();
  static bool requested{};
  if (request == requested) {
    if (!request) for (auto& call : calls) set_call(call, false);
    return;
  }
  requested = request;
  if (request) {
    static const bool supported_build = lab_active() && supported() &&
        prepare_calls(calls, std::array<Address,2>{reinterpret_cast<Address>(water_box), reinterpret_cast<Address>(water_shape)});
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

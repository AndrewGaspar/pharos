#include "stereo/eye_width.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>

#include "core/lab.h"
#include "core/log.h"
#include "head/camera.h"
#include "stereo/stereo.h"

namespace aco {
namespace {
using Address = uintptr_t;

// ACOrigins 1.62 (RVAs; docs/ENGINE_NOTES.md, "The render size is per axis inside the engine").
//
// The camera builder 0xa8f4a0 has the camera in r13 and ends with a call to 0xa8eec0, which writes the rects:
//   a8f6f2  e8 c9 f7 ff ff             call 0xa8eec0
//   a8f6f7  4c 8d 9c 24 10 01 00 00    lea r11, [rsp+0x110]     ; becomes: call stub; nop
//
// The fog's light masks build a projection of their own, with the render size's shape for its aspect:
//   170a2f7  f3 0f 10 80 bc 02 00 00   movss xmm0, [rax+0x2bc]  ; becomes: movss xmm0, [rax+0x304], the camera's aspect
//   170a2ff  0f 56 d9                  orps xmm3, xmm1
//   170a302  f3 0f 5e 80 c0 02 00 00   divss xmm0, [rax+0x2c0]  ; becomes: nop
// With whole eyes that is the same number, but for the rounding of the render size.
constexpr Address kBuilt = 0xa8f6f2, kBuiltPatch = 0xa8f6f7, kMasks = 0x170a2f7;
constexpr uint8_t kBuiltCode[] = {0xe8, 0xc9, 0xf7, 0xff, 0xff, 0x4c, 0x8d, 0x9c, 0x24, 0x10, 0x01, 0x00, 0x00};
constexpr uint8_t kMasksCode[] = {0xf3, 0x0f, 0x10, 0x80, 0xbc, 0x02, 0x00, 0x00, 0x0f, 0x56, 0xd9,
                                  0xf3, 0x0f, 0x5e, 0x80, 0xc0, 0x02, 0x00, 0x00};
constexpr uint8_t kMasksPatch[] = {0xf3, 0x0f, 0x10, 0x80, 0x04, 0x03, 0x00, 0x00, 0x0f, 0x56, 0xd9,
                                   0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00};
static_assert(sizeof(kMasksCode) == sizeof(kMasksPatch));
// The world's cameras; the first is the main one (0xa4991b and 0x92dd9c take it from there too).
constexpr Address kWorldRoot = 0x49af518, kList = 0x18, kCount = 0x20;  // count << 17
constexpr Address kScaleX = 0x298, kRenderWidth = 0x2bc, kOutputWidth = 0x2cc;  // in a camera, floats

const Address image = reinterpret_cast<Address>(GetModuleHandleW(nullptr));
const char* g_why = "not tried";
std::atomic<bool> g_ready{false};
std::atomic<uint32_t> g_halved{0}, g_others{0};  // cameras built while `width` was in effect
std::atomic<uint32_t> g_from{0}, g_to{0};        // the last halved width, before and after

// The last frames' jitter, for the lab: as drawn (clip space) and as the upscaler was told (pixels). The two may be
// some frames apart, since the engine records ahead.
struct Jitter { float drawn[2]; unsigned size[2]; float told[2]; };
std::mutex g_jitter_mutex;
Jitter g_jitter[24]{};
unsigned g_jitters = 0;
float g_drawn[2]{};

template <typename T>
T& at(Address a) { return *reinterpret_cast<T*>(a); }

// After every build of a camera, on the engine's job threads. The builder writes both values anew each time, so
// there is nothing to undo when `width` ends.
void built(Address camera) {
  if (stereo_eye_size() != EyeSize::width) return;
  const Address root = at<Address>(image + kWorldRoot);
  if (!root || !(at<uint32_t>(root + kCount) >> 17)) return;
  // With the head window the renderer has a copy of the main camera (head/camera.cpp).
  if (at<Address>(at<Address>(root + kList)) != head_camera_original(camera)) {
    g_others.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  float& width = at<float>(camera + kRenderWidth);
  const float output = at<float>(camera + kOutputWidth);
  if (!(width >= 16 && width <= 32768 && output > 0)) return;
  const uint32_t from = uint32_t(width), to = (from / 2 + 1) & ~1u;  // even, as the builder rounds
  width = float(to);
  at<float>(camera + kScaleX) = width / output;
  g_halved.fetch_add(1, std::memory_order_relaxed);
  g_to.store(to, std::memory_order_relaxed);
  if (g_from.exchange(from, std::memory_order_relaxed) != from) ACO_LOG("eye width: the game renders %u of %u pixels across", to, from);
}

bool same(Address rva, const uint8_t* code, size_t size) {
  MEMORY_BASIC_INFORMATION m{};
  const Address p = image + rva;
  if (!VirtualQuery(reinterpret_cast<void*>(p), &m, sizeof(m)) || m.State != MEM_COMMIT || (m.Protect & (PAGE_NOACCESS | PAGE_GUARD)) ||
      p + size > reinterpret_cast<Address>(m.BaseAddress) + m.RegionSize)
    return false;
  return !std::memcmp(reinterpret_cast<void*>(p), code, size);
}

// A page that a near call from `from` reaches.
uint8_t* page_near(Address from) {
  for (Address a = (from & ~Address(0xffff)) - 0x10000; a > from - 0x70000000; a -= 0x10000)
    if (void* p = VirtualAlloc(reinterpret_cast<void*>(a), 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE)) return static_cast<uint8_t*>(p);
  return nullptr;
}

const char* install() {
  if (!same(kBuilt, kBuiltCode, sizeof(kBuiltCode))) return "the camera's code differs from Origins 1.62";
  if (!same(kMasks, kMasksCode, sizeof(kMasksCode))) return "the fog's code differs from Origins 1.62";
  uint8_t* const page = page_near(image + kBuiltPatch);
  if (!page) return "no page within reach of the code";
  // rsp is 8 past a multiple of 16 on entry, as in any function.
  uint8_t* p = page;
  auto put = [&](std::initializer_list<uint8_t> bytes) { for (uint8_t b : bytes) *p++ = b; };
  put({0x50});                                            // push rax: whatever the builder left there
  put({0x48, 0x83, 0xec, 0x20});                          // sub rsp, 0x20
  put({0x4c, 0x89, 0xe9});                                // mov rcx, r13
  put({0x48, 0xb8});                                      // mov rax, built
  void (*const function)(Address) = built;
  std::memcpy(p, &function, 8), p += 8;
  put({0xff, 0xd0});                                      // call rax
  put({0x48, 0x83, 0xc4, 0x20});                          // add rsp, 0x20
  put({0x58});                                            // pop rax
  put({0x4c, 0x8d, 0x9c, 0x24, 0x18, 0x01, 0x00, 0x00});  // lea r11, [rsp+0x118]: the caller's rsp+0x110
  put({0xc3});                                            // ret
  FlushInstructionCache(GetCurrentProcess(), page, size_t(p - page));

  uint8_t call[8] = {0xe8, 0, 0, 0, 0, 0x0f, 0x1f, 0x00};  // call stub; nop
  const int32_t reach = int32_t(int64_t(reinterpret_cast<Address>(page)) - int64_t(image + kBuiltPatch + 5));
  std::memcpy(call + 1, &reach, 4);
  // Both places are writable before either is written.
  void *const a = reinterpret_cast<void*>(image + kBuiltPatch), *const b = reinterpret_cast<void*>(image + kMasks);
  DWORD was_a = 0, was_b = 0, unused = 0;
  if (!VirtualProtect(a, sizeof(call), PAGE_EXECUTE_READWRITE, &was_a)) return "VirtualProtect failed";
  if (!VirtualProtect(b, sizeof(kMasksPatch), PAGE_EXECUTE_READWRITE, &was_b)) {
    VirtualProtect(a, sizeof(call), was_a, &unused);
    return "VirtualProtect failed";
  }
  std::memcpy(b, kMasksPatch, sizeof(kMasksPatch));
  std::memcpy(a, call, sizeof(call));
  VirtualProtect(b, sizeof(kMasksPatch), was_b, &unused);
  VirtualProtect(a, sizeof(call), was_a, &unused);
  FlushInstructionCache(GetCurrentProcess(), b, sizeof(kMasksPatch));
  FlushInstructionCache(GetCurrentProcess(), a, sizeof(call));
  return nullptr;
}
}  // namespace

void eye_width_drawn(float x, float y) {
  // Passes that aren't jittered use the camera too.
  if (std::fabs(x) + std::fabs(y) < 1e-6f) return;
  std::lock_guard lock(g_jitter_mutex);
  g_drawn[0] = x, g_drawn[1] = y;
}

void eye_width_told(unsigned width, unsigned height, float x, float y) {
  std::lock_guard lock(g_jitter_mutex);
  g_jitter[g_jitters++ % std::size(g_jitter)] = {{g_drawn[0], g_drawn[1]}, {width, height}, {x, y}};
}

bool eye_width_ready() { return g_ready.load(std::memory_order_relaxed); }

void eye_width_init() {
  // Only here can the bytes be replaced without a thread of the game running through them.
  const char* const bad = install();
  g_why = bad ? bad : "installed";
  g_ready.store(!bad);
  ACO_LOG("eye width: %s%s", g_why, bad ? ": [stereo] eye_size=width and auto draw whole eyes" : "");
  if (!lab_active()) return;
  // eyewidth: whether the patch is in, and what it did.
  lab_verb("eyewidth", [](const std::vector<std::string>&, bool&) -> std::string {
    char s[320];
    snprintf(s, sizeof(s), "{\"ready\":%s,\"why\":\"%s\",\"on\":%s,\"halved\":%u,\"other_cameras\":%u,\"from\":%u,\"to\":%u,\"jitter\":[",
             eye_width_ready() ? "true" : "false", g_why, stereo_eye_size() == EyeSize::width ? "true" : "false", g_halved.load(),
             g_others.load(), g_from.load(), g_to.load());
    std::string all = s;
    std::lock_guard lock(g_jitter_mutex);
    constexpr unsigned n = std::size(g_jitter);
    for (unsigned i = g_jitters > n ? g_jitters - n : 0, first = i; i < g_jitters; ++i) {  // oldest first
      const Jitter& j = g_jitter[i % n];
      snprintf(s, sizeof(s), "%s[%.7f,%.7f,%u,%u,%.5f,%.5f]", i == first ? "" : ",", j.drawn[0], j.drawn[1], j.size[0], j.size[1], j.told[0], j.told[1]);
      all += s;
    }
    return all + "]}";
  });
}
}  // namespace aco

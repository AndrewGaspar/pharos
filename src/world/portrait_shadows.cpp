#include "world/portrait_shadows.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "core/config.h"
#include "core/d3d11_title.h"
#include "core/lab.h"
#include "core/log.h"

namespace aco {
namespace {

// ---- Odyssey 1.5.6 (RVAs; docs/ENGINE_NOTES.md, "Odyssey: sun shadow distance follows the frame's
// aspect", has how each was found) ------------------------------------------------------------------
// In the engine function that fills a view's info each frame (engine code, not the protector's
// sections), rdi = the view info, rax = the camera:
//   1956ad7  48 8b 03              mov rax, [rbx]
//   1956ada  8b 88 fc 02 00 00     mov ecx, [rax+0x2fc]     ; the camera's aspect (width / height)
//   1956ae0  89 4f 28              mov [rdi+0x28], ecx      ; -> view info +0x28
//   1956ae3  48 8b 03              mov rax, [rbx]
// The sun shadow setup reads view info +0x28 and scales its cascade splits by (16/9) / aspect (live,
// touch-dt r82). The 9 bytes at 1956ada become a jump to a stub that does the same two moves and then,
// if the patch is on and 0 < aspect < 1, stores 16/9 instead. rcx and the flags are dead after
// 1956ae3 (rcx is reloaded at 1956ae6, the flags are next set at 1956b28).
constexpr uintptr_t kSigRva = 0x1956ad7;
constexpr uint8_t kSig[] = {0x48, 0x8b, 0x03, 0x8b, 0x88, 0xfc, 0x02, 0x00, 0x00, 0x89, 0x4f, 0x28, 0x48, 0x8b, 0x03};
constexpr uintptr_t kPatchRva = 0x1956ada, kResumeRva = 0x1956ae3;
constexpr size_t kPatchLen = kResumeRva - kPatchRva;  // 9
constexpr uintptr_t kEngineCodeEnd = 0x4036000;  // the image's first section: ordinary engine code
constexpr uint32_t kOne = 0x3f800000;             // 1.0f
constexpr uint32_t kWide = 0x3fe38e39;            // 16/9

// The stub's data, read by the stub through rip-relative operands.
struct StubData {
  volatile uint8_t on;          // [touch] portrait_shadows=wide
  uint8_t pad[3];
  volatile uint32_t rewrites;   // views whose aspect the stub replaced (diagnostics)
};

uint8_t* g_stub = nullptr;
StubData* g_data = nullptr;
bool g_installed = false;
const char* g_why = "not tried";

uintptr_t base() { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }

bool readable(uintptr_t p, size_t n) {
  MEMORY_BASIC_INFORMATION mbi{};
  if (!p || !VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi))) return false;
  if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
  return p + n <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
}

// A page within 2 GB below `t` (rel32 reach), as walk_to's patch_entry finds one.
uint8_t* alloc_near(uintptr_t t) {
  for (uintptr_t a = (t & ~uintptr_t(0xffff)) - 0x10000; a > t - 0x70000000; a -= 0x10000)
    if (void* p = VirtualAlloc(reinterpret_cast<void*>(a), 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE))
      return static_cast<uint8_t*>(p);
  return nullptr;
}

struct Asm {
  uint8_t* p;
  uint8_t* at() const { return p; }
  void b(std::initializer_list<uint8_t> bytes) {
    for (uint8_t x : bytes) *p++ = x;
  }
  void d32(uint32_t v) { memcpy(p, &v, 4), p += 4; }
  // A rip-relative disp32 to `target`, for an operand that `tail` more bytes follow.
  void rip(const void* target, int tail) {
    const int64_t rel = reinterpret_cast<intptr_t>(target) - reinterpret_cast<intptr_t>(p + 4 + tail);
    d32(uint32_t(int32_t(rel)));
  }
};

bool install() {
  const uintptr_t b = base();
  if (!readable(b + kSigRva, sizeof(kSig)) || memcmp(reinterpret_cast<void*>(b + kSigRva), kSig, sizeof(kSig))) {
    g_why = "the view-info code differs from Odyssey 1.5.6";
    return false;
  }
  static_assert(kResumeRva < kEngineCodeEnd);
  uint8_t* page = alloc_near(b + kPatchRva);
  if (!page) {
    g_why = "no page within reach of the code";
    return false;
  }
  g_data = reinterpret_cast<StubData*>(page + 0x800);
  g_data->on = config().touch_portrait_shadows ? 1 : 0;
  g_data->rewrites = 0;
  g_stub = page;
  Asm a{page};
  a.b({0x8b, 0x88, 0xfc, 0x02, 0x00, 0x00});  // mov ecx, [rax+0x2fc]
  a.b({0x89, 0x4f, 0x28});                    // mov [rdi+0x28], ecx
  a.b({0x80, 0x3d}), a.rip(const_cast<uint8_t*>(&g_data->on), 1), a.b({0x00});  // cmp byte [on], 0
  a.b({0x74}); uint8_t* j1 = a.at(); a.b({0x00});                                // je done
  a.b({0x85, 0xc9});                                                             // test ecx, ecx
  a.b({0x74}); uint8_t* j2 = a.at(); a.b({0x00});                                // je done (0)
  a.b({0x81, 0xf9}), a.d32(kOne);                                                // cmp ecx, 1.0f
  a.b({0x73}); uint8_t* j3 = a.at(); a.b({0x00});                                // jae done (>= 1, negative, NaN)
  a.b({0xc7, 0x47, 0x28}), a.d32(kWide);                                         // mov dword [rdi+0x28], 16/9
  a.b({0xff, 0x05}), a.rip(const_cast<uint32_t*>(&g_data->rewrites), 0);         // inc dword [rewrites]
  uint8_t* done = a.at();
  for (uint8_t* j : {j1, j2, j3}) *j = uint8_t(done - (j + 1));
  a.b({0xe9}), a.rip(reinterpret_cast<void*>(b + kResumeRva), 0);               // jmp back
  FlushInstructionCache(GetCurrentProcess(), page, size_t(a.at() - page));

  const int64_t rel = int64_t(reinterpret_cast<uintptr_t>(page)) - int64_t(b + kPatchRva + 5);
  if (rel < INT32_MIN || rel > INT32_MAX) {
    g_why = "the stub is out of reach";
    return false;
  }
  uint8_t patch[kPatchLen] = {0xe9, 0, 0, 0, 0, 0x0f, 0x1f, 0x40, 0x00};  // jmp stub; nop dword [rax+0]
  const int32_t r32 = int32_t(rel);
  memcpy(patch + 1, &r32, 4);
  void* target = reinterpret_cast<void*>(b + kPatchRva);
  DWORD old;
  if (!VirtualProtect(target, kPatchLen, PAGE_EXECUTE_READWRITE, &old)) {
    g_why = "VirtualProtect failed";
    return false;
  }
  memcpy(target, patch, kPatchLen);
  VirtualProtect(target, kPatchLen, old, &old);
  FlushInstructionCache(GetCurrentProcess(), target, kPatchLen);
  g_why = "installed";
  return true;
}

std::string status_json() {
  char s[256];
  snprintf(s, sizeof(s), "{\"installed\":%d,\"why\":\"%s\",\"on\":%d,\"config\":%d,\"rewrites\":%u}", g_installed, g_why,
           g_data ? int(g_data->on) : 0, int(config().touch_portrait_shadows), g_data ? unsigned(g_data->rewrites) : 0u);
  return s;
}

}  // namespace

void portrait_shadows_init() {
  if (title::origins) return;
  // The patch goes in before the game's render thread runs this code: DLL attach is the only time
  // the 9 bytes can be replaced without a thread executing them halfway.
  g_installed = install();
  ACO_LOG("portrait shadows: %s%s", g_why,
          g_installed ? (config().touch_portrait_shadows ? " (on: a frame narrower than square gets 16:9's sun shadow distance)"
                                                          : " (off: [touch] portrait_shadows=game)")
                      : ": portrait frames keep Odyssey's own sun shadow distance");
  if (!lab_active()) return;
  // shadows [on|off]: the patch's state, or switch it for this session (the ini's value returns on reload).
  lab_verb("shadows", [](const std::vector<std::string>& a, bool& ok) -> std::string {
    if (!a.empty()) {
      if (!g_data) return lab_error(ok, "not installed");
      if (a[0] == "on") g_data->on = 1;
      else if (a[0] == "off") g_data->on = 0;
      else return lab_error(ok, "shadows [on|off]");
    }
    return status_json();
  });
}

void portrait_shadows_on_present() {
  if (!g_data) return;
  static bool last = config().touch_portrait_shadows;
  const bool want = config().touch_portrait_shadows;
  if (want != last) {
    last = want;
    g_data->on = want ? 1 : 0;
    ACO_LOG("portrait shadows: %s", want ? "on" : "off ([touch] portrait_shadows=game)");
  }
}

}  // namespace aco

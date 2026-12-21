// Syndicate's cloth simulation rate (docs/GASLIGHT.md, "Cloth simulation rate").
//
// MotionCloth steps each cloth with a fixed interval picked by its LOD: 1/30, 1/20, 1/15 or 1/10 s,
// whatever the frame rate, and the drawn cloth is not interpolated. The same code has a switch of the
// game's own: with it on, and a frame shorter than 1/30 s, the intervals scale to the frame time
// (1, 1.5, 2 and 3 frames; never under 5 ms for the nearest). The switch is one byte of a heap
// object that the game sets at startup from AC.ini [Options] FlexibleMotionSimulationFPS (patch 1.31;
// off when the key is missing), and no other code of the image reads it (static). [cloth] mode=render
// turns it on live; mode=game puts AC.ini's value back. Gaslight writes only that byte.
#include "ports/gaslight_cloth.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "core/lab.h"
#include "core/log.h"
#include "ports/anvil11_config.h"

namespace gaslight_cloth {
namespace {

constexpr uintptr_t kGetter = 0x178ec60;    // mov rax, [options]; ret
constexpr uintptr_t kStepUse = 0x1ae36cb;   // call getter; cmp byte [rax+0x418], 1; jne; ... comiss dt, 1/30
constexpr uintptr_t kStepTable = 0x1ae35a2; // mov dword [rsp+0x30], 1/30
constexpr size_t kSwitch = 0x418;
constexpr uintptr_t kComponentVtable = 0x2ceb910;  // MotionClothComponent (lab probe only)

uintptr_t g_base = 0;
bool g_ok = false;
uint8_t* g_options = nullptr;  // the object the switch was last written in
uint8_t g_original = 0;
unsigned g_gen = ~0u;
bool g_render = false;

// Checked by the kernel, so a freed page is an error and not a crash.
bool peek(uintptr_t a, void* out, size_t n) {
  SIZE_T got = 0;
  return a && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(a), out, n, &got) && got == n;
}
template <typename T>
bool peek(uintptr_t a, T& out) {
  return peek(a, &out, sizeof(T));
}

bool verify() {
  uint8_t getter[8], use[14], table[8];
  if (!peek(g_base + kGetter, getter) || !peek(g_base + kStepUse, use) || !peek(g_base + kStepTable, table)) return false;
  static const uint8_t want_table[8] = {0xc7, 0x44, 0x24, 0x30, 0x89, 0x88, 0x08, 0x3d};
  static const uint8_t want_use[9] = {0x80, 0xb8, 0x18, 0x04, 0x00, 0x00, 0x01, 0x75, 0x34};
  int32_t call = 0;
  memcpy(&call, use + 1, 4);
  return getter[0] == 0x48 && getter[1] == 0x8b && getter[2] == 0x05 && getter[7] == 0xc3 && use[0] == 0xe8 &&
         kStepUse + 5 + call == kGetter && !memcmp(use + 5, want_use, sizeof(want_use)) &&
         !memcmp(table, want_table, sizeof(want_table));
}

uint8_t* options() {
  int32_t d = 0;
  uintptr_t object = 0;
  uint8_t value = 0;
  if (!peek(g_base + kGetter + 3, d) || !peek(g_base + kGetter + 7 + d, object) || !peek(object + kSwitch, value) ||
      value > 1)
    return nullptr;
  return reinterpret_cast<uint8_t*>(object);
}

// ---- lab probe: how many steps each cloth takes per rendered frame ----
struct Sample {
  uint32_t frame;
  uintptr_t cloth;
  float now, last, step;
  int lod;
};
std::atomic<int> g_probe{0};
std::vector<uintptr_t> g_components;
std::vector<Sample> g_samples;
uint32_t g_frame = 0;
bool g_probing = false;

void find_components() {
  g_components.clear();
  const uintptr_t want = g_base + kComponentVtable;
  std::vector<uint8_t> buf;
  MEMORY_BASIC_INFORMATION m{};
  for (uintptr_t a = 0x10000; a < 0x7fff00000000 && VirtualQuery(reinterpret_cast<void*>(a), &m, sizeof(m));
       a = reinterpret_cast<uintptr_t>(m.BaseAddress) + m.RegionSize) {
    if (m.State != MEM_COMMIT || m.Type != MEM_PRIVATE || (m.Protect & 0xff) != PAGE_READWRITE || (m.Protect & PAGE_GUARD))
      continue;
    const uintptr_t begin = reinterpret_cast<uintptr_t>(m.BaseAddress);
    for (size_t off = 0; off < m.RegionSize; off += 1 << 20) {
      buf.resize(std::min<size_t>(m.RegionSize - off, 1 << 20));
      if (!peek(begin + off, buf.data(), buf.size())) continue;
      for (size_t i = 0; i + 8 <= buf.size(); i += 16)
        if (!memcmp(buf.data() + i, &want, 8)) g_components.push_back(begin + off + i);
    }
  }
}

void sample() {
  for (const uintptr_t c : g_components) {
    uintptr_t vt = 0, list = 0;
    uint16_t count = 0;
    float now = 0;
    if (!peek(c, vt) || vt != g_base + kComponentVtable || !peek(c + 0x370, list) || !peek(c + 0x37a, count) ||
        !peek(c + 0x2f8, now) || count > 64)
      continue;
    for (unsigned i = 0; i < count; ++i) {
      uintptr_t inst = 0, cloth = 0, owner = 0;
      Sample s{g_frame, 0, now, 0, 0, -1};
      uint16_t lod = 0;
      if (!peek(list + 8 * i, inst) || !peek(inst + 8, cloth) || !peek(cloth + 0xa4, s.last) || !peek(cloth + 0xa8, s.step))
        continue;
      if (peek(inst + 0x10, owner) && peek(owner + 0x134, lod)) s.lod = std::min(lod & 7, 3);
      s.cloth = cloth;
      g_samples.push_back(s);
    }
  }
}

void write_samples() {
  const std::wstring path = aco::out_dir() + L"\\cloth-steps.csv";
  if (FILE* f = _wfopen(path.c_str(), L"w")) {
    fprintf(f, "frame,cloth,lod,now,last,step\n");
    for (const auto& s : g_samples)
      fprintf(f, "%u,%llx,%d,%.6f,%.6f,%.6f\n", s.frame, (unsigned long long)s.cloth, s.lod, s.now, s.last, s.step);
    fclose(f);
  }
  ACO_LOG("cloth: probe wrote %zu samples of %zu components", g_samples.size(), g_components.size());
}

}  // namespace

void init(uintptr_t base) {
  g_base = base;
  g_ok = verify();
  ACO_LOG("cloth: %s", g_ok ? "the game's frame-rate switch found" : "step code differs: [cloth] mode has no effect");
  // Lab: cloth probe [FRAMES] writes cloth-steps.csv in the run folder.
  aco::lab_verb("cloth", [](const std::vector<std::string>& args, bool& ok) -> std::string {
    if (!args.empty() && args[0] == "probe") {
      if (!g_ok || g_probe.load()) {
        ok = false;
        return "\"busy, or no cloth code\"";
      }
      g_probe = args.size() > 1 ? std::clamp(atoi(args[1].c_str()), 1, 2000) : 240;
    }
    const uint8_t* o = g_ok ? options() : nullptr;
    char b[160];
    snprintf(b, sizeof(b), "{\"ok\":%s,\"mode\":\"%s\",\"switch\":%d,\"probe\":%d,\"components\":%zu}", g_ok ? "true" : "false",
             g_render ? "render" : "game", o ? o[kSwitch] : -1, g_probe.load(), g_components.size());
    return b;
  });
}

void present() {
  if (!g_ok) return;
  ++g_frame;
  if (const unsigned gen = anvil11::config_generation(); gen != g_gen) {
    g_gen = gen;
    const std::string mode = anvil11::ini_read(L"cloth", L"mode", "game");
    const bool render = mode == "render";
    if (render != g_render) ACO_LOG("cloth: mode=%s", render ? "render (steps follow the frame rate)" : "game");
    g_render = render;
  }
  if (g_render) {
    // The game may replace its options object: look it up every frame.
    if (uint8_t* o = options()) {
      if (o != g_options) {
        g_options = o;
        g_original = o[kSwitch];
      }
      if (o[kSwitch] != 1) __atomic_store_n(o + kSwitch, uint8_t(1), __ATOMIC_RELAXED);
    }
  } else if (g_options) {
    if (options() == g_options) __atomic_store_n(g_options + kSwitch, g_original, __ATOMIC_RELAXED);
    g_options = nullptr;
  }
  if (const int left = g_probe.load(); left > 0) {
    if (!g_probing) {
      g_probing = true;
      g_samples.clear();
      find_components();
    }
    sample();
    if (left == 1) {
      write_samples();
      g_samples.clear();
      g_components.clear();
      g_probing = false;
    }
    g_probe = left - 1;
  }
}

}  // namespace gaslight_cloth

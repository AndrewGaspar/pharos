// The player camera's distance and field of view (docs/LUMIERE.md, "Camera distance").
//
// The gameplay camera sits on a curve: from yaw and pitch, an evaluator returns the yaw, the pitch and the
// distance to the character, and stores the vertical field of view. The game then handles collision and
// blending with those. The evaluator is reached through a table of {key, function} pairs in the game's
// writable data. [camera] distance / fov replace that one pointer with a wrapper that scales the results;
// at 100 % the game's own pointer is back. No code or constant of the game is patched. The class that
// blends two curves has the same table entry and calls this one for each, so only this one is wrapped.
// Cutscenes have cameras of their own.
#include "ports/anvil11_camera.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "core/lab.h"
#include "core/log.h"
#include "ports/anvil11_config.h"

namespace anvil11_camera {
namespace {

// out: yaw, pitch, distance (m). fov: vertical, radians. Returns out.
using Evaluate = float* (*)(float* out, void* self, float yaw, float pitch, void* a5, uint8_t a6, float* fov, void* a8,
                            void* a9);

uintptr_t g_base = 0;
Site g_site{};
std::atomic<Evaluate> g_game{nullptr};
std::atomic<float> g_distance{1.0f}, g_fov{1.0f};
std::atomic<float> g_last_distance{0}, g_last_fov{0};  // the game's, for the lab
std::atomic<uint64_t> g_calls{0};
unsigned g_gen = ~0u;
bool g_hooked = false, g_refused = false;

float* evaluate(float* out, void* self, float yaw, float pitch, void* a5, uint8_t a6, float* fov, void* a8, void* a9) {
  float* r = g_game.load(std::memory_order_acquire)(out, self, yaw, pitch, a5, a6, fov, a8, a9);
  g_calls.fetch_add(1, std::memory_order_relaxed);
  if (r) {
    g_last_distance.store(r[2], std::memory_order_relaxed);
    r[2] *= g_distance.load(std::memory_order_relaxed);
  }
  if (fov) {
    g_last_fov.store(*fov, std::memory_order_relaxed);
    *fov = std::min(*fov * g_fov.load(std::memory_order_relaxed), 2.0f);
  }
  return r;
}

template <typename T>
bool peek(uintptr_t a, T& out) {
  SIZE_T got = 0;
  return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(a), &out, sizeof(T), &got) && got == sizeof(T);
}

bool swap(uintptr_t from, uintptr_t to) {
  void** slot = reinterpret_cast<void**>(g_base + g_site.entry + 0x10);
  return InterlockedCompareExchangePointer(slot, reinterpret_cast<void*>(to), reinterpret_cast<void*>(from)) ==
         reinterpret_cast<void*>(from);
}

bool verify() {
  uint64_t key = 0;
  uintptr_t fn = 0;
  uint8_t code[sizeof(g_site.code)];
  MEMORY_BASIC_INFORMATION m{};
  return peek(g_base + g_site.entry, key) && key == g_site.key && peek(g_base + g_site.entry + 0x10, fn) &&
         fn == g_base + g_site.evaluator && peek(fn, code) && !memcmp(code, g_site.code, sizeof(code)) &&
         VirtualQuery(reinterpret_cast<void*>(g_base + g_site.entry), &m, sizeof(m)) &&
         (m.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY));
}

float percent(const wchar_t* key, int lo, int hi) {
  const std::string v = anvil11::ini_read(L"camera", key, "100");
  const int p = atoi(v.c_str());
  return p <= 0 ? 1.0f : std::clamp(p, lo, hi) / 100.0f;
}

}  // namespace

void init(uintptr_t base, const Site& site) {
  g_base = base;
  g_site = site;
  aco::lab_verb("camera", [](const std::vector<std::string>&, bool&) -> std::string {
    char b[220];
    snprintf(b, sizeof(b),
             "{\"hooked\":%s,\"distance\":%.2f,\"fov\":%.2f,\"calls\":%llu,\"game_distance\":%.3f,\"game_fov_deg\":%.2f}",
             g_hooked ? "true" : "false", g_distance.load(), g_fov.load(), (unsigned long long)g_calls.load(),
             g_last_distance.load(), g_last_fov.load() * 57.29578f);
    return b;
  });
}

void present() {
  const unsigned gen = anvil11::config_generation();
  if (gen == g_gen || !g_base) return;
  g_gen = gen;
  const float distance = percent(L"distance", 50, 250), fov = percent(L"fov", 60, 150);
  if (distance == g_distance.load() && fov == g_fov.load()) return;
  const bool want = distance != 1.0f || fov != 1.0f;
  if (want && !g_hooked) {
    if (g_refused) return;
    if (!verify()) {
      g_refused = true;
      ACO_LOG("camera: the game's camera table differs from the build this port knows: [camera] has no effect");
      return;
    }
    g_game.store(reinterpret_cast<Evaluate>(g_base + g_site.evaluator), std::memory_order_release);
    g_hooked = swap(g_base + g_site.evaluator, reinterpret_cast<uintptr_t>(&evaluate));
    if (!g_hooked) return;
  }
  g_distance = distance;
  g_fov = fov;
  if (!want && g_hooked) g_hooked = !swap(reinterpret_cast<uintptr_t>(&evaluate), g_base + g_site.evaluator);
  ACO_LOG("camera: distance %.0f %%, field of view %.0f %%%s", distance * 100, fov * 100, want ? "" : " (the game's)");
}

}  // namespace anvil11_camera

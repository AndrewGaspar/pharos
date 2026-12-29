#pragma once
#include <type_traits>

#include "core/hook.h"
#include "ports/anvil12_eyes.h"
#include "ports/anvil12_hook.h"
#include "ports/anvil12_newer.h"

namespace anvil12::eyes {
#ifdef EYES_PACKAGE  // the mod Sternlight
#define EYES_FILE L"sternlight"
inline constexpr bool packaged = true;
#else  // the lab's build
#define EYES_FILE L"anvil12-eyes"
inline constexpr bool packaged = false;
#endif
// The runtime's own method: calls the base makes go past its hooks.
template <class S>
struct Plain;
template <class C, class R, class... A>
struct Plain<R (C::*)(A...)> {
  using Object = C;
  template <auto M, class O>
  static R call(O* object, A... args) {
    return aco::orig<R WINAPI(C*, A...)>(object, slot_of<M>())(static_cast<C*>(object), args...);
  }
};
template <auto M, class O, class... A>
auto real(O* object, A&&... args) {
  return Plain<decltype(M)>::template call<M>(object, std::forward<A>(args)...);
}
// A deliberate fault around our part of a call ([eyes] fault=): a microsecond more, or one lock for everything.
class Fault {
  static inline std::recursive_mutex everything_;
  bool locked_{};

 public:
  Fault() {
    if (g_set.fault == Settings::none) [[likely]] return;
    if ((locked_ = g_set.fault == Settings::lock)) everything_.lock();
    if (g_set.fault != Settings::delay) return;
    LARGE_INTEGER hz, from, now;
    QueryPerformanceFrequency(&hz), QueryPerformanceCounter(&from);
    do QueryPerformanceCounter(&now);
    while ((now.QuadPart - from.QuadPart) * 1000000 < hz.QuadPart);
  }
  ~Fault() {
    if (locked_) everything_.unlock();
  }
};
// After(self, result, args...) runs after the call; no result for void methods.
template <auto M, auto After, class S = decltype(M)>
struct Behind;
template <auto M, auto After, class C, class R, class... A>
struct Behind<M, After, R (C::*)(A...)> {
  static R WINAPI call(C* self, A... args) {
    if constexpr (std::is_void_v<R>) {
      real<M>(self, args...);
      Gate gate;
      Fault fault;
      After(self, args...);
    } else {
      R result = real<M>(self, args...);
      Gate gate;
      Fault fault;
      After(self, result, args...);
      return result;
    }
  }
};
#define EYES_AFTER(object, I, m, ...) \
  aco::hook_vtable(object, slot_of<&I::m>(), reinterpret_cast<void*>(Behind<&I::m, __VA_ARGS__>::call))
}  // namespace anvil12::eyes

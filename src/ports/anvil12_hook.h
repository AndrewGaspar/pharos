#pragma once
#include <cstring>
#include <type_traits>

#include "core/hook.h"
#include "ports/anvil12_state.h"
#ifdef ANVIL12_VIEW
#include "ports/anvil12_steps.h"
#include "ports/anvil12_times.h"
#endif

// Vtable hooks written from the interface declarations: the slot, the signature and the forwarding
// call all come from the member pointer, so they can't disagree with the header.
namespace anvil12 {
template <auto M>
size_t slot_of() {
  static const size_t slot = [] {
    // Itanium C++ ABI (MinGW): a pointer to a virtual member is 1 + its offset in the vtable.
    auto member = M;
    uintptr_t raw[2];
    static_assert(sizeof(member) == sizeof(raw));
    memcpy(raw, &member, sizeof(raw));
    return size_t((raw[0] - 1) / sizeof(void*));
  }();
  return slot;
}

// The few list methods a Follower wants, by member pointer: specialised where they are hooked.
template <auto M>
constexpr auto followed = nullptr;
#ifdef ANVIL12_VIEW
// The same for the time stamps and the GPU's marks (anvil12_times.cpp, anvil12_steps.cpp).
template <auto M>
constexpr auto timed = nullptr;
#endif

// A command list method: Observe(recording, args...) runs before the call, only for a capture.
template <auto M, auto Observe, class S = decltype(M)>
struct ListHook;
template <auto M, auto Observe, class C, class R, class... A>
struct ListHook<M, Observe, R (C::*)(A...)> {
  static inline Method method;
  static R WINAPI call(C* self, A... args) {
    used(method);
    if constexpr (!std::is_null_pointer_v<std::remove_cv_t<decltype(followed<M>)>>)
      if (g_follower && !t_inside) followed<M>(*g_follower, self, args...);
#ifdef ANVIL12_VIEW
    if constexpr (!std::is_null_pointer_v<std::remove_cv_t<decltype(timed<M>)>>)
      if ((times::g_on || steps::g_on) && !t_inside) timed<M>(self, args...);
#endif
    if (recording() && !t_inside)
      if (auto* r = recorded(self)) {
        if (r->calls.size() <= method.index) r->calls.resize(method.index + 32);
        ++r->calls[method.index];
        Observe(*r, args...);
      }
    return aco::orig<R WINAPI(C*, A...)>(self, slot_of<M>())(self, args...);
  }
};
// Any other method: Observe(self, result, args...) runs after the call (no result for void methods).
template <auto M, auto Observe, class S = decltype(M)>
struct Hook;
template <auto M, auto Observe, class C, class R, class... A>
struct Hook<M, Observe, R (C::*)(A...)> {
  static inline Method method;
  static R WINAPI call(C* self, A... args) {
    if (!t_inside) {
      used(method);
      if (g_capturing.load(std::memory_order_relaxed)) ++method.frame;
    }
    auto* original = aco::orig<R WINAPI(C*, A...)>(self, slot_of<M>());
    if constexpr (std::is_void_v<R>) {
      original(self, args...);
      if (!t_inside) Observe(self, args...);
    } else {
      R result = original(self, args...);
      if (!t_inside) Observe(self, result, args...);
      return result;
    }
  }
};
template <class H, auto M, class Object>
void install(Object* object, const char* name, char on) {
  add_method(H::method, name, on);
  aco::hook_vtable(object, slot_of<M>(), reinterpret_cast<void*>(H::call));
}
#define ANVIL12_LIST(object, I, m, ...) \
  ::anvil12::install<::anvil12::ListHook<&I::m, __VA_ARGS__>, &I::m>(object, #m, 'l')
#define ANVIL12_HOOK(object, on, I, m, ...) ::anvil12::install<::anvil12::Hook<&I::m, __VA_ARGS__>, &I::m>(object, #m, on)
}  // namespace anvil12

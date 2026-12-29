#pragma once

namespace aco {
// For global objects that hold something of the GPU's. A DLL's static destructors run when the process ends, after its
// other threads were stopped and with the GPU possibly still busy (checked under Wine, 28 December 2026). What this
// returns is never destroyed; the system takes it back with the process.
template <class T>
T& kept() {
  return *new T();
}
}  // namespace aco

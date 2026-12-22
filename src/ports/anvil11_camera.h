#pragma once

#include <cstdint>

// The player camera's distance and field of view ([camera] distance, fov; docs/LUMIERE.md "Camera
// distance"), in Unity and Syndicate.
namespace anvil11_camera {
struct Site {
  uintptr_t entry;  // RVA of the table entry {key, evaluator}
  uint64_t key;
  uintptr_t evaluator;  // RVA the entry holds in the known build
  uint8_t code[16];     // the evaluator's first bytes
};
void init(uintptr_t base, const Site& site);
void present();  // every Present
}  // namespace anvil11_camera

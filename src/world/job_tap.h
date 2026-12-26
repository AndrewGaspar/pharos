#pragma once
#include <cstdint>

namespace aco {
// Origins 1.62: runs code before and after the engine's member-function jobs, on the engine's own worker
// thread. The dispatcher is a function pointer in static vtable data, so no code is changed.
// `job` sees every job just before the dispatcher runs it. `before` and `after` run right around the engine
// function `target` (an RVA): the dispatcher itself also runs the jobs that follow, so its return says nothing
// about when a job's own work ended. `last` is a second engine function; `finished` runs right after it.
struct JobTap {
  void (*job)(uintptr_t job) = nullptr;
  uintptr_t target = 0;
  void (*before)(uintptr_t owner) = nullptr;
  void (*after)() = nullptr;
  uintptr_t last = 0;
  void (*finished)(uintptr_t owner) = nullptr;
};
enum class JobUser { RigVisibility, HeadCamera, Count };
// Installs the dispatcher for the first user and puts the game's back after the last. Call from Present.
// False = this isn't the game version it was made for, or something else owns the slot.
bool job_tap_set(JobUser user, const JobTap& tap);
bool job_tap_clear(JobUser user);
}  // namespace aco

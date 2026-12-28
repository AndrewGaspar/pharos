#pragma once
#include <d3d11.h>

#include <cstddef>
#include <cstdint>

// What the renderer was doing when a frame never ended (docs/ENGINE_NOTES.md, "The last step").
// Each step is written into last-step.bin in out_dir() before it runs. The file is mapped memory, so it survives
// the process being killed; tools/lab/last-step prints it. A thread watches for a missing Present and copies
// the steps into the log. [debug] last_step (on), gpu_steps (off; 2 = also each pass of the game's: a command list, or a
// draw or dispatch on the immediate context, numbered from 0 in the frame).
namespace aco {

enum class Step : uint32_t {
  none, left_calls, present, eyes_begin, left_kept, replay, replay_calls, right_kept, per_eye_copies, cursor, compose,
  eyes_done, upscale, upscaled, sleep, slept, real_present, presented, pass_list, pass_draw, pass_dispatch, count
};
inline const char* const kStepNames[] = {
    "none", "game's calls", "Present begins", "3D begins", "left eye kept", "right eye's replay begins", "right eye's calls",
    "right eye drawn", "per-eye copies", "cursor", "eyes composed", "3D done", "upscaler begins, eye", "upscaler ends, eye",
    "Reflex sleep", "after the sleep", "the real Present", "presented",
    "game's pass, a command list:", "game's pass, a draw:", "game's pass, a dispatch:"};
static_assert(sizeof(kStepNames) / sizeof(*kStepNames) == size_t(Step::count));

struct StepEntry {
  uint32_t step, detail;
  uint64_t frame;
  double seconds;  // performance counter
};
struct HeadNote {
  uint64_t frame, camera;
  float left[3], right[3];  // the viewer's eyes, metres from the display's centre
  float offset[3], part[4], separation, convergence;
  uint32_t tracking;
};
struct StepFile {
  static constexpr uint32_t kSteps = 512;
  char magic[8];  // "PHSTEPS1"
  uint32_t pid, stalled;
  int64_t started;  // Unix time
  uint64_t next;    // entries written so far; the newest is steps[(next - 1) % kSteps]
  HeadNote head;
  uint32_t head_serial;  // odd while head is being written
  uint32_t pad;
  StepEntry steps[kSteps];
};
static_assert(sizeof(StepEntry) == 24 && sizeof(HeadNote) == 80 && offsetof(StepFile, steps) == 120);

constexpr uint32_t kStepCalls = 64;  // one step per this many recorded calls
constexpr uint32_t kFineCalls = 8, kFineFrom = 384, kFineTo = 704;  // gpu_steps=2: the game's calls before and around its TAA

// Before the step runs. `ctx`: the immediate context, for [debug] gpu_steps' timestamps.
void last_step(Step step, uint32_t detail = 0, ID3D11DeviceContext* ctx = nullptr);
void last_step_head(const HeadNote& note);  // the frame's window; also logged every 2 s
// Around a Present of the game's swapchain. `begin` opens the file and starts the watcher the first time.
bool last_step_fine();  // gpu_steps=2
void last_step_present_begin(ID3D11DeviceContext* imm, bool on, int gpu_steps);  // [debug] last_step, gpu_steps
void last_step_present_end();
void last_step_shutdown();  // the process ends by itself: nothing to report at the next start

}  // namespace aco

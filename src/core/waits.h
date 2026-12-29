#pragma once
// Lab only ([debug] waits=1 in the D3D11 ports): what the game's presenting thread waits for, per frame.
// Off, a scope costs one relaxed load.
#include <atomic>
#include <cstdint>

namespace aco::waits {
enum class Site : unsigned {
  present,     // DXGI Present, the driver's and the display's back-pressure in it
  pacing,      // frame generation's hold between two presents
  evaluation,  // the CPU waits for a DLSS-G or FSR evaluation
  queue,       // the game waits for the present thread
  reflex,      // Reflex's sleep and our frame limiter
  replay,      // the right eye drawn and both eyes packed (our CPU work)
  upscale,     // the work of the Present before frame generation (our CPU work)
  generate,    // the rest of frame generation: copies, recording, submits (our CPU work)
  readback,    // the game maps a resource for reading and may wait for the GPU
  query,       // the game asks for a query's result until it is there
  count
};

extern std::atomic<bool> enabled;
inline bool on() { return enabled.load(std::memory_order_relaxed); }

// Time inside an inner scope is taken from the outer one, so the figures add up.
class Scope {
 public:
  explicit Scope(Site s) : site(s) {
    if (on()) begin();
  }
  ~Scope() {
    if (start) end();
  }
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;

 private:
  void begin();
  void end();
  const Site site;
  int64_t start = 0, inner = 0;
  Scope* outer = nullptr;
};

void polled(const void* query, bool ready);  // after a GetData of the game's
// Once per frame, on the thread that presents. mode: how frames are shown, for the report.
void frame(bool wanted, const char* mode);
}  // namespace aco::waits

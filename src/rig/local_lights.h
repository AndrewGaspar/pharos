#pragma once
#include <d3d11.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <optional>

#include "rig/lighting.h"

namespace aco::rig {
struct View;
namespace local_lights {
enum class Pass { None, Slices, Coarse, Compact, Fine, Classify };
Pass pass(uint64_t hash);

struct Selection {
  bool enabled = false;
  std::optional<unsigned> view;
  bool includes(unsigned i) const {
    return enabled && (!view || *view == i);
  }
};
bool read_selection(FILE* file, unsigned views, Selection& out);
extern std::atomic<bool> requested;
void set_session(bool enabled);
bool game_camera(LightingCamera& out);

void observe(ID3D11DeviceContext* ctx, Pass stage, UINT x, UINT y, UINT z);
// Scoped over all lenses in a captured tick. The destructor restores every shared native
// grid even if capture terminates partway through the ordered draw sequence.
struct Frame {
  explicit Frame(bool enabled);
  ~Frame();
  bool begin(ID3D11DeviceContext* ctx);
  bool select(const View& view, bool selected);
  bool complete() const;
  Frame(const Frame&) = delete;
  Frame& operator=(const Frame&) = delete;

 private:
  bool enabled_;
  bool owner_ = false;
};
bool issue(ID3D11DeviceContext* context, Pass stage, UINT x, UINT y, UINT z,
           const std::function<void()>& native_dispatch);
}  // namespace local_lights
}  // namespace aco::rig

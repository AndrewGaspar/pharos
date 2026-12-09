#pragma once
#include <d3d11.h>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>

namespace aco::rig {
struct View;
namespace clouds {
constexpr uint64_t local_shader = 0xf5c8721613407a59ULL;
constexpr uint64_t far_shader = 0x07e07598bc70695cULL;
constexpr uint64_t composite_shader = 0x9c7822364a87149eULL;
enum class Pass { None, Local, Far, Composite };

struct Selection {
  bool enabled = false;
  std::optional<unsigned> view;
  bool includes(unsigned i) const { return enabled && (!view || *view == i); }
};
bool read_selection(FILE* stream, unsigned view_count, Selection& out);
bool requested();
void set_session(bool enabled);
void next_present();

struct Inputs;
using Source = std::shared_ptr<const Inputs>;
// Read the weather inputs bound to a native producer on its recording context.
Source source(ID3D11DeviceContext* ctx, Pass pass);
void record_far(const Source& source, const uint8_t* constants, unsigned size);

struct Field {
  unsigned offset;
  Pass pass;
  Source source;
};
void begin_view(bool selected);
// Receives the private per-view copy of the complete cb6 range before ordinary projection fields move.
void project(const Field& field, uint8_t* constants, const View& view);
// Return an error if this lens could not run the complete pair. A partial lens must not be published.
const char* finish_view();
}  // namespace clouds
}  // namespace aco::rig

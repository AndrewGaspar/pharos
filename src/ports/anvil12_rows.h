#pragma once
#include <string>
#include <vector>

#include "ports/anvil12_camera.h"
#include "ports/anvil12_state.h"

// Which rows of which constant blocks the sideways move may change (docs/ANVIL12_VIEW.md). A camera found by value
// can be leftover memory, so a row moves only if a shader of the pipeline that reads the block takes it for the camera.
// The list is anvil12-rows.txt beside the DLL, made by tools/lab/view-rows. Without it nothing moves.
namespace anvil12::rows {
struct Rule {
  std::string group, name;  // name: the shader's, or *, or unnamed
  std::string digest;       // the shader's; empty for * and unnamed
  UINT space{}, size{};     // b0/space, the size in bytes that the shader declares
  struct Span {
    UINT from, to, step;
  };
  std::vector<Span> spans;
  bool allows(UINT row) const;                // a field that starts there
  bool ranges_over(UINT row, UINT count) const;  // any of these rows is in a range: each is then judged by itself
  // A block is bound with its size rounded up; 0 is a root constant buffer, which has none. Anything else is another layout.
  bool fits(UINT bound) const { return !bound || bound == (size + 255) / 256 * 256; }
};
// The rules for what a pipeline reads. Never freed. The list is read at the first call.
const std::vector<const Rule*>& of(const Pipeline* pipeline);
std::vector<const Rule*> of_shaders(const std::vector<std::string>& digests);
// Of a field found by value, what these rules let move and what has to stay. A matrix goes by the row it starts at. Planes are
// found in groups that can run on into rows that aren't listed.
void sort(const std::vector<const Rule*>& rules, const camera::Field& field, std::vector<camera::Field>& move, std::vector<camera::Field>& stay);
// The rows at which a field that these rules let move can start, in rising order.
std::vector<uint32_t> starts(const std::vector<const Rule*>& rules);
bool has_group(const std::string& name);
}  // namespace anvil12::rows

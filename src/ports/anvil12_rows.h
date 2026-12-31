#pragma once
#include <string>
#include <vector>

#include "ports/anvil12_camera.h"
#include "ports/anvil12_state.h"

// Which rows of which constant blocks the sideways move may change (docs/ANVIL12_VIEW.md). A camera found by value
// can be leftover memory, so a row moves only if a shader of the pipeline that reads the block takes it for the camera.
// The list is anvil12-rows.txt beside the DLL, made by tools/lab/view-rows. Without it nothing moves.
namespace anvil12::rows {
// Which groups of rules may move, as a bit for each: cheap to ask for every block, and to keep beside one.
struct Groups {
  uint64_t bits{};
  bool operator==(const Groups&) const = default;
};
// "main,cull". Empty: main alone, so that a forgotten setting moves the least.
Groups groups(const std::string& names);
std::string names(Groups groups);  // of those that the list has. Reads the list
void announce(const char* who, const std::string& names);  // logs those that the list hasn't
struct Rule {
  std::string group, name;  // name: the shader's, or *, or unnamed
  std::string digest;       // the shader's; empty for * and unnamed
  UINT space{}, size{};     // b0/space, the size in bytes that the shader declares
  uint64_t bit{};           // of its group; 0 if there are too many
  struct Span {
    UINT from, to, step;
  };
  std::vector<Span> spans;
  std::vector<UINT> clips;  // c0: a matrix to clip space starts there, and may carry an object. Not found by value: camera::clip_at. Of two in a rule, the second is the frame before's
  std::vector<Span> relatives;  // r22-85: rows of matrices that take a place relative to the camera. Not found by value: camera::relative_at
  std::vector<Span> places;     // p0-1023: a place relative to the camera in each, if anything is there. Not found by value: camera::place_at
  bool look{};  // the group `look` never moves: such blocks are only written down when asked for (anvil12_eyes_record.cpp)
  bool allows(UINT row) const;                // a field that starts there
  bool ranges_over(UINT row, UINT count) const;  // any of these rows is in a range: each is then judged by itself
  // A block is bound with its size rounded up; 0 is a root constant buffer, which has none. Anything else is another layout.
  bool fits(UINT bound) const { return !bound || bound == (size + 255) / 256 * 256; }
  bool in(Groups groups) const { return groups.bits & bit; }
  bool clip(UINT row) const;
  bool relative(UINT row) const;
  bool place(UINT row) const;
  bool moves(const camera::Field& field) const;  // one that was moved because of this rule, or could have been
};
// The rules for what a pipeline reads. Never freed. The list is read at the first call.
const std::vector<const Rule*>& of(const Pipeline* pipeline);
// formats: of the targets that the pipeline draws into, "26,54", for rules that go by them (unnamed@26,54).
std::vector<const Rule*> of_shaders(const std::vector<std::string>& digests, const std::string& formats = "");
bool blurs(const std::vector<std::string>& digests);  // one of them belongs to the game's motion blur ("watch motionblur")
struct Slot {
  UINT base, space;
};
// Where this compute shader writes, if it is a pass that may run once for both eyes: of the particles' simulation ("watch particles <digest>
// u0/space5,u0/space3"), or one that lays out plants ("watch plants <digest> ..."), or decides which pieces of fine geometry are loaded ("watch
// streaming <digest> ..."), or how bright the picture becomes ("watch exposure <digest> ..."); else empty.
enum Kind : unsigned { splashes, plants, streaming, exposure, kinds };
struct Once {
  std::vector<Slot> writes;
  Kind kind{};
};
// Where it writes, if it gives the same result for both eyes in any case, such as the skinning of figures ("watch same <digest> u0/space2"); else empty.
std::vector<Slot> same(const std::vector<std::string>& digests);
Once once(const std::vector<std::string>& digests);
bool composes(const std::vector<std::string>& digests);  // this compute shader puts the HUD over the finished scene ("watch compose")
bool draws_interface(const std::vector<std::string>& digests);  // one of them draws the HUD's elements ("watch interface")
bool on_the_land(const std::vector<std::string>& digests);      // one of them colours them without asking for the pixel's place ("watch land")
bool named(const std::vector<std::string>& digests);  // one of them is in the shader bank
// Of a field found by value, what these rules let move and what has to stay. A matrix goes by the row it starts at. Planes are
// found in groups that can run on into rows that aren't listed.
void sort(const std::vector<const Rule*>& rules, const camera::Field& field, std::vector<camera::Field>& move, std::vector<camera::Field>& stay);
// The rows at which a field that these rules let move can start, in rising order.
std::vector<uint32_t> starts(const std::vector<const Rule*>& rules);
// Which of these rules lets the vec4 that starts at this float move; nullptr: none, it is only put back.
const Rule* mover(const std::vector<const Rule*>& rules, const std::vector<camera::Field>& fields, UINT at);
// Only coordinates may change. After camera::move: a value that can't be one, before or after, means that this isn't the block that
// the shader's rows describe. Then `block` is as before again, the log says why, and the result is false.
bool coordinates_only(const char* who, const float* before, float* block, const std::vector<camera::Field>& fields,
                      const std::vector<const Rule*>& rules, double distance);
}  // namespace anvil12::rows

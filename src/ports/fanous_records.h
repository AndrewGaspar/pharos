#pragma once
// Where Mirage keeps its options: Valhalla's two static records (src/ports/bifrost_scale.cpp), saved (the ini's) and live
// (the menu's), and a table of its 23 quality settings with their names and numbers of levels. Everything is compared with
// what this file expects before anything is called; `find` itself calls nothing, so that it can be checked on a file
// (tools/probe/fanous_records_test.cpp). RVAs are for ACMirage.exe 1.1.1 as built on 7 October 2026.
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace fanous {
struct Records {
  const uint8_t* saved{};    // uint8_t* (*)(): the record that the ini is read into and written from
  const uint8_t* live{};     // uint8_t* (*)(): the record that the menu edits
  const uint8_t* set{};      // void (*)(record, type, level): the menu's; limits the level, and leaves the value in use alone
                             // for a setting that needs a restart
  const uint8_t* request{};  // void (*)(): applies the live record and saves it, as the menu's Apply
  const uint8_t* table{};    // the quality settings, filled when the game starts
};
// One entry of the table. `restart`: the game takes a new level only when it loads its settings.
struct Quality {
  uint8_t other[0x34];
  uint32_t levels, standard;
  uint8_t restart;
  char name[0x20];
  uint8_t end[3];
};
static_assert(sizeof(Quality) == 0x60 && offsetof(Quality, name) == 0x3d);
constexpr unsigned quality_count = 23;
constexpr size_t level_at = 0x14;  // of type 0, in a record; 4 bytes each

namespace detail {
constexpr uint32_t compare_rva = 0x21e6150, set_rva = 0x388d3d0, request_rva = 0x38567f0, table_rva = 0x7026c1c;
// A byte of the code, or -1 for one that isn't compared.
template <size_t N>
bool same(const uint8_t* at, const short (&bytes)[N]) {
  for (size_t i = 0; i < N; ++i)
    if (bytes[i] >= 0 && at[i] != bytes[i]) return false;
  return true;
}
inline const uint8_t* target(const uint8_t* disp) {  // of a call or lea whose 4-byte displacement ends the instruction
  int32_t d;
  memcpy(&d, disp, 4);
  return disp + 4 + d;
}
}  // namespace detail

// `code(rva, bytes)` gives readable memory at an RVA, or null. Null result: found; else what differed.
template <class Code>
const char* find(Records& out, Code&& code) {
  using namespace detail;
  constexpr short x = -1;
  // Whether the Resolution Scale of the two records differs: calls both accessors.
  const uint8_t* c = code(compare_rva, 0x23);
  if (!c || !same(c, {0x48, 0x83, 0xec, 0x38, 0x0f, 0x29, 0x74, 0x24, 0x20, 0xe8, x, x, x, x, 0xf3, 0x0f, 0x10, 0xb0,
                      0x0c, 0x01, 0, 0, 0xe8, x, x, x, x, 0xf3, 0x0f, 0x10, 0x80, 0x0c, 0x01, 0, 0}))
    return "the options' comparison differs";
  const uint8_t *saved = target(c + 10), *live = target(c + 23);
  const uint8_t* s = code(set_rva, 0x60);
  if (!s || !same(s, {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x7c, 0x24, 0x10, 0x33, 0xff, 0x44, 0x8b, 0xda, 0x45,
                      0x85, 0xc0, 0x48, 0x8d, 0x1d, x, x, x, x, 0x45, 0x8b, 0xd0, 0x44, 0x0f, 0x44, 0xd7, 0x4f, 0x8d,
                      0x0c, 0x5b, 0x49, 0xc1, 0xe1, 0x05, 0x41, 0x8b, 0x04, 0x19, 0xff, 0xc8, 0x41, 0x3b, 0xc2, 0x44,
                      0x0f, 0x46, 0xd0, 0x46, 0x89, 0x54, 0x99, 0x14, 0x41, 0x38, 0x7c, 0x19, 0x08, 0x75, 0x05, 0x46,
                      0x89, 0x54, 0x99, 0x70}))
    return "the quality setter differs";
  const uint8_t* table = code(table_rva, sizeof(Quality) * quality_count);
  if (!table || target(s + 21) != s - set_rva + table_rva + offsetof(Quality, levels)) return "the quality table is elsewhere";
  const uint8_t* r = code(request_rva, 0x90);
  if (!r || !same(r, {0x40, 0x53, 0x48, 0x83, 0xec, 0x60, 0xe8, x, x, x, x, 0x48, 0x8b, 0xd8}) || r[0x68] != 0x48 ||
      r[0x69] != 0x8d || r[0x6a] != 0x05 || r[0x85] != 0xe8 || memcmp(r + 0x8a, "\x48\x83\xc4\x60\x5b\xc3", 6))
    return "the apply request differs";
  // The accessors are single jumps to functions, and the request uses the live one.
  for (const auto* at : {saved, live}) {
    const auto* jump = code(uint32_t(at - (c - compare_rva)), 5);
    if (!jump || jump[0] != 0xe9) return "the records' accessors differ";
  }
  if (saved == live || target(r + 7) != target(live + 1)) return "the apply request uses another record";
  out = {saved, live, s, r, table};
  return nullptr;
}
}  // namespace fanous

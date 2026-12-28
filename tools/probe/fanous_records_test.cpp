// Checks src/ports/fanous_records.h against a copy of ACMirage.exe, without running it (tools/lab/fanous-settings-test).
#include <cstdio>
#include <initializer_list>
#include <vector>

#include "ports/fanous_records.h"
int main(int argc, char** argv) {
  FILE* f = argc > 1 ? fopen(argv[1], "rb") : nullptr;
  if (!f) return puts("no file"), 2;
  std::vector<uint8_t> head(0x1000);
  if (fread(head.data(), 1, head.size(), f) != head.size()) return puts("too short"), 2;
  uint32_t pe;
  memcpy(&pe, &head[0x3c], 4);
  uint16_t sections, optional;
  memcpy(&sections, &head[pe + 6], 2), memcpy(&optional, &head[pe + 20], 2);
  uint32_t size;
  memcpy(&size, &head[pe + 24 + 56], 4);
  std::vector<uint8_t> image(size);  // .text and what lies up to the table; the rest of the file isn't read
  for (unsigned i = 0; i < sections; ++i) {
    uint32_t s[4];
    memcpy(s, &head[pe + 24 + optional + 40 * i + 8], 16);
    if (memcmp(&head[pe + 24 + optional + 40 * i], ".text\0", 6)) continue;
    fseek(f, s[3], SEEK_SET);
    if (fread(&image[s[1]], 1, s[2], f) != s[2]) return puts("too short"), 2;
  }
  const auto code = [&](uint32_t rva, size_t n) { return rva < size && n <= size - rva ? &image[rva] : nullptr; };
  fanous::Records r;
  const char* why = fanous::find(r, code);
  printf("%s\n", why ? why : "found");
  if (!why) printf("saved %zx live %zx set %zx request %zx table %zx\n", r.saved - &image[0], r.live - &image[0], r.set - &image[0], r.request - &image[0], r.table - &image[0]);
  // One changed byte in each checked place has to be noticed.
  unsigned missed = 0;
  for (uint32_t rva : {0x21e6150u, 0x21e6154u, 0x388d405u, 0x388d3f8u, 0x38567f0u, 0x3856875u, 0x386f5d0u, 0x3872b20u}) {
    image[rva] ^= 1;
    fanous::Records other;
    if (!fanous::find(other, code)) ++missed, printf("a change at %x went unnoticed\n", rva);
    image[rva] ^= 1;
  }
  return why || missed ? 1 : 0;
}

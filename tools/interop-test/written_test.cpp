// g++ -std=c++20 -Isrc tools/interop-test/written_test.cpp -o build/written_test && build/written_test
// Two contexts and pooled constant buffers, as in Origins' main menu: whose contents an effect's shader gets.
#include "stereo/written.h"

#include <cstdio>
#include <cstring>
using namespace aco;
static int bad = 0;
static void check(const char* what, bool ok) {
  std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
  bad += !ok;
}
static uint64_t writes = 0;
static Written block(float first, uint64_t list) {
  Written w;
  w.data.resize(8192);
  std::memcpy(w.data.data(), &first, sizeof(first));
  w.valid = true, w.at = ++writes, w.list = list;
  return w;
}
static Written tiles(int cubemaps, uint64_t list) {
  Written w = block(0, list);
  std::memcpy(w.data.data(), &cubemaps, sizeof(cubemaps));
  return w;
}
// What camera.cpp does with one buffer: contexts 0.. record lists, which run later, context `imm` is the immediate one.
struct Buffer {
  static constexpr int imm = 9;
  Written own[10];
  LastWritten last;
  uint64_t list[10] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1}, ran[10][100] = {};
  struct Use {
    const Written* w;
    Write from;
    int count = -1;
    bool stale = false, outside = false;
  };
  uint64_t when(const Write& w) const { return w.by < 0 || w.by == imm ? w.at : ran[w.by][w.list]; }
  void write(int ctx, int content, bool followed = true) {
    Written& w = own[ctx];
    if (followed) w.data.assign(512, 0), std::memcpy(w.data.data(), &content, 4);
    w.valid = followed, w.at = ++writes, w.list = list[ctx], w.by = ctx;
    last.note(w);
  }
  Use bind(int ctx) {
    Use u;
    const Written* o = own[ctx].at ? &own[ctx] : nullptr;
    const LastWritten* any = last.at ? &last : nullptr;
    u.w = ctx == imm ? latest_now(o, any, [&](const Write& w) { return when(w); }, &u.stale) : latest(o, any, list[ctx], &u.stale);
    if (!u.w) return u;
    u.from = *u.w, u.outside = ctx == imm || u.w->list != list[ctx] || u.w->by != ctx;
    std::memcpy(&u.count, u.w->data.data(), 4);
    return u;
  }
  uint64_t finish(int ctx) { return list[ctx]++; }
  void run(int ctx, uint64_t l) { ran[ctx][l] = ++writes; }
  uint64_t has() const { return held(last, [&](const Write& w) { return when(w); }); }
  // As the GPU gets it: Same, Early (the write we took comes later), Late (another came after it).
  const char* order(const Use& u) const { return !has() || has() == u.from.at ? "same" : when(u.from) ? "late" : "early"; }
  void created(const int* first) {
    for (Written& w : own) w = {};
    last = {};
    if (!first) return;
    Written w;
    w.data.assign(512, 0), std::memcpy(w.data.data(), first, 4);
    w.valid = true, w.at = ++writes;
    last.note(w);
  }
};
static bool is(const char* a, const char* b) { return !std::strcmp(a, b); }

int main() {
  bool stale;
  int count;
  // Frame 1: context A writes the capsules (a float first) into the buffer. Frame 2: context B writes the light tiles into it,
  // and A binds it to the light tiles' shader.
  const Written own = block(.0021f, 7), any = tiles(3, 4);
  check("the old way (own copy first) loops a thousand million times", !loop_count_fits(own.data.data(), 8192, 0, 21, &count) && count > 900000000);
  const Written* got = latest(&own, &any, 8, &stale);
  check("another context wrote it since: that one, and it says so", got == &any && stale);
  check("its count fits", got && loop_count_fits(got->data.data(), 8192, 0, 21, &count) && count == 3);
  check("written in this command list: its own, whatever another list did meanwhile", latest(&own, &any, 7, &stale) == &own && !stale);
  const Written later = tiles(5, 9);
  check("own and newest, from an earlier list", latest(&later, &later, 12, &stale) == &later && !stale);
  check("never written here", latest(nullptr, &any, 1, &stale) == &any && !stale);
  Written lost = any;
  lost.valid = false, lost.at = ++writes;
  check("written since in a way we don't follow: not known", !latest(&own, &lost, 8, &stale) && stale);
  Written mine = own;
  mine.valid = false;
  check("the same in this list: not known", !latest(&mine, &any, 7, &stale));
  check("nothing known", !latest(nullptr, nullptr, 1, &stale));
  check("a block too short for the count", !loop_count_fits(own.data.data(), 100, 4608, 16, &count));

  {  // Refilled by another context after this one's older list and before its bind: the case of 8d9cf92.
    Buffer b;
    b.write(0, 1);
    b.run(0, b.finish(0));
    b.write(1, 2);
    const uint64_t other = b.finish(1);
    const auto u = b.bind(0);
    check("refilled by another context before this list's bind: the refill", u.count == 2 && u.stale);
    b.run(1, other);
    check("  and that is what the GPU has when the list runs", is(b.order(u), "same"));
  }
  {  // Refilled by another context after this list's own write.
    Buffer b;
    b.write(0, 1);
    b.write(1, 2);
    const auto u = b.bind(0);
    check("refilled by another context after this list's own write: its own", u.count == 1 && !u.stale && !u.outside);
  }
  {  // Refilled after the bind, by a list that runs after this one.
    Buffer b;
    b.write(1, 1);
    b.run(1, b.finish(1));
    const auto u = b.bind(0);
    b.write(2, 2);
    const uint64_t later = b.finish(2);
    check("refilled after the bind, by a list that runs later: the old contents, rightly", u.count == 1 && is(b.order(u), "same"));
    b.run(2, later);
    check("  the same, but the refill runs first: wrong, and counted", is(b.order(u), "late"));
  }
  {  // The newest write by recording comes from a list that runs after the reader: the rule is wrong, the count says so.
    Buffer b;
    b.write(1, 1);
    b.run(1, b.finish(1));
    b.write(2, 2);
    b.finish(2);
    const auto u = b.bind(0);
    check("the newest write is of a list that runs after the reader: taken, wrong, and counted", u.count == 2 && is(b.order(u), "early"));
    const auto i = b.bind(Buffer::imm);
    check("  the immediate context without a write of its own: the same", i.count == 2 && is(b.order(i), "early"));
  }
  {  // Recorded first, run last: the GPU has the older recording.
    Buffer b;
    b.write(1, 1);
    const uint64_t early = b.finish(1);
    b.write(2, 2);
    b.run(2, b.finish(2));
    const auto u = b.bind(0);
    b.run(1, early);
    check("a list recorded earlier but run later: the newest recording is taken, wrong, and counted", u.count == 2 && is(b.order(u), "late"));
  }
  {  // The immediate context's own write is certain; a worker already records the next frame's into the same buffer.
    Buffer b;
    b.write(Buffer::imm, 1);
    b.write(1, 2);
    const uint64_t next = b.finish(1);
    auto u = b.bind(Buffer::imm);
    check("immediate context, a newer write whose list hasn't run: its own", u.count == 1 && !u.stale && is(b.order(u), "same"));
    b.run(1, next);
    u = b.bind(Buffer::imm);
    check("  once it has run: the newer one", u.count == 2 && u.stale && is(b.order(u), "same"));
  }
  {  // Written since by this context in a way we don't follow: camera.cpp keeps what it has for the main cameras.
    Buffer b;
    b.write(0, 1);
    b.write(0, 2, false);
    auto u = b.bind(0);
    check("its own newest write isn't followed: not known, but not another's either", !u.w && !u.stale);
    b.write(1, 3, false);
    b.finish(0);
    u = b.bind(0);
    check("another context's newest write isn't followed: not known", !u.w && u.stale);
  }
  {  // The old buffer is released and a new one gets its address.
    Buffer b;
    b.write(0, 1);
    b.run(0, b.finish(0));
    const int first = 7;
    b.created(&first);
    auto u = b.bind(0);
    check("a new buffer at an old address: its first contents, not the old buffer's", u.count == 7 && !u.stale && is(b.order(u), "same"));
    b.created(nullptr);
    u = b.bind(0);
    check("  without first contents: not known", !u.w && !u.stale);
    b.write(1, 8);
    b.run(1, b.finish(1));
    check("  written since: that", b.bind(0).count == 8);
  }
  {  // More lists waiting than we remember.
    Buffer b;
    b.write(0, 1);
    b.run(0, b.finish(0));
    const auto u = b.bind(3);
    for (int i = 0; i < 4; ++i) b.write(1, i), b.finish(1);
    check("four newer writes waiting: what the GPU has isn't known, and nothing is counted", !b.has() && is(b.order(u), "same"));
  }
  std::puts(bad ? "FAILED" : "PASSED");
  return bad != 0;
}

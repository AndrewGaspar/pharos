#include "head/camera.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "core/config.h"
#include "core/lab.h"
#include "core/log.h"
#include "head/viewer.h"
#include "head/window.h"
#include "stereo/geometry.h"
#include "world/job_tap.h"

namespace aco {
namespace {
using Address = uintptr_t;
const Address image = reinterpret_cast<Address>(GetModuleHandleW(nullptr));

// ACOrigins 1.62 (static, docs/HEAD_WINDOW.md). The job walks the renderer's cameras; for each,
// 0x96e290 calls the builder 0xa8f4a0 and copies the result into the camera's view.
constexpr Address kBuildCameras = 0xa60390, kSelected = 0x4c23d88;
constexpr Address kList = 8, kCount = 0x10;  // in the job's owner: camera pointers; count << 17
// In a camera. World: 4 rows, right / forward / up / position. If kWorldFrom is set the builder replaces
// World with the matrix it points to. Part: which part of the symmetric frustum to draw (window.h).
constexpr Address kWorld = 0, kWorldFrom = 0x248, kKind = 0x250, kFov = 0x264, kPart = 0x2f4, kProjection = 0x350,
                  kView = 0x5c0, kViewCamera = 0x5398;

template <typename T>
T& at(Address a) { return *reinterpret_cast<T*>(a); }

struct Frame {
  Address camera = 0;
  float world[16], moved[16];  // what the game had, what we put there
  Address from = 0;            // the game's kWorldFrom
  head::Part part;
};
alignas(16) float g_world_buffer[16];
Frame g_frame;  // between before() and after(), on the job's thread
bool g_building = false, g_moved = false;
Address g_moved_camera = 0;  // whose World is ours
std::atomic<uint64_t> g_kept{0};  // builds without a new camera from the game

struct Lens {
  Address camera = 0;
  float x = 0, y = 0, fov = 0;
} g_lens;  // of the frame before, from the projection the engine built

struct Stats {
  uint64_t builds = 0, applied = 0;
  const char* skipped = nullptr;
  head::Window window{};
  head::Part part{};
  Lens lens;
  float world[16]{}, built[16]{}, view[16]{}, projection[16]{};
  Address from = 0;
};
std::mutex g_stats_lock;
Stats g_stats;
bool g_active = false;

void skip(const char* why) {
  stereo_set_head_geometry(nullptr);
  std::lock_guard guard(g_stats_lock);
  if (why != g_stats.skipped) ACO_LOG("head: the game's own camera (%s)", why);
  g_stats.skipped = why;
}

// The engine reads World again later in the frame, so the moved one stays until the next build. The game
// normally writes a new one by then; if it hasn't, ours goes out before it is used as a starting point.
void give_back() {
  if (!g_moved_camera) return;
  void* world = reinterpret_cast<void*>(g_moved_camera + kWorld);
  if (!std::memcmp(world, g_frame.moved, 64)) {
    std::memcpy(world, g_frame.world, 64);
    ++g_kept;
  }
  g_moved_camera = 0;
}

// Runs just before the engine builds this frame's cameras.
void before(Address owner) {
  g_building = g_moved = false;
  const Address camera = at<Address>(image + kSelected);
  give_back();
  const uint32_t count = at<uint32_t>(owner + kCount) >> 17;
  bool listed = false;
  for (uint32_t i = 0; camera && i < count && i < 64; ++i) listed |= at<Address>(at<Address>(owner + kList) + i * 8) == camera;
  if (!listed) return;
  const Address view = at<Address>(camera + kView);
  if (!view || at<Address>(view + kViewCamera) != camera) return;
  g_frame.camera = camera;
  g_building = true;  // from here after() reads the projection the engine built
  g_frame.part = {};
  const head::Part& game_part = at<head::Part>(camera + kPart);
  head::Eyes eyes;
  if (at<int>(camera + kKind) != 0) return skip("not a perspective camera");
  if (static int left = 5; game_part.x != 0 && left-- > 0)
    ACO_LOG("head: camera %p (lens %p) starts with part %g %g %g %g", reinterpret_cast<void*>(camera),
            reinterpret_cast<void*>(g_lens.camera), game_part.x, game_part.y, game_part.w, game_part.h);
  if (game_part.x != 0 || game_part.y != 0 || game_part.w != 1 || game_part.h != 1) return skip("the game draws a part of its picture");
  if (g_lens.camera != camera || !(g_lens.x > 0)) return skip("first frame");
  if (!head::viewer_eyes(eyes)) return skip("no viewer");
  const HeadConfig& c = config().head;
  // The frustum the engine is about to build: last frame's, corrected for a change of the camera's angle.
  const float fov = at<float>(camera + kFov);
  const float zoom = g_lens.fov > 0 && fov > 0 && fov < 3 ? std::tan(fov / 2) / std::tan(g_lens.fov / 2) : 1;
  const head::Lens lens{g_lens.x * zoom, g_lens.y * zoom};
  head::Setup s;
  s.width = c.screen_width / 1000;
  s.height = s.width * lens.y / lens.x;
  s.distance = c.distance / 1000;
  s.life_size = c.mode == "life-size";
  s.glass = config().stereo_convergence > 0 ? config().stereo_convergence : 4;
  s.depth = c.depth;
  s.motion = c.motion;
  s.reach = c.reach / 1000;
  const head::Window w = head::look_through(s, lens, eyes);
  g_frame.part = head::part_of(w, lens);
  g_frame.from = at<Address>(camera + kWorldFrom);
  const float* game_world = reinterpret_cast<const float*>(g_frame.from ? g_frame.from : camera + kWorld);
  std::memcpy(g_frame.world, reinterpret_cast<const void*>(camera + kWorld), 64);
  std::memcpy(g_frame.moved, game_world, 64);
  const float d[3] = {w.offset.x, -w.offset.z, w.offset.y};
  for (int i = 0; i < 3; ++i)
    for (int axis = 0; axis < 3; ++axis) g_frame.moved[12 + i] += d[axis] * game_world[axis * 4 + i];
  if (g_frame.from) {
    std::memcpy(g_world_buffer, g_frame.moved, 64);
    at<Address>(camera + kWorldFrom) = reinterpret_cast<Address>(g_world_buffer);
  } else {
    std::memcpy(reinterpret_cast<void*>(camera + kWorld), g_frame.moved, 64);
  }
  at<head::Part>(camera + kPart) = g_frame.part;
  g_moved = true;
  g_moved_camera = camera;
  const StereoGeometry g{w.separation, w.convergence};
  stereo_set_head_geometry(&g);
  stereo_note_head_view({{g_frame.moved[12], g_frame.moved[13], g_frame.moved[14]},
                         w.offset.x, w.offset.y, w.offset.z, g_frame.part.w, g_frame.part.h});
  std::lock_guard guard(g_stats_lock);
  if (!g_stats.applied || g_stats.skipped) ACO_LOG("head: on (%s)", c.mode.c_str());
  ++g_stats.applied;
  g_stats.skipped = nullptr;
  g_stats.window = w;
  g_stats.part = g_frame.part;
  std::memcpy(g_stats.world, g_frame.moved, 64);
  g_stats.from = g_frame.from;
}

// Runs just after: gives the game its camera back and reads the frustum the engine built.
void after() {
  if (!g_building) return;
  g_building = false;
  const Address camera = g_frame.camera;
  float p[16];
  std::memcpy(p, reinterpret_cast<const void*>(camera + kProjection), 64);
  if (p[0] > 0 && p[5] > 0 && at<int>(camera + kKind) == 0)
    g_lens = {camera, 1 / (p[0] * g_frame.part.w), 1 / (p[5] * g_frame.part.h), at<float>(camera + kFov)};
  else
    g_lens = {};
  {
    std::lock_guard guard(g_stats_lock);
    ++g_stats.builds;
    g_stats.lens = g_lens;
    std::memcpy(g_stats.projection, p, 64);
    std::memcpy(g_stats.built, reinterpret_cast<const void*>(camera + kWorld), 64);
    std::memcpy(g_stats.view, reinterpret_cast<const void*>(at<Address>(camera + kView) + 0x50), 64);
  }
  if (!g_moved) return;
  if (g_frame.from && at<Address>(camera + kWorldFrom) == reinterpret_cast<Address>(g_world_buffer))
    at<Address>(camera + kWorldFrom) = g_frame.from;
  const head::Part now = at<head::Part>(camera + kPart);
  if (!std::memcmp(&now, &g_frame.part, sizeof(now))) at<head::Part>(camera + kPart) = {};
  else if (static int left = 5; left-- > 0)
    ACO_LOG("head: part of %p changed in the job: %g %g %g %g, was %g %g %g %g", reinterpret_cast<void*>(camera),
            now.x, now.y, now.w, now.h, g_frame.part.x, g_frame.part.y, g_frame.part.w, g_frame.part.h);
}
}  // namespace

void head_camera_on_present() {
  const bool want = config().head.mode != "off";
  if (want == g_active) return;
  if (want) {
    static bool failed = false;
    if (failed) return;
    if (!job_tap_set(JobUser::HeadCamera, {.target = kBuildCameras, .before = before, .after = after})) {
      failed = true;
      return;
    }
  } else {
    job_tap_clear(JobUser::HeadCamera);
    stereo_set_head_geometry(nullptr);
    ACO_LOG("head: off");
  }
  g_active = want;
}

void head_camera_init() {
  lab_verb("head", [](const std::vector<std::string>&, bool&) -> std::string {
    std::lock_guard guard(g_stats_lock);
    const Stats& s = g_stats;
    std::string o;
    auto add = [&](const char* f, auto... v) {
      char b[256];
      snprintf(b, sizeof(b), f, v...);
      o += b;
    };
    add("{\"active\":%s,\"builds\":%llu,\"applied\":%llu,\"kept\":%llu,\"skipped\":%s", g_active ? "true" : "false",
        (unsigned long long)s.builds, (unsigned long long)s.applied, (unsigned long long)g_kept.load(), s.skipped ? json_str(s.skipped).c_str() : "null");
    add(",\"lens\":[%.5f,%.5f],\"fov\":%.5f", s.lens.x, s.lens.y, s.lens.fov);
    add(",\"offset\":[%.4f,%.4f,%.4f],\"part\":[%.5f,%.5f,%.5f,%.5f]", s.window.offset.x, s.window.offset.y,
        s.window.offset.z, s.part.x, s.part.y, s.part.w, s.part.h);
    add(",\"separation\":%.5f,\"convergence\":%.4f,\"world\":[", s.window.separation, s.window.convergence);
    for (int i = 0; i < 16; ++i) add("%s%.5f", i ? "," : "", s.world[i]);
    o += "],\"built\":[";
    for (int i = 0; i < 16; ++i) add("%s%.5f", i ? "," : "", s.built[i]);
    o += "],\"view\":[";
    for (int i = 0; i < 16; ++i) add("%s%.5f", i ? "," : "", s.view[i]);
    add("],\"from\":\"%llx\"", (unsigned long long)s.from);
    o += ",\"projection\":[";
    for (int i = 0; i < 16; ++i) add("%s%.5f", i ? "," : "", s.projection[i]);
    return o + "]}";
  });
}
}  // namespace aco

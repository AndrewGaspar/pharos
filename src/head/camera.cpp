#include "head/camera.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "core/config.h"
#include "core/lab.h"
#include "core/last_step.h"
#include "core/log.h"
#include "head/viewer.h"
#include "head/window.h"
#include "stereo/geometry.h"
#include "world/job_tap.h"
#include "world/npc.h"
#include "xr/eye_source.h"
#include "xr/session.h"

namespace aco {
namespace {
using Address = uintptr_t;
const Address image = reinterpret_cast<Address>(GetModuleHandleW(nullptr));

// ACOrigins 1.62 (docs/HEAD_WINDOW.md). The job kBuildCameras walks the renderer's cameras; for each,
// 0x96e290 calls the builder 0xa8f4a0 and copies the result into the camera's view. Later jobs of the frame
// read the camera itself again: each render pass rebuilds its view matrix and eye position from World
// (0xb7eda0 -> 0xb25e60), through the pointer in the camera's job graph. Gameplay reads the same object.
// So from the build to the graph's last job the renderer gets a copy of the camera, and only that one moves.
constexpr Address kBuildCameras = 0xa60390, kLastJob = 0xa6cb40, kBuilder = 0xa8f730, kSelected = 0x4c23d88;
constexpr Address kList = 8, kCount = 0x10;  // in the job's owner: camera pointers; count << 17
// In a camera. World: 4 rows, right / forward / up / position. If kWorldFrom is set the builder replaces
// World with the matrix it points to. Part: which part of the symmetric frustum to draw (window.h).
constexpr Address kWorld = 0, kWorldFrom = 0x248, kKind = 0x250, kFov = 0x264, kNear = 0x268, kPart = 0x2f4, kMatrices = 0x310,
                  kProjection = 0x350, kPlanesEnd = 0x5c0, kView = 0x5c0, kGraph = 0x740, kCameraSize = 0x770;
constexpr Address kViewCamera = 0x5398;                // in a view, besides its first field
constexpr Address kGraphCamera = 0, kGraphView = 8;    // in a job graph

constexpr float kNormalFov = .785398f;  // 45 degrees, vertically: exploring, at the game's own FOV setting
constexpr float kMapNear = .5f;  // the map's near plane is 1 m, the world's 0.1 (docs/FSR.md)

template <typename T>
T& at(Address a) { return *reinterpret_cast<T*>(a); }

struct Frame {
  Address camera = 0, view = 0, graph = 0;
  head::Part part;
};
Frame g_frame;                                  // while the renderer uses the copy
alignas(16) uint8_t g_copy[kCameraSize + 16];   // the renderer's camera
uint8_t g_start[kCameraSize];                   // the game's, when it was copied
bool g_stranded = false;                        // a camera left the renderer with pointers to the copy
bool g_building = false;                        // between before() and after(), on the job's thread
std::atomic<bool> g_want{false}, g_redirected{false};
// Several lists of cameras can be built for one picture, so a list without the game's camera says nothing by
// itself. But when no list had it for kUnseen Presents, the picture isn't its: the window is taken back.
constexpr unsigned kUnseen = 4;
std::atomic<unsigned> g_unseen{0};                // Presents since the window was last applied or skipped
std::atomic<const char*> g_passed_over{nullptr};  // why the last list was
Address copy() { return reinterpret_cast<Address>(g_copy); }

struct Lens {
  Address camera = 0;
  float x = 0, y = 0, fov = 0;
} g_lens;  // of the frame before, from the projection the engine built

struct Stats {
  uint64_t builds = 0, applied = 0, finished = 0, late = 0, touched = 0;
  const char* skipped = nullptr;
  head::Window window{};
  head::Part part{};
  Lens lens;
  float game[16]{}, moved[16]{}, projection[16]{};
};
std::mutex g_stats_lock;
Stats g_stats;
bool g_active = false;

// The player aims a bow or searches with Senu: the head's movement sideways and up fades out ([head] aim=hold).
std::atomic<float> g_zoom{1};
std::atomic<bool> g_aiming{false};
constexpr uint64_t kAimGap = 250;    // ms without the bow's marks: it is down again
constexpr float kSenuAway = 18;      // metres from the player to the camera: Senu's (world/npc.cpp uses the same)
constexpr float kSenuSearch = .8f;   // her search view looks through a lens 0.65 as wide as in flight (a player's log, 30 December)

void look_for_aiming() {
  const char* why = nullptr;
  if (config().head.aim == "hold") {
    const uint64_t bow = g_aim_seen.load(std::memory_order_relaxed);
    if (bow && GetTickCount64() - bow < kAimGap) why = "a bow is drawn";
    else if (g_zoom.load(std::memory_order_relaxed) < kSenuSearch && npc_camera_player_distance() > kSenuAway) why = "Senu searches";
  }
  if (g_aiming.exchange(why) != (why != nullptr)) ACO_LOG("head: %s", why ? why : "aiming is over: the picture follows the head again");
}

void skip(const char* why) {
  g_unseen = 0;
  stereo_set_head_geometry(nullptr);
  std::lock_guard guard(g_stats_lock);
  if (why != g_stats.skipped) ACO_LOG("head: the game's own camera (%s)", why);
  g_stats.skipped = why;
}

// What the renderer changed in its copy goes back to the game's camera, except our move and what follows from
// it. A value the game changed meanwhile stays the game's.
void keep_renderer_state() {
  for (Address i = 0x40; i < kCameraSize; i += 4) {
    if (i == kWorldFrom || i == kWorldFrom + 4 || (i >= kPart && i < kPart + 16) || (i >= kMatrices && i < kPlanesEnd)) continue;
    const uint32_t was = at<uint32_t>(reinterpret_cast<Address>(g_start) + i), now = at<uint32_t>(copy() + i);
    uint32_t& game = at<uint32_t>(g_frame.camera + i);
    if (now != was && game == was) game = now;
  }
}

// The renderer is done with the frame's camera: everything points at the game's again.
void give_back(bool late) {
  if (!g_redirected.load(std::memory_order_acquire)) return;
  const bool ours = at<Address>(g_frame.graph + kGraphCamera) == copy();
  if (at<Address>(g_frame.view + kViewCamera) == copy()) at<Address>(g_frame.view + kViewCamera) = g_frame.camera;
  if (at<Address>(g_frame.view) == copy()) at<Address>(g_frame.view) = g_frame.camera;
  if (ours) {
    at<Address>(g_frame.graph + kGraphCamera) = g_frame.camera;
    keep_renderer_state();
  }
  g_redirected.store(false, std::memory_order_release);
  std::lock_guard guard(g_stats_lock);
  ++(late ? g_stats.late : g_stats.finished);
}

bool has(Address owner, Address camera) {
  const uint32_t count = at<uint32_t>(owner + kCount) >> 17;
  for (uint32_t i = 0; camera && i < count && i < 64; ++i)
    if (at<Address>(at<Address>(owner + kList) + i * 8) == camera) return true;
  return false;
}

void reclaim(Address owner) {
  const uint32_t count = at<uint32_t>(owner + kCount) >> 17;
  for (uint32_t i = 0; i < count && i < 64; ++i) {
    const Address camera = at<Address>(at<Address>(owner + kList) + i * 8);
    const Address view = at<Address>(camera + kView), graph = at<Address>(camera + kGraph);
    if (view && at<Address>(view + kViewCamera) == copy()) at<Address>(view + kViewCamera) = at<Address>(view) = camera;
    if (graph && at<Address>(graph + kGraphCamera) == copy()) at<Address>(graph + kGraphCamera) = camera;
  }
}

void pass_over(const char* why) { g_passed_over = why; }

// Runs just before the engine builds this frame's cameras.
void before(Address owner) {
  g_building = false;
  // The last job didn't run. A camera that is no longer drawn may be gone, with its view and graph: it gets
  // its pointers back if it is ever drawn again.
  if (g_redirected.load()) {
    if (has(owner, g_frame.camera)) give_back(true);
    else g_redirected.store(false), g_stranded = true;
  }
  if (g_stranded) reclaim(owner);
  if (!g_want.load()) return;
  const Address camera = at<Address>(image + kSelected);
  if (!has(owner, camera)) return pass_over("it is in no list of cameras");
  const Address view = at<Address>(camera + kView), graph = at<Address>(camera + kGraph);
  if (!view || at<Address>(view + kViewCamera) != camera) return pass_over("its view belongs to another camera");
  if (!graph || at<Address>(graph + kGraphCamera) != camera || at<Address>(graph + kGraphView) != view)
    return skip("unknown job graph");
  head::Eyes eyes;
  if (at<int>(camera + kKind) != 0) return skip("not a perspective camera");
  const head::Part& game_part = at<head::Part>(camera + kPart);
  if (game_part.x != 0 || game_part.y != 0 || game_part.w != 1 || game_part.h != 1) return skip("the game draws a part of its picture");
  g_frame = {camera, view, graph, {}};
  g_building = true;  // from here after() reads the projection the engine built
  if (g_lens.camera != camera || !(g_lens.x > 0)) return skip("first frame");
  // The world map is a flat interface: the mouse points at it through the game's own view.
  if (at<float>(camera + kNear) >= kMapNear) return skip("the map");
  if (!head::viewer_eyes(eyes)) return skip("no viewer");
  const HeadConfig& c = config().head;
  // The frustum the engine is about to build: last frame's, corrected for a change of the camera's angle.
  const float fov = at<float>(camera + kFov);
  const float zoom = g_lens.fov > 0 && fov > 0 && fov < 3 ? std::tan(fov / 2) / std::tan(g_lens.fov / 2) : 1;
  const head::Lens lens{g_lens.x * zoom, g_lens.y * zoom};
  head::Setup s;
  head::viewer_setup(s);
  s.height = s.width * lens.y / lens.x;
  s.life_size = c.mode == "life-size";
  s.zoom = std::min(1.f, lens.y / std::tan(kNormalFov / 2));  // aiming and other close-ups
  s.glass = config().stereo_convergence > 0 ? config().stereo_convergence : 4;
  g_zoom = s.zoom;
  static head::AimHold hold;
  s.aside = hold.step(g_aiming.load(std::memory_order_relaxed), xr::seconds());
  const head::Window w = head::look_through(s, lens, eyes);
  g_frame.part = head::part_of(w, lens);

  std::memcpy(g_start, reinterpret_cast<const void*>(camera), kCameraSize);
  std::memcpy(g_copy, g_start, kCameraSize);
  float world[16], moved[16];
  const Address from = at<Address>(camera + kWorldFrom);
  std::memcpy(world, reinterpret_cast<const void*>(from ? from : camera + kWorld), 64);
  std::memcpy(moved, world, 64);
  const float d[3] = {w.offset.x, -w.offset.z, w.offset.y};
  for (int i = 0; i < 3; ++i)
    for (int axis = 0; axis < 3; ++axis) moved[12 + i] += d[axis] * world[axis * 4 + i];
  std::memcpy(g_copy + kWorld, moved, 64);
  at<Address>(copy() + kWorldFrom) = 0;
  at<head::Part>(copy() + kPart) = g_frame.part;
  at<Address>(view + kViewCamera) = copy();
  at<Address>(graph + kGraphCamera) = copy();
  g_redirected.store(true, std::memory_order_release);

  g_unseen = 0;
  const StereoGeometry g{w.separation, w.convergence};
  stereo_set_head_geometry(&g);
  stereo_note_head_view({{moved[12], moved[13], moved[14]}, w.offset.x, w.offset.y, w.offset.z, g_frame.part.w, g_frame.part.h});
  const auto &l = eyes.left, &r = eyes.right;
  last_step_head({0, camera, {l.x, l.y, l.z}, {r.x, r.y, r.z}, {w.offset.x, w.offset.y, w.offset.z},
                  {g_frame.part.x, g_frame.part.y, g_frame.part.w, g_frame.part.h}, w.separation, w.convergence, eyes.tracking});
  std::lock_guard guard(g_stats_lock);
  if (!g_stats.applied || g_stats.skipped) ACO_LOG("head: on (%s)", c.mode.c_str());
  ++g_stats.applied;
  g_stats.skipped = nullptr;
  g_stats.window = w;
  g_stats.part = g_frame.part;
  std::memcpy(g_stats.game, world, 64);
  std::memcpy(g_stats.moved, moved, 64);
}

// Runs just after: builds the game's own camera too, and reads its frustum.
void after() {
  if (!g_building) return;
  g_building = false;
  const Address camera = g_frame.camera;
  const bool moved = g_redirected.load();
  float p[16];
  std::memcpy(p, reinterpret_cast<const void*>((moved ? copy() : camera) + kProjection), 64);
  if (moved) {
    // The job sets the angle and the near and far planes just before it builds.
    keep_renderer_state();
    std::memcpy(g_start + 0x40, g_copy + 0x40, kCameraSize - 0x40);
    // Gameplay projects points with these matrices: what the engine would have built without us.
    reinterpret_cast<void (*)(Address)>(image + kBuilder)(camera);
  }
  const float* own = reinterpret_cast<const float*>(camera + kProjection);
  if (own[0] > 0 && own[5] > 0 && at<int>(camera + kKind) == 0) g_lens = {camera, 1 / own[0], 1 / own[5], at<float>(camera + kFov)};
  else g_lens = {};
  std::lock_guard guard(g_stats_lock);
  ++g_stats.builds;
  g_stats.lens = g_lens;
  std::memcpy(g_stats.projection, p, 64);
}

void finished(Address graph) {
  if (!g_redirected.load(std::memory_order_acquire) || graph != g_frame.graph) return;
  {
    std::lock_guard guard(g_stats_lock);
    if (!std::memcmp(reinterpret_cast<const void*>(g_frame.camera), g_stats.moved, 64) && std::memcmp(g_stats.game, g_stats.moved, 64))
      ++g_stats.touched;  // must stay 0: the move never reaches the game's camera
  }
  give_back(false);
}
}  // namespace

uintptr_t head_camera_original(uintptr_t camera) { return camera == copy() ? g_frame.camera : camera; }

void head_camera_on_present() {
  const bool want = config().head.mode != "off";
  g_want.store(want);
  if (want) look_for_aiming();
  if (want && g_active && ++g_unseen == kUnseen) {
    const char* why = g_passed_over.exchange(nullptr);
    skip(why ? why : "no cameras are built");
    g_unseen = kUnseen;  // said once
  }
  if (want == g_active) return;
  if (want) {
    static bool failed = false;
    if (failed) return;
    if (!job_tap_set(JobUser::HeadCamera, {.target = kBuildCameras, .before = before, .after = after, .last = kLastJob, .finished = finished})) {
      failed = true;
      return;
    }
  } else {
    if (g_redirected.load()) return;  // the frame in flight first gets its camera back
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
    add("{\"active\":%s,\"builds\":%llu,\"applied\":%llu,\"finished\":%llu,\"late\":%llu,\"touched\":%llu,\"skipped\":%s", g_active ? "true" : "false",
        (unsigned long long)s.builds, (unsigned long long)s.applied, (unsigned long long)s.finished,
        (unsigned long long)s.late, (unsigned long long)s.touched, s.skipped ? json_str(s.skipped).c_str() : "null");
    add(",\"lens\":[%.5f,%.5f],\"fov\":%.5f", s.lens.x, s.lens.y, s.lens.fov);
    add(",\"offset\":[%.4f,%.4f,%.4f],\"part\":[%.5f,%.5f,%.5f,%.5f]", s.window.offset.x, s.window.offset.y,
        s.window.offset.z, s.part.x, s.part.y, s.part.w, s.part.h);
    add(",\"separation\":%.5f,\"convergence\":%.4f,\"game\":[", s.window.separation, s.window.convergence);
    for (int i = 0; i < 16; ++i) add("%s%.5f", i ? "," : "", s.game[i]);
    o += "],\"moved\":[";
    for (int i = 0; i < 16; ++i) add("%s%.5f", i ? "," : "", s.moved[i]);
    o += "],\"projection\":[";
    for (int i = 0; i < 16; ++i) add("%s%.5f", i ? "," : "", s.projection[i]);
    return o + "],\"openxr\":" + xr::session_status() + "}";
  });
}
}  // namespace aco

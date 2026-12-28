// hypxr-eyes' page from inside Wine (docs/OPENXR.md). It is a file, so a read-only mapping of it is the same
// memory the native writer has. Where it is:
//   PHAROS_EYES_PAGE           a Unix path, when set
//   QUIVER_LAB_RUN_DIR set     /lab/hypxr-eyes: a lab container has a runtime folder of its own and shares only
//                              the instance's lab folder (hypxr-eyes --page <instance>/lab/hypxr-eyes)
//   else                       $XDG_RUNTIME_DIR/hypxr-eyes; Quiver's launch namespace has the host's /run/user
#include "xr/eye_source.h"

#include <windows.h>

#include <atomic>
#include <mutex>
#include <string>

#include "core/log.h"
#include "core/unix_env.h"
#include "xr/eye_page.h"

namespace aco::xr {
namespace {
std::string page_path() {
  if (auto p = process_env("PHAROS_EYES_PAGE"); !p.empty()) return p;
  if (!process_env("QUIVER_LAB_RUN_DIR").empty()) return "/lab/hypxr-eyes";
  const auto dir = process_env("XDG_RUNTIME_DIR");
  return dir.empty() ? dir : dir + "/hypxr-eyes";
}

const EyePage* map_page(const std::string& path) {
  std::string name = "\\\\?\\unix" + path;  // any Unix path, whatever drives the prefix has
  std::replace(name.begin(), name.end(), '/', '\\');
  HANDLE file = CreateFileA(name.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, 0, nullptr);
  if (file == INVALID_HANDLE_VALUE) return nullptr;
  LARGE_INTEGER size{};
  const EyePage* page = nullptr;
  if (GetFileSizeEx(file, &size) && size.QuadPart >= LONGLONG(sizeof(EyePage)))
    if (HANDLE map = CreateFileMappingA(file, nullptr, PAGE_READONLY, 0, 0, nullptr)) {
      page = static_cast<const EyePage*>(MapViewOfFile(map, FILE_MAP_READ, 0, 0, sizeof(EyePage)));
      CloseHandle(map);
    }
  CloseHandle(file);
  return page;
}
std::atomic<const char*> g_from{nullptr};
}  // namespace

const char* page_status() { return g_from; }

double seconds() {
  static const double tick = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return 1. / double(f.QuadPart);
  }();
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return double(t.QuadPart) * tick;
}

bool page_eyes(const head::Eyes& rest, head::Eyes& out) {
  static std::mutex lock;
  static const EyePage* page = nullptr;
  static double next_try = 0;
  static bool seen = false, told = false;
  static int state = -1;
  static EyeHold hold;
  static EyeDistance distance;
  std::lock_guard guard(lock);
  const double now = seconds();
  if (!page && now >= next_try) {
    next_try = now + 2;
    static const std::string path = page_path();
    if (!path.empty()) page = map_page(path);
    if (page) ACO_LOG("eyes: %s", path.c_str());
    else if (!told) ACO_LOG("eyes: no hypxr-eyes (%s), a fixed viewer until it comes", path.empty() ? "XDG_RUNTIME_DIR is not set" : path.c_str());
    told = true;
  }
  // The writer reuses its file, so the mapping stays good when it stops and starts again.
  EyePage sample;
  head::Eyes live;
  const EyePageRead read = page ? read_eye_page(page, sample) : EyePageRead::no_page;
  // A writer that was killed leaves its last page behind, still saying it sees a viewer.
  static uint32_t sequence = 0;
  static double written = -1e9;
  if (read == EyePageRead::ok && sample.sequence != sequence) sequence = sample.sequence, written = now;
  const bool have = read == EyePageRead::ok && now - written < .5 && eyes_of(sample, live);
  seen |= have;
  // No tracker (not started, or not yet): the nominal viewer, and the picture eases to the real one when it's found.
  if (read != EyePageRead::busy)
    g_from = have ? live.tracking ? "tracked by the display" : "nobody seen, the last position is held"
             : page ? "a fixed viewer: hypxr-eyes stopped" : "a fixed viewer: hypxr-eyes isn't running";
  const head::Eyes* const given = have ? &live : nullptr;
  out = distance.step(hold.step(given, rest, now), given, rest, now);
  if (const int is = have ? live.tracking : 2; is != state && seen && read != EyePageRead::busy) {
    state = is;
    if (is == 2) ACO_LOG("eyes: hypxr-eyes stopped");
    else ACO_LOG("eyes: %s (%.63s)", is ? "a viewer is seen" : "no viewer, the last position is held", sample.source);
  }
  return true;
}
}  // namespace aco::xr

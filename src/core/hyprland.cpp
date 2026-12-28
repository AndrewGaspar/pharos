// Hyprland / HypXRland IPC from inside Wine (core/hyprland.h). Ported from torchbearer.
//
// Verified 2026-11-19: a Windows program under GE-Proton 11-12 connects an AF_UNIX stream socket
// to Z:\run\user\1000\hypr\<signature>\.socket.sock and gets hyprctl's replies (j/version).
//
// Request grammar: a Lua-configured session evaluates `dispatch X` as `return hl.dispatch(X)`
// (HyprCtl.cpp dispatchRequest), so the tag is set with
//     dispatch hl.dsp.window.tag({ tag = "+name", window = "address:0x…" })
// and a classic (hyprlang) session takes `dispatch tagwindow +name address:0x…`. We try the Lua form
// and fall back on "Invalid dispatcher". `+name` sets, `-name` unsets (TagKeeper::applyTag).
#include "core/hyprland.h"

#include <winsock2.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <cmath>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "core/log.h"

namespace aco {
namespace {

struct SockaddrUn {
  unsigned short sun_family;
  char sun_path[108];
};

std::string instance_root() {
  std::string xdg = process_env("XDG_RUNTIME_DIR");
  if (xdg.empty()) return {};
  std::string p = "Z:" + xdg + "/hypr/";
  for (auto& c : p)
    if (c == '/') c = '\\';
  return p;
}

SOCKET connect_instance(const std::string& dir) {
  std::string path = dir + "\\.socket.sock";
  SockaddrUn a{};
  if (path.size() >= sizeof(a.sun_path)) return INVALID_SOCKET;
  SOCKET s = socket(AF_UNIX, SOCK_STREAM, 0);
  if (s == INVALID_SOCKET) return s;
  a.sun_family = AF_UNIX;
  memcpy(a.sun_path, path.c_str(), path.size());
  if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0) return s;
  closesocket(s);
  return INVALID_SOCKET;
}

// A long-lived launcher can hand the game a signature from the previous desktop session.
// hyprctl's instance lock records the compositor PID and Wayland socket on separate lines.
// Recover only on the game's own display, and cache only an instance we actually connected to.
SOCKET connect_compositor() {
  static std::mutex mu;
  static std::string working;
  std::lock_guard lock(mu);
  const std::string root = instance_root();
  const std::string sig = process_env("HYPRLAND_INSTANCE_SIGNATURE");
  if (root.empty() || sig.empty()) return INVALID_SOCKET;
  const std::string preferred = root + sig;
  if (!working.empty()) {
    SOCKET s = connect_instance(working);
    if (s != INVALID_SOCKET) return s;
  }
  if (working != preferred) {
    SOCKET s = connect_instance(preferred);
    if (s != INVALID_SOCKET) {
      working = preferred;
      return s;
    }
  }
  working.clear();
  std::string display = process_env("WAYLAND_DISPLAY");
  if (display.empty()) return INVALID_SOCKET;
  const std::string runtime = process_env("XDG_RUNTIME_DIR") + "/";
  if (display.compare(0, runtime.size(), runtime) == 0) display.erase(0, runtime.size());
  WIN32_FIND_DATAA entry{};
  HANDLE it = FindFirstFileA((root + "*").c_str(), &entry);
  if (it == INVALID_HANDLE_VALUE) return INVALID_SOCKET;
  SOCKET s = INVALID_SOCKET;
  do {
    if (!(entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || entry.cFileName[0] == '.') continue;
    std::string dir = root + entry.cFileName;
    if (dir == preferred) continue;
    std::ifstream info(dir + "\\hyprland.lock");
    std::string pid, socket_name;
    if (!std::getline(info, pid) || !std::getline(info, socket_name)) continue;
    if (socket_name != display && socket_name != runtime + display) continue;
    s = connect_instance(dir);
    if (s != INVALID_SOCKET) {
      working = dir;
      ACO_LOG("hyprland: recovered compositor %s for Wayland display %s (inherited %s)",
              entry.cFileName, display.c_str(), sig.c_str());
      break;
    }
  } while (FindNextFileA(it, &entry));
  FindClose(it);
  return s;
}

// Find `"key": ` after `from` and before `end` in a JSON text; returns the position of the value.
size_t field(const std::string& j, const char* key, size_t from, size_t end) {
  std::string k = std::string("\"") + key + "\":";
  size_t p = j.find(k, from);
  if (p == std::string::npos || p >= end) return std::string::npos;
  p += k.size();
  while (p < j.size() && j[p] == ' ') p++;
  return p;
}

struct Client {
  std::string address, title, stereo;
  int x = 0, y = 0, w = 0, h = 0, monitor = -1, pid = 0;
  bool mapped = false, native_wayland = false, has_hsbs_tag = false, has_sbs_tag = false;
};

// Hyprland also puts an "address" inside each client's workspace. Consume the
// entire outer JSON object, including its nested fields and quoted title.
size_t object_end(const std::string& json, size_t begin) {
  unsigned depth = 0;
  bool quoted = false;
  for (size_t i = begin; i < json.size(); ++i) {
    const char ch = json[i];
    if (quoted && ch == '\\') ++i;
    else if (ch == '"') quoted = !quoted;
    else if (!quoted && ch == '{') ++depth;
    else if (!quoted && ch == '}' && !--depth) return i + 1;
  }
  return std::string::npos;
}
std::vector<Client> clients(const std::string& j) {
  std::vector<Client> out;
  size_t pos = 0;
  while ((pos = j.find('{', pos)) != std::string::npos) {
    const size_t end = object_end(j, pos);
    if (end == std::string::npos) break;
    Client c;
    size_t a = field(j, "address", pos, end);
    if (a != std::string::npos && j[a] == '"') c.address = j.substr(a + 1, j.find('"', a + 1) - a - 1);
    size_t m = field(j, "mapped", pos, end);
    c.mapped = m != std::string::npos && j.compare(m, 4, "true") == 0;
    const auto x = field(j, "xwayland", pos, end);
    c.native_wayland = x != std::string::npos && j.compare(x, 5, "false") == 0;
    size_t t = field(j, "title", pos, end);
    if (t != std::string::npos && j[t] == '"') c.title = j.substr(t + 1, j.find('"', t + 1) - t - 1);
    size_t s = field(j, "stereo", pos, end);
    if (s != std::string::npos && j[s] == '"') c.stereo = j.substr(s + 1, j.find('"', s + 1) - s - 1);
    size_t tags = field(j, "tags", pos, end);
    if (tags != std::string::npos && j[tags] == '[') {
      size_t close = std::min(j.find(']', tags), end);
      c.has_hsbs_tag = j.find("\"stereo-hsbs\"", tags) < close;
      c.has_sbs_tag = j.find("\"stereo-sbs\"", tags) < close;
    }
    size_t p = field(j, "pid", pos, end);
    if (p != std::string::npos) c.pid = atoi(j.c_str() + p);
    size_t mo = field(j, "monitor", pos, end);
    if (mo != std::string::npos) c.monitor = atoi(j.c_str() + mo);
    size_t z = field(j, "size", pos, end);
    if (z != std::string::npos && j[z] == '[') sscanf(j.c_str() + z, "[%d ,%d", &c.w, &c.h);
    z = field(j, "at", pos, end);
    if (z != std::string::npos && j[z] == '[') sscanf(j.c_str() + z, "[%d ,%d", &c.x, &c.y);
    if (!c.address.empty()) out.push_back(c);
    pos = end;
  }
  return out;
}

// This process's main window: the largest visible top-level window it owns.
HWND main_window() {
  struct Best {
    HWND h = nullptr;
    long area = 0;
  } best;
  EnumWindows(
      [](HWND h, LPARAM lp) -> BOOL {
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (pid != GetCurrentProcessId() || !IsWindowVisible(h) || GetWindow(h, GW_OWNER)) return TRUE;
        RECT r{};
        GetClientRect(h, &r);
        long area = long(r.right - r.left) * long(r.bottom - r.top);
        auto* b = reinterpret_cast<Best*>(lp);
        if (area > b->area) b->h = h, b->area = area;
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&best));
  return best.h;
}

// Wine's Win32 PID differs from the compositor's Unix PID. Confirm that changing
// this HWND's caption changes a mapped compositor client, then cache that client's
// address and Unix PID. A same-title window in another gamescope/desktop is common.
Client owned_client(HWND hwnd, const std::vector<Client>& all, bool startup) {
  static std::mutex mu;
  static HWND known_hwnd{};
  static Client known;
  std::lock_guard lk(mu);
  DWORD pid = 0;
  if (!hwnd || !GetWindowThreadProcessId(hwnd, &pid) || pid != GetCurrentProcessId()) return {};
  if (hwnd == known_hwnd) {
    for (const auto& c : all)
      if (c.mapped && c.pid == known.pid && c.address == known.address) return c;
  }
  known_hwnd = nullptr;
  known = {};

  // Call the default caption handler directly. The window thread may be waiting on
  // the render thread creating this swapchain, so do not send it a synchronous message.
  const size_t len = DefWindowProcW(hwnd, WM_GETTEXTLENGTH, 0, 0);
  std::wstring old(len + 1, L'\0');
  old.resize(DefWindowProcW(hwnd, WM_GETTEXT, old.size(), reinterpret_cast<LPARAM>(old.data())));
  if (!startup) {
    // A headless game has no client on the desktop. Avoid perturbing its caption on
    // every background poll. Special characters need JSON escaping; probe those directly.
    char title[2048];
    if (WideCharToMultiByte(CP_UTF8, 0, old.c_str(), -1, title, sizeof title, nullptr, nullptr) &&
        !strpbrk(title, "\\\"\b\f\n\r\t") &&
        std::none_of(all.begin(), all.end(), [&](const Client& c) { return c.mapped && c.title == title; }))
      return {};
  }
  char tag[40];
  snprintf(tag, sizeof tag, "[pharos-%08lx-%08lx]", GetCurrentProcessId(), GetTickCount());
  const std::wstring marked(tag, tag + strlen(tag));
  if (!DefWindowProcW(hwnd, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(marked.c_str()))) return {};
  // Query immediately; Xwayland may need a few refreshes to publish the caption.
  for (int i = 0; i < 12 && !known_hwnd; i++) {
    if (i) Sleep(20);
    for (const auto& c : clients(hypr_request("j/clients"))) {
      if (c.mapped && c.pid > 0 && c.title == tag) {
        known = c;
        known_hwnd = hwnd;
        break;
      }
    }
  }
  wchar_t current[48]{};
  DefWindowProcW(hwnd, WM_GETTEXT, 48, reinterpret_cast<LPARAM>(current));
  if (current == marked)
    DefWindowProcW(hwnd, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(old.c_str()));
  return known;
}

// Monitors in `j/monitors`: HypXRland reports `"stereo": "sbs"` on a side-by-side stereo output (an XReal in 3D mode
// under `monitor = …, stereo:sbs`), and `"sr"` on an eye-tracked one (Odyssey 3D): that is an ordinary monitor in 2D
// and turns 3D on while a window with a stereo layout is visible. Only the first counts as a stereo display for
// mode=auto here: an eye-tracked monitor is just as often meant for 2D. Which it is this time, Quiver says
// (auto_stereo).
struct Monitor {
  int id = -1, x = 0, y = 0, width = 0, height = 0;
  int place = -1, places = 0;  // Hyprland gives X the monitors in this order, from left to right
  double hz = 0, scale = 1;
  std::string name, layout;
  bool stereo() const { return layout == "sbs"; }
};
std::string text(const std::string& j, const char* key, size_t from, size_t end) {
  const size_t v = field(j, key, from, end);
  return v == std::string::npos || j[v] != '"' ? "" : j.substr(v + 1, j.find('"', v + 1) - v - 1);
}
double number(const std::string& j, const char* key, size_t from, size_t end) {
  const size_t v = field(j, key, from, end);
  return v == std::string::npos ? 0 : atof(j.c_str() + v);
}
std::vector<Monitor> monitors(const std::string& j) {
  // Each monitor object has a "description" (its nested workspace objects, which also carry an
  // "id", don't): a monitor spans from the "id" before its description to the "id" before the
  // next monitor's description.
  std::vector<size_t> starts;
  for (size_t d = j.find("\"description\":"); d != std::string::npos; d = j.find("\"description\":", d + 1)) {
    size_t id = j.rfind("\"id\":", d);
    if (id != std::string::npos) starts.push_back(id);
  }
  std::vector<Monitor> out;
  for (size_t i = 0; i < starts.size(); i++) {
    size_t pos = starts[i], end = i + 1 < starts.size() ? starts[i + 1] : j.size();
    Monitor m;
    size_t v = field(j, "id", pos, end);
    if (v != std::string::npos) m.id = atoi(j.c_str() + v);
    m.name = text(j, "name", pos, end);
    m.layout = text(j, "stereo", pos, end);
    m.x = int(number(j, "x", pos, end));
    m.y = int(number(j, "y", pos, end));
    m.width = int(number(j, "width", pos, end));
    m.height = int(number(j, "height", pos, end));
    m.hz = number(j, "refreshRate", pos, end);
    if (const double scale = number(j, "scale", pos, end); scale > 0) m.scale = scale;
    m.place = int(out.size());
    m.places = int(starts.size());
    out.push_back(m);
  }
  return out;
}

// -1 unknown (not Hyprland / no answer), 0 the game's monitor is mono, 1 it is a stereo output.
std::atomic<int> g_display_stereo{-1};
std::atomic<HWND> g_swapchain_window{nullptr};

// The focused desktop output can belong to a different game or the host of a stream.
int display_stereo(HWND hwnd, Client& me, bool startup, std::vector<Client>* observed = nullptr, Monitor* on = nullptr) {
  auto reply = hypr_request("j/clients");
  if (reply.empty()) return -1;
  auto all = clients(reply);
  me = owned_client(hwnd, all, startup);
  if (observed) *observed = std::move(all);
  if (!me.mapped || me.monitor < 0) return 0;
  for (const auto& m : monitors(hypr_request("j/monitors")))
    if (m.id == me.monitor) {
      if (on) *on = m;
      return m.stereo() ? 1 : 0;
    }
  return -1;
}

std::mutex g_mu;
// The worker lives for the process. An auto-reset event remembers a change during an IPC request.
HANDLE wake_event() {
  static HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  return wake;
}
bool g_pinned = false;
std::string g_want;     // tag to keep on the window ("" = none)
std::string g_applied;  // tag currently applied
std::string g_address;  // window it is applied to
int g_pid = 0;
std::atomic<bool> g_thread{false};
std::optional<HyprView> g_view;

void note_view(HWND hwnd, const Client& c, const Monitor& m) {
  std::lock_guard lk(g_mu);
  if (g_pinned && hwnd != g_swapchain_window.load()) return;
  if (c.address.empty() || m.id < 0) g_view.reset();
  else {
    const auto pixels = [&](int logical) { return int(std::lround(logical * m.scale)); };
    g_view = HyprView{m.name, m.layout, m.width, m.height, m.hz, m.scale, m.place, m.places, !c.stereo.empty(), c.stereo,
                      pixels(c.x - m.x), pixels(c.y - m.y), pixels(c.w), pixels(c.h)};
  }
}

std::string tag_request(const std::string& sign_tag, const std::string& address) {
  std::string r = hypr_request("dispatch hl.dsp.window.tag({ tag = \"" + sign_tag + "\", window = \"address:" +
                               address + "\" })");
  if (r.find("Invalid dispatcher") != std::string::npos)  // classic config
    r = hypr_request("dispatch tagwindow " + sign_tag + " address:" + address);
  return r;
}

void step() {
  HWND hwnd;
  bool pinned;
  {
    std::lock_guard lk(g_mu);
    hwnd = g_swapchain_window.load();
    pinned = g_pinned;
  }
  if (!pinned && !IsWindow(hwnd)) hwnd = main_window();
  Client client;
  std::vector<Client> observed;
  Monitor monitor;
  int ds = display_stereo(hwnd, client, false, &observed, &monitor);
  note_view(hwnd, client, monitor);
  std::string want;
  {
    std::lock_guard lk(g_mu);
    if (g_pinned && hwnd != g_swapchain_window.load()) return;
    if (ds != g_display_stereo.exchange(ds))
      ACO_LOG("hyprland: the game's display is %s", ds == 1 ? "a stereo (side-by-side) output" : monitor.layout == "sr" ? "a monitor that turns 3D on for a stereo window" : ds == 0 ? "mono" : "unknown");
    want = g_want;
  }
  // How the compositor shows the window right after its tag changed.
  auto look_again = [&] {
    for (const auto& c : clients(hypr_request("j/clients")))
      if (c.address == client.address && c.pid == client.pid) note_view(hwnd, c, monitor);
  };
  // Only this worker updates the applied tag. Its socket requests never hold the render thread's mutex.
  if (ds == -1 && client.address.empty()) return;
  if (client.address != g_address || client.pid != g_pid) {
    // Remove our tag only if this is still the client to which it was applied.
    for (const auto& old : observed)
      if (!g_applied.empty() && old.address == g_address && old.pid == g_pid) {
        if (tag_request("-" + g_applied, g_address) != "ok") return;
        break;
      }
    g_applied.clear();
    g_address = client.address;
    g_pid = client.pid;
  }
  if (g_address.empty() || want == g_applied) return;
  if (!g_applied.empty()) {
    if (tag_request("-" + g_applied, g_address) != "ok") return;
    g_applied.clear();
    look_again();
  }
  // A tag that was already present belongs to the user or another compositor rule.
  if ((want == "stereo-hsbs" && client.has_hsbs_tag) || (want == "stereo-sbs" && client.has_sbs_tag)) return;
  std::string r = want.empty() ? "ok" : tag_request("+" + want, g_address);
  ACO_LOG("hyprland: window %s (\"%s\", %dx%d): tag %s -> %s", client.address.c_str(), client.title.c_str(), client.w, client.h,
          want.empty() ? "(cleared)" : want.c_str(), r.substr(0, 120).c_str());
  if (r != "ok") return;
  g_applied = want;
  if (!want.empty()) look_again();
}

void thread_main() {
  HANDLE wake = wake_event();
  for (;;) {
    step();
    if (wake) WaitForSingleObject(wake, 1000);
    else Sleep(1000);
  }
}

}  // namespace

bool hypr_available() { return !process_env("HYPRLAND_INSTANCE_SIGNATURE").empty() && !instance_root().empty(); }

const LaunchDisplay& launch_display() {
  static const LaunchDisplay d = read_launch_display(process_env);
  return d;
}

bool display_hint_sbs() { return launch_display().layout == LaunchDisplay::Layout::sbs; }

void display_hint_log(const std::string& mode, const std::string& output) {
  static std::atomic<bool> logged{false};
  if (logged.exchange(true)) return;
  const LaunchDisplay& d = launch_display();
  if (!d.odd.empty())
    ACO_LOG("stereo: display hint QUIVER_DISPLAY_STEREO=%s not understood; deciding as on the desktop", d.odd.c_str());
  if (!display_hint_sbs()) {
    using L = LaunchDisplay::Layout;
    if (d.told())
      ACO_LOG("display: Quiver started this for a display in %s%s%s (%s), %dx%d, %dx%d for each eye, %g Hz", d.mode.empty() ? "an unnamed mode" : d.mode.c_str(),
              d.tracking.empty() ? "" : ", tracked by ", d.tracking.c_str(), d.layout == L::hsbs ? "hsbs" : d.layout == L::mono ? "mono" : "no layout", d.width,
              d.height, d.eye_width, d.eye_height, d.hz);
    return;
  }
  const char* m = mode == "auto" ? "auto = stereo (the display is side by side)"
                  : mode == "sbs" ? "sbs (stereo)"
                                  : "off (kept: 2D)";
  const char* o = output == "auto" ? "auto = sbs (full side by side, a 2x-wide swapchain)"
                  : output == "sbs" ? "sbs (full side by side)"
                                    : "hsbs (kept)";
  ACO_LOG("stereo: display hint QUIVER_DISPLAY_STEREO=sbs (a side-by-side stream): mode %s, output %s; "
          "Hyprland not asked, no window tag",
          m, o);
}

bool stereo_output_full(const std::string& output) {
  return output == "sbs" || (output == "auto" && display_hint_sbs());
}

std::string hypr_request(const std::string& req) {
  static bool wsa = [] {
    WSADATA w;
    return WSAStartup(MAKEWORD(2, 2), &w) == 0;
  }();
  if (!wsa) return {};
  SOCKET s = connect_compositor();
  if (s == INVALID_SOCKET) return {};
  std::string out;
  DWORD tmo = 2000;
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tmo), sizeof tmo);
  if (send(s, req.data(), int(req.size()), 0) == int(req.size())) {
    char buf[8192];
    int n;
    while ((n = recv(s, buf, sizeof buf, 0)) > 0) out.append(buf, size_t(n));
  }
  closesocket(s);
  return out;
}

void hypr_start() {
  if (g_thread.exchange(true)) return;
  if (display_hint_sbs()) return;  // a stream's display: nothing to ask, no window to tag
  if (!hypr_available()) {
    ACO_LOG("hyprland: not running under Hyprland (no HYPRLAND_INSTANCE_SIGNATURE)");
    return;  // g_thread stays true: don't retry
  }
  std::thread(thread_main).detach();
}

void hypr_watch_window(HWND hwnd) {
  if (display_hint_sbs()) return;
  {
    std::lock_guard lk(g_mu);
    if (g_pinned && hwnd == g_swapchain_window.load()) return;
    g_pinned = true;
    g_want.clear();
    g_swapchain_window = hwnd;
    g_display_stereo = -1;
    g_view.reset();
  }
  if (HANDLE wake = wake_event()) SetEvent(wake);
  hypr_start();
}

void hypr_set_window_tag(const std::string& tag) {
  if (display_hint_sbs()) return;  // the stream client tags its own window
  bool changed;
  {
    std::lock_guard lk(g_mu);
    changed = g_want != tag;
    g_want = tag;
  }
  if (changed) {
    if (HANDLE wake = wake_event()) SetEvent(wake);
    if (!tag.empty()) ACO_LOG("hyprland: keeping window tag %s on this process's window", tag.c_str());
  }
  hypr_start();
}

bool hypr_view(HyprView& out) {
  std::lock_guard lk(g_mu);
  if (g_view) out = *g_view;
  return g_view.has_value();
}

int hypr_display_stereo() { return display_hint_sbs() ? 1 : g_display_stereo.load(); }

int auto_stereo() {
  const int told = launch_display().auto_stereo();
  return told < 0 ? hypr_display_stereo() : told;
}

int auto_stereo_now(HWND hwnd) {
  const int told = launch_display().auto_stereo();
  return told < 0 || display_hint_sbs() ? hypr_display_stereo_now(hwnd) : told;
}

bool hypr_native_stereo_window(HWND hwnd) {
  if (!hwnd || !hypr_available() || display_hint_sbs()) return false;
  Client me;
  return display_stereo(hwnd, me, true) == 1 && me.native_wayland;
}

int hypr_display_stereo_now(HWND hwnd) {
  if (display_hint_sbs()) return g_display_stereo = 1;
  if (!hypr_available()) return -1;
  if (hwnd) g_swapchain_window = hwnd;
  Client me;
  int ds = display_stereo(hwnd ? hwnd : main_window(), me, true);
  g_display_stereo = ds;
  return ds;
}

bool hypr_prepare_splash_stereo(HWND hwnd, bool forced, bool* added_tag) {
  if (added_tag) *added_tag = false;
  if (!IsWindowVisible(hwnd)) return false;
  if (display_hint_sbs()) return true;  // the stream's display is side by side; no tag to add
  if (!hypr_available()) return forced;
  Client me;
  int ds = display_stereo(hwnd, me, true);
  if (!me.mapped) return forced && ds == -1;
  // Untagged, HypXRland shows it as it is: two squeezed halves. Tagged, an eye-tracked monitor's lens would go on
  // for the logo, off and on again. Any other compositor leaves the splitting to the display.
  if (ds != 1) return forced && me.stereo.empty();
  if (me.stereo == "hsbs") return true;
  if (me.has_hsbs_tag) return false;  // An existing rule overrode the tag.

  // The splash worker draws into the original HWND at its original size. A
  // windowed splash needs the same hsbs-always rule as the game's native-size
  // stereo surface. Wait for the compositor to confirm that it will split the
  // two eyes before replacing the intact mono artwork.
  tag_request("+stereo-hsbs", me.address);
  for (const auto& c : clients(hypr_request("j/clients"))) {
    if (c.address == me.address && c.pid == me.pid && c.mapped) {
      if (c.stereo == "hsbs") {
        if (added_tag) *added_tag = true;
        return true;
      }
      tag_request("-stereo-hsbs", me.address);
      break;
    }
  }
  return false;
}

void hypr_clear_splash_stereo(HWND hwnd) {
  if (!IsWindow(hwnd) || display_hint_sbs() || !hypr_available()) return;
  Client me = owned_client(hwnd, clients(hypr_request("j/clients")), true);
  if (me.mapped && me.stereo == "hsbs") tag_request("-stereo-hsbs", me.address);
}

}  // namespace aco

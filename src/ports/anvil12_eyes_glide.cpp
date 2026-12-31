// Counts what a glide of the eyes' distance in play would meet, and glides nothing yet (docs/STEREO_PLAN.md, "The limit in play: the eyes glide").
// Lab only: without [eyes] glide_count=N at the start nothing here runs. With it the log says every N frames:
// - which blocks of constants hold moved rows that are as they were while a queue may still read them: such a block couldn't take a new distance;
// - which listed rows hold this frame's camera and which the last frame's, as seen while the two stand apart;
// - whether DLSS is recorded in the frame in which it is submitted: the shift for the screen comes from the one, the blocks' distance from the other;
// - how near things are, for three parts of the picture.
// Each submission gets a signal on its own queue for this. Nothing waits for it, and nothing in the picture changes.
#include <algorithm>
#include <cmath>
#include <deque>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "core/kept.h"
#include "core/log.h"
#include "ports/anvil12_eyes_hook.h"

namespace anvil12::eyes::glide {
namespace {
using Q = ID3D12CommandQueue;
constexpr double parts[3] = {.02, .05, .1};
struct Queue {
  Q* queue{};
  ComPtr<ID3D12Fence> fence;
  UINT64 value{};  // of the submission that was begun last. Goes on counting when the place gets another queue
};
struct Look {
  UINT64 number{};
  camera::Main camera;
  UINT64 after[queues]{};
};
struct Seen {
  unsigned times[5]{};  // by Row::Whose
};
struct State {
  Queue of[queues];
  // Since the last lines:
  unsigned since{}, frames{}, blocks{}, held{}, held_now{}, most_held{}, free_frames{}, longest{};
  std::string longest_by;
  std::map<std::string, std::pair<unsigned, unsigned>> by;  // by shader and size: blocks, the longest run
  unsigned step{1}, steps{}, lagging{}, waits{}, longest_wait{};
  unsigned recorded{}, ahead{}, furthest{}, joined[2]{}, early{}, again{};
  LONGLONG ticks{};
  std::vector<double> near_by[3];
  double lens[2]{};
  // Since the start:
  std::map<const rows::Rule*, std::map<UINT, Seen>> rows;
  std::deque<Look> looks;
  UINT64 looked{};
};
std::mutex g_lock;  // everything below; taken after g_submitting
auto& g = aco::kept<State>();
std::atomic<unsigned> g_every{};

std::string kind(const Pipeline* p, UINT size) { return (p && !p->shaders.empty() ? p->shaders : std::string("?")) + "/" + std::to_string(size); }
void say(unsigned frame, double apart) {  // with g_lock, so nothing here may ask for what g_submitting guards
  const double n = std::max(g.frames, 1u);
  ACO_LOG("eyes: glide count, frames %u to %u: %.1f blocks with moved rows a frame; %.2f of them as they were and still read, at most %u, none in %u of %u frames; the longest %u frames in a row, %s", g.since, frame, g.blocks / n,
          g.held / n, g.most_held, g.free_frames, g.frames, g.longest, g.longest ? g.longest_by.c_str() : "none");
  ACO_LOG("eyes: glide count: a glide could have made %u steps in %u frames, and waited %u frames at the longest", g.steps, g.frames, std::max(g.longest_wait, g.waits));
  if (!g.by.empty()) {
    std::vector<std::pair<std::string, std::pair<unsigned, unsigned>>> all(g.by.begin(), g.by.end());
    std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return a.second.first > b.second.first; });
    for (size_t i = 0; i < std::min<size_t>(all.size(), 8); ++i) ACO_LOG("eyes: glide count: still read: %s: %u blocks, %u frames in a row", all[i].first.c_str(), all[i].second.first, all[i].second.second);
    if (all.size() > 8) ACO_LOG("eyes: glide count: still read: and %zu kinds more", all.size() - 8);
  }
  ACO_LOG("eyes: glide count: DLSS recorded in another frame than submitted: %u of %u, at most %u frames before", g.ahead, g.recorded, g.furthest);
  if (!g.near_by[0].empty()) {
    const double screen = convergence();
    const auto at = [&](int i, double part) {
      auto& v = g.near_by[i];
      const auto k = v.begin() + ptrdiff_t(double(v.size() - 1) * part);
      std::nth_element(v.begin(), k, v.end());
      return *k;
    };
    const auto crossed = [&](double z) { return z > 0 ? std::max(0., 50 * apart * g.lens[1] * (1 / z - (screen > 0 ? 1 / screen : 0))) : 0; };  // percent of the width
    double z[3][2];
    for (int i = 0; i < 3; ++i) z[i][0] = at(i, 0), z[i][1] = at(i, .5);
    ACO_LOG("eyes: glide count: nearer than this at 2, 5 and 10 %% of the picture: %.2f %.2f %.2f m at the nearest, %.2f %.2f %.2f m in the middle of %zu frames; in front of the screen by %.1f %.1f %.1f %% and %.1f %.1f %.1f %%; lens %.3f to %.3f, %.1f mm apart, screen %.2f m",
            z[0][0], z[1][0], z[2][0], z[0][1], z[1][1], z[2][1], g.near_by[0].size(), crossed(z[0][0]), crossed(z[1][0]), crossed(z[2][0]), crossed(z[0][1]), crossed(z[1][1]), crossed(z[2][1]), g.lens[0], g.lens[1],
            apart * 1000, screen);
  } else ACO_LOG("eyes: glide count: no depth was seen");
  LARGE_INTEGER hz;
  QueryPerformanceFrequency(&hz);
  ACO_LOG("eyes: glide count: rows moved after a block's first use: %u blocks later in the same frame, %u in a later one; the count itself takes %.0f us a frame, of all threads together", g.joined[0], g.joined[1],
          double(g.ticks) * 1e6 / double(hz.QuadPart) / n);
  ACO_LOG("eyes: glide count: blocks moved before the main camera of their frame was known: %u; that camera changed again within a frame %u times", g.early, g.again);
  std::vector<std::pair<std::string, std::string>> lines;
  for (const auto& [rule, rows] : g.rows) {
    std::string text, never;
    unsigned early = 0;
    for (const auto& [row, seen] : rows) {
      const auto& t = seen.times;
      if (row == ~0u) {
        early = t[Row::early];
        continue;
      }
      const auto at = " " + std::to_string(row);
      if (t[Row::now] || t[Row::before]) text += at + (t[Row::now] && t[Row::before] ? " BOTH" : "") + " now " + std::to_string(t[Row::now]) + " before " + std::to_string(t[Row::before]) + ",";
      else if (!t[Row::part]) never += at;
    }
    if (!never.empty()) text += " never found:" + never + ",";
    if (!rule->clips.empty() || !rule->relatives.empty()) {  // they need a mark from the shader
      text += " not found by value:";
      for (const UINT c : rule->clips) text += " c" + std::to_string(c);
      for (const auto& r : rule->relatives) text += " r" + std::to_string(r.from) + "-" + std::to_string(r.to);
      text += ',';
    }
    if (early) text += (rows.size() == 1 ? " only met before the camera of its frame, " : " not judged before the camera of its frame, ") + std::to_string(early) + " times,";
    if (text.empty()) continue;
    text.pop_back();
    lines.push_back({rule->group + "/" + std::to_string(rule->size) + " " + rule->digest, text});
  }
  std::sort(lines.begin(), lines.end());
  for (const auto& [name, text] : lines) ACO_LOG("eyes: glide count: rows of %s:%s", name.c_str(), text.c_str());
}
}  // namespace

void start(unsigned every) {
  g_every = every;
  if (every) ACO_LOG("eyes: what a glide of the eyes' distance would meet is counted, a word every %u frames", every);
}
bool counts() { return g_every.load(std::memory_order_relaxed) != 0; }
int begins(Q* queue) {
  std::lock_guard guard(g_lock);
  for (auto& q : g.of)
    if (q.queue == queue) return ++q.value, int(&q - g.of);
  for (auto& q : g.of) {
    if (q.queue) continue;
    if (FAILED(g_device->CreateFence(q.value, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&q.fence)))) break;
    q.queue = queue, ++q.value;
    return int(&q - g.of);
  }
  EYES_NOTE("glide count: a queue has no fence: what it reads is counted as never read");
  return -1;
}
UINT64 value(int queue) {
  std::lock_guard guard(g_lock);
  return g.of[queue].value;
}
void sent(Q* queue) {
  std::lock_guard guard(g_lock);
  for (auto& q : g.of)
    if (q.queue == queue && FAILED(queue->Signal(q.fence.Get(), q.value))) EYES_NOTE("glide count: a queue takes no signal");
}
void done(UINT64 (&until)[queues]) {
  std::lock_guard guard(g_lock);
  for (int i = 0; i < queues; ++i) until[i] = g.of[i].queue ? g.of[i].fence->GetCompletedValue() : ~0ull;
}
void gone(Q* queue) {  // it is released, so all that it ran is done
  std::lock_guard guard(g_lock);
  for (auto& q : g.of)
    if (q.queue == queue) q.queue = nullptr, q.fence.Reset();
}
void met(const Pipeline* by, UINT size, bool held, unsigned run, unsigned& step) {
  std::lock_guard guard(g_lock);
  ++g.blocks;
  if (!held) return void(step = g.step);
  ++g.held, ++g.held_now, g.lagging += step != g.step;
  const auto name = kind(by, size);
  auto& one = g.by[name];
  ++one.first, one.second = std::max(one.second, run);
  if (run > g.longest) g.longest = run, g.longest_by = name;
}
void written(unsigned& step) {
  std::lock_guard guard(g_lock);
  step = g.step;
}
// About every fourth frame, but at no fixed step: a row that changes sides by turns would be met on the same one each time (seen in the test).
bool judges(const camera::Main& c) { return c.known && g_frame * 0x9e3779b1u >> 30 == 0 && camera::apart(c.eye, c.eye_before) >= std::max(.005, 4 * camera::slack(c.eye)); }
void judge(const std::vector<const rows::Rule*>& rules, const std::vector<camera::Field>& fields, UINT size, std::vector<Row>& out) {
  for (const auto* r : rules) {
    for (const auto& f : fields)
      if (r->moves(f)) out.push_back({r, f.at / 4, f.before ? Row::before : Row::now});
    for (const auto& s : r->spans)
      for (UINT row = s.from; row <= s.to && (row + 1) * 16 <= size; row += std::max(s.step, 1u)) {
        const auto f = std::find_if(fields.begin(), fields.end(), [&](const auto& f) { return row * 4 >= f.at && row * 4 < f.at + f.vectors * 4u; });
        if (f == fields.end()) out.push_back({r, row, Row::none});
        else if (row * 4 != f->at || !r->moves(*f)) out.push_back({r, row, Row::part});
      }
    if (r->spans.empty()) out.push_back({r, r->clips.empty() ? 0 : r->clips[0], Row::part});  // so that the rule is named
  }
}
void judged(const std::vector<Row>& all) {
  std::lock_guard guard(g_lock);
  for (const auto& r : all) ++g.rows[r.rule][r.row].times[r.whose];
}
void early() {
  std::lock_guard guard(g_lock);
  ++g.early;
}
void camera_again() {
  std::lock_guard guard(g_lock);
  ++g.again;
}
void joined(bool same_frame) {
  std::lock_guard guard(g_lock);
  ++g.joined[!same_frame];
}
void took(LONGLONG ticks) {
  std::lock_guard guard(g_lock);
  g.ticks += ticks;
}
void upscaled(unsigned recorded_in) {
  std::lock_guard guard(g_lock);
  const unsigned late = g_frame - recorded_in;
  ++g.recorded, g.ahead += late != 0, g.furthest = std::max(g.furthest, late);
}
void frame() {  // at a present, before the distance changes
  if (!counts() || !g_set.submit) return;
  const auto camera = main_camera();
  const double apart = moving().distance;
  const UINT64 newest = comfort::newest_look();
  std::lock_guard guard(g_lock);
  if (newest > g.looked && camera.known && g.looks.size() < 32) {
    Look look{newest, camera};
    for (int i = 0; i < queues; ++i) look.after[i] = g.of[i].value;
    g.looks.push_back(look), g.looked = newest;
  }
  while (!g.looks.empty()) {
    const auto& l = g.looks.front();
    bool ready = true;
    for (int i = 0; i < queues; ++i) ready &= !g.of[i].queue || g.of[i].fence->GetCompletedValue() >= l.after[i];
    if (!ready) break;
    double z[3];
    if (comfort::nearest_at(l.number, l.camera, parts, z)) {
      for (int i = 0; i < 3; ++i) g.near_by[i].push_back(z[i]);
      const double lens = l.camera.across;
      g.lens[0] = g.lens[0] > 0 ? std::min(g.lens[0], lens) : lens, g.lens[1] = std::max(g.lens[1], lens);
    }
    g.looks.pop_front();
  }
  if (!g.frames++) g.since = g_frame;
  g.most_held = std::max(g.most_held, g.held_now), g.free_frames += !g.held_now, g.held_now = 0;
  if (std::exchange(g.lagging, 0u)) ++g.waits;
  else ++g.step, ++g.steps, g.longest_wait = std::max(g.longest_wait, std::exchange(g.waits, 0u));
  if (g.frames < g_every) return;
  say(g_frame, apart);
  g.frames = g.blocks = g.held = g.most_held = g.free_frames = g.longest = g.steps = g.longest_wait = g.recorded = g.ahead = g.furthest = g.joined[0] = g.joined[1] = g.early = g.again = 0, g.ticks = 0;
  g.by.clear(), g.lens[0] = g.lens[1] = 0;
  for (auto& v : g.near_by) v.clear();
}
}  // namespace anvil12::eyes::glide

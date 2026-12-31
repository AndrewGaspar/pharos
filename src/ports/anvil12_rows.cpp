#include "ports/anvil12_rows.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "core/log.h"

#ifdef EYES_PACKAGE
#define ROWS_FILE "sternlight-rows.txt"
#else
#define ROWS_FILE "anvil12-rows.txt"
#endif
namespace anvil12::rows {
namespace {
std::deque<Rule> g_rules;
std::vector<const Rule*> g_any, g_unnamed;  // for every pipeline, and for those whose shaders have no name
std::unordered_map<std::string, std::vector<const Rule*>> g_by_digest, g_by_targets;
std::unordered_set<std::string> g_known, g_blur, g_compose, g_interface, g_land;
std::unordered_map<std::string, Once> g_once;
std::unordered_map<std::string, std::vector<Slot>> g_same;

// Numbers for the groups' names, in the order they are first heard of: a setting can name one before the list is read.
std::mutex g_names_lock;
std::vector<std::string> g_names;
uint64_t bit_of(const std::string& name) {
  std::lock_guard guard(g_names_lock);
  size_t n = std::find(g_names.begin(), g_names.end(), name) - g_names.begin();
  if (n == g_names.size()) g_names.push_back(name);
  return n < 64 ? uint64_t(1) << n : 0;
}
std::vector<std::string> split(const std::string& text) {
  std::vector<std::string> parts(1);
  for (const char c : text)
    if (c == ',')
      parts.emplace_back();
    else if (c > ' ' && c < 127)
      parts.back() += c;
  std::erase(parts, "");
  return parts;
}

bool spans(const std::string& text, Rule& rule) {
  // 7,166-197,23+45,c0,r22-85,p0-1023
  std::istringstream parts(text);
  for (std::string part; std::getline(parts, part, ',');) {
    unsigned a{}, b{};
    char sign{}, rest{};
    if (sscanf(part.c_str(), "c%u%c", &a, &rest) == 1) {
      rule.clips.push_back(a);
      continue;
    }
    const bool relative = part.starts_with('r'), place = part.starts_with('p');
    auto& out = relative ? rule.relatives : place ? rule.places : rule.spans;
    const int n = sscanf(part.c_str() + (relative || place), "%u%c%u%c", &a, &sign, &b, &rest);
    if (n == 1)
      out.push_back({a, a, 1});
    else if (n == 3 && sign == '-' && b >= a)
      out.push_back({a, b, 1});
    else if (n == 3 && sign == '+' && b)
      out.push_back({a, UINT_MAX, b});
    else
      return false;
  }
  return !rule.spans.empty() || !rule.clips.empty() || !rule.relatives.empty() || !rule.places.empty();
}
std::vector<std::string> digests_in(const Pipeline& p) {
  std::vector<std::string> digests;
  // " vs=<32 digits>": as anvil12_device.cpp writes them.
  for (size_t at = 0; (at = p.text.find("s=", at)) != std::string::npos; at += 2) {
    const auto digest = p.text.substr(at + 2, 32);
    if (digest.size() != 32 || digest.find_first_not_of("0123456789abcdef") != std::string::npos) continue;
    digests.push_back(digest);
  }
  return digests;
}
void read() {
  const auto path = aco::module_dir() + L"\\" ROWS_FILE;
  FILE* file = _wfopen(path.c_str(), L"rb");
  if (!file) return ACO_LOG("shift: no " ROWS_FILE " beside the DLL: nothing will move");
  std::string text;
  char buffer[4096];
  while (const size_t n = fread(buffer, 1, sizeof(buffer), file)) text.append(buffer, n);
  fclose(file);
  std::istringstream lines(text);
  for (std::string line; std::getline(lines, line);) {
    std::istringstream words(line);
    std::string key, list;
    Rule rule;
    if (!(words >> key)) continue;
    if (key == "known") {
      if (words >> key) g_known.insert(key);
      continue;
    }
    if (key == "watch") {
      if (!(words >> list >> key)) continue;
      if (list == "motionblur") g_blur.insert(key);
      if (list == "compose") g_compose.insert(key);
      if (list == "interface") g_interface.insert(key);
      if (list == "land") g_land.insert(key);
      if (std::string where; (list == "particles" || list == "plants" || list == "streaming" || list == "exposure" || list == "same") && words >> where) {
        std::vector<Slot> slots;
        for (const auto& s : split(where)) {
          Slot slot{};
          char rest{};
          if (sscanf(s.c_str(), "u%u/space%u%c", &slot.base, &slot.space, &rest) != 2) {
            slots.clear();
            break;
          }
          slots.push_back(slot);
        }
        if (slots.empty()) ACO_LOG("shift: no list of what the shader %s writes: %s", key.c_str(), where.c_str());
        else if (list == "same") g_same[key] = slots;
        else g_once[key] = {slots, list == "plants" ? plants : list == "streaming" ? streaming : list == "exposure" ? exposure : splashes};
      }
      continue;
    }
    if (!(words >> rule.group >> rule.space >> rule.size >> list >> rule.name) || !spans(list, rule)) continue;
    const auto targets = key.starts_with("unnamed@") ? key.substr(8) : "";
    if (key != "*" && !key.starts_with("unnamed")) rule.digest = key;
    if ((rule.look = rule.group == "look"))
      ;
    else if (!(rule.bit = bit_of(rule.group))) ACO_LOG("shift: too many groups: %s never moves", rule.group.c_str());
    const auto* kept = &g_rules.emplace_back(std::move(rule));
    if (key == "*")
      g_any.push_back(kept);
    else if (key == "unnamed")
      g_unnamed.push_back(kept);
    else if (!targets.empty())
      g_by_targets[targets].push_back(kept);
    else
      g_by_digest[key].push_back(kept), g_known.insert(key);
  }
  ACO_LOG("shift: %zu rules, %zu shaders known by name", g_rules.size(), g_known.size());
}
void load() {
  static std::once_flag once;
  std::call_once(once, read);
}
}  // namespace

static bool among(const std::vector<Rule::Span>& spans, UINT row) {
  return std::any_of(spans.begin(), spans.end(), [&](const auto& s) { return row >= s.from && row <= s.to && (row - s.from) % s.step == 0; });
}
bool Rule::allows(UINT row) const { return among(spans, row); }
bool Rule::relative(UINT row) const { return among(relatives, row); }
bool Rule::place(UINT row) const { return among(places, row); }
bool Rule::moves(const camera::Field& f) const {
  const UINT row = f.at / 4;
  return f.kind == camera::Kind::clip ? clip(row) : f.kind == camera::Kind::relative ? relative(row) : f.kind == camera::Kind::places ? place(row) : allows(row);
}
bool Rule::clip(UINT row) const { return std::find(clips.begin(), clips.end(), row) != clips.end(); }
bool Rule::ranges_over(UINT row, UINT count) const {
  for (const auto& s : spans)
    if (s.step == 1 && s.to > s.from && row <= s.to && row + count > s.from) return true;
  return false;
}
bool blurs(const std::vector<std::string>& digests) {
  load();
  return std::any_of(digests.begin(), digests.end(), [](const auto& d) { return g_blur.contains(d); });
}
Once once(const std::vector<std::string>& digests) {
  load();
  if (digests.size() != 1) return {};
  auto i = g_once.find(digests[0]);
  return i != g_once.end() ? i->second : Once{};
}
std::vector<Slot> same(const std::vector<std::string>& digests) {
  load();
  if (digests.size() != 1) return {};
  auto i = g_same.find(digests[0]);
  return i != g_same.end() ? i->second : std::vector<Slot>{};
}
bool composes(const std::vector<std::string>& digests) {
  load();
  return digests.size() == 1 && g_compose.contains(digests[0]);
}
bool draws_interface(const std::vector<std::string>& digests) {
  load();
  return std::any_of(digests.begin(), digests.end(), [](const auto& d) { return g_interface.contains(d); });
}
bool on_the_land(const std::vector<std::string>& digests) {
  load();
  return std::any_of(digests.begin(), digests.end(), [](const auto& d) { return g_land.contains(d); });
}
bool named(const std::vector<std::string>& digests) {
  load();
  return std::any_of(digests.begin(), digests.end(), [](const auto& d) { return g_known.contains(d); });
}
std::vector<const Rule*> of_shaders(const std::vector<std::string>& digests, const std::string& formats) {
  load();
  auto found = g_any;
  const auto add = [&](const std::vector<const Rule*>& more) { found.insert(found.end(), more.begin(), more.end()); };
  for (const auto& digest : digests)
    if (auto i = g_by_digest.find(digest); i != g_by_digest.end()) add(i->second);
  if (!named(digests)) {
    add(g_unnamed);
    if (auto i = g_by_targets.find(formats); i != g_by_targets.end()) add(i->second);
  }
  return found;
}
void sort(const std::vector<const Rule*>& rules, const camera::Field& field, std::vector<camera::Field>& move, std::vector<camera::Field>& stay) {
  const UINT row = field.at / 4;
  const bool each = field.kind == camera::Kind::rows &&
                    std::any_of(rules.begin(), rules.end(), [&](const auto* r) { return r->ranges_over(row, field.vectors); });
  for (UINT i = 0; i < (each ? field.vectors : 1u); ++i) {
    auto one = field;
    if (each) one.at += i * 4, one.vectors = 1;
    (std::any_of(rules.begin(), rules.end(), [&](const auto* r) { return r->allows(row + i); }) ? move : stay).push_back(one);
  }
}
std::vector<uint32_t> starts(const std::vector<const Rule*>& rules) {
  std::vector<uint32_t> rows;
  for (const auto* r : rules)
    for (const auto& s : r->spans) {
      // A group of planes can start up to three rows before a range and run into it.
      if (s.to > s.from)
        for (UINT row = s.from - std::min(s.from, 3u); row < s.from; ++row) rows.push_back(row);
      for (UINT row = s.from; row <= s.to; row += std::max(s.step, 1u)) rows.push_back(row);
    }
  std::sort(rows.begin(), rows.end());
  rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
  return rows;
}
const std::vector<const Rule*>& of(const Pipeline* pipeline) {
  static const std::vector<const Rule*> none;
  if (!pipeline) return none;
  using Rules = std::vector<const Rule*>;
  if (auto* known = pipeline->rules.load(std::memory_order_acquire)) return *static_cast<const Rules*>(known);
  const void* first{};
  auto* found = new Rules(of_shaders(digests_in(*pipeline)));
  if (pipeline->rules.compare_exchange_strong(first, found, std::memory_order_acq_rel)) return *found;
  delete found;  // another thread was quicker
  return *static_cast<const Rules*>(first);
}
const Rule* mover(const std::vector<const Rule*>& rules, const std::vector<camera::Field>& fields, UINT at) {
  for (const auto& f : fields)
    if (at >= f.at && at < f.at + f.vectors * 4u)
      for (const auto* r : rules)
        if (r->moves(f)) return r;
  return nullptr;
}
bool coordinates_only(const char* who, const float* before, float* block, const std::vector<camera::Field>& fields,
                      const std::vector<const Rule*>& rules, double distance) {
  for (const auto& moved : fields)
    for (UINT i = moved.at; i < moved.at + moved.vectors * 4u; ++i) {
      if (!memcmp(&block[i], &before[i], 4) || camera::plausible(before[i], block[i], distance)) continue;
      // A view-projection is known by its other three rows. A shader that needs no depth may leave anything in the third, and that stays what it was.
      if (moved.kind == camera::Kind::rows && moved.vectors == 4 && (i - moved.at) / 4 == 2) {
        memcpy(block + moved.at + 8, before + moved.at + 8, 16);
        continue;
      }
      static std::atomic<unsigned> logged;
      if (logged++ < 32) {
        const auto* rule = mover(rules, fields, i & ~3u);
        ACO_LOG("%s: left a block alone: row %u.%c would go from %g (0x%08x) to %g. Shader %s %s", who, i / 4, "xyzw"[i % 4], before[i],
                std::bit_cast<UINT>(before[i]), block[i], rule ? rule->digest.c_str() : "?", rule ? rule->name.c_str() : "?");
      }
      for (const auto& f : fields) memcpy(block + f.at, before + f.at, f.vectors * 16);
      return false;
    }
  return true;
}
Groups groups(const std::string& text) {
  Groups g;
  for (const auto& name : split(text)) g.bits |= bit_of(name);
  if (split(text).empty()) g.bits = bit_of("main");
  return g;
}
std::string names(Groups groups) {
  load();
  std::vector<std::string> found;
  for (const auto& r : g_rules)
    if (r.in(groups) && std::find(found.begin(), found.end(), r.group) == found.end()) found.push_back(r.group);
  std::string text;
  for (const auto& name : found) text += (text.empty() ? "" : ",") + name;
  return text.empty() ? "none" : text;
}
void announce(const char* who, const std::string& text) {
  load();
  for (const auto& name : split(text))
    if (name != "none" && std::none_of(g_rules.begin(), g_rules.end(), [&](const Rule& r) { return r.group == name; }))
      ACO_LOG("%s: no rule has the group %s", who, name.c_str());
}
}  // namespace anvil12::rows

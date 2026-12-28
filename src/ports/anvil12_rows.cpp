#include "ports/anvil12_rows.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "core/log.h"

namespace anvil12::rows {
namespace {
std::deque<Rule> g_rules;
std::vector<const Rule*> g_any, g_unnamed;  // for every pipeline, and for those whose shaders have no name
std::unordered_map<std::string, std::vector<const Rule*>> g_by_digest;
std::unordered_set<std::string> g_known;

bool spans(const std::string& text, std::vector<Rule::Span>& out) {  // 7,166-197,23+45
  std::istringstream parts(text);
  for (std::string part; std::getline(parts, part, ',');) {
    unsigned a{}, b{};
    char sign{}, rest{};
    const int n = sscanf(part.c_str(), "%u%c%u%c", &a, &sign, &b, &rest);
    if (n == 1)
      out.push_back({a, a, 1});
    else if (n == 3 && sign == '-' && b >= a)
      out.push_back({a, b, 1});
    else if (n == 3 && sign == '+' && b)
      out.push_back({a, UINT_MAX, b});
    else
      return false;
  }
  return !out.empty();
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
  const auto path = aco::module_dir() + L"\\anvil12-rows.txt";
  FILE* file = _wfopen(path.c_str(), L"rb");
  if (!file) return ACO_LOG("shift: no anvil12-rows.txt beside the DLL: nothing will move");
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
    if (!(words >> rule.group >> rule.space >> rule.size >> list >> rule.name) || !spans(list, rule.spans)) continue;
    if (key != "*" && key != "unnamed") rule.digest = key;
    const auto* kept = &g_rules.emplace_back(std::move(rule));
    if (key == "*")
      g_any.push_back(kept);
    else if (key == "unnamed")
      g_unnamed.push_back(kept);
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

bool Rule::allows(UINT row) const {
  for (const auto& s : spans)
    if (row >= s.from && row <= s.to && (row - s.from) % s.step == 0) return true;
  return false;
}
bool Rule::ranges_over(UINT row, UINT count) const {
  for (const auto& s : spans)
    if (s.step == 1 && s.to > s.from && row <= s.to && row + count > s.from) return true;
  return false;
}
std::vector<const Rule*> of_shaders(const std::vector<std::string>& digests) {
  load();
  auto found = g_any;
  bool named = false;
  for (const auto& digest : digests) {
    named |= g_known.contains(digest);
    if (auto i = g_by_digest.find(digest); i != g_by_digest.end()) found.insert(found.end(), i->second.begin(), i->second.end());
  }
  if (!named) found.insert(found.end(), g_unnamed.begin(), g_unnamed.end());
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
bool has_group(const std::string& name) {
  load();
  for (const auto& r : g_rules)
    if (r.group == name) return true;
  return false;
}
}  // namespace anvil12::rows

#include "ports/anvil11_config.h"
#include "ports/anvil11_stereo_display.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>

#include "core/lab.h"
#include "core/function_key.h"
#include "core/log.h"

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace anvil11 {
namespace {
Config g_config;
std::mutex g_reload, g_publish;
bool g_loaded = false;
std::atomic<unsigned> g_generation{0};

std::wstring ini_path() {
  wchar_t buf[MAX_PATH];
  GetModuleFileNameW(reinterpret_cast<HMODULE>(&__ImageBase), buf, MAX_PATH);
  std::wstring p = buf;
  return p.substr(0, p.find_last_of(L"\\/")) + L"\\" PORT_WNAME L".ini";
}

std::string read(const std::wstring& ini, const wchar_t* section, const wchar_t* key, const char* fallback) {
  wchar_t buf[256];
  std::wstring def(fallback, fallback + strlen(fallback));
  GetPrivateProfileStringW(section, key, def.c_str(), buf, 256, ini.c_str());
  std::string s;
  for (wchar_t* c = buf; *c; ++c) s += char(*c < 128 ? *c : '?');
  if (auto semi = s.find(';'); semi != std::string::npos) s.resize(semi);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
  return s;
}

bool truthy(const std::string& s) { return s == "1" || s == "on" || s == "true" || s == "yes"; }

float stereo_number(const std::string& text, float low, float high, float fallback) {
  char* end = nullptr;
  const float value = std::strtof(text.c_str(), &end);
  return end != text.c_str() && *end == 0 && std::isfinite(value) && value >= low && value <= high ? value : fallback;
}

int fg_number(const std::string& text, int low, int high, int fallback) {
  int value = 0;
  const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
  return ec == std::errc{} && end == text.data() + text.size() && value >= low && value <= high ? value : fallback;
}
}  // namespace

float Config::render_scale(bool fsr_ratios) const {
  if (scale > 0) return scale < 0.33f ? 0.33f : scale > 1 ? 1.0f : scale;
  if (quality == "native") return 1.0f;
  if (quality == "balanced") return fsr_ratios ? 1.0f / 1.7f : 0.58f;
  if (quality == "performance") return 0.5f;
  if (quality == "ultra_performance") return 1.0f / 3.0f;
  return fsr_ratios ? 1.0f / 1.5f : 2.0f / 3.0f;  // quality
}

// Present reloads the ini while the SR/FG workers and deferred contexts can be reading it.
// Keep one complete version on each reader. The lock and string copies occur once per generation.
const Config& config() {
  thread_local Config snapshot;
  thread_local unsigned generation = 0;
  if (generation != g_generation.load()) {
    const std::lock_guard lock(g_publish);
    snapshot = g_config;
    generation = g_generation.load();
  }
  return snapshot;
}

void reload_config() {
  const std::lock_guard writer(g_reload);
  const std::wstring ini = ini_path();
  Config c = g_config;
  c.swap_eyes = truthy(read(ini, L"stereo", L"swap", "0"));
  c.eye_offset_m = stereo_number(read(ini, L"stereo", L"separation", "32.5"), 0, 100, 32.5f) / 1000;
  c.convergence_m = stereo_number(read(ini, L"stereo", L"convergence", "4"), 0, 1000, 4);
  if (c.convergence_m > 0 && c.convergence_m < 0.1f) c.convergence_m = 0.1f;
  stereo_display::configure(read(ini, L"stereo", L"mode", "off"), read(ini, L"stereo", L"output", "auto"));
  if (!g_loaded) {
    // The recorder's hooks go in with the device, so [trace] is fixed from then on.
    std::string trace = read(ini, L"trace", L"enabled", "auto");
    c.trace = trace == "on" || trace == "1" || (trace == "auto" && aco::lab_active());
    ACO_LOG("config: [trace] enabled=%s: frame recorder %s", trace.c_str(), c.trace ? "on" : "off");
  }
  c.sr_enabled = truthy(read(ini, L"upscaler", L"enabled", "1"));
  c.toggle_key = read(ini, L"upscaler", L"toggle_key", "F10");
  c.preset = read(ini, L"upscaler", L"preset", "default");
  const auto backend = read(ini, L"upscaler", L"backend", "auto");
  c.backend = backend == "dlss" || backend == "fsr" ? backend : "auto";
  const float sharpness = std::strtof(read(ini, L"upscaler", L"fsr_sharpness", "0.5").c_str(), nullptr);
  c.fsr_sharpness = std::isfinite(sharpness) ? std::clamp(sharpness, 0.0f, 1.0f) : 0.5f;
  const auto fp16 = read(ini, L"upscaler", L"fsr_fp16", "auto");
  c.fsr_fp16 = fp16 == "on" || fp16 == "off" ? fp16 : "auto";
  c.quality = read(ini, L"upscaler", L"quality", "quality");
  if (c.quality == "dlaa") c.quality = "native";  // the name up to dev.19 / dev.16; saved values still have it
  c.scale = float(atof(read(ini, L"upscaler", L"scale", "0").c_str()));
  c.compare = truthy(read(ini, L"upscaler", L"compare", "0"));
  c.jitter = truthy(read(ini, L"upscaler", L"jitter", "1"));
  c.dump_motion_flags = aco::lab_active() && truthy(read(ini, L"upscaler", L"dump_motion_flags", "0"));
  c.min_mode_h = atoi(read(ini, L"upscaler", L"min_mode_h", "720").c_str());
  c.jitter_x = float(atof(read(ini, L"upscaler", L"jitter_x", "1").c_str()));
  c.jitter_y = float(atof(read(ini, L"upscaler", L"jitter_y", "1").c_str()));
  c.game_aa_off = truthy(read(ini, L"upscaler", L"game_aa_off", "1"));
  const auto mode = read(ini, L"reflex", L"mode", "on");
  c.reflex.mode = mode == "boost" ? "boost" : mode == "off" ? "off" : "on";
  const auto limiter = read(ini, L"reflex", L"limiter", "auto");
  c.reflex.limiter = limiter == "cpu" ? "cpu" : limiter == "driver" ? "driver" : "auto";
  const float limit = std::strtof(read(ini, L"reflex", L"fps_limit", "0").c_str(), nullptr);
  c.reflex.fps_limit = std::isfinite(limit) && limit >= 1 && limit <= 1000 ? limit : 0;
  c.reflex.markers = truthy(read(ini, L"reflex", L"markers", "1"));
  if (!g_loaded || c.reflex.mode != g_config.reflex.mode || c.reflex.fps_limit != g_config.reflex.fps_limit ||
      c.reflex.limiter != g_config.reflex.limiter || c.reflex.markers != g_config.reflex.markers)
    ACO_LOG("config: [reflex] mode=%s fps_limit=%g limiter=%s markers=%d", c.reflex.mode.data(),
            c.reflex.fps_limit, c.reflex.limiter.data(), c.reflex.markers);
  c.resolution = read(ini, L"display", L"resolution", "game");
  c.refresh = read(ini, L"display", L"refresh", "game");
  if (!g_loaded || c.resolution != g_config.resolution || c.refresh != g_config.refresh)
    ACO_LOG("config: [display] resolution=%s refresh=%s", c.resolution.c_str(), c.refresh.c_str());
  bool changed = !g_loaded || c.sr_enabled != g_config.sr_enabled || c.preset != g_config.preset ||
                 c.quality != g_config.quality || c.scale != g_config.scale || c.compare != g_config.compare ||
                 c.jitter != g_config.jitter || c.jitter_x != g_config.jitter_x || c.jitter_y != g_config.jitter_y ||
                 c.toggle_key != g_config.toggle_key || c.backend != g_config.backend ||
                 c.fsr_sharpness != g_config.fsr_sharpness || c.fsr_fp16 != g_config.fsr_fp16 ||
                 c.min_mode_h != g_config.min_mode_h || c.game_aa_off != g_config.game_aa_off;
  if (changed)
    ACO_LOG("config: [upscaler] enabled=%d toggle_key=%s backend=%s preset=%s quality=%s scale=%g (render scale DLSS "
            "%.3f, FSR %.3f) fsr_sharpness=%.2f fsr_fp16=%s compare=%d jitter=%d (%g,%g) min_mode_h=%d game_aa_off=%d",
            c.sr_enabled, c.toggle_key.c_str(), c.backend.c_str(), c.preset.c_str(), c.quality.c_str(), c.scale,
            c.render_scale(false), c.render_scale(true), c.fsr_sharpness, c.fsr_fp16.c_str(), c.compare, c.jitter,
            c.jitter_x, c.jitter_y, c.min_mode_h, c.game_aa_off);
  c.fg_enabled = truthy(read(ini, L"fg", L"enabled", "0"));
  c.fg_hudless = truthy(read(ini, L"fg", L"hudless", "1"));
  const auto fg_backend = read(ini, L"fg", L"backend", "auto");
  c.fg_backend = fg_backend == "dlss" || fg_backend == "fsr" ? fg_backend : "auto";
  c.fg_toggle_key = read(ini, L"fg", L"toggle_key", "F9");
  if (!aco::function_key(std::string_view(c.fg_toggle_key))) c.fg_toggle_key = "none";
  const auto count = read(ini, L"fg", L"count", "2");
  c.fg_count = count == "auto" ? 0 : fg_number(count, 2, 6, 2);
  c.fg_count_min = fg_number(read(ini, L"fg", L"count_min", "2"), 2, 6, 2);
  c.fg_count_max = fg_number(read(ini, L"fg", L"count_max", "4"), 2, 6, 4);
  if (c.fg_count_min > c.fg_count_max) std::swap(c.fg_count_min, c.fg_count_max);
  c.fg_target_hz = fg_number(read(ini, L"fg", L"target_hz", "0"), 30, 1000, 0);
  if (aco::lab_active()) {
    c.fg_recompose_hud = truthy(read(ini, L"fg", L"recompose_hud", "0"));
    c.fg_trace_presents = fg_number(read(ini, L"fg", L"trace_presents", "1200"), 1, 2400, 1200);
    c.fg_trace_shots = std::min(c.fg_trace_presents, fg_number(read(ini, L"fg", L"trace_shots", "120"), 0, 240, 120));
    c.fg_bootstrap_delay_ms = fg_number(read(ini, L"fg", L"bootstrap_delay_ms", "0"), 0, 10000, 0);
  }
  if (!g_loaded || c.fg_enabled != g_config.fg_enabled || c.fg_hudless != g_config.fg_hudless ||
      c.fg_toggle_key != g_config.fg_toggle_key || c.fg_count != g_config.fg_count ||
      c.fg_count_min != g_config.fg_count_min || c.fg_count_max != g_config.fg_count_max ||
      c.fg_target_hz != g_config.fg_target_hz || c.fg_backend != g_config.fg_backend)
    ACO_LOG("config: [fg] enabled=%d backend=%s hudless=%d toggle_key=%s count=%d range=%d..%d target_hz=%d",
            c.fg_enabled, c.fg_backend.c_str(), c.fg_hudless, c.fg_toggle_key.c_str(), c.fg_count, c.fg_count_min,
            c.fg_count_max, c.fg_target_hz);
  g_loaded = true;
  const std::lock_guard publish(g_publish);
  g_config = std::move(c);
  g_generation.fetch_add(1);
}

unsigned config_generation() { return g_generation.load(); }

std::string ini_read(const wchar_t* section, const wchar_t* key, const char* fallback) {
  return read(ini_path(), section, key, fallback);
}

std::string config_json() {
  const auto& cfg = config();
  char buf[900];
  snprintf(buf, sizeof(buf),
           "{\"trace\":%s,\"upscaler\":{\"enabled\":%s,\"toggle_key\":\"%s\",\"backend\":\"%s\",\"preset\":\"%s\","
           "\"quality\":\"%s\",\"scale\":%g,\"render_scale\":%.4f,\"render_scale_fsr\":%.4f,\"fsr_sharpness\":%.2f,"
           "\"fsr_fp16\":\"%s\",\"compare\":%s,\"jitter\":%s,\"jitter_x\":%g,\"jitter_y\":%g}, "
           "\"fg\":{\"enabled\":%s,\"backend\":\"%s\",\"count\":%d,\"count_min\":%d,\"count_max\":%d,\"target_hz\":%d,"
           "\"hudless\":%s},"
           "\"reflex\":{\"mode\":\"%s\",\"fps_limit\":%g,\"limiter\":\"%s\",\"markers\":%s}}",
           cfg.trace ? "true" : "false", cfg.sr_enabled ? "true" : "false", cfg.toggle_key.c_str(),
           cfg.backend.c_str(), cfg.preset.c_str(), cfg.quality.c_str(), cfg.scale, cfg.render_scale(false),
           cfg.render_scale(true), cfg.fsr_sharpness, cfg.fsr_fp16.c_str(),
           cfg.compare ? "true" : "false", cfg.jitter ? "true" : "false", cfg.jitter_x,
           cfg.jitter_y, cfg.fg_enabled ? "true" : "false", cfg.fg_backend.c_str(), cfg.fg_count,
           cfg.fg_count_min, cfg.fg_count_max, cfg.fg_target_hz, cfg.fg_hudless ? "true" : "false",
           cfg.reflex.mode.data(), cfg.reflex.fps_limit, cfg.reflex.limiter.data(),
           cfg.reflex.markers ? "true" : "false");
  return buf;
}
}  // namespace anvil11

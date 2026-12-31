#include "core/d3d11_title.h"
#include "core/config.h"
#include "core/function_key.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>

#include <atomic>
#include <filesystem>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <sstream>

#include "core/lab.h"
#include "core/hyprland.h"
#include "core/log.h"


namespace aco {

namespace {
Config g_config;  // effective (file + runtime toggles)
bool g_fg_blocked = false;  // Aegis: stereo has (or may have) run this session, no Frame Generation
Config g_file;    // as last read from the file
std::mutex g_mutex;
bool g_loaded = false;
std::atomic<unsigned> g_generation{0};  // bumped by every reload that changed something

// pharos.ini; an install that still only has the pre-rename aco_dlss.ini keeps working.
std::wstring ini_path() {
  std::wstring p = module_dir() + L"\\" + title::ini;
  if (title::origins && GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) {
    std::wstring old = module_dir() + L"\\aco_dlss.ini";
    if (GetFileAttributesW(old.c_str()) != INVALID_FILE_ATTRIBUTES) return old;
  }
  return p;
}

std::string read_str(const wchar_t* key, const char* def, const wchar_t* section = L"upscaler") {
  wchar_t buf[256];
  std::wstring wdef(def, def + strlen(def));
  GetPrivateProfileStringW(section, key, wdef.c_str(), buf, 256, ini_path().c_str());
  std::string s;
  for (wchar_t* c = buf; *c; ++c) s.push_back(static_cast<char>(*c));
  // strip inline comments and whitespace
  if (auto p = s.find(';'); p != std::string::npos) s.resize(p);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
  return s;
}

float read_float(const wchar_t* key, float def, const wchar_t* section = L"upscaler") {
  std::string s = read_str(key, "", section);
  return s.empty() ? def : static_cast<float>(atof(s.c_str()));
}

// A switch: 1/0, on/off or true/false. Only switches take words: fps_limit=on isn't one frame a second.
bool read_switch(const wchar_t* key, bool def, const wchar_t* section = L"upscaler") {
  const std::string s = read_str(key, "", section);
  return s.empty() ? def : !_stricmp(s.c_str(), "on") || !_stricmp(s.c_str(), "true") || atof(s.c_str()) != 0;
}

Config load() {
  Config c;
  c.enabled = read_switch(L"enabled", true);
  // auto: DLSS where NGX runs (NVIDIA), FSR elsewhere (Origins and Odyssey: docs/FSR.md).
  c.backend = read_str(L"backend", "auto");
  c.quality = read_str(L"quality", "custom");
  c.fsr_sharpness = read_float(L"fsr_sharpness", 0.5f);
  c.fsr_fp16 = read_str(L"fsr_fp16", "auto");
  c.preset = read_str(L"preset", "M");
  c.debug = read_str(L"debug", "none");
  c.debug_last_step = read_switch(L"last_step", true, L"debug");
  c.debug_gpu_steps = int(read_float(L"gpu_steps", 0, L"debug"));
  c.debug_light_tiles = read_switch(L"light_tiles", true, L"debug");
  c.jitter_x = read_float(L"jitter_x", 1.0f);
  c.jitter_y = read_float(L"jitter_y", 1.0f);
  c.mv_x = read_float(L"mv_x", 1.0f);
  c.mv_y = read_float(L"mv_y", 1.0f);
  c.render_scale = read_float(L"render_scale", 0.0f);
  c.particle_samples = read_switch(L"particle_samples", true);
  c.mip_bias = read_str(L"mip_bias", "auto");
  c.mip_bias_offset = read_float(L"mip_bias_offset", 0.0f);
  c.latency_log = read_switch(L"latency_log", false);
  c.fg_mode = read_str(L"mode", "off", L"fg");
  c.fg_backend = read_str(L"backend", "auto", L"fg");
  c.fg_mv_scale = read_float(L"mv_scale", 1.0f, L"fg");
  c.fg_pacing = read_switch(L"pacing", true, L"fg");
  c.fg_show = read_str(L"show", "both", L"fg");
  c.fg_debug_fill = read_switch(L"debug_fill", false, L"fg");
  c.fg_ngx_log = static_cast<int>(read_float(L"ngx_log", 0.0f, L"fg"));
  c.fg_bb_format_dxgi = read_switch(L"bb_format_dxgi", false, L"fg");
  c.fg_input = read_str(L"input", "swapchain", L"fg");
  c.fg_swap_outputs = read_switch(L"swap_outputs", false, L"fg");
  c.fg_hudless = read_switch(L"hudless", true, L"fg");
  c.fg_refresh_hz = read_float(L"refresh_hz", 0.0f, L"fg");
  c.fg_target_hz = read_float(L"target_hz", 0.0f, L"fg");
  {
    // count: presented frames per real frame (2x..6x) or auto. Older inis said count=1 for 2x
    // (DLSS-G's MultiFrameCount, generated frames per real frame): anything below 2 means 2x.
    std::string s = read_str(L"count", "2", L"fg");
    int n = s == "auto" ? 0 : atoi(s.c_str());
    c.fg_count = s == "auto" ? 0 : n < 2 ? 2 : n > 6 ? 6 : n;
  }
  c.fg_count_min = static_cast<int>(read_float(L"count_min", 2.0f, L"fg"));
  c.fg_count_max = static_cast<int>(read_float(L"count_max", 4.0f, L"fg"));
  c.fg_show_index = static_cast<int>(read_float(L"show_index", 1.0f, L"fg"));
  c.fg_raw_output = read_switch(L"raw_output", false, L"fg");
  c.fg_trace_cu = read_switch(L"trace_cu", false, L"fg");
  c.fg_hide_handle64 = read_switch(L"hide_handle64", false, L"fg");
  c.fg_present_thread = static_cast<int>(read_float(L"present_thread", 1.0f, L"fg"));
  c.fg_skip = read_str(L"skip", "", L"fg");
  c.fg_enabled = read_switch(L"enabled", true, L"fg");
  c.fg_toggle_key = read_str(L"toggle_key", "F9", L"fg");
  c.fg_frame_latency = static_cast<int>(read_float(L"frame_latency", 0.0f, L"fg"));
  c.fg_buffers = static_cast<int>(read_float(L"buffers", 0.0f, L"fg"));
  c.fg_sync = read_str(L"sync", "cpu", L"fg");
  c.fg_present_gate = read_switch(L"present_gate", true, L"fg");
  c.fg_verify = read_switch(L"verify", false, L"fg");
  c.fg_camera = read_str(L"camera", "engine", L"fg");
  c.fg_camera_unjitter = read_switch(L"camera_unjitter", true, L"fg");
  c.fg_mv_units = read_str(L"mv_units", "px", L"fg");
  c.fg_auto_cap = read_switch(L"auto_cap", true, L"fg");
  c.fg_auto_cap_lag = read_float(L"auto_cap_lag", 0.7f, L"fg");
  c.fg_auto_cap_lag_from = read_str(L"auto_cap_lag_from", "ready", L"fg");
  c.fg_auto_cap_min = read_float(L"auto_cap_min", 0.0f, L"fg");
  c.fg_auto_cap_max = read_float(L"auto_cap_max", 0.0f, L"fg");
  c.fg_sets = static_cast<int>(read_float(L"sets", 2.0f, L"fg"));
  c.fg_pace = read_str(L"pace", "smooth", L"fg");
  c.fg_pace_relax = read_float(L"pace_relax", 0.5f, L"fg");
  c.fg_drain_queue = read_switch(L"drain_queue", false, L"fg");
  c.fg_done_fence = read_str(L"done_fence", "shared", L"fg");
  c.fg_ts_guard = read_switch(L"ts_guard", true, L"fg");
  c.fg_trace_presents = static_cast<int>(read_float(L"trace_presents", 1200.0f, L"fg"));
  c.fg_trace_shots = static_cast<int>(read_float(L"trace_shots", 120.0f, L"fg"));
  c.fg12_descriptor_heap = read_switch(L"descriptor_heap", true, L"fg");
  {
    auto parse = [](const std::string& extra, std::vector<std::pair<std::string, unsigned int>>& out) {
      size_t pos = 0;
      while (pos < extra.size()) {
        size_t end = extra.find(',', pos);
        if (end == std::string::npos) end = extra.size();
        std::string item = extra.substr(pos, end - pos);
        size_t colon = item.find(':');
        if (colon != std::string::npos)
          out.emplace_back(item.substr(0, colon), static_cast<unsigned int>(strtoul(item.c_str() + colon + 1, nullptr, 0)));
        pos = end + 1;
      }
    };
    parse(read_str(L"extra", "", L"fg"), c.fg_extra);
    parse(read_str(L"create_extra", "", L"fg"), c.fg_create_extra);
  }
  c.reflex = read_str(L"mode", "on", L"reflex");
  c.reflex_fps_limit = read_float(L"fps_limit", 0.0f, L"reflex");
  c.reflex_probe = read_switch(L"probe", false, L"reflex");
  c.reflex_limiter = read_str(L"limiter", "auto", L"reflex");
  c.world_lod_distance = read_float(L"lod_distance", 1.0f, L"world");
  c.world_lod_skip = read_str(L"lod_skip", "", L"world");
  c.world_lod_mode = read_str(L"lod_mode", "far", L"world");
  c.world_npc_density = read_float(L"npc_density", 1.0f, L"world");
  c.world_npc_distance = read_float(L"npc_distance", 1.0f, L"world");
  c.world_npc_spawn_ceiling = read_float(L"npc_spawn_ceiling", 800.0f, L"world");
  c.world_npc_mem_floor = read_float(L"npc_mem_floor", 3072.0f, L"world");
  c.world_npc_senu_max = read_float(L"npc_senu_max", 0.0f, L"world");
  c.world_npc_units = read_float(L"npc_units", 1.0f, L"world");
  c.world_npc_units_kill = read_float(L"npc_units_kill", 0.0f, L"world");
  c.world_npc_units_log = read_float(L"npc_units_log", 0.0f, L"world");
  c.world_npc_units_rural = read_float(L"npc_units_rural", 2.0f, L"world");
  c.world_npc_units_hostile = read_float(L"npc_units_hostile", 1.0f, L"world");
  c.world_npc_urban_threshold = read_float(L"npc_urban_threshold", 300.0f, L"world");
  c.world_npc_units_max = read_float(L"npc_units_max", 0.0f, L"world");
  c.world_npc_units_rate = read_float(L"npc_units_rate", 0.0f, L"world");
  c.world_tls_extend = read_float(L"tls_extend", 1.0f, L"world");
  c.reflex_markers = read_switch(L"markers", true, L"reflex");
  c.reflex_marker_set = read_str(L"marker_set", "minimal", L"reflex");
  c.toggle_key = read_str(L"toggle_key", "F10");
  c.reflex_optimize = read_switch(L"optimize", false, L"reflex");
  c.head.mode = read_str(L"mode", "off", L"head");
  c.head.viewer = read_str(L"viewer", "fixed", L"head");
  c.head.openxr_on_nvidia = read_switch(L"openxr_on_nvidia", false, L"head");
  sscanf(read_str(L"at", "", L"head").c_str(), "%f,%f,%f", &c.head.at[0], &c.head.at[1], &c.head.at[2]);
  sscanf(read_str(L"centre", "", L"head").c_str(), "%f,%f,%f", &c.head.centre[0], &c.head.centre[1], &c.head.centre[2]);
  c.head.recentre = read_str(L"recentre", "keep", L"head");
  sscanf(read_str(L"sway", "", L"head").c_str(), "%f,%f,%f", &c.head.sway[0], &c.head.sway[1], &c.head.sway[2]);
  c.head.period = read_float(L"period", 6, L"head");
  c.head.ipd = std::clamp(read_float(L"ipd", 63, L"head"), 0.f, 100.f);
  c.head.screen_width = std::clamp(read_float(L"screen_width", 597, L"head"), 50.f, 10000.f);
  c.head.distance = std::clamp(read_float(L"distance", 600, L"head"), 100.f, 10000.f);
  c.head.depth = std::clamp(read_float(L"depth", .38f, L"head"), 0.f, 1.f);
  c.head.motion = std::clamp(read_float(L"motion", 1, L"head"), 0.f, 2.f);
  c.head.aim = read_str(L"aim", "hold", L"head");
  c.head.reach = std::clamp(read_float(L"reach", 200, L"head"), 0.f, 1000.f);
  c.openxr.display = read_str(L"display", "auto", L"openxr");
  c.openxr.width = std::clamp(read_float(L"width", 0, L"openxr"), 0.f, 20.f);
  c.openxr.distance = std::clamp(read_float(L"distance", 2, L"openxr"), .5f, 8.f);
  c.openxr.height = std::clamp(read_float(L"height", 0, L"openxr"), -2.f, 2.f);
  c.openxr.depth = std::clamp(read_float(L"depth", 1, L"openxr"), 0.f, 1.f);
  c.openxr.reach = std::clamp(read_float(L"reach", .5f, L"openxr"), 0.f, 2.f);
  c.openxr.predict = std::clamp(read_float(L"predict", 1, L"openxr"), 0.f, 1.f);
  c.openxr.layer = read_str(L"layer", "quad", L"openxr");
  c.openxr.recenter_key = read_str(L"recenter_key", "F8", L"openxr");
  c.stereo_mode = read_str(L"mode", "off", L"stereo");
  c.stereo_output = read_str(L"output", "auto", L"stereo");
  c.stereo_eye_size = read_str(L"eye_size", "window", L"stereo");
  // Origins generates frames for both eyes (fg12_present_pair). Odyssey's stereo presents its own
  // composition without Frame Generation, for the whole session: mode=auto blocks it only when the
  // display is a stereo one when the game creates its swapchain (config_block_fg, from stereo),
  // or Quiver has said by now that it is.
  if (!title::origins && (c.stereo_mode == "sbs" || (c.stereo_mode == "auto" && launch_display().auto_stereo() == 1))) g_fg_blocked = true;
  if (g_fg_blocked) c.fg_mode = "off";
  c.stereo_separation = read_float(L"separation", 32.5f, L"stereo");
  c.stereo_convergence = read_float(L"convergence", 4.0f, L"stereo");
  c.stereo_show = read_str(L"show", "sbs", L"stereo");
  c.stereo_diff_gain = read_float(L"diff_gain", 16.0f, L"stereo");
  c.stereo_swap = read_switch(L"swap", false, L"stereo");
  c.stereo_skip = read_str(L"skip", "", L"stereo");
  c.stereo_round_blur = read_switch(L"round_blur", true, L"stereo");
  c.stereo_effects = read_str(L"effects", "ssr,fog,clouds,cloudmarch,shadow,flare,cull", L"stereo");
  c.stereo_aim_eye = read_str(L"aim_eye", "left", L"stereo");
  c.stereo_markers = read_switch(L"markers", true, L"stereo");
  c.display_follow = read_switch(L"follow", !title::origins, L"touch");
  c.display_portrait = read_str(L"portrait", "box", L"touch");  // tested on Odyssey only
  c.display_dialog = read_str(L"dialog_portrait", "pan", L"touch");
  c.display_move_to_shown = read_switch(L"move_to_shown", true, L"display");
  c.display_cinematic_bars = read_str(L"cinematic_bars", "game", L"display");
  c.display_ui_area = read_str(L"ui_area", "game", L"display");
  c.display_window_mode = read_str(L"window_mode", "borderless", L"touch");
  c.stereo_cursor = read_str(L"cursor", "game", L"stereo");
  {
    // on | off (also 1 | 0). Odyssey only: the ground pick reads the engine camera every frame.
    const std::string v = read_str(L"walk_to", "on", L"touch");
    c.touch_walk_to = !title::origins && v != "off" && v != "0" && v != "false" && v != "no";
  }
  {
    // off | on. Experimental: holds Odyssey's parkour keys on climbs (docs/PORTS.md, "Parkour for tap to walk").
    const std::string v = read_str(L"walk_parkour", "off", L"touch");
    c.touch_walk_parkour = !title::origins && (v == "on" || v == "1" || v == "true" || v == "yes");
  }
  {
    // on | off. The move stick pushed hard holds Left Shift (docs/TOUCH.md, "Push the stick hard to run and climb").
    const std::string v = read_str(L"stick_run", "on", L"touch");
    c.touch_stick_run = !title::origins && v != "off" && v != "0" && v != "false" && v != "no";
  }
  {
    const std::string v = read_str(L"map", "direct", L"touch");
    c.touch_map = !title::origins && v != "off" && v != "0" && v != "false" && v != "no";
    c.touch_map_zoom_out = read_float(L"map_zoom_out", 20000.0f, L"touch");
    c.touch_dialog_pan_scale = read_float(L"dialog_pan_scale", 0.0f, L"touch");
  }
  {
    const std::string v = read_str(L"dialog_cards", "on", L"touch");
    c.touch_dialog_cards = !title::origins && v != "off" && v != "0" && v != "false" && v != "no";
  }
  {
    const std::string v = read_str(L"learn_more_cards", "on", L"touch");
    c.touch_learn_more_cards = !title::origins && v != "off" && v != "0" && v != "false" && v != "no";
  }
  c.touch_viewport_grace_ms = (int)read_float(L"viewport_grace_ms", 3000.0f, L"touch");
  {
    const std::string v = read_str(L"hud", "aegis", L"touch");
    c.touch_hud = !title::origins && v != "game" && v != "off" && v != "0" && v != "false" && v != "no";
  }
  {
    const std::string v = read_str(L"portrait_shadows", "wide", L"touch");
    c.touch_portrait_shadows = !title::origins && v != "game" && v != "off" && v != "0" && v != "false" && v != "no";
  }
  {
    const std::string v = read_str(L"fov", "pinch", L"touch");
    c.touch_fov = !title::origins && v != "off" && v != "0" && v != "false" && v != "no";
  }
  {
    const std::string v = read_str(L"loading_cards", "on", L"touch");
    c.touch_loading_cards = !title::origins && v != "off" && v != "0" && v != "false" && v != "no";
  }
  {
    const std::string v = read_str(L"loading_hint_cards", "on", L"touch");
    c.touch_loading_hint_cards = !title::origins && v != "off" && v != "0" && v != "false" && v != "no";
  }
  {
    const std::string v = read_str(L"key_prompts", "hide", L"touch");
    c.touch_key_prompts_hide = !title::origins && v != "show" && v != "off" && v != "0" && v != "false" && v != "no";
  }
  {
    const std::string v = read_str(L"menu_cards", "on", L"touch");
    c.touch_menu_cards = !title::origins && v != "off" && v != "0" && v != "false" && v != "no";
  }
#ifdef PHAROS_NEURAL
  c.neural.enabled = read_switch(L"enabled", false, L"neural");
  c.neural.preset = int(read_float(L"preset", 1, L"neural"));
  c.neural.style = std::clamp(int(read_float(L"style", 1, L"neural")), 0, 2);
  c.neural.intensity = std::clamp(read_float(L"intensity", 1.0f, L"neural"), 0.0f, 2.0f);
  c.neural.toggle_key = read_str(L"toggle_key", "F7", L"neural");
  c.neural.tone = std::clamp(read_float(L"tone", 1.0f, L"neural"), 0.0f, 2.0f);
  c.neural.structure = std::clamp(read_float(L"structure", 1.0f, L"neural"), 0.0f, 2.0f);
  c.neural.auto_mask = read_switch(L"auto_mask", true, L"neural");
  c.neural.skin = read_float(L"skin", 0.5f, L"neural");
  const std::string feed = read_str(L"feed", "bytes", L"neural");
  c.neural.feed = feed == "light" ? 2 : feed == "code" ? 1 : 0;
  c.neural.history = read_switch(L"history", true, L"neural");
  c.neural.depth = read_switch(L"depth", true, L"neural");
  c.neural.video = read_switch(L"video", false, L"neural");
#endif
  c.cloth_mode = read_str(L"mode", "game", L"cloth");
  c.cloth_scale = read_float(L"scale", 1.0f, L"cloth");
  return c;
}

bool same(const Config& a, const Config& b) {
#ifdef PHAROS_NEURAL
  if (!(a.neural == b.neural)) return false;
#endif
  return a.head == b.head && a.openxr == b.openxr && a.enabled == b.enabled && a.backend == b.backend && a.quality == b.quality &&
         a.fsr_sharpness == b.fsr_sharpness && a.fsr_fp16 == b.fsr_fp16 && a.preset == b.preset && a.debug == b.debug &&
         a.debug_last_step == b.debug_last_step && a.debug_gpu_steps == b.debug_gpu_steps && a.debug_light_tiles == b.debug_light_tiles &&
         a.jitter_x == b.jitter_x && a.jitter_y == b.jitter_y && a.mv_x == b.mv_x && a.mv_y == b.mv_y &&
         a.render_scale == b.render_scale && a.particle_samples == b.particle_samples &&
         a.mip_bias == b.mip_bias && a.mip_bias_offset == b.mip_bias_offset &&
         a.latency_log == b.latency_log && a.fg_mode == b.fg_mode && a.fg_backend == b.fg_backend && a.fg_mv_scale == b.fg_mv_scale && a.fg_pacing == b.fg_pacing && a.fg_show == b.fg_show && a.fg_debug_fill == b.fg_debug_fill && a.fg_ngx_log == b.fg_ngx_log && a.fg_bb_format_dxgi == b.fg_bb_format_dxgi && a.fg_extra == b.fg_extra && a.fg_input == b.fg_input && a.fg_swap_outputs == b.fg_swap_outputs && a.fg_hudless == b.fg_hudless && a.fg_refresh_hz == b.fg_refresh_hz && a.fg_target_hz == b.fg_target_hz && a.fg_count == b.fg_count && a.fg_count_min == b.fg_count_min && a.fg_count_max == b.fg_count_max && a.fg_show_index == b.fg_show_index && a.fg_raw_output == b.fg_raw_output && a.fg_trace_cu == b.fg_trace_cu && a.fg_hide_handle64 == b.fg_hide_handle64 && a.fg12_descriptor_heap == b.fg12_descriptor_heap && a.fg_verify == b.fg_verify && a.fg_camera == b.fg_camera && a.fg_pace == b.fg_pace && a.fg_sets == b.fg_sets && a.fg_auto_cap == b.fg_auto_cap && a.fg_auto_cap_lag == b.fg_auto_cap_lag && a.fg_auto_cap_lag_from == b.fg_auto_cap_lag_from && a.fg_auto_cap_min == b.fg_auto_cap_min && a.fg_auto_cap_max == b.fg_auto_cap_max && a.fg_pace_relax == b.fg_pace_relax && a.fg_drain_queue == b.fg_drain_queue && a.fg_done_fence == b.fg_done_fence && a.fg_ts_guard == b.fg_ts_guard && a.fg_camera_unjitter == b.fg_camera_unjitter && a.fg_mv_units == b.fg_mv_units && a.fg_trace_presents == b.fg_trace_presents && a.fg_trace_shots == b.fg_trace_shots && a.fg_present_gate == b.fg_present_gate && a.fg_sync == b.fg_sync && a.fg_frame_latency == b.fg_frame_latency && a.fg_skip == b.fg_skip && a.fg_enabled == b.fg_enabled && a.fg_toggle_key == b.fg_toggle_key && a.fg_buffers == b.fg_buffers && a.fg_present_thread == b.fg_present_thread && a.fg_create_extra == b.fg_create_extra && a.reflex == b.reflex && a.reflex_fps_limit == b.reflex_fps_limit && a.reflex_limiter == b.reflex_limiter &&
         a.reflex_probe == b.reflex_probe && a.reflex_markers == b.reflex_markers &&
         a.reflex_marker_set == b.reflex_marker_set && a.reflex_optimize == b.reflex_optimize &&
         a.toggle_key == b.toggle_key && a.cloth_mode == b.cloth_mode && a.cloth_scale == b.cloth_scale &&
         a.stereo_mode == b.stereo_mode && a.stereo_output == b.stereo_output && a.stereo_eye_size == b.stereo_eye_size && a.stereo_separation == b.stereo_separation &&
         a.stereo_convergence == b.stereo_convergence && a.stereo_show == b.stereo_show &&
         a.stereo_diff_gain == b.stereo_diff_gain && a.stereo_swap == b.stereo_swap && a.stereo_skip == b.stereo_skip && a.stereo_effects == b.stereo_effects && a.stereo_round_blur == b.stereo_round_blur && a.stereo_cursor == b.stereo_cursor &&
         a.stereo_aim_eye == b.stereo_aim_eye && a.stereo_markers == b.stereo_markers && a.display_follow == b.display_follow && a.display_move_to_shown == b.display_move_to_shown && a.display_portrait == b.display_portrait && a.display_dialog == b.display_dialog && a.display_cinematic_bars == b.display_cinematic_bars && a.display_ui_area == b.display_ui_area && a.display_window_mode == b.display_window_mode &&
         a.touch_walk_to == b.touch_walk_to && a.touch_walk_parkour == b.touch_walk_parkour && a.touch_stick_run == b.touch_stick_run && a.touch_map == b.touch_map && a.touch_map_zoom_out == b.touch_map_zoom_out && a.touch_dialog_pan_scale == b.touch_dialog_pan_scale &&
         a.touch_dialog_cards == b.touch_dialog_cards && a.touch_menu_cards == b.touch_menu_cards && a.touch_learn_more_cards == b.touch_learn_more_cards && a.touch_viewport_grace_ms == b.touch_viewport_grace_ms &&
         a.touch_fov == b.touch_fov && a.touch_hud == b.touch_hud && a.touch_portrait_shadows == b.touch_portrait_shadows &&
         a.touch_loading_hint_cards == b.touch_loading_hint_cards && a.touch_key_prompts_hide == b.touch_key_prompts_hide && a.touch_loading_cards == b.touch_loading_cards &&
         a.world_lod_distance == b.world_lod_distance && a.world_lod_skip == b.world_lod_skip && a.world_lod_mode == b.world_lod_mode && a.world_npc_density == b.world_npc_density &&
         a.world_npc_distance == b.world_npc_distance && a.world_npc_spawn_ceiling == b.world_npc_spawn_ceiling && a.world_npc_units == b.world_npc_units &&
         a.world_npc_mem_floor == b.world_npc_mem_floor && a.world_npc_senu_max == b.world_npc_senu_max &&
         a.world_npc_units_kill == b.world_npc_units_kill &&
         a.world_npc_units_log == b.world_npc_units_log && a.world_npc_units_rural == b.world_npc_units_rural &&
         a.world_npc_units_hostile == b.world_npc_units_hostile && a.world_npc_urban_threshold == b.world_npc_urban_threshold && a.world_npc_units_max == b.world_npc_units_max &&
         a.world_npc_units_rate == b.world_npc_units_rate && a.world_tls_extend == b.world_tls_extend;
}
} // namespace

void config_block_fg() {
  if (title::origins) return;
  std::lock_guard lock(g_mutex);
  if (g_fg_blocked) return;
  g_fg_blocked = true;
  g_config.fg_mode = g_file.fg_mode = "off";
  ACO_LOG("config: Frame Generation off for this session (stereo)");
}

const Config& config() {
  if (!g_loaded) config_reload();
  return g_config;
}

bool config_reload() {
  Config c = load();
  std::lock_guard lock(g_mutex);
  // Compare against the file's previous contents, so runtime toggles survive until the file changes.
  bool changed = !g_loaded || !same(c, g_file);
  if (changed) {
    g_generation.fetch_add(1);
    g_file = c;
    g_config = c;
    ACO_LOG("config: enabled=%d backend=%s quality=%s fsr_sharpness=%g preset=%s debug=%s jitter=(%g,%g) mv=(%g,%g) render_scale=%g mip_bias=%s%+g latency_log=%d reflex=%s fps_limit=%g",
            c.enabled, c.backend.c_str(), c.quality.c_str(), c.fsr_sharpness, c.preset.c_str(), c.debug.c_str(), c.jitter_x,
            c.jitter_y, c.mv_x, c.mv_y, c.render_scale, c.mip_bias.c_str(), c.mip_bias_offset, c.latency_log,
            c.reflex.c_str(), c.reflex_fps_limit);
  }
  g_loaded = true;
  return changed;
}

namespace {
std::string trim(std::string s) {
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.pop_back();
  size_t i = s.find_first_not_of(" \t");
  return i == std::string::npos ? "" : s.substr(i);
}

// Reads (and with `value`, replaces) section.key in pharos.ini, editing only that line's value, like
// `quiver lab set`. Returns false if the key isn't in the file.
bool ini_line(const std::string& section, const std::string& key, const std::string* value, std::string& old) {
  std::wstring path = ini_path();
  std::ifstream in{std::filesystem::path(path), std::ios::binary};
  if (!in) return false;
  std::stringstream ss;
  ss << in.rdbuf();
  in.close();
  std::string text = ss.str(), out, cur;
  bool found = false;
  size_t pos = 0;
  while (pos < text.size()) {
    size_t nl = text.find('\n', pos);
    std::string line = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
    pos = nl == std::string::npos ? text.size() : nl + 1;
    std::string t = trim(line);
    if (!t.empty() && t[0] == '[' && t.back() == ']') {
      cur = t.substr(1, t.size() - 2);
    } else if (!found && cur == section && t.find('=') != std::string::npos && trim(t.substr(0, t.find('='))) == key) {
      found = true;
      old = trim(t.substr(t.find('=') + 1));
      if (value) line = key + "=" + *value + (line.size() && line.back() == '\r' ? "\r" : "");
    }
    out += line;
    if (nl != std::string::npos) out += '\n';
  }
  if (!found || !value || *value == old) return found;
  std::wstring tmp = path + L".tmp";
  {
    std::ofstream f(std::filesystem::path(tmp), std::ios::binary | std::ios::trunc);
    f << out;
  }
  return MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}
}  // namespace

void config_register_lab() {
  if (!lab_active()) return;
  // `quiver lab call <i> cfg section.key [value]`: read, or set and wait for the reload (pharos.ini
  // is re-read every 64 presents). The same file `quiver lab set <i> pharos:[section]key=value`
  // edits.
  lab_verb("cfg", [](const std::vector<std::string>& a, bool& ok) -> std::string {
    if (a.empty() || a[0].find('.') == std::string::npos) return lab_error(ok, "usage: cfg section.key [value]");
    std::string sec = a[0].substr(0, a[0].find('.')), key = a[0].substr(a[0].find('.') + 1), old;
    if (a.size() < 2) {
      if (!ini_line(sec, key, nullptr, old)) return lab_error(ok, "no " + a[0] + " in pharos.ini");
      return "{\"key\":" + json_str(a[0]) + ",\"value\":" + json_str(old) + "}";
    }
    unsigned gen = g_generation.load();
    if (!ini_line(sec, key, &a[1], old)) return lab_error(ok, "no " + a[0] + " in pharos.ini");
    bool reloaded = false;
    if (old != a[1])
      for (int i = 0; i < 200 && !(reloaded = g_generation.load() != gen); ++i) Sleep(50);
    return "{\"key\":" + json_str(a[0]) + ",\"value\":" + json_str(a[1]) + ",\"was\":" + json_str(old) +
           ",\"reloaded\":" + (reloaded ? "true" : "false") + "}";
  });
}

void config_toggle_upscaler() {
  std::lock_guard lock(g_mutex);
  g_config.enabled = !g_config.enabled;
  ACO_LOG("config: hotkey -> %s", g_config.enabled ? "DLSS" : "game TAA");
}

int config_toggle_vk() { return config_key_vk(config().toggle_key); }

int config_key_vk(const std::string& k) { return function_key(std::string_view(k)); }

} // namespace aco

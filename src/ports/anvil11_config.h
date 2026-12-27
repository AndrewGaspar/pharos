#pragma once
#include <string>

#include "reflex/reflex.h"

// <port>.ini (gaslight.ini, lumiere.ini), next to the DLL (Quiver's options surface of the same name
// writes it). Re-read every 64 presents.
namespace anvil11 {
struct Config {
  // [trace] enabled: auto = the frame recorder runs in the Quiver lab only | on | off. Read once,
  // when the game's first device is created.
  bool trace = false;

  // [upscaler] (docs/GASLIGHT.md and docs/LUMIERE.md, "DLSS Super Resolution").
  // enabled: DLSS SR on (live; toggle_key flips it during play). When it is off at startup the
  // game renders at the display's size and the port changes nothing.
  bool sr_enabled = true;
  std::string toggle_key = "F10";
  // backend: auto (DLSS on an NVIDIA adapter whose NGX initialises, else AMD FSR 3.1) | dlss | fsr
  // (live; docs/FSR.md, "Gaslight and Lumiere"). fsr_sharpness: FSR's RCAS pass, 0 (off) .. 1 (live).
  // fsr_fp16: auto | on | off, FSR's 16-bit shader variants (restart).
  std::string backend = "auto";
  float fsr_sharpness = 0.5f;
  std::string fsr_fp16 = "auto";
  // preset: default (the driver's choice) | K | L | M ... (live)
  std::string preset = "default";
  // quality: native (dlaa: its old name) | quality | balanced | performance | ultra_performance, or
  // scale (0.33..1) for a custom render scale, at the backend's own ratios (render_scale). Live
  // through the game's mode path.
  std::string quality = "quality";
  float scale = 0;  // 0 = from quality
  // compare: the left half shows the game's frame at the render size, scaled up without DLSS.
  bool compare = false;
  // Diagnostics (lab): jitter=0 stops the camera jitter; jitter_x / jitter_y are sign multipliers
  // on the offsets reported to DLSS.
  bool jitter = true;
  bool dump_motion_flags = false;  // Gaslight lab: include the native history flags in an explicit SR dump.
  // min_mode_h: on a desktop of an unusual shape, the render scale is raised until the tallest
  // 4:3/5:4/16:9/16:10 display mode is shown at least this tall (docs/GASLIGHT.md, "Smallest render
  // size"); 0 = no floor.
  int min_mode_h = 720;
  float jitter_x = 1, jitter_y = 1;
  // Temporarily disable the game's AA for DLSS SR, supported FG, or a stereo display request.
  bool game_aa_off = true;
  // [display] (ports with game hooks): the display mode, applied through the game's own path.
  // resolution: "game" (the game's choice), "desktop" or WxH (a real size); refresh: "game", "max" or Hz.
  std::string resolution = "game", refresh = "game";

  // [fg]: experimental frame generation (live). backend: auto (DLSS-G on NVIDIA, else FSR 3.1 2x) |
  // dlss | fsr, chosen once when frame generation first starts (restart).
  bool fg_enabled = false, fg_hudless = true;
  std::string fg_backend = "auto";
  bool fg_recompose_hud = false;  // Lab-only native UI overlay on generated stereo images.
  std::string fg_toggle_key = "F9";
  int fg_count = 2, fg_count_min = 2, fg_count_max = 4;  // 0 count selects Automatic.
  int fg_target_hz = 0;  // 0 detects the display refresh.
  int fg_trace_presents = 1200, fg_trace_shots = 120;  // lab-only present tracing limits
  int fg_bootstrap_delay_ms = 0;  // lab only: deliberately hold the bootstrap gate during real presents

  bool swap_eyes = false;
  float eye_offset_m = 0.0325f, convergence_m = 4.0f;
  aco::ReflexOptions reflex;

  // The render scale of `quality` (or `scale`) at the backend's ratios: DLSS 0.667 / 0.58 / 0.5 / 0.333,
  // FSR 1/1.5, 1/1.7, 1/2, 1/3 (AMD's FfxFsr3UpscalerQualityMode table); native = 1 (FSR native AA).
  float render_scale(bool fsr_ratios = false) const;
};
const Config& config();
void reload_config();
std::string config_json();
// Reloads so far (each re-read of the file), for modules that read their own keys.
unsigned config_generation();
// One value of <port>.ini as the file has it now, without comment and trailing blanks.
std::string ini_read(const wchar_t* section, const wchar_t* key, const char* fallback);
}  // namespace anvil11

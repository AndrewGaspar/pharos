#pragma once
#include <string>
#include <utility>
#include <vector>

namespace aco {

// pharos.ini, next to the DLL. Re-read periodically so most settings can be tuned live.
//
// [upscaler]
// enabled=1             ; 0 = leave the game's TAA alone
// backend=auto          ; auto (DLSS on NVIDIA, else FSR) | dlss | fsr | bilinear (no temporal AA; debugging)
// quality=custom        ; custom (render_scale as set) | native | quality | balanced | performance |
//                       ; ultra_performance: the render scale at the backend's own ratio
// fsr_sharpness=0.5     ; FSR's RCAS sharpening, 0 (off) .. 1
// fsr_fp16=auto         ; auto (if the device has 16-bit min precision) | on | off: FSR's FP16 shaders
// preset=M              ; DLSS render preset letter (J,K,L,M), or "default"
// debug=none            ; none | motion | depth  (replaces the output with a visualisation) | fsr_infinite (A/B: FSR told the far plane is infinite) | fsr_lut_on / fsr_lut_off (A/B: FSR's Lanczos LUT permutations, AMD's default, forced)
// jitter_x=1            ; multipliers applied to the engine's SubPixelJitter before DLSS
// jitter_y=1
// mv_x=1                ; multipliers applied to motion vectors (sign conventions)
// mv_y=1
// render_scale=0        ; >0: the game's PixelDensity, set live and in its ini (dlss/render_scale.h)
// mip_bias=auto         ; auto = log2(render/display) + mip_bias_offset, or a fixed number
// mip_bias_offset=0
// latency_log=0        ; 1 = write latency_taa.csv / latency_present.csv (see core/latency.h)
//
// [reflex]
// mode=on               ; off | on | boost (on + keep GPU clocks high)
// fps_limit=0           ; >0: Reflex frame rate cap (e.g. 160 just below a 165 Hz refresh)
// [head]: the picture as a window for a head-tracked display (docs/HEAD_WINDOW.md). Millimetres.
struct HeadConfig {
  std::string mode = "off";      // off | miniature (the game's framing, the glass at [stereo] convergence) | life-size
  std::string viewer = "fixed";  // fixed (at) | sway (around at) | eyes | openxr
  bool openxr_on_nvidia = false;
  float centre[3] = {};         // viewer=eyes: where the viewer sits, mm; z 0 = in front of the middle, at `distance`
  std::string recentre = "keep";  // keep | here | middle: done once when it changes, and Pharos sets it back
  float at[3] = {0, 0, 600}, sway[3] = {100, 40, 60};
  float period = 6, ipd = 63;
  std::string aim = "hold";  // hold (sideways and up, while a bow is drawn or Senu searches) | move
  float screen_width = 597, distance = 600;  // the picture on the display; the viewer who sees the game's framing
  float depth = .38f, motion = 1, reach = 200;
  bool operator==(const HeadConfig&) const = default;
};
struct OpenxrConfig {
  std::string display = "auto";  // auto | headset | panel
  float width = 0, distance = 2, height = 0;  // the screen in a headset, metres; width 0 = what its view allows
  float depth = 1, reach = .5f, predict = 1;
  std::string layer = "quad";  // quad | projection
  std::string recenter_key = "F8";
  bool operator==(const OpenxrConfig&) const = default;
};
#ifdef PHAROS_NEURAL
struct NeuralConfig {  // [neural]: DLSS 5, only in the test version (neural/pass.h); the values: neural/neural.h
  bool enabled = false;
  int preset = 1, style = 1;
  float intensity = 1.0f, tone = 1.0f, structure = 1.0f, skin = 0.5f;
  std::string toggle_key = "F7";  // F1..F24 or none
  bool auto_mask = true;
  int feed = 0;  // neural::Feed: bytes | code | light
  bool history = true, depth = true;
  bool video = false;  // films from files too: pass.h, neural_on_present
  bool operator==(const NeuralConfig&) const = default;
};
#endif
struct Config {
#ifdef PHAROS_NEURAL
  NeuralConfig neural;
#endif
  HeadConfig head;
  OpenxrConfig openxr;
  bool enabled = true;
  std::string backend = "auto";
  std::string quality = "custom";
  float fsr_sharpness = 0.5f;
  std::string fsr_fp16 = "auto";
  std::string preset = "M";
  std::string debug = "none";
  bool debug_last_step = true;     // [debug] last_step: core/last_step.h
  int debug_gpu_steps = 0;         // [debug] gpu_steps: a GPU timestamp with each step; 2 = and with each pass of the game's
  bool debug_light_tiles = true;   // [debug] light_tiles: the head window's corrections of the light tiles
  float jitter_x = 1.0f, jitter_y = 1.0f;
  float mv_x = 1.0f, mv_y = 1.0f;
  float render_scale = 0.0f;
  bool particle_samples = true;
  std::string mip_bias = "auto";
  float mip_bias_offset = 0.0f;
  bool latency_log = false;
  std::string fg_mode = "off";  // [fg] mode: off | on (Vulkan route, broken) | d3d12 (Frame Generation: DLSS-G or FSR)
  std::string fg_backend = "auto";  // [fg] backend: auto (DLSS-G on NVIDIA, else FSR 3.1) | dlss | fsr
  float fg_mv_scale = 1.0f;     // [fg] mv_scale: motion vector normalisation (UV units -> 1)
  std::string fg_show = "both";  // [fg] show: both | generated | real (debug: present only one kind)
  bool fg_pacing = true;
  bool fg_debug_fill = false;
  int fg_ngx_log = 0;
  bool fg_bb_format_dxgi = false;  // [fg] bb_format_dxgi
  std::string fg_input = "swapchain";  // [fg] input: swapchain | copy
  bool fg_swap_outputs = false;         // [fg] swap_outputs (debug)
  bool fg_hudless = true;
  float fg_refresh_hz = 0.0f;   // [fg] refresh_hz: display refresh (DLSSG.RefreshRate, MFG target); 0 = detect
  float fg_target_hz = 0.0f;    // [fg] target_hz: presents/s to aim for (cap = target / multiplier); 0 = refresh
  int fg_count = 2;  // [fg] count: frames presented per real frame (2 = 2x .. 6 = 6x); 0 = auto (dynamic)
  int fg_count_min = 2, fg_count_max = 4;  // [fg] count_min / count_max: range of count=auto
  int fg_show_index = 1;
  bool fg_raw_output = false;  // [fg] raw_output (debug)
  bool fg_trace_cu = false;
  int fg_present_thread = 1;  // [fg] present_thread (mode=d3d12, at swapchain creation): 0 inline, 1 proxy+thread, 2 proxy+inline
  bool fg_enabled = true;          // [fg] enabled: initial state of the F9 toggle (mode=d3d12)
  std::string fg_toggle_key = "F9";  // [fg] toggle_key: F1..F24 or none (Frame Generation on/off live)
  std::string fg_skip;  // [fg] skip (bisecting): eval | d3d12 | present2
  int fg_frame_latency = 0;  // [fg] frame_latency: DXGI maximum frame latency while FG runs (0 = the game's)
  int fg_buffers = 0;        // [fg] buffers: minimum swapchain buffer count (mode=d3d12, at creation/resize)
  std::string fg_sync = "cpu";  // [fg] sync: how D3D11 waits for DLSS-G output: cpu | gpu
  bool fg_present_gate = true;  // [fg] present_gate: render thread yields the context to the present thread
  std::string fg_camera = "engine";  // [fg] camera: engine (the game's matrices) | identity
  bool fg_camera_unjitter = true;     // [fg] camera_unjitter: strip TAA jitter from the projection
  std::string fg_mv_units = "px";    // [fg] mv_units: px (MvecScale = mv_scale x render size) | uv
  bool fg_auto_cap = true;        // [fg] auto_cap: cap the real frame rate with headroom (feedback, fg_d3d12.cpp)
  float fg_auto_cap_lag = 0.7f;   // [fg] auto_cap_lag: target DLSS-G done time after the game's Present, in frames
  std::string fg_auto_cap_lag_from = "ready";  // [fg] auto_cap_lag_from: ready | gpu (which "done" time auto_cap_lag measures)
  float fg_auto_cap_min = 0, fg_auto_cap_max = 0;  // [fg] auto_cap_min / auto_cap_max (fps; 0 = 30 / 240)
  int fg_sets = 2;  // [fg] sets: texture sets in flight (2 | 3: the present thread may lag two frames)
  std::string fg_pace = "smooth";  // [fg] pace: ready | smooth | arrival (when the generated frame is presented)
  float fg_pace_relax = 0.5f;     // [fg] pace_relax (pace=smooth)
  bool fg_drain_queue = false;    // [fg] drain_queue (fg/queue_drain.h)
  std::string fg_done_fence = "shared";  // [fg] done_fence: shared | private (fence the CPU waits use)
  bool fg_ts_guard = true;  // [fg] ts_guard: also wait for DLSS-G's end-of-work timestamp before presenting
  int fg_trace_presents = 1200;  // [fg] trace_presents: presents timed per `touch <out>/fgtrace-start`
  int fg_trace_shots = 120;      // [fg] trace_shots: of those, how many get an image band captured
  bool fg_verify = false;  // [fg] verify: log/dump (previous real, generated, current real) every 2 s
  bool fg12_descriptor_heap = true;  // [fg] descriptor_heap (mode=d3d12): VKD3D_CONFIG=descriptor_heap for our device
  bool fg_hide_handle64 = false;  // [fg] hide_handle64 (experiment): evaluation then fails, DLSS-G needs them    // [fg] trace_cu (debug): log NGX CUDA-kernel creation/launches  // [fg] show_index: which generated index to present          // [fg] refresh_hz (DLSSG.RefreshRate)               // [fg] hudless: pass the DLSS output as HUD-less colour
  std::vector<std::pair<std::string, unsigned int>> fg_create_extra;  // [fg] create_extra=DLSSG.Name:value,...
  std::vector<std::pair<std::string, unsigned int>> fg_extra;  // [fg] extra=DLSSG.Name:value,...           // [fg] ngx_log: 1 = NGX log lines into pharos.log, 2 = verbose   // [fg] debug_fill: pre-fill the output with magenta        // [fg] pacing: present the real frame half a frame after the generated one
  std::string toggle_key = "F10";  // [upscaler] toggle_key: F1..F24 or none (DLSS <-> game TAA)
  std::string reflex = "on";     // [reflex] mode
  float reflex_fps_limit = 0.0f;  // [reflex] fps_limit
  std::string reflex_limiter = "auto";  // [reflex] limiter: auto (cpu while FG generates, else driver) | driver (Reflex minimumInterval) | cpu (our own wait)
  bool reflex_markers = true;     // [reflex] markers
  std::string reflex_marker_set = "minimal";  // [reflex] marker_set: minimal | full (experiments)
  bool reflex_optimize = false;   // [reflex] optimize: bUseMarkersToOptimize
  bool reflex_probe = false;
  float world_npc_density = 1.0f;         // [world] npc_density
  float world_npc_distance = 1.0f;        // [world] npc_distance
  float world_npc_spawn_ceiling = 800.0f; // [world] npc_spawn_ceiling: most characters spawned at once (effective cap)
  float world_npc_mem_floor = 3072.0f;    // [world] npc_mem_floor: MB of free host memory below which the cap stops growing (0 = off)
  float world_npc_senu_max = 0.0f;        // [world] npc_senu_max: most characters spawned while the camera is away from the player (Senu; 0 = no limit)
  float world_npc_units = 1.0f;           // [world] npc_units (experiment)
  float world_npc_units_rural = 2.0f;     // [world] npc_units_rural: civilians away from towns
  float world_npc_units_hostile = 1.0f;   // [world] npc_units_hostile: soldiers, bandits (1 = vanilla)
  float world_npc_urban_threshold = 300.0f; // [world] npc_urban_threshold: original units within ~150 m that make a place urban
  float world_npc_units_log = 0.0f;       // [world] npc_units_log (diagnostics)
  float world_npc_units_rate = 0.0f;      // [world] npc_units_rate (diagnostics): extra units created per 100 ms (0 = 96)
  float world_npc_units_max = 0.0f;       // [world] npc_units_max: cap on extra units per world (0 = built-in)
  float world_npc_units_kill = 0.0f;      // [world] npc_units_kill (test: raise by one to kill an extra unit)
  float world_tls_extend = 1.0f;          // [world] tls_extend: virtual TLS indices past the process limit (core/tlsext.h)
  float world_lod_distance = 1.0f;        // [world] lod_distance
  std::string world_lod_mode = "far";      // [world] lod_mode: far (patched culling shaders, LOD range max only) | all (old: scale every range)
  std::string world_lod_skip;             // [world] lod_skip (diagnostics): culling shader hash prefixes left unpatched
  std::string stereo_mode = "off";      // [stereo] mode: off | sbs (both eyes, side by side) | auto (sbs on a HypXRland stereo display)
  std::string stereo_eye_size = "window";  // [stereo] eye_size: window | width | half | auto (Origins; stereo_eye_size())
  std::string stereo_output = "auto";   // [stereo] output (at swapchain creation): auto | hsbs (eyes squeezed into the window) | sbs (2x wide swapchain, each eye 1:1)
  float stereo_separation = 32.5f;      // [stereo] separation: eye offset from the centre, mm (each eye)
  float stereo_convergence = 4.0f;      // [stereo] convergence: distance of zero disparity, m (0 = parallel)
  std::string stereo_show = "sbs";      // [stereo] show: sbs | left | right | diff (debug views)
  float stereo_diff_gain = 16.0f;       // [stereo] diff_gain: show=diff amplification
  bool stereo_swap = false;             // [stereo] swap: exchange the eyes
  bool stereo_round_blur = true;  // [stereo] round_blur (debugging): eye_size=width's blurs as wide as at the window's width
  std::string stereo_effects = "ssr,fog,clouds,cloudmarch,shadow,flare,cull";  // [stereo] effects (debugging): effect cameras shifted per eye
  std::string stereo_skip;              // [stereo] skip (debugging): kinds of recorded calls left out of the replay
  std::string stereo_aim_eye = "left";
  bool stereo_markers = true;
  bool display_follow = true;
  std::string display_portrait = "box";  // [touch] portrait: box (the game's 16:9 band) | full (experimental)  // [touch] follow: the window takes a touch viewport's shape (core/display.h)
  // [touch] window_mode: borderless (the default: while a phone streams, Odyssey reads WindowMode=3 from its
  // ini, so it renders at its window's shape; core/display.cpp) | keep (the ini's own mode)
  std::string display_window_mode = "borderless";
  // [display] cinematic_bars: game | fill (a window that isn't 16:9: the game's bars around a cinematic's
  // 16:9 shot are removed and the scene it renders under them shows; world/cinefill.h)
  bool display_move_to_shown = true;  // [display] move_to_shown: a fullscreen game follows its window to the monitor it is shown on (core/shown_display.h)
  std::string display_cinematic_bars = "game";
  // [display] ui_area: game (ACOdyssey.ini's own WideAspectStretchedHUDMode) | full (the HUD to the
  // window's edges) | 16:9 (the HUD in the centred 16:9 box of a wider window); written into the game's
  // ini at startup (world/cinefill.h)
  std::string display_ui_area = "game";
  std::string display_dialog = "pan";  // [touch] dialog_portrait: pan (full height, the game's bars removed, drag to pan; world/dialog_pan.h) | letterbox (dialogue at 16:9, the phone's width) | off
  std::string stereo_cursor = "game";   // [stereo] cursor: game | depth (hide the game's arrow, draw ours at scene depth)
  bool touch_walk_to = true;       // [touch] walk_to: a tap on the ground walks there (Aegis, world/walk_to.h)
  bool touch_walk_parkour = false; // [touch] walk_parkour: on = tap to walk climbs and free-runs (keyboard parkour keys) instead of detouring or refusing walls (experimental)
  bool touch_stick_run = true;     // [touch] stick_run: on = the move stick pushed hard holds Left Shift (free-run; climbs at a wall's foot) (world/stick_run.h)
  bool touch_map = true;           // [touch] map: direct (fingers drive the world map's camera, world/map_touch.h) | off
  float touch_dialog_pan_scale = 0.0f;  // [touch] dialog_pan_scale: the 16:9 frame's height / the window's in portrait dialogue (0 = auto: the window's pixel count)
  float touch_map_zoom_out = 20000.0f;  // [touch] map_zoom_out: highest map camera height for the phone (Odyssey's own: 9200)
  bool touch_dialog_cards = true;  // [touch] dialog_cards: on = Aegis draws dialogue choices and subtitles as touch cards (world/dialogue.h)
  bool touch_menu_cards = true;    // [touch] menu_cards: on = Aegis draws menus and Yes/No dialogs for the phone (world/menus.h)
  bool touch_learn_more_cards = true;  // [touch] learn_more_cards: on = Aegis draws a station's Learn More page for the phone (world/learnmore.h)
  int touch_viewport_grace_ms = 3000;  // [touch] viewport_grace_ms: a lost viewport is held this long before subscribers see "none" (core/quiver.cpp)
  bool touch_hud = true;           // [touch] hud: aegis = Aegis draws the world's HUD for a phone, the game's compass and tour panel left out (world/hud.h) | game
  // [touch] portrait_shadows: wide = a frame narrower than square gets the sun shadow distance of a 16:9 one
  // (Odyssey stretches its cascades by (16/9) / aspect; world/portrait_shadows.h) | game
  bool touch_portrait_shadows = true;
  bool touch_fov = true;           // [touch] fov: pinch = a pinch in the world zooms the camera's field of view for the session (world/fov_touch.h) | off
  bool touch_loading_cards = true;  // [touch] loading_cards: on = Aegis lays the startup screen out for a portrait phone (world/loadscreen.h)
  bool touch_loading_hint_cards = true;  // [touch] loading_hint_cards: on = Aegis draws a portrait loading screen's hint for the phone, the game's left out of the frame (world/loading_hint.h)
  bool touch_key_prompts_hide = true;  // [touch] key_prompts: hide = while a phone drives the game, the game's keyboard prompts the phone has a button for are left out of the frame (world/key_prompts.h) | show
  std::string cloth_mode = "game";  // [cloth] mode: game | render | scale (see cloth/cloth.h)
  float cloth_scale = 1.0f;         // [cloth] scale (mode=scale, diagnostics)
};

const Config& config();
// Re-reads the file; returns true if anything changed.
bool config_reload();
// Stereo may run this session: Frame Generation stays off until the game restarts (Aegis; no-op in Origins).
void config_block_fg();
// Lab channel verb `cfg section.key [value]` (core/lab.h); inert outside the lab.
void config_register_lab();
// Runtime toggle (hotkey) between DLSS and the game's TAA; reverts when the file changes.
void config_toggle_upscaler();
int config_toggle_vk();  // virtual-key code of [upscaler] toggle_key, 0 = none
int config_key_vk(const std::string& key);  // "F1".."F24" -> virtual-key code, else 0

} // namespace aco

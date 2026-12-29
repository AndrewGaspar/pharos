#pragma once
#include <wrl/client.h>
#include <d3d11.h>
#include <dxgi.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace aco { struct FgInputs; struct FgSceneRegion; }

// DLSS Super Resolution (anvil11_sr.cpp), called by the shared proxy (anvil11.cpp) and recorder
// (anvil11_trace.cpp). What differs between the games, the passes by shader hash and the camera
// buffer's layout, is in the port's profile (anvil11_profile.h). Described for Syndicate
// (docs/GASLIGHT.md, "DLSS Super Resolution"); Unity: docs/LUMIERE.md.
//
//  * Render size. While SR is on, the game is shown a back buffer of the render size R (ours) and
//    the swapchain's description says R; the real swapchain stays at the display size D.
//  * Jitter. Every upload of the main camera's 656-byte constant buffer (b2) gets a Halton offset
//    in its projection and the rows derived from it, except in the UI pass.
//  * At the UI composite (PS 72080aaf, after grading): motion vectors from depth and the current
//    and previous cameras, DLSS from the graded scene at R to D, then the composite and the final
//    copy run at D into the real back buffer. The UI pass itself is redirected to a D-sized copy
//    of its 2x MSAA target with scaled viewports, so the HUD is drawn sharp at D.
namespace anvil11::hdr { struct FgMotion; struct RenderLayout; }
namespace anvil11::sr {
// The size of the back buffer the game has now, without HDR (false: none yet, or HDR owns it).
bool game_buffer_size(unsigned* width, unsigned* height);
#ifdef ANVIL11_STEREO_REPLAY
bool stereo_native_frame();
float stereo_projection_zoom();
#endif

// True while the port issues its own D3D11 calls: the context hooks pass straight through.
extern thread_local bool t_internal;

class InternalScope {
 public:
  InternalScope() { t_internal = true; }
  ~InternalScope() { t_internal = previous_; }
  InternalScope(const InternalScope&) = delete;
  InternalScope& operator=(const InternalScope&) = delete;

 private:
  const bool previous_ = t_internal;
};

// Stereo is armed only by a replay backend with a qualified native pair. The right eye replays
// before before_present advances the simulation serial. Ordinary game calls select eye zero.
class EyeScope {
 public:
  explicit EyeScope(unsigned eye);
  ~EyeScope();
  EyeScope(const EyeScope&) = delete;
  EyeScope& operator=(const EyeScope&) = delete;

 private:
  unsigned previous_;
};
void set_stereo_active(bool active);
bool stereo_active();
void set_native_fg_stereo(bool active);
bool native_fg_stereo();
bool stereo_ui_phase();
// The private binding contains the actual eye transform, without jitter. Apply the frame's
// jitter to that copy. Only a proven linear-depth list supplies the corresponding camera.
// Pass that command list for a deferred depth camera. Null is the immediate draw path.
bool eye_camera(unsigned eye, void* data, size_t bytes, bool depth_camera, ID3D11CommandList* depth_list = nullptr);
// Return the completed eye color (AddRef). The scaled path captures it before replay's final copy.
bool finish_eye(IDXGISwapChain* sc, ID3D11Texture2D** output);
bool stereo_frame_placement_matches();
// The full-SBS output path owns a private eye. Its target may still be at
// normal width until Wine's native Wayland surface becomes visible to HypXRland.
// Returns that game's composed eye (AddRef) if requested.
bool full_stream_target(IDXGISwapChain* sc, ID3D11Texture2D** eye = nullptr);
bool full_stream_visible(IDXGISwapChain* sc);
// Fill the carrier with one view. Return true when its actual back buffer is one pane and can use mono FG.
bool stream_mono_frame(IDXGISwapChain* sc, bool resize_carrier);
struct StereoExtent {
  unsigned render_width, render_height, display_width, display_height;
  float projection_zoom;
};
bool stereo_extent(IDXGISwapChain* sc, StereoExtent* size);
void reset_stereo_history();
std::string stereo_receipt_json();

void configure_display();  // config and mode mapping, before the game has acquired a chain
bool display_configured();
bool game_startup_borderless();
void install(ID3D11Device* dev);  // the game's rendering device, after its context hooks are in
bool installed();
UINT selected_adapter_vendor();  // physical vendor of the presenting device, independent of SR availability
// The adapter is NVIDIA's physically and as DXGI presents it: [fg] backend=auto may try DLSS-G (the
// rule [upscaler] backend=auto uses for DLSS; docs/FSR.md, "Gaslight and Lumiere").
bool nvapi_adapter();
bool ngx_starting();  // the upscaler is starting NGX on its own thread
UINT dxgi_adapter_vendor();  // the presenting adapter's vendor as DXGI reports it (0 before install)
// [upscaler] backend resolves to DLSS on this adapter (HDR upscaling is DLSS-only).
bool upscaler_dlss();
// The first D3D11 device the game creates, before the rendering device is selected: its vendor gives
// the render scale at startup the selected backend's ratio.
void note_first_device(ID3D11Device* dev);

// Swapchain (anvil11.cpp).
void swapchain_created(IDXGISwapChain* sc);
// The game's ResizeBuffers: returns true when handled here (the result in *hr).
bool resize_buffers(IDXGISwapChain* sc, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT flags, HRESULT* hr);
bool get_buffer(IDXGISwapChain* sc, UINT index, REFIID riid, void** out);
// [fg] present_thread=1, read at start: SDR frames, flat and 3D, are drawn into a texture of ours, and the
// present thread shows them. The game's thread then doesn't wait between a generated and a rendered frame.
bool present_threaded();
// What our finished frames are drawn into: the swapchain's buffer, or the present thread's texture.
Microsoft::WRL::ComPtr<ID3D11Texture2D> present_target(IDXGISwapChain* sc);
void adjust_desc(IDXGISwapChain* sc, UINT* w, UINT* h);
// Display modes: while SR renders below the display size, the game is shown every mode scaled by
// the render scale, so it picks the render size as its resolution and sizes its targets from it.
bool scaling_modes();
// A mode list for the game follows: the desktop size and the real modes (they set the smallest
// render scale the game survives; docs/GASLIGHT.md, "Smallest render size").
void begin_modes(UINT desk_w, UINT desk_h, const std::vector<std::pair<UINT, UINT>>& modes);
// Desktop HDR with DLSS starts at the monitor's size and asks for the render size once NGX is ready.
// Unity reads the mode list only at startup and takes the closest mode of the shape when the size
// isn't in it: the size to add to that list (false: nothing to add).
bool hdr_startup_mode(UINT desk_w, UINT desk_h, UINT* w, UINT* h);
void enter_mode(UINT shown_w, UINT shown_h, UINT real_w, UINT real_h);
void show_mode(UINT* w, UINT* h);  // a real mode's size -> the size the game is shown
bool real_mode(UINT* w, UINT* h);  // a shown mode's real size (false: not one we showed)
void shown_size(UINT w, UINT h, UINT* sw, UINT* sh);  // a real size as the shown modes scale it
// A real size as the game renders it (its client size; the same as shown_size unless the port's
// profile reshapes modes, profile().mode_shape).
void client_size(UINT w, UINT h, UINT* cw, UINT* ch);
// Whether the Win32 client spans both packed eyes of a negotiated Quiver stream.
bool packed_stream_client(UINT w, UINT h);
// Vert+ (Lumière): a main camera whose scene is narrower than min_aspect is widened vertically so it
// keeps min_aspect's horizontal field of view; 0 = off (the game's projection as it is).
void set_vert_plus(float min_aspect);
// The real display mode the game last switched to (or was asked to switch to) through a scaled one
// (0x0 before): its window covers it.
void display_size(UINT* w, UINT* h);
void before_present(IDXGISwapChain* sc, bool image_ready, bool wants_stereo);
struct HdrEvaluation {
  uint64_t frame = 0;
  bool reset = false;
  const char* status = "not eligible";
  float jitter_x = 0, jitter_y = 0;  // render pixels: the camera offset of the evaluated frame
};
// Only the tagged mono HDR owner can submit this render-sized FP16 scene and
// its output-sized FP16 target. The depth/camera come from the submitted game draw.
bool evaluate_hdr(IDXGISwapChain* chain, uint64_t generation, hdr::RenderLayout window, ID3D11Texture2D* scene,
                  ID3D11Texture2D* output, HdrEvaluation& receipt, hdr::FgMotion* fg = nullptr);
// The verified native HUD composite of an HDR frame. The next HUD pass on this target gets the
// unjittered camera (begin_ui_phase).
void hdr_hud_composited(ID3D11Texture2D* ui);
void suspend_hdr_evaluation(IDXGISwapChain* chain, uint64_t generation);
bool stream_hdr_backend_ready(bool split);
// An HDR split on a desktop monitor ([hdr] desktop): the render size and the size the game is shown
// for real mode w x h at render scale `scale`, after the same scale floor as SDR DLSS. False when
// the floor leaves the scale at 1 (DLAA).
bool hdr_mode_sizes(unsigned w, unsigned h, float scale, unsigned* rw, unsigned* rh, unsigned* sw, unsigned* sh);
bool stream_hdr_quality_requested(IDXGISwapChain* chain = nullptr);
bool stream_hdr_mode_pending(IDXGISwapChain* chain);
bool stream_hdr_mode_echo(IDXGISwapChain* chain, unsigned w, unsigned h, unsigned hz);
void stream_hdr_mode_committed(IDXGISwapChain* chain);
void drop_hdr_history(IDXGISwapChain* chain, uint64_t generation);
void note_successful_present();
// Immediately after before_present(): last complete FG inputs for this presenting chain (AddRef'd).
bool fg_inputs(IDXGISwapChain* sc, aco::FgInputs* out);
// As above, returning two matching frame stamps only after both eye snapshots have completed.
bool fg_stereo_inputs(IDXGISwapChain* sc, aco::FgInputs (&out)[2]);
// Both returned UI layers are AddRef'd and belong to the requested presented frame.
bool fg_stereo_overlays(IDXGISwapChain* sc, uint64_t frame, const aco::FgSceneRegion& region,
                        ID3D11Texture2D** left, ID3D11Texture2D** right);
// Overlay is a layer returned by fg_stereo_overlays. The resulting texture is AddRef'd.
bool draw_fg_stereo_overlay(unsigned eye, ID3D11Texture2D* generated, ID3D11Texture2D* overlay,
                            ID3D11Texture2D** composite);
// Live render scale (ports whose profile has game hooks): when the configured scale changes,
// before_present calls the request function (anvil11.cpp posts a message to the game's window); its
// window procedure then calls apply_live_scale on the game's window thread, with a function that makes
// the game list the display modes again. The game then switches modes through its own apply path.
using LiveRequestFn = void (*)();
void set_live_request(LiveRequestFn fn);
void apply_live_scale(const std::function<void()>& reenumerate);
// The port's game hooks' state as JSON ("null" without them).
std::string game_status();

// From the shared device and context hooks (anvil11_trace.cpp).
void pixel_shader_created(ID3D11PixelShader* ps, uint64_t hash);
void compute_shader_created(uint64_t hash);
void after_map(ID3D11DeviceContext* ctx, ID3D11Resource* r, D3D11_MAP type, const D3D11_MAPPED_SUBRESOURCE* m);
// Both upload paths report the projection zoom of a submitted unjittered main camera, or 0 otherwise.
float before_unmap(ID3D11DeviceContext* ctx, ID3D11Resource* r);
// UpdateSubresource of a whole constant buffer: the data to pass on (scratch holds a modified copy).
const void* filter_update(ID3D11DeviceContext* ctx, ID3D11Resource* r, const D3D11_BOX* box, const void* data,
                          void* scratch, size_t scratch_size, float& zoom);
// Draw (non-indexed): true when the port issued it itself.
bool draw(ID3D11DeviceContext* ctx, UINT n, UINT start);
void invalidate_hdr_camera(ID3D11DeviceContext* ctx, ID3D11Resource* destination);
bool observing_hdr_camera();
ID3D11RenderTargetView* clear_rtv(ID3D11DeviceContext* ctx, ID3D11RenderTargetView* v);
ID3D11DepthStencilView* clear_dsv(ID3D11DeviceContext* ctx, ID3D11DepthStencilView* v);
void finished_list(ID3D11DeviceContext* ctx, ID3D11CommandList* cl);
void executing_list(ID3D11DeviceContext* ctx, ID3D11CommandList* cl);
void executed_list(ID3D11DeviceContext* ctx, ID3D11CommandList* cl);

std::string status_json();
// The flicker probe (lab): "on", "off" or "" (state only); returns its counters as JSON.
std::string probe(const std::string& arg);
// Lab: Vert+ on the game's culling buffers: "fix" (widened, the default), "off" (left native), "none"
// (the main camera's GPU frustum and occlusion culling off), or "" (state only).
std::string cull(const std::string& arg);
// The last main camera the game uploaded on the immediate context (b2 rows 0 and 1): false before one.
bool main_camera_pose(float eye[3], float forward[3], uint64_t* frame);
// Lab: the next composite writes its scene (render size) and our display-size output as PPMs into
// the output folder (sr-scene.ppm, sr-out.ppm).
std::string dump();
}  // namespace anvil11::sr

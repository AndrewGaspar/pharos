#pragma once
#include <d3d12.h>
#include <wrl/client.h>

struct NVSDK_NGX_Parameter;
namespace bifrost {
struct DrawState;
}
// Frame generation in a game that calls DLSS itself (Mirage): copies of the motion vectors and the depth each DLSS
// call is given, and of the finished picture before the interface goes over it, one set per eye. Valhalla's come from
// its TAA pass instead (bifrost_scene.h).
namespace bifrost::guides {
#if defined(PORT_MIRAGE)
constexpr bool supported = true;
#else
constexpr bool supported = false;
#endif
// [fg] enabled=1 when the game started. The game's DLSS calls have to be followed from the first one, and the present
// thread needs a swapchain of its own, so switching it on later takes a restart.
bool wanted();
// While frame generation is switched off nothing is copied.
void run(bool on);

struct Eye {
  Microsoft::WRL::ComPtr<ID3D12Resource> motion, depth, picture;  // picture: without the interface; may be missing
  UINT64 call{};  // the DLSS call; both eyes of one frame have the same. 0: nothing new since the last take
  UINT width{}, height{};
  float jitter[2]{};
  bool reset{}, motion_jittered{}, depth_inverted{};
};
UINT64 next_call();
// Right before a DLSS evaluation is recorded on `list`: its inputs are readable by compute shaders then, and the
// evaluation leaves the list's state to the caller anyway. `flags`: DLSS.Feature.Create.Flags of the feature.
void inputs(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Parameter* params, int flags, int eye, UINT64 call);
// Right before the interface pass draws: copies the scene that pass reads. The sizes are the scene's and the target's.
void picture(ID3D12GraphicsCommandList* list, const DrawState& state, UINT scene_width, UINT scene_height,
             UINT width, UINT height, DXGI_FORMAT format, int eye, bool hdr10);
void submitted(ID3D12CommandList* list);
void clear(ID3D12GraphicsCommandList* list);
// What was submitted since the last call.
void take(Eye (&eyes)[2]);
}  // namespace bifrost::guides

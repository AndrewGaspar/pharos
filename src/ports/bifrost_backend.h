#pragma once
#include <d3d12.h>

#include <string>

// Which upscaler and which frame generation run (docs/FSR.md, "Bifrost"): `[upscaler] backend` and
// `[fg] backend` = auto | dlss | fsr, resolved against the presenting adapter's vendor and whether NGX
// came up. Inert state only: the backends themselves are bifrost_sr.cpp (DLSS, FSR upscaling) and
// bifrost_present.cpp (DLSS-G, FSR frame interpolation).
namespace bifrost {
enum class Backend { none, dlss, fsr };
const char* backend_name(Backend b);

// The D3D12 device's adapter (DXGI, by LUID): its vendor and name, logged once. 0 until known.
void observe_adapter(ID3D12Device* device);
unsigned adapter_vendor();
inline bool nvidia_adapter() { return adapter_vendor() == 0x10de; }

// NGX as Bifrost found it: -1 not tried yet, 0 unavailable (no driver, init or capability failed),
// 1 available. Super resolution and frame generation separately.
void set_ngx_state(int sr, int fg);
int ngx_sr_state();
int ngx_fg_state();

// From bifrost.ini, read about once a second on the presenting thread (Session::controls).
void read_backend_options();
// The upscaler and frame generation to run now. Logs one line whenever the answer changes.
Backend upscaler_backend();
Backend fg_backend();
// [upscaler] fsr_sharpness, 0..1 (RCAS; 0 skips it).
float fsr_sharpness();
// [upscaler] quality: the render scale for the resolved upscaler's ratio (FSR 1/1.5, 1/1.7, 1/2, 1/3;
// DLSS 0.667, 0.58, 0.5, 0.333; native 1); 0 for custom (render_scale applies).
float quality_scale();
}  // namespace bifrost

#include "fg/color.h"
#include <string>

#include "core/hook.h"
#include "core/vtidx.h"
#include "dlss/kernels.h"

namespace aco::fg_color {
using Microsoft::WRL::ComPtr;
namespace {
// ST 2084 absolute luminance, BT.709 <-> BT.2020 with D65 white.
// scRGB 1.0 represents 80 cd/m². Clip only to the representable BT.2020/PQ
// gamut after converting primaries; wide-gamut scRGB can have negative channels.
constexpr char shader[] = R"(
Texture2D<float4> src : register(t0);
RWTexture2D<float4> dst : register(u0);
static const float m1 = 2610./16384., m2 = 2523./32.;
static const float c1 = 3424./4096., c2 = 2413./128., c3 = 2392./128.;
[numthreads(8,8,1)]
void main(uint2 xy : SV_DispatchThreadID) {
    uint w,h; src.GetDimensions(w,h);
    if (xy.x >= w || xy.y >= h) return;
    float4 v = src.Load(int3(xy,0));
#ifdef ENCODE
    float3 light = mul(float3x3(.627404, .329283, .043313,
                                 .069097, .919540, .011362,
                                 .016391, .088013, .895595), v.rgb);
    float3 n = pow(saturate(light * (80./10000.)), m1);
    dst[xy] = float4(pow((c1+c2*n)/(1.+c3*n), m2), v.a);
#else
    float3 n = pow(saturate(v.rgb), 1./m2);
    float3 light = pow(max(n-c1,0.)/(c2-c3*n), 1./m1) * (10000./80.);
    dst[xy] = float4(mul(float3x3(1.660491,-.587641,-.072850,
                                -.124550,1.132900,-.008349,
                                -.018151,-.100579,1.118730), light), v.a);
#endif
}
)";
} // namespace

bool Converter::record(ID3D11Device* dev, ID3D11Texture2D* src, ID3D11Texture2D* dst, bool encode,
                       ID3D11CommandList** result) {
  if (failed) return false;
  if (!recording && FAILED(dev->CreateDeferredContext(0, &recording))) return false;
  auto& cs = encode ? to_pq : from_pq;
  if (!cs) {
    std::string code = encode ? "#define ENCODE\n" : "";
    code += shader;
    cs.Attach(kernels::compile(dev, code.data(), code.size(), encode ? "scRGB_to_HDR10" : "HDR10_to_scRGB"));
    if (!cs) {
      failed = true;
      return false;
    }
  }
  ComPtr<ID3D11ShaderResourceView> srv;
  ComPtr<ID3D11UnorderedAccessView> uav;
  if (FAILED(dev->CreateShaderResourceView(src, nullptr, &srv)) ||
      FAILED(dev->CreateUnorderedAccessView(dst, nullptr, &uav))) return false;
  D3D11_TEXTURE2D_DESC d;
  dst->GetDesc(&d);
  recording->CSSetShader(cs.Get(), nullptr, 0);
  recording->CSSetShaderResources(0, 1, srv.GetAddressOf());
  recording->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr);
  recording->Dispatch((d.Width + 7) / 8, (d.Height + 7) / 8, 1);
  using Finish = HRESULT STDMETHODCALLTYPE(ID3D11DeviceContext*, BOOL, ID3D11CommandList**);
  return SUCCEEDED(orig<Finish>(recording.Get(), vt::Context_FinishCommandList)(recording.Get(), FALSE, result));
}
} // namespace aco::fg_color

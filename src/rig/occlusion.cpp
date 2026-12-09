#include "rig/occlusion.h"

#include <d3d11_1.h>
#include <wrl/client.h>

#include <mutex>

#include "core/hook.h"
#include "core/shaders.h"
#include "core/vtidx.h"
#include "dlss/kernels.h"
#include "stereo/camera.h"

namespace aco::rig {
namespace {
using Microsoft::WRL::ComPtr;

// Keep the eight taps on the same physical disk as a ray crosses two views. Origins
// stores the signed axial distance of the upper-left full-resolution child in t103.
// The native dispatch supplies all other packed fields and the following two filters.
constexpr char kOcclusion[] = R"hlsl(
cbuffer PassParams : register(b1) { float4 passData[66]; }
cbuffer SSBCCommon : register(b5) { float4 ssbc[8]; }
Texture2D<float4> packedWorldNormal : register(t99);
Texture2D<float> fullDepth : register(t102);
Texture2D<float> signedHalfDepth : register(t103);
RWTexture2D<uint> packedResult : register(u1);

static const float2 disk[8] = {float2(0.023952, 0.057728),   float2(-0.173356, -0.071443),
                               float2(0.288354, -0.120450),  float2(-0.165733, 0.404894),
                               float2(-0.218049, -0.518518), float2(0.636882, 0.258917),
                               float2(-0.748216, 0.316748),  float2(0.350992, -0.869316)};

float3 unpackNormal(float3 rgb) {
  uint3 p = (uint3)round(rgb * 255);
  float2 b =
      clamp((float2(p.xy) + float2((p.z & 2u) ? 256.0 : 0.0, (p.z & 4u) ? 256.0 : 0.0)) / 255.0 - 1.0, -1.0, 1.0);
  float2 xy = 0.5 * float2(b.x + b.y, b.x - b.y);
  return normalize(float3(xy, (1.0 - abs(xy.x) - abs(xy.y)) * ((p.z & 1u) ? 1.0 : -1.0)));
}

// cb1 registers 12, 13, 14 are the world-to-view basis rows. Positions below
// are relative to the single optical pupil, so translation never enters.
float3 worldToView(float3 p) {
  return float3(dot(passData[12].xyz, p), dot(passData[13].xyz, p), dot(passData[14].xyz, p));
}
float3 surfacePoint(float2 uv, float depth) {
  float2 ndc = (uv - 0.5) * float2(2, -2);
  float2 xy = ndc / ssbc[7].xy;
  return depth * (xy.x * passData[12].xyz + xy.y * passData[13].xyz - passData[14].xyz);
}

float3 diskTangent(float3 n) {
  // Frisvad tangent. The equivalent southern formula avoids cancellation of 1+n.z.
  float denominator = 1.0 + n.z;
  if (n.z < 0) {
    float rr = dot(n.xy, n.xy);
    if (rr < 1e-15) return float3(-1, 0, 0);
    denominator = rr / (1.0 - n.z);
  }
  return float3(1.0 - n.x * n.x / denominator, -n.x * n.y / denominator, -n.x);
}

[numthreads(16, 16, 1)] void main(uint3 tid : SV_DispatchThreadID) {
  if (asuint(ssbc[7].w) != 0x5054414fu) return;
  uint w, h, halfW, halfH;
  fullDepth.GetDimensions(w, h);
  if (any(ssbc[3].xy != float2(w, h)) || !all(ssbc[7].xy > 0.0)) return;
  if (tid.x >= w || tid.y >= h) return;
  signedHalfDepth.GetDimensions(halfW, halfH);
  uint2 pixel = tid.xy;
  float2 invSize = 1.0 / float2(w, h);
  // Keep both integer texture reads before converting the pixel coordinate to float.
  // vkd3d-shader's SM5 emitter can otherwise feed float bit patterns to the later ld.
  int3 loadAt = int3(pixel, 0);
  float3 normal = unpackNormal(packedWorldNormal.Load(loadAt).rgb);
  float zbuf = fullDepth.Load(loadAt);
  float4 reverseZ = passData[65];
  float axial = (zbuf * reverseZ.w + reverseZ.y) / (zbuf * reverseZ.z + reverseZ.x);
  if (!(zbuf > 0 && axial > 0)) return;
  float3 site = surfacePoint((float2(pixel) + 0.5) * invSize, axial);
  float range = length(site);
  float3 ray = site / range;
  float3 tangent = diskTangent(ray);
  float3 bitangent = cross(ray, tangent);

  // Convert the native UV footprint at the optical axis to world-space radius
  // at this site's true range. The same pupil ray then has the same disk in each view.
  float t = saturate(range * ssbc[6].x + ssbc[6].y);
  float angular = min(0.1, lerp(ssbc[4].z, ssbc[4].w, t));
  float physicalRadius = range * angular * 2.0;
  float bias = lerp(ssbc[5].x, ssbc[5].y, t);
  if (!(bias > 0.0)) return;
  float fade = saturate(range * ssbc[6].z + ssbc[6].w);
  float total = 0;
  [unroll] for (uint i = 0; i < 8; i++) {
    float3 target = site + physicalRadius * (disk[i].x * tangent + disk[i].y * bitangent);
    float3 v = worldToView(target);
    if (v.z >= 0) continue;
    float2 uv = 0.5 + 0.5 * float2(1, -1) * ssbc[7].xy * v.xy / (-v.z);
    if (any(uv < 0) || any(uv >= 1)) continue;
    uint2 halfPixel = (uint2)(uv * float2(halfW, halfH));
    float hitDepth = abs(signedHalfDepth.Load(int3(halfPixel, 0)));
    if (!(hitDepth > 0)) continue;
    // DOAO stored the depth of the upper-left FULL-resolution child of this cell.
    float2 hitUV = (2.0 * float2(halfPixel) + 0.5) * invSize;
    float3 delta = surfacePoint(hitUV, hitDepth) - site;
    float len2 = dot(delta, delta);
    float inv = asfloat(0x5f37642fu - (asuint(len2) >> 1));
    float vote = saturate(dot(normal, delta) * inv / bias - bias);
    float attenuation = 1.0 - saturate(2.0 * (len2 * inv - 0.5));
    total += vote * attenuation;
  }
  float visibility = saturate(1.0 - (1.0 - fade) * 0.125 * total);
  uint ao = (uint)(sqrt(visibility) * 63.0);
  uint nativeValue = packedResult[pixel];
  packedResult[pixel] = (nativeValue & ~(63u << 22)) | ((ao & 63u) << 22);
}
)hlsl";

struct Size {
  UINT w{}, h{};
  bool operator==(const Size&) const = default;
};

bool view_size(ID3D11View* view, Size& size) {
  ComPtr<ID3D11Resource> resource;
  view->GetResource(&resource);
  ComPtr<ID3D11Texture2D> texture;
  if (FAILED(resource.As(&texture))) return false;
  D3D11_TEXTURE2D_DESC d{};
  texture->GetDesc(&d);
  if (d.SampleDesc.Count != 1 || d.MipLevels != 1 || d.ArraySize != 1) return false;
  size = {d.Width, d.Height};
  return true;
}

bool input_size(ID3D11DeviceContext* ctx, UINT reg, DXGI_FORMAT format, Size& size) {
  ComPtr<ID3D11ShaderResourceView> view;
  ctx->CSGetShaderResources(reg, 1, &view);
  if (!view) return false;
  D3D11_SHADER_RESOURCE_VIEW_DESC d{};
  view->GetDesc(&d);
  return d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D && d.Format == format && view_size(view.Get(), size);
}

bool matching_targets(ID3D11DeviceContext* ctx, UINT x, UINT y, UINT z) {
  ComPtr<ID3D11UnorderedAccessView> output;
  ctx->CSGetUnorderedAccessViews(1, 1, &output);
  if (!output) return false;
  D3D11_UNORDERED_ACCESS_VIEW_DESC d{};
  output->GetDesc(&d);
  Size full, normal, depth, half;
  if (z != 1 || d.ViewDimension != D3D11_UAV_DIMENSION_TEXTURE2D || d.Format != DXGI_FORMAT_R32_UINT ||
      !view_size(output.Get(), full) || x != (full.w + 15) / 16 || y != (full.h + 15) / 16)
    return false;
  return input_size(ctx, 99, DXGI_FORMAT_R8G8B8A8_UNORM, normal) && normal == full &&
         input_size(ctx, 102, DXGI_FORMAT_R32_FLOAT, depth) && depth == full &&
         input_size(ctx, 103, DXGI_FORMAT_R16_FLOAT, half) && full == Size{half.w * 2, half.h * 2};
}

bool optical_camera_bound(ID3D11DeviceContext* ctx) {
  ComPtr<ID3D11DeviceContext1> c1;
  if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(c1.GetAddressOf())))) return false;
  ComPtr<ID3D11Buffer> main, ssbc;
  UINT main_first{}, main_count{}, ssbc_first{}, ssbc_count{};
  c1->CSGetConstantBuffers1(1, 1, &main, &main_first, &main_count);
  c1->CSGetConstantBuffers1(5, 1, &ssbc, &ssbc_first, &ssbc_count);
  if (!main || !ssbc || main_count < 66 || ssbc_count < 8) return false;
  if (main.Get() != ssbc.Get())
    return main_first == 0 && ssbc_first == 0 && cam_owns_immediate_occlusion(ctx, main.Get(), ssbc.Get());
  // Deferred draws use two non-overlapping ranges in the command list's per-eye pool.
  D3D11_BUFFER_DESC d{};
  main->GetDesc(&d);
  const UINT registers = d.ByteWidth / 16;
  return main_first + 66 <= registers && ssbc_first + 8 <= registers &&
         (main_first + 66 <= ssbc_first || ssbc_first + 8 <= main_first);
}

ComPtr<ID3D11ComputeShader> occlusion_shader(ID3D11DeviceContext* ctx) {
  static std::mutex mutex;
  static ComPtr<ID3D11Device> owner;
  static ComPtr<ID3D11ComputeShader> shader;
  ComPtr<ID3D11Device> dev;
  ctx->GetDevice(&dev);
  std::lock_guard lock(mutex);
  if (owner.Get() != dev.Get()) {
    owner = dev;
    shader.Attach(kernels::compile(dev.Get(), kOcclusion, sizeof(kOcclusion) - 1, "rig_occlusion.hlsl"));
  }
  return shader;
}
}  // namespace

void dispatch_occlusion(ID3D11DeviceContext* ctx, ID3D11ComputeShader* native, unsigned x, unsigned y, unsigned z) {
  ComPtr<ID3D11ComputeShader> bound;
  ctx->CSGetShader(&bound, nullptr, nullptr);
  if (bound.Get() != native || shader_hash(native) != occlusion_shader_hash || !optical_camera_bound(ctx) ||
      !matching_targets(ctx, x, y, z))
    return;
  auto shader = occlusion_shader(ctx);
  if (!shader) return;
  // Use the underlying context to avoid recording another game dispatch or changing
  // ctxhooks' tracked shader. The caller excludes dynamically linked shaders.
  using Set = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11ComputeShader*, ID3D11ClassInstance* const*, UINT);
  using Dispatch = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT);
  auto set = reinterpret_cast<Set>(original(ctx, vt::Context_CSSetShader));
  auto dispatch = reinterpret_cast<Dispatch>(original(ctx, vt::Context_Dispatch));
  set(ctx, shader.Get(), nullptr, 0);
  dispatch(ctx, x, y, z);
  set(ctx, native, nullptr, 0);
}
}  // namespace aco::rig

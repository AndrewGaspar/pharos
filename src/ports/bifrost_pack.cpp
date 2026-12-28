#include "ports/bifrost_pack.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cwchar>

#include "core/hook.h"
#include "core/log.h"
#include "ports/bifrost_present.h"
#include "ports/common.h"
#include "stereo/system_cursor.h"

namespace port {
extern const size_t create_root, graphics_pso;
}
namespace bifrost {
namespace {
using Microsoft::WRL::ComPtr;
constexpr char hlsl[] = R"(
Texture2D<float4> leftEye:register(t0);
Texture2D<float4> rightEye:register(t1);
SamplerState linearClamp:register(s0);
cbuffer Display:register(b0) { uint show; uint swap; float differenceGain; float cursorRadius; float2 pointer; float white; }
struct Coord {float4 position:SV_Position; float2 uv:TEXCOORD0; nointerpolation float shift:TEXCOORD1;};
// The finished eye images include the menu controls and popups in front of
// the terrain. Measure disparity at the mouse hotspot on those same images.
float patchError(int2 p,int halfShift,uint2 size) {
 static const int2 offsets[9]={int2(0,0),int2(-2,0),int2(2,0),int2(0,-2),int2(0,2),
   int2(-5,-3),int2(5,-3),int2(-5,3),int2(5,3)};
 float err=0;
 [unroll] for(uint i=0;i<9;i++) {
   int2 v=p+offsets[i];
   float3 l=leftEye.Load(int3(clamp(v-int2(halfShift,0),0,int2(size)-1),0)).rgb;
   float3 r=rightEye.Load(int3(clamp(v+int2(halfShift,0),0,int2(size)-1),0)).rgb;
   err+=dot(abs(l-r),float3(.299,.587,.114))*(i==0?4:i<5?2:1);
 }
 return err;
}
Coord vs(uint id:SV_VertexID) {
 Coord o; o.uv=float2((id<<1)&2,id&2);o.position=float4(o.uv*float2(2,-2)+float2(-1,1),0,1);
 o.shift=0;
 if(cursorRadius>0) {
   uint2 size; leftEye.GetDimensions(size.x,size.y);
   int2 p=int2(pointer*size);
   float best=patchError(p,0,size);
   if(best>.012) {
     int limit=min(64,max(8,int(size.x*.035)));
     [loop] for(int d=-limit;d<=limit;d++) {
       float e=patchError(p,d,size)+.001*abs(d);
       if(e<best) {best=e;o.shift=d;}
     }
   }
 }
 return o;
}
float4 ps(Coord v):SV_Target{
 if (show == 3) {
   float3 l=leftEye.SampleLevel(linearClamp,v.uv,0).rgb;
   float3 r=rightEye.SampleLevel(linearClamp,v.uv,0).rgb;
   return float4(saturate(abs(l-r)*differenceGain),1);
 }
 float2 uv=show ? v.uv : float2(frac(v.uv.x*2),v.uv.y);
 bool left=show ? show==1 : (v.uv.x<.5) != (swap!=0);
 float4 color=left ? leftEye.SampleLevel(linearClamp,uv,0) : rightEye.SampleLevel(linearClamp,uv,0);
 if(cursorRadius>0) {
   uint2 size; leftEye.GetDimensions(size.x,size.y);
   float d=length((uv-pointer)*size-float2(left?-v.shift:v.shift,0));
   float edge=(1-smoothstep(cursorRadius+1,cursorRadius+2.5,d))*smoothstep(cursorRadius-3.5,cursorRadius-2,d);
   float ring=(1-smoothstep(cursorRadius-.5,cursorRadius+.5,d))*smoothstep(cursorRadius-2.2,cursorRadius-1.2,d);
   color.rgb=lerp(color.rgb,0,.92*max(edge,1-smoothstep(2.4,3.4,d)));
   color.rgb=lerp(color.rgb,white,max(ring,1-smoothstep(1.2,2.2,d)));
 }
 return color;
}
)";
ComPtr<ID3DBlob> compile(const char* fn, const char* target) {
  static const auto dll = LoadLibraryW(L"d3dcompiler_47.dll");
  static const auto build = reinterpret_cast<decltype(&D3DCompile)>(dll ? GetProcAddress(dll, "D3DCompile") : nullptr);
  ComPtr<ID3DBlob> blob, errors;
  if (!build || FAILED(build(hlsl, sizeof(hlsl) - 1, "bifrost_stereo", nullptr, nullptr, fn, target,
                             D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &errors))) {
    ACO_LOG("Bifrost: stereo shader %s: %s", fn,
            errors ? static_cast<const char*>(errors->GetBufferPointer()) : "compiler unavailable");
    return {};
  }
  return blob;
}
}  // namespace
bool EyePack::open(ID3D12Device* dev, DXGI_FORMAT format) {
  if (pso && target_format == format) return true;
  if (!root) {
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = {1, &range};
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = {0, 0, 7};
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    sampler.MaxAnisotropy = 1;
    D3D12_ROOT_SIGNATURE_DESC signature{2, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    static auto encode = reinterpret_cast<decltype(&D3D12SerializeRootSignature)>(
        GetProcAddress(port::system_library(L"d3d12.dll"), "D3D12SerializeRootSignature"));
    ComPtr<ID3DBlob> code;
    if (!encode || FAILED(encode(&signature, D3D_ROOT_SIGNATURE_VERSION_1_0, &code, nullptr))) return false;
    auto make =
        aco::orig<HRESULT WINAPI(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**)>(dev, port::create_root);
    if (FAILED(make(dev, 0, code->GetBufferPointer(), code->GetBufferSize(), IID_PPV_ARGS(&root)))) return false;
  }
  static const auto vs = compile("vs", "vs_5_0"), ps = compile("ps", "ps_5_0");
  if (!vs || !ps) return false;
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
  desc.pRootSignature = root.Get();
  desc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
  desc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
  desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  desc.RasterizerState.DepthClipEnable = TRUE;
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = format;
  desc.SampleDesc.Count = 1;
  desc.SampleMask = ~0u;
  auto make = aco::orig<HRESULT WINAPI(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**)>(
      dev, port::graphics_pso);
  if (FAILED(make(dev, &desc, IID_PPV_ARGS(pso.ReleaseAndGetAddressOf())))) return false;
  target_format = format;
  return true;
}
EyePack::Display EyePack::display(IDXGISwapChain* chain, UINT height, bool hdr10) {
  auto now = GetTickCount64();
  if (now >= next_settings) {
    auto mode = option_text(L"stereo", L"show", L"sbs");
    show = mode == L"left" ? 1u : mode == L"right" ? 2u : mode == L"diff" ? 3u : 0u;
    swap = option(L"stereo", L"swap", 0) != 0;
    depth_cursor = option_text(L"stereo", L"cursor", L"depth") == L"depth";
    auto gain = option_text(L"stereo", L"diff_gain", L"16");
    wchar_t* end{};
    float value = std::wcstof(gain.c_str(), &end);
    difference_gain = end != gain.c_str() && !*end && std::isfinite(value) && value >= 0 ? value : 16;
    next_settings = now + 1000;
  }
  Display display{show, swap, difference_gain, 0, 0, 0, hdr10 ? .58f : 1.f};  // PQ .58: 200 nits
  DXGI_SWAP_CHAIN_DESC window{};
  RECT client{};
  POINT p{};
  if (depth_cursor && show != 3 && SUCCEEDED(chain->GetDesc(&window)) && GetCursorPos(&p) &&
      ScreenToClient(window.OutputWindow, &p) && GetClientRect(window.OutputWindow, &client) && PtInRect(&client, p) &&
      aco::stereo_system_cursor(window.OutputWindow)) {
    display.x = (p.x + .5f) / client.right;
    display.y = (p.y + .5f) / client.bottom;
    display.radius = std::max(8.f, height * .016f);
  } else {
    aco::stereo_system_cursor(nullptr);
  }
  return display;
}
void EyePack::draw(ID3D12GraphicsCommandList* cl, ID3D12DescriptorHeap* heap, D3D12_GPU_DESCRIPTOR_HANDLE eyes,
                   D3D12_CPU_DESCRIPTOR_HANDLE target, UINT width, UINT height, const Display& display) const {
  cl->SetPipelineState(pso.Get());
  cl->SetGraphicsRootSignature(root.Get());
  cl->SetDescriptorHeaps(1, &heap);
  cl->SetGraphicsRootDescriptorTable(0, eyes);
  cl->SetGraphicsRoot32BitConstants(1, 7, &display, 0);
  cl->OMSetRenderTargets(1, &target, FALSE, nullptr);
  D3D12_VIEWPORT vp{0, 0, float(width), float(height), 0, 1};
  D3D12_RECT rect{0, 0, LONG(width), LONG(height)};
  cl->RSSetViewports(1, &vp);
  cl->RSSetScissorRects(1, &rect);
  cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  cl->DrawInstanced(3, 1, 0, 0);
}
}  // namespace bifrost

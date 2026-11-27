#pragma once

namespace aco::rig::local_lights {
// Native DXBC db32bfef/c22a912e/07920689 use positive-forward eye-space spheres
// and cone axes in b8, XY slopes in b5/b7, and logarithmic eye Z. The deferred PS
// stores world positions in t67. A mismatch selects an unchanged native input set.
constexpr char project_lights[] = R"hlsl(
cbuffer Transform : register(b0) {
  float4 gameRight, gameUp, gameForward; // world-space axis and corresponding camera origin component in .w
  float4 opticalRows[3];                // gameplay eye to optical eye, including origin change
  float4 slopeScale;                    // x/y = ordinary projection scale / optical scale
  uint4 dispatchX;                      // native groups X: slices, coarse, compact, fine
  uint4 limits;                         // max slab, coarse, high-table and packed mask/index packet counts
  uint2 fineYZ;
  uint worldWords;
}
cbuffer NativeShape : register(b5) { uint4 shape[4]; }
cbuffer NativeCoarsePartition : register(b6) { uint4 coarse[2]; }
cbuffer NativeFinePartition : register(b7) { uint4 fine[2]; }
cbuffer NativeLights : register(b8) { uint4 light[4096]; }
Buffer<uint> worldLights : register(t0);
RWBuffer<uint4> outShape : register(u0);
RWBuffer<uint4> outCoarse : register(u1);
RWBuffer<uint4> outFine : register(u2);
RWBuffer<uint4> outLights : register(u3);
groupshared uint matched, eligible, broken;

float3 project(float3 xyz,float homogeneous) {
  float4 value=float4(xyz,homogeneous);
  return float3(dot(opticalRows[0],value),dot(opticalRows[1],value),dot(opticalRows[2],value));
}
bool finite3(float3 v) {return all((asuint(v)&0x7f800000u)!=0x7f800000u);}
bool finite4(float4 v) {return all((asuint(v)&0x7f800000u)!=0x7f800000u);}
bool nativeShape() {
  uint4 dims=shape[2]; uint n=shape[3].x, packets=shape[3].y;
  if (dims.x==0 || dims.x>128 || dims.y==0 || dims.y>128 || dims.w==0 || dims.w>128 ||
      dims.z!=dims.x*dims.y || n==0 || n>1024 || packets!=(n+31)/32) return false;
  uint high=dims.z*dims.w, coarseCount=high*packets, slab=dims.w*packets;
  if (slab>limits.x || coarseCount>limits.y || high>limits.z || coarseCount>limits.w) return false;
  if (any(dispatchX!=uint4((slab+127)/128,(coarseCount+127)/128,(high+127)/128,dims.x)) ||
      any(fineYZ!=uint2(dims.y,(dims.w+1)/2))) return false;
  float3 lo=asfloat(shape[0].xyz),hi=asfloat(shape[1].xyz);
  return finite3(lo) && finite3(hi) && all(lo.xy<0) && all(hi.xy>0) && lo.z<hi.z &&
         finite4(asfloat(coarse[0])) && finite4(asfloat(fine[0])) &&
         all(asfloat(coarse[0].xy)!=0) && all(asfloat(fine[0].xy)!=0);
}
[numthreads(64,1,1)] void main(uint id:SV_GroupIndex) {
  if (id==0) { matched=0;eligible=0;broken=nativeShape()?0:1; }
  GroupMemoryBarrierWithGroupSync();
  const uint n=min(shape[3].x,1024u);
  const uint words=worldWords;
  uint localMatches=0,localEligible=0,localBroken=0;
  for(uint i=id;i<n;i+=64) {
    float4 e=asfloat(light[i]);
    if(!finite4(e)) localBroken=1;
    if(e.w<0) {
      float3 axis=asfloat(light[1024+2*i].xyz);
      float len2=dot(axis,axis);
      if(!(len2>.01 && len2<4)) localBroken=1;
    }
    if(e.w>0) {
      ++localEligible;
      if(2*i+1>=words) continue;
      uint src=worldLights[2*i+1];
      if(src>=2*n && words>=6 && src<=words-6) {
        float3 world=asfloat(uint3(worldLights[src],worldLights[src+1],worldLights[src+2]));
        float3 rel=world-float3(gameRight.w,gameUp.w,gameForward.w);
        float3 error=float3(dot(rel,gameRight.xyz),dot(rel,gameUp.xyz),dot(rel,gameForward.xyz))-e.xyz;
        localMatches+=(dot(error,error)<0.0025);
      }
    }
  }
  InterlockedAdd(matched,localMatches);InterlockedAdd(eligible,localEligible);InterlockedOr(broken,localBroken);
  GroupMemoryBarrierWithGroupSync();
  bool ok=broken==0 && matched>0 && 2*matched>=eligible;
  if(id<4){
    uint4 s=shape[id]; if(ok && id<2) s.xy=asuint(asfloat(s.xy)*slopeScale.xy);
    outShape[id]=s;
  }
  if(id<2) {
    uint4 a=coarse[id],b=fine[id];
    if(ok && id==0) { a=asuint(asfloat(a)*slopeScale.xyxy); b=asuint(asfloat(b)*slopeScale.xyxy); }
    outCoarse[id]=a;outFine[id]=b;
  }
  // Preserve the entire native allocation, including unreferenced lanes and padding.
  for(uint k=id;k<4096;k+=64) {
    uint4 data=light[k];
    if(ok && k<n) {
      data.xyz=asuint(project(asfloat(data.xyz),1));
    } else if(ok && k>=1024 && k<1024+2*n && (k&1)==0) {
      uint sourceId=(k-1024)/2;
      if(asfloat(light[sourceId].w)<0) data.xyz=asuint(project(asfloat(data.xyz),0));
    }
    outLights[k]=data;
  }
}
)hlsl";
}

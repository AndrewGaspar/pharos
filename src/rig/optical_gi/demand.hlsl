cbuffer Frame:register(b8){uint4 frame[149];}
cbuffer Camera:register(b9){float4 camera[61];}
cbuffer Exposure:register(b10){
    uint lens,lenses;uint2 spare;
    float4 stockEye,stockForward,opticalEye,opticalForward,sharedEye;
}
Texture2D<float> deviceDepth:register(t116);
Texture2D<float4> material:register(t117);
Texture3D<float4> nativeAtlas:register(t118); // actual dimensions only
RWByteAddressBuffer output:register(u6);
static const uint banks=8, slots=32768, lensStride=672,tableStart=256+32*lensStride;
groupshared uint localToken[256],localWeight[256],accepted[8],bad,localClass[6];
groupshared int3 anchor[8];
groupshared float4 center[8],halfBox[8],stepBias[8],phase[8],guard[8],stockCenter[8];
uint hashKey(uint x){x^=x>>16;x*=0x7feb352du;x^=x>>15;x*=0x846ca68bu;return x^(x>>16);}
void error(uint bit){uint old;output.InterlockedOr(0,bit,old);}
uint tokenFor(int3 w,uint level){
    int3 d=w-anchor[level]+int3(2048,2048,128);
    if(any(d<0)||any(d>=int3(4096,4096,256)))return 0;
    return 1u+(uint(d.x)|(uint(d.y)<<12)|(uint(d.z)<<24));
}
void globalVote(uint token,uint level,uint w){
    uint base=hashKey(token),old;
    [loop]for(uint j=0;j<128;j++){
        uint addr=tableStart+8*(slots*level+((base+j)&(slots-1)));
        output.InterlockedCompareExchange(addr,0,token,old);
        if(!old||old==token){output.InterlockedAdd(addr+4,w,old);return;}
    }
    error(4);
}
void vote(uint token,uint level,uint weight){
    if(!token){error(2);return;}
    uint base=hashKey(token),old;
    [unroll]for(uint j=0;j<4;j++){
        uint idx=32*level+((base+j)&31);
        InterlockedCompareExchange(localToken[idx],0,token,old);
        if(!old||old==token){InterlockedAdd(localWeight[idx],weight,old);return;}
    }
    globalVote(token,level,weight);
}
bool levelParams(uint i,float3 atlasDim){
    const float3 scale=asfloat(frame[102+i].xyz),bias=asfloat(frame[110+i].xyz),roll=asfloat(frame[94+i].xyz);
    const float3 offset=asfloat(frame[118+i].xyz)*atlasDim,packing=asfloat(frame[144].xyz)*atlasDim;
    const float normal=asfloat(frame[126+i].x);
    if(any(!isfinite(scale))||any(scale<=0)||any(!isfinite(bias))||any(!isfinite(roll))||any(!isfinite(offset))||
       any(abs(offset-round(offset))>.0001)||any(abs(packing-64)>.0001)||!isfinite(normal))return false;
    const float3 size=1/scale,voxel=size/round(packing),lo=-bias/scale,sc=(.5-bias)/scale;
    if(any(!isfinite(voxel))||any(voxel<=.125)||any(voxel>64)||any(abs(normal)>1.49*voxel))return false;
    const float3 lattice=frac(.5-round(packing)*(bias+roll)-round(offset))*voxel;
    const float3 delta=sc+.5*voxel-stockEye.xyz;
    const float dist=dot(delta,stockForward.xyz);
    const float3 transverse=delta-dist*stockForward.xyz;
    // The fit is forward-directed before its separate vertical limit and grid snap.
    // Reject stock cameras incompatible with the current, actually bound descriptor.
    if(!isfinite(dist)||dist< -max(voxel.x,voxel.y)||length(transverse.xy)>4*max(voxel.x,voxel.y)
       ||abs(transverse.z)>20*voxel.z)return false;
    const float3 requested=opticalEye.xyz+dist*opticalForward.xyz;
    const float3 fitted=lo+floor((requested-.5*size-lo)/voxel)*voxel+.5*size;
    const float3 anch=floor((sharedEye.xyz-lattice)/(6*voxel));
    if(any(!isfinite(fitted))||any(!isfinite(anch))||any(abs(anch)>1000000))return false;
    center[i]=float4(fitted,0);halfBox[i]=float4(.5*size,0);
    stepBias[i]=float4(voxel,normal);phase[i]=float4(lattice,0);
    // Same camera uses its native placement verbatim; new optics use the R33
    // independent displacement envelope. Only the five observed levels qualified.
    const bool matched=distance(stockEye.xyz,opticalEye.xyz)<.002&&dot(stockForward.xyz,opticalForward.xyz)>.9999995&&
        abs(stockEye.w-opticalEye.w)<.0001&&abs(stockForward.w-opticalForward.w)<.0001;
    if(matched)center[i]=float4(sc,0);
    const float factor=i==0?4:(i==1?6:(i==4?8:7));
    guard[i]=float4((matched?0:factor)*voxel,0);
    stockCenter[i]=float4(sc,0);anchor[i]=(int3)anch;return true;
}
bool collectWorld(uint2 pix,out float3 world,out uint status){
    world=0;float d=deviceDepth.Load(int3(pix,0));status=3;
    if(d==0){status=1;return false;}
    if(!isfinite(d)||d<0||d>1||uint(material.Load(int3(pix,0)).a*255)==3)return false;
    float2 uv=(float2(pix)+.5)*camera[42].xy;
    float4 clip=float4(uv*float2(2,-2)+float2(-1,1),d,1);
    float w=dot(clip,camera[60]);if(w<=0||!isfinite(w))return false;
    float4 view=float4(float3(dot(clip,camera[57]),dot(clip,camera[58]),dot(clip,camera[59]))/w,1);
    world=float3(dot(view,camera[4]),dot(view,camera[5]),dot(view,camera[6]));return all(isfinite(world));
}
bool outside(float3 delta,float3 halfExtent,float3 margin){return any(abs(delta)-margin>halfExtent);}
int levelFor(float3 world,uint last,out uint status){
    for(uint i=0;i<last;i++){
        float3 margin=2*abs(stepBias[i].w)+.001+.000001*(abs(world)+abs(stockCenter[i].xyz)+2*halfBox[i].xyz);
        if(!outside(world-stockCenter[i].xyz,halfBox[i].xyz,margin)){status=2;return -1;}
    }
    status=4;
    for(uint i=0;i<last;i++){
        float3 margin=guard[i].xyz+2*abs(stepBias[i].w)+.001+.000001*(abs(world)+abs(center[i].xyz)+2*halfBox[i].xyz);
        float3 delta=world-center[i].xyz;
        if(all(abs(delta)+margin<halfBox[i].xyz)){status=0;return int(i);}
        if(!outside(delta,halfBox[i].xyz,margin))return -1;
    }
    status=5;return -1;
}
[numthreads(8,8,1)]
void main(uint3 coord:SV_DispatchThreadID,uint3 gid:SV_GroupID,uint lane:SV_GroupIndex){
    const uint last=frame[148].x;
    if(lane==0)bad=0;
    if(lane<8)accepted[lane]=0;
    if(lane<6)localClass[lane]=0;
    for(uint j=lane;j<256;j+=64){localToken[j]=0;localWeight[j]=0;}
    GroupMemoryBarrierWithGroupSync();
    uint2 dim,mdim;uint3 ad;
    deviceDepth.GetDimensions(dim.x,dim.y);material.GetDimensions(mdim.x,mdim.y);nativeAtlas.GetDimensions(ad.x,ad.y,ad.z);
    if(lane==0){
        float3 seenEye=float3(camera[4].w,camera[5].w,camera[6].w);
        float3 seenForward=-float3(camera[4].z,camera[5].z,camera[6].z);
        bool ok=last==5&&frame[148].y==0&&asfloat(frame[91].x)>0&&lens<lenses&&lenses<=32&&
            all(dim==mdim)&&all(dim>0)&&all(abs(camera[42].xy*dim-1)<.0001)&&
            ad.x==64&&ad.y==64&&ad.z==330&&distance(seenEye,opticalEye.xyz)<.025&&
            dot(seenForward,opticalForward.xyz)>.99995&&
            abs(camera[57].x*opticalEye.w-1)<.0002&&abs(camera[58].y*opticalForward.w-1)<.0002;
        if(!ok){InterlockedOr(bad,1);}
    }
    if(lane<last&&lane<5&&!levelParams(lane,float3(ad)))InterlockedOr(bad,2);
    GroupMemoryBarrierWithGroupSync();
    const uint header=256+lens*lensStride;
    if(!any(gid.xy)){
        if(lane==0&&lens<32){output.Store(header,0x47333931);uint prev;output.InterlockedAdd(header+4,1,prev);
            output.Store(header+8,bad);output.Store4(header+16,uint4(0,last,0,0));}
        if(lane<last&&lane<5&&!bad&&lens<32){uint at=header+32+lane*80;
            output.Store4(at,asuint(center[lane]));output.Store4(at+16,asuint(halfBox[lane]));
            output.Store4(at+32,asuint(stepBias[lane]));output.Store4(at+48,asuint(phase[lane]));output.Store4(at+64,asuint(guard[lane]));}
    }
    if(bad){if(!lane)error(16*bad);return;}
    for(uint y=coord.y;y<dim.y;y+=144)for(uint x=coord.x;x<dim.x;x+=256){
        float3 world;uint status;int selected=-1;
        if(collectWorld(uint2(x,y),world,status))selected=levelFor(world,last,status);
        InterlockedAdd(localClass[status],1);
        if(selected>=0){
            uint lev=uint(selected);InterlockedAdd(accepted[lev],1);
            float3 size=stepBias[lev].xyz,origin=phase[lev].xyz;
            float3 location=(world-origin)/(6*size),reach=2*abs(stepBias[lev].w)/(6*size);
            if(any(!isfinite(location))||any(abs(location)>1000000)){error(2);continue;}
            int3 low=(int3)floor(location-reach),hi=(int3)floor(location+reach),diff=hi-low;
            if(any(diff<0)||any(diff>1)){error(8);continue;}
            uint weight=8u>>(diff.x+diff.y+diff.z);
            for(int iz=0;iz<=diff.z;iz++)for(int iy=0;iy<=diff.y;iy++)for(int ix=0;ix<=diff.x;ix++)
                vote(tokenFor(low+int3(ix,iy,iz),lev),lev,weight);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    for(uint j=lane;j<256;j+=64)if(localToken[j])globalVote(localToken[j],j/32,localWeight[j]);
    if(lane<last){uint prior;output.InterlockedAdd(32+4*lane,accepted[lane],prior);}
    if(lane<6){uint prior;output.InterlockedAdd(80+4*lane,localClass[lane],prior);}
}

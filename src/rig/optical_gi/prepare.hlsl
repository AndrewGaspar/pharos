// One group resolves physical lattice, fitted optical boxes and guarded private dispatch
// arguments from this actual execution of the native high-resolution GI update.
cbuffer Frame : register(b0) {uint4 frame[149];}
cbuffer Common : register(b5) {uint4 native[41];}
cbuffer Hints : register(b7) {uint4 inputRows[430];}
cbuffer Request : register(b8) {uint4 request[2];}
cbuffer Recording : register(b9) {uint2 serial;}
RWByteAddressBuffer parameters : register(u0);
RWBuffer<uint> tileLists : register(u1);
RWByteAddressBuffer args : register(u2);
RWByteAddressBuffer evidence : register(u3);
RWByteAddressBuffer resolved : register(u4);

groupshared uint refused;
groupshared float4 stepBias[5],phase[5],lower[5],upper[5],guard[5];
bool camera(float4 eye,float4 forward) {
    return all(isfinite(eye))&&all(isfinite(forward))&&all(abs(eye.xyz)<1.e7)&&
        abs(dot(forward.xyz,forward.xyz)-1)<.002&&eye.w>.01&&eye.w<100&&forward.w>.01&&forward.w<100;
}
bool fit(uint level,float4 eye,float4 forward,float4 opt,float4 dir) {
    float3 scale=asfloat(frame[102+level].xyz),bias=asfloat(frame[110+level].xyz),roll=asfloat(frame[94+level].xyz);
    const float3 ad=float3(64,64,330);
    float3 offset=asfloat(frame[118+level].xyz)*ad;
    float3 packing=asfloat(frame[144].xyz)*ad;
    float nb=asfloat(frame[126+level].x);
    if(!all(isfinite(scale))||any(scale<=0)||!all(isfinite(bias))||!all(isfinite(roll))||
       !all(isfinite(offset))||any(abs(offset-round(offset))>.0001)||
       !all(isfinite(packing))||any(abs(packing-64)>.0001)||!isfinite(nb))return false;
    float3 size=1/scale,step=size/round(packing),lo=-bias/scale,sc=(.5-bias)/scale;
    if(!all(isfinite(step))||any(step<=.125)||any(step>64)||any(abs(nb)>1.49*step))return false;
    float3 lattice=frac(.5-round(packing)*(bias+roll)-round(offset))*step;
    float3 writerStep=asfloat(native[8+level].xyz),world=asfloat(native[level].xyz);
    if(!all(isfinite(world))||!all(isfinite(writerStep))||any(abs(writerStep-step)>.0001*step))return false;
    float3 diff=abs(lattice-(world-step*floor(world/step)));
    if(any(min(diff,abs(step-diff))>.0001*step))return false;
    float3 delta=sc+.5*step-eye.xyz;
    float dist=dot(delta,forward.xyz);
    float3 transverse=delta-dist*forward.xyz;
    if(!isfinite(dist)||dist< -max(step.x,step.y)||length(transverse.xy)>4*max(step.x,step.y)||abs(transverse.z)>20*step.z)return false;
    bool matched=distance(eye.xyz,opt.xyz)<.002&&dot(forward.xyz,dir.xyz)>.9999995&&abs(eye.w-opt.w)<.0001&&abs(forward.w-dir.w)<.0001;
    float3 requested=opt.xyz+dist*dir.xyz;
    float3 centre=matched?sc:lo+floor((requested-.5*size-lo)/step)*step+.5*size;
    if(!all(isfinite(centre)))return false;
    stepBias[level]=float4(step,nb);phase[level]=float4(lattice,0);
    lower[level]=float4(centre-.5*size,0);upper[level]=float4(centre+.5*size,0);
    float margin=level==0?4:(level==1?6:(level==4?8:7));
    guard[level]=float4((matched?0:margin)*step,0);
    return true;
}
[numthreads(64,1,1)]
void main(uint lane:SV_GroupIndex) {
    uint4 head=inputRows[0];uint n=head.x;
    if(!lane){
        refused=0;evidence.Store(0,0);resolved.Store4(0,0);
        args.Store3(0,0); // conditional source/support clear
        args.Store3(16,0); // conditional stencil verification
    }
    if(lane<32)args.Store3(32+16*lane,0); // one private native command per bank
    AllMemoryBarrierWithGroupSync();
    float4 eye=asfloat(inputRows[426]),forward=asfloat(inputRows[427]);
    float4 opt=asfloat(inputRows[428]),dir=asfloat(inputRows[429]);
    if(!n||n>256||head.y!=511||head.z!=0||head.w!=5||any(inputRows[425]!=uint4(16,8,1280,0x47494c32))||
       request[1].w!=1||any(serial!=request[1].xy)||!any(serial)||
       any(frame[148].xy!=uint2(5,0))||native[40].x!=64||!isfinite(asfloat(frame[91].x))||asfloat(frame[91].x)<=0||
       frame[93].w>=31||!camera(eye,forward)||!camera(opt,dir))return;
    if(!lane&&(!all(isfinite(asfloat(frame[11])))||!all(isfinite(asfloat(frame[12])))||
       !all(isfinite(asfloat(frame[91])))||!all(isfinite(asfloat(frame[92])))||
       !all(isfinite(asfloat(frame[145])))||!all(isfinite(asfloat(frame[146])))||!all(isfinite(asfloat(frame[147])))))InterlockedOr(refused,1);
    if(lane<5){
        if(!fit(lane,eye,forward,opt,dir))InterlockedOr(refused,2);
    }
    GroupMemoryBarrierWithGroupSync();
    if(refused)return;
    if(!lane){
        resolved.Store4(0,head);
        resolved.Store4(425*16,inputRows[425]);
        uint idx[9]={11,12,91,92,93,145,146,147,148};
        [unroll] for(uint k=0;k<9;k++)resolved.Store4((431+k)*16,frame[idx[k]]);
        args.Store3(0,uint3(2,2,(10*n+3)/4));
        args.Store3(16,uint3(2,2,2*n));
    }
    if(lane<5){
        resolved.Store4(16*(1+lane),asuint(stepBias[lane]));resolved.Store4(16*(9+lane),asuint(phase[lane]));
        resolved.Store4(16*(17+lane),asuint(lower[lane]));resolved.Store4(16*(25+lane),asuint(upper[lane]));resolved.Store4(16*(33+lane),asuint(guard[lane]));
    }
    for(uint h=lane;h<128;h+=64)resolved.Store4((297+h)*16,inputRows[297+h]);
    for(uint page=lane;page<n;page+=64){
        uint bank=page/8,slot=page%8,base=bank*768;
        uint4 key=inputRows[41+page];uint level=key.w;
        // The immutable input has already validated every hash entry and key.
        if(level>=5)continue;
        float3 origin=phase[level].xyz+stepBias[level].xyz*(asint(key.xyz)*6-1);
        resolved.Store4((41+page)*16,key);
        parameters.Store4(base+16*slot,asuint(float4(origin,0)));
        parameters.Store4(base+16*(8+slot),asuint(float4(stepBias[level].xyz,0)));
        parameters.Store4(base+16*(16+slot),0);
        parameters.Store4(base+16*(32+slot),uint4(8*(page>>7),0,10*(page&127)+1,0));
        if(!slot){
            args.Store3(32+16*bank,uint3(1,1,8*min(8,n-page)));
            parameters.Store4(base+40*16,uint4(8,64,0,0));
        }
        [unroll]for(uint k=0;k<8;k++)tileLists[page*8+k]=(k&1)|(((k>>1)&1)<<8)|(((k>>2)&1)<<16)|(slot<<24);
    }
}

// One validity bit certifies all eight loaded native trilinear neighbours.
cbuffer Frame:register(b0){uint4 frame[149];}
cbuffer Lookup:register(b7){uint4 rows[426];}
Texture3D<uint> indirection:register(t90);Buffer<uint> sparse:register(t93);
struct Cell{uint words[34];};StructuredBuffer<Cell> cells:register(t95);
Texture3D<float4> red:register(t110);Texture3D<float4> green:register(t111);
Texture3D<float4> blue:register(t112);Texture3D<float4> visibility:register(t113);
Texture3D<uint> support:register(t114);
RWTexture3D<uint> valid:register(u0);RWByteAddressBuffer verified:register(u1);
bool cellFor(float3 world) {
    uint3 dims;indirection.GetDimensions(dims.x,dims.y,dims.z);uint sc;sparse.GetDimensions(sc);
    uint nc,stride;cells.GetDimensions(nc,stride);
    if(!all(dims)||stride!=136||frame[93].w>=31||asfloat(frame[91].x)==0)return false;
    uint3 ip=asuint((int3)floor(floor(2*world+.001)*.5))+frame[93].xyz;
    uint3 outer=ip>>frame[93].w;if(any(outer>=dims))return false;
    uint v=indirection.Load(int4(outer,0));
    if(v&0x80000000){
        uint p=v&0x7fffffffu;if(sc<4||p>sc-4)return false;
        uint shift=sparse[p+3];if(shift>=31)return false;
        uint3 off=uint3(sparse[p],sparse[p+1],sparse[p+2]);
        // Keep both cell levels explicit; the native b0 grid has its own level count.
        uint3 local=ip-(outer<<frame[93].w);
        uint3 inner=local/(1u<<shift);
        if(any(off>=dims)||any(inner>=dims-off))return false;
        v=indirection.Load(int4(off+inner,0));
    }
    if(v==0 || (v&0x80000000) || (v&1023)>=nc)return false;
    Cell c=cells[v&1023];
    return c.words[10]>0 && c.words[11]<31 && c.words[7]>0 && c.words[8]>0 && c.words[9]>0;
}
bool live(int3 v,uint page,int3 base,float3 origin,float3 step) {
    int4 at=int4(base+v,0);
    uint samples=support.Load(at);
    if(samples<1||samples>16||!cellFor(origin+step*v))return false;
    float4 a=red.Load(at),b=green.Load(at),c=blue.Load(at),d=visibility.Load(at);
    return all(isfinite(a))&&all(isfinite(b))&&all(isfinite(c))&&all(isfinite(d))&&
           all(abs(a)<=59000)&&all(abs(b)<=59000)&&all(abs(c)<=59000)&&all(abs(d)<=59000);
}
[numthreads(4,4,4)]void main(uint3 id:SV_DispatchThreadID){
    uint page=id.z/8;int3 v=int3(id.xy,id.z%8);
    if(page>=rows[0].x||any(v<1)||any(v>6))return;
    int4 key=asint(rows[41+page]);uint level=key.w;
    if(level>=5)return;
    int3 base=int3(8*(page>>7),0,10*(page&127)+1);
    float3 step=asfloat(rows[1+level].xyz),origin=asfloat(rows[9+level].xyz)+step*(key.xyz*6-1);
    [loop]for(uint k=0;k<8;k++)
        if(!live(v+int3(k&1,(k>>1)&1,(k>>2)&1),page,base,origin,step))return;
    valid[base+v]=1;
    // The consumer validates every actual stencil. Its session gate needs a binary receipt.
    uint old;verified.InterlockedOr(0,1,old);
}

RWTexture3D<uint> support : register(u0);
RWTexture3D<uint> valid : register(u1);
cbuffer Lookup : register(b7) {uint4 header;}
[numthreads(4,4,4)]
void main(uint3 v:SV_DispatchThreadID) {
    uint page=v.z/10;if(page>=header.x)return;
    uint3 at=uint3(v.x+8*(page>>7),v.y,10*(page&127)+v.z%10);
    support[at]=0xffffffff;valid[at]=0;
}

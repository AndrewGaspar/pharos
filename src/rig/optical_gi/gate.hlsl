// GPU queue order associates status and page writes with this exact captured view.
RWByteAddressBuffer verdict : register(u0);
RWByteAddressBuffer stamp : register(u1);
[numthreads(1,1,1)] void main() {
    uint4 exposure = stamp.Load4(16);  // generation lo/hi and simulation tick lo/hi
    uint4 source = stamp.Load4(32);   // owner-chosen frame serial lo/hi, lens, enabled
    uint2 written = stamp.Load2(0);  // serial embedded into actual native writer recording
    uint cells = stamp.Load(8);
    bool ok = source.w==1 && any(exposure.xy!=0) && any(written!=0) && all(source.xy==written) && cells>0 && cells<=8*6*6*6;
    verdict.Store4(0, ok?uint4(1,exposure.zw,source.z):uint4(0,0,0,0));
}

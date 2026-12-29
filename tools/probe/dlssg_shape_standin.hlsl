// In place of DLSS-G where there is none: moves the present picture back along the given motion. It takes sizes and scales as NVIDIA's guide describes
// them, so it shows whether the test's own motion is right, and whether the measuring notices a wrong scale.
Texture2D<float4> picture : register(t0);
Texture2D<float2> motion : register(t1);
RWTexture2D<float4> result : register(u0);
SamplerState smooth_ : register(s0);
cbuffer Constants : register(b0) { uint2 size, base; float2 scale; float part; uint copies; }  // scale: from the motion's units to widths and heights; part: 0 is the last picture, 1 this one
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  float w, h;
  picture.GetDimensions(w, h);
  const float2 uv = (id.xy + .5) / size;
  float2 at = uv;
  if (!copies)
    for (int i = 0; i < 4; ++i) at = uv - (1 - part) * motion.SampleLevel(smooth_, at, 0) * scale;
  result[base + id.xy] = picture.SampleLevel(smooth_, (base + clamp(at * size, .5, size - .5)) / float2(w, h), 0);
}

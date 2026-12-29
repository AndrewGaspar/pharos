// The scene of dlssg_shape_test.cpp: a wall, a floor, three rows of boards and a disc that moves by itself, traced for each pixel. So the picture, its
// motion and its depth can be made at any size and for any moment, also for the one that a generated picture should show.
// The world: x right, y up, the camera looks along -z. t is the depth in front of the camera.
struct Camera { float3 at; float time; float3 right; float focal; float3 forward; float tall; };
cbuffer Constants : register(b0) {
  uint2 size, base;   // of the picture, and where it begins in the texture
  Camera now, before; // focal and tall: clip.xy = view.xy * these
  float near, shift;  // shift: the picture shows what lies this far to the right, in widths
  uint samples, still;  // still: no motion is told, for a run that has to go wrong
};
RWTexture2D<float4> picture : register(u0);
RWTexture2D<float2> motion : register(u1);
RWTexture2D<float> depth : register(u2);
static const float3 disc_speed = float3(-.05, .01, 0);

float hash(float2 p) { return frac(sin(dot(p, float2(127.1, 311.7))) * 43758.5453); }
float noise(float2 p) {
  const float2 i = floor(p), f = p - i, u = f * f * (3 - 2 * f);
  return lerp(lerp(hash(i), hash(i + float2(1, 0)), u.x), lerp(hash(i + float2(0, 1)), hash(i + 1), u.x), u.y);
}
float3 paint(float2 p, float cell, float3 tint) { return tint * (.25 + .5 * noise(p / cell) + .25 * noise(p / cell * 3.7 + 9)); }
float3 ray(Camera c, float2 uv) {
  const float2 ndc = (uv * 2 - 1) * float2(1, -1);
  return c.forward + c.right * (ndc.x / c.focal) + float3(0, 1, 0) * (ndc.y / c.tall);
}
float3 disc(float time) { return float3(3.2, .5, -7.5) + disc_speed * time; }
// What the ray meets first.
float trace(Camera c, float3 d, out float3 colour, out float3 speed) {
  float t = (-30 - c.at.z) / d.z;
  float3 p = c.at + d * t;
  colour = paint(p.xy, 1.5, float3(.55, .6, .75)), speed = 0;
  if (d.y < 0) {
    const float f = (-1.5 - c.at.y) / d.y;
    if (f < t) {
      t = f, p = c.at + d * f;
      const float2 k = floor(p.xz / 2);
      colour = paint(p.xz, .8, (int(k.x + k.y) & 1) ? float3(.8, .75, .6) : float3(.35, .3, .25));
    }
  }
  static const float z[3] = {-14, -9, -6};
  static const float3 tint[3] = {float3(.2, .9, .3), float3(.25, .4, 1), float3(1, .3, .2)};
  for (int i = 0; i < 3; ++i) {
    const float b = (z[i] - c.at.z) / d.z;
    p = c.at + d * b;
    const float x = p.x + 1.3 * i - 4 * floor((p.x + 1.3 * i) / 4);
    if (b > 0 && b < t && x < 1.1 && p.y < .9) t = b, colour = paint(p.xy, .35, tint[i]) * (frac(p.x / .4) < .3 ? .5 : 1);
  }
  const float b = (disc(0).z - c.at.z) / d.z;
  p = c.at + d * b;
  if (b > 0 && b < t && length(p.xy - disc(c.time).xy) < .6) t = b, colour = paint(p.xy - disc(c.time).xy, .3, float3(1, .9, .4)), speed = disc_speed;
  return t;
}

[numthreads(8, 8, 1)] void draw(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  float3 sum = 0, colour, speed;
  for (uint i = 0; i < samples * samples; ++i) {
    const float2 uv = (id.xy + (float2(i % samples, i / samples) + .5) / samples) / size;
    trace(now, ray(now, uv + float2(shift, 0)), colour, speed);
    sum += colour;
  }
  sum /= samples * samples;
  picture[base + id.xy] = float4(sum, 1);
}
// Motion: where this was before, minus where it is, in widths and heights.
[numthreads(8, 8, 1)] void guide(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  const float2 uv = (id.xy + .5) / size + float2(shift, 0);
  const float3 d = ray(now, uv);
  float3 colour, speed;
  const float t = trace(now, d, colour, speed);
  const float3 p = now.at + d * t - speed * (now.time - before.time) - before.at;
  const float w = dot(p, before.forward);
  const float2 was = float2(dot(p, before.right) * before.focal, p.y * before.tall) / w * float2(.5, -.5) + .5;
  motion[id.xy] = still ? 0 : was - uv;
  depth[id.xy] = near / t;
}

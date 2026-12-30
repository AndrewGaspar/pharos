// Shaders of the two-eye test (anvil12_eyes_test.cpp). Every pass uses the same table: two constant blocks, six
// things to read, six to write.
struct Object { float3 at; float size; };
cbuffer Scene : register(b0, space1) { float4 scene[336]; };  // as Resynced's: rows 32-35 view-projection, 57 the eye
// Row 0: a loop's length. Row 3: looks like the eye's position, but it is old memory that the fog reads as a number.
// Row 5: the eye's position again, read as one.
cbuffer Own : register(b0, space5) { float4 own[32]; };
cbuffer Small : register(b1) { uint4 small; };
StructuredBuffer<Object> objects : register(t0);
StructuredBuffer<float4> history : register(t1);
Texture2D<float4> image : register(t2);
StructuredBuffer<uint> seen : register(t3);  // for shade: floats, filled by a copy
StructuredBuffer<float4> kept : register(t4);  // 0 to 31: written once, in the first frame. From 32: by the other queue, for the next frame
RaytracingAccelerationStructure world : register(t5);
StructuredBuffer<uint> visible : register(t6);
RWStructuredBuffer<uint> visible_out : register(u0);
RWByteAddressBuffer args_out : register(u1);
RWByteAddressBuffer predicate_out : register(u2);
RWTexture2D<float4> image_out : register(u4);
RWStructuredBuffer<float4> history_out : register(u5);

float4 view_clip(float3 p) { return float4(dot(scene[32], float4(p, 1)), dot(scene[33], float4(p, 1)), dot(scene[34], float4(p, 1)), dot(scene[35], float4(p, 1))); }
float3 colour(uint n) { return frac(float3(.61, .37, .83) * (n + 1)) * .8 + .2; }

// Culling: what a view sees, how much to draw, and whether to draw one thing at all.
[numthreads(1, 1, 1)] void cull() {
  uint n = 0;
  for (uint i = 0; i < small.x; ++i) {
    float4 c = view_clip(objects[i].at);
    if (abs(c.x) < c.w * .8 && c.w > 0) visible_out[n++] = i;
  }
  args_out.Store4(0, uint4(4, n, 0, 0));
  // Changes from frame to frame with the view, and between the eyes.
  float4 c = view_clip(objects[63].at);
  predicate_out.Store2(0, uint2(frac(c.x / c.w * 20) > .5 ? 1 : 0, 0));
}
// One picture made by a loop, by rays and by what earlier frames left.
[numthreads(8, 8, 1)] void shade(uint3 id : SV_DispatchThreadID) {
  float2 ndc = (id.xy + .5) / float2(64, 36) * float2(2, -2) + float2(-1, 1);
  // Row 4-6: view to world. The projection's scale: rows 28 and 29.
  float3 v = float3(ndc.x / scene[28].x, ndc.y / scene[29].y, -1);
  RayDesc ray;
  ray.Origin = own[30].y ? 0 : scene[57].xyz, ray.TMin = .01, ray.TMax = 1000;  // the objects are where they are in the world, or around the eye
  ray.Direction = normalize(float3(dot(scene[4].xyz, v), dot(scene[5].xyz, v), dot(scene[6].xyz, v)));
  RayQuery<RAY_FLAG_FORCE_OPAQUE> q;
  q.TraceRayInline(world, 0, 0xff, ray);
  q.Proceed();
  float3 c = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? colour(q.CommittedInstanceID()) : float3(0, 0, .1);
  // The fog's number of steps hangs on row 3: moving that row by a hand's breadth makes the loop hundreds of times as long.
  uint steps = asuint(own[0].x) + uint(abs(own[3].x - own[4].x) * 10000);
  float fog = 0;
  for (uint i = 0; i < steps; ++i) fog += sin(i * .37 + ndc.x * 9) * .02;
  c.r += frac(fog);
  c.g += frac(length(objects[3].at - own[5].xyz) * 3) * .5;
  c.b += history[id.x].x * .1;
  // A map around the objects, asked with the place relative to the eye: rows 22 to 24.
  float4 there = float4(objects[3].at - scene[57].xyz, 1);
  c.b += .4 * saturate(dot(own[22], there)) * saturate(dot(own[23], there) + dot(own[24], there));
  // As Resynced's motion blur: a place from this eye's depth (2.5 m above, 40 m below), and how far it was from here in the frame before by a matrix of its own
  // (rows 6 to 9). The camera itself moves less than the threshold.
  if (any(own[9])) {
    float4 p = float4(scene[57].xyz + ray.Direction * (id.y < 18 ? 2.5 : 40), 1);
    float2 was = float2(dot(own[6], p), dot(own[7], p)) / dot(own[9], p);
    c.b += .5 * saturate((length(was - ndc) - .03) * 100);
  }
  c.r = c.r * .8 + scene[300].x * .1 + own[30].x * .1;  // far behind all that can move, and new in every frame
  c.g += kept[id.y % 32].x * .3 + kept[32 + id.y % 32].x * .2;
  // The last frame's, although this list fills it anew. A value colours four pixels, so that its rounding can't turn a whole row.
  if (id.y == 3) c.b += asfloat(seen[id.x]) * .4;
  image_out[id.xy] = float4(c, 1);
}
// In its place in frames without ray tracing.
[numthreads(8, 8, 1)] void quiet(uint3 id : SV_DispatchThreadID) { image_out[id.xy] = float4(frac(view_clip(objects[2].at).xy), history[id.x].x, 1); }
// Something else in the same memory.
[numthreads(8, 8, 1)] void pattern(uint3 id : SV_DispatchThreadID) {
  image_out[id.xy] = float4(((id.x ^ id.y) & 4) ? .9 : .1, frac(view_clip(objects[2].at).x), 0, 1);
}
[numthreads(64, 1, 1)] void remember(uint3 id : SV_DispatchThreadID) {
  float4 c = view_clip(objects[id.x % 16].at);
  history_out[id.x] = history_out[id.x] * .9 + float4(frac(c.x / c.w) + seen[id.x % 8], 0, 0, 0);
}

// The same for every eye, so it may be the left one's.
[numthreads(8, 8, 1)] void paint(uint3 id : SV_DispatchThreadID) { image_out[id.xy] = float4(id.x / 64., id.y / 36., .5, 1); }
[numthreads(32, 1, 1)] void once(uint3 id : SV_DispatchThreadID) { history_out[id.x] = frac(id.x * .37); }
[numthreads(32, 1, 1)] void later(uint3 id : SV_DispatchThreadID) { history_out[32 + id.x] = frac(view_clip(objects[id.x].at).x); }
struct P { float4 p : SV_Position; float2 uv : UV; nointerpolation uint n : N; };
P quad(uint corner, uint n) {
  float2 q = float2(corner & 1, corner >> 1);
  P o;
  o.p = view_clip(objects[n].at + float3((q.x - .5) * objects[n].size, 0, (q.y - .5) * objects[n].size));
  o.uv = q, o.n = n;
  return o;
}
P many(uint v : SV_VertexID, uint i : SV_InstanceID) { return quad(v, visible[i]); }
P one(uint v : SV_VertexID, uint i : SV_InstanceID) { return quad(v, small.x + i); }
float4 plain(P i) : SV_Target { return float4(colour(i.n) * (.6 + .4 * i.uv.x), 1); }
[outputtopology("triangle")] [numthreads(1, 1, 1)] void mesh(uint3 g : SV_GroupID, out vertices P v[4], out indices uint3 t[2]) {
  SetMeshOutputCounts(4, 2);
  for (uint i = 0; i < 4; ++i) v[i] = quad(i, small.x + g.x);
  t[0] = uint3(0, 1, 2), t[1] = uint3(2, 1, 3);
}
struct F { float4 p : SV_Position; float2 uv : UV; };
F full(uint v : SV_VertexID) {
  F o;
  o.uv = float2(v & 1, v >> 1);
  o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), .5, 1);  // not 0: the software driver clips that
  return o;
}
float4 show(F i) : SV_Target { return image.Load(int3(i.uv * float2(64, 36), 0)); }

// EYES_MORE=1. Three quads by three ways to the picture. 0: a matrix that carries an object, as a lamp's volume or a particle has it (own, rows 12 to 15).
// 1: the camera's own matrix in the same block, which the search finds too (rows 16 to 19). 2: places that a compute pass has worked out from the
// camera's position before (rows 20 and 21), relative to the camera, as Resynced's CS_MPHPrecomputeInstanceMVP does.
float4 by_own(uint row, float4 p) { return float4(dot(own[row], p), dot(own[row + 1], p), dot(own[row + 2], p), dot(own[row + 3], p)); }
P lamp(uint v : SV_VertexID) {
  float2 q = float2(v & 1, v >> 1);
  float3 at = float3(q.x - .5, 0, q.y - .5);
  P o;
  o.uv = q, o.n = small.x;
  if (small.x == 0) o.p = by_own(12, float4(at, 1));
  else if (small.x == 1) o.p = by_own(16, float4(at * .8 + float3(7.4, 14, 4.2), 1));
  else {
    float4 p = float4(at * .7 + history[0].xyz, 1);
    o.p = float4(dot(scene[48], p), dot(scene[49], p), dot(scene[50], p), dot(scene[51], p));
    o.uv.x = history[1].x;
  }
  return o;
}
static const float3 made_at = float3(10.5, 15, 4.4);
[numthreads(1, 1, 1)] void precompute() {
  history_out[0] = float4(made_at - own[20].xyz, 0);
  history_out[1] = abs(sin(length(made_at - own[21].xyz - float3(1, 0, 0)) * 8 + (made_at.x - own[21].x) * 4));
}
// EYES_LAMPS=1: a quad at each lamp's place, which its record gives relative to the camera, in a colour that every row and plane of its shadow
// record has a part in: each makes a number of the place of an object, the same for every eye.
struct Lit { float4 p : SV_Position; nointerpolation float3 c : C; };
float of_shadow(uint lamp, uint at) { return asfloat(seen[lamp * 186 + at]); }
Lit lit(uint v : SV_VertexID, uint n : SV_InstanceID) {
  float3 p = history[n * 6].xyz + float3((v & 1) - .5, 0, (v >> 1) - .5) * .6, there = objects[3].at - scene[57].xyz;
  Lit o;
  o.p = float4(dot(scene[48], float4(p, 1)), dot(scene[49], float4(p, 1)), dot(scene[50], float4(p, 1)), dot(scene[51], float4(p, 1)));
  float3 sum = 0;
  uint k = 0;
  for (uint group = 0; group < 7; ++group)
    for (uint row = 0; row < 4; ++row, ++k) {
      uint at = (group < 6 ? 12 + group * 20 : 132) + row * 4;
      sum[k % 3] += of_shadow(n, at) * there.x + of_shadow(n, at + 1) * there.y + of_shadow(n, at + 2) * there.z + of_shadow(n, at + 3);
    }
  for (uint plane = 0; plane < 6; ++plane, ++k) {
    uint at = 156 + plane * 5;
    sum[k % 3] += (of_shadow(n, at) * there.x + of_shadow(n, at + 1) * there.y + of_shadow(n, at + 2) * there.z) * of_shadow(n, at + 3) + of_shadow(n, at + 4);
  }
  o.c = sin(sum) * .4 + .5;
  return o;
}
float4 tinted(Lit i) : SV_Target { return float4(i.c, 1); }
// EYES_LAMPS=2: what lights the places that rays meet, as with Resynced's ray tracing. Each light and its reach, relative to the camera, comes in a constant
// block of 1024 rows, of which only the first few are in use. `cluster` notes for each square around the camera which lights reach it.
cbuffer Lights : register(b0, space5) { float4 reaches[1024]; };
static const float2 square = float2(.0625, .5);  // narrow, so that a light 0.1 m too far to the side misses some
int2 square_of(float3 from_eye) { return int2(floor(from_eye.xy / square)) + int2(128, 64); }
[numthreads(64, 1, 1)] void cluster(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID) {
  float2 low = (float2(id.xy) - float2(128, 64)) * square;
  uint found = 0;
  for (uint n = 0; n < small.x; ++n)
    if (length(max(max(low - reaches[n].xy, reaches[n].xy - low - square), 0)) < abs(reaches[n].w)) found |= 1u << n;
  visible_out[id.y * 256 + id.x] = found;
}
// Four things in the world are asked from places in the world, so that every eye gets the same answer. The lights that `seen` names are at the places in
// `history`, relative to the camera too.
// What the rays meet, written by the card, at the places where the CPU puts it (2), or nothing, as far as anybody can tell from the outside (3).
[numthreads(1, 1, 1)] void place_boxes() {
  for (uint k = 0; k < 4 && small.x == 2; ++k) {
    float3 at = objects[k + 8].at;
    float s = objects[k + 8].size;
    args_out.Store4(k * 64, asuint(float4(s, 0, 0, at.x)));
    args_out.Store4(k * 64 + 16, asuint(float4(0, 1, 0, at.y)));
    args_out.Store4(k * 64 + 32, asuint(float4(0, 0, s, at.z)));
    args_out.Store4(k * 64 + 48, uint4(k | 0xff000000, 0, small.z, small.w));
  }
}
[numthreads(8, 8, 1)] void hits(uint3 id : SV_DispatchThreadID) {
  uint which = id.x / 16;
  float3 at = objects[8 + which].at + float3((id.x % 16 + .5) / 16 - .5, .5, (id.y % 36 + .5) / 36 - .5);
  RayDesc ray;
  ray.Origin = at, ray.TMin = 0, ray.TMax = 1, ray.Direction = float3(0, -1, 0);
  RayQuery<RAY_FLAG_FORCE_OPAQUE> q;
  q.TraceRayInline(world, 0, 0xff, ray);
  q.Proceed();
  float3 c = .1;
  if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
    float3 from_eye = at + ray.Direction * q.CommittedRayT() - scene[57].xyz;
    int2 s = square_of(from_eye);
    c = .3;
    for (uint left = all(s >= 0) && all(s < int2(256, 64)) ? seen[s.y * 256 + s.x] : 0; left; left &= left - 1) {
      uint n = firstbitlow(left);
      if (length(history[n * 6].xyz - from_eye) < .35) c += colour(n + 20) * .6;
    }
  }
  image_out[id.xy] = float4(c, 1);
}
// The five targets of a G-buffer. The second holds motion in 12 bits for each direction: 0, but in one corner it hangs on where the eye stands.
struct Targets { float4 a : SV_Target0, motion : SV_Target1, b : SV_Target2, c : SV_Target3, d : SV_Target4; };
Targets gbuffer(F i) {
  Targets o;
  o.a = o.b = o.c = o.d = .5;
  uint2 m = 2048;
  float3 right = float3(scene[4].x, scene[5].x, scene[6].x);
  float aside = dot(scene[57].xyz - float3(10, 20, 3), right);
  if (i.p.x < 4 && i.p.y < 4) m.x += uint(clamp(aside * 1000 + 1200, 1, 2000));
  else if (i.p.x < 8 && i.p.y < 4) m.x += uint(clamp(aside * 10000, 0, 2000));  // still in the left eye, in the recorded frame
  o.motion = float4(m.x >> 4, (m.x & 15) << 4 | m.y >> 8, m.y & 255, 255) / 255;
  return o;
}
// EYES_SOLIDS=1: a thing whose own block holds camera x place, now (own, rows 9 to 12) and in the last frame (13 to 16). Nothing moves between the frames:
// if only one of the two gets the eye's distance, the colour shows it.
P solid(uint v : SV_VertexID) {
  float2 q = float2(v & 1, v >> 1);
  float3 at = float3(q.x - .5, 0, q.y - .5);
  if (small.x) at = at * .6 + float3(8.8, 14, 2.6);
  P o;
  o.p = by_own(9, float4(at, 1));
  const float4 before = by_own(13, float4(at, 1));
  o.uv = float2(saturate(.5 + (before.x / before.w - o.p.x / o.p.w) * 10), 0), o.n = small.x + 5;
  return o;
}
Targets solid_pixel(P i) {
  Targets o;
  o.a = plain(i), o.b = o.c = o.d = .5, o.motion = 1;
  return o;
}
// EYES_INTERFACE=1: two elements of an interface, drawn as Resynced draws its own: a vertex holds its element's number, and five rows of a list belong to each.
cbuffer Interface : register(b0, space3) { float4 interface_rows[10]; }
StructuredBuffer<int4> element_rows : register(t0, space3);
struct Corner { float4 p : SV_Position; nointerpolation uint n : N; };
Corner element_corner(float2 at : POSITION, uint n : TEXCOORD1) {
  int4 where = element_rows[asint(interface_rows[8].y) + n * 5 + 2];
  Corner o;
  o.p = float4(at * .04 + where.xy / 100., .5, 1), o.n = n;
  return o;
}
float4 element_pixel(Corner i) : SV_Target { return i.n ? float4(1, .8, .1, 1) : float4(.1, .8, 1, 1); }
// EYES_MAP: the same with the vertices of Resynced's own: place, colour, place in the texture, and the element's number from the instance. Like the game's it cuts an element by its
// own place, not by the pixel's: with uv.x == 2 there is nothing to the right of uv.y. With uv.x < 0 there is nothing at all, as with a texture that is empty.
struct Mapped { float4 p : SV_Position; float4 colour : C; float2 uv : UV; float2 own : OWN; };
Mapped mapped_corner(float3 at : POSITION, float4 colour : COLOR, float2 uv : TEXCOORD0, uint n : TEXCOORD1) {
  Mapped o;
  o.p = at.x * interface_rows[0] + at.y * interface_rows[1] + interface_rows[3], o.colour = colour, o.uv = uv, o.own = at.xy;
  if (n > 100000) o.p.x = 9;
  return o;
}
float4 mapped_pixel(Mapped i) : SV_Target {
  if (i.uv.x < 0 || (i.uv.x == 2 && i.own.x > i.uv.y)) discard;
  return float4(i.colour.rgb, 1);
}
// EYES_PLANTS=1: plants as Resynced lays them out on the ground, in clusters. Each cluster takes a slot from a list of free ones on the card (args_out: how
// many are taken, then the list), and its plants go there (history_out, four a slot). The CPU reads back which slot it got (predicate_out), draws by that
// number, and gives the slot back by it. Which cluster gets which slot depends on whose thread comes first. So that this differs for the two eyes on every
// card and driver, and not by chance, the place of the eye turns the order here.
static const uint slots = 16;
[numthreads(16, 1, 1)] void plant_start(uint3 id : SV_DispatchThreadID) { args_out.Store(4 + id.x * 4, id.x), history_out[id.x] = 0; }
[numthreads(8, 1, 1)] void plant(uint3 id : SV_DispatchThreadID) {
  uint c = (id.x + uint(scene[57].x * 40 + 4000)) % 8, taken, slot;
  args_out.InterlockedAdd(0, 1, taken);
  args_out.InterlockedExchange(4 + taken % slots * 4, 0xffffffff, slot);
  predicate_out.Store(c * 4, slot);
  if (slot < slots)
    for (uint k = 0; k <= c % 4; ++k) history_out[slot * 4 + k] = float4(8.4 + c * .5, 12, 1.2 + k * .5 + small.x % 3 * .15, 1);
}
[numthreads(1, 1, 1)] void plant_gone() {  // this slot is free again
  uint taken;
  args_out.InterlockedAdd(0, 0xffffffff, taken);
  args_out.Store((taken - 1) % slots * 4 + 4, small.x);
}
P planted(uint v : SV_VertexID, uint i : SV_InstanceID) {
  float2 q = float2(v & 1, v >> 1);
  const float4 at = history[small.x * 4 + i];
  P o;
  o.p = at.w ? view_clip(at.xyz + float3((q.x - .5) * .35, 0, (q.y - .5) * .4)) : float4(2, 2, 0, 1);
  o.uv = float2(q.y, 0), o.n = small.y;
  return o;
}
// EYES_STREAM=1: fine geometry that is loaded in pieces, as Resynced's. A table (args_out: 32 bytes, then 20 for each piece, with its state in bits 29 to 31) says
// what is there. A pass marks pieces that are of little use as "to be unloaded" (5 becomes 6) and lists them (predicate_out) for the CPU, which loads them again
// four frames later. What little use is depends on where the eye is. What isn't there isn't drawn here.
static const uint pieces = 16;
[numthreads(16, 1, 1)] void stream_start(uint3 id : SV_DispatchThreadID) { args_out.Store(32 + id.x * 20, 5u << 29 | id.x); }
[numthreads(16, 1, 1)] void stream_decide(uint3 id : SV_DispatchThreadID) {
  const uint now = args_out.Load(32 + id.x * 20);
  const bool useless = (id.x + uint(scene[57].x * 10 + 1000.5)) % 4 == small.x % 4, goes = now >> 29 == 5 && useless;
  if (goes) args_out.Store(32 + id.x * 20, 6u << 29 | (now & 0x1fffffff));
  predicate_out.Store(id.x * 4, goes ? 1 : 0);
}
[numthreads(1, 1, 1)] void stream_load() { args_out.Store(32 + small.x * 20, 5u << 29 | small.x); }
[numthreads(64, 1, 1)] void stream_show(uint3 id : SV_DispatchThreadID) {
  const uint p = id.x / 4, k = id.x % 4;
  const bool there = (args_out.Load(32 + p * 20) & 0x60000000) == 0x20000000;
  // Four strips over one another, each at a depth of its own: in one plane rounding would decide which one is seen.
  history_out[id.x] = float4(8.4 + p % 8 * .5, 12 + k * .05, 3.4 + p / 8 * 1.2 + k * .25, there ? 1 : 0);
}
// EYES_EXPOSURE=1: an automatic exposure as Resynced's. A pass takes the mean brightness of what the eye's own camera sees, weighted towards the middle. Another one glides
// from its last value (args_out, 32 bytes) towards 0.18 / that mean, and writes the result to a second buffer (predicate_out: 0 and 4 of the last frame, 8 and 12 of this
// one, each with its reciprocal) and to a texture of one texel. A black post hangs right before the right eye; from the left one it is seen at the side.
[numthreads(1, 1, 1)] void expose_measure() {
  float sum = 0, all = 0;
  for (uint i = 0; i < 64 * 36; ++i) {
    const float2 ndc = (float2(i % 64, i / 64) + .5) / float2(64, 36) * float2(2, -2) + float2(-1, 1);
    const float3 v = float3(ndc.x / scene[28].x, ndc.y / scene[29].y, -1), ray = float3(dot(scene[4].xyz, v), dot(scene[5].xyz, v), dot(scene[6].xyz, v));
    const float at = scene[57].x + ray.x * .3 / abs(ray.y), weight = exp(-6 * dot(ndc, ndc));
    sum += weight * log(at > 10.05 && at < 10.15 ? .02 : asfloat(small.x)), all += weight;
  }
  visible_out[0] = asuint(exp(sum / all));
}
[numthreads(1, 1, 1)] void expose_last() { predicate_out.Store2(0, predicate_out.Load2(8)); }  // what the frame before had
[numthreads(1, 1, 1)] void expose() {
  const float measured = asfloat(visible_out[0]), aim = .18 / max(measured, 1e-4), was = asfloat(args_out.Load(0));
  const float now = was > 0 && !small.y ? exp2(lerp(log2(was), log2(aim), .06)) : aim;  // small.y: a cut, which begins anew
  args_out.Store4(0, asuint(float4(now, 0, aim, measured)));
  args_out.Store(20, asuint(log2(983.52 / now)));
  predicate_out.Store2(8, asuint(float2(now, 1 / now)));
  image_out[uint2(0, 0)] = now;
}
float stops(float x) { return saturate((log2(max(x, 1e-6)) + 2) / 8); }
float4 exposed(F i) : SV_Target { return float4(stops(image.Load(int3(0, 0, 0)).x), stops(asfloat(seen[0])), stops(1 / max(asfloat(seen[3]), 1e-6)), 1); }
// EYES_FIGURE: what a figure's skinning gives: other places in each frame, the same for both eyes.
[numthreads(4, 1, 1)] void skin(uint3 id : SV_DispatchThreadID) { history_out[id.x] = float4(9 + id.x * .5, 12, 2 + small.x % 8 * .1, 1); }
// EYES_PARTICLES=1: particles as Resynced's splashes. They are born where the depth that the eye's own camera sees says, by a camera in a block that no
// rule moves (own, rows 12 to 15), and live for some frames. So each eye would have others.
[numthreads(8, 8, 1)] void depths(uint3 id : SV_DispatchThreadID) {  // a fence before a wall: metres along the ray, in 16 bits
  float2 ndc = (id.xy + .5) / float2(64, 36) * float2(2, -2) + float2(-1, 1);
  float3 v = float3(ndc.x / scene[28].x, ndc.y / scene[29].y, -1), eye = scene[57].xyz;
  float3 ray = normalize(float3(dot(scene[4].xyz, v), dot(scene[5].xyz, v), dot(scene[6].xyz, v)));
  float t = (14 - eye.y) / ray.y;
  if (frac((eye.x + ray.x * t) * 2) > .5) t = (8 - eye.y) / ray.y;
  uint far = uint(clamp(t, 0, 31) * 2048);
  image_out[id.xy] = float4(far >> 8, far & 255, 0, 255) / 255;
}
float depth_at(uint2 at) {
  uint2 d = uint2(image.Load(int3(at, 0)).xy * 255 + .5);
  return (d.x << 8 | d.y) / 2048.;
}
[numthreads(64, 1, 1)] void drop_clear(uint3 id : SV_DispatchThreadID) { args_out.Store(id.x * 4, small.y); }
[numthreads(64, 1, 1)] void drop_update(uint3 id : SV_DispatchThreadID) {
  float4 p = history_out[id.x];
  if (p.w <= 0) return;
  p.w -= 1, p.z -= .01;
  float3 there = p.xyz - own[15].xyz, v = there.x * own[12].xyz + there.y * own[13].xyz + there.z * own[14].xyz;
  float2 ndc = float2(v.x * scene[28].x, v.y * scene[29].y) / -v.z;
  int2 at = int2((ndc * float2(.5, -.5) + .5) * float2(64, 36));
  if (all(at >= 0) && at.x < 64 && at.y < 36 && length(there) > depth_at(at)) p.x += .1;  // it hits something
  history_out[id.x] = p;
  args_out.InterlockedAdd(0, p.w > 0 ? 1 : 0);
}
[numthreads(8, 1, 1)] void drop_birth(uint3 id : SV_DispatchThreadID) {
  uint n = (small.x * 8 + id.x) * 2654435761u;
  uint2 at = uint2(n >> 8 & 63, (n >> 16) % 36);
  float2 ndc = (at + .5) / float2(64, 36) * float2(2, -2) + float2(-1, 1);
  float3 v = float3(ndc.x / scene[28].x, ndc.y / scene[29].y, -1);
  float3 ray = normalize(float3(dot(own[12].xyz, v), dot(own[13].xyz, v), dot(own[14].xyz, v)));
  history_out[(small.x * 8 + id.x) % 256] = float4(own[15].xyz + ray * (depth_at(at) - .2), 24);
  args_out.InterlockedAdd(4, 1);
}
[numthreads(64, 1, 1)] void drop_light(uint3 id : SV_DispatchThreadID) {  // what the draw takes from the counters, whose memory is used again
  visible_out[id.x] = history_out[id.x].w > 0 ? 1 + args_out.Load(0) + args_out.Load(4) : 0;
}
P drop(uint v : SV_VertexID, uint i : SV_InstanceID) {
  float2 q = float2(v & 1, v >> 1);
  P o;
  o.p = seen[i] ? view_clip(history[i].xyz + float3((q.x - .5) * .3, 0, (q.y - .5) * .3)) : float4(2, 2, 0, 1);
  o.uv = float2(frac(seen[i] / 16.), 0), o.n = i + small.x;
  return o;
}
// What the stand-in for DLSS runs (anvil12_ngx_standin.cpp), with a root signature of its own.
Texture2D<float4> new_picture : register(t0), motion_picture : register(t1);
RWTexture2D<float4> result_out : register(u0), result_history : register(u1);
cbuffer Anew : register(b0) { uint anew; }
[numthreads(8, 8, 1)] void temporal(uint2 at : SV_DispatchThreadID) {
  uint2 size;
  new_picture.GetDimensions(size.x, size.y);
  if (any(at >= size)) return;
  uint2 small_size;
  motion_picture.GetDimensions(small_size.x, small_size.y);
  float4 now = new_picture[at] * .9 + motion_picture[at * small_size / size] * .1;
  float4 all = anew ? now : lerp(result_history[at], now, .5);
  result_history[at] = all;
  result_out[at] = all;
}
// The game's pass that puts the HUD over the finished scene, as Resynced's ComposeUICompute: with constants of both kinds, and the same three places. `stamp`
// comes right after it with all that is bound: it shows whether anybody has disturbed that.
Texture2D<float4> hud_picture : register(t0), scene_picture : register(t1);
RWTexture2D<float4> composed : register(u0);
[numthreads(8, 8, 1)] void compose(uint2 at : SV_DispatchThreadID) {
  float4 hud = hud_picture[at];
  composed[at] = float4((hud.rgb + (1 - hud.a) * scene_picture[at].rgb) * small.x * own[31].x, 1);
}
[numthreads(8, 8, 1)] void stamp(uint2 at : SV_DispatchThreadID) { composed[at + uint2(600, 60)] = float4(small.y / 255., hud_picture[uint2(450, 220)].a, own[31].x * .5, 1); }
// What it runs as "DLSS Frame Generation": between the last picture and this one. `moved_by`: where motion and depth of each place come from, in pixels of theirs. `step`: what the motion has to have more
// than what it holds there, because the picture was shifted by another distance in the frame before.
Texture2D<float> depth_picture : register(t2);
cbuffer Between : register(b0) { int from_new, index, among; int moved_by; float step; }
[numthreads(8, 8, 1)] void between(uint2 at : SV_DispatchThreadID) {  // the pattern beside its mark must arrive to the bit
  uint2 size, guides;
  new_picture.GetDimensions(size.x, size.y);
  if (any(at >= size)) return;
  float4 now = new_picture[at], before = from_new ? now : result_history[at], made = lerp(before, now, float(index) / (among + 1));
  if (at.x < 16 && at.y >= 34 && at.y < 46) made = float4(1, index * 16 / 255., among * 16 / 255., 1);
  else if (at.x < 32 && at.y >= 34 && at.y < 46) made = float4(uint3(at.x * 7 + at.y * 13 + index * 5, at.x * 3 + at.y * 29, at.x * 11 + at.y) % 256 / 255., 1);
  else if (moved_by != 9999 && at.y >= 48) {
    motion_picture.GetDimensions(guides.x, guides.y);
    int2 place = int2((at + .5) * guides / size), there = place + int2(moved_by, 0);
    bool outside = there.x < 0 || there.x >= int(guides.x);
    float2 wanted = outside ? 0 : (there + .5) / guides;
    float away = depth_picture[place];
    // The sky's blue is .07 of which DLSS's stand-in takes nine tenths; the pictures in the last rows are drawn without depth.
    bool sky = abs(now.b - .063) < .008 || outside;
    if (any(abs(motion_picture[place].xy - float2(outside ? 0 : step, 0) - wanted) > .001) || (outside && away != 0)) made = float4(0, 1, 1, 1);
    else if (at.y < size.y - 92 && sky != (away == 0)) made = float4(1, 0, 1, 1);
  }
  if (index == among) result_history[at] = now;
  result_out[at] = made;
}

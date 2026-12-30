#include "stereo/markers.h"

#include <atomic>
#include <cmath>
#include <mutex>
#include <string>
#include <wrl/client.h>
#include "core/config.h"
#include "core/d3d11_title.h"
#include "core/log.h"
#include "core/lab.h"
#include "dlss/kernels.h"
#include "stereo/camera.h"
#include "stereo/geometry.h"
#include "stereo/marker_history.h"
#include "stereo/marker_label.h"

namespace aco {
namespace {
using Microsoft::WRL::ComPtr;
// Odyssey's (CHAIN) all follow a leader if one is bound; its Logo, RichLogo and TwoColorsLogo also lead.
enum Layout { Sprite, Plain, Rich, Level, Logo, PlainLogo, Icon, PlainIcon, Text, TwoColors, RichLogo, TwoColorsLogo, Word, LayoutCount };
ComPtr<ID3D11GeometryShader> shaders[LayoutCount];
ComPtr<ID3D11Buffer> anchors, icon_anchors, empty_anchors, word;  // word: a box for each triangle of the text about to be drawn
ComPtr<ID3D11ShaderResourceView> anchor_view, icon_anchor_view, word_view;
// Sample while the HUD actually has scene depth bound. The game's scratch image can
// be reused before Present. The other eye reads only the sight eye's copy.
ComPtr<ID3D11Texture2D> aim_pixel, aim_reference;
ComPtr<ID3D11ShaderResourceView> aim_view;
std::atomic<int> captured_aim_eye{-1}, previous_aim_eye{-1};
thread_local MarkerNote last;
std::atomic<bool> initialized{false}, probe_requested{false};
ComPtr<ID3D11Buffer> probe_buffer;
// Slot 124 carries the Origins sight ray. Other titles only use slots 125–127.
constexpr UINT kFirstMarkerSrv = title::origins ? 124 : 125;
constexpr UINT kMarkerSrvs = 128 - kFirstMarkerSrv;
constexpr UINT kAnchorCount = 1536;  // six vertices per icon
const char source[] = R"(
cbuffer Targets : register(b12) { uint numTargets; float4 targets[192]; float4 drawn[192]; }
cbuffer Camera : register(b13) { float4 zRow; float4 wRow; float4 scale; float4 lens; float4 part; float4 move; }
#ifdef TEXT
Buffer<float4> Word : register(t124);
#else
Texture2D<float> AimDepth : register(t124);
#endif
Texture2D<float4> History : register(t125);
Buffer<float4> Anchors : register(t126);
Texture2D<float> Depth : register(t127);
struct Vertex {
  float4 p : SV_Position;
  float4 uv : TEXCOORD0;
#ifdef RICH
  float4 local : TEXCOORD1;
  float4 color : COLOR0;
  float4 a : TEXCOORD2; float4 b : TEXCOORD3; float4 c : TEXCOORD4; float4 d : TEXCOORD5;
#else
#ifndef PLAIN
  float4 color : COLOR0;
#endif
#ifdef TWO_COLORS
  float4 secondColor : COLOR1;
#endif
  float4 a : TEXCOORD1; float4 b : TEXCOORD2; float4 c : TEXCOORD3; float4 d : TEXCOORD4;
#endif
  uint instance : InstanceID;
};
#ifdef LOGO
struct Recorded { Vertex vertex; float4 anchor : TEXCOORD6; };
#define OUTPUT Recorded
#else
#define OUTPUT Vertex
#endif

float surfaceInvZ(float2 ndc) {
  uint2 size, tiles;
  Depth.GetDimensions(size.x,size.y);
  History.GetDimensions(tiles.x,tiles.y);
  float2 pixel = clamp((ndc*float2(0.5,-0.5)+0.5)*size,0,float2(size)-1);
  uint2 p = uint2(pixel);
  float z = Depth.Load(int3(p,0));
  if (all(tiles > 0)) {
    // Extend the near tile by one pixel across its boundary. Blend adjacent
    // tiles over the next two pixels as the camera moves off a silhouette.
    float2 tile = pixel*0.25-0.5;
    int2 base = int2(floor(tile));
    float2 f = smoothstep(0.25,0.75,frac(tile));
    float4 h;
    h.x = History.Load(int3(clamp(base,0,int2(tiles)-1),0)).x;
    h.y = History.Load(int3(clamp(base+int2(1,0),0,int2(tiles)-1),0)).x;
    h.z = History.Load(int3(clamp(base+int2(0,1),0,int2(tiles)-1),0)).x;
    h.w = History.Load(int3(clamp(base+1,0,int2(tiles)-1),0)).x;
    float filtered = lerp(lerp(h.x,h.y,f.x),lerp(h.z,h.w,f.x),f.y);
    z = max(z,max(filtered,History.Load(int3(p/4,0)).x));
  }
  float4 clip = float4(ndc,z,1);
  return max(0,-dot(wRow,clip)/dot(zRow,clip));
}
#ifdef HEAD
// With the head window the scene is drawn from beside the game's camera, while the game places its
// icons and aims from its own. Points keep the game's view (its NDC and reciprocal depth k) until
// they are drawn. lens, part, move: MarkerView in camera.cpp.
float2 gameView(float2 ndc, float k) {
  return part.xy*(ndc-lens.zw+lens.xy*move.xy*k)/max(1-move.z*k,0.02);
}
float3 drawnView(float2 game, float k) {
  float d = max(1+move.z*k,0.02);
  return float3((game/part.xy-lens.xy*move.xy*k)/d+lens.zw,k/d);
}
// How far the drawn surface lies in front of the point k along a ray of the game's view.
float cover(float2 game, float k, out float3 at) {
  at = drawnView(game,k);
  float2 ndc = at.xy;
  ndc.x += scale.y*(scale.z-at.z);
  uint2 size;
  Depth.GetDimensions(size.x,size.y);
  float2 pixel = clamp((ndc*float2(0.5,-0.5)+0.5)*size,0,float2(size)-1);
  float4 clip = float4(ndc,Depth.Load(int3(uint2(pixel),0)),1);
  return max(0,-dot(wRow,clip)/dot(zRow,clip))-at.z;
}
// Where the game's own line of sight through `game` meets the drawn scene. The line runs from the
// near end of the search to infinity; a surface it only passes behind is not a hit. When that surface
// hides the hit, the scene last seen beside it stands in.
float3 sight(float2 game) {
  const uint steps = 64;
  float3 at;
  float nearK = 1.0;
  float before = cover(game,nearK,at), beside = 0;
  [loop] for (uint i=1; i<=steps; ++i) {
    float farK = 1.0-float(i)/steps;
    if (before < 0) beside = before+at.z;
    float now = cover(game,farK,at);
    if (before < 0 && now >= 0) {
      float a = nearK, b = farK, over = now;
      [loop] for (uint j=0; j<10; ++j) {
        float m = (a+b)*0.5, c = cover(game,m,at);
        if (c < 0) a = m; else { b = m; over = c; }
      }
      cover(game,b,at);
      if (over <= 0.05*at.z+0.0005) return at;
    }
    nearK = farK;
    before = now;
  }
  return drawnView(game,beside/max(1-move.z*beside,0.02));
}
#endif
#if defined(CHAIN) && defined(RICH)
// Where the origin of the whole text stands on the screen, from any one of its letters. The game lays texts out in x and z,
// so the letter's own plane is taken, whichever it is.
float2 textOrigin(Vertex vs[3], float2 a, float2 b, float2 c, float2 centre) {
  float3 u = vs[1].local.xyz-vs[0].local.xyz, v = vs[2].local.xyz-vs[0].local.xyz, q = -vs[0].local.xyz;
  float uu = dot(u,u), vv = dot(v,v), uv = dot(u,v), det = uu*vv-uv*uv;
  if (det > 1e-6*uu*vv) centre = a+((dot(q,u)*vv-dot(q,v)*uv)*(b-a)+(dot(q,v)*uu-dot(q,u)*uv)*(c-a))/det;
  return centre;
}
#endif
#ifdef WORD
// Where each letter stands, in the game's own view. One text is drawn twice: first this, then the text itself, whose
// letters all look at the whole word (TEXT below).
struct Box { float4 box : TEXCOORD6; };
[maxvertexcount(1)]
void main(triangle Vertex vs[3], inout PointStream<Box> outStream) {
  float2 at[3];
  [unroll] for (uint i=0;i<3;i++) {
    float k = 1/vs[i].p.w;
    at[i] = vs[i].p.xy*k;
    at[i].x -= scale.x*(scale.z-k);
#ifdef HEAD
    if (part.w == 1) at[i] = gameView(at[i],k);
#endif
  }
  Box b;
  b.box = float4(min(at[0],min(at[1],at[2])),max(at[0],max(at[1],at[2])));
  if (all(b.box.zw > b.box.xy)) outStream.Append(b);
}
#else
[maxvertexcount(3)]
void main(triangle Vertex vs[3],
#if defined(CHAIN) && defined(LOGO)
          uint first : SV_PrimitiveID,
#endif
          inout TriangleStream<OUTPUT> outStream) {
  float2 a = vs[0].p.xy/vs[0].p.w, b = vs[1].p.xy/vs[1].p.w, c = vs[2].p.xy/vs[2].p.w;
#if defined(HEAD) || defined(CHAIN)
  // An icon is two triangles and 62 empty ones at its corner. They draw nothing, and what lies behind
  // the corner must not lead the text.
  if (abs((b.x-a.x)*(c.y-a.y)-(b.y-a.y)*(c.x-a.x)) < 1e-9) {
#if defined(CHAIN) && defined(LOGO)
    // A sprite whose first triangle is empty has no size at all, like the lost or the full part of an enemy's health
    // bar. The part after it still belongs to the one before it: hand that one's record on.
    if (first == 0 && scale.w == 6 && Anchors[0].w > 0)
      [unroll] for (uint e=0;e<3;e++) {
        Recorded rec;
        rec.vertex = vs[0];  // a point, which draws nothing
        rec.anchor = Anchors[e];
        outStream.Append(rec);
      }
#endif
    return;
  }
#endif
  float2 centre = (min(a,min(b,c)) + max(a,max(b,c)))*0.5;
  float nativeInvZ = 3.0/(vs[0].p.w+vs[1].p.w+vs[2].p.w);
#if defined(CHAIN) && !defined(RICH)
  // A sprite is a rectangle cut along its diagonal. The middle of that is its centre for both halves, also when the
  // camera tilts in a killing blow; the middle of their bounds isn't, and they could end up at two depths.
  uint2 view;
  Depth.GetDimensions(view.x,view.y);
  float2 ab = (b-a)*view, bc = (c-b)*view, ca = (a-c)*view;
  float3 side = float3(dot(ab,ab),dot(bc,bc),dot(ca,ca));
  centre = side.x >= max(side.y,side.z) ? (a+b)*0.5 : side.y >= side.z ? (b+c)*0.5 : (c+a)*0.5;
#endif
#if defined(CHAIN) && defined(RICH)
  if (scale.w == 5 || scale.w == 7) centre = textOrigin(vs,a,b,c,centre);  // all letters decide as one
#endif
  // The engine compresses even a distant billboard into a roughly 10 m HUD rig.
  // Match its cyclopean bearing to the original world target before testing visibility.
  float2 mono = centre;
  mono.x -= scale.x*(scale.z-nativeInvZ);
  float2 shift = 0;  // from the game's view to the drawn one
#ifdef HEAD
  const bool windowed = part.w > 0;
  if (part.w == 1) mono = gameView(mono,nativeInvZ);
  bool found = false;
#else
  const bool windowed = false;
#endif
  float2 seek = mono;  // where the marker's icon is
#ifdef TEXT
  // All letters decide as one, by the box around the whole word. The game may draw a marker's distance before its icon
  // (a quest's; not seen in a dump) or after it (one set on the map: 0.058 above the text at 2.27 m from the game's camera, dumps
  // of 28 December), so a text without an icon looks for the target its icon would find.
  uint letters;
  Word.GetDimensions(letters);
  float4 box = float4(1e9,1e9,-1e9,-1e9);
  [loop] for (uint l=0; l<letters; ++l) {
    float4 letter = Word[l];
    if (all(letter == 0)) break;
    box = float4(min(box.xy,letter.xy),max(box.zw,letter.zw));
  }
  mono = (box.xy+box.zw)*0.5;
  const float away = part.w == 1 ? nativeInvZ/max(1-move.z*nativeInvZ,0.02) : nativeInvZ;
  const float size = max(1,2.3*away);  // nearer than that on the icon plane the marker grows
  seek = mono+float2(0,0.132*away);
#endif
  float targetInvZ=0, bestError=1e20;
  bool otherSightEye = scale.w == 3;
  bool reticle = scale.w >= 2 && scale.w < 4;
#ifdef HEAD
  const bool sighting = windowed && part.z > 0;
  if (sighting) reticle = false;
#else
  const bool sighting = false;
#endif
#ifdef CHAIN
  // Odyssey's flat HUD: an icon (4) moves only when it lines up with a visible tracked target, a text (5) only with
  // the icon it belongs to. In the world (6, 7) a part without a leader finds its own depth.
  bool hud = scale.w == 4 || scale.w == 5;
  float hudRadius = scale.w == 5 ? 0 : 0.06;
#else
  bool hud = scale.w >= 4;
  float hudRadius = scale.w == 5 ? 0.15 : 0.06;
#endif
  bool matched = false;
  // Odyssey's compass, its top-left tour panel and the bottom control hints stay on the HUD plane.
  bool fixedHud = hud && ((abs(mono.x) < 0.36 && mono.y > 0.76 && mono.y < 1.0) || mono.y < -0.86 ||
                          (mono.x < -0.6 && mono.y > 0.78));
  float2 ray = seek;
  [loop] for (uint h=0; h<numTargets && hud && !fixedHud; ++h) {
    float4 target=targets[h];
    float2 diff=mono-target.xy;
    diff.y -= clamp(diff.y,min(0,target.w),max(0,target.w));
    float error=dot(diff,diff);
    if (error<bestError && error<hudRadius*hudRadius) {
      bestError=error; targetInvZ=target.z; matched=true; ray=target.xy;
    }
  }
#if defined(CHAIN) && defined(RICH)
  // A marker's distance is drawn before its icon and stands under it. The map's texts lie thousands of metres away.
  [loop] for (uint n=0; n<numTargets && scale.w == 7 && nativeInvZ > 0.1; ++n) {
    float4 target=targets[n];
    float2 diff=mono-target.xy;
    diff.y -= clamp(diff.y,min(0,target.w),max(0,target.w));
    float error=dot(diff,diff);
    if (error<bestError && abs(diff.x)*nativeInvZ<0.03 && diff.y<0.02 && diff.y*nativeInvZ>-0.05) {
      bestError=error; targetInvZ=target.z; matched=true; ray=target.xy;
    }
  }
  bool alone = scale.w == 1;
  [loop] for (uint t=0; t<numTargets && alone; ++t) {
#elif defined(CHAIN)
  [loop] for (uint t=0; t<numTargets && !reticle && !hud && !sighting && scale.w != 8; ++t) {
#else
  [loop] for (uint t=0; t<numTargets && !reticle && !hud && !sighting; ++t) {
#endif
    float4 target=targets[t];
    float2 diff=seek-target.xy;
    diff.y -= clamp(diff.y,min(0,target.w),max(0,target.w));
    float error=dot(diff,diff);
    if (error<bestError && error<0.045*0.045) {
      bestError=error; targetInvZ=target.z;
#ifdef HEAD
      shift=drawn[t].xy-target.xy; found=true;
#endif
    }
  }
#ifdef HEAD
  if (windowed) {
    ray += shift;
#if !defined(RICH) && !defined(TEXT)
    if (!found) {
      // The crosshair and its spread marks share the game's centre ray.
      bool centred = sighting && all(abs(mono) < 0.12);
      float2 from = centred ? float2(0,0) : mono;
      float3 hit = sighting && !centred ? float3(mono,0) : sight(from);
      shift = hit.xy-from; ray = mono+shift; targetInvZ = hit.z;
    }
#endif
  }
#endif
  ray.x += scale.y*(scale.z-targetInvZ);
  float surface = surfaceInvZ(ray);
  if (reticle) {
    uint2 sceneSize, tiles;
    Depth.GetDimensions(sceneSize.x,sceneSize.y);
    History.GetDimensions(tiles.x,tiles.y);
    // Both eyes aim along one ray. The selected Predator eye supplies its native
    // centre pixel, including when the rim of the bow crosses the other eye's view.
    float d;
#ifndef TEXT
    if (otherSightEye) {
      uint aw, ah;
      AimDepth.GetDimensions(aw,ah);
      if (!aw && all(abs(mono) < 0.12)) return;
      d = AimDepth.Load(int3(0,0,0));
    } else
#endif
    {
      d = all(tiles>0) ? History.Load(int3((sceneSize/2)/4,0)).z : Depth.Load(int3(sceneSize/2,0));
    }
    float4 clip = float4(0,0,d,1);
    surface = max(0,-dot(wRow,clip)/dot(zRow,clip));
    targetInvZ = 0;
    if (otherSightEye && all(abs(mono) < 0.12)) {
      // The string or the bow can lie in front of the target in just this eye.
      // All triangles of the sight dot test its shared optical axis.
      float2 projected = float2(scale.y*(scale.z-surface),0);
      uint2 pixel = uint2(clamp((projected*float2(.5,-.5)+.5)*sceneSize,0,float2(sceneSize)-1));
      float4 hit = float4(projected,Depth.Load(int3(pixel,0)),1);
      float blocker = -dot(wRow,hit)/dot(zRow,hit);
      // A stale right-eye sample after a turn can also be in front of the
      // current target. Require agreement to within two screen pixels.
      if (abs(scale.y*(blocker-surface))*sceneSize.x > 4) return;
    }
  }
  float invZ = sighting ? targetInvZ : otherSightEye ? surface : surface > targetInvZ ? surface*1.005 : targetInvZ;
#ifdef TEXT
  if (!found) invZ = scale.z;  // no sure depth: on the glass, where the game drew it
#endif
#if defined(ICON) || defined(TEXT)
  // An icon, bar or key plate that belongs to the enemy's badge drawn before it takes the badge's
  // depth, and text takes that of the icon drawn before it, if that is on its left or right above it.
  uint anchorCount;
  Anchors.GetDimensions(anchorCount);
  float nearest = 1e20;
  [loop] for (uint k=0;k<anchorCount;k+=3) {
    float4 anchor = Anchors[k];
    if (anchor.w <= 0) break;
    float2 apart = mono-anchor.xy;
#ifdef TEXT
    float gap = box.x-anchor.x;
    bool beside = (gap > -0.02 && gap < 0.1*size && abs(apart.y) < 0.03*size) ||
                  (abs(apart.x) < 0.07*size && apart.y < 0 && apart.y > -0.1*size);
#else
    bool beside = abs(apart.x) < 0.07 && abs(apart.y) < 0.1;
#endif
    if (beside && abs(nativeInvZ*anchor.w-1) < 0.02 && dot(apart,apart) < nearest) {
      nearest = dot(apart,apart); invZ = anchor.z;
      if (windowed) shift = Anchors[k+2].xy;
    }
  }
#endif
#ifdef CHAIN
  // A part takes the depth of the one drawn before it if the two belong together: the game puts all parts of a group at
  // the same distance on its icon plane. On the HUD everything is at the same distance, and a part that stays leads too.
  bool stays = (hud && (!matched || fixedHud)) || (scale.w == 7 && !matched);
  if (stays && hud) invZ = scale.z;
  uint parts;
  Anchors.GetDimensions(parts);
  // From about w 2 on the game keeps labels at one size on the screen; nearer ones grow. The sign above a shield is the
  // furthest part: 0.103 above the number (recorded), and up to 0.02 more from the number's origin.
  float closest = 1e20, size = hud ? 1 : max(1,2*nativeInvZ);
  [loop] for (uint m=0;m<parts && scale.w >= 4;m+=3) {
    float4 anchor = Anchors[m];
    if (anchor.w <= 0) break;
    float2 apart = abs(mono-anchor.xy);
    bool beside = all(apart < float2(0.07,0.13)*size) || (scale.w == 5 && all(apart < float2(0.15,0.06)));
    if (beside && abs(nativeInvZ*anchor.w-1) < 0.005 && dot(apart,apart) < closest) {
      closest = dot(apart,apart); invZ = anchor.z; stays = false;
    }
  }
#endif
#ifdef RICH
#ifdef CHAIN
  if (alone) {
#else
  if (!hud) {
#endif
#ifndef LEVEL
  // Use the projected local origin of the whole text mesh so every glyph chooses
  // the same preceding icon, even where the lettering crosses a depth edge.
#ifdef CHAIN
  centre = textOrigin(vs,a,b,c,centre);
#else
  float2 u = vs[1].local.xy-vs[0].local.xy, v = vs[2].local.xy-vs[0].local.xy;
  float2 q = -vs[0].local.xy;
  float det = u.x*v.y-u.y*v.x;
  if (abs(det)>1e-10) centre = a+((q.x*v.y-q.y*v.x)*(b-a)+(u.x*q.y-u.y*q.x)*(c-a))/det;
#endif
#endif
  uint count;
  Anchors.GetDimensions(count);
  float best = 1e20;
  float2 label = centre;
  label.x -= scale.x*(scale.z-nativeInvZ);
#ifdef HEAD
  if (part.w == 1) label = gameView(label,nativeInvZ);
  if (windowed) shift = drawnView(label,0).xy-label;
#endif
  [loop] for (uint j=0;j<count;j+=3) {
    float4 anchor = Anchors[j];
    if (anchor.w <= 0) break;
    float2 delta = label-anchor.xy;
    float wDifference = (nativeInvZ*anchor.w-1);
    float dist = dot(delta,delta) + min(0.0025,wDifference*wDifference*0.0004);
    if (dist < best) {
      best=dist; invZ=anchor.z;
#ifdef HEAD
      if (windowed) shift = Anchors[j+2].xy;
#endif
    }
  }
  }
#endif
  [unroll] for (uint i=0;i<3;i++) {
    Vertex v=vs[i];
#ifdef HEAD
    if (windowed) {
      float2 ndc = float2(v.p.x+scale.x*(1-v.p.w*scale.z),v.p.y)/v.p.w;
      if (part.w == 1) ndc = gameView(ndc,1/v.p.w);
      ndc += shift;
      if (!sighting || all(abs(mono) < 0.12)) ndc.x += scale.y*(scale.z-invZ);
      v.p.xy = ndc*v.p.w;
    } else
#endif
#ifdef CHAIN
    if (!stays && (!reticle || all(abs(mono) < 0.12)))
#else
    if (!fixedHud && (!reticle || all(abs(mono) < 0.12)) && (!hud || matched))
#endif
      v.p.x += scale.x*(1-v.p.w*scale.z) + scale.y*v.p.w*(scale.z-invZ);
#ifdef LOGO
    Recorded rec;
    rec.vertex=v;
    // The label reader consumes the first record of each triangle. Keep the
    // actual target and hit in the second record for the lab's depth probe.
    // The third is the way from the game's view to the drawn one, for the label.
#ifdef CHAIN
    float reach = stays && !hud ? 0 : 1/nativeInvZ;  // a text that found nothing leads nothing
    rec.anchor = i==2 ? float4(shift,0,1) : i==1 ? float4(targetInvZ,surface,nativeInvZ,1) : float4(mono,invZ,reach);
#else
    rec.anchor = i==2 ? float4(shift,0,1) : i==1 ? float4(targetInvZ,surface,nativeInvZ,1) : float4(mono,invZ,1/nativeInvZ);
#endif
    outStream.Append(rec);
#else
    outStream.Append(v);
#endif
  }
}
#endif
)";

D3D11_TEXTURE2D_DESC texture_at(ID3D11DeviceContext* ctx, UINT slot) {
  D3D11_TEXTURE2D_DESC desc{};
  ComPtr<ID3D11ShaderResourceView> srv;
  ctx->PSGetShaderResources(slot, 1, &srv);
  if (!srv) return desc;
  ComPtr<ID3D11Resource> resource;
  ComPtr<ID3D11Texture2D> texture;
  srv->GetResource(&resource);
  if (SUCCEEDED(resource.As(&texture))) texture->GetDesc(&desc);
  return desc;
}

bool stream_available(ID3D11DeviceContext* ctx) {
  ID3D11Buffer* bound[4]{};
  ctx->SOGetTargets(4, bound);
  bool free = true;
  for (auto* b : bound)
    if (b) {
      free = false;
      b->Release();
    }
  return free;
}
}  // namespace

void markers_init(ID3D11Device* dev) {
  if constexpr (title::origins) {
    D3D11_TEXTURE2D_DESC pixel{};
    pixel.Width = pixel.Height = pixel.MipLevels = pixel.ArraySize = pixel.SampleDesc.Count = 1;
    pixel.Format = DXGI_FORMAT_R32_FLOAT;
    dev->CreateTexture2D(&pixel, nullptr, &aim_pixel);
    pixel.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (SUCCEEDED(dev->CreateTexture2D(&pixel, nullptr, &aim_reference)))
      dev->CreateShaderResourceView(aim_reference.Get(), nullptr, &aim_view);
  }
  const char* defines[] = {"",
                           "#define PLAIN\n",
                           "#define RICH\n",
                           "#define RICH\n#define LEVEL\n",
                           "#define LOGO\n",
                           "#define LOGO\n#define PLAIN\n",
                           "#define LOGO\n#define ICON\n",
                           "#define LOGO\n#define ICON\n#define PLAIN\n",
                           "#define TEXT\n",
                           "#define TWO_COLORS\n",
                           "#define LOGO\n#define RICH\n",
                           "#define LOGO\n#define TWO_COLORS\n",
                           "#define WORD\n"};
  for (int i = 0; i < LayoutCount; ++i) {
    if (title::origins ? i >= TwoColors && i != Word : i == Icon || i == PlainIcon || i == Text || i == Level || i == Word) continue;
    std::string hlsl = std::string(title::origins ? "#define HEAD\n" : "#define CHAIN\n") + defines[i] + source;
    ComPtr<ID3DBlob> code;
    code.Attach(kernels::compile_code(hlsl.data(), hlsl.size(), "pharos_marker.hlsl", "gs_5_0"));
    if (!code) continue;
    if (i == Logo || i == PlainLogo || i == Icon || i == PlainIcon || i == RichLogo || i == TwoColorsLogo) {
      const D3D11_SO_DECLARATION_ENTRY entry{0, "TEXCOORD", 6, 0, 4, 0};
      const UINT stride = 16;
      dev->CreateGeometryShaderWithStreamOutput(code->GetBufferPointer(), code->GetBufferSize(), &entry, 1, &stride, 1,
                                                0, nullptr, &shaders[i]);
    } else if (i == Word) {
      const D3D11_SO_DECLARATION_ENTRY entry{0, "TEXCOORD", 6, 0, 4, 0};
      const UINT stride = 16;
      dev->CreateGeometryShaderWithStreamOutput(code->GetBufferPointer(), code->GetBufferSize(), &entry, 1, &stride, 1,
                                                D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &shaders[i]);
    } else {
      dev->CreateGeometryShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shaders[i]);
    }
  }
  D3D11_BUFFER_DESC d{};
  d.ByteWidth = kAnchorCount * 16;
  d.BindFlags = D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_SHADER_RESOURCE;
  if (SUCCEEDED(dev->CreateBuffer(&d, nullptr, &anchors))) {
    D3D11_SHADER_RESOURCE_VIEW_DESC view{};
    view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    view.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    view.Buffer.NumElements = kAnchorCount;
    dev->CreateShaderResourceView(anchors.Get(), &view, &anchor_view);
    if (SUCCEEDED(dev->CreateBuffer(&d, nullptr, &icon_anchors)))
      dev->CreateShaderResourceView(icon_anchors.Get(), &view, &icon_anchor_view);
    if (title::origins && SUCCEEDED(dev->CreateBuffer(&d, nullptr, &word)))
      dev->CreateShaderResourceView(word.Get(), &view, &word_view);
    const float zeros[kAnchorCount * 4]{};
    D3D11_SUBRESOURCE_DATA data{zeros, 0, 0};
    d.BindFlags = 0;
    d.Usage = D3D11_USAGE_IMMUTABLE;
    dev->CreateBuffer(&d, &data, &empty_anchors);
  }
  // Capture one labeled logo batch on demand in Quiver's disposable lab.
  if (lab_active() && anchors) {
    d.BindFlags = 0;
    d.Usage = D3D11_USAGE_STAGING;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (SUCCEEDED(dev->CreateBuffer(&d, nullptr, &probe_buffer))) {
      lab_verb("marker", [dev](const std::vector<std::string>&, bool& ok) {
        static std::mutex probe_lock;
        std::lock_guard guard(probe_lock);
        probe_requested.store(true);
        if (!wait_presents(6, 10000)) {
          probe_requested.store(false);
          return lab_error(ok, "no rendered frame");
        }
        if (probe_requested.exchange(false)) return lab_error(ok, "no labeled world icon");
        std::string result;
        if (!on_present([&] {
              ComPtr<ID3D11DeviceContext> ctx;
              dev->GetImmediateContext(&ctx);
              D3D11_MAPPED_SUBRESOURCE m{};
              if (FAILED(ctx->Map(probe_buffer.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
              float* v = static_cast<float*>(m.pData);
              result = "[";
              for (UINT i = 0; i < kAnchorCount && v[4 * i + 3] > 0; i += 3) {
                if (i && i + 3 < kAnchorCount && std::abs(v[4 * i] - v[4 * (i - 3)]) < .0001f &&
                    std::abs(v[4 * i + 1] - v[4 * (i - 3) + 1]) < .0001f)
                  continue;
                char buf[240];
                snprintf(buf, sizeof(buf),
                         "%s{\"xy\":[%.6f,%.6f],\"chosen_inv_z\":%.6f,\"native_w\":%.6f,\"target_inv_z\":%.6f,"
                         "\"surface_inv_z\":%.6f}",
                         i ? "," : "", v[4 * i], v[4 * i + 1], v[4 * i + 2], v[4 * i + 3], v[4 * i + 4], v[4 * i + 5]);
                result += buf;
              }
              result += "]";
              ctx->Unmap(probe_buffer.Get(), 0);
            }) ||
            result.empty())
          return lab_error(ok, "marker readback unavailable");
        return result;
      });
    }
  }
  initialized.store(true, std::memory_order_release);
}

bool panel_begin(ID3D11DeviceContext* ctx, ShaderClass shader, UINT* caption_offset) {
  if (!g_cam_on.load(std::memory_order_relaxed)) return false;
  ComPtr<ID3D11VertexShader> vs;
  ctx->VSGetShader(&vs, nullptr, nullptr);
  const bool intro = shader == ShaderClass::UiTourIntro;
  const auto hash = shader_hash(vs.Get());
  if (!title::origins) {
    if (shader != ShaderClass::UiSprite || hash != 0x76b57ce1598793e5ULL) return false;
    const auto art = texture_at(ctx, 70);
    return art.Usage == D3D11_USAGE_IMMUTABLE && art.MipLevels == 1 &&
           page(art, 1920, 1080, DXGI_FORMAT_BC7_UNORM) &&
           page(texture_at(ctx, 69), 4, 4, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) && !texture_at(ctx, 71).Width &&
           cam_begin_panel(ctx, false, caption_offset);
  }
  if (shader == ShaderClass::UiSprite && hash == 0x12b61097a3a0b0e7ULL) {
    return page(texture_at(ctx, 70), 1920, 1080, DXGI_FORMAT_BC1_UNORM) &&
           page(texture_at(ctx, 71), 128, 128, DXGI_FORMAT_BC1_UNORM) && cam_begin_panel(ctx, true, caption_offset);
  }
  if (hash != (intro ? 0x1664ad3d166a9464ULL : 0xcab2d4126b8ca082ULL)) return false;
  const auto art = texture_at(ctx, 70);
  if (intro) {
    return page(art, 64, 64, DXGI_FORMAT_BC5_UNORM) && page(texture_at(ctx, 71), 64, 32, DXGI_FORMAT_BC4_UNORM) &&
           cam_begin_panel(ctx, false, caption_offset);
  }
  if (art.Usage != D3D11_USAGE_IMMUTABLE || art.MipLevels != 1) return false;
  const bool photo = page(art, 1920, 1080, DXGI_FORMAT_BC1_UNORM);
  const bool menu = page(art, 2048, 1024, DXGI_FORMAT_BC1_UNORM) || page(art, 1920, 1080, DXGI_FORMAT_BC3_UNORM);
  return (photo || menu) && !texture_at(ctx, 71).Width && cam_begin_panel(ctx, menu, caption_offset);
}

MarkerNote markers_last() { return last; }

MarkerDraw markers_begin(ID3D11DeviceContext* ctx, ShaderClass shader) {
  last = {};
  if (!g_cam_on.load(std::memory_order_relaxed) || !config().stereo_markers ||
      !initialized.load(std::memory_order_acquire))
    return MarkerDraw::Game;
  const bool plain = shader == ShaderClass::UiPlain, rich = shader == ShaderClass::UiRichText;
  ComPtr<ID3D11VertexShader> vs;
  ctx->VSGetShader(&vs, nullptr, nullptr);
  const auto hash = shader_hash(vs.Get());
  // Meters and a screen-edge marker's arrow, and the font of its distance.
  const bool hud_art = hash == 0x8495d24fffb60308ULL || hash == 0xd8d8858e469845bcULL;
  // Odyssey's icon sprites use two vertex shaders with the same outputs. Its
  // label font has two vertex permutations with Origins' rich text outputs.
  const bool sprite = title::origins ? hash == 0x12b61097a3a0b0e7ULL
                                     : hash == 0x8040438b60d002e2ULL || hash == 0xc2d0ef4d50bd3bcfULL;
  const bool shape = !title::origins && hash == 0x071ebcc4dbc6e377ULL;  // the same outputs for any mesh
  const bool two_colors = shape || (!title::origins && hash == 0x76b57ce1598793e5ULL);
  const bool rich_vs = title::origins ? hash == 0x6d0fb2ea896797e3ULL || hash == 0xf4b81a7a619bd7b3ULL
                                      : hash == 0xec4421bb1ac101d3ULL || hash == 0x0970382431fed6e6ULL ||
                                            hash == 0xd0a1f52991574ea0ULL;
  if (plain  ? hash != 0xcab2d4126b8ca082ULL
      : rich ? !rich_vs
             : !hud_art && !sprite && !two_colors && hash != 0xb1bcca4dff8812c8ULL)
    return MarkerDraw::Game;
  Layout layout = plain ? Plain : rich ? Rich : Sprite;
  if (two_colors) layout = TwoColors;
  if (hash == 0xf4b81a7a619bd7b3ULL) layout = Level;
  if (!shaders[layout]) return MarkerDraw::Game;
  ComPtr<ID3D11GeometryShader> gs;
  ComPtr<ID3D11ShaderResourceView> depth;
  ComPtr<ID3D11Buffer> cb;
  ctx->GSGetShader(&gs, nullptr, nullptr);
  ctx->GSGetConstantBuffers(12, 1, &cb);
  if (cb) return MarkerDraw::Game;
  ctx->GSGetConstantBuffers(13, 1, &cb);
  ctx->PSGetShaderResources(title::origins ? 28 : 26, 1, &depth);
  if (gs || cb || !depth) return MarkerDraw::Game;
  ID3D11ShaderResourceView* old[4]{};
  ctx->GSGetShaderResources(kFirstMarkerSrv, kMarkerSrvs, old);
  bool occupied = false;
  for (auto* v : old)
    if (v) {
      occupied = true;
      v->Release();
    }
  if (occupied) return MarkerDraw::Game;
  constexpr UINT first_atlas = title::origins ? 70 : 69;
  const auto atlas = texture_at(ctx, first_atlas);
  const bool bracket = sprite && page(atlas, 64, 64, DXGI_FORMAT_BC3_UNORM);
  const bool reticle = title::origins && plain && (page(atlas, 32, 32, DXGI_FORMAT_BC3_UNORM) ||
                                                    page(atlas, 32, 16, DXGI_FORMAT_BC3_UNORM) ||
                                                    page(atlas, 128, 128, DXGI_FORMAT_BC4_UNORM));
  // The bars beside the bow's dot: in every dump they are there only while it is drawn. The dot's picture also makes key plates.
  if (title::origins && plain && page(atlas, 32, 16, DXGI_FORMAT_BC3_UNORM)) g_aim_seen.store(GetTickCount64(), std::memory_order_relaxed);
  const bool badge = marker_badge(plain, atlas);
  const bool label_background = bracket || (sprite && page(atlas, 16, 16, DXGI_FORMAT_BC3_UNORM_SRGB));
  const auto mask = badge || label_background ? texture_at(ctx, first_atlas + 1) : D3D11_TEXTURE2D_DESC{};
  const bool can_record = empty_anchors && anchor_view && stream_available(ctx);
  const bool logo = marker_leads_text(badge, label_background, mask) && shaders[plain ? PlainLogo : Logo] && can_record;
  MarkerGroup::Step group{};
  MarkerRole role = MarkerRole::Ordinary;
  const bool leads = title::origins && can_record && icon_anchor_view && shaders[Icon] && shaders[PlainIcon] && shaders[Text] && shaders[Word] && word_view;
  if (leads && !hud_art)
    role = plain || sprite ? MarkerRole::Icon : MarkerRole::Text;
  if (bracket) role = MarkerRole::Bracket;
  if (logo) role = title::origins && badge ? MarkerRole::Badge : MarkerRole::Logo;
  if (rich) role = layout == Level ? MarkerRole::Level : MarkerRole::Label;
  if (reticle) role = MarkerRole::Reticle;
  // Odyssey draws world icons both with the scene camera and on its flat HUD
  // camera, where the same materials also draw the compass and the panels.
  // The camera decides which role applies (cam_bind_marker).
  if (!title::origins && !rich && !plain) role = odyssey_art(two_colors, atlas, texture_at(ctx, first_atlas + 1));
  if (shape && (role = odyssey_shape(atlas, texture_at(ctx, first_atlas + 1))) == MarkerRole::Ordinary) return MarkerDraw::Game;
  ComPtr<ID3D11Texture2D> aim_source;
  D3D11_BOX center{};
  if (reticle && aim_pixel && aim_view) {
    ComPtr<ID3D11Resource> resource;
    depth->GetResource(&resource);
    D3D11_SHADER_RESOURCE_VIEW_DESC view{};
    depth->GetDesc(&view);
    if (view.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D && view.Format == DXGI_FORMAT_R32_FLOAT &&
        SUCCEEDED(resource.As(&aim_source))) {
      D3D11_TEXTURE2D_DESC desc{};
      aim_source->GetDesc(&desc);
      if (desc.MipLevels == 1 && desc.ArraySize == 1 && !(desc.BindFlags & D3D11_BIND_DEPTH_STENCIL)) {
        const UINT x = desc.Width / 2, y = desc.Height / 2;
        center = {x, y, 0, x + 1, y + 1, 1};
      } else {
        aim_source.Reset();
      }
    }
  }
  int sight_eye = -1;
  const bool chain = !title::origins && can_record && icon_anchor_view && shaders[Logo] && shaders[RichLogo] && shaders[TwoColorsLogo];
  if (!title::origins && (!chain || plain)) return MarkerDraw::Game;  // Odyssey draws no marker with the plain shader
  const bool bound = cam_bind_marker(ctx, role, &group, aim_source.Get() != nullptr, &sight_eye);
  last = {int(role), group};
  if (!bound) return MarkerDraw::Game;
  ID3D11ShaderResourceView* target = nullptr;
  if (sight_eye >= 0 && aim_source) {
    ctx->CopySubresourceRegion(aim_pixel.Get(), 0, 0, 0, 0, aim_source.Get(), 0, &center);
    // Left is rendered first. Right-sight aiming can use its last completed
    // frame only after the game has actually drawn this sight in that eye.
    if (sight_eye == 0 || previous_aim_eye.load(std::memory_order_relaxed) == sight_eye)
      target = aim_view.Get();
  }
  if (group.record != MarkerGroup::Anchor::None) {
    const bool icon = group.record == MarkerGroup::Anchor::Icon;
    layout = !title::origins ? (rich ? RichLogo : two_colors ? TwoColorsLogo : Logo)
             : icon          ? (plain ? PlainIcon : Icon)
             : plain         ? PlainLogo
                             : Logo;
    const auto& records = icon ? icon_anchors : anchors;
    ctx->CopyResource(records.Get(), empty_anchors.Get());
    UINT start = 0;
    ctx->SOSetTargets(1, records.GetAddressOf(), &start);
  }
  const bool text = title::origins && role == MarkerRole::Text;
  if (text) {
    // This draw only measures the word; the second one, after markers_measured, shows it.
    UINT start = 0;
    ctx->CopyResource(word.Get(), empty_anchors.Get());
    ctx->SOSetTargets(1, word.GetAddressOf(), &start);
    layout = Word;
  }
  if (title::origins && rich && probe_requested.exchange(false)) ctx->CopyResource(probe_buffer.Get(), anchors.Get());
  auto history = marker_history_sample(depth.Get());
  ID3D11ShaderResourceView* led = group.read == MarkerGroup::Anchor::Icon    ? icon_anchor_view.Get()
                                  : group.read == MarkerGroup::Anchor::Label ? anchor_view.Get()
                                                                             : nullptr;
  ID3D11ShaderResourceView* views[] = {target, history.Get(), led, depth.Get()};
  ctx->GSSetShader(shaders[layout].Get(), nullptr, 0);
  ctx->GSSetShaderResources(kFirstMarkerSrv, kMarkerSrvs, views + (kFirstMarkerSrv - 124));
  return text ? MarkerDraw::Measure : group.record != MarkerGroup::Anchor::None ? MarkerDraw::RecordLogo : MarkerDraw::Shift;
}

MarkerDraw markers_measured(ID3D11DeviceContext* ctx) {
  ctx->SOSetTargets(0, nullptr, nullptr);
  ctx->GSSetShader(shaders[Text].Get(), nullptr, 0);
  ctx->GSSetShaderResources(kFirstMarkerSrv, 1, word_view.GetAddressOf());
  return MarkerDraw::Shift;
}

void markers_note_aim_draw(int eye) {
  captured_aim_eye.store(eye, std::memory_order_relaxed);
}

void markers_save_aim_depth(ID3D11DeviceContext* ctx, int eye) {
  const int captured = eye == 0 ? captured_aim_eye.load(std::memory_order_relaxed) :
                                  captured_aim_eye.exchange(-1, std::memory_order_relaxed);
  if (captured == eye) ctx->CopyResource(aim_reference.Get(), aim_pixel.Get());
  if (eye == 1) previous_aim_eye.store(captured, std::memory_order_relaxed);
}

void markers_reset_aim_depth() {
  captured_aim_eye.store(-1, std::memory_order_relaxed);
  previous_aim_eye.store(-1, std::memory_order_relaxed);
}

void markers_end(ID3D11DeviceContext* ctx, MarkerDraw draw) {
  if (draw == MarkerDraw::Game) return;
  if (draw == MarkerDraw::RecordLogo) {
    ctx->SOSetTargets(0, nullptr, nullptr);
    // Odyssey's parts record in turns into the two.
    if (!title::origins && probe_requested.exchange(false))
      ctx->CopyResource(probe_buffer.Get(), last.step.record == MarkerGroup::Anchor::Icon ? icon_anchors.Get() : anchors.Get());
  }
  ID3D11ShaderResourceView* views[4]{};
  ID3D11Buffer* cb[2]{};
  ctx->GSSetShader(nullptr, nullptr, 0);
  ctx->GSSetShaderResources(kFirstMarkerSrv, kMarkerSrvs, views);
  ctx->GSSetConstantBuffers(12, 2, cb);
}
}  // namespace aco

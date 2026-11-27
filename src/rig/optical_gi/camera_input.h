#pragma once
#include "rig/capture.h"
#include "rig/lighting.h"
#include <bit>
#include <cmath>
#include <cstdint>

namespace aco::rig::optical_gi {
template<class Input>
bool set_cameras(Input& input,const LightingCamera& source,const View& view) {
  auto focal=[](float v){return std::isfinite(v) && v>.01f && v<100.f;};
  auto position=[](Vec p) {
    return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z) &&
           std::abs(p.x)<1.e7f && std::abs(p.y)<1.e7f && std::abs(p.z)<1.e7f;
  };
  if (!position(source.position) || !position(view.pose.p) || !view.pose.q.unit() ||
      !focal(source.sx) || !focal(source.sy) || !focal(view.sx) || !focal(view.sy)) return false;
  for (auto a:source.axis) if (!(std::abs(a.dot(a)-1)<.003f)) return false;
  if (!(source.axis[0].cross(source.axis[1]).dot(source.axis[2])>.997f)) return false;
  auto set=[&](unsigned i,Vec v,float w) {
    input.rows[i][0]=std::bit_cast<uint32_t>(v.x);
    input.rows[i][1]=std::bit_cast<uint32_t>(v.y);
    input.rows[i][2]=std::bit_cast<uint32_t>(v.z);
    input.rows[i][3]=std::bit_cast<uint32_t>(w);
  };
  set(426,source.position,source.sx);
  set(427,source.axis[2]*(-1),source.sy);
  set(428,view.pose.p,view.sx);
  set(429,view.pose.q.rotate({0,0,1}),view.sy);
  return true;
}
}

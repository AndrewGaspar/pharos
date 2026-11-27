#pragma once
#include <d3d11.h>

#include <cstdint>
#include <functional>

#include "rig/pose.h"

namespace aco::rig {
void register_anchor(const char* name, Anchor reader);
bool armed();
bool expanded_main_visibility();
bool expand_main_planes(float planes[6][4]);
bool visibility_probe();
bool cluster_visibility_probe();
bool terrain_visibility_probe();
bool cpu_occlusion_probe();
bool water_visibility_probe();
bool terrain_tile_visibility_probe();
bool sector_visibility();
bool splash_visibility();
uint64_t visibility_lens_revision();
bool shadow_visibility_probe();
bool shadow_caster_probe();
bool native_visibility();
struct VisibilityPlan;
bool native_visibility_plan(const float stock[6][4], float z_near, float z_far, VisibilityPlan& out);
void poll();
void abort_capture(const char* reason);
void scene_color(ID3D11DeviceContext* ctx);
void capture(ID3D11DeviceContext* ctx, const std::function<void()>& replay, const char* unavailable, uint64_t recorder_serial);

enum class Slot {
  Main,
  Screen,
  Instance,
  ViewProjection,
  ScreenToWorld,
  EyePosition,
  CloudProjection,
  CurrentFrameBlend,
  AmbientOcclusion,
  RayTopLeft,
  RayRight,
  RayUp
};
struct View {
  Pose pose;
  float sx, sy;  // projection scales = reciprocal tangent of half the field of view
};
const View* replay_view();
void project(Slot kind, void* data, const View& view, float depth_a, float depth_b);
}  // namespace aco::rig

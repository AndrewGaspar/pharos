#include "rig/capture.h"
#include "rig/clouds.h"
#include "rig/local_lights.h"
#include "rig/optical_gi/frame.h"
#include "rig/ring.h"
#include "rig/visibility.h"

#include <wrl/client.h>
#include <fcntl.h>
#include <io.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core/d3d11_title.h"
#include "core/lab.h"
#include "core/log.h"

namespace aco::rig {
namespace {
using Microsoft::WRL::ComPtr;
using File = std::unique_ptr<FILE, decltype(&fclose)>;
using Clock = std::chrono::steady_clock;
struct Ray {
  uint32_t view;
  float u, v;
};
struct Pixel {
  uint32_t index;
  float u, v;
};
struct Camera {
  View local;
  std::vector<Pixel> pixels;
};
enum CaptureFlag : unsigned {
  Capturing = 1, ExpandMainVisibility = 2, IgnoreHzbReadback = 4, NativeVisibility = 8,
  AllClusterFaces = 16, TerrainVisibility = 32, IgnoreCpuOcclusion = 64,
  WaterVisibility = 128, ObserveShadowVisibility = 256, ExtendShadowCasters = 512,
  TerrainTileVisibility = 1024, SectorVisibility = 2048, SplashVisibility = 4096
};
struct Session {
  std::wstring dir;
  unsigned flags = Capturing;
  clouds::Selection cloud_selection;
  local_lights::Selection light_selection;
  optical_gi::Selection gi_selection;
  float visibility_metres = 24.f;
  Anchor read = nullptr;
  unsigned hz = 0, count = 0, stride = 0, shutter = 0, paced = 0, tick = 0, warm = 8;
  Pose mount{};
  Quat previous{};
  Vec previous_position{};
  float turn_limit = 0, speed_limit = 0;
  std::vector<Camera> cameras;
  std::vector<float> luminance;
  bool native_rgb = false;
  uint32_t width = 0, height = 0;
  std::vector<uint16_t> rgba;
  File output{nullptr, fclose};
  std::unique_ptr<RingWriter> ring;
  bool write(const void* data, size_t bytes) {
    return ring ? ring->write(data, bytes) : fwrite(data, 1, bytes, output.get()) == bytes;
  }
  Clock::time_point start;
};
Session run;
std::map<std::string, Anchor> anchors;
std::atomic<unsigned> active_flags{0};
std::mutex visibility_lock;
VisibilityCorners visibility_corners{};
std::array<View, 32> world_lenses{};
unsigned world_lens_count{};
std::atomic<uint64_t> lens_revision{};
thread_local const View* current_view = nullptr;
std::mutex color_lock;
ComPtr<ID3D11Texture2D> color, staging;
ComPtr<ID3D11RenderTargetView> clear_target;
bool finite_pose(const Pose& p) { return p.q.unit() && std::isfinite(p.p.dot(p.p)); }
bool read_pose(FILE* f, Pose& p) {
  return fscanf(f, "%f%f%f%f%f%f%f", &p.p.x, &p.p.y, &p.p.z, &p.q.v.x, &p.q.v.y, &p.q.v.z, &p.q.w) == 7 &&
         finite_pose(p);
}
void finish(const char* status) {
  if (run.light_selection.enabled || run.gi_selection.enabled) observe_lighting_camera(false);
  if (run.cloud_selection.enabled) clouds::set_session(false);
  if (run.gi_selection.enabled) optical_gi::stop();
  if (run.light_selection.enabled) local_lights::set_session(false);
  active_flags.store(0, std::memory_order_release);
  {
    std::lock_guard lock(visibility_lock);
    lens_revision.fetch_add(1, std::memory_order_release);
    visibility_corners.count = 0;
    world_lens_count = 0;
  }
  if (run.output && fclose(run.output.release()) != 0) status = "output close failed";
  std::wstring tmp = run.dir + L"\\status.tmp";
  if (File f{_wfopen(tmp.c_str(), L"w"), fclose}) fprintf(f.get(), "%s\n", status);
  MoveFileExW(tmp.c_str(), (run.dir + L"\\status").c_str(), MOVEFILE_REPLACE_EXISTING);
  ACO_LOG("rig: %s at tick %u", status, run.tick);
  std::lock_guard lock(color_lock);
  color.Reset();
  staging.Reset();
  clear_target.Reset();
  run = Session{};
}
bool configure_visibility(FILE* f) {
  char features[96]{}, range[32]{}, extra{};
  const int fields = fscanf(f, "%95s %31s %c", features, range, &extra);
  if (fields < 1 || fields > 2 || ferror(f)) return false;
  char* p = features;
  do {
    char* next = strchr(p, '+');
    if (next) *next++ = 0;
    unsigned flag;
    if (!strcmp(p, "cpu")) flag = ExpandMainVisibility;
    else if (!strcmp(p, "hzb")) flag = IgnoreHzbReadback;
    else if (!strcmp(p, "clusters")) flag = AllClusterFaces;
    else if (!strcmp(p, "terrain")) flag = TerrainVisibility;
    else if (!strcmp(p, "terrain-tiles")) flag = TerrainTileVisibility;
    else if (!strcmp(p, "splash-bounds") && title::origins) flag = SplashVisibility;
    else if (!strcmp(p, "sector-box")) flag = SectorVisibility;
    else if (!strcmp(p, "occlusion")) flag = IgnoreCpuOcclusion;
    else if (!strcmp(p, "water")) flag = WaterVisibility;
    else if (!strcmp(p, "shadow-read")) flag = ObserveShadowVisibility;
    else if (!strcmp(p, "shadow-casters")) flag = ExtendShadowCasters;
    else return false;
    if (run.flags & flag) return false;
    run.flags |= flag;
    p = next;
  } while (p);
  constexpr unsigned native_only = IgnoreCpuOcclusion | WaterVisibility | ObserveShadowVisibility |
                                   ExtendShadowCasters | TerrainTileVisibility | SectorVisibility | SplashVisibility;
  if ((run.flags & native_only) && (fields != 2 || strcmp(range, "native"))) return false;
  if (fields == 1) return true;
  if (!(run.flags & ExpandMainVisibility)) return false;
  if (!strcmp(range, "native")) {
    run.flags |= NativeVisibility;
    return true;
  }
  char* end;
  float metres = strtof(range, &end);
  if (*end || !(metres >= 1.f && metres <= 128.f)) return false;
  run.visibility_metres = metres;
  return true;
}
bool configure() {
  File visibility{_wfopen((run.dir + L"\\visibility").c_str(), L"r"), fclose};
  if (visibility ? !configure_visibility(visibility.get()) : errno != ENOENT) return false;
  File f{_wfopen((run.dir + L"\\config").c_str(), L"r"), fclose};
  char name[64]{}, magic[32]{};
  unsigned views = 0, pixels = 0;
  if (!f || fscanf(f.get(), "%31s%63s%u%u%u%u%u%u%u", magic, name, &run.hz, &run.count, &run.stride, &run.shutter,
                   &run.paced, &views, &pixels) != 9)
    return false;
  const std::string protocol(magic);
  bool bounded = protocol == "PHAROS_RIG_2" || protocol == "PHAROS_RIG_RING_2";
  run.native_rgb = protocol == "PHAROS_RGB_RING_1";
  bool streamed = run.native_rgb || protocol == "PHAROS_RIG_RING_1" || protocol == "PHAROS_RIG_RING_2";
  if (!bounded && !streamed && protocol != "PHAROS_RIG_1") return false;
  auto anchor = anchors.find(name);
  if (anchor == anchors.end() || !run.hz || run.hz > 10000 || !run.count || !run.stride || !run.shutter ||
      run.shutter > run.stride || !views || views > 32 || pixels > 8000000 ||
      (run.native_rgb ? (views != 1 || pixels != 0) : !pixels) ||
      !read_pose(f.get(), run.mount))
    return false;
  File sky{_wfopen((run.dir + L"\\direct-clouds").c_str(), L"r"), fclose};
  if (sky ? (!title::origins || !clouds::read_selection(sky.get(), views, run.cloud_selection)) : errno != ENOENT)
    return false;
  File light{_wfopen((run.dir + L"\\local-lights").c_str(), L"r"), fclose};
  if (light ? (!title::origins || !local_lights::read_selection(light.get(), views, run.light_selection)) : errno != ENOENT)
    return false;
  File gi{_wfopen((run.dir + L"\\optical-gi").c_str(), L"r"), fclose};
  if (gi ? (!title::origins || !optical_gi::read_selection(gi.get(),views,run.gi_selection)) : errno != ENOENT)
    return false;
  run.read = anchor->second;
  run.cameras.resize(views);
  for (auto& camera : run.cameras) {
    auto& v = camera.local;
    if (!read_pose(f.get(), v.pose) || fscanf(f.get(), "%f%f", &v.sx, &v.sy) != 2 ||
        !(v.sx > 0 && v.sx < 100 && v.sy > 0 && v.sy < 100))
      return false;
  }
  int limit = fscanf(f.get(), "%f", &run.turn_limit);
  if (limit == 0 || !(run.turn_limit >= 0 && run.turn_limit <= 36000)) return false;
  if (bounded && (fscanf(f.get(), "%f", &run.speed_limit) != 1 || !std::isfinite(run.speed_limit) ||
                  run.speed_limit < 0))
    return false;
  if (run.native_rgb) {
    run.ring = RingWriter::open(run.dir + L"\\capture.ring");
    return run.ring && run.write("PHARRGB1", 8);
  }
  File rays{_wfopen((run.dir + L"\\rays").c_str(), L"rb"), fclose};
  run.luminance.resize(pixels);
  for (unsigned i = 0; i < pixels; ++i) {
    Ray r;
    if (!rays || fread(&r, sizeof(r), 1, rays.get()) != 1 || r.view >= views ||
        !(r.u >= 0 && r.u <= 1 && r.v >= 0 && r.v <= 1))
      return false;
    run.cameras[r.view].pixels.push_back({i, r.u, r.v});
  }
  if (fgetc(rays.get()) != EOF) return false;
  if (streamed) {
    run.ring = RingWriter::open(run.dir + L"\\capture.ring");
    return run.ring && run.write("PHARRIG1", 8);
  }
  // CREATE_NEW reserves a session directory against accidental reuse.
  HANDLE handle = CreateFileW((run.dir + L"\\capture.bin").c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                              CREATE_NEW, 0, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return false;
  int fd = _open_osfhandle(reinterpret_cast<intptr_t>(handle), _O_BINARY | _O_WRONLY);
  if (fd < 0) {
    CloseHandle(handle);
    return false;
  }
  run.output.reset(_fdopen(fd, "wb"));
  if (!run.output) _close(fd);
  return run.output && fwrite("PHARRIG1", 1, 8, run.output.get()) == 8;
}
bool mounted_body(Pose& body) {
  Pose anchor;
  if (!run.read(anchor)) return false;
  if (run.tick && run.turn_limit)
    anchor.q = limit_turn(run.previous, anchor.q, run.turn_limit * 0.01745329252f / run.hz);
  run.previous = anchor.q;
  body = anchor * run.mount;
  if (run.tick && run.speed_limit > 0)
    body.p = limit_translation(run.previous_position, body.p, run.speed_limit / run.hz);
  run.previous_position = body.p;
  return true;
}
void publish_visibility(const Pose* body) {
  VisibilityCorners next{};
  next.axial_metres = run.visibility_metres;
  std::lock_guard lock(visibility_lock);
  world_lens_count = 0;
  if (body && finite_pose(*body))
    for (const auto& camera : run.cameras) {
      const View& view = camera.local;
      View world{*body * view.pose, view.sx, view.sy};
      if (run.flags & NativeVisibility) world_lenses[world_lens_count++] = world;
      else next.add(world.pose, world.sx, world.sy);
    }
  visibility_corners = next;
  lens_revision.fetch_add(1, std::memory_order_release);
}
float half(uint16_t h) {
  static const auto lookup = [] {
    std::vector<float> a(65536);
    for (unsigned i = 0; i < 32768; ++i) {
      int exponent = i >> 10;
      a[i] = exponent == 31
                 ? 0.f
                 : std::ldexp(float((i & 1023) + (exponent ? 1024 : 0)), exponent ? exponent - 25 : -24);
    }
    return a;
  }();
  return lookup[h];
}
bool sample(ID3D11DeviceContext* ctx, const Camera& camera, ID3D11Texture2D* tex, ID3D11Texture2D* cpu) {
  D3D11_TEXTURE2D_DESC d{};
  tex->GetDesc(&d);
  ctx->CopyResource(cpu, tex);
  D3D11_MAPPED_SUBRESOURCE m{};
  if (FAILED(ctx->Map(cpu, 0, D3D11_MAP_READ, 0, &m))) return false;
  auto data = static_cast<const uint8_t*>(m.pData);
  bool copied = *reinterpret_cast<const uint16_t*>(data) != 0xfbff;  // sentinel cleared before replay
  if (run.native_rgb) {
    if (copied) {
      run.width = d.Width;
      run.height = d.Height;
      const size_t row_values = size_t(d.Width) * 4;
      run.rgba.resize(row_values * d.Height);
      for (unsigned y = 0; y < d.Height; ++y)
        std::memcpy(run.rgba.data() + y * row_values, data + y * size_t(m.RowPitch), row_values * sizeof(uint16_t));
    }
    ctx->Unmap(cpu, 0);
    return copied;
  }
  auto lum = [&](unsigned x, unsigned y) {
    auto p = reinterpret_cast<const uint16_t*>(data + y * m.RowPitch) + 4 * x;
    return .2126f * half(p[0]) + .7152f * half(p[1]) + .0722f * half(p[2]);
  };
  if (copied)
    for (const auto& pix : camera.pixels) {
      float x = std::clamp(pix.u * d.Width - .5f, 0.f, float(d.Width - 1));
      float y = std::clamp(pix.v * d.Height - .5f, 0.f, float(d.Height - 1));
      auto ix = unsigned(x), iy = unsigned(y);
      auto jx = std::min(ix + 1, d.Width - 1), jy = std::min(iy + 1, d.Height - 1);
      float a = x - ix, b = y - iy;
      run.luminance[pix.index] =
          (1 - b) * ((1 - a) * lum(ix, iy) + a * lum(jx, iy)) + b * ((1 - a) * lum(ix, jy) + a * lum(jx, jy));
    }
  ctx->Unmap(cpu, 0);
  return copied;
}
}  // namespace
void register_anchor(const char* name, Anchor reader) { anchors[name] = reader; }
bool armed() { return active_flags.load(std::memory_order_acquire) & Capturing; }
bool expanded_main_visibility() { return active_flags.load(std::memory_order_acquire) & ExpandMainVisibility; }
bool expand_main_planes(float planes[6][4]) {
  std::lock_guard lock(visibility_lock);
  return expanded_main_visibility() && visibility_corners.expand(planes);
}
bool visibility_probe() { return active_flags.load(std::memory_order_acquire) & IgnoreHzbReadback; }
bool cluster_visibility_probe() { return active_flags.load(std::memory_order_acquire) & AllClusterFaces; }
bool terrain_visibility_probe() { return active_flags.load(std::memory_order_acquire) & TerrainVisibility; }
bool cpu_occlusion_probe() { return active_flags.load(std::memory_order_acquire) & IgnoreCpuOcclusion; }
bool water_visibility_probe() { return active_flags.load(std::memory_order_acquire) & WaterVisibility; }
bool splash_visibility() { return active_flags.load(std::memory_order_acquire) & SplashVisibility; }
uint64_t visibility_lens_revision() { return lens_revision.load(std::memory_order_acquire); }
bool sector_visibility() { return active_flags.load(std::memory_order_acquire) & SectorVisibility; }
bool terrain_tile_visibility_probe() { return active_flags.load(std::memory_order_acquire) & TerrainTileVisibility; }
bool shadow_visibility_probe() {
  return active_flags.load(std::memory_order_acquire) & (ObserveShadowVisibility | ExtendShadowCasters);
}
bool shadow_caster_probe() { return active_flags.load(std::memory_order_acquire) & ExtendShadowCasters; }
bool native_visibility() { return active_flags.load(std::memory_order_acquire) & NativeVisibility; }
bool native_visibility_plan(const float stock[6][4], float z_near, float z_far, VisibilityPlan& out) {
  std::lock_guard lock(visibility_lock);
  if (!native_visibility() || !world_lens_count) return false;
  out.count = 0;
  memcpy(out.gameplay.planes, stock, sizeof(out.gameplay.planes));
  memcpy(out.bounds, stock, sizeof(out.bounds));
  for (unsigned i = 0; i < world_lens_count; ++i) {
    const View& v = world_lenses[i];
    if (!out.add(v.pose, v.sx, v.sy, z_near, z_far)) return false;
  }
  return true;
}
const View* replay_view() { return current_view; }
void abort_capture(const char* reason) {
  if (armed()) finish(reason);
}
void poll() {
  static unsigned counter = 0;
  if (armed() || !lab_active() || ++counter % 8) return;
  auto path = out_dir() + L"\\rig.request";
  if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
  File f{_wfopen(path.c_str(), L"r"), fclose};
  if (!f) return;
  char id[65]{};
  bool valid = fscanf(f.get(), "%64[a-zA-Z0-9_-]", id) == 1;
  f.reset();
  DeleteFileW(path.c_str());
  if (!valid) return;
  std::string name(id);
  run.dir = out_dir() + L"\\" + std::wstring(name.begin(), name.end());
  if (GetFileAttributesW((run.dir + L"\\status").c_str()) != INVALID_FILE_ATTRIBUTES) {
    ACO_LOG("rig: session %s has already finished", id);
    run = Session{};
    return;
  }
  if (!configure()) {
    finish("invalid configuration, existing capture, or unsupported anchor");
    return;
  }
  if (run.cloud_selection.enabled) clouds::set_session(true);
  if (run.light_selection.enabled || run.gi_selection.enabled) observe_lighting_camera(true);
  if (run.light_selection.enabled) local_lights::set_session(true);
  active_flags.store(run.flags, std::memory_order_release);
  if (run.flags != Capturing)
    ACO_LOG("rig: %s visibility experiment cpu=%d hzb=%d clusters=%d native=%d terrain=%d occlusion=%d "
            "water=%d shadow_read=%d shadow_casters=%d terrain_tiles=%d sector_box=%d bounded_m=%g", id,
            expanded_main_visibility(), visibility_probe(), cluster_visibility_probe(), native_visibility(),
            terrain_visibility_probe(), cpu_occlusion_probe(), water_visibility_probe(), shadow_visibility_probe(),
            shadow_caster_probe(), terrain_tile_visibility_probe(), sector_visibility(), run.visibility_metres);
  ACO_LOG("rig: armed %s, %zu views, %u ticks at %u Hz", id, run.cameras.size(), run.count, run.hz);
}
void scene_color(ID3D11DeviceContext* ctx) {
  ComPtr<ID3D11ShaderResourceView> srv;
  ctx->PSGetShaderResources(title::texture0, 1, &srv);
  if (!srv) return;
  ComPtr<ID3D11Resource> src;
  srv->GetResource(&src);
  ComPtr<ID3D11Texture2D> texture;
  if (FAILED(src.As(&texture))) return;
  D3D11_TEXTURE2D_DESC d{};
  texture->GetDesc(&d);
  if (d.Format != DXGI_FORMAT_R16G16B16A16_FLOAT || d.SampleDesc.Count != 1 || d.MipLevels != 1 ||
      d.ArraySize != 1)
    return;
  std::lock_guard lock(color_lock);
  if (!armed()) return;
  if (!color) {
    ComPtr<ID3D11Device> dev;
    ctx->GetDevice(&dev);
    d.MiscFlags = 0;
    d.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &color))) return;
    if (FAILED(dev->CreateRenderTargetView(color.Get(), nullptr, &clear_target))) {
      color.Reset();
      return;
    }
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &staging))) {
      color.Reset();
      clear_target.Reset();
      return;
    }
  }
  D3D11_TEXTURE2D_DESC stored{};
  color->GetDesc(&stored);
  if (stored.Width == d.Width && stored.Height == d.Height) ctx->CopyResource(color.Get(), texture.Get());
}
void capture(ID3D11DeviceContext* ctx, const std::function<void()>& replay, const char* unavailable, uint64_t recorder_serial) {
  if (run.ring && run.ring->cancelled()) {
    finish("stream reader disconnected");
    return;
  }
  if (run.warm) {
    if (run.warm==8 && run.gi_selection.enabled && !optical_gi::open(ctx,run.gi_selection.only ? 1u : unsigned(run.cameras.size()))) { finish("optical GI setup failed");return; }
    if (expanded_main_visibility()) {
      Pose body;
      publish_visibility(mounted_body(body) ? &body : nullptr);
    }
    --run.warm;
    return;
  }
  Pose body;
  if (!mounted_body(body)) {
    finish("face anchor unavailable");
    return;
  }
  if (expanded_main_visibility()) publish_visibility(&body);
  if (!run.tick) run.start = Clock::now();
  bool image = run.tick % run.stride < run.shutter;
  if (image) {
    if (unavailable) {
      finish(unavailable);
      return;
    }
    ComPtr<ID3D11Texture2D> tex, cpu;
    ComPtr<ID3D11RenderTargetView> target;
    {
      std::lock_guard lock(color_lock);
      tex = color;
      cpu = staging;
      target = clear_target;
    }
    if (!tex || !cpu || !target) {
      finish("HDR scene unavailable");
      return;
    }
    optical_gi::Frame gi(ctx,run.tick,recorder_serial,run.gi_selection.enabled);
    local_lights::Frame lights(run.light_selection.enabled);
    if (!lights.begin(ctx)) {
      finish("native local-light grid unavailable");
      return;
    }
    for (const auto& cam : run.cameras) {
      View v = cam.local;
      v.pose = body * v.pose;
      const float clear[4] = {-65504, -65504, -65504, -65504};
      ctx->ClearRenderTargetView(target.Get(), clear);
      const unsigned index = unsigned(&cam - run.cameras.data());
      bool direct = run.cloud_selection.includes(index);
      if (!lights.select(v, run.light_selection.includes(index))) {
        finish("optical local-light projection invalid");
        return;
      }
      gi.select(index,v,run.gi_selection.includes(index));
      if (direct) clouds::begin_view(true);
      current_view = &v;
      replay();
      current_view = nullptr;
      gi.finish_lens();
      if (!lights.complete()) {
        finish("incomplete native local-light grid");
        return;
      }
      if (direct) {
        if (const char* failure = clouds::finish_view()) {
          finish(failure);
          return;
        }
      }
      if (!sample(ctx, cam, tex.Get(), cpu.Get())) {
        finish("HDR pass missing from replay");
        return;
      }
    }
    gi.finish();
  }
  auto write_image = [&]() {
    if (run.native_rgb)
      return run.write(&run.width, 4) && run.write(&run.height, 4) &&
             run.write(run.rgba.data(), sizeof(uint16_t) * run.rgba.size());
    return run.write(run.luminance.data(), sizeof(float) * run.luminance.size());
  };
  static_assert(sizeof(body) == 28);
  if (!run.write(&run.tick, 4) || !run.write(&body, sizeof(body)) ||
      (image && !write_image()) ||
      (run.output && fflush(run.output.get()) != 0)) {
    finish("capture write failed");
    return;
  }
  if (++run.tick == run.count) {
    finish("ok");
    return;
  }
  if (run.paced) {
    auto until = run.start + std::chrono::microseconds(1000000LL * run.tick / run.hz);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(until - Clock::now()).count();
    if (ms > 0) Sleep(static_cast<DWORD>(ms));
  }
}
}  // namespace aco::rig

// core/last_step.h on a real D3D11 device without a game (last_step_test.sh). Each "frame" makes the steps Pharos makes.
//   run     60 frames; one dispatch keeps the GPU busy for about a second; the log must name it. Then the CPU stops for
//           700 ms, and for 3.5 s, inside a step. Last, the cost of a frame's steps.
//   kill    frames, then the process ends itself in the middle of a right eye, as a killed game would
//   after   one frame: the log must tell the end of the run before
#include <d3dcompiler.h>
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>

#include "core/config.h"
#include "core/last_step.h"
#include "core/log.h"

namespace aco {
Config g_config;
const Config& config() { return g_config; }
}  // namespace aco
using namespace aco;

static ID3D11Device* dev;
static ID3D11DeviceContext* imm;
static ID3D11ComputeShader* work;
static ID3D11Buffer *cb, *out, *back;
static ID3D11UnorderedAccessView* uav;
static double ms() {
  LARGE_INTEGER t, f;
  QueryPerformanceCounter(&t), QueryPerformanceFrequency(&f);
  return 1000. * double(t.QuadPart) / double(f.QuadPart);
}
static void burn(unsigned rounds) {
  const UINT n[4] = {rounds};
  imm->UpdateSubresource(cb, 0, nullptr, n, 0, 0);
  imm->CSSetShader(work, nullptr, 0), imm->CSSetConstantBuffers(0, 1, &cb), imm->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
  imm->Dispatch(64, 64, 1);
}
static void wait_gpu() {
  D3D11_MAPPED_SUBRESOURCE m;
  imm->CopyResource(back, out), imm->Map(back, 0, D3D11_MAP_READ, 0, &m), imm->Unmap(back, 0);
}
enum class Fault { none, busy_gpu, pause, long_pause, die };
static void frame(Fault fault = Fault::none, unsigned rounds = 0) {
  for (unsigned i = 64; i <= 640; i += 64) last_step(Step::left_calls, i, imm);
  last_step(Step::upscale, 0, imm), burn(1), last_step(Step::upscaled, 0, imm);
  last_step_present_begin(imm);
  last_step(Step::eyes_begin, 651, imm), last_step(Step::left_kept, 0, imm), last_step(Step::replay, 651, imm);
  for (unsigned i = 64; i < 651; i += 64) {
    last_step(Step::replay_calls, i, imm);
    burn(1);
    if (i == 320 && fault == Fault::busy_gpu) burn(rounds);
    if (i == 384 && fault == Fault::die) TerminateProcess(GetCurrentProcess(), 9);
    if (i == 448 && fault == Fault::pause) Sleep(700);
    if (i == 448 && fault == Fault::long_pause) Sleep(3500);
  }
  last_step(Step::right_kept, 0, imm), last_step(Step::compose, 0, imm), last_step(Step::eyes_done, 0, imm);
  last_step_head({0, 0x1234560, {-.0315f, .01f, .62f}, {.0315f, .01f, .62f}, {.2f, .05f, .1f}, {.01f, 0, 1, 1}, .02f, 4.1f, 1});
  last_step(Step::real_present, 0, imm);
  imm->Flush();
  last_step_present_end();
}

int main(int argc, char** argv) {
  const std::string what = argc > 1 ? argv[1] : "run";
  log_init(L"last-step-test.log");
  g_config.debug_gpu_steps = true;
  const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
  if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &imm)))
    return puts("no device"), 1;
  const char hlsl[] =
      "cbuffer C:register(b0){uint n;} RWBuffer<uint> o:register(u0);"
      "[numthreads(8,8,1)] void main(uint3 t:SV_DispatchThreadID){uint v=t.x*7919+t.y;"
      "[loop] for(uint i=0;i<n*64;++i) v=v*1664525+1013904223+(v>>7); o[t.x&255]=v;}";
  ID3DBlob *code = nullptr, *errors = nullptr;
  if (FAILED(D3DCompile(hlsl, sizeof(hlsl) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors)))
    return puts(errors ? static_cast<char*>(errors->GetBufferPointer()) : "compile"), 1;
  dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &work);
  D3D11_BUFFER_DESC d{16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
  dev->CreateBuffer(&d, nullptr, &cb);
  d = {1024, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, 0, 0};
  dev->CreateBuffer(&d, nullptr, &out);
  d = {1024, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
  dev->CreateBuffer(&d, nullptr, &back);
  D3D11_UNORDERED_ACCESS_VIEW_DESC u{DXGI_FORMAT_R32_UINT, D3D11_UAV_DIMENSION_BUFFER, {}};
  u.Buffer.NumElements = 256;
  dev->CreateUnorderedAccessView(out, &u, &uav);

  if (what == "after") return frame(), last_step_shutdown(), 0;
  if (what == "kill") {
    for (int i = 0; i < 20; ++i) frame();
    // A game that hangs is killed while no Present comes: let the watcher see it first.
    if (argc > 2) last_step(Step::sleep, 77), Sleep(800), TerminateProcess(GetCurrentProcess(), 9);
    frame(Fault::die);
  }
  for (int i = 0; i < 30; ++i) frame();
  wait_gpu();
  // How many rounds last about 0.9 s on this GPU, never more than twice that: found from short ones.
  unsigned rounds = 16;
  double took = 0;
  while (took < 60 && rounds < 1u << 24) {
    rounds *= 2;
    const double t = ms();
    burn(rounds), wait_gpu();
    took = ms() - t;
  }
  rounds = unsigned(rounds * 900. / took);
  printf("busy for about 900 ms: %u rounds\n", rounds);
  frame(), wait_gpu();
  frame(Fault::busy_gpu, rounds);
  Sleep(600);  // the render thread waits for the GPU in some driver call, then goes on: the steps are read there
  last_step_present_begin(imm);
  wait_gpu();
  last_step_present_end();
  frame(Fault::pause), frame(Fault::long_pause), wait_gpu();
  for (bool gpu : {false, true}) {
    g_config.debug_gpu_steps = gpu;
    frame();
    const double t = ms();
    for (int i = 0; i < 30000; ++i) last_step(Step::replay_calls, i, imm);
    printf("a frame's 30 steps, GPU timestamps %s: %.1f us\n", gpu ? "on" : "off", (ms() - t) * 1000 / 1000);
  }
  last_step_shutdown();
  return 0;
}

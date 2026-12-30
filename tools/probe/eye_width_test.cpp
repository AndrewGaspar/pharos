// tools/lab/eye-width-test: src/stereo/eye_width.cpp on the game's own instructions, without the game. The start and end of the
// camera builder and the fog's aspect are read from ACOrigins.exe into empty memory at their places; what lies between them, and
// the function that writes the rects, are replaced by ours.
#include <windows.h>

#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

static uint8_t* g_image = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(0x240000000), 0x5000000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
static HMODULE image_here(const wchar_t*) { return reinterpret_cast<HMODULE>(g_image); }
#define GetModuleHandleW image_here
#include "../../src/stereo/eye_width.cpp"
#undef GetModuleHandleW

static aco::EyeSize g_size = aco::EyeSize::window;
static uintptr_t g_copy = 0, g_original = 0;
namespace aco {
EyeSize stereo_eye_size() { return g_size; }
uintptr_t head_camera_original(uintptr_t c) { return c == g_copy ? g_original : c; }
bool lab_active() { return false; }
void lab_verb(const std::string&, LabVerb) {}
void logf(const char* f, ...) {
  va_list v;
  va_start(v, f);
  vprintf(f, v), puts("");
  va_end(v);
}
}  // namespace aco

static int g_bad = 0;
static void expect(bool ok, const char* what) { printf("%s %s\n", ok ? "ok  " : "FAIL", what), g_bad += !ok; }

static float g_w = 2562, g_h = 1440;
// In place of 0xa8eec0: the rects and the scale, as it writes them. Its other arguments aren't used here.
static uint64_t rects(uint8_t*, void*, void*, void*, float* output, float* render, float* scale) {
  output[0] = output[1] = render[0] = render[1] = 0;
  output[2] = 3840, output[3] = 2160, render[2] = g_w, render[3] = g_h;
  scale[0] = g_w / 3840, scale[1] = g_h / 2160;
  return 0x1122334455667788;
}

static std::vector<uint8_t> g_exe;
static void take(uint32_t from, uint32_t to) {
  auto u32 = [&](size_t i) { uint32_t v; memcpy(&v, &g_exe[i], 4); return v; };
  auto u16 = [&](size_t i) { uint16_t v; memcpy(&v, &g_exe[i], 2); return v; };
  const size_t pe = u32(0x3c), table = pe + 24 + u16(pe + 20);
  for (int i = 0; i < u16(pe + 6); ++i) {
    const size_t s = table + 40 * i;
    if (from >= u32(s + 12) && to <= u32(s + 12) + u32(s + 16)) return void(memcpy(g_image + from, &g_exe[u32(s + 20) + from - u32(s + 12)], to - from));
  }
  printf("FAIL %x is in no section of the file\n", from), exit(1);
}
static void jump(uint32_t at, const void* to) {  // jmp [rip]; address
  const uint8_t code[6] = {0xff, 0x25};
  memcpy(g_image + at, code, 6), memcpy(g_image + at + 6, &to, 8);
}

// Runs the builder with known values in the registers a function must keep, and returns whether they are still there.
extern "C" uint64_t run_builder(void* camera, void* function, uint64_t* kept);
asm(R"(
.globl run_builder
run_builder:
  push rbx
  push rbp
  push rsi
  push rdi
  push r12
  push r13
  push r14
  push r15
  sub rsp, 0x58
  movaps [rsp+0x20], xmm6
  movaps [rsp+0x30], xmm7
  movaps [rsp+0x40], xmm8
  mov [rsp+0x50], r8
  mov ebx, 0x101
  mov ebp, 0x102
  mov esi, 0x103
  mov edi, 0x104
  mov r12d, 0x105
  mov r13d, 0x106
  mov r14d, 0x107
  mov r15d, 0x108
  movq xmm6, rbx
  movq xmm7, rbp
  movq xmm8, rsi
  mov rax, rdx
  mov rdx, rcx
  call rax
  mov r8, [rsp+0x50]
  mov [r8], rbx
  mov [r8+8], rbp
  mov [r8+16], rsi
  mov [r8+24], rdi
  mov [r8+32], r12
  mov [r8+40], r13
  mov [r8+48], r14
  mov [r8+56], r15
  movq [r8+64], xmm6
  movq [r8+72], xmm7
  movq [r8+80], xmm8
  movaps xmm6, [rsp+0x20]
  movaps xmm7, [rsp+0x30]
  movaps xmm8, [rsp+0x40]
  add rsp, 0x58
  pop r15
  pop r14
  pop r13
  pop r12
  pop rdi
  pop rsi
  pop rbp
  pop rbx
  ret
)");

alignas(16) static uint8_t g_cameras[3][0x800];
static float& field(int c, int at) { return *reinterpret_cast<float*>(g_cameras[c] + at); }
static bool build(int c) {
  uint64_t kept[11] = {};
  const uint64_t r = run_builder(g_cameras[c], g_image + 0xa8f4a0, kept);
  const uint64_t want[11] = {0x101, 0x102, 0x103, 0x104, 0x105, 0x106, 0x107, 0x108, 0x101, 0x102, 0x103};
  return !memcmp(kept, want, sizeof want) && r == 0x1122334455667788;
}
static float aspect(int c) {  // the fog's
  float x;
  asm volatile("call rdx" : "=Yz"(x) : "a"(g_cameras[c]), "d"(g_image + 0x170a2f7) : "xmm1", "xmm3", "memory");
  return x;
}

int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  std::ifstream f(argc > 1 ? argv[1] : "", std::ios::binary);
  g_exe.assign(std::istreambuf_iterator<char>(f), {});
  if (g_exe.size() < 0x1000) return printf("FAIL no %s\n", argc > 1 ? argv[1] : "file named"), 1;
  auto fill = [] {
    take(0xa8f4a0, 0xa8f4f6);  // the start, up to the first choice
    g_image[0xa8f4f6] = 0xe9;  // jmp a8f61e: the last call's arguments, the call and the end
    const int32_t rest = 0xa8f61e - 0xa8f4fb;
    memcpy(g_image + 0xa8f4f7, &rest, 4);
    take(0xa8f61e, 0xa8f727);
    jump(0xa8eec0, reinterpret_cast<void*>(rects));
    take(0x170a2f7, 0x170a30a);
    g_image[0x170a30a] = 0xc3;
  };
  static uintptr_t list[2] = {uintptr_t(g_cameras[0]), uintptr_t(g_cameras[1])}, root[8] = {};
  root[3] = uintptr_t(list), root[4] = 2u << 17;
  *reinterpret_cast<uintptr_t**>(g_image + 0x49af518) = root;

  fill();
  expect(build(0) && field(0, 0x2bc) == 2562, "the game's own code runs here");
  field(0, 0x304) = 3840.f / 2160;
  const float game = aspect(0);
  expect(std::fabs(game - 2562.f / 1440) < 1e-5f, "the fog's aspect from the render size");

  g_image[0x170a305] ^= 1;
  aco::eye_width_init();
  expect(!aco::eye_width_ready() && g_image[0xa8f6f7] == 0x4c && build(0), "one place differs: neither is changed");
  fill();
  aco::eye_width_init();
  expect(aco::eye_width_ready() && g_image[0xa8f6f7] == 0xe8, "both are changed");
  expect(std::fabs(aspect(0) - game) < .002f, "whole eyes: the fog's aspect stays");
  expect(build(0) && field(0, 0x2bc) == 2562 && field(0, 0x2c0) == 1440, "window: the whole width");
  g_size = aco::EyeSize::half;
  expect(build(0) && field(0, 0x2bc) == 2562, "half: not halved here");
  g_size = aco::EyeSize::width;
  expect(build(0) && field(0, 0x2bc) == 1282 && field(0, 0x2c0) == 1440, "width: half the width, the whole height");
  expect(field(0, 0x298) == 1282.f / 3840 && field(0, 0x29c) == 1440.f / 2160 && field(0, 0x2cc) == 3840, "width: the ratio follows, the output stays");
  expect(std::fabs(aspect(0) - 3840.f / 2160) < 1e-5f, "width: the fog keeps the picture's aspect");
  expect(build(0) && field(0, 0x2bc) == 1282, "built again: not halved twice");
  expect(build(1) && field(1, 0x2bc) == 2562, "another camera: the whole width");
  g_copy = uintptr_t(g_cameras[2]), g_original = uintptr_t(g_cameras[0]);
  expect(build(2) && field(2, 0x2bc) == 1282, "the head window's copy of the main camera: half the width");
  root[4] = 0;
  expect(build(0) && field(0, 0x2bc) == 2562, "no cameras in the world: left alone");
  *reinterpret_cast<uintptr_t**>(g_image + 0x49af518) = nullptr;
  expect(build(0) && field(0, 0x2bc) == 2562, "no world: left alone");
  g_size = aco::EyeSize::window;
  expect(build(2) && field(2, 0x2bc) == 2562, "window again: the whole width");
  return printf("%s\n", g_bad ? "FAILED" : "PASSED"), g_bad != 0;
}

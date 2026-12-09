// Offline fixture for a stock/corrected pair of real clustered-light captures.
// Run from the fixture directory (see docs/SENSOR_RIG.md); reads and compares the native compute outputs.
#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
using Buffer = ComPtr<ID3D11Buffer>;
using Shader = ComPtr<ID3D11ComputeShader>;
struct Vec4 {
  float x, y, z, w;
};
struct Common {
  Vec4 lo, hi;
  uint32_t width, height, width_height, depth;
  uint32_t num, packets, pad[2]{};
};
struct Typed {
  Buffer buffer;
  ComPtr<ID3D11ShaderResourceView> input;
  ComPtr<ID3D11UnorderedAccessView> output;
};

static ComPtr<ID3D11Device> device;
static ComPtr<ID3D11DeviceContext> context;
void check(HRESULT r, const char* api) {
  if (FAILED(r)) {
    std::fprintf(stderr, "%s failed %08lx\n", api, r);
    std::exit(2);
  }
}
#define TRY(expr) check((expr), #expr)
Buffer buffer(unsigned n, unsigned bind, const void* init = nullptr) {
  D3D11_BUFFER_DESC d{};
  d.ByteWidth = n;
  d.BindFlags = bind;
  D3D11_SUBRESOURCE_DATA data{};
  data.pSysMem = init;
  Buffer out;
  TRY(device->CreateBuffer(&d, init ? &data : nullptr, &out));
  return out;
}
Typed typed(unsigned n, unsigned stride, DXGI_FORMAT fmt) {
  Typed out;
  out.buffer = buffer(n * stride, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
  D3D11_SHADER_RESOURCE_VIEW_DESC s{};
  s.Format = fmt;
  s.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
  s.Buffer.NumElements = n;
  TRY(device->CreateShaderResourceView(out.buffer.Get(), &s, &out.input));
  D3D11_UNORDERED_ACCESS_VIEW_DESC u{};
  u.Format = fmt;
  u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
  u.Buffer.NumElements = n;
  TRY(device->CreateUnorderedAccessView(out.buffer.Get(), &u, &out.output));
  return out;
}
Shader load(const char* file) {
  std::ifstream f(file, std::ios::binary);
  std::vector<char> bytes{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
  if (bytes.empty()) {
    std::fprintf(stderr, "missing %s\n", file);
    std::exit(2);
  }
  Shader s;
  TRY(device->CreateComputeShader(bytes.data(), bytes.size(), nullptr, &s));
  return s;
}
template <typename T>
std::vector<T> read(const Buffer& input) {
  D3D11_BUFFER_DESC d{};
  input->GetDesc(&d);
  d.BindFlags = 0;
  d.Usage = D3D11_USAGE_STAGING;
  d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  Buffer staging;
  TRY(device->CreateBuffer(&d, nullptr, &staging));
  context->CopyResource(staging.Get(), input.Get());
  D3D11_MAPPED_SUBRESOURCE m{};
  TRY(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m));
  const T* a = static_cast<const T*>(m.pData);
  std::vector<T> result(a, a + d.ByteWidth / sizeof(T));
  context->Unmap(staging.Get(), 0);
  return result;
}

#include <cstdarg>

#include "rig/capture.h"
#include "rig/local_lights.h"
namespace L = aco::rig::local_lights;
using aco::rig::LightingCamera;
using aco::rig::Pose;
using aco::rig::View;
static const View* optical;
static LightingCamera source_camera{};
namespace aco {
void logf(const char* s, ...) {
  va_list ap;
  va_start(ap, s);
  vprintf(s, ap);
  va_end(ap);
  putchar('\n');
}
}  // namespace aco
namespace aco::rig {
const View* replay_view() { return optical; }
}  // namespace aco::rig
bool L::game_camera(LightingCamera& out) {
  out = source_camera;
  return true;
}
static const unsigned sizes[] = {8192, 491520, 15360, 983040, 4, 3932160};
static const DXGI_FORMAT formats[] = {DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R16G16_UINT,
                                      DXGI_FORMAT_R16_UINT, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT};
std::vector<unsigned char> file(std::string path, unsigned expected) {
  std::ifstream f(path, std::ios::binary);
  std::vector<unsigned char> data{std::istreambuf_iterator<char>(f), {}};
  if (data.size() != expected) {
    printf("failed %s size %zu expected %u\n", path.c_str(), data.size(), expected);
    exit(20);
  }
  return data;
}
template <typename T>
T record(std::string path) {
  T x;
  auto b = file(path, sizeof(x));
  memcpy(&x, b.data(), sizeof(x));
  return x;
}
void extended(Typed& t) {
  D3D11_SHADER_RESOURCE_VIEW_DESC d{};
  t.input->GetDesc(&d);
  d.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
  d.BufferEx.Flags = 0;
  t.input.Reset();
  TRY(device->CreateShaderResourceView(t.buffer.Get(), &d, &t.input));
}
void dump(const char* prefix, const char* suf, const Buffer& b) {
  auto d = read<unsigned char>(b);
  std::ofstream os(std::string(prefix) + suf, std::ios::binary);
  os.write(reinterpret_cast<char*>(d.data()), d.size());
}
// Compare light IDs, independent of the scheduling order of the native atomic compact pass.
std::vector<uint64_t> membership(const std::vector<uint16_t>& hi, const std::vector<uint16_t>& indices,
                                 const std::vector<uint32_t>& bits, unsigned count, unsigned n) {
  if (n > 64) std::exit(26);  // The archived fixture stores its expected memberships in one uint64_t per cell.
  std::vector<uint64_t> result(count * 64);
  for (unsigned cell = 0; cell < count; ++cell) {
    const unsigned lights = hi.at(cell * 2), base = hi.at(cell * 2 + 1), packets = (lights + 31) / 32;
    if (lights > n) std::exit(27);
    for (unsigned slot = 0; slot < lights; ++slot) {
      const unsigned id = indices.at(base * 32 + slot);
      if (id >= n) std::exit(28);
      for (unsigned sub = 0; sub < 64; ++sub)
        if (bits.at(base * 64 + sub * packets + slot / 32) & (1u << (slot % 32)))
          result[cell * 64 + sub] |= uint64_t(1) << id;
    }
  }
  return result;
}
template <typename T>
std::vector<T> binary_values(const std::string& path, unsigned bytes) {
  auto raw = file(path, bytes);
  std::vector<T> values(bytes / sizeof(T));
  memcpy(values.data(), raw.data(), bytes);
  return values;
}
int main() {
  TRY(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr,
                        &context));
  const char* names[] = {"db32bfef736a3a64.cs.dxbc", "c22a912e5a2cd603.cs.dxbc", "31d87bf6cdc86811.cs.dxbc",
                         "079206897e92653b.cs.dxbc", "8426d95568fad918.cs.dxbc"};
  Shader cs[5];
  L::Pass p[5];
  for (unsigned i = 0; i < 5; ++i) {
    cs[i] = load(names[i]);
    p[i] = L::pass(strtoull(names[i], nullptr, 16));
  }
  auto c5 = record<Common>("cb5.bin");
  auto c8 = file("cb8.bin", 65536);
  auto coarse = file("cb7coarse.bin", 32), fine = file("cb7fine.bin", 32);
  auto names67 = file("t67.bin", 106496);
  Buffer cb5 = buffer(64, D3D11_BIND_CONSTANT_BUFFER, &c5), cb8 = buffer(65536, D3D11_BIND_CONSTANT_BUFFER, c8.data());
  Buffer cb70 = buffer(32, D3D11_BIND_CONSTANT_BUFFER, coarse.data()),
         cb71 = buffer(32, D3D11_BIND_CONSTANT_BUFFER, fine.data());
  source_camera = record<LightingCamera>("game.bin");
  View v = record<View>("optic.bin");
  Typed g[6];
  for (unsigned i = 0; i < 6; ++i) {
    unsigned st = i == 3 ? 2 : 4;
    g[i] = typed(sizes[i] / st, st, formats[i]);
  }
  auto lights = typed(names67.size() / 4, 4, DXGI_FORMAT_R32_UINT);
  extended(g[0]);
  extended(g[2]);
  extended(lights);
  L::set_session(true);
  ComPtr<ID3D11DeviceContext> def;
  TRY(device->CreateDeferredContext(0, &def));
  ID3D11ShaderResourceView* srvs[] = {g[2].input.Get(), g[5].input.Get(), g[3].input.Get(), lights.input.Get()};
  def->CSSetShaderResources(64, 4, srvs);
  def->CSSetShader(cs[4].Get(), nullptr, 0);
  L::observe(def.Get(), p[4], 1, 1, 1);
  ComPtr<ID3D11CommandList> classify;
  TRY(def->FinishCommandList(FALSE, &classify));
  const unsigned zeros[4]{}, high = c5.width_height * c5.depth;
  const unsigned gx[] = {(c5.depth * c5.packets + 127) / 128, (high * c5.packets + 127) / 128, (high + 127) / 128,
                         c5.width};
  auto native_grid = [&](int skip) {
    context->ClearState();
    for (auto& x : g) context->ClearUnorderedAccessViewUint(x.output.Get(), zeros);
    for (unsigned i = 0; i < 4; ++i) {
      if (int(i) == skip) continue;
      context->CSSetShader(cs[i].Get(), nullptr, 0);
      ID3D11Buffer* cc[] = {cb5.Get(), nullptr, i == 3 ? cb71.Get() : cb70.Get(), cb8.Get()};
      context->CSSetConstantBuffers(5, 4, cc);
      ID3D11ShaderResourceView* inputs[] = {i == 1   ? g[0].input.Get()
                                            : i == 2 ? g[1].input.Get()
                                            : i == 3 ? g[2].input.Get()
                                                     : nullptr,
                                            i == 3 ? g[3].input.Get() : nullptr};
      context->CSSetShaderResources(99, 2, inputs);
      ID3D11UnorderedAccessView* outputs[] = {g[i == 3 ? 5 : i].output.Get(), i == 2 ? g[3].output.Get() : nullptr,
                                              i == 2 ? g[4].output.Get() : nullptr};
      context->CSSetUnorderedAccessViews(1, 3, outputs, nullptr);
      auto x = gx[i], y = i == 3 ? c5.height : 1, z = i == 3 ? (c5.depth + 1) / 2 : 1;
      L::observe(context.Get(), p[i], x, y, z);
      auto dispatch = [&] { context->Dispatch(x, y, z); };
      if (!L::issue(context.Get(), p[i], x, y, z, dispatch)) dispatch();
      ID3D11Buffer* bound = nullptr;
      context->CSGetConstantBuffers(8, 1, &bound);
      if (bound != cb8.Get()) exit(21);
      bound->Release();
      ID3D11UnorderedAccessView* clear[3]{};
      context->CSSetUnorderedAccessViews(1, 3, clear, nullptr);
    }
    context->ExecuteCommandList(classify.Get(), FALSE);
  };
  std::vector<uint64_t> expected[2];
  for (unsigned j = 0; j < 2; ++j) {
    std::string base = j ? "expected-corrected" : "expected-stock";
    expected[j] = membership(binary_values<uint16_t>(base + "64.bin", sizes[2]),
                             binary_values<uint16_t>(base + "66.bin", sizes[3]),
                             binary_values<uint32_t>(base + "65.bin", sizes[5]), high, c5.num);
  }
  if (expected[0] == expected[1]) {
    puts("fixture contains no optical intervention");
    return 29;
  }
  std::array<std::vector<unsigned char>, 6> prior;
  for (unsigned mode = 0; mode < 3; ++mode) {
    const char* labels[] = {"stock", "corrected", "restored", "foreign", "interrupted"};
    if (mode == 1) std::fill(names67.begin(), names67.end(), 0);
    context->UpdateSubresource(lights.buffer.Get(), 0, nullptr, names67.data(), 0, 0);
    native_grid(-1);
    for (unsigned i = 0; i < 6; ++i) prior[i] = read<unsigned char>(g[i].buffer);
    {
      L::Frame scope(true);
      if (!scope.begin(context.Get())) {
        puts("failed begin");
        return 22;
      }
      for (unsigned face = 0; face < (mode ? 1u : 3u); ++face) {
        if (!scope.select(v, face == 1 || mode)) {
          puts("failed select");
          return 23;
        }
        optical = &v;
        native_grid(mode == 2 ? 3 : -1);
        optical = nullptr;
        if (scope.complete() != (mode != 2)) {
          puts("failed order handling");
          return 24;
        }
        const char* tag = labels[mode ? 2 + mode : face];
        if (mode != 2) {
          dump(tag, "64.bin", g[2].buffer);
          dump(tag, "65.bin", g[5].buffer);
          dump(tag, "66.bin", g[3].buffer);
          const auto actual = membership(read<uint16_t>(g[2].buffer), read<uint16_t>(g[3].buffer),
                                         read<uint32_t>(g[5].buffer), high, c5.num);
          const bool corrected = mode == 0 && face == 1;
          const auto& wanted = expected[corrected ? 1 : 0];
          unsigned mismatch = 0;
          for (size_t k = 0; k < wanted.size(); ++k) mismatch += wanted[k] != actual[k];
          // The lab's ordinary eye frame is fitted to the archived physical light centres with sub-mm RMS.
          // Only a handful of grazing cells should differ from the live diagnostic's unrounded camera.
          printf("%s: %u of %zu fine memberships differ from expected native result\n", tag, mismatch, wanted.size());
          if (mismatch > (corrected ? 8u : 0u)) return 30;
        }
      }
    }
    for (unsigned i = 0; i < 6; ++i)
      if (prior[i] != read<unsigned char>(g[i].buffer)) {
        printf("failed native grid restore mode=%u slot=%u\n", mode, i);
        return 25;
      }
  }
  L::set_session(false);
  puts("passed exact restore of six ordinary buffers, native CB bindings, incomplete replay rejection");
  return 0;
}

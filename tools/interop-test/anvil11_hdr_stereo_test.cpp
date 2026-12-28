// Disposable D3D11 flip chain. The output receipt is synthetic even when Present succeeds.
#include "ports/anvil11_hdr_stereo.h"
#include "ports/anvil11_hdr_native_eyes.h"
#include "ports/anvil11_hdr_gaslight_modes.h"
#include "ports/anvil11_hdr_layout.h"
#include "ports/anvil11_hdr_runtime_shaders.h"
#include "ports/anvil11_hdr_sr_shaders.h"
#include "ports/anvil11_stereo_camera.h"

#include <d3dcompiler.h>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace {
using Microsoft::WRL::ComPtr;
using namespace anvil11::hdr;

constexpr UINT kWidth = 48, kHeight = 28;
using Pixel = std::array<uint16_t, 4>;
using Eye = std::array<Pixel, kWidth * kHeight>;

void require(bool okay, const char* check) {
  if (okay) return;
  std::fprintf(stderr, "FAIL: %s\n", check);
  std::exit(1);
}

void check_gaslight_modes() {
  const auto mode_bytes = kGaslightModeSignature;
  auto output_bytes = kGaslightOutputSignature;
  require(gaslight_mode_caller(0x1d35bde, mode_bytes, output_bytes), "witnessed live Gaslight mode caller");
  require(!gaslight_mode_caller(0x1d35bdf, mode_bytes, output_bytes), "neighboring return address must fail closed");
  require(!gaslight_mode_caller(0x1d35ac0, mode_bytes, output_bytes), "count-only return address must fail closed");
  auto changed_call = mode_bytes;
  changed_call[0x1d35bda - kGaslightModeStart + 3] = 0x38;
  require(!gaslight_mode_caller(kGaslightModeReturn, changed_call, output_bytes), "changed virtual slot must fail closed");
  output_bytes[8] = 0xb0;
  require(!gaslight_mode_caller(kGaslightModeReturn, mode_bytes, output_bytes), "archived nonmatching output stack layout rejected");
  const auto mode = [](UINT width, UINT height, UINT rate, UINT denominator) {
    return DXGI_MODE_DESC{width, height, {rate, denominator}, DXGI_FORMAT_R8G8B8A8_UNORM,
                          DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED, DXGI_MODE_SCALING_UNSPECIFIED};
  };
  const std::array original{mode(1280, 720, 60, 1), mode(1920, 1080, 60000, 1000), mode(2560, 1080, 60, 1),
                            mode(3840, 1080, 60000, 1000), mode(2560, 1440, 60, 1)};
  auto adjusted = original;
  require(fit_gaslight_headless_modes(adjusted, kNativeSbsOutput) &&
          !std::memcmp(&adjusted[2], &original[1], sizeof(DXGI_MODE_DESC)), "present one 1080p eye at the alternate slot");
  for (size_t i : {0u, 1u, 3u, 4u})
    require(!std::memcmp(&adjusted[i], &original[i], sizeof(DXGI_MODE_DESC)), "preserve unrelated physical modes and timing");
  adjusted = original;
  require(!fit_gaslight_headless_modes(adjusted, {2560, 720}) &&
          !std::memcmp(adjusted.data(), original.data(), sizeof(original)), "leave the verified 720p route alone");
  adjusted[1].RefreshRate = {120, 1};
  require(!fit_gaslight_headless_modes(adjusted, kNativeSbsOutput) && adjusted[2].Width == 2560,
          "require a real matching 60 Hz eye mode");
  adjusted = original;
  adjusted[3].Width = 3440;
  require(!fit_gaslight_headless_modes(adjusted, kNativeSbsOutput) && adjusted[2].Width == 2560,
          "require the true full-width carrier in the mode list");
  // Without HDR: any refresh rate, and only the widths between one eye and the whole display.
  std::array stream{mode(1920, 800, 90, 1), mode(1920, 1080, 90, 1), mode(2560, 1080, 90, 1),
                    mode(2560, 1080, 60, 1), mode(2560, 1440, 90, 1), mode(3840, 1080, 90, 1)};
  const auto stream_before = stream;
  require(fit_gaslight_stream_modes(std::span<DXGI_MODE_DESC>(stream), kNativeSbsOutput) == 2 &&
          stream[2].Width == 1920 && stream[2].RefreshRate.Numerator == 90 && stream[3].Width == 1920,
          "ultrawide modes of the eye's height become the eye, with their own refresh rate");
  for (size_t i : {0u, 1u, 4u, 5u})
    require(!std::memcmp(&stream[i], &stream_before[i], sizeof(DXGI_MODE_DESC)), "other stream modes unchanged");
  stream = stream_before;
  stream[1].Width = 1680;
  require(!fit_gaslight_stream_modes(std::span<DXGI_MODE_DESC>(stream), kNativeSbsOutput) && stream[2].Width == 2560,
          "no eye mode in the list: leave it alone");
  std::puts("Gaslight mode-fit exact, physical modes preserved, wrong output/timing rejected");
}

void check_runtime_shaders(ID3D11Device* device) {
  struct Program {
    const char* source;
    const char* entry;
    const char* name;
    bool vertex = false;
  };
  const auto scaled = std::string(kComposeShader) + kScaleShader;
  const Program programs[]{
      {kVertex, "fullScreenVS", "fullscreen", true},
      {kComposeShader, "composeWorld", "mono world"},
      {kComposeShader, "paperWhiteOnly", "mono paper white"},
      {scaled.c_str(), "paperWhiteScaled", "scaled paper white"},
      {scaled.c_str(), "stockScaled", "scaled stock"},
      {kWideMonoShader, "main", "native stereo mono fallback"},
      {kStreamMonoShader, "main", "Quiver stereo mono fallback"},
      {kSrSceneShaders, "prefilter", "SR prefilter"},
      {kSrSceneShaders, "prepareGainGuide", "SR gain guide"},
      {kSrSceneShaders, "presentOutput", "SR present"},
      {kSrSceneShaders, "presentSpatialHud", "SR spatial HUD"},
      {kSrSceneShaders, "worldScRgb", "FG scRGB export"},
      {kSrSceneShaders, "generatedScRgb", "FG scRGB output"},
      {kSrSceneShaders, "generatedSpatialHud", "FG spatial HUD"},
  };
  const HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
  require(compiler, "load runtime d3dcompiler_47.dll");
  const auto compile = reinterpret_cast<decltype(&D3DCompile)>(reinterpret_cast<void*>(GetProcAddress(compiler, "D3DCompile")));
  require(compile, "load runtime D3DCompile entry point");
  for (const auto& program : programs) {
    const char* target = program.vertex ? "vs_5_0" : "ps_5_0";
    ComPtr<ID3DBlob> code, errors;
    const auto hr = compile(program.source, std::strlen(program.source), nullptr, nullptr, nullptr,
                            program.entry, target, 0, 0, &code, &errors);
    if (FAILED(hr) && errors)
      std::fprintf(stderr, "%s: %.*s\n", program.name, int(errors->GetBufferSize()), static_cast<const char*>(errors->GetBufferPointer()));
    require(SUCCEEDED(hr) && code, program.name);
    if (program.vertex) {
      ComPtr<ID3D11VertexShader> shader;
      require(device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader) == S_OK, program.name);
    } else {
      ComPtr<ID3D11PixelShader> shader;
      require(device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader) == S_OK, program.name);
    }
    std::printf("d3dcompiler_47: %s / %s passed\n", program.name, program.entry);
  }
  FreeLibrary(compiler);
}

Eye eye(UINT x, uint16_t peak) {
  Eye pixels{};
  pixels.fill({0x3400, 0x3800, 0x3600, 0});
  pixels[0] = {0xb000, 0x8000, 0x3800, 0x3c00};
  for (UINT y = 13; y < 24; ++y)
    for (UINT col = x; col < x + 12; ++col)
      pixels[y * kWidth + col] = {peak, peak, peak, 0};
  for (UINT y = 2; y < 11; ++y)
    for (UINT col = 8; col < 18; ++col)
      pixels[y * kWidth + col] = {0x4113, 0x4113, 0x4113, 0x3c00}; // 203-nit paper white
  return pixels;
}

ComPtr<ID3D11Texture2D> texture(ID3D11Device* device, const Pixel* pixels, UINT width, UINT height) {
  const D3D11_TEXTURE2D_DESC desc{width, height, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                {1, 0}, D3D11_USAGE_DEFAULT, 0, 0, 0};
  const D3D11_SUBRESOURCE_DATA init{pixels, UINT(width * sizeof(Pixel)), 0};
  ComPtr<ID3D11Texture2D> image;
  require(SUCCEEDED(device->CreateTexture2D(&desc, &init, &image)), "eye texture");
  return image;
}

ComPtr<ID3D11Texture2D> texture(ID3D11Device* device, const Eye& pixels) {
  return texture(device, pixels.data(), kWidth, kHeight);
}

FrameReceipt native_scene(FrameKey key, uintptr_t base) {
  FrameReceipt f{};
  f.key = key;
  f.game_buffer = base + 1;
  f.linear_sidecar = base + 2;
  f.tone = {key, base + 3, base + 4};
  f.grade = {key, f.tone.target, base + 5};
  f.grade_copy = {key, f.grade.target, f.tone.target};
  f.hud = {key, base + 6, f.tone.target};
  f.final_copy = {key, f.tone.target, f.game_buffer};
  return f;
}

void check_eye_graphs(ID3D11Texture2D* left, ID3D11Texture2D* right) {
  NativeEyeGraph graph;
  const FrameKey frame{3, 37};
  constexpr uint64_t serial = 41;
  graph.frame = native_scene(frame, 10);
  graph.recorder_serial = serial;
  graph.linear = left;
  graph.frame.linear_sidecar = reinterpret_cast<uintptr_t>(left);
  auto original = graph.start_replay();
  require(original.qualified_path(frame, serial) == FramePath::hdr_world && original.linear.Get() == left,
          "left keeps its own exposure texture and signed receipt");
  require(graph.frame.key == frame && graph.frame.game_buffer == original.frame.game_buffer && !graph.linear &&
          graph.qualified_path(frame, serial) == FramePath::stock, "right starts with a clean graph on the same logical target");
  graph.frame = native_scene(frame, 50);
  graph.frame.game_buffer = graph.frame.final_copy.target = original.frame.game_buffer;
  graph.recorder_serial = serial + 1;
  graph.linear = right;
  graph.frame.linear_sidecar = reinterpret_cast<uintptr_t>(right);
  require(graph.qualified_path(frame, serial) == FramePath::stock, "reject another recorder's right exposure and graph");
  graph.recorder_serial = serial;
  require(graph.qualified_path(frame, serial) == FramePath::hdr_world && graph.linear.Get() == right &&
          graph.frame.tone.target != original.frame.tone.target, "right accepts only its own exact complete frame");
  graph = std::move(original);
  require(graph.qualified_path(frame, serial) == FramePath::hdr_world && graph.linear.Get() == left,
          "mono graph restores the left exposure identity");
  graph.begin({4, 1}, graph.frame.game_buffer);
  require(graph.qualified_path(frame, serial) == FramePath::stock, "old recorder serial cannot survive a new epoch");
}

void check_camera(const char* path, unsigned bytes) {
  using anvil11::stereo_camera::Camera;
  Camera native{};
  std::ifstream input(path, std::ios::binary);
  require(input.read(reinterpret_cast<char*>(native.data()), bytes) && input.peek() == EOF, "exact archived camera block");
  const auto w = unsigned(std::lround(1.0f / native[32][0])), h = unsigned(std::lround(1.0f / native[32][1]));
  auto left = native, right = native, zero = native;
  using anvil11::stereo_camera::reproject;
  require(reproject(left, bytes, w, h, -0.032f, 4) && reproject(right, bytes, w, h, 0.032f, 4),
          "native camera archive produces distinct optical sources");
  require(reproject(zero, bytes, w, h, 0, 4) && !std::memcmp(zero.data(), native.data(), bytes), "zero separation is bit exact");
  const std::array<float, 4> near_point{native[2][3] - native[2][2], native[3][3] - native[3][2],
                                       native[4][3] - native[4][2], 1};
  const auto projected_x = [&](const Camera& eye) {
    double x = 0, weight = 0;
    for (unsigned i = 0; i != near_point.size(); ++i) {
      x += double(eye[14][i]) * near_point[i];
      weight += double(eye[17][i]) * near_point[i];
    }
    return w * (x / weight + 1) / 2;
  };
  const double separation = std::hypot(left[0][0] - right[0][0], left[0][1] - right[0][1], left[0][2] - right[0][2]);
  const double disparity = projected_x(left) - projected_x(right);
  require(std::abs(separation - 0.064) < 0.0001 && disparity > 1, "eye centers and signed near disparity");
  std::printf("%s: %u bytes, %ux%u, separation %.6f m, near disparity +%.3f px, zero exact\n", path, bytes, w, h, separation, disparity);
}

bool exact_eyes(const StereoPresent& present, const Eye& left, const Eye& right) {
  if (!present.images) return false;
  const auto& v = *present.images;
  if (v[0].size() != sizeof(left) || v[1].size() != sizeof(right) || v[2].size() != sizeof(left) + sizeof(right) ||
      std::memcmp(v[0].data(), left.data(), sizeof(left)) || std::memcmp(v[1].data(), right.data(), sizeof(right)))
    return false;
  const auto& first = present.swapped ? right : left;
  const auto& second = present.swapped ? left : right;
  for (UINT y = 0; y < kHeight; ++y) {
    const size_t row = kWidth * sizeof(Pixel);
    const auto* packed = v[2].data() + y * 2 * row;
    if (std::memcmp(packed, first.data() + y * kWidth, row) || std::memcmp(packed + row, second.data() + y * kWidth, row))
      return false;
  }
  return true;
}

void write_capture(const char* stem, const StereoPresent& capture) {
  constexpr std::array<const char*, 3> names{"left", "right", "packed"};
  for (size_t i = 0; i != names.size(); ++i) {
    char path[256];
    std::snprintf(path, sizeof(path), "%s-%s.raw", stem, names[i]);
    const auto& image = (*capture.images)[i];
    FILE* file = std::fopen(path, "wb");
    require(file && std::fwrite(image.data(), 1, image.size(), file) == image.size() && std::fclose(file) == 0,
            "export exact raw fixture readback");
  }
  std::printf("%s: epoch=%llu carrier=%llu serial=%llu present=%llu extent=%ux%u swapped=%d movie=%d\n", stem,
              static_cast<unsigned long long>(capture.stamp.carrier.generation),
              static_cast<unsigned long long>(capture.stamp.carrier.frame),
              static_cast<unsigned long long>(capture.stamp.render_serial),
              static_cast<unsigned long long>(capture.present_seq), capture.eye_width, capture.height,
              capture.swapped, capture.movie);
}

void check_full_width(IDXGISwapChain1* chain, ID3D11Device* device, ID3D11DeviceContext* context, HWND window) {
  require(headless_eye_extent(kNativeSbsOutput, kNativeSbsOutput) == kLayoutOutput &&
          headless_eye_extent(kLayoutOutput, kNativeSbsOutput) == kLayoutOutput,
          "headless full-width echo and native request agree on one logical eye");
  require(headless_eye_extent({1280, 720}, kNativeSbsOutput, {1280, 720}) == Extent{1280, 720} &&
          headless_eye_extent({1600, 900}, kNativeSbsOutput, {1600, 900}) == Extent{1600, 900},
          "known Unity and Syndicate boot placeholders remain logical");
  require(headless_eye_extent({1600, 900}, kNativeSbsOutput, {1280, 720}) == Extent{} &&
          headless_eye_extent({1280, 720}, kNativeSbsOutput) == Extent{}, "wrong title and settled placeholders rejected");
  require(headless_eye_extent(kLayoutOutput, kLayoutOutput) == Extent{} &&
          headless_eye_extent(kLayoutOutput, {2560, 720}) == Extent{} &&
          headless_eye_extent(kLayoutOutput, {3839, 1080}) == Extent{}, "single, smaller and odd headless carriers rejected");
  std::puts("exact Quiver geometry and title-placeholder controls passed");
  constexpr UINT width = 1920, height = 1080;
  constexpr DXGI_FORMAT format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  ComPtr<ID3D11Texture2D> back;
  const auto resize = [&](UINT surface_width) {
    back.Reset();
    require(chain->ResizeBuffers(2, surface_width, height, format, 0) == S_OK, "actual FP16 flip resize");
    DXGI_SWAP_CHAIN_DESC1 desc{};
    require(chain->GetDesc1(&desc) == S_OK && desc.Width == surface_width && desc.Height == height &&
            desc.Format == format && desc.BufferCount == 2, "exact driver descriptor after resize");
    require(chain->GetBuffer(0, IID_PPV_ARGS(&back)) == S_OK, "actual FP16 flip buffer after resize");
    D3D11_TEXTURE2D_DESC surface{};
    back->GetDesc(&surface);
    require(scrgb_buffer(surface, surface_width, height), "exact physical FP16 extent after resize");
  };
  const std::vector<Pixel> left(size_t(width) * height, {0x4900, 0x8000, 0x4113, 0x3c00});
  std::vector<Pixel> right(size_t(width) * height, {0x4600, 0x3800, 0xb000, 0});
  right.back() = {0x4800, 0x4540, 0x3c00, 0x2800};
  std::vector<Pixel> film(size_t(width) * height);
  for (UINT y = 135; y < 945; ++y)
    std::fill_n(film.data() + y * width + 64, width - 128, Pixel{0x4113, 0x3c00, 0x3800, 0x3c00});
  const auto left_image = texture(device, left.data(), width, height);
  const auto right_image = texture(device, right.data(), width, height);
  using CodePixel = std::array<uint8_t, 4>;
  const size_t eye_pixels = size_t(width) * height;
  const std::vector<CodePixel> sdr_left(eye_pixels, {210, 132, 90, 255});
  const std::vector<CodePixel> sdr_right(eye_pixels, {64, 108, 201, 0});
  std::vector<CodePixel> sdr_film(eye_pixels);
  for (UINT y = 135; y < 945; ++y)
    std::fill_n(sdr_film.data() + y * width + 64, width - 128, CodePixel{255, 180, 128, 255});
  const D3D11_TEXTURE2D_DESC desc{width, height, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, 0, 0, 0};
  const D3D11_SUBRESOURCE_DATA init{sdr_left.data(), UINT(width * sizeof(CodePixel)), 0};
  ComPtr<ID3D11Texture2D> logical;
  require(device->CreateTexture2D(&desc, &init, &logical) == S_OK, "shared logical RGBA8 renderer buffer");
  StereoPair pair;
  StereoStamp stamp{chain, {10, 70}, 70};
  StereoEyeImage l{stamp, OpticalEye::left, native_scene(stamp.carrier, 10), left_image.Get()};
  StereoEyeImage r{stamp, OpticalEye::right, native_scene(stamp.carrier, 50), right_image.Get()};
  const auto monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONULL);
  const Output mono{monitor, width, height, 1000};
  const Output wide{monitor, 2 * width, height, 1000};
  const auto prepare = [&](const Output& output, bool movie) {
    return pair.prepare(true, context, back.Get(), output, stamp,
                        movie ? StereoContent::flat_paper_white : StereoContent::world,
                        l, movie ? nullptr : &r, false, true);
  };
  const auto snapshot = [&](OpticalEye optical) {
    return snapshot_sdr_eye(context, stamp, optical, logical.Get(), width, height);
  };
  const auto update_logical = [&](const std::vector<CodePixel>& pixels) {
    context->UpdateSubresource(logical.Get(), 0, nullptr, pixels.data(), width * sizeof(CodePixel), 0);
  };
  auto left_sdr = snapshot(OpticalEye::left);
  update_logical(sdr_right);
  const auto right_sdr = snapshot(OpticalEye::right);
  update_logical(sdr_film);
  require(left_sdr.staging && right_sdr.staging, "snapshot both RGBA8 eye contents before shared target overwrite");
  l.sdr = &left_sdr;
  r.sdr = &right_sdr;
  resize(width);
  require(!prepare(wide, false), "mono carrier rejects native pair");
  require(chain->Present(0, 0) == S_OK, "mono FP16 Present before promotion");
  resize(2 * width);
  require(!prepare(mono, false), "stale mono negotiation rejects wide carrier");
  const auto verify = [&](uint64_t sequence, bool movie, bool references) {
    require(prepare(wide, movie), "native 3840x1080 pair prepared");
    back.Reset();
    const auto hr = chain->Present(0, 0);
    require(hr == S_OK, "native 3840x1080 actual full Present");
    const auto record = pair.submitted(context, stamp, sequence, 0, true, hr);
    require(record && record->images && record->eye_width == width && record->height == height &&
            record->movie == movie, "exact full-width transaction receipt");
    const auto& images = *record->images;
    const size_t row = width * sizeof(Pixel), bytes = row * height;
    const auto& first = movie ? film : left;
    const auto& second = movie ? film : right;
    require(images[0].size() == bytes && images[1].size() == bytes && images[2].size() == bytes * 2 &&
            !std::memcmp(images[0].data(), first.data(), bytes) && !std::memcmp(images[1].data(), second.data(), bytes),
            "all native FP16 eye bits survive");
    for (UINT y = 0; y < height; ++y) {
      const auto* packed = images[2].data() + y * 2 * row;
      require(!std::memcmp(packed, first.data() + y * width, row) &&
              !std::memcmp(packed + row, second.data() + y * width, row), "all native FP16 packed bits survive");
    }
    require(record->sdr_images.has_value() == references, "observe references only with an exact current stamp");
    if (references) {
      const auto& sdr = *record->sdr_images;
      const auto& first_codes = movie ? sdr_film : sdr_left;
      const auto& second_codes = movie ? sdr_film : sdr_right;
      const size_t code_bytes = eye_pixels * sizeof(CodePixel);
      require(sdr[0].size() == code_bytes && sdr[1].size() == code_bytes &&
              !std::memcmp(sdr[0].data(), first_codes.data(), code_bytes) &&
              !std::memcmp(sdr[1].data(), second_codes.data(), code_bytes), "same-Present optical RGBA8 references stay exact");
    }
    std::printf("native %s: Present %llu, %zu exact FP16 bytes, RGBA8 proof %s\n",
                movie ? "paper-white mirror" : "world", static_cast<unsigned long long>(sequence), bytes * 4,
                references ? "matched" : "excluded");
  };
  verify(20, false, true);
  require(chain->GetBuffer(0, IID_PPV_ARGS(&back)) == S_OK, "next wide buffer");
  require(!prepare(wide, false), "previous world cannot be resubmitted between wide Presents");
  stamp.carrier.frame++;
  stamp.render_serial++;
  l.stamp = r.stamp = stamp;
  l.native = native_scene(stamp.carrier, 10);
  r.native = native_scene(stamp.carrier, 50);
  verify(21, false, false);
  require(chain->GetBuffer(0, IID_PPV_ARGS(&back)) == S_OK, "next wide buffer after reference control");
  stamp.carrier.frame++;
  stamp.render_serial++;
  l.stamp = stamp;
  l.native = native_scene(stamp.carrier, 10);
  require(!prepare(wide, true), "unsigned identical panes cannot qualify as an authored movie");
  l.native.movie = stamp.carrier;
  const auto film_image = texture(device, film.data(), width, height);
  l.image = film_image.Get();
  left_sdr = snapshot(OpticalEye::left);
  require(!prepare(wide, false), "wide Bink frame cannot qualify as independent world eyes");
  verify(22, true, true);
  require(chain->GetBuffer(0, IID_PPV_ARGS(&back)) == S_OK, "wide buffer before demotion");
  resize(width);
  pair.invalidate();
  require(!prepare(wide, true) && !pair.submitted(context, stamp, 23, 0, true, S_OK), "demotion invalidates late movie");
  require(chain->Present(0, 0) == S_OK, "mono FP16 Present after demotion");
  std::puts("software FP16 resize 1920x1080 -> 3840x1080 -> 1920x1080 and full Present gates passed");
}
}  // namespace

int main(int argc, char** argv) {
  check_gaslight_modes();
  if (argc == 3) {
    check_camera(argv[1], anvil11::stereo_camera::kUnityCameraBytes);
    check_camera(argv[2], sizeof(anvil11::stereo_camera::Camera));
  }
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                    &device, nullptr, &context)), "D3D11 device");
  check_runtime_shaders(device.Get());
  const HWND window = CreateWindowExW(0, L"STATIC", L"Offline FP16 pair fixture", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                     0, 0, 240, 144, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  require(window, "fixture window");
  ComPtr<IDXGIDevice> dxgi;
  ComPtr<IDXGIAdapter> adapter;
  ComPtr<IDXGIFactory2> factory;
  require(SUCCEEDED(device.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
          SUCCEEDED(adapter->GetParent(IID_PPV_ARGS(&factory))), "DXGI factory");
  DXGI_SWAP_CHAIN_DESC1 d{};
  d.Width = 2 * kWidth;
  d.Height = kHeight;
  d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  d.SampleDesc.Count = 1;
  d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  d.BufferCount = 2;
  d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  ComPtr<IDXGISwapChain1> chain;
  require(SUCCEEDED(factory->CreateSwapChainForHwnd(device.Get(), window, &d, nullptr, nullptr, &chain)), "FP16 flip chain");

  const auto left = eye(23, 0x4800), right = eye(14, 0x4600);
  const auto ltexture = texture(device.Get(), left), rtexture = texture(device.Get(), right);
  check_eye_graphs(ltexture.Get(), rtexture.Get());
  const Output negotiated{MonitorFromWindow(window, MONITOR_DEFAULTTONULL), d.Width, d.Height, 1000};
  StereoPair pair;
  StereoStamp stamp{chain.Get(), {3, 37}, 41};
  StereoEyeImage l{stamp, OpticalEye::left, native_scene(stamp.carrier, 10), ltexture.Get()};
  StereoEyeImage r{stamp, OpticalEye::right, native_scene(stamp.carrier, 50), rtexture.Get()};
  ComPtr<ID3D11Texture2D> back;
  const auto buffer = [&] {
    back.Reset();
    require(SUCCEEDED(chain->GetBuffer(0, IID_PPV_ARGS(&back))), "current physical image");
  };
  buffer();
  const auto world = [&](const StereoEyeImage& right_eye, bool swap = false, bool capture = true) {
    return pair.prepare(true, context.Get(), back.Get(), negotiated, stamp, StereoContent::world, l, &right_eye, swap, capture);
  };
  const auto advance = [&] {
    ++stamp.carrier.frame;
    ++stamp.render_serial;
    l.stamp = r.stamp = stamp;
    l.native = native_scene(stamp.carrier, 10);
    r.native = native_scene(stamp.carrier, 50);
  };
  const auto rejected_right = [&](StereoEyeImage wrong_eye) {
    require(!world(wrong_eye) && !pair.submitted(context.Get(), stamp, 10, 0, true, S_OK), "no pair for invalid eye");
  };
  require(!pair.prepare(false, context.Get(), back.Get(), negotiated, stamp, StereoContent::world, l, &r, false, true),
          "probe off");
  require(!pair.prepare(true, context.Get(), back.Get(), {}, stamp, StereoContent::world, l, &r, false, true),
          "missing negotiation");
  auto wrong_eye = r;
  wrong_eye.stamp.carrier.generation++;
  rejected_right(wrong_eye);
  wrong_eye = r;
  wrong_eye.stamp.render_serial++;
  rejected_right(wrong_eye);
  wrong_eye = r;
  wrong_eye.eye = OpticalEye::left;
  rejected_right(wrong_eye);
  wrong_eye = r;
  wrong_eye.image = l.image;
  rejected_right(wrong_eye);
  wrong_eye = r;
  wrong_eye.native.movie = stamp.carrier;
  rejected_right(wrong_eye);
  wrong_eye = r;
  wrong_eye.native.grade_copy.key.frame--;
  rejected_right(wrong_eye);
  ComPtr<ID3D11Device> another;
  require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                    &another, nullptr, nullptr)), "second D3D11 device");
  const auto other_eye = texture(another.Get(), right);
  wrong_eye = r;
  wrong_eye.image = other_eye.Get();
  rejected_right(wrong_eye);

  require(world(r), "world pair prepared");
  Eye overwritten{};
  context->UpdateSubresource(ltexture.Get(), 0, nullptr, overwritten.data(), kWidth * sizeof(Pixel), 0);
  back.Reset();
  HRESULT hr = chain->Present(0, 0);
  require(hr == S_OK, "actual real Present");
  auto submitted = pair.submitted(context.Get(), stamp, 11, 0, true, hr);
  require(submitted && exact_eyes(*submitted, left, right), "signed bits preserved through real Present and source overwrite");
  require(!pair.submitted(context.Get(), stamp, 11, 0, true, hr), "receipt consumed once");
  write_capture("world", *submitted);
  context->UpdateSubresource(ltexture.Get(), 0, nullptr, left.data(), kWidth * sizeof(Pixel), 0);

  buffer();
  require(!world(r), "successful eye results cannot be reused at the next Present");
  advance();
  require(world(r, true), "deliberately swapped pair prepared");
  back.Reset();
  hr = chain->Present(0, 0);
  submitted = pair.submitted(context.Get(), stamp, 12, 0, true, hr);
  require(submitted && submitted->swapped && exact_eyes(*submitted, left, right), "known order flipped, optical identities retained");
  write_capture("swapped", *submitted);

  buffer();
  advance();
  auto replaced = stamp;
  replaced.carrier.generation++;
  require(world(r) && !pair.submitted(context.Get(), replaced, 13, 0, true, S_OK), "owner generation change discards snapshot");
  require(world(r) && !pair.submitted(context.Get(), stamp, 13, 0, true, DXGI_STATUS_OCCLUDED), "occluded Present has no new pair");
  require(world(r) && !pair.submitted(context.Get(), stamp, 13, 0, false, S_OK), "partial Present has no new pair");
  require(world(r) && !pair.submitted(context.Get(), stamp, 13, DXGI_PRESENT_TEST, true, S_OK), "test Present has no new pair");
  require(world(r) && !world(r) && !pair.submitted(context.Get(), stamp, 13, 0, true, S_OK), "overlapping prepare fails closed");
  require(world(r, false, false), "readback is optional");
  back.Reset();
  submitted = pair.submitted(context.Get(), stamp, 13, 0, true, chain->Present(0, 0));
  require(submitted && !submitted->capture_requested && !submitted->images, "real stamp survives without readback");

  Eye film{};
  for (UINT y = 5; y < 24; ++y)
    for (UINT x = 8; x < 40; ++x)
      film[y * kWidth + x] = {0x4000, 0x3c00, 0x3a00, 0x3c00};
  const auto movie = texture(device.Get(), film);
  advance();
  l.image = movie.Get();
  l.native.movie = stamp.carrier;
  buffer();
  require(!world(r), "cinematic can never qualify as binocular world");
  require(pair.prepare(true, context.Get(), back.Get(), negotiated, stamp, StereoContent::flat_paper_white, l,
                       nullptr, false, true), "explicit native movie duplication");
  back.Reset();
  submitted = pair.submitted(context.Get(), stamp, 14, 0, true, chain->Present(0, 0));
  require(submitted && submitted->content == StereoContent::flat_paper_white && submitted->movie &&
          exact_eyes(*submitted, film, film), "movie authored bars and colors preserved per eye");
  write_capture("movie", *submitted);
  std::puts("FP16 SBS and Present gates passed with synthetic HDR negotiation");
  check_full_width(chain.Get(), device.Get(), context.Get(), window);
  chain.Reset();
  DestroyWindow(window);
}

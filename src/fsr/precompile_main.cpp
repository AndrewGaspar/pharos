// fsr_precompile.exe: compiles every FSR 3.1 D3D11 shader variant Pharos can request
// (hlsl::all_variants()) to DXBC at build time and writes them as a C++ table (fsr_dxbc.inc, read by
// src/fsr/precompiled.cpp). Runs under Wine during the build (cmake/fsr_precompile.sh) with Microsoft's
// d3dcompiler_47.dll from the Windows SDK's NuGet package (scripts/fetch-deps): the DLL fxc.exe wraps,
// called with the same source, patches, defines, entry point, target and flags as the runtime compile
// in shaders.cpp. The compiler itself is never packaged.
//
//   fsr_precompile.exe <d3dcompiler_47.dll> <out.inc>
#include <windows.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "fsr/hlsl.h"

namespace aco {
// hlsl.cpp logs patch failures through ACO_LOG; here they go to stderr.
void logf(const char* fmt, ...) {
  va_list a;
  va_start(a, fmt);
  fputs("fsr_precompile: ", stderr);
  vfprintf(stderr, fmt, a);
  fputc('\n', stderr);
  va_end(a);
}
}  // namespace aco

namespace {

using namespace aco::fsr;

using PFN_D3DCompile = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const D3D_SHADER_MACRO*, ID3DInclude*,
                                        const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
using PFN_D3DStripShader = HRESULT(WINAPI*)(const void*, SIZE_T, UINT, ID3DBlob**);

struct Result {
  bool ok = false, half = false;
  std::string dxbc;     // stripped
  size_t full = 0;      // bytes before stripping
  std::string message;  // the compiler's errors/warnings (start), or why it failed
  double ms = 0;
};

std::string file_version(const wchar_t* path) {
  DWORD handle = 0;
  const DWORD n = GetFileVersionInfoSizeW(path, &handle);
  std::vector<char> buf(n ? n : 1);
  VS_FIXEDFILEINFO* fi = nullptr;
  UINT len = 0;
  if (!n || !GetFileVersionInfoW(path, 0, n, buf.data()) ||
      !VerQueryValueW(buf.data(), L"\\", reinterpret_cast<void**>(&fi), &len) || !fi)
    return "unknown";
  char s[64];
  snprintf(s, sizeof s, "%lu.%lu.%lu.%lu", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
           HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS));
  return s;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc != 3) {
    fprintf(stderr, "usage: fsr_precompile.exe <d3dcompiler_47.dll> <out.inc>\n");
    return 2;
  }
  const auto t0 = std::chrono::steady_clock::now();
  HMODULE m = LoadLibraryW(argv[1]);
  if (!m) {
    fprintf(stderr, "fsr_precompile: can't load %ls (error %lu)\n", argv[1], GetLastError());
    return 1;
  }
  // Wine's builtin compiler (vkd3d-shader) refuses FSR 3.1's HLSL; only Microsoft's will do.
  const char* stub = reinterpret_cast<const char*>(m) + 0x40;
  if (!memcmp(stub, "Wine builtin DLL", 16) || !memcmp(stub, "Wine placeholder DLL", 20)) {
    fprintf(stderr, "fsr_precompile: %ls loaded Wine's builtin d3dcompiler_47, not Microsoft's (WINEDLLOVERRIDES?)\n",
            argv[1]);
    return 1;
  }
  auto compile = reinterpret_cast<PFN_D3DCompile>(GetProcAddress(m, "D3DCompile"));
  auto strip = reinterpret_cast<PFN_D3DStripShader>(GetProcAddress(m, "D3DStripShader"));
  if (!compile || !strip) {
    fprintf(stderr, "fsr_precompile: %ls has no D3DCompile / D3DStripShader\n", argv[1]);
    return 1;
  }
  const std::string compiler = "d3dcompiler_47.dll " + file_version(argv[1]);

  const std::vector<hlsl::Variant> variants = hlsl::all_variants();
  std::vector<Result> results(variants.size());
  std::atomic<size_t> next{0};
  auto worker = [&] {
    for (size_t i; (i = next++) < variants.size();) {
      const hlsl::Variant& v = variants[i];
      Result& r = results[i];
      const char* file = hlsl::pass_file(v.key.effect, v.key.pass);
      const std::string src = hlsl::pass_source(v.key.effect, v.key.pass);
      if (src.empty()) {
        r.message = "no pass file";
        continue;
      }
      // As shaders.cpp: an fp16 permutation that doesn't build is built without FFX_HALF.
      const bool want_half = (v.key.flags & hlsl::half_bit(v.key.effect)) != 0;
      for (int attempt = 0; attempt < (want_half ? 2 : 1) && !r.ok; ++attempt) {
        const bool half = want_half && attempt == 0;
        const auto defines = hlsl::defines(v.key, half, v.msad4);
        hlsl::Include include;
        ID3DBlob* code = nullptr;
        ID3DBlob* errors = nullptr;
        const auto c0 = std::chrono::steady_clock::now();
        const HRESULT hr = compile(src.data(), src.size(), file, defines.data(), &include, hlsl::kEntry, hlsl::kTarget,
                                   hlsl::kFlags, 0, &code, &errors);
        r.ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - c0).count();
        if (errors) {
          r.message.assign(static_cast<const char*>(errors->GetBufferPointer()),
                           std::min<size_t>(errors->GetBufferSize(), 1500));
          errors->Release();
        }
        if (SUCCEEDED(hr) && code) {
          ID3DBlob* stripped = nullptr;
          const HRESULT hs = strip(code->GetBufferPointer(), code->GetBufferSize(),
                                   D3DCOMPILER_STRIP_REFLECTION_DATA | D3DCOMPILER_STRIP_DEBUG_INFO |
                                       D3DCOMPILER_STRIP_TEST_BLOBS | D3DCOMPILER_STRIP_PRIVATE_DATA,
                                   &stripped);
          ID3DBlob* keep = SUCCEEDED(hs) && stripped ? stripped : code;
          r.dxbc.assign(static_cast<const char*>(keep->GetBufferPointer()), keep->GetBufferSize());
          r.full = code->GetBufferSize();
          r.ok = true;
          r.half = half;
          if (stripped) stripped->Release();
        }
        if (code) code->Release();
      }
    }
  };
  const unsigned n = std::max(1u, std::min(std::thread::hardware_concurrency(), 16u));
  std::vector<std::thread> threads;
  for (unsigned t = 0; t < n; ++t) threads.emplace_back(worker);
  for (auto& t : threads) t.join();

  // Identical blobs (a flag a pass doesn't read) are stored once.
  std::map<std::string, size_t> unique;
  std::vector<size_t> blob_of(variants.size());
  std::vector<const std::string*> blobs;
  int failed = 0;
  size_t full = 0, stored = 0;
  double ms = 0;
  for (size_t i = 0; i < variants.size(); ++i) {
    const hlsl::Variant& v = variants[i];
    const Result& r = results[i];
    ms += r.ms;
    if (!r.ok) {
      fprintf(stderr, "fsr_precompile: FAILED %s pass %u flags 0x%02x%s (%s): %s\n", hlsl::effect_name(v.key.effect),
              v.key.pass, v.key.flags, v.msad4 ? " msad4" : "", hlsl::pass_file(v.key.effect, v.key.pass),
              r.message.c_str());
      ++failed;
      continue;
    }
    if (r.half != ((v.key.flags & hlsl::half_bit(v.key.effect)) != 0))
      fprintf(stderr, "fsr_precompile: %s pass %u flags 0x%02x: fp16 failed, stored without FFX_HALF\n",
              hlsl::effect_name(v.key.effect), v.key.pass, v.key.flags);
    full += r.full;
    auto [it, inserted] = unique.try_emplace(r.dxbc, blobs.size());
    if (inserted) {
      blobs.push_back(&it->first);
      stored += r.dxbc.size();
    }
    blob_of[i] = it->second;
  }
  if (failed) {
    fprintf(stderr, "fsr_precompile: %d of %zu variants failed\n", failed, variants.size());
    return 1;
  }

  std::string out;
  char line[256];
  snprintf(line, sizeof line,
           "// Generated by fsr_precompile.exe (src/fsr/precompile_main.cpp) with Microsoft's %s from FidelityFX SDK\n"
           "// v1.1.4 HLSL (MIT): %zu variants, %zu distinct DXBC blobs, %zu bytes (stripped). Do not edit.\n",
           compiler.c_str(), variants.size(), blobs.size(), stored);
  out += line;
  static const char hex[] = "0123456789abcdef";
  for (size_t b = 0; b < blobs.size(); ++b) {
    snprintf(line, sizeof line, "static const char kDxbc%zu[] =", b);
    out += line;
    const std::string& d = *blobs[b];
    for (size_t k = 0; k < d.size(); ++k) {
      if (k % 32 == 0) out += k ? "\"\n    \"" : "\n    \"";
      const unsigned char c = static_cast<unsigned char>(d[k]);
      out += "\\x";
      out += hex[c >> 4];
      out += hex[c & 15];
    }
    out += "\";\n";
  }
  out += "static const Precompiled kPrecompiled[] = {\n";
  for (size_t i = 0; i < variants.size(); ++i) {
    const hlsl::Variant& v = variants[i];
    snprintf(line, sizeof line, "    {%u, %u, 0x%02x, %s, %s, kDxbc%zu, %zu},\n", v.key.effect, v.key.pass, v.key.flags,
             v.msad4 ? "true" : "false", results[i].half ? "true" : "false", blob_of[i], blobs[blob_of[i]]->size());
    out += line;
  }
  out += "};\nstatic const char kPrecompiledCompiler[] = \"" + compiler + "\";\n";

  FILE* f = _wfopen(argv[2], L"wb");
  if (!f || fwrite(out.data(), 1, out.size(), f) != out.size() || fclose(f) != 0) {
    fprintf(stderr, "fsr_precompile: can't write %ls\n", argv[2]);
    return 1;
  }
  const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  printf("fsr_precompile: %s: %zu variants -> %zu distinct blobs, %zu bytes stripped (%zu before stripping and "
         "merging); %.1f s compiling on %u threads, %.1f s wall\n",
         compiler.c_str(), variants.size(), blobs.size(), stored, full, ms / 1000.0, n, wall);
  return 0;
}

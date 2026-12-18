#include "fsr/shaders.h"

#include <windows.h>
#include <d3dcompiler.h>

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <string>
#include <thread>
#include <vector>

#include "core/log.h"
#include "fsr/hlsl.h"
#include "fsr/precompiled.h"

namespace aco::fsr {

namespace {

using hlsl::effect_name;

struct Declaration {
  std::string name;     // r_input_color_jittered
  bool buffer = false;  // (RW)StructuredBuffer
};

// Binding macro (FSR3UPSCALER_BIND_SRV_INPUT_COLOR) -> resource name (r_input_color_jittered), from the
// declarations in the effect's callbacks header.
const std::map<std::string, Declaration>& declarations(uint32_t effect) {
  static std::map<std::string, Declaration> m[3];
  static std::once_flag once[3];
  if (effect > kOpticalFlow) effect = kUpscaler;
  std::call_once(once[effect], [effect] {
    const std::string header = std::string(effect_name(effect)) + "/ffx_" + effect_name(effect) + "_callbacks_hlsl.h";
    const std::string src = hlsl::text_of(hlsl::find_file(header.c_str()));
    static const std::regex decl(R"((\w+)(?:<[^>]*>)?\s+(\w+)\s*:\s*FFX_\w*DECLARE_(?:SRV|UAV|CB)\(\s*(\w+)\s*\))");
    for (auto it = std::sregex_iterator(src.begin(), src.end(), decl); it != std::sregex_iterator(); ++it)
      m[effect].emplace((*it)[3].str(),
                        Declaration{(*it)[2].str(), (*it)[1].str().find("StructuredBuffer") != std::string::npos});
  });
  return m[effect];
}

bool bindings_of(uint32_t effect, const std::string& pass_src, Shader& s, std::string& error) {
  static const std::regex def(R"(#define\s+(\w+_BIND_(SRV|UAV|CB)_\w+)\s+(\d+))");
  const auto& decls = declarations(effect);
  for (auto it = std::sregex_iterator(pass_src.begin(), pass_src.end(), def); it != std::sregex_iterator(); ++it) {
    const std::string macro = (*it)[1].str(), kind = (*it)[2].str();
    auto d = decls.find(macro);
    if (d == decls.end()) {
      error = "no declaration for " + macro;
      return false;
    }
    Binding b{std::wstring(d->second.name.begin(), d->second.name.end()), static_cast<uint32_t>(std::stoul((*it)[3].str()))};
    auto& list = kind == "CB" ? s.cb : kind == "SRV" ? (d->second.buffer ? s.srv_buffer : s.srv)
                                                     : (d->second.buffer ? s.uav_buffer : s.uav);
    list.push_back(std::move(b));
  }
  return true;
}

using PFN_D3DCompile = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const D3D_SHADER_MACRO*, ID3DInclude*,
                                        const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);

// Wine's own DLLs carry this text after the DOS header, where Microsoft's carry the DOS stub.
bool wine_builtin(HMODULE m) {
  const char* stub = reinterpret_cast<const char*>(m) + 0x40;
  return !memcmp(stub, "Wine builtin DLL", 16) || !memcmp(stub, "Wine placeholder DLL", 20);
}

// One log line, the first time a shader is needed: where FSR's shaders come from.
void log_source() {
  static std::once_flag once;
  std::call_once(once, [] {
    if (precompiled_count())
      ACO_LOG("fsr: shader compiler: none at runtime, shaders precompiled at build time (%zu variants, Microsoft's %s); "
              "D3DCompile only for a variant missing from that table",
              precompiled_count(), precompiled_compiler());
    else
      ACO_LOG("fsr: no precompiled shaders in this build (FSR_PRECOMPILE=OFF): compiling them at runtime");
  });
}

// d3dcompiler_47.dll as the process finds it, for a variant that wasn't precompiled: next to the game
// first. Origins ships Microsoft's; Syndicate doesn't, and Proton's builtin (vkd3d-shader's HLSL
// compiler, Proton 11) refuses FSR 3.1's HLSL (measured: Gaslight r5/r6, docs/FSR.md). One log line
// says which compiler runs.
PFN_D3DCompile compiler() {
  static PFN_D3DCompile fn = [] {
    HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!m) return PFN_D3DCompile(nullptr);
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(m, path, MAX_PATH);
    const bool wine = wine_builtin(m);
    ACO_LOG("fsr: runtime shader compiler %ls (%s)", path,
            wine ? "Wine's builtin: FSR 3.1's shaders need Microsoft's d3dcompiler_47.dll next to the game"
                 : "Microsoft's");
    return reinterpret_cast<PFN_D3DCompile>(GetProcAddress(m, "D3DCompile"));
  }();
  return fn;
}

std::atomic<bool> g_amd{false};

// The optical flow search's msad4 path (hlsl::defines): PHAROS_FSR_MSAD4=1 in the environment.
bool msad4() {
  static const bool on = [] {
    char v[8] = {};
    return GetEnvironmentVariableA("PHAROS_FSR_MSAD4", v, sizeof v) && atoi(v) == 1;
  }();
  return on;
}

enum class St { queued, compiling, ok, failed };
struct Entry {
  St st = St::queued;
  Key key;
  Shader shader;
};

struct Cache {
  std::mutex mutex;
  std::condition_variable cv;
  std::map<uint64_t, Entry> entries;
  std::deque<Key> queue;
  ID3D11Device* dev = nullptr;
  bool worker = false;
  int done = 0, failed = 0, precompiled = 0;
  double total_ms = 0;
} C;

uint64_t id(Key k) { return (uint64_t(k.effect) << 56) | (uint64_t(k.pass) << 32) | k.flags; }

bool compile_once(ID3D11Device* dev, Key key, const char* file, const std::string& src, bool half, Shader& s,
                  double& ms) {
  PFN_D3DCompile compile = compiler();
  const auto defines = hlsl::defines(key, half, msad4());
  hlsl::Include include;
  ID3DBlob* code = nullptr;
  ID3DBlob* errors = nullptr;
  LARGE_INTEGER t0, t1, freq;
  QueryPerformanceCounter(&t0);
  HRESULT hr = compile(src.data(), src.size(), file, defines.data(), &include, hlsl::kEntry, hlsl::kTarget,
                       hlsl::kFlags, 0, &code, &errors);
  QueryPerformanceCounter(&t1);
  QueryPerformanceFrequency(&freq);
  ms = 1000.0 * double(t1.QuadPart - t0.QuadPart) / double(freq.QuadPart);
  if (errors) {
    // Warnings too, but only the start: the SDK's headers produce many with some compilers.
    ACO_LOG("fsr: %s (pass %u flags 0x%02x half %d) compiler said: %.*s", file, key.pass, key.flags, half,
            static_cast<int>(std::min<SIZE_T>(errors->GetBufferSize(), 1500)), static_cast<const char*>(errors->GetBufferPointer()));
    errors->Release();
  }
  if (FAILED(hr) || !code) {
    ACO_LOG("fsr: %s (pass %u flags 0x%02x half %d) failed to compile: 0x%08lx after %.0f ms", file, key.pass, key.flags,
            half, hr, ms);
    if (code) code->Release();
    return false;
  }
  hr = dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &s.cs);
  const size_t size = code->GetBufferSize();
  code->Release();
  if (FAILED(hr) || !s.cs) {
    ACO_LOG("fsr: CreateComputeShader(%s, pass %u) failed 0x%08lx", file, key.pass, hr);
    return false;
  }
  ACO_LOG("fsr: compiled %s pass %u flags 0x%02x (%s%s) in %.0f ms, %zu bytes, %zu srv %zu uav %zu cb %zu buffers",
          effect_name(key.effect), key.pass, key.flags, file + 5, half ? ", fp16" : "", ms, size, s.srv.size(),
          s.uav.size(), s.cb.size(), s.srv_buffer.size() + s.uav_buffer.size());
  return true;
}

// Builds one permutation: from the precompiled table when it has the variant (no compiler involved),
// else compiled here (and a permutation with FP16 that doesn't build is retried without it: the
// min16float paths are the least exercised under SM5). Returns false (and logs why) on failure.
bool build(ID3D11Device* dev, Key key, Shader& out, bool& from_table) {
  from_table = false;
  log_source();
  const char* file = hlsl::pass_file(key.effect, key.pass);
  const std::string src = hlsl::pass_source(key.effect, key.pass);
  if (src.empty()) {
    ACO_LOG("fsr: no shader for %s pass %u", effect_name(key.effect), key.pass);
    return false;
  }
  std::string error;
  Shader s;
  if (!bindings_of(key.effect, hlsl::active_source(src, key, msad4()), s, error)) {
    ACO_LOG("fsr: %s: %s", file, error.c_str());
    return false;
  }
  LARGE_INTEGER t0, t1, freq;
  QueryPerformanceCounter(&t0);
  if (const Precompiled* p = precompiled_find(key, msad4())) {
    const HRESULT hr = dev->CreateComputeShader(p->data, p->size, nullptr, &s.cs);
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&freq);
    if (FAILED(hr) || !s.cs) {
      ACO_LOG("fsr: CreateComputeShader(%s, pass %u flags 0x%02x, precompiled) failed 0x%08lx", file, key.pass, key.flags,
              hr);
      return false;
    }
    std::lock_guard lock(C.mutex);
    C.total_ms += 1000.0 * double(t1.QuadPart - t0.QuadPart) / double(freq.QuadPart);
    out = std::move(s);
    from_table = true;
    return true;
  }
  if (precompiled_count())
    ACO_LOG("fsr: no precompiled shader for %s pass %u flags 0x%02x%s (%s): compiling it at runtime",
            effect_name(key.effect), key.pass, key.flags, msad4() ? " msad4" : "", file + 5);
  if (!compiler()) {
    ACO_LOG("fsr: d3dcompiler_47.dll not available");
    return false;
  }
  const bool half = hlsl::uses_half(key);
  double ms = 0, ms2 = 0;
  bool ok = compile_once(dev, key, file, src, half, s, ms);
  if (!ok && half) ok = compile_once(dev, key, file, src, false, s, ms2);
  {
    std::lock_guard lock(C.mutex);
    C.total_ms += ms + ms2;
  }
  if (ok) out = std::move(s);
  return ok;
}

void work() {
  std::unique_lock lock(C.mutex);
  for (;;) {
    C.cv.wait(lock, [] { return !C.queue.empty(); });
    Key key = C.queue.front();
    C.queue.pop_front();
    Entry& e = C.entries[id(key)];
    if (e.st != St::queued) continue;
    e.st = St::compiling;
    ID3D11Device* dev = C.dev;
    lock.unlock();
    Shader s;
    bool from_table = false;
    const bool ok = build(dev, key, s, from_table);
    lock.lock();
    Entry& done = C.entries[id(key)];
    done.shader = std::move(s);
    done.st = ok ? St::ok : St::failed;
    ++C.done;
    if (!ok) ++C.failed;
    if (from_table) ++C.precompiled;
    if (C.queue.empty())
      ACO_LOG("fsr: shaders ready: %d precompiled, %d compiled at runtime, %d failed, %.0f ms", C.precompiled,
              C.done - C.failed - C.precompiled, C.failed, C.total_ms);
    C.cv.notify_all();
  }
}

}  // namespace

void shaders_set_amd(bool amd) { g_amd = amd; }

void shaders_request(ID3D11Device* dev, const std::vector<Key>& keys) {
  std::lock_guard lock(C.mutex);
  if (!C.dev) {
    C.dev = dev;
    dev->AddRef();  // the background compile outlives no device: kept for the process
  }
  for (Key k : keys) {
    auto [it, inserted] = C.entries.try_emplace(id(k));
    if (inserted) {
      it->second.key = k;
      C.queue.push_back(k);
    }
  }
  if (!C.worker) {
    C.worker = true;
    std::thread(work).detach();
  }
  C.cv.notify_all();
}

const Shader* shaders_get(Key key, bool* failed) {
  std::lock_guard lock(C.mutex);
  auto it = C.entries.find(id(key));
  if (failed) *failed = it != C.entries.end() && it->second.st == St::failed;
  return it != C.entries.end() && it->second.st == St::ok ? &it->second.shader : nullptr;
}

const Shader* shaders_get_sync(ID3D11Device* dev, Key key) {
  shaders_request(dev, {key});
  std::unique_lock lock(C.mutex);
  C.cv.wait(lock, [&] {
    const St st = C.entries[id(key)].st;
    return st == St::ok || st == St::failed;
  });
  Entry& e = C.entries[id(key)];
  return e.st == St::ok ? &e.shader : nullptr;
}

bool shaders_settled(int effect) {
  std::lock_guard lock(C.mutex);
  for (auto& [k, e] : C.entries)
    if ((effect < 0 || e.key.effect == uint32_t(effect)) && (e.st == St::queued || e.st == St::compiling)) return false;
  return true;
}

bool shaders_any_failed(int effect) {
  std::lock_guard lock(C.mutex);
  for (auto& [k, e] : C.entries)
    if ((effect < 0 || e.key.effect == uint32_t(effect)) && e.st == St::failed) return true;
  return false;
}

}  // namespace aco::fsr

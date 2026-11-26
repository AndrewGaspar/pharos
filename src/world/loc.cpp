#include "world/loc.h"

#include <windows.h>

#include <chrono>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include "core/log.h"

namespace aco {
namespace {

constexpr uintptr_t kLookup = 0x18e4730;
// mov [rsp+8],rbx; mov [rsp+0x10],rsi; push rdi; sub rsp,0x20; mov rsi,rcx; movzx edi,r8b; mov ...
const uint8_t kLookupSig[24] = {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48,
                                0x83, 0xec, 0x20, 0x48, 0x8b, 0xf1, 0x41, 0x0f, 0xb6, 0xf8, 0x48, 0x8b};
using LookupFn = bool(__fastcall*)(const uint32_t* id, uintptr_t* out, bool flag);

uintptr_t base() { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }

bool readable(uintptr_t p, size_t n) {
  if (p < 0x10000) return false;
  MEMORY_BASIC_INFORMATION mbi{};
  if (!VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
  if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
  return p + n <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
}

int g_state = 0;  // 0 unchecked, 1 ok, -1 mismatch
std::mutex g_mu;
std::unordered_map<uint32_t, std::u16string> g_cache;
std::chrono::steady_clock::time_point g_checked;

bool sig_ok() {
  std::lock_guard lk(g_mu);
  if (!g_state) {
    const uintptr_t f = base() + kLookup;
    g_state = readable(f, sizeof(kLookupSig)) && !memcmp(reinterpret_cast<void*>(f), kLookupSig, sizeof(kLookupSig)) ? 1 : -1;
    ACO_LOG("loc: the game's string lookup %s", g_state > 0 ? "found" : "does not match: ids stay unresolved");
  }
  return g_state > 0;
}

// One call into the game. The buffer it returns is copied and left to the engine.
std::u16string lookup(uint32_t id) {
  uintptr_t out = 0;
  if (!reinterpret_cast<LookupFn>(base() + kLookup)(&id, &out, true) || !out) return {};
  std::u16string s;
  for (size_t i = 0; i < 65536 && readable(out + i * 2, 2); ++i) {
    const char16_t c = *reinterpret_cast<const char16_t*>(out + i * 2);
    if (!c) break;
    s.push_back(c);
  }
  return s;
}

}  // namespace

bool loc_available() { return sig_ok(); }

void loc_reset() {
  std::lock_guard lk(g_mu);
  g_cache.clear();
}

std::u16string loc_text(uint32_t id) {
  if (!id || id == 0xffffffffu || !sig_ok()) return {};
  uint32_t probe = 0;
  std::u16string probe_text;
  {
    std::lock_guard lk(g_mu);
    auto it = g_cache.find(id);
    const auto now = std::chrono::steady_clock::now();
    if (it != g_cache.end()) {
      if (now - g_checked < std::chrono::seconds(5)) return it->second;
      probe = id, probe_text = it->second;
    }
    g_checked = now;
  }
  // Outside our lock: the game's lookup takes its own.
  std::u16string s = lookup(id);
  std::lock_guard lk(g_mu);
  if (probe && s != probe_text) {
    ACO_LOG("loc: id %u changed text (language change?): cache dropped", id);
    g_cache.clear();
  }
  if (!s.empty()) g_cache[id] = s;
  return s;
}

std::string loc_text_utf8(uint32_t id) {
  const std::u16string w = loc_text(id);
  if (w.empty()) return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, reinterpret_cast<const wchar_t*>(w.data()), int(w.size()), nullptr, 0,
                                    nullptr, nullptr);
  std::string s(size_t(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, reinterpret_cast<const wchar_t*>(w.data()), int(w.size()), s.data(), n, nullptr,
                      nullptr);
  return s;
}

}  // namespace aco

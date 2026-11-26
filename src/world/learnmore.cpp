#include "world/learnmore.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "core/lab.h"
#include "core/log.h"

namespace aco {
namespace {

// ACOdyssey.exe 1.5.6 RVAs (docs/DIALOGUE.md §7). Type names from the engine's TypeInfo records.
constexpr uintptr_t kPageVmVt = 0x44422e8;  // DiscoveryStationPageViewModel (0x1b0)
constexpr uintptr_t kInfoVmVt = 0x4441fd8;  // DiscoveryStationInfoViewModel (0x48)
constexpr size_t kVmInfo = 0x20;            // handle to the info view model
constexpr size_t kVmCredit = 0xe0, kVmText = 0x118;  // bindable strings (0x38 bytes)
constexpr size_t kVmAudio = 0x150, kVmHidden = 0x151, kVmTranscript = 0x152;
constexpr uintptr_t kLookup = 0x18e4730;  // localisation lookup (int* id, string* out, bool)
const uint8_t kLookupSig[16] = {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x74,
                                0x24, 0x10, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48};

uintptr_t base() { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }
bool readable(uintptr_t p, size_t n) {
  if (p < 0x10000) return false;
  MEMORY_BASIC_INFORMATION mbi{};
  if (!VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
  if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
  return p + n <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
}
template <typename T>
T rd(uintptr_t p) {
  T v{};
  if (readable(p, sizeof(T))) memcpy(&v, reinterpret_cast<void*>(p), sizeof(T));
  return v;
}
uintptr_t deref(uintptr_t handle) {
  if (!readable(handle, 16)) return 0;
  return (rd<uint64_t>(handle + 8) & 0x80000000ull) ? rd<uintptr_t>(handle) : 0;
}
std::string utf16(uintptr_t p, size_t max_chars = 16384) {
  std::wstring w;
  for (size_t i = 0; p && i < max_chars && readable(p + i * 2, 2); ++i) {
    const wchar_t c = *reinterpret_cast<const wchar_t*>(p + i * 2);
    if (!c) break;
    w.push_back(c);
  }
  if (w.empty()) return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
  std::string s(size_t(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
  return s;
}

std::vector<uintptr_t> scan(uintptr_t vt_rva) {
  std::vector<uintptr_t> out;
  const uintptr_t vt = base() + vt_rva;
  std::vector<uint64_t> buf(1 << 17);
  uintptr_t a = 0x10000;
  MEMORY_BASIC_INFORMATION mbi;
  while (a < 0x7fffffff0000ull && VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi))) {
    const uintptr_t rb = reinterpret_cast<uintptr_t>(mbi.BaseAddress), re = rb + mbi.RegionSize;
    if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && mbi.Protect == PAGE_READWRITE) {
      for (uintptr_t p = rb; p < re && out.size() < 8; p += buf.size() * 8) {
        const size_t n = std::min<uintptr_t>(buf.size() * 8, re - p);
        SIZE_T got = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(p), buf.data(), n, &got)) continue;
        for (size_t i = 0; i < got / 8; i += 2)
          if (buf[i] == vt) out.push_back(p + i * 8);
      }
    }
    a = re;
  }
  return out;
}

// A bindable string: its text when it holds one, else its localisation id.
std::string bindable_json(uintptr_t s) {
  const bool has = rd<uint8_t>(s + 8) & 1;
  if (has) return "{\"text\":" + json_str(utf16(rd<uintptr_t>(s))) + "}";
  return "{\"id\":" + std::to_string(rd<uint32_t>(s + 0xc)) + "}";
}

// Lab only: the engine's lookup of a string id, called on the verb's thread.
std::string lookup_json(uint32_t id, bool& ok) {
  if (!readable(base() + kLookup, 16) || memcmp(reinterpret_cast<void*>(base() + kLookup), kLookupSig, 16))
    return lab_error(ok, "lookup signature mismatch");
  using LookupFn = bool(__fastcall*)(const uint32_t* id, uintptr_t* out, bool flag);
  uintptr_t out = 0;
  const bool r = reinterpret_cast<LookupFn>(base() + kLookup)(&id, &out, true);
  char hex[200] = {};
  for (int i = 0; i < 32 && readable(out + size_t(i), 1); ++i)
    snprintf(hex + i * 2, 3, "%02x", rd<uint8_t>(out + size_t(i)));
  std::string u8;
  for (size_t i = 0; out && i < 4096 && readable(out + i, 1) && rd<char>(out + i); ++i) u8.push_back(rd<char>(out + i));
  return "{\"id\":" + std::to_string(id) + ",\"ok\":" + (r ? "true" : "false") + ",\"ptr\":\"" +
         std::to_string(out) + "\",\"hex\":\"" + hex + "\",\"utf16\":" + json_str(utf16(out)) + ",\"utf8\":" +
         json_str(u8) + "}";
}

std::string verb(const std::vector<std::string>& a, bool& ok) {
  if (a.size() >= 2 && a[0] == "lookup") return lookup_json(uint32_t(strtoul(a[1].c_str(), nullptr, 10)), ok);
  std::string out = "{\"page_vms\":[";
  const auto vms = scan(kPageVmVt);
  for (size_t i = 0; i < vms.size(); ++i) {
    const uintptr_t vm = vms[i];
    const uintptr_t info = deref(rd<uintptr_t>(vm + kVmInfo));
    char b[160];
    snprintf(b, sizeof(b), "%s{\"at\":\"%llx\",\"audio\":%u,\"hidden\":%u,\"transcript\":%u,", i ? "," : "",
             static_cast<unsigned long long>(vm), rd<uint8_t>(vm + kVmAudio), rd<uint8_t>(vm + kVmHidden),
             rd<uint8_t>(vm + kVmTranscript));
    out += b;
    out += "\"credit\":" + bindable_json(vm + kVmCredit) + ",\"text\":" + bindable_json(vm + kVmText);
    if (info && rd<uintptr_t>(info) == base() + kInfoVmVt) {
      snprintf(b, sizeof(b), ",\"info\":{\"ids\":[%u,%u],\"station\":[%d,%d]}", rd<uint32_t>(info + 0x20),
               rd<uint32_t>(info + 0x24), rd<int32_t>(info + 0x38), rd<int32_t>(info + 0x3c));
      out += b;
    }
    out += "}";
  }
  return out + "]}";
}

}  // namespace

void learn_more_init() {
  if (lab_active()) lab_verb("learnmore", verb);
}

}  // namespace aco

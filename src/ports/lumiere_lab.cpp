// Lab-only diagnostics for Lumière: who ends the process, and where the camera is (`where`).
//
// Unity exits during startup on some display shapes, with no exception logged and no message
// (docs/LUMIERE.md, "Display shapes"). In the lab this logs, for an ExitProcess (the DLLs' detach on
// the exiting thread), a TerminateProcess of the process itself (kernelbase's call into ntdll) and
// any exception raised in the game's own code, the return addresses into ACU.exe on that thread's
// stack. The game's .pdata is not usable for unwinding (docs/LUMIERE.md, "The game's settings code"),
// so the stack is scanned for values right after a call instruction in the game's image.
// Inert outside the lab.
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "core/iat.h"
#include "core/lab.h"
#include "core/log.h"
#include "ports/anvil11_sr.h"

namespace lumiere {
namespace {
uintptr_t g_lo = 0, g_hi = 0;

bool readable(uintptr_t a, size_t n) {
  MEMORY_BASIC_INFORMATION mbi{};
  if (!VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
      (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !mbi.Protect)
    return false;
  return a + n <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
}

bool after_call(uintptr_t v) {
  if (!readable(v - 7, 7)) return false;
  auto* b = reinterpret_cast<const uint8_t*>(v);
  return b[-5] == 0xE8 || (b[-6] == 0xFF && (b[-5] & 0x38) == 0x10) || (b[-2] == 0xFF && (b[-1] & 0xF8) == 0xD0) ||
         (b[-3] == 0xFF && (b[-2] & 0x38) == 0x10) || (b[-7] == 0xFF && (b[-6] & 0x38) == 0x10) ||
         (b[-4] == 0xFF && (b[-3] & 0x38) == 0x10);
}

// Also written straight to exit.txt in the run folder: at process exit the C runtime may have
// closed the log's stream already.
void raw_line(const std::string& s) {
  std::wstring path = aco::out_dir() + L"\\exit.txt";
  HANDLE f = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0,
                         nullptr);
  if (f == INVALID_HANDLE_VALUE) return;
  DWORD w = 0;
  WriteFile(f, s.data(), DWORD(s.size()), &w, nullptr);
  WriteFile(f, "\n", 1, &w, nullptr);
  CloseHandle(f);
}

void log_stack(const char* why, const void* from) {
  auto* tib = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
  auto* p = reinterpret_cast<const uintptr_t*>(from ? from : __builtin_frame_address(0));
  auto* top = reinterpret_cast<const uintptr_t*>(tib->StackBase);
  std::string line;
  int n = 0;
  for (; p < top && n < 64; ++p) {
    const uintptr_t v = *p;
    if (v <= g_lo + 0x1000 || v >= g_hi || !after_call(v)) continue;
    char b[24];
    snprintf(b, sizeof(b), " 0x%llx", (unsigned long long)(v - g_lo));
    line += b;
    ++n;
  }
  char head[200];
  snprintf(head, sizeof(head), "exit: %s on thread %lu; return addresses into the game on its stack:", why,
           GetCurrentThreadId());
  ACO_LOG("%s%s", head, line.c_str());
  raw_line(head + line);
}

using NtTerminateFn = LONG(NTAPI*)(HANDLE, LONG);
NtTerminateFn o_terminate = nullptr;
LONG NTAPI hk_terminate(HANDLE h, LONG code) {
  if (h == GetCurrentProcess() || (h && GetProcessId(h) == GetCurrentProcessId())) {
    char why[80];
    snprintf(why, sizeof(why), "TerminateProcess(self, 0x%lx)", (unsigned long)code);
    log_stack(why, nullptr);
  }
  return o_terminate(h, code);
}

std::atomic<int> g_exc_logs{0};
LONG CALLBACK veh(EXCEPTION_POINTERS* e) {
  const auto code = e->ExceptionRecord->ExceptionCode;
  const auto at = reinterpret_cast<uintptr_t>(e->ExceptionRecord->ExceptionAddress);
  if (code == 0x406D1388 || code == DBG_PRINTEXCEPTION_C || code == 0x4001000A) return EXCEPTION_CONTINUE_SEARCH;
  if (g_exc_logs.fetch_add(1) < 24) {
    char why[160];
    snprintf(why, sizeof(why), "exception 0x%08lx at %s0x%llx (flags 0x%lx)", (unsigned long)code,
             at >= g_lo && at < g_hi ? "game RVA " : "", (unsigned long long)(at >= g_lo && at < g_hi ? at - g_lo : at),
             (unsigned long)e->ExceptionRecord->ExceptionFlags);
    log_stack(why, reinterpret_cast<const void*>(e->ContextRecord->Rsp));
  }
  return EXCEPTION_CONTINUE_SEARCH;
}

struct ExitWatch {
  ~ExitWatch() {
    if (g_lo) log_stack("the process is ending (ExitProcess: DLL detach)", nullptr);
  }
} g_exit_watch;
}  // namespace

// `quiver lab call lumiere lmem ptr +RVA [off...]`: follows pointers (the value at +RVA, then at
// each offset of the previous one) and returns each address; `lmem write ADDR|+RVA HEX`: writes
// bytes into a writable page of the game's data (research only).
std::string lmem(const std::vector<std::string>& a, bool& ok) {
  auto addr = [](const std::string& s) {
    return s[0] == '+' ? g_lo + strtoull(s.c_str() + 1, nullptr, 16) : uintptr_t(strtoull(s.c_str(), nullptr, 16));
  };
  if (a.size() >= 2 && a[0] == "ptr") {
    uintptr_t p = addr(a[1]);
    std::string out = "[";
    for (size_t i = 1; i < a.size(); ++i) {
      if (i > 1) p += strtoull(a[i].c_str(), nullptr, 16);
      if (!readable(p, 8)) return aco::lab_error(ok, "not readable");
      char b[40];
      snprintf(b, sizeof(b), "%s\"0x%llx\"", i > 1 ? "," : "", (unsigned long long)p);
      out += b;
      p = *reinterpret_cast<const uintptr_t*>(p);
    }
    char b[40];
    snprintf(b, sizeof(b), ",\"0x%llx\"]", (unsigned long long)p);
    return out + b;
  }
  if (a.size() == 3 && a[0] == "write") {
    const uintptr_t p = addr(a[1]);
    const std::string& h = a[2];
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        !(mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY)) || p + h.size() / 2 > uintptr_t(mbi.BaseAddress) + mbi.RegionSize)
      return aco::lab_error(ok, "not a writable data page");
    for (size_t i = 0; i + 1 < h.size(); i += 2)
      reinterpret_cast<uint8_t*>(p)[i / 2] = uint8_t(strtoul(h.substr(i, 2).c_str(), nullptr, 16));
    ACO_LOG("lab lmem: wrote %zu bytes at 0x%llx", h.size() / 2, (unsigned long long)p);
    return "\"ok\"";
  }
  if (a.size() >= 3 && a[0] == "findf") {  // findf VALUE TOL [max]: floats in private writable memory
    const float v = strtof(a[1].c_str(), nullptr), tol = strtof(a[2].c_str(), nullptr);
    const size_t max = a.size() > 3 ? strtoul(a[3].c_str(), nullptr, 0) : 64;
    std::string out = "[";
    size_t n = 0;
    uintptr_t p = 0x10000;
    MEMORY_BASIC_INFORMATION mbi{};
    while (n < max && VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi))) {
      const uintptr_t b = uintptr_t(mbi.BaseAddress), e = b + mbi.RegionSize;
      if (mbi.State == MEM_COMMIT && (mbi.Type == MEM_PRIVATE || (b >= g_lo && b < g_hi)) &&
          (mbi.Protect & (PAGE_READWRITE)) && !(mbi.Protect & PAGE_GUARD))
        for (auto* f = reinterpret_cast<const float*>(b); f + 1 <= reinterpret_cast<const float*>(e) && n < max; ++f)
          if (std::fabs(*f - v) <= tol) {
            char s[48];
            snprintf(s, sizeof(s), "%s\"0x%llx\"", n ? "," : "", (unsigned long long)uintptr_t(f));
            out += s;
            ++n;
          }
      p = e;
      if (p >= 0x7ff000000000ull) break;
    }
    return out + "]";
  }
  return aco::lab_error(ok, "usage: lmem ptr +RVA [off...] | lmem write ADDR|+RVA HEX | lmem findf V TOL [max]");
}

// At the game's first device, in the lab only.
void install_lab_watch() {
  if (!aco::lab_active() || g_lo) return;
  g_lo = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(g_lo + reinterpret_cast<const IMAGE_DOS_HEADER*>(g_lo)->e_lfanew);
  g_hi = g_lo + nt->OptionalHeader.SizeOfImage;
  bool kb = aco::iat_hook(GetModuleHandleW(L"kernelbase.dll"), "ntdll.dll", "NtTerminateProcess",
                          reinterpret_cast<void*>(hk_terminate), reinterpret_cast<void**>(&o_terminate));
  if (!kb)
    kb = aco::iat_hook(GetModuleHandleW(L"kernel32.dll"), "ntdll.dll", "NtTerminateProcess",
                       reinterpret_cast<void*>(hk_terminate), reinterpret_cast<void**>(&o_terminate));
  AddVectoredExceptionHandler(1, veh);
  aco::lab_verb("lmem", [](const std::vector<std::string>& a, bool& ok) { return lmem(a, ok); });
  // `quiver lab where lumiere`: the main camera's position and heading from its b2 upload (Anvil's
  // world is Z up; yaw 0 = +X, 90 = +Y). `quiver lab turn` does not move Unity's camera (the
  // lab's mouse is not read in-world); turn with the pad's right stick (docs/LUMIERE.md, Culling).
  aco::lab_verb("where", [](const std::vector<std::string>&, bool& ok) -> std::string {
    float eye[3], f[3];
    uint64_t frame;
    if (!anvil11::sr::main_camera_pose(eye, f, &frame))
      return aco::lab_error(ok, "where: no main camera yet");
    constexpr double kDeg = 180 / 3.14159265358979;
    const double yaw = std::atan2(f[1], f[0]) * kDeg;
    const double pitch = std::asin(std::clamp(f[2], -1.0f, 1.0f)) * kDeg;
    char buf[200];
    snprintf(buf, sizeof buf,
             "{\"camera\":{\"pos\":[%.3f,%.3f,%.3f],\"yaw\":%.2f,\"pitch\":%.2f},\"frame\":%llu}",
             eye[0], eye[1], eye[2], yaw, pitch, (unsigned long long)frame);
    return buf;
  });
  ACO_LOG("lab: exit watch on (TerminateProcess hook %d, exception handler, process detach)", kb);
}
}  // namespace lumiere

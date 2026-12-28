#include "fg/startup_watch.h"

#include <windows.h>
#include <tlhelp32.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <thread>

#include "core/lab.h"
#include "core/log.h"

namespace aco {
namespace {

std::atomic<int> g_running{0};  // the number of the running start; 0 = none
std::atomic<int> g_starts{0};
std::atomic<bool> g_overdue{false};
std::atomic<DWORD> g_worker{0}, g_presenter{0};
std::atomic<uint32_t> g_presents{0};
std::atomic<ULONGLONG> g_last_present{0};

// "module+offset" of each return address of a thread that waits. Module names and offsets only.
std::string stack_of(DWORD tid, int depth) {
  HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
  if (!thread) return "(gone)";
  alignas(16) CONTEXT c{};
  c.ContextFlags = CONTEXT_FULL;
  bool ok = false;
  // Held only for the registers: a suspended thread may own the lock that the calls below need.
  if (SuspendThread(thread) != DWORD(-1)) {
    ok = GetThreadContext(thread, &c);
    ResumeThread(thread);
  }
  CloseHandle(thread);
  if (!ok) return "(no context)";
  std::string text;
  for (int i = 0; i < depth && c.Rip; ++i) {
    HMODULE module = nullptr;
    char path[MAX_PATH] = "?";
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<const char*>(c.Rip), &module);
    if (module) GetModuleFileNameA(module, path, MAX_PATH);
    const char* name = strrchr(path, '\\');
    char frame[160];
    snprintf(frame, sizeof(frame), "%s%s+0x%llx", i ? " < " : "", name ? name + 1 : path,
             static_cast<unsigned long long>(c.Rip - reinterpret_cast<uintptr_t>(module)));
    text += frame;
    if (!module) break;  // no unwind data to go by
    MEMORY_BASIC_INFORMATION mem{};
    if (!VirtualQuery(reinterpret_cast<void*>(c.Rsp), &mem, sizeof(mem)) || mem.State != MEM_COMMIT) break;
    DWORD64 base = 0;
    if (auto* entry = RtlLookupFunctionEntry(c.Rip, &base, nullptr)) {
      void* handler = nullptr;
      DWORD64 establisher = 0;
      RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, entry, &c, &handler, &establisher, nullptr);
    } else {
      c.Rip = *reinterpret_cast<const DWORD64*>(c.Rsp);
      c.Rsp += 8;
    }
  }
  return text;
}

// The lab's record of a start that stopped the game: who waits where.
void log_threads() {
  const DWORD worker = g_worker.load(), presenter = g_presenter.load(), self = GetCurrentThreadId();
  ACO_LOG("fg12: start thread %lu: %s", worker, stack_of(worker, 32).c_str());
  ACO_LOG("fg12: presenting thread %lu: %s", presenter, stack_of(presenter, 32).c_str());
  std::map<std::string, std::string> others;  // stack -> thread ids
  HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  THREADENTRY32 e{sizeof(e)};
  for (BOOL more = all != INVALID_HANDLE_VALUE && Thread32First(all, &e); more; more = Thread32Next(all, &e)) {
    const DWORD tid = e.th32ThreadID;
    if (e.th32OwnerProcessID != GetCurrentProcessId() || tid == worker || tid == presenter || tid == self) continue;
    others[stack_of(tid, 12)] += " " + std::to_string(tid);
  }
  if (all != INVALID_HANDLE_VALUE) CloseHandle(all);
  for (const auto& [stack, tids] : others) ACO_LOG("fg12: thread%s: %s", tids.c_str(), stack.c_str());
}

void watch(int start) {
  const ULONGLONG t0 = GetTickCount64();
  bool slow = false, dumped = false;
  while (g_running.load() == start) {
    Sleep(100);
    const ULONGLONG now = GetTickCount64();
    if (g_running.load() != start) break;
    if (!slow && now - t0 >= 2000) {
      slow = true;
      ACO_LOG("fg12: Frame Generation is still starting after 2 s (NVIDIA's libraries take 6-8 s without a shader "
              "cache); %u frames shown without it so far", g_presents.load());
    }
    const ULONGLONG last = g_last_present.load();
    if (!dumped && last && now - last >= 3000 && now - t0 >= 3000) {
      dumped = true;
      ACO_LOG("fg12: the game has shown no frame for 3 s while Frame Generation starts (%.1f s in)", (now - t0) / 1e3);
      if (lab_active()) log_threads();
    }
    if (!g_overdue.load() && now - t0 >= kStartupPatienceSeconds * 1000ull) {
      g_overdue = true;
      ACO_LOG("fg12: Frame Generation has not started after %d s: the game goes on without it", kStartupPatienceSeconds);
    }
  }
  if (slow) ACO_LOG("fg12: Frame Generation's start ended after %.1f s", (GetTickCount64() - t0) / 1e3);
}

}  // namespace

void startup_watch_begin() {
  const int start = ++g_starts;
  g_worker = GetCurrentThreadId();
  g_presents = 0;
  g_overdue = false;
  g_last_present = GetTickCount64();
  g_running = start;
  std::thread(watch, start).detach();
}

void startup_watch_end() {
  g_running = 0;
  g_overdue = false;
}

void startup_watch_present() {
  if (!g_running.load(std::memory_order_relaxed)) return;
  g_presenter = GetCurrentThreadId();
  ++g_presents;
  g_last_present = GetTickCount64();
}

bool startup_overdue() { return g_overdue.load(); }

}  // namespace aco

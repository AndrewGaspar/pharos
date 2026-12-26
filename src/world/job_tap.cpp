#include "world/job_tap.h"

#include <windows.h>

#include <atomic>
#include <cstring>
#include <mutex>

#include "core/log.h"

namespace aco {
namespace {
using Address = uintptr_t;
using RunJob = Address (*)(Address);
const Address image = reinterpret_cast<Address>(GetModuleHandleW(nullptr));
constexpr Address kVtable = 0x35997d0, kRun = 0x8cb720, kBoundCall = 0x15935c0;
constexpr int kUsers = int(JobUser::Count);
std::atomic<void (*)(Address)> on_job[kUsers];
struct Around {
  std::atomic<Address> target{0};
  std::atomic<void (*)(Address)> before{};
  std::atomic<void (*)()> after{};
  std::atomic<Address> last{0};
  std::atomic<void (*)(Address)> finished{};
} around[kUsers];
std::mutex lock;
unsigned users = 0;
bool installed = false;

Address field(Address a) { return *reinterpret_cast<const Address*>(a); }

bool supported() {
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
  const auto* pe = reinterpret_cast<const IMAGE_NT_HEADERS*>(image + dos->e_lfanew);
  if (pe->Signature != IMAGE_NT_SIGNATURE || pe->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
      pe->FileHeader.TimeDateStamp != 0x677d66da || pe->OptionalHeader.SizeOfImage != 0xf390000)
    return false;
  // The dispatcher calls [job+0x1e0] with the delegate at job+0x1c0; the bound call jumps to [delegate+8]
  // with the owner at [delegate].
  const unsigned char invoke[]{0x48, 0x8d, 0x8b, 0xc0, 1, 0, 0, 0x48, 0x8b, 0x11, 0x48, 0x8b, 0x41, 0x20, 0xff, 0xd0};
  const unsigned char bound[]{0x48, 0x8b, 0xc1, 0x48, 0x8b, 0xca, 0x48, 0xff, 0x60, 0x08};
  auto same = [](Address rva, const void* want, size_t n) {
    unsigned char got[32];
    SIZE_T read{};
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(image + rva), got, n, &read) &&
           read == n && !std::memcmp(got, want, n);
  };
  return same(0x8cb744, invoke, sizeof(invoke)) && same(kBoundCall, bound, sizeof(bound));
}

// Stands in for the bound call (0x15935c0) of one job: (delegate, its owner). The delegate is at job+0x1c0:
// owner, function, unused, unused, bound call.
template <int I>
Address call_around(Address delegate, Address owner) {
  *reinterpret_cast<Address*>(delegate + 0x20) = image + kBoundCall;  // the job is as the game made it
  const auto before = around[I].before.load(std::memory_order_acquire);
  const auto after = around[I].after.load(std::memory_order_acquire);
  if (before && after) before(owner);
  const Address result = reinterpret_cast<Address (*)(Address, Address)>(image + kBoundCall)(delegate, owner);
  if (before && after) after();
  return result;
}
template <int I>
Address call_last(Address delegate, Address owner) {
  *reinterpret_cast<Address*>(delegate + 0x20) = image + kBoundCall;
  const Address result = reinterpret_cast<Address (*)(Address, Address)>(image + kBoundCall)(delegate, owner);
  if (const auto finished = around[I].finished.load(std::memory_order_acquire)) finished(owner);
  return result;
}
using BoundCall = Address (*)(Address, Address);
constexpr BoundCall kAround[kUsers]{call_around<0>, call_around<1>};
constexpr BoundCall kLast[kUsers]{call_last<0>, call_last<1>};

Address run(Address job) {
  for (int i = 0; i < kUsers; ++i) {
    if (auto fn = on_job[i].load(std::memory_order_acquire)) fn(job);
    const Address target = around[i].target.load(std::memory_order_acquire);
    const Address last = around[i].last.load(std::memory_order_acquire);
    if (!(target || last) || field(job + 0x1e0) != image + kBoundCall) continue;
    const Address function = field(job + 0x1c8);
    if (target && function == image + target)
      *reinterpret_cast<Address*>(job + 0x1e0) = reinterpret_cast<Address>(kAround[i]);
    else if (last && function == image + last)
      *reinterpret_cast<Address*>(job + 0x1e0) = reinterpret_cast<Address>(kLast[i]);
  }
  return reinterpret_cast<RunJob>(image + kRun)(job);
}

// The slot is static vtable data, so no job object can be freed under the exchange, and a dispatch on
// another thread sees one of two whole pointers.
bool exchange(bool on) {
  auto* slot = reinterpret_cast<void* volatile*>(image + kVtable + 0x48);
  void *game = reinterpret_cast<void*>(image + kRun), *ours = reinterpret_cast<void*>(run);
  DWORD old{};
  if (!VirtualProtect(const_cast<void**>(slot), sizeof(*slot), PAGE_READWRITE, &old)) return false;
  void* expected = on ? game : ours;
  const bool ok = InterlockedCompareExchangePointer(slot, on ? ours : game, expected) == expected;
  VirtualProtect(const_cast<void**>(slot), sizeof(*slot), old, &old);
  return ok;
}
}  // namespace

bool job_tap_set(JobUser user, const JobTap& tap) {
  static const bool valid = supported();
  std::lock_guard guard(lock);
  const int i = int(user);
  if (!valid || (!installed && !exchange(true))) {
    ACO_LOG("job tap: not installed (%s)", valid ? "the dispatcher slot isn't the game's" : "not Origins 1.62");
    return false;
  }
  installed = true;
  on_job[i].store(tap.job, std::memory_order_release);
  around[i].before.store(tap.before, std::memory_order_release);
  around[i].after.store(tap.after, std::memory_order_release);
  around[i].finished.store(tap.finished, std::memory_order_release);
  around[i].target.store(tap.target, std::memory_order_release);
  around[i].last.store(tap.last, std::memory_order_release);
  users |= 1u << i;
  return true;
}

bool job_tap_clear(JobUser user) {
  std::lock_guard guard(lock);
  const int i = int(user);
  // A job already on its way through call_around finds both or neither of its functions.
  on_job[i].store(nullptr, std::memory_order_release);
  around[i].target.store(0, std::memory_order_release);
  around[i].last.store(0, std::memory_order_release);
  users &= ~(1u << i);
  if (users || !installed) return true;
  if (!exchange(false)) {
    ACO_LOG("job tap: the dispatcher slot changed; left alone");
    return false;
  }
  installed = false;
  return true;
}
}  // namespace aco

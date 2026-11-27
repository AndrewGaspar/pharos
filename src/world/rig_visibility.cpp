#include "world/rig_visibility.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>

#include "core/lab.h"
#include "core/log.h"
#include "rig/capture.h"

namespace aco {
namespace {
using Byte = unsigned char;
using Address = uintptr_t;
using RunJob = Address (*)(Address);
const Address image = reinterpret_cast<Address>(GetModuleHandleW(nullptr));
constexpr Address kJobVtable = 0x35997d0, kRun = 0x8cb720, kMainSetup = 0xa5ea60;
constexpr Address kSelectedDescriptor = 0x4c23d88, kMainJob = 0x14b8, kMainPlanes = 0x19b0;
std::atomic<unsigned> setups{}, primary_views{}, fresh_planes{}, expanded{};
std::mutex state_lock;
bool active{}, installed{};

bool read(Address address, void* out, size_t size) {
  SIZE_T got{};
  return address && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), out, size, &got) &&
         got == size;
}

template <size_t N>
bool matches(Address rva, const Byte (&signature)[N]) {
  Byte actual[N];
  return read(image + rva, actual, N) && std::memcmp(signature, actual, N) == 0;
}

bool supported() {
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
  const auto* pe = reinterpret_cast<const IMAGE_NT_HEADERS*>(image + dos->e_lfanew);
  if (pe->Signature != IMAGE_NT_SIGNATURE || pe->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
      pe->FileHeader.TimeDateStamp != 0x677d66da || pe->OptionalHeader.SizeOfImage != 0xf390000) return false;
  // Stock Origins 1.62. Job dispatch invokes [job+0x1e0] with its delegate;
  // the bound-call adapter invokes [delegate+8] on the owner at [delegate].
  const Byte invoke[]{0x48,0x8d,0x8b,0xc0,1,0,0,0x48,0x8b,0x11,0x48,0x8b,0x41,0x20,0xff,0xd0};
  const Byte adapter[]{0x48,0x8b,0xc1,0x48,0x8b,0xca,0x48,0xff,0x60,0x08};
  const Byte bind[]{0x48,0x89,0x5d,0x20,0x48,0x8d,0x05,0xd4,0x6e,0xff,0xff};
  const Byte selected[]{0x48,0x89,0x3d,0x5a,0xed,0x91,0x03};
  const Byte main_copy[]{0x48,0x8d,0x97,0xd0,0,0,0,0x48,0x8d,0x8f,0xb0,0x19,0,0,0xe8,0x5c,0x0c,0xfe,0xff};
  const Byte qt_test[]{0x4c,0x8d,0x4e,0x34,0x4c,0x8d,0x46,0x20,0x48,0x8d,0x56,0x10,
                       0x49,0x8d,0x4b,0x50,0xe8,0xc4,0x26,0xfe,0xff};
  return matches(0x8cb744, invoke) && matches(0x15935c0, adapter) && matches(0xa67b81, bind) &&
         matches(0x1305027, selected) && matches(0x964b71, main_copy) && matches(0x93ba77, qt_test);
}

Address field(Address address) { return *reinterpret_cast<const Address*>(address); }

bool is_primary(Address descriptor) {
  // The camera system selects its game display descriptor (0x12ded60 ->
  // 0xa7fb00) and publishes it at 0x1305027. Reflection/shadow resources
  // and unrelated view surfaces do not qualify merely by having similar poses.
  Address selected{};
  return read(image + kSelectedDescriptor, &selected, sizeof(selected)) && selected == descriptor;
}

void expand_for_job(Address job) {
  // This is the native worker thread, with a live object of the validated job type.
  if (field(job + 0x1c8) != image + kMainSetup || field(job + 0x1b0) != image + 0x35ba648 ||
      field(job + 0x1e0) != image + 0x15935c0) return;
  ++setups;
  const Address owner = job - kMainJob;
  if (field(job + 0x1c0) != owner) return;
  const Address descriptor = field(owner), view = field(owner + 8);
  // Constructor 0xa7032a fills both owner links and descriptor+0x740. The
  // render view links back to this same descriptor at +0x5398.
  if (!descriptor || !view || !is_primary(descriptor) || field(descriptor + 0x740) != owner ||
      field(descriptor + 0x5c0) != view || field(view + 0x5398) != descriptor) return;
  ++primary_views;
  // 0x964b7f populated the main visibility record from the render frustum.
  // 0x95c450 and 0x93b880 use the six equations for coarse and leaf tests.
  // Require the planes to be fresh. Other workers have their own volume.
  auto* pass = reinterpret_cast<float (*)[4]>(view + kMainPlanes);
  float planes[6][4];
  std::memcpy(planes, reinterpret_cast<const void*>(view + 0xd0), sizeof(planes));
  if (std::memcmp(pass, planes, sizeof(planes)) != 0) return;
  ++fresh_planes;
  if (!rig::expand_main_planes(planes)) return;
  for (int i = 0; i < 6; ++i) pass[i][3] = planes[i][3];
  ++expanded;
}

Address run_job(Address job) {
  if (rig::expanded_main_visibility()) expand_for_job(job);
  return reinterpret_cast<RunJob>(image + kRun)(job);
}

// This slot is in the executable's static vtable data. A job object cannot be
// destroyed underneath the exchange. A concurrent dispatch sees an intact
// function pointer; both handlers implement the native dispatcher ABI.
bool exchange_dispatch(bool enable) {
  auto* slot = reinterpret_cast<void* volatile*>(image + kJobVtable + 0x48);
  void* original = reinterpret_cast<void*>(image + kRun);
  void* replacement = reinterpret_cast<void*>(run_job);
  void* expected = enable ? original : replacement;
  void* next = enable ? replacement : original;
  DWORD previous{};
  if (!VirtualProtect(const_cast<void**>(slot), sizeof(*slot), PAGE_READWRITE, &previous)) return false;
  bool swapped = InterlockedCompareExchangePointer(slot, next, expected) == expected;
  DWORD ignored{};
  VirtualProtect(const_cast<void**>(slot), sizeof(*slot), previous, &ignored);
  return swapped;
}
}  // namespace

void rig_visibility_on_present() {
  bool requested = rig::expanded_main_visibility();
  std::lock_guard lock(state_lock);
  if (requested == active) return;
  active = requested;
  if (active) {
    static const bool valid = lab_active() && supported();
    installed = valid && exchange_dispatch(true);
    ACO_LOG("rig visibility: main visual job %s", installed ? "armed" : "skipped (signature, lab or slot mismatch)");
  } else {
    if (installed && !exchange_dispatch(false))
      ACO_LOG("rig visibility: main visual job slot changed before restore");
    installed = false;
    ACO_LOG("rig visibility: session setups=%u primary=%u fresh=%u expanded=%u",
            setups.exchange(0), primary_views.exchange(0), fresh_planes.exchange(0), expanded.exchange(0));
  }
}
}  // namespace aco

#pragma once
#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include "ports/anvil12_rows.h"

// The shared base for a rendered second eye in Shadows and Black Flag Resynced (docs/STEREO_PLAN.md, "Design of the
// second eye in the shared base"). A build of its own, anvil12-eyes. So far only its test program runs it.
//   records here: anvil12_eyes_objects.cpp   lists and submission: anvil12_eyes_lists.cpp
namespace anvil12::eyes {
using Microsoft::WRL::ComPtr;

// Copies that can be switched off one at a time, to prove that the test notices: [eyes] off=
enum Copies : unsigned { reserved = 1, placed = 2, committed = 4, constants = 8, predication = 16, queries = 32, indirect = 64, structures = 128 };
struct Settings {
  bool on{}, check{};         // check: name rows that hold the camera and aren't listed
  bool copies{};              // 3D was on at the start: everything has its copy. Else the hooks only keep records
  std::atomic<bool> stereo{};  // second lists are recorded; can change while it runs if there are copies
  double distance{};             // metres to the right
  unsigned off{};
  enum Fault { none, delay, lock } fault{};  // a deliberate fault, to prove that a test of speed notices
};
extern Settings g_set;

// Object pointer to record. Readers never wait. A record stays after its object is gone, and a new object at the
// same address replaces it.
template <class T, size_t N>
class Map {
  std::atomic<const void*> keys_[N]{};
  std::atomic<T*> values_[N]{};
  std::mutex lock_;
  size_t used_{};
  static size_t place(const void* k) { return size_t((UINT64(k) >> 4) * 0x9e3779b97f4a7c15ull >> 40) % N; }

 public:
  T* find(const void* k) const {
    if (!k) return nullptr;
    for (size_t i = place(k);; i = (i + 1) % N) {
      const void* at = keys_[i].load(std::memory_order_acquire);
      if (at == k) return values_[i].load(std::memory_order_acquire);
      if (!at) return nullptr;
    }
  }
  bool set(const void* k, T* v) {  // false: full
    std::lock_guard guard(lock_);
    for (size_t i = place(k);; i = (i + 1) % N) {
      const void* at = keys_[i].load(std::memory_order_relaxed);
      if (at && at != k) continue;
      if (!at && used_ > N / 4 * 3) return false;
      values_[i].store(v, std::memory_order_release);
      if (!at) ++used_, keys_[i].store(k, std::memory_order_release);
      return true;
    }
  }
};

struct Memory {  // an ID3D12Heap
  D3D12_HEAP_DESC desc{};
  ComPtr<ID3D12Heap> right;  // made with the first resource in it that the GPU writes
  std::mutex lock;
};
struct Res {
  ID3D12Resource* left{};
  ComPtr<ID3D12Resource> right;
  UINT64 va{}, right_va{}, size{}, serial{};
  bool written{};  // by the GPU: `right` is the right eye's own. Else `right` holds only its constants
  bool upload{}, cpu{};
  const char *cpu_left{}, *cpu_right{};
  std::once_flag once;
  ID3D12Resource* twin() const { return written ? right.Get() : nullptr; }
};
struct Constants {
  UINT64 va{};
  UINT size{};
};
constexpr UINT nothing_there = 1;  // as a size: no block has it
struct Descriptors {
  D3D12_DESCRIPTOR_HEAP_DESC desc{};
  ID3D12DescriptorHeap* left{};
  ComPtr<ID3D12DescriptorHeap> right;  // none for samplers: both eyes use the game's
  UINT64 cpu{}, gpu{}, right_cpu{}, right_gpu{}, bytes{};
  UINT step{};
  std::vector<Constants> constants;  // per descriptor: a constant view's block, or that a target's view is empty for the right eye
  std::atomic<bool> live{true};
};
struct ConstantRange {
  UINT base, space, count, offset;
};
struct Root {
  struct Param {
    D3D12_ROOT_PARAMETER_TYPE type{};
    UINT base{}, space{};
    std::vector<ConstantRange> constants;
  };
  std::vector<Param> params;
};
using Rule = rows::Rule;  // rows that a shader reads as a camera: the only ones that may move
struct Pipeline {
  std::vector<const Rule*> rules;
};
struct Queries {
  ComPtr<ID3D12QueryHeap> right;  // visibility only
};

void begin_settings();
void note(std::atomic<unsigned>& count, const char* fmt, ...) __attribute__((format(gnu_printf, 2, 3)));
// Once per place in the code: nothing the base can't do may stay silent.
#define EYES_NOTE(...)                          \
  ([&] {                                        \
    static std::atomic<unsigned> count_;        \
    if (!count_.load(std::memory_order_relaxed)) /* only read after the first time: threads would fight over it */ \
      ::anvil12::eyes::note(count_, __VA_ARGS__); \
  }())

void hook_device(ID3D12Device* device);
void hook_list(ID3D12GraphicsCommandList* list);
void hook_queue(ID3D12CommandQueue* queue);
void hook_swapchains();

Res* res_of(ID3D12Resource* resource);  // makes a record for one not seen being made
ID3D12Resource* twin_of(ID3D12Resource* resource);  // nullptr: none
Res* res_at(UINT64 va);
UINT64 right_va(UINT64 va);         // the same address where the GPU writes nothing
UINT64 right_constants(UINT64 va);  // upload memory gets a copy for constants only
Descriptors* heap_at(UINT64 cpu);
Descriptors* heap_at_gpu(UINT64 gpu);
Descriptors* descriptors_of(ID3D12DescriptorHeap* heap);
D3D12_CPU_DESCRIPTOR_HANDLE right_of(D3D12_CPU_DESCRIPTOR_HANDLE handle);
bool right_has(D3D12_CPU_DESCRIPTOR_HANDLE target);  // false: the right eye's view of this target is empty, and can't be cleared
Root* root_of(ID3D12RootSignature* root);
Pipeline* pipeline_of(ID3D12PipelineState* pipeline);
Queries* queries_of(ID3D12QueryHeap* heap);
bool addresses_in(ID3D12CommandSignature* signature);  // its arguments carry buffer addresses
void created_list(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* allocator, ID3D12PipelineState* pipeline, bool open);
void frame();  // each present
void watch(ID3D12Object* object, void (*gone)(void*), void* record);  // when the object ends
void* system_export(const char* name);  // of the real d3d12.dll
extern ComPtr<ID3D12Device> g_device;
extern std::atomic<unsigned> g_frame;
}  // namespace anvil12::eyes

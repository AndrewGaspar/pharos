#pragma once
#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <string>
#include <vector>

// What the probe remembers about the game's Direct3D 12 objects, and the frame being captured.
// Objects are recognised by private data the probe attaches; the records are never freed, so a
// pointer stays valid after the game releases the object (`live` says whether it did).
namespace anvil12 {
using Microsoft::WRL::ComPtr;

struct Heap {
  UINT id{};
  D3D12_HEAP_DESC desc{};
  std::atomic<bool> live{true}, writable{};  // writable: holds a resource the GPU can write
};
struct Resource {
  UINT id{};
  char how{};  // c committed, p placed, r reserved, s swapchain or seen later
  D3D12_RESOURCE_DESC desc{};
  D3D12_HEAP_TYPE heap{};
  bool cpu{};
  UINT64 va{};
  Heap* memory{};
  UINT64 offset{};
  ID3D12Resource* object{};
  std::atomic<bool> live{true};
  bool writable() const {
    return desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  }
};
// One descriptor. kind: t SRV, u UAV, b CBV, r RTV, d DSV, 0 never written.
struct View {
  Resource* res{};
  UINT64 va{};
  UINT size{};
  USHORT format{};
  char kind{};
  UCHAR dimension{};
  UINT mip{};
};
struct DescriptorHeap {
  UINT id{};
  D3D12_DESCRIPTOR_HEAP_DESC desc{};
  UINT stride{};
  UINT64 cpu{}, gpu{};
  View* views{};
  std::atomic<bool> live{true};
};
struct Range {
  D3D12_DESCRIPTOR_RANGE_TYPE type;
  UINT base, space, count, offset;
};
struct Param {
  D3D12_ROOT_PARAMETER_TYPE type{};
  UINT base{}, space{}, count{};
  std::vector<Range> ranges;
};
struct Root {
  UINT id{};
  std::string text;
  std::vector<Param> params;
};
struct Pipeline {
  UINT id{};
  std::string text;
  mutable std::atomic<const void*> rules{};  // of the view build (anvil12_rows.cpp), once it has asked
};
struct Signature {
  UINT id{};
  bool addresses{};  // its GPU-read arguments carry buffer addresses
  std::string text;
};

// --- objects ---
Heap* heap_of(ID3D12Heap* heap);  // nullptr if unknown
void add_heap(void* object);
Resource* resource_of(ID3D12Resource* resource);  // registers one that was not seen being made
void add_resource(void* object, char how, ID3D12Heap* memory = nullptr, UINT64 offset = 0);
void add_descriptor_heap(ID3D12Device* device, void* object);
DescriptorHeap* descriptor_heap_of(ID3D12DescriptorHeap* heap);
Resource* buffer_of(UINT64 va, UINT64& offset);  // the buffer that covers an address
View* view_at(D3D12_CPU_DESCRIPTOR_HANDLE handle);
// The heap a GPU handle points into and its index there.
DescriptorHeap* heap_at(D3D12_GPU_DESCRIPTOR_HANDLE handle, UINT& index);
void write_view(D3D12_CPU_DESCRIPTOR_HANDLE handle, const View& view);
void copy_views(D3D12_CPU_DESCRIPTOR_HANDLE to, D3D12_CPU_DESCRIPTOR_HANDLE from, UINT count);
void add_root(void* object, const void* bytes, SIZE_T size);
Root* root_of(ID3D12RootSignature* root);
void add_pipeline(void* object, std::string text);
Pipeline* pipeline_of(ID3D12PipelineState* pipeline);
void add_signature(void* object, const D3D12_COMMAND_SIGNATURE_DESC& desc, ID3D12RootSignature* root);
Signature* signature_of(ID3D12CommandSignature* signature);
// A small number per object, by kind (queues, lists, fences, query heaps).
UINT id_of(ID3D12Object* object);

std::string name(const Resource* resource);       // R12, or R- for none
std::string name(ID3D12Resource* resource);
std::string name(const View& view);               // t:R12:f71:m0
std::string address(UINT64 va);                   // R12+0x100, or the address if no buffer covers it
std::string digest(const D3D12_SHADER_BYTECODE& code);
std::string format(const char* fmt, ...) __attribute__((format(gnu_printf, 1, 2)));

// --- methods: one entry per hooked method, for the counts ---
struct Method {
  const char* name{};
  char on{};  // l command list, d device, q queue, s swapchain
  unsigned index{};
  std::atomic<bool> seen{};
  std::atomic<unsigned> frame{};  // calls in the captured frame (lists: on the lists submitted in it)
};
void add_method(Method& method, const char* name, char on);
void first_use(Method& method);

// --- recording ---
struct Constants {
  UINT64 va;
  UINT size, base, space;
};
struct Binding {
  UINT64 value{};
  bool set{}, dirty{};
};
struct Stage {
  Root* root{};
  std::vector<Binding> params;
};
// What one command list recorded since its Reset. A list is recorded by one thread at a time.
struct Recording final : IUnknown {
  std::atomic<ULONG> refs{1};
  unsigned epoch{};
  UINT list{};
  std::string text;
  std::vector<unsigned> calls;  // by Method::index
  std::vector<Constants> constants;
  Stage graphics, compute;
  Pipeline* pipeline{};
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override;
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override;
  void line(const char* fmt, ...) __attribute__((format(gnu_printf, 2, 3)));
};
extern std::atomic<unsigned> g_epoch;    // not 0: lists are being recorded for this capture
extern std::atomic<bool> g_capturing;    // the frame itself
inline bool recording() { return g_epoch.load(std::memory_order_relaxed) != 0; }
void start(ID3D12CommandList* list);     // at creation and Reset
Recording* recorded(ID3D12Object* list); // nullptr unless started in this capture
void submit(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists);
void event(const char* fmt, ...) __attribute__((format(gnu_printf, 1, 2)));  // into the captured frame
void presented(const std::string& what);  // each Present, before it is forwarded
void begin_output();
void keep_device(ID3D12Device* device);

// Something that watches every frame, not only a captured one (anvil12_shift.cpp). Nothing in the probe.
struct Follower {
  void (*begin)(ID3D12CommandList*);  // created open, or Reset
  void (*root)(ID3D12CommandList*, bool compute, Root*);
  void (*bind)(ID3D12CommandList*, bool compute, UINT index, UINT64 value);  // a table's handle or a buffer's address
  void (*submit)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);     // before it is forwarded
  void (*present)();
  void (*pipeline)(ID3D12CommandList*, Pipeline*);  // set, or given at begin; nullptr if unknown
  void (*work)(ID3D12CommandList*);                 // a draw or dispatch, direct or indirect, before it is recorded
};
extern const Follower* g_follower;

// `on` text for a switch in anvil12-probe.ini, [probe].
int option(const wchar_t* key, int fallback);

inline void used(Method& method) {
  if (!method.seen.load(std::memory_order_relaxed) && !method.seen.exchange(true)) first_use(method);
}
// Calls the probe makes itself.
extern thread_local unsigned t_inside;
struct Inside {
  Inside() { ++t_inside; }
  ~Inside() { --t_inside; }
};

void hook_device(ID3D12Device* device);
void hook_list(ID3D12GraphicsCommandList* list);
void hook_queue(ID3D12CommandQueue* queue);
}  // namespace anvil12

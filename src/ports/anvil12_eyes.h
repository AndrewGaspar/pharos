#pragma once
#include <d3d12.h>
#include <dxgi.h>
#include <nvsdk_ngx_defs.h>
#include <wrl/client.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core/shown_display.h"
#include "ports/anvil12_map_icons.h"
#include "ports/anvil12_rows.h"

// The shared base for a rendered second eye in Shadows and Black Flag Resynced (docs/STEREO_PLAN.md, "Design of the
// second eye in the shared base"). A build of its own, anvil12-eyes, for its test program and for Resynced in the lab.
//   records here: anvil12_eyes_objects.cpp   lists and submission: anvil12_eyes_lists.cpp
//   3D on and off while the game runs, memory, pictures: anvil12_eyes_switch.cpp
//   one frame's motion texture and constants, on request: anvil12_eyes_record.cpp
namespace anvil12::eyes {
using Microsoft::WRL::ComPtr;

// Copies that can be switched off one at a time, to prove that the test notices: [eyes] off=
enum Copies : unsigned { reserved = 1, placed = 2, committed = 4, constants = 8, predication = 16, queries = 32, indirect = 64,
                        contents = 256,  // what the left eye has when 3D is switched on
                        fed = 512 };     // buffers that aren't written by a shader, but filled from one that is
struct Settings {
  bool on{}, check{};         // check: name rows that hold the camera and aren't listed
  bool dlss{};                // follow the game's DLSS calls, for one of the right eye's own
  bool tracing{};             // 3D also while the game traces rays. The mod refuses that until somebody has seen it
  bool generate{};            // [fg] enabled=1 at the start: a present thread of ours, and frame generation for both eyes. anvil12_eyes_generate.cpp
  bool hold_generator{};      // the game's DLSS frame generation is kept off: anvil12_eyes_framegen.cpp
  bool shaders{};             // write the G-buffer's shaders that have no name beside the log, as the game brings them. Local use only
  unsigned report = 512;      // frames from one line about the constants to the next
  int helpers = 5;            // threads that help with a submission's constants
  UINT64 cached{};            // upload memory in blocks of this size is made readable for the CPU: see cached_memory()
  std::atomic<unsigned> streaming_check{};  // every so many frames the log says how far the eyes' tables of loaded geometry are apart; 0: never. For the lab
  std::atomic<unsigned> exposure_check{};   // the same for the exposure that each eye has: both values, and how much brighter the right eye is
  std::atomic<bool> copies{};  // everything has its copy. Else the hooks only keep records
  std::atomic<bool> stereo{};  // second lists are recorded; needs the copies
  std::atomic<bool> submit{};  // and submitted
  unsigned off{};
  // A deliberate fault, to prove that a test notices: of speed; torn: distance and groups change one after the other;
  // rewrite: a block that was submitted is written anew when another shader joins; early: distance and groups change while the GPU
  // may still read what was moved by the old ones; history: both eyes' DLSS share one;
  // rest: what the GPU is to copy of the constants stays as it was; nolist: its list can't be made, so the CPU has to copy; seldom: that in 16 frames of 32. old: lists
  // without a second one never end; rays: ray tracing that begins doesn't stop the right eye's lists.
  // still: what NVIDIA's held-off generator does with the finished picture isn't repeated for the right eye; once: until that was noticed.
  // trusting: what rays are traced against isn't looked at (anvil12_eyes_boxes.cpp). bare: nor are there barriers of ours around what is built for rays.
  // quads: what the game draws after its HUD's pass isn't noticed. narrow: the room for what runs once has to grow within a list; full: and may not.
  // unfilled: calls of the map's interface that go to the card for one eye alone get no draws; leftover: and still hold what was there before; aside: the viewport isn't set back.
  // few: a recorded frame has room for one block of a kind. whole: the glide's count takes a block for new when any of its rows is; direct: it only sees what the direct queues read;
  // stale: it judges a row by the last frame's camera until this frame's is known;
  // lag: a rule that joins later in the frame makes a held block count as up to date.
  enum Fault { none, delay, lock, alone, torn, rewrite, early, history, rest, nolist, seldom, old, rays, owner, near_heaps, still, once, quads, narrow, full, whole, direct, few, stale, lag, unfilled, leftover, aside, bare, trusting } fault{};
};
extern Settings g_set;

// How far the right eye is to the right, in metres, and which groups of rows move. Always changed and read together.
struct Moves {
  double distance{};
  rows::Groups groups;
  bool lamplight{};  // and the lamps' places and shadow matrices, which no row holds: anvil12_eyes_lamps.cpp
  bool operator==(const Moves&) const = default;
};
void publish(const Moves& moves);  // what is wanted
Moves published();
Moves moving();                    // what is in use
void move_by(const Moves& moves);  // only when the GPU is done with all that was moved by others

// Object pointer to record. Readers never wait. A record stays after its object is gone, but isn't found any more: the next object at that address may come
// from a call that isn't followed (a swapchain's buffer), and must not be taken for the old one.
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
  void drop(const void* k, T* v) {  // the object is gone. Not if another one's record is there already
    std::lock_guard guard(lock_);
    for (size_t i = place(k); keys_[i].load(std::memory_order_relaxed); i = (i + 1) % N)
      if (keys_[i].load(std::memory_order_relaxed) == k) return void(values_[i].compare_exchange_strong(v, nullptr, std::memory_order_acq_rel));
  }
};

// Each hook's own part runs inside one, so that 3D can be switched while no thread is in such a part. Coming in costs no
// shared write: whoever closes the gate makes the other processors show what they have written.
class Gate {
 public:
  Gate();
  ~Gate();
};
class ClosedGate {  // no other thread is in, and none comes in
 public:
  ClosedGate();
  ~ClosedGate();
};

struct Res;
struct Memory {  // an ID3D12Heap
  ID3D12Heap* left{};
  D3D12_HEAP_DESC desc{};    // as the game asked for it
  bool cached{};
  ComPtr<ID3D12Heap> right;  // made with the first resource in it that the GPU writes
  std::mutex lock;
  std::vector<Res*> placed;  // in it, while they live
};
struct Res {
  ID3D12Resource* left{};
  ComPtr<ID3D12Resource> right;
  UINT64 va{}, right_va{}, size{}, serial{};
  bool writable{};             // the GPU can write it
  // Or it is filled from something that is, often after it was read in the same list (Resynced's R301 and R303, in every
  // frame): the right eye would already see the new content.
  std::atomic<bool> fed{};
  std::atomic<bool> same{};        // passes that give both eyes the same write it ("watch same")
  std::atomic<unsigned> filled{};  // from such a one, not `fed`: the first frame, plus 1
  bool written{};              // and `right` is the right eye's own. Else `right` holds only its constants
  bool upload{}, cpu{};        // the CPU writes it; the CPU reads it
  bool cached{};               // `upload`, and the CPU can read it quickly: made so by us
  std::atomic<bool> told{};    // the log has said that only the left eye fills it
  std::atomic<bool> gone{};
  bool gpu_fills{};            // the right eye's constants lie where the GPU may copy to
  const char* cpu_left{};
  std::atomic<char*> cpu_right{};
  // How it was made, for a copy that is made later.
  Copies kind{};
  Memory* memory{};
  UINT64 at{};
  D3D12_HEAP_PROPERTIES properties{};
  D3D12_HEAP_FLAGS flags{};
  D3D12_RESOURCE_DESC desc{};
  // A texture's state after all that was submitted: one for all parts, or one for each. A buffer's ends with each submission.
  std::vector<UINT> state;
  std::vector<UINT> right_state;  // the copy's: the right eye's lists aren't submitted all the time
  // Of those that share memory the last one has the content. Resynced's aliasing barriers name nobody (captured), so every barrier for a resource counts, and
  // each discard, clear and copy into it: only the one that has the memory may be used.
  UINT64 activated{};
  ID3D12Resource* twin() const { return written ? right.Get() : nullptr; }
};
struct View {
  enum Kind { srv, uav, rtv, dsv } kind;
  bool described;
  Res *res, *counter;
  union {
    D3D12_SHADER_RESOURCE_VIEW_DESC s;
    D3D12_UNORDERED_ACCESS_VIEW_DESC u;
    D3D12_RENDER_TARGET_VIEW_DESC r;
    D3D12_DEPTH_STENCIL_VIEW_DESC d;
  };
};
struct Constants {  // what a descriptor is: a constant view's block, or a View, or nothing
  UINT64 va{};
  UINT size{};
  bool view{};  // va is a View*, and size 0
};
struct Descriptors {
  D3D12_DESCRIPTOR_HEAP_DESC desc{};
  ID3D12DescriptorHeap* left{};
  ComPtr<ID3D12DescriptorHeap> right;  // none for samplers: both eyes use the game's
  UINT64 cpu{}, gpu{}, right_cpu{}, right_gpu{}, bytes{};
  UINT step{}, within{};  // within: the bits of a handle below a step
  std::vector<Constants> constants;  // per descriptor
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
    std::vector<ConstantRange> writes;  // unordered access views
    std::vector<ConstantRange> reads;   // shader resource views
    UINT count{};                       // of descriptors in the table; ~0: no end
  };
  std::vector<Param> params;
  ID3D12RootSignature* object{};
};
using Rule = rows::Rule;  // rows that a shader reads as a camera: the only ones that may move
struct Pipeline {
  std::vector<const Rule*> rules;
  UINT64 spaces{};       // a bit for each b0/space that a rule names: most uses end there
  std::string shaders;   // digests
  bool blurs{};          // the game's motion blur
  bool rays{};           // asks for rays: Resynced has no ray tracing pipelines, only such compute shaders
  bool composes{};       // puts the HUD over the finished scene
  rows::Once once;       // where it writes, if it is a pass that both eyes may share
  std::vector<rows::Slot> same;  // where it writes, if that is the same for both eyes in any case
  bool interface_{};     // draws the HUD's elements; for these alone the two below are filled
  std::string layout;    // of its vertices, for the recording
  UINT colour{};         // of a vertex of the first buffer: bytes from the start, four of them
  bool corners{};        // and its place is there, with x and y as the first two numbers; and the shader never asks for the pixel's: fit for a moved viewport
  UINT element = ~0u;    // the element's number: bytes from the start of a vertex, or of an instance in the second buffer
  bool element_each{};   // the latter, which goes on after `element_rate` instances (0: never)
  UINT element_rate{};
};
struct Queries {
  ID3D12QueryHeap* left{};
  ComPtr<ID3D12QueryHeap> right;  // visibility only
  D3D12_QUERY_HEAP_DESC desc{};
  std::atomic<bool> gone{};
};

void note(std::atomic<unsigned>& count, const char* fmt, ...) __attribute__((format(gnu_printf, 2, 3)));
// Once per place in the code: nothing the base can't do may stay silent.
#define EYES_NOTE(...)                          \
  ([&] {                                        \
    static std::atomic<unsigned> count_;        \
    if (!count_.load(std::memory_order_relaxed)) /* only read after the first time: threads would fight over it */ \
      ::anvil12::eyes::note(count_, __VA_ARGS__); \
  }())
// The same once for each kind of what runs once for both eyes: a word about the splashes must not hide the one about the streaming.
#define EYES_NOTE_OF(kind, ...)                              \
  ([&] {                                                     \
    static std::atomic<unsigned> counts_[rows::kinds];       \
    if (!counts_[kind].load(std::memory_order_relaxed))      \
      ::anvil12::eyes::note(counts_[kind], __VA_ARGS__);     \
  }())

void hook_device(ID3D12Device* device);
void hook_list(ID3D12GraphicsCommandList* list);
void hook_queue(ID3D12CommandQueue* queue);
void hook_swapchains();

std::string described(const Res& r);  // name, size and format, for the log
Res* res_of(ID3D12Resource* resource);  // makes a record for one not seen being made
ID3D12Resource* twin_of(ID3D12Resource* resource);  // nullptr: none
ID3D12Resource* twin_if_known(ID3D12Resource* resource);  // the same for a pointer that may be to one that is gone: it is only looked up
unsigned scratches();
Res* res_at(UINT64 va);
UINT64 right_va(UINT64 va);         // the same address where the GPU writes nothing
UINT64 right_constants(UINT64 va);  // upload memory gets a copy for constants only
Descriptors* heap_at(UINT64 cpu);
Descriptors* heap_at_gpu(UINT64 gpu);
Descriptors* descriptors_of(ID3D12DescriptorHeap* heap);
void remake(const Constants& c, bool right, D3D12_CPU_DESCRIPTOR_HANDLE at);  // the same constant or shader resource view in a heap of ours; an empty one if its resource is gone
const View* view_at(D3D12_CPU_DESCRIPTOR_HANDLE handle);  // nullptr: not a view, or not seen
D3D12_CPU_DESCRIPTOR_HANDLE right_of(D3D12_CPU_DESCRIPTOR_HANDLE handle);
bool right_has(D3D12_CPU_DESCRIPTOR_HANDLE target);  // false: the right eye's view of this target is empty, and can't be cleared
Root* root_of(ID3D12RootSignature* root);
Pipeline* pipeline_of(ID3D12PipelineState* pipeline);
Queries* queries_of(ID3D12QueryHeap* heap);
bool addresses_in(ID3D12CommandSignature* signature);  // its arguments carry buffer addresses
bool only_draws(ID3D12CommandSignature* signature);    // its arguments are one draw with indices each, without a gap
void created_list(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* allocator, ID3D12PipelineState* pipeline, bool open);
HRESULT make_twin(Res& r, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear);
// A copy, or a query's result (no `from`), goes into this resource. Told whether 3D is on or not.
void feeds(ID3D12Resource* to, ID3D12Resource* from);
unsigned left_shared();  // buffers filled from what is the same for both eyes, since the last call
extern std::atomic<unsigned> g_fed;  // buffers found this way
bool make_copies();  // of everything there is, with the gate closed; false: something couldn't be made
void drop_copies();
std::vector<Res*> all_resources();
struct Need {
  UINT64 heaps{}, committed{}, reserved{}, constants{};  // constants: in system memory; those in the card's own count as committed
};
Need needed();

// One frame on request, anvil12_eyes_record.cpp ([eyes] record=)
namespace record {
void ask();                       // from the next frame on
void frame(ID3D12CommandQueue* queue);  // before each present, after what belongs to the frame
bool wanted();                    // cheap: lists and submissions look every time
bool gbuffer(UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* targets);  // these are the five; remembers which one holds the motion
// Before a barrier that ends drawing into the motion texture, on both lists: copies it. The numbers of the copies go to `copies`.
void before(ID3D12GraphicsCommandList* left, ID3D12GraphicsCommandList* right, UINT n, const D3D12_RESOURCE_BARRIER* b, std::vector<UINT>& copies);
void sent(ID3D12CommandQueue* queue, const std::vector<UINT>& copies);  // submitted, in this order
bool blocks_now();                // this submission's constants are of the frame that is recorded
void block(UINT64 va, const char* what, const Pipeline* pipeline, UINT space, const float* left, const float* right, UINT bytes);
}  // namespace record

// The interface's vertices, elements and camera for some frames, anvil12_eyes_interface.cpp ([eyes] interface=)
namespace interface_ {
struct Bound {  // on a list
  D3D12_VERTEX_BUFFER_VIEW vertices{}, instances{};  // the first two buffers
  D3D12_INDEX_BUFFER_VIEW indices{};
  D3D12_VIEWPORT viewport{};  // the first of
  UINT viewports{};
  D3D12_RECT scissor{};
  Res* target{};
  DXGI_FORMAT format{};
};
struct Call : Bound {  // of one of its shaders, as it was recorded
  const Pipeline* pipeline{};
  Descriptors *heap{}, *list_heap{}, *textures_heap{};
  UINT64 at{}, list_at{}, textures_at{};  // b0/space3 (without a heap: its address), t0/space3 and t0/space30
  Res *args{}, *count{};                   // without args: `direct`
  UINT64 args_at{}, count_at{};
  UINT draws{}, direct[5]{};
};
struct Item {  // a copy into a buffer for vertices, or a call
  Res* to;
  UINT64 at;
  Res* from;
  UINT64 first, bytes;
  std::shared_ptr<Call> call;
};
void start(bool on);  // [eyes] interface_keep, once
bool keeps();         // cheap, like records()
bool records();
void ask(unsigned name, unsigned frames);
void copied(std::vector<Item>& items, ID3D12Resource* to, UINT64 at, ID3D12Resource* from, UINT64 first, UINT64 bytes);
void called(std::vector<Item>& items, const Bound& bound, const Pipeline* pipeline, const Root* root, const std::vector<UINT64>& tables, ID3D12Resource* args, UINT64 args_at, UINT draws, ID3D12Resource* count, UINT64 count_at, const UINT* direct);
void submitted(const std::vector<Item>& items);
void camera(const float* block, UINT count);
void frame(UINT width, UINT height);
}  // namespace interface_
bool written_by_cpu(Res* r, UINT64 at, UINT64 n, void* to);  // reads that; false: it isn't such a buffer, or not all of it

// The world map's icons on its land, anvil12_eyes_worldmap.cpp ([stereo] markers=)
namespace worldmap {
constexpr UINT most_draws = 512, most_runs = 6;  // of a call of the game's; and how many of ours it becomes
struct Draw {
  UINT indices, instances, first;
  INT base;
  UINT instance;
};
struct Call {  // one of the interface, recorded as several of ours
  ComPtr<ID3D12Resource> buffer;  // `most_runs` times `draws` draws; ours with an odd number are the land's
  Draw* cpu{};
  const Pipeline* pipeline{};
  Descriptors* heap{};
  UINT64 at{};  // b0/space3 in it, or without a heap its address
  Res* args{};
  UINT64 args_at{};
  UINT draws{};
  D3D12_VERTEX_BUFFER_VIEW vertices{};
  D3D12_INDEX_BUFFER_VIEW indices{};
  float width{}, height{};
  map_icons::Shift shift{};
  bool filled{};
};
struct Item {  // of a list: a copy into a buffer for vertices or indices, or a call
  Res* to;
  UINT64 at;
  Res* from;
  UINT64 first, bytes;
  std::shared_ptr<Call> call;
};
void want(bool on);
bool on();  // cheap
void copied(std::vector<Item>& items, ID3D12Resource* to, UINT64 at, ID3D12Resource* from, UINT64 first, UINT64 bytes);
std::shared_ptr<Call> take(std::vector<Item>& items, const interface_::Bound& bound, const Pipeline* pipeline, const Root* root, const std::vector<UINT64>& tables, ID3D12Resource* args, UINT64 args_at,
                           UINT draws, ID3D12Resource* count);
void submitted(const std::vector<const std::vector<Item>*>& lists, bool both);
void frame();
void forget();
}  // namespace worldmap

// Whether the right eye may trace against what was built for the left one, anvil12_eyes_boxes.cpp
namespace boxes {
enum Why { fine, after, around, unknown };  // a list builds after it has traced; the boxes move with the camera; the CPU didn't write them
struct Items {                              // of a list
  struct Copy {
    ID3D12Resource* to;
    UINT64 a;
    Res* from;
    UINT64 b, n;
    UINT works;
  };
  struct Built {
    UINT64 to;
    Res* from;  // where the CPU writes the boxes; null: not known,
    const char* why;  // for this reason
    UINT64 at;
    UINT count;
  };
  std::vector<Copy> copies;  // the last 64, in a ring; `from` only if the CPU writes there
  UINT copied{};             // all of them
  std::vector<Built> built;
  UINT works{};  // passes so far that may write anything
  bool world{};  // draws into the G-buffer, so into the world
  UINT drawn{};  // that often so far
  UINT passes{}, repeated{};  // that trace rays, on the game's list and on the right eye's
};
void begin(Items& items);
void copied(Items& items, ID3D12Resource* to, UINT64 a, ID3D12Resource* from, UINT64 b, UINT64 n);
void built(Items& items, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC& d);
struct Finding {
  Why why;
  const char* detail;  // or null
  UINT builds{}, compared{};  // if it is fine: how many were looked at, and how many of them were compared and lie at places in the world
};
Finding check(const Items& items);       // when it is submitted
void camera(const camera::Main& main);  // of the last submission, 3D or not: what moves is measured by it
void traced(UINT passes, UINT repeated);  // that the card has got now, of the game's lists and of the right eye's
void report(unsigned frame);             // to the log, every `report` frames
void drew(unsigned frame, UINT calls);  // into the G-buffer
UINT drawn(unsigned frame);             // in the frame before this one
void forget();
}  // namespace boxes

// What NVIDIA's library records on a list, and the objects it makes meanwhile, is its own: nothing of it is repeated or gets a copy.
extern thread_local int t_alone;
class Alone {
  void* list_{};
  bool active_{};

 public:
  explicit Alone(ID3D12GraphicsCommandList* list);
  ~Alone();
};
ID3D12GraphicsCommandList* second_of(ID3D12GraphicsCommandList* list);  // nullptr: none, or the right eye's lists aren't submitted now
void sends(ID3D12GraphicsCommandList* list, const std::shared_ptr<std::atomic<bool>>& sent);  // set when its second list is submitted
void upscales(ID3D12GraphicsCommandList* list);  // DLSS is recorded on it now, for the glide's count
void sends_turn(ID3D12GraphicsCommandList* list, const std::shared_ptr<std::atomic<bool>>& sent);  // when it is, with its second one or without
camera::Main main_camera();   // of the last submission
unsigned moves_changed();      // how often distance or groups have changed
int screen_shift(UINT width);  // pixels, for each eye

// The right eye's DLSS, anvil12_eyes_dlss.cpp
namespace dlss {
void follow();          // after the first device, before the game looks for NGX
UINT64 needed();         // bytes, about: a second feature for each of the game's
const char* trouble();  // why the right eye has none though the left one's draws; nullptr: all is well
void give_back();       // with the gate closed and the GPU idle
struct Moved {
  int by;      // whole pixels, the left eye's picture to the left and the right one's to the right
  UINT width;  // of the picture
};
Moved moved();  // as recorded last
// NVIDIA's calls themselves, past those that are followed. `limits` may be missing.
struct Calls {
  NVSDK_NGX_Result (*create)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
  NVSDK_NGX_Result (*evaluate)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, void*);
  NVSDK_NGX_Result (*release)(NVSDK_NGX_Handle*);
  NVSDK_NGX_Result (*allocate)(NVSDK_NGX_Parameter**), (*limits)(NVSDK_NGX_Parameter**);
  NVSDK_NGX_Result (*destroy)(NVSDK_NGX_Parameter*);
};
const Calls* calls();  // nullptr: no NGX, or it isn't followed
// NVIDIA's guide: NGX isn't safe from two threads. While we generate frames, the game's calls and ours take turns. After a Gate, never before one.
std::unique_lock<std::recursive_mutex> turn();
}  // namespace dlss

// The GPU copies what no rule can move, anvil12_eyes_tails.cpp. All with the submission's locks held.
namespace tails {
constexpr int queues = 4;  // that read constants
constexpr UINT page = 256;  // constant views start and end at multiples of this
struct Copied {
  UINT64 runs{}, bytes{};
};
int open(ID3D12CommandQueue* queue);  // -1: not this time. Else the number to use below
void add(int queue, Res* res, UINT64 from, UINT64 to);
ID3D12CommandList* close(int queue, Copied& copied);  // to be submitted before those that read the copies; nullptr: it failed, or nothing was added
UINT64 serial(int queue);             // of the last list that was closed
bool done(int queue, UINT64 serial);  // the GPU has run it
void gone(ID3D12CommandQueue* queue);
void forget();                        // with the GPU idle
}  // namespace tails

// Records of lamps for the right eye's camera, anvil12_eyes_lamps.cpp
namespace lamps {
struct Records {  // of one copy that a list of the game makes; ours goes to the right eye's buffer
  ComPtr<ID3D12Resource> buffer;
  char* cpu{};
  Res* from{};
  UINT64 first{}, bytes{};
  bool shadows{}, filled{};
};
void turn(bool on);
bool on();
std::shared_ptr<Records> take(ID3D12Resource* to, UINT64 at, ID3D12Resource* from, UINT64 first, UINT64 bytes);  // nullptr: it is something else
void fill(const std::vector<Records*>& all, const camera::Main& camera, double distance);  // just before they are submitted
void report(double frames);
void forget();  // with the GPU idle
}  // namespace lamps

// Passes that run once for both eyes: a simulation of particles ([eyes] share=splashes), the layout of plants (share=plants), what the game loads of its fine geometry (share=streaming), the automatic exposure (share=exposure). anvil12_eyes_particles.cpp. All but turn() and check() belong to one list, and to
// the thread that records it.
namespace particles {
struct Range {  // of a buffer; or a texture of one texel: `to` is then the bytes that it takes in the room
  Res* res;
  UINT64 from, to;
};
struct Shared {  // by one list since its Reset
  struct Seen {  // the view that a pass wrote through, when it was recorded
    const Descriptors* heap;
    UINT64 at;
    Range range;
    rows::Kind kind;
  };
  struct Room {  // where the left list leaves its results for the right one
    ComPtr<ID3D12Resource> buffer;
    UINT64 used{};  // by this list, from the beginning: each settle() gets a place of its own behind the last one's
    UINT64 all{};   // of this kind by this list, in every room that it has had
  };
  rows::Kind kind{};             // what `pending` is of: only one at a time
  std::vector<Range> pending;    // written by the left list alone, and not in the right eye's buffers yet
  std::vector<Seen> seen;
  Room rooms[rows::kinds];      // that of `kind` has room for `pending` behind what is used
};
void turn(const std::string& share);
bool on(rows::Kind kind);
bool take(Shared& s, const Pipeline& pipeline, const Root& root, const std::vector<UINT64>& values);  // true: the right list leaves this pass out
bool touched(const Shared& s, UINT n, const D3D12_RESOURCE_BARRIER* b);  // by one of these barriers, so settle() has to come first
void settle(Shared& s, ID3D12GraphicsCommandList* left, ID3D12GraphicsCommandList* right);  // before it, the caller sees to it that the room of this kind lives until the GPU is done
bool checked(rows::Kind kind);  // the log is to say how far the eyes are apart in this: [eyes] streaming_check, exposure_check
void look(const Pipeline& pipeline, const Root& root, const std::vector<UINT64>& values);  // remembers the largest buffer that such a pass writes, for drift()
void drift(ID3D12CommandQueue* queue);  // between two frames: compares both eyes' buffers
void same_for_both(const Pipeline& pipeline, const Root& root, const std::vector<UINT64>& values);  // marks what this pass writes
void check(ID3D12CommandQueue* queue, const Shared& s);  // just before both lists are submitted
void report(double frames);
void forget();
}  // namespace particles
// The game's DLSS frame generation, held off: anvil12_eyes_framegen.cpp
namespace framegen {
void follow();   // before Streamline is loaded
bool held();     // the game asked for it and didn't get it
const char* maker();  // the frame generator that is calling us now, from the stack; null: none
bool kept_off();      // nothing that asks NVIDIA's for frames gets past us
struct Wish {
  bool on;
  unsigned multiplier;  // pictures for each drawn one
  bool automatic;       // the game leaves the multiplier to NVIDIA's
};
Wish wish();          // what the game's menu asks for
bool sleep_known();   // the game waits for Reflex through us, in the last second
int64_t slept();      // microseconds that it did so since the last call
}  // namespace framegen
// The finished picture without the HUD, for frame generation: anvil12_eyes_hud.cpp
namespace hud {
struct Clean {  // of one frame, as the display gets it: half the window's width for each eye. All can be read by a shader (not a pixel shader)
  UINT width{}, height{};
  DXGI_FORMAT format{};                // the window's
  ComPtr<ID3D12Resource> without[2];  // of the left and right eye: what NVIDIA's generator could also get as "HUDLess"
  ComPtr<ID3D12Resource> layer[2];    // 8 bits each: the picture with the HUD as the game's pass left it, and how much the HUD covers (alpha)
};
struct Pass {  // of the game's, that has just been recorded on both lists
  ID3D12GraphicsCommandList *left, *right;
  const Root* root;
  const std::vector<UINT64>* tables;  // that are bound
  ID3D12DescriptorHeap* samplers;    // may be null
  UINT x, y, z;
};
struct Caught {
  struct Seen {  // a descriptor that the pass was recorded with
    const Descriptors* heap;
    UINT64 at;
    Constants was;
  };
  std::shared_ptr<Clean> clean;
  std::shared_ptr<void> room;  // what the commands need besides
  std::vector<Seen> seen;
};
void want(bool on);  // asked for, and frames are generated
bool wanted();
// Records the pass once more without the HUD, on both lists. Afterwards heaps, pipeline and tables are ours, and the caller puts the game's back. False:
// it can't be done here, and nothing was recorded. Both `clean` and `room` must live until the lists have run.
bool take(const Pass& pass, Caught& out);
bool holds(const Caught& caught);  // as the lists were just submitted: the game's descriptors are still what they were at the recording
void forget();                     // with the GPU idle
}  // namespace hud
// Frame generation for both eyes, with NVIDIA's generator and our own present thread: anvil12_eyes_generate.cpp. Without g_set.generate nothing of it runs.
namespace generate {
struct Wish {
  bool on{};              // [fg] enabled
  unsigned multiplier{};  // 0: the game's menu decides
  bool automatic{};       // instead: as many as it takes to reach `hz`, between the next two
  unsigned low{}, high{};
  unsigned hz{};          // pictures a second to stay under; 0: the display's own
  bool hudless{};         // the generator gets the picture without the HUD, which is put over its pictures afterwards
  bool nearer{};          // each generated picture gets the HUD of the drawn one that is nearer in time, not always the newer one's
};
void want(const Wish& wish);
// Makes the swapchain by `make`, on a queue of our own if frames are to be generated for it.
HRESULT chain_made(IUnknown* queue, IDXGISwapChain** out, const std::function<HRESULT(IUnknown*)>& make);
void camera(const float* block);  // the main view's constants, as the game wrote them
bool caught(ID3D12CommandQueue* queue, const std::shared_ptr<hud::Clean>& clean);  // its lists were submitted; true: a frame has it, and holds it as long as it is used
void begins(ID3D12CommandQueue* queue);  // before the game's lists are submitted there: marks a frame's first ones, for the time that the card needs
void sent(ID3D12CommandQueue* queue, bool both);  // the lists of guides() were submitted there, just now: what the camera is now belongs to them. Not both: the left eye's alone
// After both eyes' DLSS, on their lists: copies of motion and depth, moved to the side by as much as the pictures (`by` of `width` pixels).
void guides(ID3D12GraphicsCommandList* left, ID3D12GraphicsCommandList* right, const NVSDK_NGX_Parameter* params, int flags, int by, UINT width, bool reset);
bool resizing(IDXGISwapChain* chain);       // before the swapchain's buffers change; false: they can't
IUnknown* queue_of(IDXGISwapChain* chain);  // ours, if the chain is on it
// What the game's present does for such a chain, after before_present(). False: it isn't one.
bool present(IDXGISwapChain* chain, UINT sync, UINT flags, HRESULT& result);
unsigned frame_limit();  // microseconds that a frame of the game's takes at least, while frames are generated; else 0
std::string status();    // for the player, at most 48 letters
UINT64 needed();         // bytes, about
bool settled();          // nothing is left to show. Before the gate is closed: whatever sits below us in Present can make calls of its own
void give_back();        // with the gate closed and the GPU idle
}  // namespace generate
// Points an export at `to`, by a jump near the module; `original` gets what it was before that happens. Room for the jumps: `thunks`, null at first.
bool replace_export(HMODULE module, const char* name, void* to, BYTE*& thunks, void** original = nullptr);
void read_upload(void* to, const char* from, size_t bytes);  // what the CPU may only read slowly

// Both eyes in the game's picture, for a display that splits it: anvil12_eyes_output.cpp
namespace output {
extern std::atomic<bool> g_swap, g_difference, g_pointer;  // pointer: drawn into both eyes, at the depth of what is under it
bool told_3d();  // Quiver has started the game for a display in 3D
void begin();
bool paired();  // the window shows a pair
void present(IDXGISwapChain* chain, ID3D12CommandQueue* queue, ID3D12Resource* left, ID3D12Resource* right);  // right = null: the left eye's in both halves
void rest(const aco::Flat& why);
void look(IDXGISwapChain* chain);  // before 3D is on: whether this window could show a pair
bool wanted();                     // it could, as last looked
bool unwanted();                   // a pair is drawn, and for three seconds only another place or display could have shown it, or
bool broken();                     // our own part of it failed
bool done();
struct Drawn {
  unsigned frame{~0u};
  bool both{};     // both eyes' own pictures; else one in both halves, or their difference
  bool swapped{};  // the right eye's is on the left
};
Drawn drawn();                     // the last pair
}  // namespace output

// The switch, anvil12_eyes_switch.cpp
bool gpu_tails();  // [eyes] tails=
int readers();  // helpers that may read the game's constants at a time
int batch();    // blocks that a thread takes at a time when it reads them
void before_present(IDXGISwapChain* chain);
void swapchain_made(IDXGISwapChain* chain, IUnknown* queue);
void queue_made(ID3D12CommandQueue* queue, const D3D12_COMMAND_QUEUE_DESC& desc);
bool foreign(ID3D12CommandQueue* queue);  // frame generation's: its lists aren't repeated
void submitted(ID3D12CommandQueue* queue, UINT without_second);
void motion_blurred();   // the game's motion blur is recorded, once a frame
unsigned last_blurred();  // the frame; ~0u: never
void rays_traced();      // the game builds what it traces rays against, or traces them
bool rays_lately();      // it did
// The right eye would see something wrong: 3D goes off, from this submission on, or doesn't come on. drawn: boxes::drawn, by which a load is told from the world.
void rays_unfit(const boxes::Finding& found, UINT drawn);
void rays_fit(const boxes::Finding& found);  // what was built now is right for both eyes
bool rays_kept_out();    // it did lately, or its settings say that it will, and tracing=0
void other_code_drew();  // DLSS on NVIDIA cards records past the list's own methods
void forget_blocks();
bool no_list_open();     // for both eyes: anvil12_eyes_lists.cpp
bool switched_on();
namespace comfort {  // less 3D in close-ups and with long lenses: anvil12_eyes_comfort.cpp
void want(double percent);  // stereo.max_crossed
void look(ID3D12GraphicsCommandList* left, const NVSDK_NGX_Parameter* params, bool reset);
bool seen(std::vector<float>& depth);  // 1080 places all over the picture, as the depth picture has them, some frames old; false: none yet
double limited(double wanted, bool in_use, const std::function<bool()>& idle);
UINT64 newest_look();  // the newest whose list was sent; 0: none
// Metres, for each part of the picture: so much of it is nearer. That look's list has run; false: its place has been used again.
bool nearest_at(UINT64 look, const camera::Main& camera, const double (&parts)[3], double (&metres)[3]);
}  // namespace comfort
namespace glide {  // counts what a glide of the distance in play would meet, [eyes] glide_count=: anvil12_eyes_glide.cpp
constexpr int queues = 4;
void start(unsigned every);  // frames for each word in the log; 0: off. Once
bool counts();               // cheap
int begins(ID3D12CommandQueue* queue);  // a submission on it, with its order_of() held until sent(). Its number below, or -1
UINT64 value(int queue);     // what this submission signals
void sent(ID3D12CommandQueue* queue);
void done(UINT64 (&until)[queues]);
void gone(ID3D12CommandQueue* queue);
void met(const Pipeline* by, UINT size, bool held, unsigned run, unsigned& step);  // a block with moved rows, at its first use in a frame
void written(unsigned& step);
struct Row {
  const rows::Rule* rule;
  UINT row;
  enum Whose : UINT8 { now, before, part, none, early } whose;  // part: of a matrix that starts at a row before it; none: the camera isn't found there; early: not judged,
};                                                              // as this frame's camera wasn't known yet
bool judges(const camera::Main& camera);  // whose camera a row holds: only in some frames, and only while the two stand clearly apart
void judge(const std::vector<const rows::Rule*>& rules, const std::vector<camera::Field>& fields, UINT size, std::vector<Row>& rows);
void judged(const std::vector<Row>& rows);
void early();                  // a block with moved rows was written before this frame's camera was known
void camera_again();           // the main camera changed a second time within a frame
void joined(bool same_frame);  // a rule came to a block that had been used already, and moved more of its rows
void took(LONGLONG ticks);     // the count itself
void upscaled(unsigned recorded_in);  // DLSS for both eyes is submitted
void frame();
}  // namespace glide
double convergence();  // metres to the screen; 0: the eyes look in parallel, and the horizon lies on it
void read_settings(bool first);
void watch(ID3D12Object* object, void (*gone)(void*), void* record);  // when the object ends
void* system_export(const char* name);  // of the real d3d12.dll
extern ComPtr<ID3D12Device>& g_device;
extern std::atomic<unsigned> g_frame;
extern std::atomic<UINT64> g_activations;  // counts who took shared memory last
}  // namespace anvil12::eyes

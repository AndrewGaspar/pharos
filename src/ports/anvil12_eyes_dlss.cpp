// DLSS for the right eye (docs/STEREO_PLAN.md, "DLSS for each eye"), as Fanous does it for Mirage (bifrost_game_ngx.cpp): below Streamline,
// at the exports of the driver's _nvngx.dll. Each DLSS feature of the game gets a second one with its own history. After the game's evaluation
// the second one runs on the right eye's list, with that eye's textures and all other values as the game set them. It is made when the right
// eye first needs it: the game makes its own long before 3D is switched on.
// Off until [eyes] dlss=1. Without it, or if the right eye's can't work, 3D isn't there while DLSS draws.
#include <nvsdk_ngx_defs.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <utility>

#include "core/log.h"
#include "dlss/ngx.h"
#include "ports/anvil12_eyes_hook.h"

namespace anvil12::eyes {
// Export addresses are 32-bit offsets from the module, so they lead to a jump within 4 GiB above it. (As in bifrost_game_ngx.cpp.)
bool replace_export(HMODULE module, const char* name, void* to, BYTE*& thunks, void** original) {
  auto* base = reinterpret_cast<BYTE*>(module);
  const auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
  const auto dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
  if (!dir.VirtualAddress) return false;
  const auto* exports = reinterpret_cast<IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
  const auto* names = reinterpret_cast<DWORD*>(base + exports->AddressOfNames);
  const auto* ordinals = reinterpret_cast<WORD*>(base + exports->AddressOfNameOrdinals);
  auto* functions = reinterpret_cast<DWORD*>(base + exports->AddressOfFunctions);
  for (DWORD i = 0; i < exports->NumberOfNames; ++i) {
    if (strcmp(reinterpret_cast<const char*>(base + names[i]), name)) continue;
    DWORD& entry = functions[ordinals[i]];
    if (entry >= dir.VirtualAddress && entry < dir.VirtualAddress + dir.Size) return false;  // forwarded
    if (!thunks) {
      for (UINT64 offset = (nt->OptionalHeader.SizeOfImage + 0xffffull) & ~0xffffull; offset < 0xf0000000ull && !thunks; offset += 0x10000)
        thunks = static_cast<BYTE*>(VirtualAlloc(base + offset, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
      if (!thunks) return false;
    }
    BYTE jump[]{0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xe0};  // mov rax, to; jmp rax
    memcpy(jump + 2, &to, sizeof(to));
    memcpy(thunks, jump, sizeof(jump));
    if (original) *original = base + entry;
    DWORD old{};
    if (!VirtualProtect(&entry, sizeof(entry), PAGE_READWRITE, &old)) return false;
    entry = DWORD(thunks - base);
    VirtualProtect(&entry, sizeof(entry), old, &old);
    thunks += 16;
    return true;
  }
  return false;
}
namespace dlss {
namespace {
using L = ID3D12GraphicsCommandList;
using Create = NVSDK_NGX_Result (*)(L*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using Evaluate = NVSDK_NGX_Result (*)(L*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, void*);
using Release = NVSDK_NGX_Result (*)(NVSDK_NGX_Handle*);
using Allocate = NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter**);
using Destroy = NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter*);
Create real_create{};
Evaluate real_evaluate{};
Release real_release{};
Allocate allocate{};
Destroy destroy{};
Allocate limits{};
bool g_followed{};
std::atomic<const char*> g_trouble{};
std::atomic<Moved> g_moved{};

// What a feature is made from. The game's object for these may hold other values by the time the right eye's is made.
const char* const numbers[]{
    NVSDK_NGX_Parameter_CreationNodeMask, NVSDK_NGX_Parameter_VisibilityNodeMask, NVSDK_NGX_Parameter_Width, NVSDK_NGX_Parameter_Height, NVSDK_NGX_Parameter_OutWidth,
    NVSDK_NGX_Parameter_OutHeight, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,
    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance,
    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality,
};
const char* const choices[]{NVSDK_NGX_Parameter_PerfQualityValue, NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects};
// Every texture that an evaluation can read or write.
const char* const textures[]{
    NVSDK_NGX_Parameter_Color, NVSDK_NGX_Parameter_Output, NVSDK_NGX_Parameter_Depth, NVSDK_NGX_Parameter_MotionVectors, NVSDK_NGX_Parameter_TransparencyMask,
    NVSDK_NGX_Parameter_ExposureTexture, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask, NVSDK_NGX_Parameter_MotionVectors3D, NVSDK_NGX_Parameter_IsParticleMask,
    NVSDK_NGX_Parameter_AnimatedTextureMask, NVSDK_NGX_Parameter_DepthHighRes, NVSDK_NGX_Parameter_Position_ViewSpace, NVSDK_NGX_Parameter_RayTracingHitDistance,
    NVSDK_NGX_Parameter_MotionVectorsReflection,
};
struct Feature {
  std::vector<std::pair<const char*, unsigned>> numbers;
  std::vector<std::pair<const char*, int>> choices;
  NVSDK_NGX_Handle* right{};
  std::shared_ptr<std::atomic<bool>> sent;  // the list that `right` was made on has been submitted
  bool missed{};      // the left eye's has run without it since
  unsigned moves{};   // changes of distance and groups that it knows of
};
std::mutex g_lock;
std::map<const NVSDK_NGX_Handle*, Feature> g_features;
std::vector<NVSDK_NGX_Handle*> g_given_up;  // the GPU may still use them, or their list was never sent

// The finished pictures are shifted for the distance of the screen through this one, by turns, always on the same queue.
ComPtr<ID3D12Resource> g_between;
std::vector<ComPtr<ID3D12Resource>> g_older;

bool make_right(Feature& f, L* left, L* list) {
  NVSDK_NGX_Parameter* own{};
  if (!allocate || !destroy || NVSDK_NGX_FAILED(allocate(&own)) || !own) return ACO_LOG("eyes: no parameters for the right eye's DLSS"), false;
  aco::ngx::Params p(own);
  for (auto& [name, value] : f.numbers) p.set(name, value);
  for (auto& [name, value] : f.choices) p.set(name, value);
  const auto result = real_create(list, NVSDK_NGX_Feature_SuperSampling, own, &f.right);
  destroy(own);
  std::string text;
  for (auto& [name, value] : f.numbers) text += std::string(" ") + name + "=" + std::to_string(value);
  for (auto& [name, value] : f.choices) text += std::string(" ") + name + "=" + std::to_string(value);
  ACO_LOG("eyes: frame %u: the right eye's DLSS: %s,%s", g_frame.load(), aco::ngx::result_str(result), text.c_str());
  if (NVSDK_NGX_FAILED(result) || !f.right) return f.right = nullptr, false;
  f.sent = std::make_shared<std::atomic<bool>>(false);
  sends(left, f.sent);
  return true;
}

// Both pictures move apart, so that what is as far away as the screen lies on it. Straight after DLSS: its output is in the state for writing then
// (NGX asks for that), and the HUD comes later. The columns that nothing falls on become black.
void shift(L* left, L* right, ID3D12Resource* const (&pictures)[2], int by) {
  const auto d = pictures[0]->GetDesc();
  if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1 || UINT64(by) * 4 > d.Width) return EYES_NOTE("the screen's distance isn't used: DLSS writes %ux%u", UINT(d.Width), d.Height);
  auto same = [&](const D3D12_RESOURCE_DESC& o) { return o.Width == d.Width + 64 && o.Height == d.Height && o.Format == d.Format; };
  if (!g_between || !same(g_between->GetDesc())) {
    if (g_between) g_older.push_back(std::move(g_between));
    auto wanted = d;
    wanted.Width += 64;  // the last columns are never written: zero, as all new memory
    wanted.DepthOrArraySize = wanted.MipLevels = 1, wanted.Flags = D3D12_RESOURCE_FLAG_NONE, wanted.Alignment = 0, wanted.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_DEFAULT};
    if (FAILED(real<&ID3D12Device::CreateCommittedResource>(g_device.Get(), &where, D3D12_HEAP_FLAG_NONE, &wanted, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_between))))
      return EYES_NOTE("no memory to shift the pictures for the screen's distance");
  }
  constexpr auto writes = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, from = D3D12_RESOURCE_STATE_COPY_SOURCE, to = D3D12_RESOURCE_STATE_COPY_DEST;
  for (int eye = 0; eye < 2; ++eye) {
    auto* l = eye ? right : left;
    auto* picture = pictures[eye];
    const auto change = [&](ID3D12Resource* a, D3D12_RESOURCE_STATES a0, D3D12_RESOURCE_STATES a1, ID3D12Resource* b, D3D12_RESOURCE_STATES b0, D3D12_RESOURCE_STATES b1) {
      D3D12_RESOURCE_BARRIER x[2]{};
      x[0].Transition = {a, 0, a0, a1}, x[1].Transition = {b, 0, b0, b1};
      real<&L::ResourceBarrier>(l, b ? 2u : 1u, x);
    };
    const auto copy = [&](ID3D12Resource* target, UINT x, ID3D12Resource* source, UINT first, UINT end) {
      const D3D12_TEXTURE_COPY_LOCATION t{target}, s{source};
      const D3D12_BOX box{first, 0, 0, end, d.Height, 1};
      real<&L::CopyTextureRegion>(l, &t, x, 0u, 0u, &s, &box);
    };
    const UINT w = UINT(d.Width), n = UINT(by);
    change(picture, writes, from, nullptr, to, to);
    copy(g_between.Get(), 0, picture, 0, w);
    change(picture, from, to, g_between.Get(), to, from);
    // The left eye's goes to the left, the right one's to the right: then the horizon lies behind the screen.
    if (eye) copy(picture, n, g_between.Get(), 0, w - n);
    else copy(picture, 0, g_between.Get(), n, w);
    for (UINT x = 0; x < n; x += 64) copy(picture, eye ? x : w - n + x, g_between.Get(), w, w + std::min(64u, n - x));
    change(picture, to, writes, g_between.Get(), from, to);
  }
}

NVSDK_NGX_Result create(L* list, NVSDK_NGX_Feature id, NVSDK_NGX_Parameter* params, NVSDK_NGX_Handle** out) {
  Gate gate;
  const auto mine = turn();
  Alone alone(list);
  const auto result = real_create(list, id, params, out);
  if (NVSDK_NGX_FAILED(result) || !out || !*out) return result;
  if (id != NVSDK_NGX_Feature_SuperSampling) {
    ACO_LOG("eyes: the game makes NGX feature %d, which the right eye doesn't get", int(id));
    return result;
  }
  Feature f;
  aco::ngx::Params p(params);
  for (auto* name : numbers)
    if (unsigned value{}; p.get(name, &value)) f.numbers.push_back({name, value});
  for (auto* name : choices)
    if (int value{}; p.get(name, &value)) f.choices.push_back({name, value});
  const auto number = [&](const char* name) {
    for (auto& [n, v] : f.numbers)
      if (!strcmp(n, name)) return v;
    return 0u;
  };
  ACO_LOG("eyes: the game's DLSS %ux%u -> %ux%u; the right eye gets its own when 3D is on", number(NVSDK_NGX_Parameter_Width), number(NVSDK_NGX_Parameter_Height),
          number(NVSDK_NGX_Parameter_OutWidth), number(NVSDK_NGX_Parameter_OutHeight));
  std::lock_guard guard(g_lock);
  g_features[*out] = std::move(f);
  return result;
}

void fail(const char* why) {
  if (!g_trouble.exchange(why)) ACO_LOG("eyes: %s", why);
}

NVSDK_NGX_Result evaluate(L* list, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* params, void* callback) {
  Gate gate;
  const auto mine = turn();
  auto* right = second_of(list);  // null while nothing of the right eye's is submitted
  Alone alone(list);
  const auto result = real_evaluate(list, handle, params, callback);
  std::lock_guard guard(g_lock);
  const auto at = g_features.find(handle);
  if (at == g_features.end()) {  // another kind, or made before the exports were followed
    other_code_drew();
    return result;
  }
  auto& f = at->second;
  // Not by counting frames: a game can record one while another is presented.
  if (!right || !params || NVSDK_NGX_FAILED(result) || g_trouble) return f.missed = true, result;
  // Made on a list that was begun again without being submitted: what it needs never reached the GPU.
  if (f.right && !*f.sent && f.sent.use_count() == 1) g_given_up.push_back(std::exchange(f.right, nullptr));
  aco::ngx::Params p(const_cast<NVSDK_NGX_Parameter*>(params));
  ID3D12Resource* image{};
  if (!p.get(NVSDK_NGX_Parameter_Output, &image) || !image || !twin_of(image)) return fail("the picture that DLSS writes has no copy for the right eye"), result;
  const bool fresh = !f.right;
  if (fresh && !make_right(f, list, right)) return fail("the right eye's DLSS can't be made"), result;
  // The parameters are the game's own object: the right eye's textures go in, then the game's back.
  std::vector<std::pair<const char*, ID3D12Resource*>> own;
  std::string shared;
  for (auto* name : textures) {
    ID3D12Resource* texture{};
    if (!p.get(name, &texture) || !texture) continue;
    auto* other = twin_if_known(texture);  // the game may have left one there that is gone
    if (!other) {
      shared += std::string(shared.empty() ? "" : ", ") + name;
      continue;
    }
    own.emplace_back(name, texture);
    p.set(name, other);
  }
  // Its history is worth nothing if the left eye's has gone on without it, or after a step to the side.
  const unsigned frame = g_frame, moves = moves_changed();
  int reset{};
  p.get(NVSDK_NGX_Parameter_Reset, &reset);
  const bool again = fresh || f.missed || moves != f.moves;
  if (again) p.set(NVSDK_NGX_Parameter_Reset, 1);
  const auto other = real_evaluate(right, g_set.fault == Settings::history ? handle : f.right, params, callback);
  if (again) p.set(NVSDK_NGX_Parameter_Reset, reset);
  for (auto& [name, texture] : own) p.set(name, texture);
  f.missed = false, f.moves = moves;
  static unsigned count;
  const auto n = ++count;
  if (n <= 3 || n % 1800 == 0 || again || NVSDK_NGX_FAILED(other))
    ACO_LOG("eyes: frame %u: DLSS #%u: left %s, right %s with %zu textures of its own%s%s%s", frame, n, aco::ngx::result_str(result), aco::ngx::result_str(other), own.size(),
            shared.empty() ? "" : ", shared: ", shared.c_str(), again ? ", history begins anew" : "");
  if (NVSDK_NGX_FAILED(other)) return fail("the right eye's DLSS failed"), result;
  comfort::look(list, params, reset != 0);
  if (glide::counts()) upscales(list);
  const UINT width = UINT(image->GetDesc().Width);
  const int by = std::max(0, screen_shift(width));
  if (by > 0) shift(list, right, {image, twin_of(image)}, by);
  g_moved = {by, width};
  if (g_set.generate) {
    int flags{};
    for (auto& [name, value] : f.choices)
      if (!strcmp(name, NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags)) flags = value;
    generate::guides(list, right, params, flags, UINT64(by) * 4 > width ? 0 : by, width, again || reset);
  }
  return result;
}

NVSDK_NGX_Result release(NVSDK_NGX_Handle* handle) {
  Gate gate;
  const auto mine = turn();
  Alone alone(nullptr);
  NVSDK_NGX_Handle* second{};
  {
    std::lock_guard guard(g_lock);
    if (auto i = g_features.find(handle); i != g_features.end()) second = i->second.right, g_features.erase(i);
  }
  if (second) real_release(second);  // the game has waited for its own, and both eyes' lists went together
  return real_release(handle);
}

}  // namespace

void follow() {
  if (!g_set.dlss) return;
  static std::once_flag once;
  std::call_once(once, [] {
    HMODULE core = aco::ngx::core_module();
    if (!core) return ACO_LOG("eyes: no NGX here, so no DLSS to follow");
    // The originals first: a followed export must never find its original missing.
    real_create = reinterpret_cast<Create>(GetProcAddress(core, "NVSDK_NGX_D3D12_CreateFeature"));
    real_evaluate = reinterpret_cast<Evaluate>(GetProcAddress(core, "NVSDK_NGX_D3D12_EvaluateFeature"));
    real_release = reinterpret_cast<Release>(GetProcAddress(core, "NVSDK_NGX_D3D12_ReleaseFeature"));
    allocate = reinterpret_cast<Allocate>(GetProcAddress(core, "NVSDK_NGX_D3D12_AllocateParameters"));
    destroy = reinterpret_cast<Destroy>(GetProcAddress(core, "NVSDK_NGX_D3D12_DestroyParameters"));
    limits = reinterpret_cast<Allocate>(GetProcAddress(core, "NVSDK_NGX_D3D12_GetCapabilityParameters"));
    if (!real_create || !real_evaluate || !real_release || !allocate || !destroy) return ACO_LOG("eyes: this NGX lacks a call that the right eye's DLSS needs");
    BYTE* thunks{};
    // Evaluation last: without it the other two change nothing.
    g_followed = replace_export(core, "NVSDK_NGX_D3D12_ReleaseFeature", reinterpret_cast<void*>(release), thunks) &&
                 replace_export(core, "NVSDK_NGX_D3D12_CreateFeature", reinterpret_cast<void*>(create), thunks) &&
                 replace_export(core, "NVSDK_NGX_D3D12_EvaluateFeature", reinterpret_cast<void*>(evaluate), thunks);
    ACO_LOG("eyes: the game's DLSS calls are %s", g_followed ? "followed for the right eye" : "out of reach");
  });
}
const char* trouble() { return g_trouble; }
Moved moved() { return g_moved; }
std::unique_lock<std::recursive_mutex> turn() {
  static auto& one = *new std::recursive_mutex;
  return g_set.generate ? std::unique_lock(one) : std::unique_lock(one, std::defer_lock);
}
const Calls* calls() {
  if (!g_followed) return nullptr;
  static const Calls all{real_create, real_evaluate, real_release, allocate, limits, destroy};
  return &all;
}
UINT64 needed() {
  if (!g_set.dlss) return 0;
  std::lock_guard guard(g_lock);
  UINT64 pixels = 0;
  for (auto& [handle, f] : g_features) {
    UINT64 size[2]{};
    for (auto& [name, value] : f.numbers)
      for (int i = 0; i < 2; ++i)
        if (!strcmp(name, i ? NVSDK_NGX_Parameter_OutHeight : NVSDK_NGX_Parameter_OutWidth)) size[i] = value;
    pixels += size[0] * size[1];
  }
  // NVIDIA's guide (310.9.16) gives up to 456 MB at 3840x2160 for the largest preset, 55 bytes a pixel; and 8 for the picture that is shifted.
  return pixels * 64;
}
void give_back() {
  Alone alone(nullptr);
  std::lock_guard guard(g_lock);
  unsigned n = 0;
  for (auto& [handle, f] : g_features)
    if (f.right) real_release(std::exchange(f.right, nullptr)), ++n;
  for (auto* h : g_given_up) real_release(h), ++n;
  g_given_up.clear(), g_between.Reset(), g_older.clear();
  g_trouble = nullptr;
  if (n) ACO_LOG("eyes: %u DLSS features of the right eye given back", n);
}
}  // namespace dlss
}  // namespace anvil12::eyes

// Logs the camera, the tagged buffers and the evaluations a game hands to NVIDIA's Streamline. Four
// exports of sl.interposer.dll are wrapped by changing its export table in memory; every call is
// passed on unchanged. During a capture every call is logged, outside one only the first of its kind.
#include "ports/anvil12_streamline.h"

#include <algorithm>
#include <atomic>
#include <iterator>
#include <mutex>
#include <string>
#include <unordered_set>

#include "ports/anvil12_out.h"
#include "ports/anvil12_state.h"
#include "ports/anvil12_streamline_types.h"
#ifdef ANVIL12_VIEW
#include "ports/anvil12_steps.h"
#include "ports/anvil12_times.h"
#endif

namespace anvil12::streamline {
namespace {
sl::SetConstants* g_constants{};
sl::SetTag* g_tag{};
sl::SetTagForFrame* g_tag_frame{};
sl::Evaluate* g_evaluate{};

std::mutex g_lock;
std::unordered_set<std::string> g_kinds;
struct Held {
  bool set{};
  uint32_t viewport{};
  std::string text;
  float eye[3], right[3];
} g_held[8];  // the latest constants per viewport: the captured frame's may be set before its first present

// Outside a capture: true the first time something of this kind is seen.
std::atomic<unsigned long long> g_frames{};  // constants set for the first viewport seen
bool wanted(const std::string& kind) {
  if (out::capturing()) return true;
  std::lock_guard guard(g_lock);
  return g_kinds.size() < 500 && g_kinds.insert(kind).second;
}

const char* buffer_name(uint32_t type) {
  static const char* const names[] = {"Depth", "MotionVectors", "HUDLessColor", "ScalingInputColor", "ScalingOutputColor",
      "Normals", "Roughness", "Albedo", "SpecularAlbedo", "IndirectAlbedo", "SpecularMotionVectors", "DisocclusionMask",
      "Emissive", "Exposure", "NormalRoughness", "DiffuseHitNoisy", "DiffuseHitDenoised", "SpecularHitNoisy",
      "SpecularHitDenoised", "ShadowNoisy", "ShadowDenoised", "AmbientOcclusionNoisy", "AmbientOcclusionDenoised",
      "UIColorAndAlpha", "ShadowHint", "ReflectionHint", "ParticleHint", "TransparencyHint", "AnimatedTextureHint",
      "BiasCurrentColorHint", "RaytracingDistance", "ReflectionMotionVectors"};
  if (type < std::size(names)) return names[type];
  switch (type) {
    case 48: return "HiResDepth";
    case 49: return "LinearDepth";
    case 50: return "BidirectionalDistortionField";
    case 53: return "Backbuffer";
    case 54: return "NoWarpMask";
    case 68: return "UIAlpha";
    default: return "";
  }
}
const char* feature_name(uint32_t feature) {
  switch (feature) {
    case 0: return "DLSS";
    case 2: return "NIS";
    case 3: return "Reflex";
    case 4: return "PCL";
    case 5: return "DeepDVC";
    case 6: return "Latewarp";
    case 1000: return "DLSS_G";
    case 1001: return "DLSS_RR";
    default: return "";
  }
}
std::string viewport(const sl::Viewport* v) {
  if (auto* known = sl::is<sl::Viewport>(v)) return format("%u", known->value);
  return v ? "unknown-type" : "none";
}
std::string unknown(const sl::Base* s) {
  return s ? format("type=%08x version=%zu", s->type.a, s->version) : "none";
}
// Structures chained behind one: named by type only.
std::string chained(const sl::Base* s) {
  std::string text;
  int n = 0;
  for (s = s->next; s && n < 8; s = s->next, ++n) text += " +" + unknown(s);
  return text;
}
std::string numbers(const char* label, const float* v, int count) {
  std::string text = format(" %s=", label);
  for (int i = 0; i < count; ++i) text += format(i ? ",%.9g" : "%.9g", double(v[i]));
  return text;
}
std::string describe(const sl::Constants& c) {
  return numbers("view_to_clip", c.view_to_clip, 16) + numbers("clip_to_lens", c.clip_to_lens, 16) +
         numbers("clip_to_previous", c.clip_to_previous, 16) + numbers("jitter", c.jitter, 2) +
         numbers("motion_scale", c.motion_scale, 2) + numbers("pinhole", c.pinhole, 2) +
         numbers("position", c.position, 3) + numbers("up", c.up, 3) + numbers("right", c.right, 3) +
         numbers("forward", c.forward, 3) + numbers("near", &c.near_plane, 1) + numbers("far", &c.far_plane, 1) +
         numbers("fov", &c.fov, 1) + numbers("aspect", &c.aspect, 1) +
         format(" depth_inverted=%d camera_motion=%d motion_3d=%d reset=%d orthographic=%d dilated=%d jittered=%d",
                c.depth_inverted, c.camera_motion, c.motion_3d, c.reset, c.orthographic, c.dilated, c.jittered) +
         format(" version=%zu", c.version) + chained(&c);
}
// `kind` leaves out what changes from frame to frame: which resource it is.
std::string describe(const sl::Tag& t, std::string& kind) {
  const char* lifetime = t.lifetime == 0 ? "only-now" : t.lifetime == 1 ? "until-present" : t.lifetime == 2 ? "until-evaluate" : "?";
  auto text = format("buffer=%u:%s lifetime=%s extent=%u,%u,%ux%u", t.buffer, buffer_name(t.buffer), lifetime,
                     t.extent.left, t.extent.top, t.extent.width, t.extent.height);
  std::string which;
  auto* r = sl::is<sl::Resource>(t.resource);
  if (!r) {
    text += " resource=" + unknown(t.resource);
  } else if (!r->native || (r->kind != 0 && r->kind != 1)) {
    text += format(" kind=%d native=%s", r->kind, r->native ? "set" : "none");
  } else {
    auto* native = static_cast<ID3D12Resource*>(r->native);
    const auto d = native->GetDesc();
    text += format(" %llux%ux%u f%u mips%u flags0x%x state0x%x", (unsigned long long)d.Width, d.Height,
                   d.DepthOrArraySize, UINT(d.Format), d.MipLevels, UINT(d.Flags), r->state);
    which = " " + name(native);
  }
  text += chained(&t);
  kind += text;
  return text + which;
}
void tags(const char* call, const sl::Token* token, const sl::Viewport* view, const sl::Tag* tag, uint32_t count,
          void* list) {
  const auto head = std::string(call) + " viewport=" + viewport(view);
  auto* commands = static_cast<ID3D12CommandList*>(list);
  if (!tag || !count) {
    if (wanted(head + " none")) out::on_list(commands, "%s none", head.c_str());
    return;
  }
  for (uint32_t i = 0; i < count && i < 64; ++i) {
    std::string kind = head, text;
    const bool known = sl::is<sl::Tag>(&tag[i]);
    if (known)
      text = describe(tag[i], kind);
    else
      kind += text = unknown(&tag[i]);
    if (wanted(kind))
      out::on_list(commands, "%s token=%p list=%p %s", head.c_str(), static_cast<const void*>(token), list, text.c_str());
    if (!known) break;  // the size of the next one is not known either
  }
}

int set_constants(const sl::Constants* values, const sl::Token* token, const sl::Viewport* view) {
  {
    Inside inside;
    const auto head = "slSetConstants viewport=" + viewport(view);
    if (auto* c = sl::is<sl::Constants>(values)) {
      const auto text = describe(*c);
      if (auto* v = sl::is<sl::Viewport>(view)) {
        std::lock_guard guard(g_lock);
        for (auto& h : g_held)
          if (!h.set || h.viewport == v->value) {
            h = {true, v->value, text, {}, {}};
            std::copy_n(c->position, 3, h.eye), std::copy_n(c->right, 3, h.right);
            if (&h == g_held) ++g_frames;
            break;
          }
      }
      if (wanted(head)) out::line("%s token=%p%s", head.c_str(), static_cast<const void*>(token), text.c_str());
    } else if (wanted(head + " unknown")) {
      out::line("%s %s", head.c_str(), unknown(values).c_str());
    }
  }
  const int result = g_constants(values, token, view);
  if (result && wanted("slSetConstants result " + std::to_string(result))) out::line("slSetConstants result=%d", result);
  return result;
}
int set_tag(const sl::Viewport* view, const sl::Tag* tag, uint32_t count, void* list) {
  {
    Inside inside;
    tags("slSetTag", nullptr, view, tag, count, list);
  }
  const int result = g_tag(view, tag, count, list);
  if (result && wanted("slSetTag result " + std::to_string(result))) out::line("slSetTag result=%d", result);
  return result;
}
int set_tag_for_frame(const sl::Token* token, const sl::Viewport* view, const sl::Tag* tag, uint32_t count, void* list) {
  {
    Inside inside;
    tags("slSetTagForFrame", token, view, tag, count, list);
  }
  const int result = g_tag_frame(token, view, tag, count, list);
  if (result && wanted("slSetTagForFrame result " + std::to_string(result)))
    out::line("slSetTagForFrame result=%d", result);
  return result;
}
int evaluate(uint32_t feature, const sl::Token* token, const sl::Base* const* inputs, uint32_t count, void* list) {
  auto* commands = static_cast<ID3D12CommandList*>(list);
  const auto head = format("slEvaluateFeature %u:%s", feature, feature_name(feature));
  bool logged{};
  {
    Inside inside;
    std::string kind = head, text;
    for (uint32_t i = 0; inputs && i < count && i < 64; ++i) {
      text += " [";
      if (auto* v = sl::is<sl::Viewport>(inputs[i])) {
        text += "viewport=" + viewport(v);
        kind += text;
      } else if (auto* t = sl::is<sl::Tag>(inputs[i])) {
        text += describe(*t, kind);
      } else {
        text += unknown(inputs[i]);
        kind += unknown(inputs[i]);
      }
      text += "]";
    }
    logged = wanted(kind);
    if (logged)
      out::on_list(commands, "%s token=%p list=%p inputs=%u%s", head.c_str(), static_cast<const void*>(token), list, count,
                   text.c_str());
  }
#ifdef ANVIL12_VIEW
  if (times::g_on) times::work(commands, times::Work::streamline);
  if (steps::g_on) steps::work(commands, times::Work::streamline);
#endif
  const int result = g_evaluate(feature, token, inputs, count, list);
#ifdef ANVIL12_VIEW
  if (times::g_on) times::work(commands, times::Work::after);
  if (steps::g_on) steps::work(commands, times::Work::after);
#endif
  if (logged || (result && wanted(head + " result " + std::to_string(result)))) {
    Inside inside;
    out::on_list(commands, "%s done result=%d", head.c_str(), result);
  }
  return result;
}

// ---------------------------------------------------------------- the export table
struct Export {
  const char* name;
  void* wrapper;
  void** original;
};
const Export exports[] = {{"slSetConstants", reinterpret_cast<void*>(set_constants), reinterpret_cast<void**>(&g_constants)},
                          {"slSetTag", reinterpret_cast<void*>(set_tag), reinterpret_cast<void**>(&g_tag)},
                          {"slSetTagForFrame", reinterpret_cast<void*>(set_tag_for_frame), reinterpret_cast<void**>(&g_tag_frame)},
                          {"slEvaluateFeature", reinterpret_cast<void*>(evaluate), reinterpret_cast<void**>(&g_evaluate)}};
constexpr size_t stub_size = 16;

// An export is a 32-bit offset from the module, so the wrappers are reached through jumps placed
// within 4 GB above it.
BYTE* near_memory(BYTE* base, size_t image) {
  constexpr UINT64 step = 0x10000, reach = 0xffff0000;
  for (UINT64 at = (image + step - 1) / step * step; at < reach; at += step)
    if (auto* p = VirtualAlloc(base + at, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) return static_cast<BYTE*>(p);
  return nullptr;
}
}  // namespace

void attach(HMODULE interposer) {
  static bool done;
  if (done || !interposer) return;
  auto* base = reinterpret_cast<BYTE*>(interposer);
  auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
  auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
  if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return;
  const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
  if (!dir.VirtualAddress) return out::line("streamline: the module exports nothing");
  auto* table = reinterpret_cast<IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
  auto* names = reinterpret_cast<DWORD*>(base + table->AddressOfNames);
  auto* ordinals = reinterpret_cast<WORD*>(base + table->AddressOfNameOrdinals);
  auto* functions = reinterpret_cast<DWORD*>(base + table->AddressOfFunctions);
  DWORD* slots[std::size(exports)]{};
  bool any{};
  for (DWORD i = 0; i < table->NumberOfNames; ++i)
    for (size_t k = 0; k < std::size(exports); ++k)
      if (!strcmp(reinterpret_cast<const char*>(base + names[i]), exports[k].name) && ordinals[i] < table->NumberOfFunctions) {
        const DWORD at = functions[ordinals[i]];
        // Inside the export directory it would be the name of another module's function.
        if (!at || (at >= dir.VirtualAddress && at < dir.VirtualAddress + dir.Size)) continue;
        slots[k] = &functions[ordinals[i]];
        any = true;
      }
  if (!any) return out::line("streamline: none of the four functions is exported");
  auto* stubs = near_memory(base, nt->OptionalHeader.SizeOfImage);
  if (!stubs) return out::line("streamline: no memory near the module, nothing wrapped");
  for (size_t k = 0; k < std::size(exports); ++k) {
    BYTE* stub = stubs + k * stub_size;
    const BYTE jump[6] = {0xff, 0x25, 0, 0, 0, 0};  // jmp [rip+0]
    memcpy(stub, jump, 6);
    memcpy(stub + 6, &exports[k].wrapper, 8);
  }
  DWORD old;
  if (!VirtualProtect(stubs, 0x1000, PAGE_EXECUTE_READ, &old)) return out::line("streamline: stubs not executable");
  FlushInstructionCache(GetCurrentProcess(), stubs, 0x1000);
  for (size_t k = 0; k < std::size(exports); ++k) {
    if (!slots[k]) {
      out::line("streamline: %s is not exported", exports[k].name);
      continue;
    }
    if (!VirtualProtect(slots[k], sizeof(DWORD), PAGE_READWRITE, &old)) {
      out::line("streamline: %s could not be wrapped", exports[k].name);
      continue;
    }
    *exports[k].original = base + *slots[k];
    InterlockedExchange(reinterpret_cast<volatile LONG*>(slots[k]), LONG(DWORD(stubs + k * stub_size - base)));
    VirtualProtect(slots[k], sizeof(DWORD), old, &old);
    out::line("streamline: %s wrapped", exports[k].name);
  }
  done = true;
}
void frame_begin(unsigned long long frame) {
  std::lock_guard guard(g_lock);
  out::line("streamline frame %llu", frame);
  for (const auto& h : g_held)
    if (h.set) out::line("streamline constants before this frame viewport=%u%s", h.viewport, h.text.c_str());
}
void frame_end() {}
unsigned long long frames() { return g_frames; }
bool camera(double eye[3], double right[3]) {
  std::lock_guard guard(g_lock);
  const auto& h = g_held[0];
  std::copy_n(h.eye, 3, eye), std::copy_n(h.right, 3, right);
  return h.set;
}
}  // namespace anvil12::streamline

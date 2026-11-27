#include "world/learnmore.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/config.h"
#include "core/ctxgate.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/quiver.h"
#include "core/screen.h"
#include "core/vswap.h"
#include "stereo/stereo.h"
#include "ui/learnmore.h"
#include "world/loc.h"

namespace aco {
namespace {

// ---- ACOdyssey.exe 1.5.6 (docs/DIALOGUE.md §7). Type names from the engine's TypeInfo records. ----
constexpr uintptr_t kPageVt = 0x44420a0;  // DiscoveryStationPage
constexpr unsigned kShowSlot = 35;        // vtable +0x118: (page, station data) builds the page's view model
constexpr uintptr_t kShow = 0x2f299a0;
// test rdx,rdx; je +0x1f0; push rbp; push rdi; sub rsp,0x58; mov rax,[rdx]; mov rbp,rcx; mov rcx,rdx
const uint8_t kShowSig[24] = {0x48, 0x85, 0xd2, 0x0f, 0x84, 0xf0, 0x01, 0x00, 0x00, 0x55, 0x57, 0x48,
                              0x83, 0xec, 0x58, 0x48, 0x8b, 0x02, 0x48, 0x8b, 0xe9, 0x48, 0x8b, 0xca};
constexpr size_t kPageVm = 0x100;  // handle to the view model
constexpr uintptr_t kVmVt = 0x44422e8, kVmVt2 = 0x44423a8;  // DiscoveryStationPageViewModel (+0, +0x10)
constexpr size_t kVmInfo = 0x20, kVmCredit = 0xe0, kVmText = 0x118, kVmStation = 0x178;
constexpr size_t kVmAudio = 0x150, kVmHidden = 0x151, kVmTranscript = 0x152;
constexpr uintptr_t kInfoVt = 0x4441fd8;  // DiscoveryStationInfoViewModel
constexpr size_t kInfoTour = 0x20, kInfoTitle = 0x24, kInfoIndex = 0x38, kInfoCount = 0x3c;
constexpr uintptr_t kStationVt = 0x4329c58;  // DiscoveryStation
constexpr size_t kStationArticle = 0x6c, kStationTranscript = 0x70;

using ShowFn = void(__fastcall*)(uintptr_t page, uintptr_t data);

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
// The engine's handles: {object, meta}; the object is valid while bit 31 of meta is set.
uintptr_t deref(uintptr_t handle) {
  if (!readable(handle, 16)) return 0;
  return (rd<uint64_t>(handle + 8) & 0x80000000ull) ? rd<uintptr_t>(handle) : 0;
}
uintptr_t typed(uintptr_t o, uintptr_t vt) { return o && rd<uintptr_t>(o) == base() + vt ? o : 0; }

std::u32string u32_of(const std::u16string& w) {
  std::u32string out;
  out.reserve(w.size());
  for (size_t i = 0; i < w.size(); ++i) {
    char32_t c = w[i];
    if (c >= 0xd800 && c < 0xdc00 && i + 1 < w.size() && w[i + 1] >= 0xdc00 && w[i + 1] < 0xe000)
      c = 0x10000 + ((c - 0xd800) << 10) + (w[++i] - 0xdc00);
    if (c != '\r') out.push_back(c);
  }
  return out;
}
std::u16string utf16_at(uintptr_t p, size_t max_chars = 65536) {
  std::u16string s;
  for (size_t i = 0; p && i < max_chars && readable(p + i * 2, 2); ++i) {
    const char16_t c = *reinterpret_cast<const char16_t*>(p + i * 2);
    if (!c) break;
    s.push_back(c);
  }
  return s;
}
// An engine bindable string (0x38 bytes): text when bit 0 of +8 is set (a wchar_t* at +0), else an id at +0xc.
bool bindable_text(uintptr_t s, std::u16string* text, uint32_t* id) {
  if (!readable(s, 0x10)) return false;
  if (rd<uint8_t>(s + 8) & 1) {
    *text = utf16_at(rd<uintptr_t>(s));
    *id = 0;
    return true;
  }
  text->clear();
  *id = rd<uint32_t>(s + 0xc);
  return false;
}
std::string utf8(const std::u32string& s) {
  std::string o;
  for (char32_t c : s) {
    if (c < 0x80) o.push_back(char(c));
    else if (c < 0x800) o += {char(0xc0 | (c >> 6)), char(0x80 | (c & 0x3f))};
    else if (c < 0x10000) o += {char(0xe0 | (c >> 12)), char(0x80 | ((c >> 6) & 0x3f)), char(0x80 | (c & 0x3f))};
    else o += {char(0xf0 | (c >> 18)), char(0x80 | ((c >> 12) & 0x3f)), char(0x80 | ((c >> 6) & 0x3f)), char(0x80 | (c & 0x3f))};
  }
  return o;
}
std::u32string upper(std::u32string s) {
  for (auto& c : s)
    if ((c >= 'a' && c <= 'z') || (c >= 0xe0 && c <= 0xfe && c != 0xf7)) c -= 32;
    else if (c >= 0x3b1 && c <= 0x3c9 && c != 0x3c2) c -= 32;  // Greek
    else if (c >= 0x430 && c <= 0x44f) c -= 32;  // Cyrillic
  return s;
}

// ---- the hook: the page's vtable slot that builds its view model (the game's UI thread) ----
ShowFn g_show = nullptr;
std::atomic<uintptr_t> g_page{0};
std::atomic<unsigned> g_shows{0};
std::atomic<int> g_hook_state{0};  // 0 not tried, 1 hooked, -1 mismatch

void __fastcall show_hook(uintptr_t page, uintptr_t data) {
  g_show(page, data);
  g_page.store(page);
  g_shows.fetch_add(1);
}

bool install_hook() {
  if (g_hook_state.load()) return g_hook_state.load() > 0;
  const uintptr_t b = base();
  auto* slot = reinterpret_cast<uintptr_t*>(b + kPageVt + kShowSlot * 8);
  const bool ok = readable(b + kShow, sizeof(kShowSig)) && !memcmp(reinterpret_cast<void*>(b + kShow), kShowSig, sizeof(kShowSig)) &&
                  readable(reinterpret_cast<uintptr_t>(slot), 8) && *slot == b + kShow;
  DWORD old;
  if (!ok || !VirtualProtect(slot, 8, PAGE_READWRITE, &old)) {
    g_hook_state.store(-1);
    ACO_LOG("learnmore: DiscoveryStationPage does not match ACOdyssey.exe 1.5.6: the game's page stays");
    return false;
  }
  g_show = reinterpret_cast<ShowFn>(*slot);
  *slot = reinterpret_cast<uintptr_t>(&show_hook);
  VirtualProtect(slot, 8, old, &old);
  g_hook_state.store(1);
  ACO_LOG("learnmore: page hook in");
  return true;
}

// ---- the game's page, read at Present ----
struct Read {
  uintptr_t vm = 0, info = 0, station = 0;
  bool audio = false, hidden = false, transcript = false;
  std::u16string credit, text;
  uint32_t text_id = 0, tour_id = 0, title_id = 0, article_id = 0, transcript_id = 0;
  int index = 0, count = 0;
};
uintptr_t current_vm() {
  const uintptr_t page = typed(g_page.load(), kPageVt);
  if (!page) return 0;
  const uintptr_t vm = typed(deref(rd<uintptr_t>(page + kPageVm)), kVmVt);
  return vm && rd<uintptr_t>(vm + 0x10) == base() + kVmVt2 ? vm : 0;
}
bool read_page(uintptr_t vm, Read* r) {
  if (!vm) return false;
  r->vm = vm;
  r->audio = rd<uint8_t>(vm + kVmAudio), r->hidden = rd<uint8_t>(vm + kVmHidden);
  r->transcript = rd<uint8_t>(vm + kVmTranscript);
  uint32_t id = 0;
  bindable_text(vm + kVmCredit, &r->credit, &id);
  bindable_text(vm + kVmText, &r->text, &r->text_id);
  r->info = typed(deref(rd<uintptr_t>(vm + kVmInfo)), kInfoVt);
  if (r->info) {
    r->tour_id = rd<uint32_t>(r->info + kInfoTour), r->title_id = rd<uint32_t>(r->info + kInfoTitle);
    r->index = rd<int32_t>(r->info + kInfoIndex), r->count = rd<int32_t>(r->info + kInfoCount);
  }
  r->station = typed(deref(rd<uintptr_t>(vm + kVmStation)), kStationVt);
  if (r->station) {
    r->article_id = rd<uint32_t>(r->station + kStationArticle);
    r->transcript_id = rd<uint32_t>(r->station + kStationTranscript);
  }
  return true;
}

// The page as Aegis draws it: the game's texts, resolved once per page (a worker thread does the
// id lookups, world/loc.h).
struct Texts {
  uint64_t seq = 0;
  bool done = false;
  std::u32string tour, title, transcript, article_fallback;
};
std::mutex g_texts_mu;
Texts g_texts;
std::atomic<uint64_t> g_seq{0};  // bumped for every new page (its items' ids carry it)

void resolve(uint64_t seq, uint32_t tour, uint32_t title, uint32_t transcript, uint32_t article) {
  std::thread([=] {
    Texts t;
    t.seq = seq;
    t.tour = u32_of(loc_text(tour));
    t.title = u32_of(loc_text(title));
    t.transcript = u32_of(loc_text(transcript));
    t.article_fallback = u32_of(loc_text(article));
    t.done = true;
    std::lock_guard lk(g_texts_mu);
    if (g_texts.seq == seq) g_texts = std::move(t);
  }).detach();
}

// ---- the photo: the page's own photograph draw, copied once per picture ----
std::mutex g_photo_mu;
ID3D11Texture2D* g_photo_seen = nullptr;  // AddRef'd: the last photograph drawn
std::atomic<unsigned> g_photo_draws{0};
void photo_forget_seen() {  // under g_photo_mu
  if (g_photo_seen) g_photo_seen->Release();
  g_photo_seen = nullptr;
}
void photo_sink(ID3D11Texture2D* t) {
  g_photo_draws.fetch_add(1, std::memory_order_relaxed);
  std::lock_guard lk(g_photo_mu);
  if (t == g_photo_seen) return;
  t->AddRef();
  photo_forget_seen();
  g_photo_seen = t;
}
struct Photo {
  ID3D11Texture2D* src = nullptr;  // AddRef'd: what was copied
  ID3D11Texture2D* tex = nullptr;
  ID3D11ShaderResourceView* srv = nullptr;
  int uv_state = 0;  // 0 reading the game's draw (core/screen.h, screen_photo_uv_*), 1 read, -1 unreadable
  ScreenPhotoUv uv;
  bool flip_u = false, flip_v = false;
  float aspect = 16.0f / 9.0f;
} g_photo;
void photo_release() {
  if (g_photo.src) screen_photo_uv_cancel();
  if (g_photo.srv) g_photo.srv->Release();
  if (g_photo.tex) g_photo.tex->Release();
  if (g_photo.src) g_photo.src->Release();
  g_photo = {};
}
// The immediate context from the render thread at Present (as the photo's copy).
template <class F>
void on_imm(ID3D11DeviceContext* imm, F&& f) {
  ID3D10Multithread* mt = nullptr;
  if (FAILED(imm->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(&mt)))) mt = nullptr;
  if (mt) mt->Enter();
  ++g_ctx_gate_exempt;
  f();
  --g_ctx_gate_exempt;
  if (mt) {
    mt->Leave();
    mt->Release();
  }
}
// The copy is the texture as stored; the game's draw says which way up it is shown (docs/DIALOGUE.md
// section 7, "The photo's orientation"). The photo shows once that is read, a few frames after the
// copy. If it can't be read, the photo is taken as the game's UI pictures were every time they were
// read: bottom row first.
bool photo_ready(ID3D11DeviceContext* imm) {
  if (!g_photo.srv) return false;
  if (g_photo.uv_state == 0) {
    int r = 0;
    on_imm(imm, [&] { r = screen_photo_uv_poll(imm, &g_photo.uv); });
    if (r == 1) {
      g_photo.uv_state = 1, g_photo.flip_u = g_photo.uv.flip_u, g_photo.flip_v = g_photo.uv.flip_v;
    } else if (r < 0) {
      g_photo.uv_state = -1, g_photo.flip_u = false, g_photo.flip_v = true;
      ACO_LOG("learnmore: the photo's draw could not be read; shown bottom row first");
    }
  }
  return g_photo.uv_state != 0;
}
// Render thread: brings our copy up to the last photograph drawn. True = a photo to show.
bool photo_update(ID3D11Device* dev, ID3D11DeviceContext* imm) {
  ID3D11Texture2D* seen = nullptr;
  {
    std::lock_guard lk(g_photo_mu);
    seen = g_photo_seen;
    if (seen) seen->AddRef();
  }
  if (!seen || seen == g_photo.src) {
    if (seen) seen->Release();
    return photo_ready(imm);
  }
  D3D11_TEXTURE2D_DESC d;
  seen->GetDesc(&d);
  photo_release();
  d.Usage = D3D11_USAGE_DEFAULT;
  d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  d.CPUAccessFlags = 0;
  d.MiscFlags = 0;
  if (SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &g_photo.tex)) &&
      SUCCEEDED(dev->CreateShaderResourceView(g_photo.tex, nullptr, &g_photo.srv))) {
    bool armed = false;
    on_imm(imm, [&] {
      imm->CopyResource(g_photo.tex, seen);
      armed = screen_photo_uv_arm(imm, seen);
    });
    if (!armed) g_photo.uv_state = -1, g_photo.flip_v = true;
    g_photo.src = seen;  // keeps the reference
    g_photo.aspect = float(d.Width) / float(std::max<UINT>(1, d.Height));
    ACO_LOG("learnmore: photo copied (%ux%u, format %d)", d.Width, d.Height, int(d.Format));
    return photo_ready(imm);
  }
  ACO_LOG("learnmore: the photo could not be copied");
  seen->Release();
  photo_release();
  return false;
}

// ---- the phone's input: queued on the SDK thread, applied at Present ----
enum class In : uint8_t { Item, Press, Value, Release, Tap, Tap2 };
struct Event {
  In kind;
  ui::LmItem item = ui::LmItem::None;
  float x = -1, y = -1, v = 0;
  double t = 0;
};
std::mutex g_in_mu;
std::vector<Event> g_in;
std::atomic<uint64_t> g_items_seq{0};  // the page whose items the phone has

double now_s() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

const struct {
  const char* name;
  ui::LmItem what;
} kItemNames[] = {{"transcript", ui::LmItem::Transcript}, {"audio", ui::LmItem::Audio},
                  {"photo", ui::LmItem::Photo},           {"close", ui::LmItem::Close},
                  {"view", ui::LmItem::PhotoTap},         {"vclose", ui::LmItem::ViewerClose}};
const char* item_name(ui::LmItem w) {
  for (const auto& n : kItemNames)
    if (n.what == w) return n.name;
  return "none";
}

void push(const Event& e) {
  std::lock_guard lk(g_in_mu);
  if (g_in.size() < 512) g_in.push_back(e);
}

bool on_action(const char* id, int phase, float value, float x, float y) {
  if (strncmp(id, "lm.", 3) != 0) return false;
  const double t = now_s();
  if (!strcmp(id, "lm.gesture")) {
    push({phase == 1 ? In::Press : phase == 2 ? In::Release : In::Value, ui::LmItem::None, x, y, value, t});
    return true;
  }
  if (!strcmp(id, "lm.tap") || !strcmp(id, "lm.tap2")) {
    if (phase == 2 || phase == 1) {
      // Discrete gestures send Press then Release: act once, on the Press.
      if (phase == 1) push({id[6] == '2' ? In::Tap2 : In::Tap, ui::LmItem::None, x, y, 0, t});
    }
    return true;
  }
  // lm.p<seq>.<name>[.r]
  if (id[3] != 'p') return true;
  char* e = nullptr;
  const unsigned long long seq = strtoull(id + 4, &e, 10);
  if (!e || *e != '.' || phase != 2) return true;
  std::string name(e + 1);
  if (name.size() > 2 && name.compare(name.size() - 2, 2, ".r") == 0) name.resize(name.size() - 2);
  if (seq != g_items_seq.load()) {
    ACO_LOG("learnmore: tap %s dropped (the phone has page %llu)", id, static_cast<unsigned long long>(g_items_seq.load()));
    return true;
  }
  for (const auto& n : kItemNames)
    if (name == n.name) push({In::Item, n.what, x, y, 0, t});
  return true;
}

// A game key, pressed for long enough to be sampled (the game reads keys once a frame).
void press_key(WORD vk) {
  std::thread([vk] {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = WORD(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    in.ki.dwFlags = KEYEVENTF_SCANCODE;
    SendInput(1, &in, sizeof(INPUT));
    Sleep(90);
    in.ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP;
    SendInput(1, &in, sizeof(INPUT));
  }).detach();
}

// ---- where the frame sits in the phone's video (as the dialogue cards do) ----
struct Mapping {
  float fx = 0, fy = 0, fw = 1, fh = 1;
};
ui::Metrics metrics_for(const TouchView* v, int orient, float W, float H, bool stereo, bool wide, Mapping* map) {
  if (!v || v->orientation.empty() || !(v->video[2] > 0) || !(v->video[3] > 0)) {
    *map = {};
    return ui::default_metrics(W, H, orient >= 0 ? orient == 1 : H > W);
  }
  const float va = v->video[2] / v->video[3], fa = (wide ? 2 * W : W) / H;
  Mapping mp;
  if (fa >= va) mp.fw = 1, mp.fh = va / fa, mp.fy = (1 - mp.fh) * 0.5f;
  else mp.fh = 1, mp.fw = fa / va, mp.fx = (1 - mp.fw) * 0.5f;
  *map = mp;
  ui::Metrics m;
  m.frame_w = W, m.frame_h = H;
  m.px_per_pt = H / (v->video[3] * mp.fh);
  // The page follows the frame's shape: a portrait phone showing the 16:9 frame letterboxed gets
  // the landscape page in that band.
  m.portrait = orient >= 0 ? orient == 1 : H > W;
  m.left_hand = v->hand == "left";
  auto fx = [&](float pt) { return ((pt - v->video[0]) / v->video[2] - mp.fx) / mp.fw; };
  auto fy = [&](float pt) { return ((pt - v->video[1]) / v->video[3] - mp.fy) / mp.fh; };
  float x0 = std::clamp(fx(v->safe[0]), 0.0f, 1.0f), x1 = std::clamp(fx(v->safe[0] + v->safe[2]), 0.0f, 1.0f);
  float y0 = std::clamp(fy(v->safe[1]), 0.0f, 1.0f), y1 = std::clamp(fy(v->safe[1] + v->safe[3]), 0.0f, 1.0f);
  if (!(v->safe[2] > 0) || x1 <= x0 || y1 <= y0) x0 = y0 = 0, x1 = y1 = 1;
  if (stereo) x0 = 0, x1 = 1;
  m.safe = {x0 * W, y0 * H, (x1 - x0) * W, (y1 - y0) * H};
  return m;
}
void fmt_region(std::string& out, const char* kind, const float* r, const char* extra) {
  const float x = std::clamp(r[0], 0.0f, 1.0f), y = std::clamp(r[1], 0.0f, 1.0f);
  const float w = std::clamp(r[2], 0.0f, 1.0f - x), h = std::clamp(r[3], 0.0f, 1.0f - y);
  char b[256];
  snprintf(b, sizeof(b), "%s{\"kind\":\"%s\",\"x\":%.5f,\"y\":%.5f,\"w\":%.5f,\"h\":%.5f%s}", out.empty() ? "" : ",", kind, x,
           y, w, h, extra);
  out += b;
}
void to_video(const ui::Rect& r, float W, float H, const Mapping& mp, bool stereo, int eye, float* o) {
  float x = r.x / W, w = r.w / W;
  if (stereo) x = (eye + x) * 0.5f, w *= 0.5f;
  o[0] = mp.fx + x * mp.fw, o[1] = mp.fy + r.y / H * mp.fh, o[2] = w * mp.fw, o[3] = r.h / H * mp.fh;
}

// ---- the reader's state (render thread) ----
struct Reader {
  uintptr_t vm = 0;
  uint64_t seq = 0;
  bool transcript = false;  // Aegis's own: which text is shown
  std::u32string article;   // the view model's article text, kept once seen
  double opened = 0;
  ui::LearnMoreView view;
  float vel = 0;            // pt/s, the scroll's momentum
  double last_motion = 0;
  // A gesture in progress.
  enum class Drag { None, Scroll, Pane, Viewer } drag = Drag::None;
  float x0 = 0, y0 = 0;     // frame pixels at the Press
  float scroll0 = 0, pan0 = 0, zoom0 = 1, v0 = 0, au = 0.5f, av = 0.5f;
  bool on_photo = false;
  std::deque<std::pair<double, float>> samples;  // (time, scroll pt)
  double last_value = 0;
  // An animated zoom (double tap, settling) about a photo point held at a frame point.
  float zoom_to = 0, zu = 0.5f, zv = 0.5f, zx = 0, zy = 0;
  float chrome_to = 1;
  bool pull_back = false;
} g_r;

struct Status {
  bool active = false, drawn = false;
  std::string why = "off";
  uint64_t seq = 0;
  std::string regions;
  float px_per_pt = 0;
  float scroll = 0, scroll_max = 0;
  bool viewer = false, transcript = false, photo = false, flip_u = false, flip_v = false;
  float zoom = 1;
  std::string photo_uv = "null";
} g_status;
std::mutex g_status_mu;
std::atomic<bool> g_drawn{false};
std::atomic<int> g_force{-1};   // lab: 1 without a phone, 0 never, -1 the option and the phone
std::atomic<int> g_orient{-1};  // lab: -1 from the frame, 0 landscape, 1 portrait
std::atomic<int> g_flip_force{-1};  // lab: -1 the game's draw, else bit 0 mirror u, bit 1 mirror v
ui::DrawList g_list;
uint64_t g_list_frame = 0, g_present_n = 0;
ui::LearnMorePlaced g_placed;
ui::Metrics g_m;
Mapping g_map;
bool g_stereo = false;
std::string g_detected;  // the detector's context this Present (before our filter)

std::string context_filter(const std::string& d) {
  g_detected = d;
  return d == "tour_info" && g_drawn.load() ? "learn_more" : d;
}

void overlay(ID3D11Device* dev, ID3D11DeviceContext* imm, ID3D11Texture2D* eye_image, int) {
  if (g_list_frame == g_present_n && !g_list.empty()) ui::render(dev, imm, eye_image, g_list, 0, g_photo.srv);
}

// ---- gestures ----
float band(float o, float d) { return (1 - 1 / (o * 0.55f / std::max(d, 1.0f) + 1)) * d; }
float rubber(float raw, float max, float dim) {
  if (raw < 0) return -band(-raw, dim);
  if (raw > max) return max + band(raw - max, dim);
  return raw;
}
// The frame pixel of a point on the video (eye 0's half in stereo).
bool to_frame(float x, float y, float* px, float* py) {
  if (x < 0 || y < 0) return false;
  float fx = (x - g_map.fx) / g_map.fw, fy = (y - g_map.fy) / g_map.fh;
  if (g_stereo) fx = std::fmod(fx * 2, 1.0f);
  *px = fx * g_m.frame_w, *py = fy * g_m.frame_h;
  return true;
}
bool inside(const ui::Rect& r, float x, float y) { return x >= r.x && x < r.right() && y >= r.y && y < r.bottom(); }

void open_viewer(float zoom, float u, float v, float px, float py) {
  Reader& R = g_r;
  R.view.viewer = true;
  R.view.zoom = zoom, R.view.pull = 0, R.view.chrome = 1, R.chrome_to = 1;
  float cx = 0.5f, cy = 0.5f;
  // Put photo point (u, v) at frame point (px, py).
  const ui::Rect fit = ui::learn_more_viewer_rect(g_m, g_photo.aspect, zoom, &cx, &cy);
  R.view.cx = u + (g_m.frame_w / 2 - px) / fit.w, R.view.cy = v + (g_m.frame_h / 2 - py) / fit.h;
  R.zoom_to = 0;
}
// The photo's point under a frame point in the reader (the header or the pane).
void reader_photo_uv(float px, float py, float* u, float* v) {
  const ui::Rect& r = g_placed.photo;
  const float* uv = g_placed.photo_uv;
  *u = uv[0] + (uv[2] - uv[0]) * (px - r.x) / std::max(r.w, 1.0f);
  *v = uv[1] + (uv[3] - uv[1]) * (py - r.y) / std::max(r.h, 1.0f);
}
// Holds photo point (u, v) at frame point (px, py) at the view's zoom.
void viewer_hold(float u, float v, float px, float py) {
  Reader& R = g_r;
  float cx = 0.5f, cy = 0.5f;
  const ui::Rect r = ui::learn_more_viewer_rect(g_m, g_photo.aspect, R.view.zoom, &cx, &cy);
  R.view.cx = u + (g_m.frame_w / 2 - px) / r.w, R.view.cy = v + (g_m.frame_h / 2 - py) / r.h;
  float ccx = R.view.cx, ccy = R.view.cy;
  ui::learn_more_viewer_rect(g_m, g_photo.aspect, R.view.zoom, &ccx, &ccy);
  R.view.cx = ccx, R.view.cy = ccy;
}

void apply(const Event& e, double t) {
  Reader& R = g_r;
  const float k = g_m.px_per_pt;
  float px = 0, py = 0;
  const bool pt = to_frame(e.x, e.y, &px, &py);
  switch (e.kind) {
    case In::Item:
      switch (e.item) {
        case ui::LmItem::Transcript:
          R.transcript = !R.transcript;
          R.view.scroll = 0, R.vel = 0;
          break;
        case ui::LmItem::Audio: press_key('E'); break;
        case ui::LmItem::Close: press_key('Q'); break;
        case ui::LmItem::Photo:
        case ui::LmItem::PhotoTap: open_viewer(1, 0.5f, 0.5f, g_m.frame_w / 2, g_m.frame_h / 2); break;
        case ui::LmItem::ViewerClose: R.view.viewer = false; break;
        default: break;
      }
      ACO_LOG("learnmore: tap %s", item_name(e.item));
      break;
    case In::Tap:
      if (R.view.viewer) R.chrome_to = R.chrome_to > 0.5f ? 0 : 1;
      break;
    case In::Tap2:
      if (!pt) break;
      if (R.view.viewer) {
        const ui::Rect r = g_placed.photo;
        R.zu = (px - r.x) / std::max(r.w, 1.0f), R.zv = (py - r.y) / std::max(r.h, 1.0f);
        R.zx = px, R.zy = py;
        R.zoom_to = R.view.zoom > 1.3f ? 1.0f : 2.5f;
      } else if (inside(g_placed.photo, px, py) && py >= g_m.safe.y) {
        float u, v;
        reader_photo_uv(px, py, &u, &v);
        open_viewer(1, u, v, g_m.frame_w / 2, g_m.frame_h / 2);
        R.zu = u, R.zv = v, R.zx = g_m.frame_w / 2, R.zy = g_m.frame_h / 2, R.zoom_to = 2.5f;
      }
      break;
    case In::Press: {
      if (!pt) break;
      R.x0 = px, R.y0 = py, R.v0 = e.v;
      R.samples.clear();
      R.last_value = t;
      R.zoom_to = 0;
      R.pull_back = false;
      if (R.view.viewer) {
        R.drag = Reader::Drag::Viewer;
        const ui::Rect r = g_placed.photo;
        R.au = (px - r.x) / std::max(r.w, 1.0f), R.av = (py - r.y) / std::max(r.h, 1.0f);
        R.zoom0 = R.view.zoom;
        break;
      }
      R.on_photo = inside(g_placed.photo, px, py) && py >= g_m.safe.y;
      if (g_placed.landscape && R.on_photo) {
        R.drag = Reader::Drag::Pane;
        R.pan0 = R.view.photo_pan;
      } else {
        R.drag = Reader::Drag::Scroll;
        R.scroll0 = R.view.scroll;
        R.vel = 0;
      }
      break;
    }
    case In::Value: {
      if (!pt || R.drag == Reader::Drag::None) break;
      R.last_value = t;
      if (R.drag != Reader::Drag::Viewer && R.on_photo && std::fabs(e.v - R.v0) > 0.02f && g_photo.srv) {
        // A pinch on the photo opens the viewer under the fingers.
        float u, v;
        reader_photo_uv(R.x0, R.y0, &u, &v);
        open_viewer(1, u, v, R.x0, R.y0);
        R.drag = Reader::Drag::Viewer;
        R.au = u, R.av = v, R.zoom0 = 1;
      }
      if (R.drag == Reader::Drag::Scroll) {
        const float raw = R.scroll0 - (py - R.y0) / k;
        R.view.scroll = rubber(raw, g_placed.scroll_max, g_placed.text_view.h / k);
        R.samples.push_back({t, R.view.scroll});
        while (R.samples.size() > 2 && t - R.samples.front().first > 0.1) R.samples.pop_front();
        R.view.scrollbar = 1, R.last_motion = t;
      } else if (R.drag == Reader::Drag::Pane) {
        const float cw = g_placed.photo_uv[2] - g_placed.photo_uv[0];
        R.view.photo_pan = std::clamp(R.pan0 - (px - R.x0) / std::max(g_placed.photo.w, 1.0f) * cw, cw / 2, 1 - cw / 2);
      } else {
        const float raw = R.zoom0 * std::exp2(8 * (e.v - R.v0));
        float z = raw;
        if (raw < 1) z = std::pow(raw, 0.45f);
        else if (raw > 6) z = 6 * std::pow(raw / 6, 0.3f);
        R.view.zoom = z;
        if (z <= 1.01f && std::fabs(e.v - R.v0) < 0.01f) {
          // At the fit, a one-finger drag pulls the photo down (far enough closes the viewer).
          R.view.pull = std::max(0.0f, (py - R.y0) / k) * 0.85f;
        } else {
          R.view.pull = 0;
          viewer_hold(R.au, R.av, px, py);
        }
      }
      break;
    }
    case In::Release: {
      if (R.drag == Reader::Drag::Scroll) {
        float v = 0;
        if (R.samples.size() >= 2 && t - R.last_value < 0.06) {
          const auto& a = R.samples.front();
          const auto& b = R.samples.back();
          if (b.first - a.first > 0.01) v = float((b.second - a.second) / (b.first - a.first));
        }
        R.vel = std::fabs(v) > 60 ? std::clamp(v, -6000.0f, 6000.0f) : 0;
      } else if (R.drag == Reader::Drag::Viewer) {
        const float raw = R.zoom0 * std::exp2(8 * (e.v - R.v0));
        if (R.view.pull > 110 || raw < 0.75f) {
          R.view.viewer = false;
          R.view.pull = 0;
        } else {
          R.pull_back = R.view.pull > 0;
          if (R.view.zoom < 1 || R.view.zoom > 6) {
            const ui::Rect r = g_placed.photo;
            R.zx = px, R.zy = py, R.zu = (px - r.x) / std::max(r.w, 1.0f), R.zv = (py - r.y) / std::max(r.h, 1.0f);
            R.zoom_to = std::clamp(R.view.zoom, 1.0f, 6.0f);
          }
        }
      }
      R.drag = Reader::Drag::None;
      break;
    }
  }
}

// Momentum, springs and fades, once a Present.
void step(double t, float dt) {
  Reader& R = g_r;
  const float max = g_placed.scroll_max;
  if (R.drag != Reader::Drag::Scroll && !R.view.viewer) {
    float& s = R.view.scroll;
    if (s < 0 || s > max) {
      const float bound = std::clamp(s, 0.0f, max);
      R.vel *= std::exp(-dt / 0.05f);
      s += R.vel * dt;
      s = bound + (s - bound) * std::exp(-dt / 0.09f);
      if (std::fabs(s - bound) < 0.3f) s = bound, R.vel = 0;
      R.last_motion = t;
    } else if (R.vel != 0) {
      s += R.vel * dt;
      R.vel *= std::exp(-dt / 0.35f);
      if (std::fabs(R.vel) < 8) R.vel = 0;
      R.last_motion = t;
    }
    R.view.scroll = s;
  }
  // The scroll indicator shows while the text moves and fades 0.6 s after.
  if (t - R.last_motion > 0.6) R.view.scrollbar *= std::exp(-dt / 0.2f);
  if (R.view.viewer) {
    if (R.zoom_to > 0 && R.drag == Reader::Drag::None) {
      R.view.zoom += (R.zoom_to - R.view.zoom) * (1 - std::exp(-dt / 0.08f));
      if (std::fabs(R.view.zoom - R.zoom_to) < 0.002f) R.view.zoom = R.zoom_to, R.zoom_to = 0;
      viewer_hold(R.zu, R.zv, R.zx, R.zy);
    }
    if (R.pull_back) {
      R.view.pull *= std::exp(-dt / 0.08f);
      if (R.view.pull < 0.5f) R.view.pull = 0, R.pull_back = false;
    }
    R.view.chrome += (R.chrome_to - R.view.chrome) * (1 - std::exp(-dt / 0.12f));
  }
}

bool wanted(const TouchView* v, std::string* why) {
  const int f = g_force.load();
  if (f == 0) return *why = "forced off", false;
  if (g_hook_state.load() < 0) return *why = "no match", false;
  if (!loc_available()) return *why = "no string lookup", false;
  if (!ui::fonts_ready()) return *why = "no fonts", false;
  if (f == 1) return *why = "forced on", true;
  if (!config().touch_learn_more_cards) return *why = "[touch] learn_more_cards=off", false;
  if (!v || v->orientation.empty()) return *why = "no phone", false;
  if (!v->items) return *why = "the phone does not press items", false;
  if (!v->streams) return *why = "the phone does not stream gestures", false;
  return *why = "on", true;
}

void update(IDXGISwapChain* sc) {
  ++g_present_n;
  const double t = now_s();
  static double last_t = t;
  const float dt = float(std::clamp(t - last_t, 0.0, 0.1));
  last_t = t;
  TouchView view;
  const bool have_view = quiver_touch_view(&view);
  std::string why;
  const bool active = wanted(have_view ? &view : nullptr, &why);
  Reader& R = g_r;
  // The page: Learn More is up (the detector's tour_info) and its view model reads.
  Read rp;
  const bool up = g_detected == "tour_info" && read_page(current_vm(), &rp);
  if (!up || rp.vm != R.vm) {
    if (R.vm) ACO_LOG("learnmore: page %llu closed", static_cast<unsigned long long>(R.seq));
    R = Reader{};
    if (up) {
      R.vm = rp.vm;
      R.seq = g_seq.fetch_add(1) + 1;
      R.transcript = rp.transcript;
      R.opened = t;
      // The new page's photograph is drawn from the next frame on.
      {
        std::lock_guard lk(g_photo_mu);
        photo_forget_seen();
      }
      photo_release();
      {
        std::lock_guard lk(g_texts_mu);
        g_texts = Texts{};
        g_texts.seq = R.seq;
      }
      resolve(R.seq, rp.tour_id, rp.title_id, rp.transcript_id, rp.article_id);
      ACO_LOG("learnmore: page %llu (station %d of %d, ids %u %u %u %u)", static_cast<unsigned long long>(R.seq), rp.index,
              rp.count, rp.tour_id, rp.title_id, rp.article_id, rp.transcript_id);
    }
  }
  if (up && !rp.transcript && !rp.text.empty()) R.article = ui::decode_ui_text(utf8(u32_of(rp.text)));
  Texts tx;
  {
    std::lock_guard lk(g_texts_mu);
    tx = g_texts;
  }
  // Drawn once the titles are resolved (a few ms), or after 0.3 s whatever came.
  ui::LearnMorePage p;
  bool ready = up && (tx.done || t - R.opened > 0.3);
  if (ready) {
    if (!tx.tour.empty()) {
      p.kicker = upper(tx.tour);
      if (rp.count > 0) p.kicker += U" · " + ui::utf32(std::to_string(rp.index) + "/" + std::to_string(rp.count));
    }
    p.title = tx.title;
    const std::u32string article = !R.article.empty() ? R.article : ui::decode_ui_text(utf8(tx.article_fallback));
    p.body = R.transcript ? ui::decode_ui_text(utf8(tx.transcript)) : article;
    if (p.body.empty()) p.body = R.transcript ? article : ui::decode_ui_text(utf8(tx.transcript));
    p.credit = ui::decode_ui_text(utf8(u32_of(rp.credit)));
    p.transcript = R.transcript;
    p.audio = rp.audio;
    ready = !p.body.empty() && ui::fonts_cover(p.body) && ui::fonts_cover(p.title) && ui::fonts_cover(p.credit);
  }
  const bool draw = active && ready;
  DXGI_SWAP_CHAIN_DESC d{};
  sc->GetDesc(&d);
  UINT rw = d.BufferDesc.Width, rh = d.BufferDesc.Height;
  if (vswap_active()) vswap_real_size(sc, &rw, &rh);
  const float W = float(rw), H = float(rh);
  g_stereo = stereo_active();
  g_m = metrics_for(have_view ? &view : nullptr, g_orient.load(), W, H, g_stereo, g_stereo && stereo_wide(sc), &g_map);
  ID3D11Texture2D* bb = draw ? vswap_frame(sc) : nullptr;
  ID3D11Device* dev = nullptr;
  ID3D11DeviceContext* imm = nullptr;
  if (bb) bb->GetDevice(&dev);
  if (dev) dev->GetImmediateContext(&imm);
  p.photo = draw && imm && photo_update(dev, imm);
  p.photo_aspect = g_photo.aspect;
  p.photo_flip_u = g_photo.flip_u, p.photo_flip_v = g_photo.flip_v;
  if (const int ff = g_flip_force.load(); ff >= 0) p.photo_flip_u = ff & 1, p.photo_flip_v = (ff & 2) != 0;
  // Input, then motion, then the page.
  std::vector<Event> evs;
  {
    std::lock_guard lk(g_in_mu);
    evs.swap(g_in);
  }
  if (draw)
    for (const auto& e : evs) apply(e, e.t);
  if (!p.photo) R.view.viewer = false;
  step(t, dt);
  g_list.clear();
  ui::LearnMorePlaced placed;
  if (draw && W > 0 && H > 0) {
    ui::LearnMoreView v = R.view;
    placed = ui::draw_learn_more(g_list, g_m, p, v);
    g_placed = placed;
  }
  g_list_frame = g_present_n;
  g_drawn.store(draw);
  // The phone's items.
  std::string regions;
  if (draw) {
    char extra[160];
    const float radius = std::clamp(placed.radius_px / H * g_map.fh, 0.0f, 0.5f);
    for (int eye = 0; eye < (g_stereo ? 2 : 1); ++eye)
      for (const auto& it : placed.items) {
        float r[4];
        to_video(it.r, W, H, g_map, g_stereo, eye, r);
        snprintf(extra, sizeof(extra), ",\"id\":\"lm.p%llu.%s%s\",\"radius\":%.4f", static_cast<unsigned long long>(R.seq),
                 item_name(it.what), eye ? ".r" : "", it.what == ui::LmItem::PhotoTap ? 0.0f : radius);
        fmt_region(regions, "item", r, extra);
      }
  }
  g_items_seq.store(draw ? R.seq : 0);
  quiver_touch_ui_set("learnmore", regions);
  if (!g_stereo && bb && imm && !g_list.empty()) ui::render(dev, imm, bb, g_list, 0, g_photo.srv);
  if (!draw && g_photo.srv && !up) photo_release();
  if (imm) imm->Release();
  if (dev) dev->Release();
  if (bb) bb->Release();
  std::lock_guard lk(g_status_mu);
  const bool changed = g_status.active != active || g_status.drawn != draw || g_status.seq != R.seq;
  g_status.active = active, g_status.drawn = draw, g_status.why = why, g_status.seq = R.seq;
  g_status.regions = regions, g_status.px_per_pt = g_m.px_per_pt;
  g_status.scroll = R.view.scroll, g_status.scroll_max = placed.scroll_max, g_status.viewer = R.view.viewer;
  g_status.transcript = R.transcript, g_status.photo = p.photo, g_status.zoom = R.view.zoom;
  g_status.flip_u = p.photo_flip_u, g_status.flip_v = p.photo_flip_v;
  {
    const ScreenPhotoUv& u = g_photo.uv;
    char b[320];
    if (g_photo.uv_state == 1)
      snprintf(b, sizeof(b),
               "{\"from\":\"draw\",\"tris\":%d,\"rect\":[%.4f,%.4f,%.4f,%.4f],\"uv\":[%.4f,%.4f,%.4f,%.4f],"
               "\"j\":[%.4g,%.4g,%.4g,%.4g]}",
               u.tris, u.x0, u.y0, u.x1, u.y1, u.u0, u.v0, u.u1, u.v1, u.j[0], u.j[1], u.j[2], u.j[3]);
    else
      snprintf(b, sizeof(b), "{\"from\":\"%s\"}", g_photo.uv_state < 0 ? "fallback" : "pending");
    g_status.photo_uv = g_photo.srv ? b : "null";
  }
  if (changed)
    ACO_LOG("learnmore: %s (%s), %s, page %llu, %zu items, %.2f px/pt", active ? "on" : "off", why.c_str(),
            draw ? "drawn" : "not drawn", static_cast<unsigned long long>(R.seq), placed.items.size(), g_m.px_per_pt);
}

// ---- the lab verb ----
std::string bindable_json(uintptr_t s) {
  std::u16string text;
  uint32_t id = 0;
  if (bindable_text(s, &text, &id)) return "{\"text\":" + json_str(utf8(u32_of(text))) + "}";
  return "{\"id\":" + std::to_string(id) + "}";
}

std::string page_json() {
  const uintptr_t vm = current_vm();
  Read r;
  if (!read_page(vm, &r)) return "null";
  char b[256];
  snprintf(b, sizeof(b),
           "{\"vm\":\"%llx\",\"audio\":%s,\"hidden\":%s,\"transcript\":%s,\"station\":[%d,%d],\"ids\":{\"tour\":%u,"
           "\"title\":%u,\"article\":%u,\"transcript\":%u},",
           static_cast<unsigned long long>(vm), r.audio ? "true" : "false", r.hidden ? "true" : "false",
           r.transcript ? "true" : "false", r.index, r.count, r.tour_id, r.title_id, r.article_id, r.transcript_id);
  return std::string(b) + "\"credit\":" + bindable_json(vm + kVmCredit) + ",\"text\":" + bindable_json(vm + kVmText) +
         ",\"tour\":" + json_str(loc_text_utf8(r.tour_id)) + ",\"title\":" + json_str(loc_text_utf8(r.title_id)) + "}";
}

std::string status_json() {
  std::lock_guard lk(g_status_mu);
  char b[512];
  snprintf(b, sizeof(b),
           "{\"active\":%s,\"why\":%s,\"drawn\":%s,\"page\":%llu,\"px_per_pt\":%.3f,\"scroll\":%.1f,\"scroll_max\":%.1f,"
           "\"viewer\":%s,\"zoom\":%.3f,\"transcript\":%s,\"photo\":%s,\"photo_flip\":\"%s%s\",\"photo_draws\":%u,\"hook\":%d,\"shows\":%u,"
           "\"force\":%d,\"orient\":%d,\"flip_force\":%d,",
           g_status.active ? "true" : "false", json_str(g_status.why).c_str(), g_status.drawn ? "true" : "false",
           static_cast<unsigned long long>(g_status.seq), g_status.px_per_pt, g_status.scroll, g_status.scroll_max,
           g_status.viewer ? "true" : "false", g_status.zoom, g_status.transcript ? "true" : "false",
           g_status.photo ? "true" : "false", g_status.flip_u ? "u" : "", g_status.flip_v ? "v" : "", g_photo_draws.load(), g_hook_state.load(), g_shows.load(), g_force.load(),
           g_orient.load(), g_flip_force.load());
  return std::string(b) + "\"photo_uv\":" + g_status.photo_uv + ",\"regions\":[" + g_status.regions + "]}";
}

std::string verb(const std::vector<std::string>& a, bool& ok) {
  // learnmore [page | lookup <id> | on|off|auto | orient portrait|landscape|auto | flip auto|none|u|v|uv | tap <item> |
  //            gesture press|value|release <x> <y> [value] | tap1|tap2 <x> <y>]
  if (a.empty()) return "{\"status\":" + status_json() + ",\"page\":" + page_json() + "}";
  if (a[0] == "page") return page_json();
  if (a[0] == "lookup" && a.size() >= 2) {
    const uint32_t id = uint32_t(strtoul(a[1].c_str(), nullptr, 10));
    return "{\"id\":" + std::to_string(id) + ",\"text\":" + json_str(loc_text_utf8(id)) + "}";
  }
  if (a[0] == "on" || a[0] == "off" || a[0] == "auto") {
    g_force.store(a[0] == "on" ? 1 : a[0] == "off" ? 0 : -1);
  } else if (a[0] == "orient" && a.size() >= 2) {
    g_orient.store(a[1] == "portrait" ? 1 : a[1] == "landscape" ? 0 : -1);
  } else if (a[0] == "flip" && a.size() >= 2) {
    // flip auto | none | u | v | uv: sample the photo as the game's draw says, or as told (comparisons).
    g_flip_force.store(a[1] == "auto" ? -1 : int(a[1].find('u') != std::string::npos) | (a[1].find('v') != std::string::npos ? 2 : 0));
  } else if (a[0] == "tap" && a.size() >= 2) {
    const std::string id = "lm.p" + std::to_string(g_items_seq.load()) + "." + a[1];
    on_action(id.c_str(), 1, 0, -1, -1);
    on_action(id.c_str(), 2, 0, -1, -1);
  } else if (a[0] == "gesture" && a.size() >= 4) {
    const int ph = a[1] == "press" ? 1 : a[1] == "release" ? 2 : 3;
    on_action("lm.gesture", ph, a.size() >= 5 ? float(atof(a[4].c_str())) : 0, float(atof(a[2].c_str())),
              float(atof(a[3].c_str())));
  } else if (a[0] == "fling" && a.size() >= 5) {
    // fling <x> <y0> <y1> <ms>: a one-finger stream at 120 Hz, as a phone sends it (momentum tests).
    const float x = float(atof(a[1].c_str())), y0 = float(atof(a[2].c_str())), y1 = float(atof(a[3].c_str()));
    const int n = std::max(2, atoi(a[4].c_str()) / 8);
    on_action("lm.gesture", 1, 0, x, y0);
    for (int i = 1; i <= n; ++i) {
      Sleep(8);
      on_action("lm.gesture", 3, 0, x, y0 + (y1 - y0) * float(i) / float(n));
    }
    on_action("lm.gesture", 2, 0, x, y1);
    std::string trace;
    for (int i = 0; i < 16; ++i) {
      wait_presents(2, 1000);
      std::lock_guard lk(g_status_mu);
      trace += (i ? "," : "") + std::to_string(int(g_status.scroll));
    }
    return "{\"scroll_after\":[" + trace + "]}";
  } else if ((a[0] == "tap1" || a[0] == "tap2") && a.size() >= 3) {
    on_action(a[0] == "tap1" ? "lm.tap" : "lm.tap2", 1, 0, float(atof(a[1].c_str())), float(atof(a[2].c_str())));
  } else {
    return lab_error(ok, "learnmore [page | lookup <id> | on|off|auto | orient portrait|landscape|auto | tap <item> | "
                         "gesture press|value|release <x> <y> [value] | tap1|tap2 <x> <y>]");
  }
  wait_presents(3, 3000);
  return status_json();
}

}  // namespace

void learn_more_init() {
  quiver_touch_on_action(on_action);
  screen_set_context_filter(context_filter);
  screen_set_photo_sink(photo_sink);
  stereo_set_overlay(overlay);
  if (lab_active()) lab_verb("learnmore", verb);
}

void learn_more_on_present(IDXGISwapChain* sc) {
  if (!lab_active() && !config().touch_learn_more_cards && !g_drawn.load()) return;
  if (!install_hook()) return;
  update(sc);
}

}  // namespace aco

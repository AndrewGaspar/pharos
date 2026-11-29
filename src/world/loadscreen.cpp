#include "world/loadscreen.h"

#include <windows.h>
#include <d3d11_1.h>
#include <dxgi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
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
#include "ui/loadscreen.h"
#include "world/loc.h"

namespace aco {
namespace {

// ---- ACOdyssey.exe 1.5.6 ----
// The UI page hub and its two page stacks (as world/menus.cpp reads them; docs/MENUS.md).
constexpr uintptr_t kHubPtr = 0x59ee838, kHubVt = 0x41c6dd0;
constexpr size_t kStackA = 0x288, kStackACount = 0x290, kStackB = 0x294, kStackBCount = 0x29c;
// PressStartPage (TypeInfo: size 0x308; its constructor 0x2f3f3e0 sets the vtable and an empty
// handle at +0x198) and its view model PressStartViewModel (size 0xd0, constructor 0x2f3d670),
// behind the handle pointer at +0x198 (live, aegis-touch2 r15: the one page field that reaches it).
// The view model's +0x50 is the status line's string id (live r16: 2020713 "PRESS ANY KEY", shown as "TAP TO START" on a phone in English).
constexpr uintptr_t kPressStartVt = 0x444e9b0, kPressStartVmVt = 0x444f798;
constexpr size_t kPsVm = 0x198, kVmText = 0x50;
constexpr WORD kStartKey = VK_SPACE;  // the page waits for any key
// The menus' text (core/screen.cpp's kRichTextPS): the page's only text is its status line (r15).
constexpr uint64_t kTextPS = 0x6c582fcd1f418a97ULL;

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
uintptr_t deref(uintptr_t handle) {  // the engine's handles: {object, meta}, valid while bit 31 of meta
  if (!readable(handle, 16)) return 0;
  return (rd<uint64_t>(handle + 8) & 0x80000000ull) ? rd<uintptr_t>(handle) : 0;
}
uintptr_t vt_rva(uintptr_t obj) {
  const uintptr_t v = rd<uintptr_t>(obj);
  return v > base() ? v - base() : 0;
}
bool has_word(const std::string& list, const char* word) {
  const size_t n = strlen(word);
  for (size_t i = 0; i <= list.size();) {
    size_t e = list.find(',', i);
    if (e == std::string::npos) e = list.size();
    if (e - i == n && list.compare(i, n, word) == 0) return true;
    i = e + 1;
  }
  return false;
}
double now_s() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// The page on top of the stacks (the second stack is above the main one). Read at Present without
// the hub's lock: a torn read gives a wrong page for a frame; nothing is written.
struct Top {
  bool hub = false;
  int pages = 0;
  uintptr_t page = 0, vt = 0;
};
Top top_page() {
  Top t;
  const uintptr_t h = rd<uintptr_t>(base() + kHubPtr);
  if (!h || rd<uintptr_t>(h) != base() + kHubVt) return t;
  t.hub = true;
  for (int s = 0; s < 2; ++s) {
    const uintptr_t arr = rd<uintptr_t>(h + (s ? kStackB : kStackA));
    const uint32_t n = rd<uint32_t>(h + (s ? kStackBCount : kStackACount)) >> 17;
    for (uint32_t i = 0; arr && i < n && i < 32; ++i) {
      const uintptr_t page = deref(rd<uintptr_t>(arr + i * 8));
      if (!page) continue;
      ++t.pages;
      t.page = page, t.vt = vt_rva(page);
    }
  }
  return t;
}

// ---- the page's sprites (drawing threads, core/screen.h's sprite sink) ----
// Every UI sprite the page draws but its background art (2048x1024), by texture, in the order first
// seen. Live (aegis-touch2 r16-r21, 331x720, English): the emblem, a 512x512 BC7 over a 512x512 BC7 mask; three
// 1024x512 BC7 over the 4x4 white: the Russian logo (drawn once a frame, invisible), the logo with
// a faint Japanese line under it (once a frame, the visible one) and a two-pass effect over the same
// letters (twice a frame); and a 16x16 BC1 that changes nothing on screen. Their materials, scissor,
// viewport, blend factor and indirect arguments are alike: which logo shows is the game's language.
struct Seen {
  ID3D11ShaderResourceView* srv = nullptr;  // AddRef'd
  ID3D11Texture2D* tex = nullptr;           // AddRef'd
  D3D11_TEXTURE2D_DESC d{};
  D3D11_TEXTURE2D_DESC mask{};  // t69
  unsigned draws = 0;
};
constexpr int kMaxSeen = 12;
std::mutex g_seen_mu;
Seen g_seen[kMaxSeen];
int g_nseen = 0;
std::atomic<bool> g_watch{false};  // the sink keeps what it sees

D3D11_TEXTURE2D_DESC tex_desc(ID3D11ShaderResourceView* v, ID3D11Texture2D** out = nullptr) {
  D3D11_TEXTURE2D_DESC d{};
  if (!v) return d;
  ID3D11Resource* r = nullptr;
  v->GetResource(&r);
  ID3D11Texture2D* t = nullptr;
  if (r && SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t)))) {
    t->GetDesc(&d);
    if (out) *out = t;
    else t->Release();
  }
  if (r) r->Release();
  return d;
}
bool is(const D3D11_TEXTURE2D_DESC& d, UINT w, UINT h, DXGI_FORMAT f) { return d.Width == w && d.Height == h && d.Format == f; }

// The page's art in the UI layer: the 2048x1024 BC7 over a 512x512 BC1 mask at t69 (the same
// picture is also drawn over the 4x4 white into a small target, 427x240 or 110x240, which isn't the
// one on screen; aegis-touch2 r49, r51). Its view and the mask's, AddRef'd, for the fit below.
std::atomic<ID3D11ShaderResourceView*> g_art{nullptr}, g_art_mask{nullptr};

void sprite_sink(ID3D11ShaderResourceView* t69, ID3D11ShaderResourceView* t70) {
  if (!g_watch.load(std::memory_order_relaxed) || !t70) return;
  ID3D11Texture2D* t = nullptr;
  const D3D11_TEXTURE2D_DESC d = tex_desc(t70, &t);
  if (!t) return;
  if (is(d, 2048, 1024, DXGI_FORMAT_BC7_UNORM)) {
    if (t69 && !g_art.load() && is(tex_desc(t69), 512, 512, DXGI_FORMAT_BC1_UNORM)) {
      ID3D11ShaderResourceView* none = nullptr;
      if (g_art_mask.compare_exchange_strong(none, t69)) {
        t69->AddRef();
        t70->AddRef();
        g_art.store(t70);
      }
    }
  } else {
    std::lock_guard lk(g_seen_mu);
    int i = 0;
    while (i < g_nseen && g_seen[i].tex != t) ++i;
    if (i == g_nseen && g_nseen < kMaxSeen) {
      Seen& s = g_seen[g_nseen++];
      t70->AddRef();
      t->AddRef();
      s.srv = t70, s.tex = t, s.d = d, s.mask = tex_desc(t69);
    }
    if (i < g_nseen) ++g_seen[i].draws;
  }
  t->Release();
}

void forget_seen() {
  // The art's views (the sink sets the mask first, then the art).
  if (ID3D11ShaderResourceView* v = g_art.exchange(nullptr)) {
    v->Release();
    if (ID3D11ShaderResourceView* m = g_art_mask.exchange(nullptr)) m->Release();
  }
  std::lock_guard lk(g_seen_mu);
  for (int i = 0; i < g_nseen; ++i) {
    if (g_seen[i].srv) g_seen[i].srv->Release();
    if (g_seen[i].tex) g_seen[i].tex->Release();
    g_seen[i] = {};
  }
  g_nseen = 0;
}

// What each picture is (from the list above), decided at Present from the pictures and their draws.
enum Kind : int { kOther = 0, kEmblem, kLogo, kLogoHidden, kLogoFx };
struct Roles {
  int kind[kMaxSeen] = {};
  int emblem = -1, logo = -1;
};
Roles roles(bool cyrillic) {
  Roles r;
  std::lock_guard lk(g_seen_mu);
  unsigned emblem_draws = 0;
  for (int i = 0; i < g_nseen; ++i)
    if (is(g_seen[i].d, 512, 512, DXGI_FORMAT_BC7_UNORM) && is(g_seen[i].mask, 512, 512, DXGI_FORMAT_BC7_UNORM) &&
        r.emblem < 0) {
      r.emblem = i, r.kind[i] = kEmblem, emblem_draws = g_seen[i].draws;
    }
  if (r.emblem < 0 || !emblem_draws) return r;
  std::vector<int> logos;
  for (int i = 0; i < g_nseen; ++i) {
    const Seen& s = g_seen[i];
    if (!is(s.d, 1024, 512, DXGI_FORMAT_BC7_UNORM) || !is(s.mask, 4, 4, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)) continue;
    // Drawn about as often as the emblem: a logo; about twice: the effect over its letters.
    if (s.draws * 4 > emblem_draws * 6) r.kind[i] = kLogoFx;
    else logos.push_back(i), r.kind[i] = kLogoHidden;
  }
  if (logos.empty()) return r;
  // The Russian logo is drawn first; the one for every other language after it.
  r.logo = logos.size() == 1 ? logos[0] : cyrillic ? logos.front() : logos.back();
  r.kind[r.logo] = kLogo;
  return r;
}

// ---- our copies of the emblem and logo (render thread) ----
struct Copy {
  ID3D11Texture2D* src = nullptr;  // AddRef'd: what was copied
  ID3D11Texture2D* tex = nullptr;
  ID3D11ShaderResourceView* srv = nullptr;
  UINT w = 0, h = 0;
};
Copy g_emblem, g_logo;
void copy_release(Copy& c) {
  if (c.srv) c.srv->Release();
  if (c.tex) c.tex->Release();
  if (c.src) c.src->Release();
  c = {};
}
void on_imm(ID3D11DeviceContext* imm, void (*f)(ID3D11DeviceContext*, void*), void* arg) {
  ID3D10Multithread* mt = nullptr;
  if (FAILED(imm->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(&mt)))) mt = nullptr;
  if (mt) mt->Enter();
  ++g_ctx_gate_exempt;
  f(imm, arg);
  --g_ctx_gate_exempt;
  if (mt) {
    mt->Leave();
    mt->Release();
  }
}
// Brings c up to picture i (the game's texture is used only for this copy).
void copy_update(Copy& c, int i, ID3D11Device* dev, ID3D11DeviceContext* imm, const char* what) {
  ID3D11Texture2D* src = nullptr;
  ID3D11ShaderResourceView* view = nullptr;
  D3D11_TEXTURE2D_DESC d{};
  {
    std::lock_guard lk(g_seen_mu);
    if (i < 0 || i >= g_nseen) return;
    src = g_seen[i].tex, view = g_seen[i].srv, d = g_seen[i].d;
    if (src == c.src) return;
    src->AddRef();
    view->AddRef();
  }
  copy_release(c);
  D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
  view->GetDesc(&vd);
  view->Release();
  d.Usage = D3D11_USAGE_DEFAULT;
  d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  d.CPUAccessFlags = 0;
  d.MiscFlags = 0;
  if (SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &c.tex)) && SUCCEEDED(dev->CreateShaderResourceView(c.tex, &vd, &c.srv))) {
    struct A {
      ID3D11Texture2D *dst, *src;
    } a{c.tex, src};
    on_imm(imm, [](ID3D11DeviceContext* x, void* p) { x->CopyResource(static_cast<A*>(p)->dst, static_cast<A*>(p)->src); },
           &a);
    c.src = src, c.w = d.Width, c.h = d.Height;
    ACO_LOG("loadscreen: %s copied (picture %d, %ux%u, format %d)", what, i, d.Width, d.Height, int(d.Format));
    return;
  }
  ACO_LOG("loadscreen: the %s could not be copied", what);
  src->Release();
  copy_release(c);
}

// ---- the status line: an id, resolved off the render thread ----
std::mutex g_text_mu;
uint32_t g_text_id = 0, g_text_want = 0;
std::u32string g_text;
void text_update(uint32_t id) {
  {
    std::lock_guard lk(g_text_mu);
    if (id == g_text_want) return;
    g_text_want = id;
  }
  std::thread([id] {
    std::u32string t = ui::decode_ui_text(loc_text_utf8(id));
    // "PRESS ANY KEY" (2020713) on a phone: the whole screen is a tap target, so say so. Only
    // replaced when the game's text is plain ASCII (English); other languages keep the game's line.
    constexpr uint32_t kPressAnyKey = 2020713;
    if (id == kPressAnyKey && !t.empty() && std::all_of(t.begin(), t.end(), [](char32_t c) { return c < 0x80; }))
      t = U"TAP TO START";
    std::lock_guard lk(g_text_mu);
    if (g_text_want != id) return;
    g_text_id = id, g_text = t;
    ACO_LOG("loadscreen: status line %u (%zu characters)", id, t.size());
  }).detach();
}
bool cyrillic(const std::u32string& s) {
  for (char32_t c : s)
    if (c >= 0x400 && c < 0x530) return true;
  return false;
}

// ---- the phone's tap ----
std::atomic<uint64_t> g_items_seq{0};
std::atomic<unsigned> g_taps{0};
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
// ls.<seq>.start, acted on at the Release.
bool on_action(const char* id, int phase, float, float, float) {
  if (strncmp(id, "ls.", 3) != 0) return false;
  if (phase != 2) return true;
  char* e = nullptr;
  const unsigned long long seq = strtoull(id + 3, &e, 10);
  if (!e || strcmp(e, ".start") != 0) return true;
  if (seq != g_items_seq.load()) {
    ACO_LOG("loadscreen: tap %s dropped (the phone has screen %llu)", id, static_cast<unsigned long long>(g_items_seq.load()));
    return true;
  }
  g_taps.fetch_add(1);
  ACO_LOG("loadscreen: start tapped (Space)");
  press_key(kStartKey);
  return true;
}

// Where the frame sits in the phone's video, as the other cards place themselves (world/loading_hint.cpp).
struct Mapping {
  float fx = 0, fy = 0, fw = 1, fh = 1;
};
ui::Metrics metrics_for(const TouchView* v, float W, float H, Mapping* map) {
  if (!v || v->orientation.empty() || !(v->video[2] > 0) || !(v->video[3] > 0)) {
    *map = {};
    return ui::default_metrics(W, H, H > W);
  }
  const float va = v->video[2] / v->video[3], fa = W / H;
  Mapping mp;
  if (fa >= va) mp.fw = 1, mp.fh = va / fa, mp.fy = (1 - mp.fh) * 0.5f;
  else mp.fh = 1, mp.fw = fa / va, mp.fx = (1 - mp.fw) * 0.5f;
  *map = mp;
  ui::Metrics m;
  m.frame_w = W, m.frame_h = H;
  m.px_per_pt = H / (v->video[3] * mp.fh);
  m.portrait = H > W;
  m.left_hand = v->hand == "left";
  auto fx = [&](float pt) { return ((pt - v->video[0]) / v->video[2] - mp.fx) / mp.fw; };
  auto fy = [&](float pt) { return ((pt - v->video[1]) / v->video[3] - mp.fy) / mp.fh; };
  float x0 = std::clamp(fx(v->safe[0]), 0.0f, 1.0f), x1 = std::clamp(fx(v->safe[0] + v->safe[2]), 0.0f, 1.0f);
  float y0 = std::clamp(fy(v->safe[1]), 0.0f, 1.0f), y1 = std::clamp(fy(v->safe[1] + v->safe[3]), 0.0f, 1.0f);
  if (!(v->safe[2] > 0) || x1 <= x0 || y1 <= y0) x0 = y0 = 0, x1 = y1 = 1;
  m.safe = {x0 * W, y0 * H, (x1 - x0) * W, (y1 - y0) * H};
  return m;
}

// ---- the art to the frame's edges ----
// In portrait the game lays the page out at about 0.96 of its 16:9 size, centred: the art (and the
// dark plate under it, drawn over the same mask) stops short of the frame's top and bottom by about
// 2% each (14 px of 720; live, aegis-touch2 r49 and r51: the art over NDC y -0.961..0.961 in the
// 331x720 UI layer, settled; for its first frames, and after a resize, the page is still laid out
// otherwise), and the UI layer, empty there, shows the scene under it: black at the bottom. Where
// the art lands is read from its draw (core/screen.h's capture) every kFitEvery frames while the
// page is up, and both draws are enlarged about the middle by the factor that takes the art to every
// edge (screen_stretch_set), in their place in the UI pass: the game's spinner still draws over them.
constexpr int kFitEvery = 30;
struct Fit {
  bool reading = false;
  int since = 0;      // frames since the last read began
  int fails = 0;      // reads that gave nothing, in a row
  float w = 0, h = 0;  // the frame it was read for
  float x0 = 0, x1 = 0, y0 = 0, y1 = 0;  // NDC, y down
  float s = 0;        // the factor in use: 0 not known yet, 1 none
  unsigned reads = 0;
} g_fit;
std::atomic<bool> g_fit_off{false};  // lab: `loadscreen fit off`

// The factor about the middle that takes [x0, x1] x [y0, y1] (NDC) over [-1, 1] in both axes, with a
// pixel to spare; 1 when it already covers, or when it can't be had (a picture off centre, or > 1.25).
float cover_scale(const Fit& f) {
  if (!(f.x0 < 0 && f.x1 > 0 && f.y0 < 0 && f.y1 > 0)) return 1;
  const float s = std::max({1.0f, -1 / f.x0, 1 / f.x1, -1 / f.y0, 1 / f.y1});
  if (s <= 1) return 1;
  const float px = 2 / std::max(1.0f, std::min(f.w, f.h));  // one pixel in NDC
  const float out = s * (1 + px);
  return out <= 1.25f ? out : 1;
}

void fit_update(IDXGISwapChain* sc, bool active, float W, float H) {
  if (!active) {
    if (g_fit.reading) screen_photo_uv_cancel();
    g_fit = {};
    screen_stretch_set({}, 1);
    return;
  }
  ID3D11ShaderResourceView* const art = g_art.load();
  ID3D11ShaderResourceView* const mask = g_art_mask.load();
  if (!art || !mask) return;
  if (g_fit.w != W || g_fit.h != H) {  // a new frame size: read it afresh
    if (g_fit.reading) screen_photo_uv_cancel();
    g_fit = {};
    g_fit.w = W, g_fit.h = H, g_fit.since = kFitEvery;
  }
  ++g_fit.since;
  ID3D11Device* dev = nullptr;
  ID3D11DeviceContext* imm = nullptr;
  sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev));
  if (dev) dev->GetImmediateContext(&imm);
  if (imm && !g_fit.reading && g_fit.fails < 3 && g_fit.since >= kFitEvery) {
    ID3D11Texture2D *ta = nullptr, *tm = nullptr;
    tex_desc(art, &ta);
    tex_desc(mask, &tm);
    struct A {
      ID3D11Texture2D *art, *mask;
      bool ok;
    } a{ta, tm, false};
    if (ta && tm)
      on_imm(imm, [](ID3D11DeviceContext* x, void* p) {
        A& q = *static_cast<A*>(p);
        q.ok = screen_photo_uv_arm(x, q.art, q.mask);
      }, &a);
    if (ta) ta->Release();
    if (tm) tm->Release();
    g_fit.since = 0;
    g_fit.reading = a.ok;
    if (!a.ok && ++g_fit.fails == 3) ACO_LOG("loadscreen: where the art lands can't be read; it stays as the game lays it out");
  } else if (imm && g_fit.reading) {
    struct B {
      ScreenPhotoUv r;
      int got;
    } b{};
    on_imm(imm, [](ID3D11DeviceContext* x, void* p) {
      B& q = *static_cast<B*>(p);
      q.got = screen_photo_uv_poll(x, &q.r);
    }, &b);
    if (b.got != 0) {
      g_fit.reading = false;
      if (b.r.tris > 0) {
        g_fit.fails = 0, ++g_fit.reads;
        g_fit.x0 = b.r.x0, g_fit.x1 = b.r.x1, g_fit.y0 = b.r.y0, g_fit.y1 = b.r.y1;
        const float s = cover_scale(g_fit);
        if (std::fabs(s - g_fit.s) > 0.001f)
          ACO_LOG("loadscreen: the art lands on x %.3f..%.3f y %.3f..%.3f (NDC) of %.0fx%.0f: %s %.4f", g_fit.x0,
                  g_fit.x1, g_fit.y0, g_fit.y1, W, H, s > 1 ? "enlarged" : "as laid out, factor", s);
        g_fit.s = s;
      } else if (++g_fit.fails == 3) {
        ACO_LOG("loadscreen: the art's draw wasn't read; it stays as the game lays it out");
      }
    }
  }
  if (imm) imm->Release();
  if (dev) dev->Release();
  const bool on = g_fit.s > 1 && !g_fit_off.load();
  screen_stretch_set(on ? std::vector<uintptr_t>{reinterpret_cast<uintptr_t>(mask)} : std::vector<uintptr_t>{}, g_fit.s);
}

// ---- the context (a core/screen.h filter) ----
// 0 as detected; 1 the world before the first page (`dialog` -> `loading`); 2 Aegis's startup screen
// (`menu`, `dialog` or `loading` -> `loading,startup`).
std::atomic<int> g_ctx_mode{0};
std::string context_filter(const std::string& d) {
  switch (g_ctx_mode.load(std::memory_order_relaxed)) {
    case 1: return has_word(d, "dialog") ? "loading" : d;
    case 2: return has_word(d, "menu") || has_word(d, "dialog") || has_word(d, "loading") ? "loading,startup" : d;
    default: return d;
  }
}

// ---- Present ----
struct Status {
  bool hub = false, startup = false, active = false, drawn = false;
  int pages = 0, emblem = -1, logo = -1;
  std::string why = "off";
  uintptr_t page = 0, vt = 0, vm = 0;
  uint32_t text_id = 0;
  uint64_t seq = 0;
  std::string regions;
  float px_per_pt = 0, frame[2] = {};
  ui::StartupPlaced placed;
  int kind[kMaxSeen] = {};
} g_status;
std::mutex g_status_mu;
std::atomic<int> g_force{-1};  // lab: 1 without a phone, 0 never, -1 the option and the phone
std::atomic<int> g_show{-1};   // lab: draw the pictures seen (diagnosis): -1 off, 99 all, else that one
bool g_any_page = false;       // a page has been on the stacks since load
uint64_t g_seq = 0;
bool g_on = false;
double g_t_on = 0;

bool wanted(const TouchView* v, std::string* why) {
  const int f = g_force.load();
  if (f == 0) return *why = "forced off", false;
  if (!ui::fonts_ready()) return *why = "no fonts", false;
  if (f == 1) return *why = "forced on", true;
  if (!config().touch_loading_cards) return *why = "[touch] loading_cards=off", false;
  if (!v || v->orientation.empty()) return *why = "no phone", false;
  if (!v->items) return *why = "the phone does not press items", false;
  return *why = "on", true;
}

void render_list(IDXGISwapChain* sc, const ui::DrawList& dl, ID3D11ShaderResourceView* image) {
  if (dl.empty()) return;
  ID3D11Texture2D* bb = vswap_frame(sc);
  if (!bb) return;
  ID3D11Device* dev = nullptr;
  bb->GetDevice(&dev);
  ID3D11DeviceContext* imm = nullptr;
  if (dev) dev->GetImmediateContext(&imm);
  if (imm) ui::render(dev, imm, bb, dl, 0, image);
  if (imm) imm->Release();
  if (dev) dev->Release();
  bb->Release();
}

void fmt_item(std::string& out, const ui::Rect& r, float W, float H, const Mapping& mp, const char* id) {
  const float x = std::clamp(mp.fx + r.x / W * mp.fw, 0.0f, 1.0f), y = std::clamp(mp.fy + r.y / H * mp.fh, 0.0f, 1.0f);
  const float w = std::clamp(r.w / W * mp.fw, 0.0f, 1.0f - x), h = std::clamp(r.h / H * mp.fh, 0.0f, 1.0f - y);
  char b[200];
  snprintf(b, sizeof(b), "%s{\"kind\":\"item\",\"x\":%.5f,\"y\":%.5f,\"w\":%.5f,\"h\":%.5f,\"id\":\"%s\"}",
           out.empty() ? "" : ",", x, y, w, h, id);
  out += b;
}

// The parts of the game's pictures that hold the emblem and the logo's letters with their glow
// (fractions of the picture, top row first; measured on the copies drawn whole, r17): the logo's
// picture also holds a faint Japanese line below the letters, which the English screen doesn't show.
constexpr float kEmblemCrop[4] = {0.06f, 0.04f, 0.94f, 0.96f};
constexpr float kLogoCrop[4] = {0.07f, 0.19f, 0.93f, 0.75f};

// A picture into r: the game's UI pictures are stored bottom row first (docs/MENUS.md), so v runs down.
void draw_picture(IDXGISwapChain* sc, const Copy& c, const ui::Rect& r, const float crop[4], float alpha) {
  if (!c.srv || !(r.w > 0)) return;
  ui::DrawList dl;
  dl.image(r, crop[0], 1 - crop[1], crop[2], 1 - crop[3], 0, ui::rgba(255, 255, 255, alpha));
  render_list(sc, dl, c.srv);
}
float crop_aspect(const Copy& c, const float crop[4]) {
  if (!c.h) return 0;
  return (crop[2] - crop[0]) * float(c.w) / ((crop[3] - crop[1]) * float(c.h));
}

void update(IDXGISwapChain* sc) {
  const double t = now_s();
  const Top top = top_page();
  if (top.pages) g_any_page = true;
  const bool startup = top.vt == kPressStartVt;
  TouchView view;
  const bool have_view = quiver_touch_view(&view);
  std::string why;
  const bool want = wanted(have_view ? &view : nullptr, &why);
  DXGI_SWAP_CHAIN_DESC d{};
  sc->GetDesc(&d);
  UINT rw = d.BufferDesc.Width, rh = d.BufferDesc.Height;
  if (vswap_active()) vswap_real_size(sc, &rw, &rh);
  const float W = float(rw), H = float(rh);
  const bool portrait = H > W * 1.05f;
  const bool active = want && startup && portrait && !stereo_active();
  g_ctx_mode.store(active ? 2 : (top.hub && !g_any_page) ? 1 : 0);
  g_watch.store(active);
  // The status line.
  uintptr_t vm = 0;
  uint32_t id = 0;
  if (startup) {
    vm = deref(rd<uintptr_t>(top.page + kPsVm));
    if (vm && vt_rva(vm) == kPressStartVmVt) id = rd<uint32_t>(vm + kVmText);
    else vm = 0;
  }
  if (active && id && id != 0xffffffffu) text_update(id);
  std::u32string text;
  {
    std::lock_guard lk(g_text_mu);
    if (g_text_id == id) text = g_text;
  }
  const Roles rl = active ? roles(cyrillic(text)) : Roles{};
  if (active) {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* imm = nullptr;
    sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev));
    if (dev) dev->GetImmediateContext(&imm);
    if (dev && imm) {
      copy_update(g_emblem, rl.emblem, dev, imm, "emblem");
      copy_update(g_logo, rl.logo, dev, imm, "logo");
    }
    if (imm) imm->Release();
    if (dev) dev->Release();
  }
  const bool ready = active && rl.emblem >= 0 && rl.logo >= 0 && g_emblem.srv && g_logo.srv;
  if (ready && !g_on) {
    g_on = true, g_t_on = t, ++g_seq;
    ACO_LOG("loadscreen: startup screen %llu on (%.0fx%.0f)", static_cast<unsigned long long>(g_seq), W, H);
  } else if (!ready && g_on) {
    g_on = false;
    ACO_LOG("loadscreen: startup screen %llu off (%s%s%s)", static_cast<unsigned long long>(g_seq),
            want ? "" : why.c_str(), startup ? "" : " the page is gone", portrait ? "" : " not portrait");
  }
  fit_update(sc, active, W, H);
  if (!startup && (g_emblem.src || g_logo.src || g_nseen || g_art.load())) {  // the page is gone: forget its pictures
    copy_release(g_emblem);
    copy_release(g_logo);
    forget_seen();
  }
  // The game's emblem, logos and status text are dropped while ours are drawn (its text only once
  // ours has the words).
  std::vector<uintptr_t> views;
  if (g_on) {
    std::lock_guard lk(g_seen_mu);
    for (int i = 0; i < g_nseen; ++i)
      if (rl.kind[i] != kOther) views.push_back(reinterpret_cast<uintptr_t>(g_seen[i].srv));
  }
  std::vector<uint64_t> ps;
  if (g_on && !text.empty()) ps.push_back(kTextPS);
  screen_skip_set("loadscreen", views, ps);
  Mapping mp;
  const ui::Metrics m = metrics_for(have_view ? &view : nullptr, W, H, &mp);
  ui::StartupPlaced placed;
  std::string regions;
  if (g_on && W > 0 && H > 0) {
    const float alpha = float(std::clamp((t - g_t_on) / 0.25, 0.0, 1.0));
    ui::DrawList text_list;
    placed = ui::draw_startup(text_list, m, crop_aspect(g_emblem, kEmblemCrop), crop_aspect(g_logo, kLogoCrop), text, alpha);
    draw_picture(sc, g_emblem, placed.emblem, kEmblemCrop, alpha);
    draw_picture(sc, g_logo, placed.logo, kLogoCrop, alpha);
    render_list(sc, text_list, nullptr);
    // The whole screen is one item: the page waits for any key.
    fmt_item(regions, {0, 0, W, H}, W, H, mp, ("ls." + std::to_string(g_seq) + ".start").c_str());
  }
  g_items_seq.store(g_on ? g_seq : 0);
  quiver_touch_ui_set("loadscreen", regions);
  // Lab: the pictures seen, whole and full width, one under another, over magenta.
  if (const int show = g_show.load(); show >= 0 && W > 0) {
    std::lock_guard lk(g_seen_mu);
    float y = 0;
    for (int i = 0; i < g_nseen; ++i) {
      if (show != 99 && show != i) continue;
      const float h = W * float(g_seen[i].d.Height) / float(std::max<UINT>(1, g_seen[i].d.Width));
      ui::DrawList dl;
      dl.panel({0, y, W, h}, 0, ui::rgba(255, 0, 255, 1), ui::rgba(255, 0, 255, 1));
      dl.image({0, y, W, h}, 0, 1, 1, 0, 0, ui::rgba(255, 255, 255, 1));
      // The game's own texture, drawn only while the game draws it this frame (the sink saw it).
      render_list(sc, dl, g_seen[i].srv);
      y += h + 4;
    }
  }
  std::lock_guard lk(g_status_mu);
  Status& s = g_status;
  s.hub = top.hub, s.startup = startup, s.active = active, s.drawn = g_on, s.pages = top.pages;
  s.emblem = rl.emblem, s.logo = rl.logo, s.why = why, s.page = top.page, s.vt = top.vt, s.vm = vm, s.text_id = id;
  s.seq = g_seq, s.regions = regions, s.px_per_pt = m.px_per_pt, s.frame[0] = W, s.frame[1] = H, s.placed = placed;
  memcpy(s.kind, rl.kind, sizeof(s.kind));
}

// ---- the lab verb ----
std::string rect_json(const ui::Rect& r) {
  char b[96];
  snprintf(b, sizeof(b), "[%.0f,%.0f,%.0f,%.0f]", r.x, r.y, r.w, r.h);
  return b;
}
std::string status_json() {
  std::lock_guard sl(g_status_mu);
  const Status& s = g_status;
  std::string pics = "[";
  {
    std::lock_guard lk(g_seen_mu);
    for (int i = 0; i < g_nseen; ++i) {
      const Seen& p = g_seen[i];
      char b[200];
      snprintf(b, sizeof(b), "%s{\"size\":[%u,%u],\"format\":%d,\"mask\":[%u,%u,%d],\"draws\":%u,\"kind\":%d}",
               i ? "," : "", p.d.Width, p.d.Height, int(p.d.Format), p.mask.Width, p.mask.Height, int(p.mask.Format),
               p.draws, s.kind[i]);
      pics += b;
    }
  }
  pics += "]";
  std::u32string text;
  {
    std::lock_guard lk(g_text_mu);
    text = g_text;
  }
  std::string t8;
  for (char32_t c : text) t8 += c < 0x80 ? char(c) : '?';
  char b[700];
  snprintf(b, sizeof(b),
           "{\"hub\":%s,\"pages\":%d,\"any_page\":%s,\"page\":\"%llx\",\"vt\":\"%llx\",\"startup\":%s,\"active\":%s,"
           "\"why\":%s,\"drawn\":%s,\"screen\":%llu,\"vm\":\"%llx\",\"text_id\":%u,\"ctx_mode\":%d,\"emblem\":%d,"
           "\"logo\":%d,\"skipped\":%u,\"taps\":%u,\"px_per_pt\":%.3f,\"frame\":[%.0f,%.0f],\"force\":%d,",
           s.hub ? "true" : "false", s.pages, g_any_page ? "true" : "false", static_cast<unsigned long long>(s.page),
           static_cast<unsigned long long>(s.vt), s.startup ? "true" : "false", s.active ? "true" : "false",
           json_str(s.why).c_str(), s.drawn ? "true" : "false", static_cast<unsigned long long>(s.seq),
           static_cast<unsigned long long>(s.vm), s.text_id, g_ctx_mode.load(), s.emblem, s.logo,
           screen_skip_hits("loadscreen"), g_taps.load(), s.px_per_pt, s.frame[0], s.frame[1], g_force.load());
  char fit[200];
  snprintf(fit, sizeof(fit), "\"fit\":{\"reads\":%u,\"scale\":%.4f,\"x\":[%.4f,%.4f],\"y\":[%.4f,%.4f],\"off\":%s},",
           g_fit.reads, g_fit.s, g_fit.x0, g_fit.x1, g_fit.y0, g_fit.y1, g_fit_off.load() ? "true" : "false");
  return std::string(b) + fit + "\"text\":" + json_str(t8) + ",\"placed\":{\"emblem\":" + rect_json(s.placed.emblem) +
         ",\"logo\":" + rect_json(s.placed.logo) + ",\"status\":" + rect_json(s.placed.status) + "},\"pictures\":" +
         pics + ",\"regions\":[" + s.regions + "]}";
}

std::string verb(const std::vector<std::string>& a, bool& ok) {
  // loadscreen [on|off|auto | show <i>|all|off | fit on|off | loc <id> | tap]
  if (a.empty()) return status_json();
  if (a[0] == "on" || a[0] == "off" || a[0] == "auto") {
    g_force.store(a[0] == "on" ? 1 : a[0] == "off" ? 0 : -1);
  } else if (a[0] == "show" && a.size() >= 2) {
    g_show.store(a[1] == "off" ? -1 : a[1] == "all" ? 99 : std::atoi(a[1].c_str()));
  } else if (a[0] == "fit" && a.size() >= 2) {
    g_fit_off.store(a[1] == "off");
  } else if (a[0] == "loc" && a.size() >= 2) {
    return json_str(loc_text_utf8(uint32_t(std::strtoul(a[1].c_str(), nullptr, 0))));
  } else if (a[0] == "tap") {
    const std::string id = "ls." + std::to_string(g_items_seq.load()) + ".start";
    on_action(id.c_str(), 2, 0, -1, -1);
  } else {
    return lab_error(ok, "loadscreen [on|off|auto | show <i>|all|off | fit on|off | loc <id> | tap]");
  }
  wait_presents(3, 3000);
  return status_json();
}

std::atomic<bool> g_ok{false};

}  // namespace

void loadscreen_init() {
  const uintptr_t b = base();
  // The page's and its view model's vtables are in the image's read-only data: a first qword that is
  // a pointer into the image's code says the layout is 1.5.6's.
  const uintptr_t f0 = rd<uintptr_t>(b + kPressStartVt), f1 = rd<uintptr_t>(b + kPressStartVmVt);
  if (!(f0 > b && f0 < b + 0x4036000 && f1 > b && f1 < b + 0x4036000) || !readable(b + kHubPtr, 8)) {
    ACO_LOG("loadscreen: ACOdyssey.exe does not match 1.5.6: the startup screen stays the game's");
    return;
  }
  g_ok.store(true);
  quiver_touch_on_action(on_action);
  screen_set_context_filter(context_filter);
  screen_set_sprite_sink(sprite_sink);
  if (lab_active()) lab_verb("loadscreen", verb);
}

void loadscreen_on_present(IDXGISwapChain* sc) {
  if (!g_ok.load()) return;
  if (!lab_active() && !config().touch_loading_cards && !g_on) {
    // Off: only the launch's world before the first page is told from a conversation.
    g_watch.store(false);
    if (!g_any_page) {
      const Top top = top_page();
      if (top.pages) g_any_page = true;
      g_ctx_mode.store(top.hub && !g_any_page ? 1 : 0);
    } else {
      g_ctx_mode.store(0);
    }
    return;
  }
  update(sc);
}

}  // namespace aco

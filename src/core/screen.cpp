#include "core/screen.h"

#include <wrl/client.h>
#include <d3d11_1.h>
#include <cstring>
#include <algorithm>
#include <vector>

#include <atomic>
#include <cmath>
#include <limits>
#include <cstdio>
#include <mutex>
#include <map>
#include <string>

#include "core/d3d11_title.h"
#include "core/lab.h"
#include "core/log.h"
#include "core/quiver.h"
#include "core/config.h"
#include "core/ctxgate.h"
#include "dlss/kernels.h"

#include <filesystem>
#include <fstream>
#include <sstream>

namespace aco {
std::atomic<bool> g_screen_census{false};
std::string screen_lead_debug();  // below
std::atomic<bool> g_screen_skipping{false};
namespace {
using Microsoft::WRL::ComPtr;

// Draw signatures (ACOdyssey.exe 1.5.6; frame traces of each screen in the touch-dt lab, see
// docs/TOUCH.md). VS/PS are the first 8 bytes of the DXBC checksum (shader_hash).
constexpr uint64_t kSpriteVS = 0x76b57ce1598793e5ULL;  // UI sprite (PS kSpritePS)
constexpr uint64_t kSpritePS = 0x97091288f72ad57cULL;
// The same sprite PS with this VS draws one full-screen backdrop behind Learn More (every form:
// text shown or hidden, transcript, audio) and behind the tour menu's Yes/No dialogs. No other
// Discovery Tour screen drew it (touch-dt r8-r10, docs/TOUCH.md).
constexpr uint64_t kBackdropVS = 0x071ebcc4dbc6e377ULL;
// The UI composite (UI over the scene). Its t69/t70 still hold the last UI sprite's textures,
// i.e. the topmost element's: for a Yes/No dialog, its key glyphs.
constexpr uint64_t kPanelVS = 0xfb7fdd4f6320831fULL;
constexpr uint64_t kPanelPS = 0x5317c567aa422b99ULL;
constexpr uint64_t kHudPS = 0x4a6d099e4d40262bULL;        // flat HUD sprites (compass)
constexpr uint64_t kMapTerrainPS = 0x30702a002fff28a4ULL; // world map terrain
constexpr uint64_t kMapIconPS = 0xdc97f51365db9f1bULL;    // world map icons
// The menus' text (VS 0970382431fed6e6, t69 the 4096x4096 A8 glyph atlas): the tab bar's labels and
// the key hints' words on the map (touch-dt r62, `screen order`).
constexpr uint64_t kRichTextPS = 0x6c582fcd1f418a97ULL;
constexpr uint64_t kCinemaPS = 0xb4a44393f70c4a98ULL;     // conversation camera (depth of field)
// Drawn once a frame while Ikaros is flown (V), with VS 2b61e5b109a280a8: in every Ikaros census
// (gliding, boosting, stationary mode, looking at the sky) and in none of the other screens'
// (touch-dt r14, docs/TOUCH.md).
constexpr uint64_t kIkarosPS = 0xf5ac1d04b0c879b8ULL;

enum Bit : unsigned {
  kConfirm = 1u << 0,   // a Yes/No dialog's frame
  kMap = 1u << 1,       // the world map
  kTabs = 1u << 2,      // the tour menu's tab bar (Map, Tours, Characters, Timeline, Controls)
  kMenuBg = 1u << 3,    // the title / pause / options backdrop picture
  kPhoto = 1u << 4,     // a 1920x1080 picture (Learn More, a station's info card, the tour menu):
                        // reported, not used to decide
  kCompass = 1u << 5,   // the explore HUD's compass
  kCinema = 1u << 6,    // the conversation camera
  kTourCard = 1u << 7,  // the tour card beside the guide (Start Tour / Close)
  kMapCard = 1u << 8,   // the hovered tour's card on the map (Go to Tour = right click)
  kScene = 1u << 9,     // the 3D world rendered (depth linearisation ran)
  kBackdrop = 1u << 10, // Learn More's full-screen backdrop (also behind the tour menu's Yes/No)
  kInfoCard = 1u << 11, // a station's in-world info card (photo, caption, E Learn More, Hide)
  kIkaros = 1u << 12,   // flying Ikaros, the eagle
  kPhotoMode = 1u << 13, // photo mode's Preview / Take Photo legend box (composition and edit)
  kPhotoEdit = 1u << 14, // photo mode's settings list (edit mode)
  kUi = 1u << 15,       // any UI sprite or HUD draw (reported only; photo mode's Preview draws none)
};
constexpr const char* kBitNames[] = {"confirm", "map", "tabs", "menu_bg", "photo",
                                     "compass", "cinema", "tour_card", "map_card", "scene",
                                     "backdrop", "info_card", "ikaros", "photo_mode", "photo_edit",
                                     "ui"};

std::atomic<unsigned> g_bits{0};
unsigned g_prev = 0;
std::atomic<bool> g_on{false};
std::string g_ctx, g_candidate;
std::atomic<ScreenPhotoFn> g_photo_sink{nullptr};
std::atomic<ScreenSpriteFn> g_sprite_sinks[4] = {};  // screen_set_sprite_sink
// Context filters, applied in registration order (core/screen.h).
constexpr int kMaxFilters = 6;
std::atomic<ScreenContextFilter> g_filters[kMaxFilters] = {};
unsigned g_stable = 0;
std::mutex g_ctx_mu;
std::string g_reported;
unsigned g_last_bits = 0;

std::atomic<bool> g_census_want{false};
std::mutex g_census_mu;
std::map<std::string, unsigned> g_census;  // signature -> draws
std::vector<std::string> g_order;          // the same frame's draws in order (`screen order`)

// Skipping draws (screen_skip_draw).
std::mutex g_skip_mu;
std::vector<uintptr_t> g_skip_lab;  // the lab's: t70 views to drop
// The modules' own (screen_skip_set): t70 views and pixel shaders, by owner.
struct SkipSet {
  std::string owner;
  std::vector<uintptr_t> views;
  std::vector<uint64_t> ps;
  unsigned hits = 0;
  // A run (screen_skip_run): its opening draw, the context it is open on, and whether it was
  // already open at the last Present.
  bool run = false;
  ScreenDrawSig opens;
  ID3D11DeviceContext* open_on = nullptr;
  bool open_at_present = false;
  unsigned runs = 0;  // runs opened
  // A lead (screen_skip_lead): its openers, how many text draws follow one, and per context the
  // text draws still to drop.
  std::vector<ScreenDrawSig> leads, joins;  // glyphs; the pieces between a legend's glyphs ("+")
  int follow = 0;
  int before = 0;
  unsigned lead_glyphs = 0, lead_texts = 0;
};
std::vector<SkipSet> g_skip_sets;
bool g_skip_by_ps = false;  // some set names pixel shaders (under g_skip_mu)
bool g_skip_runs = false;   // some set is a run (under g_skip_mu)
bool g_skip_leads = false;  // some set leads (under g_skip_mu)
bool g_skip_by_view = false;  // the lab or some set names views or shaders (under g_skip_mu)
std::atomic<int> g_lab_drop{0};  // the lab's `screen drop <k>` (0 off)
void skip_update() {
  bool on;
  {
    std::lock_guard lk(g_skip_mu);
    on = !g_skip_lab.empty() || g_lab_drop.load() > 0;
    g_skip_by_ps = false, g_skip_runs = false, g_skip_leads = false, g_skip_by_view = !g_skip_lab.empty();
    for (const SkipSet& s : g_skip_sets) {
      on = on || !s.views.empty() || !s.ps.empty() || s.run || !s.leads.empty();
      g_skip_by_ps = g_skip_by_ps || !s.ps.empty();
      g_skip_runs = g_skip_runs || s.run;
      g_skip_leads = g_skip_leads || !s.leads.empty();
      g_skip_by_view = g_skip_by_view || !s.views.empty() || !s.ps.empty();
    }
  }
  g_screen_skipping.store(on);
}
// Cutting the UI to a band (screen_clip_band).
std::atomic<float> g_clip_top{0}, g_clip_bottom{1};
// The pixel shaders cut: the UI sprite, the map's icons and labels, and the menus' text (found live:
// docs/MENUS.md, "The map's chrome"); the lab can add others (`screen clip ps <hash>`).
std::atomic<uint64_t> g_clip_ps[8] = {kSpritePS, kMapIconPS, kRichTextPS};

D3D11_TEXTURE2D_DESC tex(ID3D11DeviceContext* ctx, UINT slot) {
  D3D11_TEXTURE2D_DESC d{};
  ComPtr<ID3D11ShaderResourceView> srv;
  ctx->PSGetShaderResources(slot, 1, &srv);
  if (!srv) return d;
  ComPtr<ID3D11Resource> r;
  ComPtr<ID3D11Texture2D> t;
  srv->GetResource(&r);
  if (SUCCEEDED(r.As(&t))) t->GetDesc(&d);
  return d;
}
bool is(const D3D11_TEXTURE2D_DESC& d, UINT w, UINT h, DXGI_FORMAT f, UINT mips = 0) {
  return d.Width == w && d.Height == h && d.Format == f && (!mips || d.MipLevels == mips);
}

// ---- lab probe (diagnosis): a sprite draw's material, instance and vertex data ----
struct Probe {
  std::atomic<int> want{0};  // 1 armed
  UINT w = 0, h = 0;
  std::mutex mu;
  std::atomic<bool> got{false};
  ComPtr<ID3D11Buffer> cb3, cb4;
  UINT cb3_off = 0, cb4_off = 0;
  ComPtr<ID3D11ShaderResourceView> t80, t81;
  ComPtr<ID3D11Buffer> vb;
  UINT vb_off = 0, vb_stride = 0;
  D3D11_TEXTURE2D_DESC t69d{}, t70d{};
  void reset() {
    got = false;
    cb3.Reset(), cb4.Reset(), t80.Reset(), t81.Reset(), vb.Reset();
  }
} g_probe;

void probe_capture(ID3D11DeviceContext* ctx, const D3D11_TEXTURE2D_DESC& t69, const D3D11_TEXTURE2D_DESC& t70) {
  if (g_probe.want.load(std::memory_order_relaxed) != 1) return;
  if (t70.Width != g_probe.w || t70.Height != g_probe.h) return;
  std::lock_guard lk(g_probe.mu);
  if (g_probe.got) return;
  ComPtr<ID3D11DeviceContext1> c1;
  if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&c1)))) return;
  UINT first = 0, num = 0;
  c1->PSGetConstantBuffers1(3, 1, &g_probe.cb3, &first, &num);
  g_probe.cb3_off = first * 16;
  c1->VSGetConstantBuffers1(4, 1, &g_probe.cb4, &first, &num);
  g_probe.cb4_off = first * 16;
  ctx->VSGetShaderResources(80, 1, &g_probe.t80);
  ctx->VSGetShaderResources(81, 1, &g_probe.t81);
  ctx->IAGetVertexBuffers(0, 1, &g_probe.vb, &g_probe.vb_stride, &g_probe.vb_off);
  g_probe.t69d = t69, g_probe.t70d = t70;
  g_probe.got = true;
}

bool read_buf(ID3D11DeviceContext* imm, ID3D11Buffer* src, UINT off, UINT size, void* out) {
  if (!src || !size) return false;
  D3D11_BUFFER_DESC sd;
  src->GetDesc(&sd);
  if (off + size > sd.ByteWidth) return false;
  ComPtr<ID3D11Device> dev;
  imm->GetDevice(&dev);
  D3D11_BUFFER_DESC d{};
  d.ByteWidth = (size + 15) & ~15u;
  d.Usage = D3D11_USAGE_STAGING;
  d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ComPtr<ID3D11Buffer> st;
  if (FAILED(dev->CreateBuffer(&d, nullptr, &st))) return false;
  D3D11_BOX box{off, 0, 0, off + size, 1, 1};
  imm->CopySubresourceRegion(st.Get(), 0, 0, 0, 0, src, 0, &box);
  D3D11_MAPPED_SUBRESOURCE m{};
  if (FAILED(imm->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
  memcpy(out, m.pData, size);
  imm->Unmap(st.Get(), 0);
  return true;
}
// Element e of a buffer SRV (elem bytes each), n elements.
bool read_srv(ID3D11DeviceContext* imm, ID3D11ShaderResourceView* v, UINT elem, UINT e, UINT n, void* out) {
  if (!v) return false;
  D3D11_SHADER_RESOURCE_VIEW_DESC vd;
  v->GetDesc(&vd);
  UINT firstel = vd.ViewDimension == D3D11_SRV_DIMENSION_BUFFEREX ? vd.BufferEx.FirstElement : vd.Buffer.FirstElement;
  ComPtr<ID3D11Resource> r;
  v->GetResource(&r);
  ComPtr<ID3D11Buffer> b;
  if (FAILED(r.As(&b))) return false;
  return read_buf(imm, b.Get(), (firstel + e) * elem, n * elem, out);
}

std::string probe_report() {
  std::string s;
  auto app = [&](const char* fmt, auto... a) {
    char buf[512];
    snprintf(buf, sizeof(buf), fmt, a...);
    s += buf;
  };
  ComPtr<ID3D11Device> dev;
  g_probe.cb3->GetDevice(&dev);
  ComPtr<ID3D11DeviceContext> imm;
  dev->GetImmediateContext(&imm);
  ++g_ctx_gate_exempt;
  float cb3[308]{};
  uint32_t cb4[128]{};
  const bool h3 = read_buf(imm.Get(), g_probe.cb3.Get(), g_probe.cb3_off, sizeof(cb3), cb3);
  const bool h4 = g_probe.cb4 && read_buf(imm.Get(), g_probe.cb4.Get(), g_probe.cb4_off, sizeof(cb4), cb4);
  app("{\"t69\":[%u,%u,%d],\"t70\":[%u,%u,%d],\"cb3\":[", g_probe.t69d.Width, g_probe.t69d.Height,
      int(g_probe.t69d.Format), g_probe.t70d.Width, g_probe.t70d.Height, int(g_probe.t70d.Format));
  for (int i = 0; h3 && i < 308; ++i) app("%s%.6g", i ? "," : "", cb3[i]);
  app("],\"cb4\":[");
  for (int i = 0; h4 && i < 128; ++i) app("%s%u", i ? "," : "", cb4[i]);
  app("]");
  uint32_t vb[4]{};
  if (g_probe.vb && read_buf(imm.Get(), g_probe.vb.Get(), g_probe.vb_off, 16, vb))
    app(",\"vb\":[%u,%u,%u,%u],\"vb_stride\":%u", vb[0], vb[1], vb[2], vb[3], g_probe.vb_stride);
  if (h4) {
    const uint32_t inst = vb[0];
    const uint32_t rec = inst * 2 + cb4[77];  // cb4[19].y
    uint32_t r[8]{};
    if (read_srv(imm.Get(), g_probe.t80.Get(), 16, rec, 2, r)) {
      app(",\"rec\":%u,\"recd\":[%u,%u,%u,%u,%u,%u,%u,%u]", rec, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
      float m[12]{};
      if (read_srv(imm.Get(), g_probe.t80.Get(), 16, r[1], 3, m)) {
        app(",\"world\":[");
        for (int i = 0; i < 12; ++i) app("%s%.6g", i ? "," : "", m[i]);
        app("]");
      }
      float bb[12]{};
      if (read_srv(imm.Get(), g_probe.t80.Get(), 16, r[0], 3, bb)) {
        app(",\"cluster\":[");
        for (int i = 0; i < 12; ++i) app("%s%.6g", i ? "," : "", bb[i]);
        app("]");
      }
      const uint32_t vbase = r[4];
      uint32_t vx[28]{};
      if (read_srv(imm.Get(), g_probe.t81.Get(), 4, vbase, 28, vx)) {
        app(",\"vbase\":%u,\"verts\":[", vbase);
        for (int i = 0; i < 4; ++i) {
          const uint32_t* q = vx + 7 * i;
          app("%s{\"raw\":[%u,%u,%u,%u,%u,%u,%u],\"uv\":[%.5f,%.5f]}", i ? "," : "", q[0], q[1], q[2], q[3], q[4], q[5],
              q[6], int16_t(q[5] & 0xffff) / 2048.0, int16_t(q[5] >> 16) / 2048.0);
        }
        app("]");
      }
    }
  }
  --g_ctx_gate_exempt;
  return s + "}";
}

std::string decide(unsigned b) {
  // The confirm signature is the topmost element being a key glyph. The loading screen's Q/E
  // hint and the world's key prompts look the same, so a dialog counts only over the map and
  // menus, where Yes/No dialogs were seen. The photo is no host: a station's info card draws it,
  // and a key glyph can be topmost for a frame or two as the card comes up.
  const bool backdrop = (b & kBackdrop) && !(b & kCompass);  // see tour_info below
  // Photo mode (F3) first: its key legends leave a glyph topmost and it draws the Learn More
  // backdrop as it opens, which would read as confirm. Not "explore", so walk_to refuses.
  if (b & kPhotoMode) return b & kPhotoEdit ? "photo,photo_edit" : "photo,photo_compose";
  if ((b & kConfirm) && ((b & (kMap | kTabs | kMenuBg)) || backdrop)) return "confirm";
  if (b & kMap) return b & kMapCard ? "map,map_card" : "map";
  if (b & (kTabs | kMenuBg)) return "menu";
  // Ikaros (V) keeps the world and the compass: before explore, whose tap walks. The name
  // doesn't contain "explore", so walk_to refuses there.
  if (b & kIkaros) return "ikaros";
  // Learn More hides the HUD. The same backdrop also draws in the world with the compass up
  // (a tour's start banner, touch-dt r11): that stays explore.
  if (backdrop) return "tour_info";
  if (b & kCompass) {
    if (b & kTourCard) return "explore,tour_card";
    return b & kInfoCard ? "explore,info_card" : "explore";
  }
  if (b & kCinema) return "dialog";
  if (b & kConfirm) return "loading";  // only the loading hint's glyphs
  // The world without the HUD's compass: a conversation's shot with no character in the
  // conversation shader (a cut to the ground, the guide walking off), or a station's camera.
  // Walking the world always shows the compass, so this is not explore: taps there would walk.
  if (b & kScene) return "dialog";
  return "loading";
}

std::string bits_json(unsigned b) {
  std::string s = "[";
  for (unsigned i = 0; i < std::size(kBitNames); ++i)
    if (b & (1u << i)) s += std::string(s.size() > 1 ? "," : "") + "\"" + kBitNames[i] + "\"";
  return s + "]";
}
}  // namespace

// Lab (`screen uv <w> <h> [n]`): the stream-out capture below armed for the n-th sprite draw of a frame
// whose t70 is w x h, whichever texture it is (where a UI picture lands on screen).
static std::atomic<uint32_t> g_uv_lab_size{0};  // w << 16 | h, 0 off
static std::atomic<int> g_uv_lab_nth{0}, g_uv_lab_seen{0};
static std::atomic<ID3D11Device*> g_uv_lab_dev{nullptr};  // the drawing device, no reference (lives as long as the game)
static ID3D11Device* screen_lab_device() { return g_uv_lab_dev.load(); }
static void uv_note_sprite(ID3D11DeviceContext* ctx, const D3D11_TEXTURE2D_DESC& t70);
static bool screen_uv_armed();
static ID3D11Texture2D* const kUvLabAny = reinterpret_cast<ID3D11Texture2D*>(uintptr_t(1));  // compared only
static float g_uv_lab_vp[4];
static UINT g_uv_lab_rt[2];

void screen_init() {
  if constexpr (title::origins) return;
  // The touch layout these contexts drive (dist/touch/5059, packaged as touch.json beside the
  // DLL). The SDK keeps it and sends it again after every reconnect; a phone only uses it
  // while it streams.
  {
    std::ifstream f(std::filesystem::path(module_dir() + L"\\touch.json"), std::ios::binary);
    if (f) {
      std::stringstream ss;
      ss << f.rdbuf();
      quiver_touch_layout(ss.str().c_str());
      ACO_LOG("screen: touch layout touch.json (%zu bytes) sent", ss.str().size());
    }
  }
  // From load until detection recognises a screen (the first Presents, after the game's own
  // splash), the game is launching: `loading`, whose layer is bare, so no buttons sit around the
  // splash. The SDK keeps it for the connection. Detection's first context replaces it.
  if (quiver_sdk_opened()) {
    quiver_touch_context("loading");
    std::lock_guard lk(g_ctx_mu);
    g_reported = "loading";
  }
  lab_verb("screen", [](const std::vector<std::string>& a, bool& ok) -> std::string {
    if (!a.empty() && (a[0] == "census" || a[0] == "order")) {
      {
        std::lock_guard lk(g_census_mu);
        g_census.clear();
        g_order.clear();
      }
      g_census_want.store(true);
      // armed at the next Present, recorded until the one after
      if (!wait_presents(3, 5000)) return lab_error(ok, "no Present");
      std::lock_guard lk(g_census_mu);
      if (a[0] == "order") {
        std::string s = "[";
        for (size_t i = 0; i < g_order.size(); ++i) s += std::string(i ? "," : "") + json_str(std::to_string(i) + " " + g_order[i]);
        return s + "]";
      }
      std::string s = "[";
      for (auto& [e, n] : g_census) s += std::string(s.size() > 1 ? "," : "") + json_str(std::to_string(n) + " " + e);
      return s + "]";
    }
    if (!a.empty() && a[0] == "skip") {
      // screen skip <t70 view>... | off: drop the draws with those t70 views (lab diagnosis).
      {
        std::lock_guard lk(g_skip_mu);
        g_skip_lab.clear();
        for (size_t i = 1; i < a.size(); ++i)
          if (a[i] != "off") g_skip_lab.push_back(uintptr_t(strtoull(a[i].c_str(), nullptr, 16)));
      }
      skip_update();
      std::lock_guard lk(g_skip_mu);
      std::string sets = "[";
      for (const SkipSet& s : g_skip_sets) {
        char b[160];
        if (s.run)
          snprintf(b, sizeof(b), "%s{\"owner\":\"%s\",\"run\":true,\"runs\":%u,\"hits\":%u}",
                   sets.size() > 1 ? "," : "", s.owner.c_str(), s.runs, s.hits);
        else if (!s.leads.empty())
          snprintf(b, sizeof(b), "%s{\"owner\":\"%s\",\"leads\":%zu,\"before\":%d,\"follow\":%d,\"glyphs\":%u,\"texts\":%u}",
                   sets.size() > 1 ? "," : "", s.owner.c_str(), s.leads.size(), s.before, s.follow, s.lead_glyphs, s.lead_texts);
        else
          snprintf(b, sizeof(b), "%s{\"owner\":\"%s\",\"views\":%zu,\"ps\":%zu,\"hits\":%u}",
                   sets.size() > 1 ? "," : "", s.owner.c_str(), s.views.size(), s.ps.size(), s.hits);
        sets += b;
      }
      return "{\"skipping\":" + std::to_string(g_skip_lab.size()) + ",\"sets\":" + sets + "],\"lead\":" + screen_lead_debug() + "}";
    }
    if (!a.empty() && a[0] == "drop") {
      // screen drop <k> | off: drop the k-th text draw after each UI composite, per context (lab diagnosis).
      g_lab_drop.store(a.size() >= 2 && a[1] != "off" ? std::stoi(a[1]) : 0);
      skip_update();
      return "{\"drop\":" + std::to_string(g_lab_drop.load()) + "}";
    }
    if (!a.empty() && a[0] == "clip") {
      // screen clip <top> <bottom> | off | ps <hash>: cut the UI to a band (lab), or cut that PS too.
      if (a.size() >= 3 && a[1] == "ps") {
        const uint64_t h = strtoull(a[2].c_str(), nullptr, 16);
        for (auto& c : g_clip_ps) {
          uint64_t z = 0;
          if (c.load() == h || c.compare_exchange_strong(z, h)) break;
        }
      } else if (a.size() >= 3) {
        screen_clip_band(std::stof(a[1]), std::stof(a[2]));
      } else {
        screen_clip_band(0, 1);
      }
      char b[96];
      snprintf(b, sizeof(b), "{\"clipping\":%s,\"top\":%.3f,\"bottom\":%.3f}", g_screen_clipping.load() ? "true" : "false",
               g_clip_top.load(), g_clip_bottom.load());
      return b;
    }
    if (!a.empty() && a[0] == "uv" && a.size() >= 3) {
      // screen uv <w> <h> [n]: where the n-th sprite draw of a w x h picture lands (stream out, lab diagnosis).
      g_uv_lab_size.store(uint32_t(std::stoul(a[1])) << 16 | uint32_t(std::stoul(a[2])));
      g_uv_lab_nth.store(a.size() >= 4 ? std::stoi(a[3]) : 0);
      g_uv_lab_seen.store(0);
      for (int i = 0; !g_uv_lab_dev.load() && i < 60; ++i) wait_presents(1, 2000);
      bool armed = false;
      on_present([&] {
        ComPtr<ID3D11DeviceContext> imm;
        if (ID3D11Device* dev = screen_lab_device()) dev->GetImmediateContext(&imm);
        armed = imm && screen_photo_uv_arm(imm.Get(), kUvLabAny);
      });
      int got = 0;
      ScreenPhotoUv r;
      for (int i = 0; armed && got == 0 && i < 400; ++i)
        if (!on_present([&] {
              ComPtr<ID3D11DeviceContext> imm;
              if (ID3D11Device* dev = screen_lab_device()) dev->GetImmediateContext(&imm);
              got = imm ? screen_photo_uv_poll(imm.Get(), &r) : -1;
            }))
          break;
      g_uv_lab_size.store(0);
      if (!armed) return lab_error(ok, "the capture could not be armed");
      char b[500];
      snprintf(b, sizeof(b),
               "{\"got\":%d,\"seen\":%d,\"tris\":%d,\"x\":[%.4f,%.4f],\"y\":[%.4f,%.4f],\"u\":[%.4f,%.4f],\"v\":[%.4f,%.4f],"
               "\"j\":[%.4g,%.4g,%.4g,%.4g],\"viewport\":[%.1f,%.1f,%.1f,%.1f],\"target\":[%u,%u]}",
               got, g_uv_lab_seen.load(), r.tris, r.x0, r.x1, r.y0, r.y1, r.u0, r.u1, r.v0, r.v1, r.j[0], r.j[1], r.j[2], r.j[3],
               g_uv_lab_vp[0], g_uv_lab_vp[1], g_uv_lab_vp[2], g_uv_lab_vp[3], g_uv_lab_rt[0], g_uv_lab_rt[1]);
      return b;
    }
    if (!a.empty() && a[0] == "probe") {
      {
        std::lock_guard lk(g_probe.mu);
        g_probe.reset();
      }
      g_probe.w = a.size() > 2 ? std::stoul(a[1]) : 1920;
      g_probe.h = a.size() > 2 ? std::stoul(a[2]) : 1080;
      g_probe.want.store(1);
      for (int i = 0; i < 30 && !g_probe.got; ++i) wait_presents(1, 2000);
      g_probe.want.store(0);
      if (!g_probe.got) return lab_error(ok, "no such draw");
      std::string r;
      if (!on_present([&] { r = probe_report(); })) return lab_error(ok, "no Present");
      std::lock_guard lk(g_probe.mu);
      g_probe.reset();
      return r;
    }
    std::lock_guard lk(g_ctx_mu);
    return "{\"context\":" + json_str(g_reported) + ",\"signals\":" + bits_json(g_last_bits) +
           ",\"active\":" + (g_on.load() ? "true" : "false") + "}";
  });
}

void screen_note_scene() {
  if (g_on.load(std::memory_order_relaxed)) g_bits.fetch_or(kScene, std::memory_order_relaxed);
}

void screen_note_draw(ID3D11DeviceContext* ctx, ShaderClass c) {
  if constexpr (title::origins) return;
  const bool census = g_screen_census.load(std::memory_order_relaxed);
  if (!g_on.load(std::memory_order_relaxed) && !census) return;
  ComPtr<ID3D11PixelShader> ps;
  ctx->PSGetShader(&ps, nullptr, nullptr);
  const uint64_t p = shader_hash(ps.Get());
  unsigned bit = 0;
  if (p == kMapTerrainPS || p == kMapIconPS) bit = kMap;
  else if (p == kCinemaPS) bit = kCinema;
  else if (p == kIkarosPS) bit = kIkaros;
  if (bit && !census) {
    g_bits.fetch_or(bit, std::memory_order_relaxed);
    return;
  }
  ComPtr<ID3D11VertexShader> vs;
  ctx->VSGetShader(&vs, nullptr, nullptr);
  const uint64_t v = shader_hash(vs.Get());
  const auto t69 = tex(ctx, 69), t70 = tex(ctx, 70);
  if (census) {
    char buf[160];
    if (screen_wants(c))
      snprintf(buf, sizeof(buf), "vs %016llx ps %016llx t69 %ux%u/%d/m%u/u%d t70 %ux%u/%d/m%u/u%d",
               (unsigned long long)v, (unsigned long long)p, t69.Width, t69.Height, (int)t69.Format, t69.MipLevels,
               (int)t69.Usage, t70.Width, t70.Height, (int)t70.Format, t70.MipLevels, (int)t70.Usage);
    else
      snprintf(buf, sizeof(buf), "(other) vs %016llx ps %016llx", (unsigned long long)v, (unsigned long long)p);
    std::lock_guard lk(g_census_mu);
    ++g_census[buf];
    // `screen order`: every draw of the frame in order, with its class and textures (lab diagnosis).
    // The world draws more than 4000: past that only the UI classes are kept (they come last).
    if (g_order.size() < 4000 || ((screen_wants(c) || c == ShaderClass::UiRichText) && g_order.size() < 8000)) {
      ComPtr<ID3D11ShaderResourceView> s70;
      ctx->PSGetShaderResources(70, 1, &s70);
      char o[220];
      snprintf(o, sizeof(o), "c%d vs %016llx ps %016llx t69 %ux%u/%d t70 %ux%u/%d/m%u %p %s%p", int(c),
               (unsigned long long)v, (unsigned long long)p, t69.Width, t69.Height, (int)t69.Format, t70.Width,
               t70.Height, (int)t70.Format, t70.MipLevels, static_cast<void*>(s70.Get()),
               ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE ? "imm " : "def ", static_cast<void*>(ctx));
      g_order.push_back(o);
    }
    if (!screen_wants(c)) return;
  }
  if (bit) {
    g_bits.fetch_or(bit, std::memory_order_relaxed);
    return;
  }
  if (p == kSpritePS || p == kHudPS) g_bits.fetch_or(kUi, std::memory_order_relaxed);
  const bool solid = is(t69, 4, 4, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
  if (v == kPanelVS && p == kPanelPS) {
    if (solid && is(t70, 64, 64, DXGI_FORMAT_BC3_UNORM, 7)) bit = kConfirm;
  } else if (v == kBackdropVS && p == kSpritePS) {
    bit = kBackdrop;
  } else if (v == kSpriteVS && p == kSpritePS) {
    probe_capture(ctx, t69, t70);
    if (g_uv_lab_size.load(std::memory_order_relaxed) || screen_uv_armed()) {
      if (!g_uv_lab_dev.load(std::memory_order_relaxed)) {
        ComPtr<ID3D11Device> d;
        ctx->GetDevice(&d);
        g_uv_lab_dev.store(d.Get());
      }
      uv_note_sprite(ctx, t70);
    }
    if (g_sprite_sinks[0].load(std::memory_order_relaxed)) {
      ID3D11ShaderResourceView* srv[2]{};
      ctx->PSGetShaderResources(69, 2, srv);
      for (const auto& slot : g_sprite_sinks)
        if (const ScreenSpriteFn fn = slot.load(std::memory_order_relaxed)) fn(srv[0], srv[1]);
      for (auto* r : srv)
        if (r) r->Release();
    }
    if (solid && is(t70, 128, 128, DXGI_FORMAT_BC7_UNORM, 8)) bit = kTabs;
    // The title, pause and options screens' backdrop picture. (Their smoke layer, PS
    // ab63cf5b0fe8f038, also draws behind in-world location and station-title banners.)
    else if (is(t70, 2048, 1024, DXGI_FORMAT_BC7_UNORM, 1)) bit = kMenuBg;
    else if (solid && is(t70, 1920, 1080, DXGI_FORMAT_BC7_UNORM, 1) && t70.Usage == D3D11_USAGE_IMMUTABLE) {
      bit = kPhoto;
      if (const ScreenPhotoFn fn = g_photo_sink.load()) {
        ComPtr<ID3D11ShaderResourceView> srv;
        ctx->PSGetShaderResources(70, 1, &srv);
        ComPtr<ID3D11Resource> r;
        ComPtr<ID3D11Texture2D> t;
        if (srv) srv->GetResource(&r);
        if (r && SUCCEEDED(r.As(&t))) {
          screen_uv_note_photo_draw(t.Get());
          fn(t.Get());
        }
      }
    }
    else if (solid && is(t70, 512, 512, DXGI_FORMAT_BC7_UNORM, 1)) bit = kMapCard;
    else if (is(t69, 128, 128, DXGI_FORMAT_BC3_UNORM, 8) && is(t70, 256, 256, DXGI_FORMAT_BC7_UNORM)) bit = kTourCard;
    // The info card's panel: a 256x256 BC7 (9 mips) over a 16x16 BC1.
    else if (is(t69, 256, 256, DXGI_FORMAT_BC7_UNORM) && is(t70, 16, 16, DXGI_FORMAT_BC1_UNORM)) bit = kInfoCard;
    // Photo mode: the box behind its Preview / Take Photo legend, a 32x32 BC1 over a 32x32 BC3
    // (composition and edit mode alike); the settings list's rows, the 512x512 BC1 atlas over a
    // key-glyph-sized 64x64 BC3 (edit mode only). Neither drew on any other screen (r14).
    else if (is(t69, 32, 32, DXGI_FORMAT_BC1_UNORM) && is(t70, 32, 32, DXGI_FORMAT_BC3_UNORM)) bit = kPhotoMode;
    else if (is(t69, 512, 512, DXGI_FORMAT_BC1_UNORM, 10) && is(t70, 64, 64, DXGI_FORMAT_BC3_UNORM, 7)) bit = kPhotoEdit;
  } else if (p == kHudPS) {
    if (is(t69, 512, 16, DXGI_FORMAT_BC3_UNORM)) bit = kCompass;
  }
  if (bit) g_bits.fetch_or(bit, std::memory_order_relaxed);
}

// ---- skipping draws (the lab's and the modules', state above) ----
namespace {
bool sig_matches(ID3D11DeviceContext* ctx, const ScreenDrawSig& g) {
  ComPtr<ID3D11PixelShader> ps;
  ctx->PSGetShader(&ps, nullptr, nullptr);
  if (shader_hash(ps.Get()) != g.ps) return false;
  ComPtr<ID3D11VertexShader> vs;
  ctx->VSGetShader(&vs, nullptr, nullptr);
  if (shader_hash(vs.Get()) != g.vs) return false;
  return is(tex(ctx, 69), g.w69, g.h69, g.f69) && is(tex(ctx, 70), g.w70, g.h70, g.f70);
}
}  // namespace

// ---- leads (screen_skip_lead): a key glyph and the text drawn just before and after it ----
namespace {
// One UI pass at a time (the UI is recorded on one context a frame). Each UI draw adds its signature
// to a running hash from the last UI composite, so a draw's place in the pass is (position, hash of
// everything before it). Text right after a glyph is dropped as it comes; text right before a glyph
// can only be known once the glyph comes, so its place is remembered and the text drawn at the same
// place in the next pass (same position, same hash before it) is dropped. A prompt's label therefore
// shows for one frame when it first appears.
struct LeadPass {
  ID3D11DeviceContext* ctx = nullptr;
  uint64_t hash = 1469598103934665603ull;
  int pos = 0;
  int after_left = 0;
  bool last_glyph = false;  // the last UI draw was a glyph
  std::vector<std::pair<int, uint64_t>> run;         // the texts since the last other UI draw
  std::vector<std::pair<int, uint64_t>> mark, drop;  // seen before a glyph in this pass; to drop in this one
} g_lp;
uint64_t fnv(uint64_t h, uint64_t v) {
  for (int i = 0; i < 8; ++i) h = (h ^ ((v >> (8 * i)) & 0xff)) * 1099511628211ull;
  return h;
}
}  // namespace

std::string screen_lead_debug() {
  // Called under g_skip_mu (the `screen skip` verb): the places marked in this pass and dropped from it.
  std::string s = "\"marked";
  for (const auto& m : g_lp.mark) s += " " + std::to_string(m.first) + ":" + std::to_string(m.second % 100000);
  s += " dropping";
  for (const auto& m : g_lp.drop) s += " " + std::to_string(m.first) + ":" + std::to_string(m.second % 100000);
  return s + " pos " + std::to_string(g_lp.pos) + "\"";
}

bool screen_lead_draw(ID3D11DeviceContext* ctx, ShaderClass c) {
  if (c == ShaderClass::UIComposite) {
    std::lock_guard lk(g_skip_mu);
    if (g_lp.ctx == ctx || !g_lp.ctx) {
      g_lp.drop.swap(g_lp.mark);
      g_lp.mark.clear(), g_lp.run.clear();
      g_lp.hash = 1469598103934665603ull, g_lp.pos = 0, g_lp.after_left = 0, g_lp.last_glyph = false, g_lp.ctx = nullptr;
    }
    return false;
  }
  const bool text = c == ShaderClass::UiRichText;
  // Only the UI pass's sprites and text: the screen signatures (UiScreen) include the conversation shader, which
  // draws characters in the 3D world on other contexts.
  if (!text && c != ShaderClass::UiSprite && c != ShaderClass::UiPlain) return false;
  // The draw's signature, read outside the lock.
  ComPtr<ID3D11VertexShader> vs;
  ctx->VSGetShader(&vs, nullptr, nullptr);
  const auto t69 = tex(ctx, 69), t70 = tex(ctx, 70);
  uint64_t item = fnv(fnv(uint64_t(c), shader_hash(vs.Get())), (uint64_t(t69.Width) << 48) | (uint64_t(t69.Height) << 32) | t69.Format);
  item = fnv(item, (uint64_t(t70.Width) << 48) | (uint64_t(t70.Height) << 32) | t70.Format);
  std::vector<ScreenDrawSig> sigs, joins;
  int before = 0, follow = 0;
  {
    std::lock_guard lk(g_skip_mu);
    for (const SkipSet& s : g_skip_sets)
      if (!s.leads.empty()) {
        sigs = s.leads, joins = s.joins, before = s.before, follow = s.follow;
        break;
      }
  }
  bool glyph = false, join = false;
  if (c == ShaderClass::UiSprite) {
    for (const ScreenDrawSig& g : sigs) glyph = glyph || sig_matches(ctx, g);
    for (const ScreenDrawSig& g : joins) join = join || (!glyph && sig_matches(ctx, g));
  }
  std::lock_guard lk(g_skip_mu);
  SkipSet* set = nullptr;
  for (SkipSet& s : g_skip_sets)
    if (!s.leads.empty()) {
      set = &s;
      break;
    }
  if (!set) return false;
  if (g_lp.ctx && g_lp.ctx != ctx) return false;  // another context's UI mid-pass: leave it
  g_lp.ctx = ctx;
  const std::pair<int, uint64_t> here{g_lp.pos, g_lp.hash};
  g_lp.hash = fnv(g_lp.hash, item), ++g_lp.pos;
  if (text || join) {
    // Texts and joiners wait in the run for a glyph; a joiner right after a glyph goes with it.
    if (g_lp.run.size() < 16) g_lp.run.push_back(here);
    bool hit = false;
    if (g_lp.after_left > 0 || (join && g_lp.last_glyph)) --g_lp.after_left, hit = true;
    for (const auto& d : g_lp.drop) hit = hit || d == here;
    if (hit) ++set->lead_texts, ++set->hits;
    return hit;
  }
  g_lp.last_glyph = glyph;
  if (glyph) {
    const size_t n = std::min(g_lp.run.size(), size_t(std::max(0, before)));
    for (size_t i = g_lp.run.size() - n; i < g_lp.run.size(); ++i)
      if (g_lp.mark.size() < 64) g_lp.mark.push_back(g_lp.run[i]);
    g_lp.after_left = follow;
    ++set->lead_glyphs, ++set->hits;
  } else {
    g_lp.after_left = 0;
  }
  g_lp.run.clear();
  return glyph;
}

bool screen_skip_draw(ID3D11DeviceContext* ctx, ShaderClass c) {
  if constexpr (title::origins) return false;
  bool runs, leads, by_view;
  {
    std::lock_guard lk(g_skip_mu);
    runs = g_skip_runs, leads = g_skip_leads, by_view = g_skip_by_view;
  }
  if (const int k = g_lab_drop.load(std::memory_order_relaxed); k > 0) {
    // The lab's `screen drop <k>`: the k-th text draw on a context after its last UI composite.
    static std::map<ID3D11DeviceContext*, int> n;
    std::lock_guard lk(g_skip_mu);
    if (c == ShaderClass::UIComposite) n[ctx] = 0;
    else if (c == ShaderClass::UiRichText && ++n[ctx] == k) return true;
  }
  if (leads && screen_lead_draw(ctx, c)) return true;
  if (runs) {
    // Runs (screen_skip_run) take the UI draws from their opening draw and end at the UI composite.
    const bool ui = c == ShaderClass::UiSprite || c == ShaderClass::UiRichText || c == ShaderClass::UiScreen;
    if (c == ShaderClass::UIComposite || ui) {
      std::lock_guard lk(g_skip_mu);
      for (SkipSet& s : g_skip_sets) {
        if (!s.run) continue;
        if (c == ShaderClass::UIComposite) {
          if (s.open_on == ctx) s.open_on = nullptr;
        } else if (s.open_on == ctx) {
          ++s.hits;
          return true;
        } else if (!s.open_on && c == ShaderClass::UiSprite && sig_matches(ctx, s.opens)) {
          s.open_on = ctx, s.open_at_present = false;
          ++s.runs, ++s.hits;
          return true;
        }
      }
    }
  }
  if (c == ShaderClass::UIComposite || !by_view) return false;
  ComPtr<ID3D11ShaderResourceView> s70;
  ctx->PSGetShaderResources(70, 1, &s70);
  const uintptr_t view = reinterpret_cast<uintptr_t>(s70.Get());
  uint64_t p = 0;
  bool by_ps;
  {
    std::lock_guard lk(g_skip_mu);
    by_ps = g_skip_by_ps;
  }
  if (by_ps) {
    ComPtr<ID3D11PixelShader> ps;
    ctx->PSGetShader(&ps, nullptr, nullptr);
    p = ps ? shader_hash(ps.Get()) : 0;
  }
  std::lock_guard lk(g_skip_mu);
  for (const uintptr_t v : g_skip_lab)
    if (view && v == view) return true;
  for (SkipSet& s : g_skip_sets) {
    bool hit = false;
    for (const uintptr_t v : s.views) hit = hit || (view && v == view);
    for (const uint64_t h : s.ps) hit = hit || (p && h == p);
    if (hit) {
      ++s.hits;
      return true;
    }
  }
  return false;
}

void screen_skip_set(const char* owner, const std::vector<uintptr_t>& views, const std::vector<uint64_t>& ps) {
  if constexpr (title::origins) return;
  {
    std::lock_guard lk(g_skip_mu);
    auto it = std::find_if(g_skip_sets.begin(), g_skip_sets.end(), [&](const SkipSet& s) { return s.owner == owner; });
    if (it == g_skip_sets.end()) {
      if (views.empty() && ps.empty()) return;
      g_skip_sets.push_back({owner, {}, {}, 0});
      it = g_skip_sets.end() - 1;
    }
    if (it->views == views && it->ps == ps) return;
    it->views = views, it->ps = ps;
  }
  skip_update();
}

void screen_skip_run(const char* owner, const ScreenDrawSig* opens) {
  if constexpr (title::origins) return;
  {
    std::lock_guard lk(g_skip_mu);
    auto it = std::find_if(g_skip_sets.begin(), g_skip_sets.end(), [&](const SkipSet& s) { return s.owner == owner; });
    if (it == g_skip_sets.end()) {
      if (!opens) return;
      g_skip_sets.push_back({owner, {}, {}, 0});
      it = g_skip_sets.end() - 1;
    }
    if (it->run == (opens != nullptr) && (!opens || !memcmp(&it->opens, opens, sizeof(*opens)))) return;
    it->views.clear(), it->ps.clear();
    it->run = opens != nullptr;
    if (opens) it->opens = *opens;
    it->open_on = nullptr;
  }
  skip_update();
}

void screen_skip_lead(const char* owner, const std::vector<ScreenDrawSig>& opens, const std::vector<ScreenDrawSig>& joins,
                      int before, int follow) {
  if constexpr (title::origins) return;
  {
    std::lock_guard lk(g_skip_mu);
    auto it = std::find_if(g_skip_sets.begin(), g_skip_sets.end(), [&](const SkipSet& s) { return s.owner == owner; });
    if (it == g_skip_sets.end()) {
      if (opens.empty()) return;
      g_skip_sets.push_back({owner, {}, {}, 0});
      it = g_skip_sets.end() - 1;
    }
    const bool same = it->follow == follow && it->before == before && it->leads.size() == opens.size() &&
                      it->joins.size() == joins.size() &&
                      (joins.empty() || !memcmp(it->joins.data(), joins.data(), joins.size() * sizeof(ScreenDrawSig))) &&
                      (opens.empty() || !memcmp(it->leads.data(), opens.data(), opens.size() * sizeof(ScreenDrawSig)));
    if (same) return;
    it->views.clear(), it->ps.clear(), it->run = false;
    it->leads = opens, it->joins = joins, it->follow = follow, it->before = before;
  }
  skip_update();
}

void screen_skip_lead_hits(const char* owner, unsigned* glyphs, unsigned* texts) {
  std::lock_guard lk(g_skip_mu);
  *glyphs = *texts = 0;
  for (const SkipSet& s : g_skip_sets)
    if (s.owner == owner) *glyphs = s.lead_glyphs, *texts = s.lead_texts;
}

unsigned screen_skip_hits(const char* owner) {
  std::lock_guard lk(g_skip_mu);
  for (const SkipSet& s : g_skip_sets)
    if (s.owner == owner) return s.hits;
  return 0;
}

// ---- cutting the UI to a band (screen_clip_band) ----
std::atomic<bool> g_screen_clipping{false};
namespace {
std::mutex g_clip_mu;
std::map<ID3D11RasterizerState*, ID3D11RasterizerState*> g_clip_rs;  // the game's state -> with scissor
ID3D11RasterizerState* scissor_state(ID3D11DeviceContext* ctx, ID3D11RasterizerState* game) {
  std::lock_guard lk(g_clip_mu);
  if (auto it = g_clip_rs.find(game); it != g_clip_rs.end()) return it->second;
  if (g_clip_rs.size() > 64) return nullptr;
  D3D11_RASTERIZER_DESC d{};
  if (game) {
    game->GetDesc(&d);
  } else {
    d.FillMode = D3D11_FILL_SOLID, d.CullMode = D3D11_CULL_BACK, d.DepthClipEnable = TRUE;
  }
  d.ScissorEnable = TRUE;
  ComPtr<ID3D11Device> dev;
  ctx->GetDevice(&dev);
  ID3D11RasterizerState* s = nullptr;
  if (!dev || FAILED(dev->CreateRasterizerState(&d, &s))) return nullptr;
  if (game) game->AddRef();  // kept as the map's key while its clone lives
  g_clip_rs[game] = s;
  return s;
}
}  // namespace

void screen_clip_band(float top, float bottom) {
  g_clip_top.store(top), g_clip_bottom.store(bottom);
  g_screen_clipping.store(top < bottom && (top > 0 || bottom < 1));
}

bool screen_clip_begin(ID3D11DeviceContext* ctx, ScreenClipSave* save) {
  if constexpr (title::origins) return false;
  ComPtr<ID3D11PixelShader> ps;
  ctx->PSGetShader(&ps, nullptr, nullptr);
  const uint64_t p = shader_hash(ps.Get());
  bool cut = false;
  for (const auto& h : g_clip_ps) cut = cut || (p && h.load(std::memory_order_relaxed) == p);
  if (!cut) return false;
  D3D11_VIEWPORT vp{};
  UINT nv = 1;
  ctx->RSGetViewports(&nv, &vp);
  if (!nv || !(vp.Width > 0) || !(vp.Height > 0)) return false;
  ctx->RSGetState(&save->rs);
  ID3D11RasterizerState* s = scissor_state(ctx, save->rs);
  if (!s) {
    if (save->rs) save->rs->Release(), save->rs = nullptr;
    return false;
  }
  save->n = 16;
  ctx->RSGetScissorRects(&save->n, save->rects);
  const D3D11_RECT r{LONG(vp.TopLeftX), LONG(vp.TopLeftY + g_clip_top.load() * vp.Height), LONG(vp.TopLeftX + vp.Width),
                     LONG(vp.TopLeftY + g_clip_bottom.load() * vp.Height)};
  ctx->RSSetState(s);
  ctx->RSSetScissorRects(1, &r);
  return true;
}

void screen_clip_end(ID3D11DeviceContext* ctx, ScreenClipSave* save) {
  ctx->RSSetState(save->rs);
  ctx->RSSetScissorRects(save->n, save->n ? save->rects : nullptr);
  if (save->rs) save->rs->Release(), save->rs = nullptr;
}

// ---- enlarging UI pictures (screen_stretch_set) ----
std::atomic<bool> g_screen_stretching{false};
namespace {
std::mutex g_stretch_mu;
std::vector<uintptr_t> g_stretch_views;  // t69 or t70 views, compared only
float g_stretch_s = 1;
}  // namespace

void screen_stretch_set(const std::vector<uintptr_t>& views, float s) {
  std::lock_guard lk(g_stretch_mu);
  const bool on = !views.empty() && s > 1;
  g_stretch_views = on ? views : std::vector<uintptr_t>{};
  if (g_stretch_views.size() > 4) g_stretch_views.resize(4);
  g_stretch_s = on ? s : 1;
  g_screen_stretching.store(on);
}

bool screen_stretch_begin(ID3D11DeviceContext* ctx, ShaderClass c, ScreenStretchSave* save) {
  if constexpr (title::origins) return false;
  if (c != ShaderClass::UiSprite) return false;
  ID3D11ShaderResourceView* srv[2]{};
  ctx->PSGetShaderResources(69, 2, srv);
  const uintptr_t v69 = reinterpret_cast<uintptr_t>(srv[0]), v70 = reinterpret_cast<uintptr_t>(srv[1]);
  for (auto* r : srv)
    if (r) r->Release();
  float s = 1;
  {
    std::lock_guard lk(g_stretch_mu);
    auto has = [](uintptr_t v) {
      return v && std::find(g_stretch_views.begin(), g_stretch_views.end(), v) != g_stretch_views.end();
    };
    if (!has(v69) && !has(v70)) return false;
    s = g_stretch_s;
  }
  save->n = 16;
  ctx->RSGetViewports(&save->n, save->vp);
  if (!save->n || !(save->vp[0].Width > 0) || !(save->vp[0].Height > 0)) return false;
  D3D11_VIEWPORT vp[16];
  std::copy(save->vp, save->vp + save->n, vp);
  // Scaled about its centre: NDC p lands where p * s did. A viewport may reach past the target.
  for (UINT i = 0; i < save->n; ++i) {
    const float cx = vp[i].TopLeftX + 0.5f * vp[i].Width, cy = vp[i].TopLeftY + 0.5f * vp[i].Height;
    vp[i].Width *= s, vp[i].Height *= s;
    vp[i].TopLeftX = cx - 0.5f * vp[i].Width, vp[i].TopLeftY = cy - 0.5f * vp[i].Height;
  }
  ctx->RSSetViewports(save->n, vp);
  return true;
}

void screen_stretch_end(ID3D11DeviceContext* ctx, ScreenStretchSave* save) { ctx->RSSetViewports(save->n, save->vp); }

void screen_set_photo_sink(ScreenPhotoFn fn) { g_photo_sink.store(fn); }
void screen_set_sprite_sink(ScreenSpriteFn fn) {
  for (auto& f : g_sprite_sinks) {
    ScreenSpriteFn none = nullptr;
    if (f.load() == fn || f.compare_exchange_strong(none, fn)) return;
  }
  ACO_LOG("screen: no room for another sprite sink");
}

// ---- the photo's draw as the game's vertex shader outputs it (stream out) ----
// docs/DIALOGUE.md section 7, "The photo's orientation". Once per picture the photo's next sprite
// draw is issued a second time with a geometry shader that streams out every vertex's position
// (NDC) and Layer0 uv (the VS's TEXCOORD0.xy, where the PS samples t70) and no rasterized stream:
// the game's own draw is untouched, and the second one writes nothing but that buffer.
namespace {
const char kUvGs[] = R"(
struct VIn { float4 pos : SV_Position; float4 uv : TEXCOORD0; };
struct VOut { float4 v : TEXCOORD0; };
[maxvertexcount(3)]
void main(triangle VIn p[3], inout PointStream<VOut> s) {
  [unroll] for (int i = 0; i < 3; ++i) {
    VOut o;
    o.v = float4(p[i].pos.xy / p[i].pos.w, p[i].uv.xy);
    s.Append(o);
  }
}
)";
constexpr UINT kUvTris = 256, kUvBytes = kUvTris * 3 * 16;
struct UvCap {
  // 0 idle, 1 armed, 2 taken by a drawing thread, 3 issued, 4 copied to staging.
  std::atomic<int> state{0};
  std::atomic<ID3D11Texture2D*> want{nullptr};  // compared only: no reference
  std::atomic<ID3D11Texture2D*> mask{nullptr};  // and its t69, when set (compared only)
  ID3D11GeometryShader* gs = nullptr;
  ID3D11Buffer* so = nullptr;
  ID3D11Buffer* stage = nullptr;
  bool failed = false;
  int polls = 0, tries = 0;
} g_uv;
thread_local bool t_uv_take = false;

void uv_fill_nan(ID3D11DeviceContext* imm) {
  static const std::vector<float> nan(kUvBytes / 4, std::numeric_limits<float>::quiet_NaN());
  imm->UpdateSubresource(g_uv.so, 0, nullptr, nan.data(), 0, 0);
}
}  // namespace

void screen_uv_note_photo_draw(ID3D11Texture2D* t) {
  if (g_uv.state.load(std::memory_order_relaxed) != 1 || t != g_uv.want.load(std::memory_order_relaxed)) return;
  int armed = 1;
  if (g_uv.state.compare_exchange_strong(armed, 2)) t_uv_take = true;
}

bool screen_uv_begin(ID3D11DeviceContext* ctx, ScreenUvSave* s) {
  if (!t_uv_take) return false;
  t_uv_take = false;
  D3D11_PRIMITIVE_TOPOLOGY topo{};
  ctx->IAGetPrimitiveTopology(&topo);
  ComPtr<ID3D11HullShader> hs;
  ctx->HSGetShader(&hs, nullptr, nullptr);
  ID3D11Buffer* bound[4]{};
  ctx->SOGetTargets(4, bound);
  bool occupied = false;
  for (auto* b : bound)
    if (b) occupied = true, b->Release();
  ctx->GSGetShader(&s->gs, nullptr, nullptr);
  if (hs || occupied || s->gs ||
      (topo != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST && topo != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP)) {
    if (s->gs) s->gs->Release(), s->gs = nullptr;
    g_uv.state.store(1);  // another draw of the photo may suit
    return false;
  }
  const UINT zero = 0;
  ctx->GSSetShader(g_uv.gs, nullptr, 0);
  ctx->SOSetTargets(1, &g_uv.so, &zero);
  return true;
}

void screen_uv_end(ID3D11DeviceContext* ctx, ScreenUvSave* s) {
  ctx->SOSetTargets(0, nullptr, nullptr);
  ctx->GSSetShader(s->gs, nullptr, 0);
  if (s->gs) s->gs->Release(), s->gs = nullptr;
  int taken = 2;  // unless the photo was let go or armed again meanwhile
  g_uv.state.compare_exchange_strong(taken, 3);
}

bool screen_photo_uv_arm(ID3D11DeviceContext* imm, ID3D11Texture2D* photo, ID3D11Texture2D* mask) {
  if (g_uv.failed || !imm || !photo) return false;
  if (!g_uv.gs) {
    ComPtr<ID3D11Device> dev;
    imm->GetDevice(&dev);
    ComPtr<ID3DBlob> code;
    code.Attach(kernels::compile_code(kUvGs, sizeof(kUvGs) - 1, "aco_photo_uv.hlsl", "gs_5_0"));
    const D3D11_SO_DECLARATION_ENTRY entry{0, "TEXCOORD", 0, 0, 4, 0};
    const UINT stride = 16;
    if (code)
      dev->CreateGeometryShaderWithStreamOutput(code->GetBufferPointer(), code->GetBufferSize(), &entry, 1, &stride, 1,
                                                D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &g_uv.gs);
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = kUvBytes;
    bd.BindFlags = D3D11_BIND_STREAM_OUTPUT;
    dev->CreateBuffer(&bd, nullptr, &g_uv.so);
    bd.BindFlags = 0;
    bd.Usage = D3D11_USAGE_STAGING;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    dev->CreateBuffer(&bd, nullptr, &g_uv.stage);
    if (!g_uv.gs || !g_uv.so || !g_uv.stage) {
      ACO_LOG("screen: the photo's uv capture could not be set up");
      g_uv.failed = true;
      return false;
    }
  }
  g_uv.state.store(0);
  uv_fill_nan(imm);
  g_uv.polls = 0, g_uv.tries = 0;
  g_uv.want.store(photo);
  g_uv.mask.store(mask);
  g_uv.state.store(1);
  return true;
}

// The armed picture's draw, for the capture. Lab: armed for a size, not a texture (`screen uv`);
// the texture is taken at its n-th draw, with the draw's viewport and render target.
// Any other armed picture is matched by its texture (screen_uv_note_photo_draw).
static bool screen_uv_armed() { return g_uv.state.load(std::memory_order_relaxed) == 1; }
static void uv_note_sprite(ID3D11DeviceContext* ctx, const D3D11_TEXTURE2D_DESC& t70) {
  if (g_uv.state.load() != 1) return;
  const bool lab = g_uv.want.load() == kUvLabAny;
  const uint32_t sz = g_uv_lab_size.load(std::memory_order_relaxed);
  if (lab && (!sz || t70.Width != (sz >> 16) || t70.Height != (sz & 0xffff))) return;
  ComPtr<ID3D11ShaderResourceView> srv;
  ctx->PSGetShaderResources(70, 1, &srv);
  ComPtr<ID3D11Resource> r;
  ComPtr<ID3D11Texture2D> t;
  if (srv) srv->GetResource(&r);
  if (!r || FAILED(r.As(&t))) return;
  if (ID3D11Texture2D* const m = g_uv.mask.load(); !lab && m) {
    ComPtr<ID3D11ShaderResourceView> s69;
    ctx->PSGetShaderResources(69, 1, &s69);
    ComPtr<ID3D11Resource> r69;
    if (s69) s69->GetResource(&r69);
    ComPtr<ID3D11Texture2D> t69;
    if (!r69 || FAILED(r69.As(&t69)) || t69.Get() != m) return;
  }
  if (lab) {
    if (g_uv_lab_seen.fetch_add(1) != g_uv_lab_nth.load()) return;
    ID3D11Texture2D* any = kUvLabAny;
    if (!g_uv.want.compare_exchange_strong(any, t.Get())) return;
    UINT n = 1;
    D3D11_VIEWPORT vp{};
    ctx->RSGetViewports(&n, &vp);
    g_uv_lab_vp[0] = vp.TopLeftX, g_uv_lab_vp[1] = vp.TopLeftY, g_uv_lab_vp[2] = vp.Width, g_uv_lab_vp[3] = vp.Height;
    ComPtr<ID3D11RenderTargetView> rtv;
    ctx->OMGetRenderTargets(1, &rtv, nullptr);
    ComPtr<ID3D11Resource> rr;
    ComPtr<ID3D11Texture2D> rt;
    if (rtv) rtv->GetResource(&rr);
    if (rr && SUCCEEDED(rr.As(&rt))) {
      D3D11_TEXTURE2D_DESC d;
      rt->GetDesc(&d);
      g_uv_lab_rt[0] = d.Width, g_uv_lab_rt[1] = d.Height;
    }
  }
  screen_uv_note_photo_draw(t.Get());
}

void screen_photo_uv_cancel() {
  g_uv.state.store(0);
  g_uv.want.store(nullptr);
}

int screen_photo_uv_poll(ID3D11DeviceContext* imm, ScreenPhotoUv* out) {
  *out = {};
  const int st = g_uv.state.load();
  if (st == 0) return -1;
  ++g_uv.polls;
  if (st == 1 || st == 2) {
    if (g_uv.polls < 300) return 0;
    ACO_LOG("screen: the photo was not drawn within 300 frames; its uv is unknown");
    screen_photo_uv_cancel();
    return -1;
  }
  if (st == 3) {
    // Two Presents, for a deferred context's command list to have run.
    if (g_uv.polls < 3) return 0;
    imm->CopyResource(g_uv.stage, g_uv.so);
    g_uv.state.store(4);
    return 0;
  }
  D3D11_MAPPED_SUBRESOURCE m{};
  const HRESULT hr = imm->Map(g_uv.stage, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
  if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return 0;
  if (FAILED(hr)) {
    screen_photo_uv_cancel();
    return -1;
  }
  std::vector<float> f(kUvBytes / 4);
  memcpy(f.data(), m.pData, kUvBytes);
  imm->Unmap(g_uv.stage, 0);
  // Each triangle's uv as an affine function of the screen (x right, y down, both in NDC units):
  // the largest one's derivatives say how the game reads the picture.
  ScreenPhotoUv& r = *out;
  r.u0 = r.v0 = r.x0 = r.y0 = 1e9f;
  r.u1 = r.v1 = r.x1 = r.y1 = -1e9f;
  float best = 0, J[4]{};
  bool agree = true;
  int signs = -1;
  for (UINT t = 0; t < kUvTris; ++t) {
    const float* p = f.data() + t * 12;
    bool fin = true;
    for (int i = 0; i < 12; ++i) fin = fin && std::isfinite(p[i]);
    if (!fin) break;
    ++r.tris;
    float x[3], y[3], u[3], v[3];
    for (int i = 0; i < 3; ++i) {
      x[i] = p[4 * i], y[i] = -p[4 * i + 1], u[i] = p[4 * i + 2], v[i] = p[4 * i + 3];
      r.x0 = std::min(r.x0, x[i]), r.x1 = std::max(r.x1, x[i]), r.y0 = std::min(r.y0, y[i]), r.y1 = std::max(r.y1, y[i]);
      r.u0 = std::min(r.u0, u[i]), r.u1 = std::max(r.u1, u[i]), r.v0 = std::min(r.v0, v[i]), r.v1 = std::max(r.v1, v[i]);
    }
    const float ax = x[1] - x[0], ay = y[1] - y[0], bx = x[2] - x[0], by = y[2] - y[0];
    const float det = ax * by - bx * ay;
    if (std::fabs(det) < 1e-7f) continue;
    const float du1 = u[1] - u[0], du2 = u[2] - u[0], dv1 = v[1] - v[0], dv2 = v[2] - v[0];
    const float j[4] = {(du1 * by - du2 * ay) / det, (ax * du2 - bx * du1) / det,   // du/dx, du/dy
                        (dv1 * by - dv2 * ay) / det, (ax * dv2 - bx * dv1) / det};  // dv/dx, dv/dy
    const int sg = (j[0] < 0) | ((j[3] < 0) << 1);
    if (signs >= 0 && sg != signs) agree = false;
    signs = sg;
    if (std::fabs(det) > best) best = std::fabs(det), memcpy(J, j, sizeof(J));
  }
  if (r.tris == 0) {
    // Nothing reached the buffer: the draw went elsewhere. Try the next one a few times.
    if (++g_uv.tries < 5) {
      uv_fill_nan(imm);
      g_uv.polls = 0;
      g_uv.state.store(1);
      return 0;
    }
    ACO_LOG("screen: the photo's draw streamed nothing out; its uv is unknown");
    screen_photo_uv_cancel();
    return -1;
  }
  memcpy(r.j, J, sizeof(J));
  // Only a scale per axis (no turn): then each axis's sign says whether the game mirrors it.
  r.plain = best > 0 && agree && std::fabs(J[1]) < 0.01f * std::fabs(J[0]) && std::fabs(J[2]) < 0.01f * std::fabs(J[3]);
  r.flip_u = r.plain && J[0] < 0, r.flip_v = r.plain && J[3] < 0;
  if (!g_uv.mask.load())  // a masked read (Aegis's startup screen, every second) logs its own result
    ACO_LOG("screen: photo drawn as %d%s triangles over x %.3f..%.3f y %.3f..%.3f (NDC, y down), uv %.4f..%.4f x "
            "%.4f..%.4f; du/dx %.4g du/dy %.4g dv/dx %.4g dv/dy %.4g%s -> %s",
            r.tris, r.tris == int(kUvTris) ? " (or more)" : "", r.x0, r.x1, r.y0, r.y1, r.u0, r.u1, r.v0, r.v1, J[0], J[1], J[2], J[3],
            agree ? "" : " (triangles disagree)",
            !r.plain ? "unusable" : r.flip_v ? (r.flip_u ? "mirrored both ways" : "bottom row at the top")
                                             : (r.flip_u ? "mirrored left to right" : "as stored"));
  g_uv.state.store(0);
  g_uv.want.store(nullptr);
  return r.plain ? 1 : -1;
}

void screen_set_context_filter(ScreenContextFilter fn) {
  for (auto& f : g_filters) {
    ScreenContextFilter none = nullptr;
    if (f.load() == fn || f.compare_exchange_strong(none, fn)) return;
  }
  ACO_LOG("screen: no room for another context filter");
}

namespace {
// Meditation (held M): the camera turns to the sky while time runs on, then back to the player
// (7-8 s from the press). That shot draws no UI and no compass, and its scene draws depend on the view, so
// nothing in the draws tells it from a conversation's shot (touch-dt r30). Aegis knows when it
// held M for the phone, so after `dt.meditate` a `dialog` reading within kMeditateArmMs is
// meditation, and stays so until another screen shows. The pause menu (Esc pauses meditation,
// which resumes after it) keeps it.
constexpr ULONGLONG kMeditateArmMs = 4000;
std::atomic<ULONGLONG> g_meditate_armed{0};
bool g_meditating = false;
}  // namespace

void screen_expect_meditation() { g_meditate_armed.store(GetTickCount64()); }

void screen_on_present() {
  if constexpr (title::origins) return;
  g_screen_census.store(g_census_want.exchange(false));  // one frame, from the Present after the ask
  {
    // A run (screen_skip_run) still open a whole frame after it opened never met the UI composite:
    // end it (a deferred context may record across a Present, so not at the first).
    std::lock_guard lk(g_skip_mu);
    for (SkipSet& s : g_skip_sets)
      if (s.run && s.open_on) {
        if (s.open_at_present) s.open_on = nullptr, s.open_at_present = false;
        else s.open_at_present = true;
      }
  }
  static unsigned frames = 0;
  // Check the channel twice a second; detection runs only while someone can use it.
  if (frames++ % 30 == 0) g_on.store(quiver_sdk_connected() || lab_active());
  if (!g_on.load()) return;
  const unsigned now = g_bits.exchange(0);
  // Deferred contexts record a frame's draws on either side of its Present: look at two.
  const unsigned b = now | g_prev;
  g_prev = now;
  std::string want = decide(b);
  // Photo mode's Preview (middle click) hides all its UI and leaves the world alone, which reads
  // as `dialog`, as do the frames while its UI fades back in (touch-dt r15). The game is paused
  // in photo mode, so no conversation can start: from photo mode, `dialog` is still photo mode.
  // Esc or another middle click brings the UI back, and leaving shows the HUD (explore). Taking a
  // photo shows a "Saving" spinner without photo mode's UI for about 3 s, also `dialog` (r16).
  // Ikaros's return to the player is a ~2 s shot without the HUD (r16): stay ikaros, whose taps
  // do nothing, rather than dialog's, which click. Both end at the HUD's compass.
  if (want == "dialog" && (g_ctx.rfind("photo", 0) == 0 || g_ctx == "ikaros")) want = g_ctx;
  // Meditation (screen_expect_meditation): not `dialog`, whose taps click and whose portrait slice
  // would resize the game for a few seconds of sky. Not `explore` either, so walk_to refuses.
  if (const ULONGLONG armed = g_meditate_armed.load()) {
    if (GetTickCount64() - armed > kMeditateArmMs) g_meditate_armed.store(0);
    else if (want == "dialog") g_meditating = true, g_meditate_armed.store(0);
  }
  if (g_meditating) {
    if (want == "dialog") want = "meditate";
    else if (want != "menu") g_meditating = false;
  }
  for (const auto& slot : g_filters)
    if (const ScreenContextFilter f = slot.load()) want = f(want);
  if (want != g_candidate) {
    g_candidate = want;
    g_stable = 0;
  }
  {
    std::lock_guard lk(g_ctx_mu);
    g_last_bits = b;
  }
  // Three Presents in a row (100 ms at 30 fps) before switching.
  if (++g_stable < 3 || want == g_ctx) return;
  g_ctx = want;
  {
    std::lock_guard lk(g_ctx_mu);
    g_reported = want;
  }
  ACO_LOG("screen: %s (signals %s)", want.c_str(), bits_json(b).c_str());
  quiver_touch_context(want.c_str());
  lab_state(want.rfind("explore", 0) == 0 ? "in-world" : "menu", {"context=" + want});
}

}  // namespace aco

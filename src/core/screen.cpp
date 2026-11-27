#include "core/screen.h"

#include <wrl/client.h>
#include <d3d11_1.h>
#include <cstring>
#include <algorithm>
#include <vector>

#include <atomic>
#include <cmath>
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

#include <filesystem>
#include <fstream>
#include <sstream>

namespace aco {
std::atomic<bool> g_screen_census{false};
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
constexpr int kMaxFilters = 4;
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
};
std::vector<SkipSet> g_skip_sets;
bool g_skip_by_ps = false;  // some set names pixel shaders (under g_skip_mu)
bool g_skip_runs = false;   // some set is a run (under g_skip_mu)
bool g_skip_by_view = false;  // the lab or some set names views or shaders (under g_skip_mu)
void skip_update() {
  bool on;
  {
    std::lock_guard lk(g_skip_mu);
    on = !g_skip_lab.empty();
    g_skip_by_ps = false, g_skip_runs = false, g_skip_by_view = !g_skip_lab.empty();
    for (const SkipSet& s : g_skip_sets) {
      on = on || !s.views.empty() || !s.ps.empty() || s.run;
      g_skip_by_ps = g_skip_by_ps || !s.ps.empty();
      g_skip_runs = g_skip_runs || s.run;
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
        else
          snprintf(b, sizeof(b), "%s{\"owner\":\"%s\",\"views\":%zu,\"ps\":%zu,\"hits\":%u}",
                   sets.size() > 1 ? "," : "", s.owner.c_str(), s.views.size(), s.ps.size(), s.hits);
        sets += b;
      }
      return "{\"skipping\":" + std::to_string(g_skip_lab.size()) + ",\"sets\":" + sets + "]}";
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
    if (g_order.size() < 4000) {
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
        // The material's constants (MaterialParams, b3), with the range bound.
        ComPtr<ID3D11Buffer> mat;
        UINT first = 0, num = 0;
        ComPtr<ID3D11DeviceContext1> c1;
        if (SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&c1)))) c1->PSGetConstantBuffers1(3, 1, &mat, &first, &num);
        else ctx->PSGetConstantBuffers(3, 1, &mat);
        if (r && SUCCEEDED(r.As(&t))) fn(t.Get(), mat.Get(), first * 16);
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

bool screen_skip_draw(ID3D11DeviceContext* ctx, ShaderClass c) {
  if constexpr (title::origins) return false;
  bool runs, by_view;
  {
    std::lock_guard lk(g_skip_mu);
    runs = g_skip_runs, by_view = g_skip_by_view;
  }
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

void screen_set_photo_sink(ScreenPhotoFn fn) { g_photo_sink.store(fn); }
void screen_set_sprite_sink(ScreenSpriteFn fn) {
  for (auto& f : g_sprite_sinks) {
    ScreenSpriteFn none = nullptr;
    if (f.load() == fn || f.compare_exchange_strong(none, fn)) return;
  }
  ACO_LOG("screen: no room for another sprite sink");
}

// The sprite pair's MaterialParams (VS 76b57ce1598793e5's reflection, docs/DIALOGUE.md section 7):
// the Layer0 texture (t70) is sampled at UVLayer0 * (uv - c, 1) + c, uv the quad's own, c the
// rotation centre. Rows of the 3x3 at 256 and 272; Layer0localuvorScreen at 16 and Layer0UVisMeter
// at 64 (both 0: the quad's uv, not the screen's or a gauge's).
constexpr UINT kMatBytes = 288, kMatLocalOrScreen = 16 / 4, kMatMeter = 64 / 4, kMatRow0 = 256 / 4, kMatRow1 = 272 / 4;

ID3D11Buffer* screen_sprite_uv_begin(ID3D11DeviceContext* imm, ID3D11Buffer* material, UINT first_byte) {
  if (!imm || !material) return nullptr;
  D3D11_BUFFER_DESC md;
  material->GetDesc(&md);
  if (first_byte + kMatBytes > md.ByteWidth) return nullptr;
  ComPtr<ID3D11Device> dev;
  imm->GetDevice(&dev);
  D3D11_BUFFER_DESC d{};
  d.ByteWidth = kMatBytes;
  d.Usage = D3D11_USAGE_STAGING;
  d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ID3D11Buffer* st = nullptr;
  if (FAILED(dev->CreateBuffer(&d, nullptr, &st))) return nullptr;
  const D3D11_BOX box{first_byte, 0, 0, first_byte + kMatBytes, 1, 1};
  imm->CopySubresourceRegion(st, 0, 0, 0, 0, material, 0, &box);
  return st;
}

int screen_sprite_uv_poll(ID3D11DeviceContext* imm, ID3D11Buffer*& staging, bool* flip_u, bool* flip_v) {
  *flip_u = *flip_v = false;
  if (!staging) return -1;
  D3D11_MAPPED_SUBRESOURCE m{};
  const HRESULT hr = imm->Map(staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
  if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return 0;
  int res = -1;
  if (SUCCEEDED(hr)) {
    float f[kMatBytes / 4];
    memcpy(f, m.pData, sizeof(f));
    imm->Unmap(staging, 0);
    const float a = f[kMatRow0], b = f[kMatRow0 + 1], c = f[kMatRow1], d = f[kMatRow1 + 1];
    bool finite = true;
    for (float x : {a, b, c, d}) finite = finite && std::isfinite(x);
    // Only a scale (and offset) per axis: no rotation, and the quad's own uv.
    const bool plain = finite && f[kMatLocalOrScreen] == 0 && f[kMatMeter] == 0 && std::fabs(a) > 1e-4f &&
                       std::fabs(d) > 1e-4f && std::fabs(b) < 1e-3f * std::fabs(a) &&
                       std::fabs(c) < 1e-3f * std::fabs(d);
    if (plain) {
      *flip_u = a < 0, *flip_v = d < 0;
      res = 1;
    }
    ACO_LOG("screen: sprite uv u=(%g %g %g) v=(%g %g %g) local/screen %g meter %g -> %s", a, b, f[kMatRow0 + 2], c, d,
            f[kMatRow1 + 2], f[kMatLocalOrScreen], f[kMatMeter],
            !plain ? "unusable" : *flip_v ? (*flip_u ? "flipped both ways" : "flipped vertically")
                                          : (*flip_u ? "flipped horizontally" : "as stored"));
  }
  staging->Release();
  staging = nullptr;
  return res;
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

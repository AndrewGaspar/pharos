#include "ui/canvas.h"

#ifndef UI_HOST
#include <windows.h>
#include <d3d11_1.h>
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>

#ifdef UI_HOST
// tools/ui-preview: the same text and shapes rendered on the CPU, fonts read from $UI_FONTS.
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#define ACO_LOG(...) (fprintf(stderr, __VA_ARGS__), fputc('\n', stderr))
#else
#include "core/ctxgate.h"
#include "core/log.h"
#include "dlss/kernels.h"
#endif
#include "ui/fonts.h"

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "ui/stb_truetype.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#ifndef UI_HOST
extern "C" IMAGE_DOS_HEADER __ImageBase;
#endif

namespace aco::ui {
namespace {

// ---- fonts --------------------------------------------------------------------------------------
struct FontFile {
  stbtt_fontinfo info{};
  bool ok = false;
  float ascent = 0, descent = 0, gap = 0;  // font units
  float units_per_em = 1000;
};
FontFile g_fonts[3];  // body, bold, fallback
std::once_flag g_fonts_once;
bool g_fonts_ok = false;

bool load_font(FontFile& f, int id) {
#ifdef UI_HOST
  static std::vector<unsigned char> files[3];
  const char* names[3] = {"BarlowSemiCondensed-Medium.ttf", "BarlowSemiCondensed-SemiBold.ttf",
                          "NotoSans-SemiCondensedMedium.ttf"};
  const int k = id - IDR_UI_FONT_BODY;
  const char* dir = getenv("UI_FONTS");
  std::ifstream in(std::string(dir ? dir : "src/ui/fonts") + "/" + names[k], std::ios::binary);
  files[k].assign(std::istreambuf_iterator<char>(in), {});
  const unsigned char* data = files[k].data();
  if (files[k].size() < 1024) return false;
#else
  HMODULE self = reinterpret_cast<HMODULE>(&__ImageBase);
  HRSRC r = FindResourceW(self, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(10) /* RT_RCDATA */);
  if (!r) return false;
  HGLOBAL h = LoadResource(self, r);
  const auto* data = h ? static_cast<const unsigned char*>(LockResource(h)) : nullptr;
  if (!data || SizeofResource(self, r) < 1024) return false;
#endif
  if (!stbtt_InitFont(&f.info, data, stbtt_GetFontOffsetForIndex(data, 0))) return false;
  int a, d, g;
  stbtt_GetFontVMetrics(&f.info, &a, &d, &g);
  f.ascent = float(a), f.descent = float(d), f.gap = float(g);
  // ScaleForMappingEmToPixels(1) = 1 / unitsPerEm.
  f.units_per_em = 1.0f / stbtt_ScaleForMappingEmToPixels(&f.info, 1.0f);
  f.ok = true;
  return true;
}

void init_fonts() {
  std::call_once(g_fonts_once, [] {
    const bool a = load_font(g_fonts[0], IDR_UI_FONT_BODY);
    const bool b = load_font(g_fonts[1], IDR_UI_FONT_BOLD);
    const bool c = load_font(g_fonts[2], IDR_UI_FONT_FALLBACK);
    g_fonts_ok = a && b;
    ACO_LOG("ui: fonts %s (Barlow Semi Condensed %s/%s, Noto Sans fallback %s)", g_fonts_ok ? "ready" : "missing",
            a ? "ok" : "-", b ? "ok" : "-", c ? "ok" : "-");
  });
}

// The font and glyph that draw `cp` in `face`: Barlow, else Noto. glyph 0 = none.
struct Pick {
  uint8_t font;
  int glyph;
};
std::mutex g_pick_mu;
std::unordered_map<uint64_t, Pick> g_picks;
Pick pick(char32_t cp, Face face) {
  init_fonts();
  const uint64_t key = (uint64_t(face) << 32) | cp;
  std::lock_guard lk(g_pick_mu);
  auto it = g_picks.find(key);
  if (it != g_picks.end()) return it->second;
  Pick p{uint8_t(face), 0};
  if (g_fonts[size_t(face)].ok) p.glyph = stbtt_FindGlyphIndex(&g_fonts[size_t(face)].info, int(cp));
  if (!p.glyph && g_fonts[2].ok) {
    const int g = stbtt_FindGlyphIndex(&g_fonts[2].info, int(cp));
    if (g) p = {2, g};
  }
  g_picks.emplace(key, p);
  return p;
}
float scale_for(uint8_t font, float px) { return px / g_fonts[font].units_per_em; }

float advance(char32_t cp, Face face, float px) {
  const Pick p = pick(cp, face);
  if (!g_fonts[p.font].ok) return 0;
  int adv, lsb;
  stbtt_GetGlyphHMetrics(&g_fonts[p.font].info, p.glyph, &adv, &lsb);
  return float(adv) * scale_for(p.font, px);
}
std::mutex g_kern_mu;
std::unordered_map<uint64_t, int16_t> g_kerns;  // font units
float kern(char32_t a, char32_t b, Face face, float px) {
  if (!a || a == ' ' || b == ' ') return 0;
  const Pick pa = pick(a, face), pb = pick(b, face);
  if (pa.font != pb.font || !pa.glyph || !pb.glyph) return 0;
  const uint64_t key = (uint64_t(pa.font) << 56) | (uint64_t(uint32_t(pa.glyph)) << 28) | uint32_t(pb.glyph);
  int16_t k;
  {
    std::lock_guard lk(g_kern_mu);
    auto it = g_kerns.find(key);
    if (it != g_kerns.end()) {
      k = it->second;
    } else {
      k = int16_t(stbtt_GetGlyphKernAdvance(&g_fonts[pa.font].info, pa.glyph, pb.glyph));
      g_kerns.emplace(key, k);
    }
  }
  return float(k) * scale_for(pa.font, px);
}

bool is_space(char32_t c) { return c == ' ' || c == 0xa0 || c == '\t'; }
bool is_control(char32_t c) { return c < 0x20 || (c >= 0x7f && c < 0xa0) || c == 0x200b || c == 0xfeff; }

}  // namespace

// ---- text -------------------------------------------------------------------------------------
std::u32string utf32(const std::string& s) {
  std::u32string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    char32_t cp;
    int n;
    if (c < 0x80) cp = c, n = 1;
    else if ((c >> 5) == 6) cp = c & 0x1f, n = 2;
    else if ((c >> 4) == 14) cp = c & 0x0f, n = 3;
    else if ((c >> 3) == 30) cp = c & 0x07, n = 4;
    else {
      ++i;
      continue;
    }
    if (i + size_t(n) > s.size()) break;
    for (int k = 1; k < n; ++k) cp = (cp << 6) | (static_cast<unsigned char>(s[i + size_t(k)]) & 0x3f);
    out.push_back(cp);
    i += size_t(n);
  }
  return out;
}

std::u32string decode_ui_text(const std::string& utf8) {
  const std::u32string in = utf32(utf8);
  std::u32string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    const char32_t c = in[i];
    if (c == '<') {
      // A tag: '<' then a letter or '/', up to the next '>' on the same line.
      const size_t e = in.find(U'>', i);
      const bool tag = e != std::u32string::npos && i + 1 < in.size() &&
                       (in[i + 1] == '/' || ((in[i + 1] | 0x20) >= 'a' && (in[i + 1] | 0x20) <= 'z')) &&
                       in.find(U'\n', i) > e;
      if (tag) {
        // <br> is a line break.
        std::u32string name = in.substr(i + 1, std::min<size_t>(e - i - 1, 3));
        for (auto& ch : name) ch = ch | 0x20;
        if (name == U"br" || name == U"br/" || name == U"br ") out.push_back('\n');
        i = e;
        continue;
      }
    }
    if (c == '&') {
      static const struct {
        const char32_t* name;
        char32_t cp;
      } kEnt[] = {{U"&lt;", '<'}, {U"&gt;", '>'}, {U"&amp;", '&'}, {U"&quot;", '"'}, {U"&apos;", '\''}, {U"&nbsp;", 0xa0}};
      bool done = false;
      for (const auto& e : kEnt) {
        const size_t n = std::char_traits<char32_t>::length(e.name);
        if (in.compare(i, n, e.name) == 0) {
          out.push_back(e.cp);
          i += n - 1;
          done = true;
          break;
        }
      }
      if (done) continue;
    }
    if (c == '\r') continue;
    if (c == '\t') {
      out.push_back(' ');
      continue;
    }
    out.push_back(c);
  }
  // Collapse runs of spaces and trim.
  std::u32string t;
  for (char32_t c : out) {
    if (c == ' ' && (t.empty() || t.back() == ' ' || t.back() == '\n')) continue;
    if (c == '\n' && !t.empty() && t.back() == ' ') t.pop_back();
    t.push_back(c);
  }
  while (!t.empty() && (t.back() == ' ' || t.back() == '\n')) t.pop_back();
  return t;
}

bool fonts_ready() {
  init_fonts();
  return g_fonts_ok;
}

bool fonts_cover(const std::u32string& s) {
  if (!fonts_ready()) return false;
  for (char32_t c : s) {
    if (is_space(c) || is_control(c) || c == '\n') continue;
    if (!pick(c, Face::Body).glyph) return false;
  }
  return true;
}

float text_width(const std::u32string& s, size_t begin, size_t end, const TextStyle& st) {
  float w = 0;
  char32_t prev = 0;
  for (size_t i = begin; i < end && i < s.size(); ++i) {
    w += advance(s[i], st.face, st.px) + kern(prev, s[i], st.face, st.px) + st.tracking;
    prev = s[i];
  }
  return end > begin ? w - st.tracking : 0;
}

TextLayout layout_text(const std::u32string& s, const TextStyle& st, float max_w, int max_lines) {
  TextLayout t;
  t.text = s;
  init_fonts();
  const FontFile& f = g_fonts[size_t(st.face)].ok ? g_fonts[size_t(st.face)] : g_fonts[0];
  const float sc = st.px / f.units_per_em;
  t.pitch = std::round(st.px * st.line_height);
  // Centre the font's ascent/descent box in the pitch.
  const float asc = f.ascent * sc, desc = -f.descent * sc;
  t.ascent = std::round((t.pitch - (asc + desc)) * 0.5f + asc);
  const size_t n = s.size();
  size_t start = 0;
  while (start < n) {
    while (start < n && is_space(s[start])) ++start;
    if (start >= n) break;
    float w = 0;
    char32_t prev = 0;
    size_t i = start, end = n, next = n, brk = std::u32string::npos, brk_next = 0;
    for (; i < n; ++i) {
      const char32_t c = s[i];
      if (c == '\n') {
        end = i, next = i + 1;
        break;
      }
      const float adv = advance(c, st.face, st.px) + kern(prev, c, st.face, st.px) + (i > start ? st.tracking : 0);
      if (w + adv > max_w && i > start && !is_space(c)) {
        if (brk != std::u32string::npos) end = brk, next = brk_next;
        else end = i, next = i;
        break;
      }
      w += adv;
      prev = c;
      if (is_space(c)) brk = i, brk_next = i + 1;
      else if ((c == '-' || c == '/' || c == 0x2013 || c == 0x2014) && i + 1 < n && !is_space(s[i + 1]))
        brk = i + 1, brk_next = i + 1;
    }
    if (i >= n) end = n, next = n;
    size_t e = end;
    while (e > start && is_space(s[e - 1])) --e;
    t.lines.push_back({start, e, text_width(s, start, e, st)});
    start = next;
    if (max_lines > 0 && int(t.lines.size()) == max_lines && start < n) {
      // Anything left: end the last line with an ellipsis that fits.
      size_t rest = start;
      while (rest < n && (is_space(s[rest]) || s[rest] == '\n')) ++rest;
      if (rest < n) {
        TextLayout::Line& L = t.lines.back();
        const char32_t ell = pick(0x2026, st.face).glyph ? char32_t(0x2026) : char32_t('.');
        const float ew = advance(ell, st.face, st.px) * (ell == '.' ? 3 : 1);
        size_t le = L.end;
        while (le > L.begin && text_width(s, L.begin, le, st) + ew > max_w) --le;
        while (le > L.begin && is_space(s[le - 1])) --le;
        std::u32string cut = t.text.substr(0, le);
        cut += ell;
        if (ell == '.') cut += U"..";
        t.text = cut;
        L.end = t.text.size();
        L.width = text_width(t.text, L.begin, L.end, st);
        t.truncated = true;
      }
      break;
    }
  }
  for (const auto& L : t.lines) t.width = std::max(t.width, L.width);
  t.height = t.pitch * float(t.lines.size());
  return t;
}

// ---- draw list ----------------------------------------------------------------------------------
void DrawList::clear() {
  quads_.clear();
  glyphs_.clear();
  spans_.clear();
}

void DrawList::push_quad(Quad q) {
  // Clipped: the bounds shrink to the clip (nothing outside is drawn), and the shader discards
  // outside it too (glyphs and anti-aliased edges).
  q.bounds[0] = std::max(q.bounds[0], std::floor(clip_[0]));
  q.bounds[1] = std::max(q.bounds[1], std::floor(clip_[1]));
  q.bounds[2] = std::min(q.bounds[2], std::ceil(clip_[2]));
  q.bounds[3] = std::min(q.bounds[3], std::ceil(clip_[3]));
  if (q.bounds[2] <= q.bounds[0] || q.bounds[3] <= q.bounds[1]) return;
  memcpy(q.clip, clip_, sizeof(clip_));
  if (spans_.empty() || spans_.back().glyphs) spans_.push_back({false, quads_.size(), quads_.size()});
  quads_.push_back(q);
  spans_.back().end = quads_.size();
}

void DrawList::set_clip(Rect r) {
  clip_[0] = r.x, clip_[1] = r.y, clip_[2] = r.right(), clip_[3] = r.bottom();
}
void DrawList::clear_clip() {
  clip_[0] = clip_[1] = -1e9f;
  clip_[2] = clip_[3] = 1e9f;
}

namespace {
void set4(float* d, float a, float b, float c, float e) { d[0] = a, d[1] = b, d[2] = c, d[3] = e; }
void set4(float* d, Color c) { d[0] = c.r, d[1] = c.g, d[2] = c.b, d[3] = c.a; }
}  // namespace

void DrawList::panel(Rect r, float radius, Color top, Color bottom, float border_w, Color border, float soft) {
  Quad q{};
  const float m = std::max(1.0f, soft) + 1;
  set4(q.bounds, std::floor(r.x - m), std::floor(r.y - m), std::ceil(r.right() + m), std::ceil(r.bottom() + m));
  set4(q.shape, r.x, r.y, r.right(), r.bottom());
  set4(q.c0, top);
  set4(q.c1, bottom);
  set4(q.border, border);
  set4(q.p, radius, border_w, soft, 1);
  push_quad(q);
}

void DrawList::diamond(float cx, float cy, float r, Color c, float soft) {
  Quad q{};
  const float m = r + std::max(1.0f, soft) + 1;
  set4(q.bounds, std::floor(cx - m), std::floor(cy - m), std::ceil(cx + m), std::ceil(cy + m));
  set4(q.shape, cx, cy, r, 0);
  set4(q.c0, c);
  set4(q.c1, c);
  set4(q.p, 0, 0, soft, 2);
  push_quad(q);
}

void DrawList::segment(float x0, float y0, float x1, float y1, float half_w, Color c, float soft) {
  Quad q{};
  const float m = half_w + std::max(1.0f, soft) + 1;
  set4(q.bounds, std::floor(std::min(x0, x1) - m), std::floor(std::min(y0, y1) - m), std::ceil(std::max(x0, x1) + m),
       std::ceil(std::max(y0, y1) + m));
  set4(q.shape, x0, y0, x1, y1);
  set4(q.c0, c);
  set4(q.c1, c);
  set4(q.p, half_w, 0, soft, 3);
  push_quad(q);
}

void DrawList::triangle(float x0, float y0, float x1, float y1, float x2, float y2, Color c) {
  Quad q{};
  set4(q.bounds, std::floor(std::min({x0, x1, x2}) - 2), std::floor(std::min({y0, y1, y2}) - 2),
       std::ceil(std::max({x0, x1, x2}) + 2), std::ceil(std::max({y0, y1, y2}) + 2));
  set4(q.shape, x0, y0, x1, y1);
  set4(q.uv, x2, y2, 0, 0);
  set4(q.c0, c);
  set4(q.c1, c);
  set4(q.p, 0, 0, 0, 4);
  push_quad(q);
}

void DrawList::image(Rect r, float u0, float v0, float u1, float v1, float radius, Color tint, float fade_l,
                     float fade_r, float fade_t, float fade_b) {
  Quad q{};
  set4(q.bounds, std::floor(r.x), std::floor(r.y), std::ceil(r.right()), std::ceil(r.bottom()));
  set4(q.shape, r.x, r.y, r.right(), r.bottom());
  set4(q.uv, u0, v0, u1, v1);
  set4(q.c0, tint);
  set4(q.c1, tint);
  set4(q.p, radius, 0, 0, 5);
  set4(q.fade, fade_l, fade_r, fade_t, fade_b);
  push_quad(q);
}

void DrawList::band(Rect r, Color c, float fade_l, float fade_r, float fade_v) {
  Quad q{};
  set4(q.bounds, std::floor(r.x), std::floor(r.y), std::ceil(r.right()), std::ceil(r.bottom()));
  set4(q.shape, r.x, r.y, r.right(), r.bottom());
  set4(q.c0, c);
  set4(q.c1, c);
  set4(q.p, 0, 0, 0, 1);
  set4(q.fade, fade_l, fade_r, fade_v, fade_v);
  push_quad(q);
}

void DrawList::text(const TextLayout& t, const TextStyle& st, float x, float y, float w, Align align, Color c) {
  if (spans_.empty() || !spans_.back().glyphs) spans_.push_back({true, glyphs_.size(), glyphs_.size()});
  const uint16_t px4 = uint16_t(std::clamp(std::lround(st.px * 4), 4L, 4000L));
  const float px = px4 / 4.0f;
  for (size_t li = 0; li < t.lines.size(); ++li) {
    const auto& L = t.lines[li];
    float pen = x;
    if (align == Align::Center) pen = x + (w - L.width) * 0.5f;
    else if (align == Align::Right) pen = x + w - L.width;
    const float base = std::round(y + t.ascent + float(li) * t.pitch);
    if (base - t.ascent - st.px > clip_[3] || base + st.px < clip_[1]) continue;  // the line is clipped away
    char32_t prev = 0;
    for (size_t i = L.begin; i < L.end; ++i) {
      const char32_t cp = t.text[i];
      pen += kern(prev, cp, st.face, px);
      if (!is_space(cp) && !is_control(cp))
        glyphs_.push_back({cp, st.face, px4, pen, base, c, {clip_[0], clip_[1], clip_[2], clip_[3]}});
      pen += advance(cp, st.face, px) + st.tracking;
      prev = cp;
    }
  }
  spans_.back().end = glyphs_.size();
}

void DrawList::text_shadowed(const TextLayout& t, const TextStyle& st, float x, float y, float w, Align align, Color c,
                             Color shadow, float dx, float dy) {
  text(t, st, x + dx, y + dy, w, align, shadow);
  text(t, st, x, y, w, align, c);
}

#ifdef UI_HOST
// ---- CPU preview: the pixel shader below, per pixel, over an RGBA8 image ----
namespace {
float sstep(float a, float b, float x) {
  const float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
  return t * t * (3 - 2 * t);
}
void over(uint8_t* px, const float c[4]) {  // premultiplied c over px
  for (int i = 0; i < 3; ++i) px[i] = uint8_t(std::clamp(c[i] * 255.0f + px[i] * (1 - c[3]) + 0.5f, 0.0f, 255.0f));
}

// Bilinear, clamped; outside 0..1 transparent. Display values, straight alpha.
void sample(const uint8_t* img, int iw, int ih, float u, float v, float out[4]) {
  if (!img || u < 0 || v < 0 || u > 1 || v > 1) {
    out[0] = out[1] = out[2] = out[3] = 0;
    return;
  }
  const float x = std::clamp(u * iw - 0.5f, 0.0f, float(iw - 1)), y = std::clamp(v * ih - 0.5f, 0.0f, float(ih - 1));
  const int x0 = int(x), y0 = int(y), x1 = std::min(x0 + 1, iw - 1), y1 = std::min(y0 + 1, ih - 1);
  const float fx = x - x0, fy = y - y0;
  for (int i = 0; i < 4; ++i) {
    auto at = [&](int X, int Y) { return img[(size_t(Y) * size_t(iw) + size_t(X)) * 4 + size_t(i)] / 255.0f; };
    out[i] = (at(x0, y0) * (1 - fx) + at(x1, y0) * fx) * (1 - fy) + (at(x0, y1) * (1 - fx) + at(x1, y1) * fx) * fy;
  }
}
float rrect_sd(const DrawList::Quad& q, float px, float py) {
  const float cx = (q.shape[0] + q.shape[2]) * 0.5f, cy = (q.shape[1] + q.shape[3]) * 0.5f;
  const float hx = std::max((q.shape[2] - q.shape[0]) * 0.5f, 0.001f), hy = std::max((q.shape[3] - q.shape[1]) * 0.5f, 0.001f);
  const float r = std::min(q.p[0], std::min(hx, hy));
  const float dx = std::fabs(px - cx) - hx + r, dy = std::fabs(py - cy) - hy + r;
  return std::hypot(std::max(dx, 0.0f), std::max(dy, 0.0f)) + std::min(std::max(dx, dy), 0.0f) - r;
}
float fades(const DrawList::Quad& q, float px, float py) {
  float f = 1;
  if (q.fade[0] > 0) f *= sstep(0, 1, std::clamp((px - q.shape[0]) / q.fade[0], 0.0f, 1.0f));
  if (q.fade[1] > 0) f *= sstep(0, 1, std::clamp((q.shape[2] - px) / q.fade[1], 0.0f, 1.0f));
  if (q.fade[2] > 0) f *= sstep(0, 1, std::clamp((py - q.shape[1]) / q.fade[2], 0.0f, 1.0f));
  if (q.fade[3] > 0) f *= sstep(0, 1, std::clamp((q.shape[3] - py) / q.fade[3], 0.0f, 1.0f));
  return f;
}
float cross2(float ax, float ay, float bx, float by) { return ax * by - ay * bx; }
}  // namespace

void host_render(const DrawList& list, uint8_t* rgba, int W, int H, const uint8_t* image, int iw, int ih) {
  for (const auto& sp : list.spans()) {
    if (sp.glyphs) {
      for (size_t i = sp.begin; i < sp.end; ++i) {
        const auto& gr = list.glyphs()[i];
        const Pick p = pick(gr.cp, gr.face);
        if (!p.glyph) continue;
        const float fx = std::floor(gr.x);
        const float shift = (int((gr.x - fx) * 4.0f) & 3) * 0.25f;
        const float sc = scale_for(p.font, gr.px4 / 4.0f);
        int x0, y0, x1, y1;
        stbtt_GetGlyphBitmapBoxSubpixel(&g_fonts[p.font].info, p.glyph, sc, sc, shift, 0, &x0, &y0, &x1, &y1);
        const int w = x1 - x0, h = y1 - y0;
        if (w <= 0 || h <= 0) continue;
        std::vector<uint8_t> bmp(size_t(w) * size_t(h));
        stbtt_MakeGlyphBitmapSubpixel(&g_fonts[p.font].info, bmp.data(), w, h, w, sc, sc, shift, 0, p.glyph);
        const int ox = int(fx) + x0, oy = int(std::round(gr.y)) + y0;
        for (int y = 0; y < h; ++y)
          for (int x = 0; x < w; ++x) {
            const int X = ox + x, Y = oy + y;
            if (X < 0 || Y < 0 || X >= W || Y >= H) continue;
            if (X + 0.5f < gr.clip[0] || X + 0.5f > gr.clip[2] || Y + 0.5f < gr.clip[1] || Y + 0.5f > gr.clip[3]) continue;
            const float a = gr.c.a * bmp[size_t(y) * size_t(w) + size_t(x)] / 255.0f;
            const float c[4] = {gr.c.r * a, gr.c.g * a, gr.c.b * a, a};
            over(rgba + (size_t(Y) * size_t(W) + size_t(X)) * 4, c);
          }
      }
      continue;
    }
    for (size_t qi = sp.begin; qi < sp.end; ++qi) {
      const auto& q = list.quads()[qi];
      const int bx0 = std::max(0, int(q.bounds[0])), by0 = std::max(0, int(q.bounds[1]));
      const int bx1 = std::min(W, int(q.bounds[2])), by1 = std::min(H, int(q.bounds[3]));
      const int kind = int(q.p[3] + 0.5f);
      for (int Y = by0; Y < by1; ++Y)
        for (int X = bx0; X < bx1; ++X) {
          const float px = X + 0.5f, py = Y + 0.5f;
          if (px < q.clip[0] || px > q.clip[2] || py < q.clip[1] || py > q.clip[3]) continue;
          float res[4];
          if (kind == 1) {
            const float sd = rrect_sd(q, px, py);
            const float soft = std::max(q.p[2], 1.0f);
            const float cover = 1 - sstep(-0.5f * soft, 0.5f * soft, sd);
            const float t = std::clamp((py - q.shape[1]) / std::max(q.shape[3] - q.shape[1], 1.0f), 0.0f, 1.0f);
            float fill[4];
            for (int i = 0; i < 4; ++i) fill[i] = q.c0[i] + (q.c1[i] - q.c0[i]) * t;
            float fp[4] = {fill[0] * fill[3], fill[1] * fill[3], fill[2] * fill[3], fill[3]};
            if (q.p[1] > 0) {
              const float inb = std::clamp(sd + q.p[1] + 0.5f, 0.0f, 1.0f);
              const float ba = q.border[3] * inb;
              const float bp[4] = {q.border[0] * ba, q.border[1] * ba, q.border[2] * ba, ba};
              for (int i = 0; i < 4; ++i) fp[i] = bp[i] + fp[i] * (1 - ba);
            }
            const float f = fades(q, px, py);
            for (int i = 0; i < 4; ++i) res[i] = fp[i] * cover * f;
          } else if (kind == 5) {
            const float cover = 1 - sstep(-0.5f, 0.5f, rrect_sd(q, px, py));
            const float u = q.uv[0] + (q.uv[2] - q.uv[0]) * (px - q.shape[0]) / std::max(q.shape[2] - q.shape[0], 1.0f);
            const float v = q.uv[1] + (q.uv[3] - q.uv[1]) * (py - q.shape[1]) / std::max(q.shape[3] - q.shape[1], 1.0f);
            // A 2x2 supersample when minifying, as the shader does.
            const float du = (q.uv[2] - q.uv[0]) / std::max(q.shape[2] - q.shape[0], 1.0f) * iw;
            float c[4] = {0, 0, 0, 0};
            if (std::fabs(du) > 1.2f) {
              const float ou = 0.25f * (q.uv[2] - q.uv[0]) / std::max(q.shape[2] - q.shape[0], 1.0f);
              const float ov = 0.25f * (q.uv[3] - q.uv[1]) / std::max(q.shape[3] - q.shape[1], 1.0f);
              for (int t = 0; t < 4; ++t) {
                float s4[4];
                sample(image, iw, ih, u + ((t & 1) ? ou : -ou), v + ((t & 2) ? ov : -ov), s4);
                for (int i = 0; i < 4; ++i) c[i] += s4[i] * 0.25f;
              }
            } else {
              sample(image, iw, ih, u, v, c);
            }
            const float a = c[3] * q.c0[3] * cover * fades(q, px, py);
            res[0] = c[0] * q.c0[0] * a, res[1] = c[1] * q.c0[1] * a, res[2] = c[2] * q.c0[2] * a, res[3] = a;
          } else if (kind == 3) {
            const float ax = px - q.shape[0], ay = py - q.shape[1], bx = q.shape[2] - q.shape[0], by = q.shape[3] - q.shape[1];
            const float h = std::clamp((ax * bx + ay * by) / std::max(bx * bx + by * by, 1e-6f), 0.0f, 1.0f);
            const float sd = std::hypot(ax - bx * h, ay - by * h) - q.p[0];
            const float soft = std::max(q.p[2], 1.0f);
            const float a = q.c0[3] * (1 - sstep(-0.5f * soft, 0.5f * soft, sd));
            res[0] = q.c0[0] * a, res[1] = q.c0[1] * a, res[2] = q.c0[2] * a, res[3] = a;
          } else if (kind == 4) {
            // Coverage of the triangle by its edges' signed distances (either winding).
            const float P[3][2] = {{q.shape[0], q.shape[1]}, {q.shape[2], q.shape[3]}, {q.uv[0], q.uv[1]}};
            const float area = cross2(P[1][0] - P[0][0], P[1][1] - P[0][1], P[2][0] - P[0][0], P[2][1] - P[0][1]);
            float sd = -1e9f;
            for (int e = 0; e < 3; ++e) {
              const float* A = P[e];
              const float* B = P[(e + 1) % 3];
              const float ex = B[0] - A[0], ey = B[1] - A[1], len = std::max(std::hypot(ex, ey), 1e-6f);
              const float d = -cross2(ex, ey, px - A[0], py - A[1]) / len * (area >= 0 ? 1.0f : -1.0f);
              sd = std::max(sd, d);
            }
            const float a = q.c0[3] * std::clamp(0.5f - sd, 0.0f, 1.0f);
            res[0] = q.c0[0] * a, res[1] = q.c0[1] * a, res[2] = q.c0[2] * a, res[3] = a;
          } else {
            const float sd = (std::fabs(px - q.shape[0]) + std::fabs(py - q.shape[1]) - q.shape[2]) * 0.70710678f;
            const float soft = std::max(q.p[2], 1.0f);
            const float cover = 1 - sstep(-0.5f * soft, 0.5f * soft, sd);
            const float a = q.c0[3] * cover;
            res[0] = q.c0[0] * a, res[1] = q.c0[1] * a, res[2] = q.c0[2] * a, res[3] = a;
          }
          over(rgba + (size_t(Y) * size_t(W) + size_t(X)) * 4, res);
        }
    }
  }
}
#else
// ---- GPU ----------------------------------------------------------------------------------------
namespace {

constexpr char kShader[] = R"(
struct Inst { float4 bounds, shape, c0, c1, border, p, fade, uv, clip; };
StructuredBuffer<Inst> I : register(t0);
Texture2D<float> Atlas : register(t1);
Texture2D<float4> Img : register(t2);
SamplerState S : register(s0);
SamplerState L : register(s1);
cbuffer C : register(b0) { float2 inv_size; float dx; float srgb; float hdr; float3 pad; };
struct V { float4 pos : SV_Position; float2 px : TEXCOORD0; float2 uv : TEXCOORD1; nointerpolation uint id : ID; };
V vs(uint vid : SV_VertexID) {
  const float2 k[6] = {float2(0,0), float2(1,0), float2(0,1), float2(0,1), float2(1,0), float2(1,1)};
  uint id = vid / 6;
  Inst q = I[id];
  float2 t = k[vid % 6];
  V o;
  o.px = lerp(q.bounds.xy, q.bounds.zw, t);
  o.uv = lerp(q.uv.xy, q.uv.zw, t);
  o.id = id;
  float2 s = (o.px + float2(dx, 0)) * inv_size;
  o.pos = float4(s.x * 2 - 1, 1 - s.y * 2, 0, 1);
  return o;
}
float3 lin(float3 c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
float4 conv(float4 c) {
  if (srgb > 0.5) c.rgb = lin(saturate(c.rgb)) * hdr;
  return c;
}
float rrect(Inst q, float2 px) {
  float2 c = (q.shape.xy + q.shape.zw) * 0.5;
  float2 h = max((q.shape.zw - q.shape.xy) * 0.5, 0.001);
  float r = min(q.p.x, min(h.x, h.y));
  float2 d = abs(px - c) - h + r;
  return length(max(d, 0)) + min(max(d.x, d.y), 0) - r;  // < 0 inside
}
float fades(Inst q, float2 px) {
  float f = 1;
  if (q.fade.x > 0) f *= smoothstep(0, 1, saturate((px.x - q.shape.x) / q.fade.x));
  if (q.fade.y > 0) f *= smoothstep(0, 1, saturate((q.shape.z - px.x) / q.fade.y));
  if (q.fade.z > 0) f *= smoothstep(0, 1, saturate((px.y - q.shape.y) / q.fade.z));
  if (q.fade.w > 0) f *= smoothstep(0, 1, saturate((q.shape.w - px.y) / q.fade.w));
  return f;
}
float4 img(float2 uv) {
  if (any(uv < 0) || any(uv > 1)) return 0;
  return Img.SampleLevel(L, uv, 0);
}
float cross2(float2 a, float2 b) { return a.x * b.y - a.y * b.x; }
float4 ps(V i) : SV_Target {
  Inst q = I[i.id];
  if (any(i.px < q.clip.xy) || any(i.px > q.clip.zw)) discard;
  float kind = q.p.w;
  float4 res;
  if (kind < 0.5) {
    float a = Atlas.SampleLevel(S, i.uv, 0);
    float4 c = conv(q.c0);
    res = float4(c.rgb, 1) * (c.a * a);
  } else if (kind < 1.5) {
    float2 c = (q.shape.xy + q.shape.zw) * 0.5;
    float2 h = max((q.shape.zw - q.shape.xy) * 0.5, 0.001);
    float r = min(q.p.x, min(h.x, h.y));
    float2 d = abs(i.px - c) - h + r;
    float sd = length(max(d, 0)) + min(max(d.x, d.y), 0) - r;  // < 0 inside
    float soft = max(q.p.z, 1.0);
    float cover = 1 - smoothstep(-0.5 * soft, 0.5 * soft, sd);
    float t = saturate((i.px.y - q.shape.y) / max(q.shape.w - q.shape.y, 1));
    float4 fill = conv(lerp(q.c0, q.c1, t));
    float4 fp = float4(fill.rgb * fill.a, fill.a);
    if (q.p.y > 0) {
      // the border: the band within p.y pixels inside the edge, anti-aliased on its inner side
      float inb = saturate(sd + q.p.y + 0.5);
      float4 b = conv(q.border);
      float4 bp = float4(b.rgb * b.a, b.a) * inb;
      fp = bp + fp * (1 - bp.a);
    }
    float f = 1;
    if (q.fade.x > 0) f *= smoothstep(0, 1, saturate((i.px.x - q.shape.x) / q.fade.x));
    if (q.fade.y > 0) f *= smoothstep(0, 1, saturate((q.shape.z - i.px.x) / q.fade.y));
    if (q.fade.z > 0) f *= smoothstep(0, 1, saturate((i.px.y - q.shape.y) / q.fade.z));
    if (q.fade.w > 0) f *= smoothstep(0, 1, saturate((q.shape.w - i.px.y) / q.fade.w));
    res = fp * cover * f;
  } else if (kind < 2.5) {
    float2 d = abs(i.px - q.shape.xy);
    float sd = (d.x + d.y - q.shape.z) * 0.70710678;
    float soft = max(q.p.z, 1.0);
    float cover = 1 - smoothstep(-0.5 * soft, 0.5 * soft, sd);
    float4 c = conv(q.c0);
    res = float4(c.rgb * c.a, c.a) * cover;
  } else if (kind < 3.5) {
    float2 a = i.px - q.shape.xy, b = q.shape.zw - q.shape.xy;
    float h = saturate(dot(a, b) / max(dot(b, b), 1e-6));
    float sd = length(a - b * h) - q.p.x;
    float soft = max(q.p.z, 1.0);
    float4 c = conv(q.c0);
    res = float4(c.rgb * c.a, c.a) * (1 - smoothstep(-0.5 * soft, 0.5 * soft, sd));
  } else if (kind < 4.5) {
    float2 P0 = q.shape.xy, P1 = q.shape.zw, P2 = q.uv.xy;
    float s = cross2(P1 - P0, P2 - P0) >= 0 ? 1 : -1;
    float2 e0 = P1 - P0, e1 = P2 - P1, e2 = P0 - P2;
    // Each edge's signed distance (positive outside, for either winding), the largest one.
    float sd = max(max(-s * cross2(e0, i.px - P0) / max(length(e0), 1e-6), -s * cross2(e1, i.px - P1) / max(length(e1), 1e-6)),
                   -s * cross2(e2, i.px - P2) / max(length(e2), 1e-6));
    float4 c = conv(q.c0);
    res = float4(c.rgb * c.a, c.a) * saturate(0.5 - sd);
  } else {
    // The image: bilinear, with a 2x2 supersample when minified (no mips).
    float cover = 1 - smoothstep(-0.5, 0.5, rrect(q, i.px));
    float2 uv = q.uv.xy + (q.uv.zw - q.uv.xy) * (i.px - q.shape.xy) / max(q.shape.zw - q.shape.xy, 1);
    uint iw, ih;
    Img.GetDimensions(iw, ih);
    float2 step = (q.uv.zw - q.uv.xy) / max(q.shape.zw - q.shape.xy, 1);
    float4 t;
    if (abs(step.x) * iw > 1.2) {
      float2 o = 0.25 * step;
      t = 0.25 * (img(uv + float2(-o.x, -o.y)) + img(uv + float2(o.x, -o.y)) + img(uv + float2(-o.x, o.y)) + img(uv + o));
    } else {
      t = img(uv);
    }
    float4 c = conv(float4(t.rgb * q.c0.rgb, 1));
    float a = t.a * q.c0.a * cover * fades(q, i.px);
    res = float4(c.rgb * a, a);
  }
  return res;
}
)";

struct Cb {
  float inv_size[2];
  float dx;
  float srgb;
  float hdr;
  float pad[3];
};

constexpr UINT kAtlas = 2048;
struct Gpu {
  bool tried = false, ok = false;
  ID3D11Device* dev = nullptr;
  ID3DDeviceContextState* state = nullptr;
  ID3D11VertexShader* vs = nullptr;
  ID3D11PixelShader* ps = nullptr;
  ID3D11Buffer* cb = nullptr;
  ID3D11Buffer* inst = nullptr;
  ID3D11ShaderResourceView* inst_srv = nullptr;
  UINT inst_cap = 0;
  ID3D11Texture2D* atlas = nullptr;
  ID3D11ShaderResourceView* atlas_srv = nullptr;
  ID3D11SamplerState* point = nullptr;
  ID3D11SamplerState* linear = nullptr;
  ID3D11BlendState* blend = nullptr;
  ID3D11RasterizerState* rs = nullptr;
  ID3D11DepthStencilState* ds = nullptr;
} G;

template <typename T>
void release(T*& p) {
  if (p) p->Release();
  p = nullptr;
}

bool make_objects(ID3D11Device* dev) {
  if (G.tried) return G.ok && G.dev == dev;
  G.tried = true;
  G.dev = dev;
  ID3D11Device1* dev1 = nullptr;
  if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device1), reinterpret_cast<void**>(&dev1)))) return false;
  D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel();
  HRESULT hr = dev1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr, &G.state);
  dev1->Release();
  if (FAILED(hr)) return false;
  // compile_code compiles entry point main: two copies with the entry renamed.
  std::string vsrc = std::string(kShader) + "\nV main(uint vid : SV_VertexID) { return vs(vid); }\n";
  std::string psrc = std::string(kShader) + "\nfloat4 main(V i) : SV_Target { return ps(i); }\n";
  ID3DBlob* vb = kernels::compile_code(vsrc.data(), vsrc.size(), "aegis_ui_vs.hlsl", "vs_5_0");
  ID3DBlob* pb = kernels::compile_code(psrc.data(), psrc.size(), "aegis_ui_ps.hlsl", "ps_5_0");
  if (vb) dev->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), nullptr, &G.vs);
  if (pb) dev->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), nullptr, &G.ps);
  release(vb);
  release(pb);
  D3D11_BUFFER_DESC bd{};
  bd.ByteWidth = sizeof(Cb);
  bd.Usage = D3D11_USAGE_DYNAMIC;
  bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  dev->CreateBuffer(&bd, nullptr, &G.cb);
  D3D11_TEXTURE2D_DESC td{};
  td.Width = td.Height = kAtlas;
  td.MipLevels = td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8_UNORM;
  td.SampleDesc = {1, 0};
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  std::vector<uint8_t> zero(size_t(kAtlas) * kAtlas, 0);
  D3D11_SUBRESOURCE_DATA init{zero.data(), kAtlas, 0};
  if (SUCCEEDED(dev->CreateTexture2D(&td, &init, &G.atlas))) dev->CreateShaderResourceView(G.atlas, nullptr, &G.atlas_srv);
  D3D11_SAMPLER_DESC sd{};
  sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sd.MaxLOD = D3D11_FLOAT32_MAX;
  dev->CreateSamplerState(&sd, &G.point);
  sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  dev->CreateSamplerState(&sd, &G.linear);
  D3D11_BLEND_DESC b{};
  auto& rt = b.RenderTarget[0];
  rt.BlendEnable = TRUE;
  rt.SrcBlend = D3D11_BLEND_ONE;  // premultiplied
  rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
  rt.BlendOp = D3D11_BLEND_OP_ADD;
  rt.SrcBlendAlpha = D3D11_BLEND_ZERO;
  rt.DestBlendAlpha = D3D11_BLEND_ONE;
  rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
  rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  dev->CreateBlendState(&b, &G.blend);
  D3D11_RASTERIZER_DESC r{};
  r.FillMode = D3D11_FILL_SOLID;
  r.CullMode = D3D11_CULL_NONE;
  r.DepthClipEnable = FALSE;
  dev->CreateRasterizerState(&r, &G.rs);
  D3D11_DEPTH_STENCIL_DESC dsd{};
  dsd.DepthEnable = FALSE;
  dsd.StencilEnable = FALSE;
  dev->CreateDepthStencilState(&dsd, &G.ds);
  G.ok = G.vs && G.ps && G.cb && G.atlas_srv && G.point && G.linear && G.blend && G.rs && G.ds;
  ACO_LOG("ui: renderer %s", G.ok ? "ready" : "failed: no UI cards");
  return G.ok;
}

bool ensure_instances(UINT n) {
  if (n <= G.inst_cap) return true;
  release(G.inst_srv);
  release(G.inst);
  UINT cap = std::max<UINT>(256, G.inst_cap);
  while (cap < n) cap *= 2;
  D3D11_BUFFER_DESC bd{};
  bd.ByteWidth = cap * UINT(sizeof(DrawList::Quad));
  bd.Usage = D3D11_USAGE_DYNAMIC;
  bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
  bd.StructureByteStride = sizeof(DrawList::Quad);
  if (FAILED(G.dev->CreateBuffer(&bd, nullptr, &G.inst))) return false;
  D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
  vd.Format = DXGI_FORMAT_UNKNOWN;
  vd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
  vd.Buffer.NumElements = cap;
  if (FAILED(G.dev->CreateShaderResourceView(G.inst, &vd, &G.inst_srv))) {
    release(G.inst);
    return false;
  }
  G.inst_cap = cap;
  return true;
}

// ---- glyph atlas: shelves of rows, filled left to right; reset when full ----
struct AtlasGlyph {
  int16_t x = 0, y = 0, w = 0, h = 0;  // in the atlas
  int16_t ox = 0, oy = 0;              // bitmap offset from the pen (whole pixels)
};
std::unordered_map<uint64_t, AtlasGlyph> g_glyphs;
struct Shelf {
  int y, h, x;
};
std::vector<Shelf> g_shelves;
int g_shelf_top = 0;
unsigned g_atlas_resets = 0;

void atlas_reset() {
  g_glyphs.clear();
  g_shelves.clear();
  g_shelf_top = 0;
  ++g_atlas_resets;
}

bool atlas_alloc(int w, int h, int* x, int* y) {
  w += 1, h += 1;  // a pixel of padding right and below
  for (auto& s : g_shelves)
    if (h <= s.h && s.h <= h + h / 3 + 2 && s.x + w <= int(kAtlas)) {
      *x = s.x, *y = s.y;
      s.x += w;
      return true;
    }
  if (g_shelf_top + h > int(kAtlas) || w > int(kAtlas)) return false;
  g_shelves.push_back({g_shelf_top, h, w});
  *x = 0, *y = g_shelf_top;
  g_shelf_top += h;
  return true;
}

// Key: font, glyph, size in quarter pixels, quarter-pixel phase.
uint64_t glyph_key(uint8_t font, int glyph, uint16_t px4, int phase) {
  return (uint64_t(font) << 56) | (uint64_t(phase & 3) << 52) | (uint64_t(px4) << 32) | uint32_t(glyph);
}

// The atlas entry for a glyph at this size and phase; rasterises and uploads it if new.
// false = no room (the caller resets the atlas and retries the frame).
bool glyph(ID3D11DeviceContext* imm, uint8_t font, int g, uint16_t px4, int phase, AtlasGlyph* out) {
  const uint64_t key = glyph_key(font, g, px4, phase);
  auto it = g_glyphs.find(key);
  if (it != g_glyphs.end()) {
    *out = it->second;
    return true;
  }
  const float sc = scale_for(font, px4 / 4.0f);
  const float shift = phase * 0.25f;
  int x0, y0, x1, y1;
  stbtt_GetGlyphBitmapBoxSubpixel(&g_fonts[font].info, g, sc, sc, shift, 0, &x0, &y0, &x1, &y1);
  AtlasGlyph a;
  a.w = int16_t(std::max(0, x1 - x0));
  a.h = int16_t(std::max(0, y1 - y0));
  a.ox = int16_t(x0);
  a.oy = int16_t(y0);
  if (a.w > 0 && a.h > 0) {
    int ax, ay;
    if (!atlas_alloc(a.w, a.h, &ax, &ay)) return false;
    a.x = int16_t(ax), a.y = int16_t(ay);
    std::vector<uint8_t> bmp(size_t(a.w) * size_t(a.h));
    stbtt_MakeGlyphBitmapSubpixel(&g_fonts[font].info, bmp.data(), a.w, a.h, a.w, sc, sc, shift, 0, g);
    D3D11_BOX box{UINT(ax), UINT(ay), 0, UINT(ax + a.w), UINT(ay + a.h), 1};
    imm->UpdateSubresource(G.atlas, 0, &box, bmp.data(), UINT(a.w), 0);
  }
  g_glyphs.emplace(key, a);
  *out = a;
  return true;
}

// Flattens the list into instances in draw order (glyphs resolved to atlas rectangles).
bool build(ID3D11DeviceContext* imm, const DrawList& list, std::vector<DrawList::Quad>& out) {
  out.clear();
  const float inv = 1.0f / float(kAtlas);
  for (const auto& sp : list.spans()) {
    if (!sp.glyphs) {
      out.insert(out.end(), list.quads().begin() + std::ptrdiff_t(sp.begin), list.quads().begin() + std::ptrdiff_t(sp.end));
      continue;
    }
    for (size_t i = sp.begin; i < sp.end; ++i) {
      const auto& gr = list.glyphs()[i];
      const Pick p = pick(gr.cp, gr.face);
      if (!p.glyph) continue;
      const float fx = std::floor(gr.x);
      const int phase = int((gr.x - fx) * 4.0f) & 3;
      AtlasGlyph a;
      if (!glyph(imm, p.font, p.glyph, gr.px4, phase, &a)) return false;
      if (a.w <= 0 || a.h <= 0) continue;
      DrawList::Quad q{};
      const float x = fx + a.ox, y = std::round(gr.y) + a.oy;
      set4(q.bounds, x, y, x + a.w, y + a.h);
      set4(q.c0, gr.c);
      set4(q.uv, a.x * inv, a.y * inv, (a.x + a.w) * inv, (a.y + a.h) * inv);
      memcpy(q.clip, gr.clip, sizeof(q.clip));
      q.p[3] = 0;
      out.push_back(q);
    }
  }
  return true;
}

DXGI_FORMAT rtv_format(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return f;
  }
}
bool linear_target(DXGI_FORMAT f) {
  return f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
         f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R16G16B16A16_TYPELESS;
}

std::mutex g_render_mu;
std::vector<DrawList::Quad> g_flat;
}  // namespace

bool render(ID3D11Device* dev, ID3D11DeviceContext* imm, ID3D11Texture2D* target, const DrawList& list, float dx,
            ID3D11ShaderResourceView* image) {
  if (list.empty() || !target || !fonts_ready()) return false;
  std::lock_guard lk(g_render_mu);
  if (!make_objects(dev)) return false;
  D3D11_TEXTURE2D_DESC d;
  target->GetDesc(&d);
  if (!(d.BindFlags & D3D11_BIND_RENDER_TARGET) || d.SampleDesc.Count != 1) return false;
  ID3D11DeviceContext1* imm1 = nullptr;
  if (FAILED(imm->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&imm1)))) return false;
  ID3D10Multithread* mt = nullptr;
  if (FAILED(imm->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(&mt)))) mt = nullptr;
  if (mt) mt->Enter();
  ++g_ctx_gate_exempt;
  ID3DDeviceContextState* prev = nullptr;
  imm1->SwapDeviceContextState(G.state, &prev);
  bool ok = false;
  ID3D11RenderTargetView* rtv = nullptr;
  D3D11_RENDER_TARGET_VIEW_DESC rd{};
  rd.Format = rtv_format(d.Format);
  rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
  if (SUCCEEDED(dev->CreateRenderTargetView(target, &rd, &rtv))) {
    // Glyphs first (they may reset the atlas), then one draw of every instance.
    bool built = build(imm, list, g_flat);
    if (!built) {
      ACO_LOG("ui: glyph atlas full (%zu glyphs); reset", g_glyphs.size());
      atlas_reset();
      built = build(imm, list, g_flat);
    }
    const UINT n = UINT(g_flat.size());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (built && n && ensure_instances(n) && SUCCEEDED(imm->Map(G.inst, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
      memcpy(m.pData, g_flat.data(), size_t(n) * sizeof(DrawList::Quad));
      imm->Unmap(G.inst, 0);
      Cb cb{};
      cb.inv_size[0] = 1.0f / float(d.Width);
      cb.inv_size[1] = 1.0f / float(d.Height);
      cb.dx = dx;
      const DXGI_FORMAT f = rd.Format;
      cb.srgb = linear_target(f) ? 1.0f : 0.0f;
      cb.hdr = f == DXGI_FORMAT_R16G16B16A16_FLOAT ? 2.5f : 1.0f;
      if (SUCCEEDED(imm->Map(G.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memcpy(m.pData, &cb, sizeof(cb));
        imm->Unmap(G.cb, 0);
        D3D11_VIEWPORT vp{0, 0, float(d.Width), float(d.Height), 0, 1};
        imm->RSSetViewports(1, &vp);
        imm->RSSetState(G.rs);
        imm->OMSetRenderTargets(1, &rtv, nullptr);
        imm->OMSetBlendState(G.blend, nullptr, 0xffffffff);
        imm->OMSetDepthStencilState(G.ds, 0);
        imm->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        imm->IASetInputLayout(nullptr);
        imm->VSSetShader(G.vs, nullptr, 0);
        imm->VSSetConstantBuffers(0, 1, &G.cb);
        ID3D11ShaderResourceView* srvs[3] = {G.inst_srv, G.atlas_srv, image};
        imm->VSSetShaderResources(0, 2, srvs);
        imm->PSSetShader(G.ps, nullptr, 0);
        imm->PSSetConstantBuffers(0, 1, &G.cb);
        imm->PSSetShaderResources(0, 3, srvs);
        ID3D11SamplerState* samplers[2] = {G.point, G.linear};
        imm->PSSetSamplers(0, 2, samplers);
        imm->Draw(n * 6, 0);
        ID3D11RenderTargetView* none = nullptr;
        imm->OMSetRenderTargets(1, &none, nullptr);
        ID3D11ShaderResourceView* nsrv[3] = {nullptr, nullptr, nullptr};
        imm->VSSetShaderResources(0, 2, nsrv);
        imm->PSSetShaderResources(0, 3, nsrv);
        ok = true;
      }
    }
    rtv->Release();
  }
  imm1->SwapDeviceContextState(prev, nullptr);
  if (prev) prev->Release();
  --g_ctx_gate_exempt;
  if (mt) {
    mt->Leave();
    mt->Release();
  }
  imm1->Release();
  return ok;
}

#endif  // UI_HOST

}  // namespace aco::ui

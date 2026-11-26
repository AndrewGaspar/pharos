#pragma once
// A small 2D renderer for UI that Aegis draws into the game's frame (docs/DIALOGUE.md, "Cards"):
// anti-aliased rounded panels, soft shadows, diamonds and faded bands from one SDF shader, and
// text from bundled TrueType fonts rasterised at the exact pixel size (stb_truetype, quarter-pixel
// positions) into a glyph atlas. A DrawList is built once per frame on the CPU and can be rendered
// onto several targets (each stereo eye, or the back buffer), with a horizontal offset per target.
//
// Fonts (src/ui/fonts, SIL Open Font License 1.1, embedded as resources): Barlow Semi Condensed
// Medium and SemiBold (a DIN-like face, near Odyssey's DIN Pro), with Noto Sans SemiCondensed
// Medium for Greek, Cyrillic and other glyphs Barlow lacks. Scripts neither covers (CJK, Arabic)
// report as missing, so callers can keep the game's own UI for that text.

#ifndef UI_HOST
#include <d3d11.h>
#endif

#include <cstdint>
#include <string>
#include <vector>

namespace aco::ui {

struct Color {
  float r = 0, g = 0, b = 0, a = 0;  // display (sRGB-encoded) values, straight alpha
};
constexpr Color rgba(int r, int g, int b, float a = 1.0f) { return {r / 255.0f, g / 255.0f, b / 255.0f, a}; }
inline Color with_alpha(Color c, float a) { return {c.r, c.g, c.b, a}; }

struct Rect {
  float x = 0, y = 0, w = 0, h = 0;
  float right() const { return x + w; }
  float bottom() const { return y + h; }
};

enum class Face : uint8_t { Body = 0, Bold = 1 };

struct TextStyle {
  Face face = Face::Body;
  float px = 16;            // em size in pixels
  float tracking = 0;       // extra advance per glyph, pixels
  float line_height = 1.2f; // multiple of px
};

// One laid-out paragraph: code points and the lines they break into.
struct TextLayout {
  std::u32string text;
  struct Line {
    size_t begin = 0, end = 0;  // [begin, end) into text, trailing spaces excluded
    float width = 0;
  };
  std::vector<Line> lines;
  float width = 0;   // widest line
  float height = 0;  // lines * line pitch
  float pitch = 0;   // line pitch, pixels
  float ascent = 0;  // baseline below the top of a line
  bool truncated = false;  // more text than max_lines: the last line ends in an ellipsis
};

// UTF-8 to code points. Markup the game puts in its strings (`<font face='...'>`, any <...> tag)
// and the entities &lt; &gt; &amp; &quot; &apos; are removed or decoded; \r is dropped.
std::u32string decode_ui_text(const std::string& utf8);
std::u32string utf32(const std::string& utf8);  // plain UTF-8 to code points

bool fonts_ready();  // the embedded fonts parse
// Every code point of s (but spaces and controls) has a glyph in Barlow or Noto.
bool fonts_cover(const std::u32string& s);
float text_width(const std::u32string& s, size_t begin, size_t end, const TextStyle& st);
// Breaks at spaces (and after hyphens and slashes), a word longer than a line by character, and
// \n always. max_lines 0 = no limit.
TextLayout layout_text(const std::u32string& s, const TextStyle& st, float max_w, int max_lines = 0);

enum class Align : uint8_t { Left, Center, Right };

class DrawList {
 public:
  void clear();
  bool empty() const { return quads_.empty() && glyphs_.empty(); }

  // A rounded rectangle: fill from `top` to `bottom` colour, then a border of `border_w` pixels
  // inside its edge. `soft` > 0 blurs the edge over that many pixels (a shadow).
  void panel(Rect r, float radius, Color top, Color bottom, float border_w = 0, Color border = {}, float soft = 0);
  void shadow(Rect r, float radius, float blur, Color c) { panel(r, radius, c, c, 0, {}, blur); }
  // A filled diamond (a square on its corner) centred at (cx, cy), `r` from centre to corner.
  void diamond(float cx, float cy, float r, Color c, float soft = 0);
  // A band that fades in over `fade_l` / `fade_r` pixels at its ends (and `fade_v` at top and bottom).
  void band(Rect r, Color c, float fade_l, float fade_r, float fade_v = 0);
  // Text: line i's baseline at y + ascent + i * pitch; each line aligned within [x, x + w].
  void text(const TextLayout& t, const TextStyle& st, float x, float y, float w, Align align, Color c);
  void text_shadowed(const TextLayout& t, const TextStyle& st, float x, float y, float w, Align align, Color c,
                     Color shadow, float dx, float dy);
  // A line from (x0, y0) to (x1, y1) with round caps, `half_w` pixels either side (icons).
  void segment(float x0, float y0, float x1, float y1, float half_w, Color c, float soft = 0);
  // A filled triangle (icons: play).
  void triangle(float x0, float y0, float x1, float y1, float x2, float y2, Color c);
  // The list's image (set_image) drawn into r with rounded corners: texture coordinates u0 v0 u1 v1
  // (fractions; outside 0..1 is transparent), times `tint`, with the band's fades.
  void image(Rect r, float u0, float v0, float u1, float v1, float radius, Color tint, float fade_l = 0,
             float fade_r = 0, float fade_t = 0, float fade_b = 0);
  // Everything added after this is clipped to r (pixels), until clear_clip.
  void set_clip(Rect r);
  void clear_clip();

  struct Quad {
    float bounds[4];  // x0 y0 x1 y1, pixels
    float shape[4];   // x0 y0 x1 y1 of the shape (or cx cy r 0 for a diamond)
    float c0[4], c1[4], border[4];
    float p[4];       // radius, border width, softness, kind
    float fade[4];    // left, right, top, bottom fade widths
    float uv[4];
    float clip[4];    // x0 y0 x1 y1, pixels
  };
  struct GlyphRef {
    char32_t cp;
    Face face;
    uint16_t px4;  // em size in quarter pixels
    float x, y;    // pen position (baseline), pixels
    Color c;
    float clip[4];
  };
  const std::vector<Quad>& quads() const { return quads_; }
  const std::vector<GlyphRef>& glyphs() const { return glyphs_; }
  // Draw order: quads and glyphs interleave in the order added (layers).
  struct Span {
    bool glyphs;
    size_t begin, end;
  };
  const std::vector<Span>& spans() const { return spans_; }

 private:
  void push_quad(Quad q);
  float clip_[4] = {-1e9f, -1e9f, 1e9f, 1e9f};
  std::vector<Quad> quads_;
  std::vector<GlyphRef> glyphs_;
  std::vector<Span> spans_;
};

#ifdef UI_HOST
// tools/ui-preview: the list drawn over an RGBA8 image on the CPU, as the shader does. `image`
// (RGBA8, iw x ih) is what DrawList::image samples.
void host_render(const DrawList& list, uint8_t* rgba, int w, int h, const uint8_t* image = nullptr, int iw = 0,
                 int ih = 0);
#else
// Draws the list onto `target` (a render-targetable 2D texture: the back buffer or an eye image),
// offset by `dx` pixels. Runs on the presenting thread with its own device context state; the
// game's state is untouched. The target's view is made and released each call, so no reference
// outlives it (a swapchain buffer must have none at ResizeBuffers). false = device objects
// unavailable (logged once).
// `image` is what DrawList::image samples (bilinear; null draws those quads transparent).
bool render(ID3D11Device* dev, ID3D11DeviceContext* imm, ID3D11Texture2D* target, const DrawList& list, float dx = 0,
            ID3D11ShaderResourceView* image = nullptr);
#endif

}  // namespace aco::ui

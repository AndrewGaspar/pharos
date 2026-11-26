#pragma once
// Game-styled, touch-sized cards that Aegis draws into Odyssey's frame for a phone (direction C,
// docs/DIALOGUE.md "Cards"): dark glass with gold accents, laid out for the thumb from the phone's
// viewport (points, safe area, hand). The dialogue uses a column of choice cards and a subtitle;
// the same pieces are meant for the tour list, confirm dialogs and the map card.
//
// Everything here is in the frame's pixels. A Metrics value converts the phone's points into
// them: px_per_pt pixels per point, and the safe area already mapped into the frame.

#include <string>
#include <vector>

#include "ui/canvas.h"

namespace aco::ui {

struct Metrics {
  float frame_w = 0, frame_h = 0;  // the image the cards are drawn into, pixels
  float px_per_pt = 1;             // the phone's points in frame pixels
  Rect safe;                       // the phone's safe area in frame pixels (clipped to the frame)
  bool portrait = false;
  bool left_hand = false;          // the viewport's hand is "left": mirror thumb-side layouts
};
// Metrics for a frame with no phone: a 393-point-tall landscape phone over the frame.
Metrics default_metrics(float frame_w, float frame_h, bool portrait = false, bool left_hand = false);

struct Card {
  std::u32string text;
  bool important = false;    // the game's gold option (diamond)
  bool seen = false;         // already answered: dimmed
  bool highlighted = false;  // the game's own highlight: a subtle mark
  bool enabled = true;
};

struct Subtitle {
  std::u32string speaker, text;
};

// The palette and sizes (points) shared by every card UI.
struct Style {
  Color glass_top = rgba(22, 24, 28, 0.80f), glass_bottom = rgba(10, 11, 14, 0.88f);
  Color edge = rgba(201, 165, 92, 0.34f);        // a card's hairline border
  Color gold = rgba(214, 178, 104, 1.0f);        // accents: the diamond, important borders, the speaker
  Color gold_text = rgba(240, 216, 160, 1.0f);   // an important option's text
  Color text = rgba(244, 240, 232, 1.0f);
  Color text_seen = rgba(150, 146, 138, 1.0f);
  Color shadow = rgba(0, 0, 0, 0.45f);
  float radius = 10;        // corner radius
  float row_min = 56;       // a card's minimum height (48 with more than four)
  float row_min_many = 48;
  float gap = 8;            // between cards
  float pad_x = 16, pad_y = 9;
  float text_pt = 17, text_pt_many = 15.5f;
  float line = 1.18f;       // line height, multiple of the text size
  int max_lines = 3;
};
const Style& style();

// Where things went, for the phone's UI regions.
struct Placed {
  std::vector<Rect> cards;  // in the order of the input cards
  float radius_px = 0;
  Rect subtitle;            // empty (w = 0) when there is none
};

// One card at r: glass panel, shadow, the important diamond, the text (wrapped, up to max_lines).
void draw_card(DrawList& dl, const Metrics& m, Rect r, const Card& c, const TextStyle& ts, const TextLayout& tl);
// The card's height for `c` at width w (at least the row minimum), and its text layout.
float measure_card(const Metrics& m, float w, const Card& c, bool many, TextStyle* ts, TextLayout* tl);
float measure_card(const Metrics& m, float w, const Card& c, float text_pt, float row_min, int max_lines,
                   TextStyle* ts, TextLayout* tl);

// The dialogue: choice cards on the thumb side (landscape: a column at the right edge, mirrored
// for the left hand; portrait: the lower third, first choice nearest the thumb) and the subtitle
// (landscape: bottom, beside the column; portrait: above the cards). Either may be absent. A
// portrait phone showing a landscape frame (a 16:9 band) gets the cards two to a row along the
// band's bottom instead.
Placed draw_dialogue(DrawList& dl, const Metrics& m, const std::vector<Card>& cards, const Subtitle* sub);

// A cinematic's title (a tour station's name over its narration), as the game shows it at the top
// of a 16:9 frame: large white display text with a soft shadow, centred in the frame and wrapped
// to the safe width, below the phone's top widgets (its menu button, Close and Skip). alpha fades
// it with the game's own title. Returns where it went (w = 0: nothing drawn).
Rect draw_title(DrawList& dl, const Metrics& m, const std::u32string& text, float alpha);

}  // namespace aco::ui

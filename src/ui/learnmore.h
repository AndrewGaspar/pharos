#pragma once
// A station's Learn More page drawn by Aegis for a phone (direction C, docs/DIALOGUE.md §7): the
// game's photograph, title and text, laid out to read on a phone, with thumb-sized controls.
//
// - Portrait: the photo across the top (it scrolls away at half speed and stretches when pulled
//   down), its caption, then the title and the text in one scrolling column; a sticky title bar once
//   the photo is gone; Transcript, Listen, Photo and Close in a bar at the bottom.
// - Landscape: the photo fills the side away from the thumb (cropped to the pane, panned by a drag),
//   the text scrolls beside it, and the four controls stand in a rail at the thumb's edge.
// - The photo viewer (Photo, or a tap or pinch on the photo): the whole photo on black, zoomed and
//   panned by the fingers, with its full caption and a Close at the thumb.
//
// Everything is in the frame's pixels; Metrics (ui/cards.h) converts the phone's points.

#include <string>
#include <vector>

#include "ui/canvas.h"
#include "ui/cards.h"

namespace aco::ui {

struct LearnMorePage {
  std::u32string kicker;  // above the title: the tour and the station ("POTTERY IN ATHENS · 1/5")
  std::u32string title;   // "The Pnyx"
  std::u32string body;    // paragraphs separated by \n
  std::u32string credit;  // the photo's caption and credits
  bool transcript = false;  // the body is the narration's transcript
  bool audio = false;       // the narration plays
  bool photo = false;       // the photo is available to draw (DrawList::image)
  float photo_aspect = 16.0f / 9.0f;
  // The image is stored mirrored that way (the game's draw says so): photo coordinates here (the
  // layout's, LearnMorePlaced::photo_uv) stay the picture's, upright; only the sampling flips.
  bool photo_flip_u = false, photo_flip_v = false;
  // The controls' labels (the caller's language).
  std::u32string l_transcript = U"Transcript", l_listen = U"Listen", l_stop = U"Stop", l_photo = U"Photo",
                 l_close = U"Close", l_photo_head = U"PHOTO",
                 l_transcript_tag = U"TRANSCRIPT";
};

// The reader's own state (Aegis's, not the game's). Points unless noted.
struct LearnMoreView {
  float scroll = 0;        // the text's offset; below 0 or past the end while rubber-banding
  float scrollbar = 0;     // the scroll indicator's opacity, 0..1
  float photo_pan = 0.5f;  // landscape: the crop's centre across the photo, 0..1
  bool viewer = false;     // the photo full screen
  float zoom = 1;          // viewer: 1 = the whole photo fits
  float cx = 0.5f, cy = 0.5f;  // viewer: the photo's point at the screen's centre, fractions
  float chrome = 1;        // viewer: its caption's and Close's opacity
  float pull = 0;          // viewer at its fit: how far a downward drag has pulled the photo (pt)
  int pressed = 0;         // a control drawn pressed (LmItem), for previews
};

enum class LmItem : int { None = 0, Transcript, Audio, Photo, Close, PhotoTap, ViewerClose };

struct LearnMorePlaced {
  struct Item {
    Rect r;
    LmItem what = LmItem::None;
  };
  std::vector<Item> items;
  float radius_px = 0;  // the controls' corner radius
  Rect text_view;       // the scrolling text's viewport
  Rect photo;           // where the photo is (reader: the header or pane; viewer: the zoomed photo)
  float photo_uv[4] = {0, 0, 1, 1};  // the part of the photo shown there (u0 v0 u1 v1)
  float scroll_max = 0; // pt: the furthest the text scrolls (0 when it all fits)
  bool landscape = false;
};

LearnMorePlaced draw_learn_more(DrawList& dl, const Metrics& m, const LearnMorePage& p, const LearnMoreView& v);

// The viewer's photo rectangle (pixels) for a zoom and centre, and the clamped centre (the photo
// covers the screen where it is larger than it, else it is centred).
Rect learn_more_viewer_rect(const Metrics& m, float aspect, float zoom, float* cx, float* cy);

}  // namespace aco::ui

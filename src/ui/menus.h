#pragma once
// Odyssey's menus drawn by Aegis for a phone (direction C, docs/MENUS.md): game-styled, touch-sized
// screens built from one shared set of parts, laid out for the thumb from the phone's viewport.
//
// - Landscape: a column on the thumb side (right for hand = right or both, mirrored for left) with
//   a header, a scrolling list and a bar at the bottom (a round Close/Back button and the tab
//   strip); the other side shows the focused item's title and text. A primary action (Resume, Go
//   to Tour) sits in the bar's place when there are no tabs, or just above the bar.
// - Portrait: the header at the top, the list, the primary action and the bar at the bottom (over
//   a live view, a side card becomes a bottom sheet above the bar, the primary at its foot).
// - Rows are at least 56 pt; switches, steppers and sliders are drawn in the game's colours.
// - Confirm dialogs (X-C1): the title and text centred, YES at the bottom on the thumb side, NO
//   beside it (or at the other bottom corner for two hands).
//
// Everything is in the frame's pixels; Metrics (ui/cards.h) converts the phone's points. The list
// scrolls under Aegis's control (Scroller): the phone streams the drag on the list's `group`
// region (TOUCH-SDK §9.6) and Aegis moves, bands and coasts it.

#include <cstdint>
#include <string>
#include <vector>

#include "ui/canvas.h"
#include "ui/cards.h"

namespace aco::ui {

// ---- what a screen shows (filled by the game side, or a preview) ----
// One of the game's own pictures (a photo, an emblem, a portrait) in the image that ui::render
// samples (an atlas): its texture coordinates there and its width / height. focus_x, focus_y:
// where a crop to a narrower or wider box centres (0 the left or top, 0.5 the middle; a standing
// figure keeps its head, a category's photo the side the game's list doesn't cover).
struct MenuPic {
  float uv[4] = {0, 0, 0, 0};
  float aspect = 1;
  float focus_x = 0.5f, focus_y = 0.5f;
  bool ok() const { return uv[2] != uv[0] && uv[3] != uv[1]; }  // v1 < v0: stored upside down
};

struct MenuRow {
  enum class Kind : uint8_t { Plain, Toggle, Stepper, Slider, Section };  // Section: a header above a group of rows
  // Picture: `picture` in the icon's place (the game's emblem or a portrait), else Emblem.
  enum class Icon : uint8_t { None, Gear, Emblem, EmblemDone, Lock, Picture };
  Kind kind = Kind::Plain;
  Icon icon = Icon::None;
  std::u32string title, sub, value, kicker;  // value: right-aligned (plain) or the control's text
  bool chevron = false;   // opens something
  bool check = false;     // done (a gold tick)
  bool selected = false;  // the highlighted row (a tap, the primary acts on it): a light fill, a white edge and bar
  bool chosen = false;    // what the game has applied (the current character): a gold edge and bar, and `tag`
  bool gold = false;      // featured (a gold border): Suggested
  bool enabled = true;
  bool locked = false;    // not unlocked yet: dimmed, with a lock at the trailing edge (and `enabled` false)
  std::u32string tag;     // a short gold label at the trailing edge ("Current")
  float flash = 0;        // 0..1: a gold glow that fades (a choice just applied)
  bool on = false;        // Toggle
  int index = 0, count = 0;  // Stepper: the choice and how many
  float fraction = 0;     // Slider: 0..1
  float progress = -1;    // 0..1: a thin bar under the subtitle (tours done)
  std::string id;         // the phone's item id ("" = not an item)
  MenuPic thumb;          // a photo filling the row's leading edge (a taller row), fading into its glass
  MenuPic picture;        // Icon::Picture
};

struct MenuScreen {
  std::u32string kicker, title, subtitle, right;  // the header (right: a short count, "1/30")
  float title_pt = 0, title_track = 0;            // the title's size (0 = the default) and tracking (em)
  std::vector<MenuRow> rows;                      // the list, top to bottom
  bool bottom_up = false;   // portrait: stack the rows from the bottom (pause, main menu)
  std::string list_id;      // the list's group id (the phone streams its drag here)
  std::u32string primary;   // the primary action ("" = none)
  std::string primary_id;
  enum class PrimaryIcon : uint8_t { None, Play, Check, Lock } primary_icon = PrimaryIcon::Play;
  bool primary_enabled = true;  // false: drawn muted, and its item says "enabled": false (the phone's "can't")
  enum class Lead : uint8_t { None, Close, Back } lead = Lead::None;  // the round button in the bar
  std::string lead_id;
  std::vector<std::u32string> tabs;  // the tab strip ("" = none)
  int tab = -1;
  std::string tab_prefix;            // tab i is the item <tab_prefix>.<i>
  std::u32string ghost;              // a rare, destructive action away from the thumb (Quit to Desktop)
  std::string ghost_id;
  bool ghost_close = false;          // the ghost's icon: a cross (Clear marker), not power
  // The focused item, on the side away from the thumb (landscape only).
  std::u32string detail_kicker, detail_title, detail_body;
  MenuPic detail_pic;  // a photo above the focused item's text (landscape), behind the header (portrait)
  float detail_pic_w = 0;  // points: the landscape photo's width (0 = the side's), e.g. a small portrait
  // A card fixed at the side away from the thumb, over a live view (the map's tour card, M-C1):
  // a glass card with the photo on top (the emblem over its corner), then the kicker, the title, a
  // short line of facts (and a gold tick when done) and the text. Landscape: its height fits the
  // content, down to the top of the ghost button. Portrait: a bottom sheet across the width above
  // the bar, with the primary action at its foot, at most 40 % of the safe height above it.
  struct SideCard {
    bool on = false;
    std::u32string kicker, title, meta, body;
    bool done = false;
    MenuPic photo, emblem;  // the photo's place is kept (a dark glass) until the picture is in
    std::string id;         // an item over the card, so a tap on it stays off what is under it
  } card;
};

// One touch target for the phone, in frame pixels. stream: a slider (the phone streams the drag on
// it, with `steps` positions); group: the list it scrolls with.
struct MenuItem {
  Rect r;
  std::string id;
  std::string group;
  bool stream = false;
  int steps = 0;
  bool enabled = true;
};
struct MenuGroup {
  Rect r;
  std::string id;
  bool moving = false;
};
struct MenuPlaced {
  std::vector<MenuItem> items;
  std::vector<MenuGroup> groups;
  float radius_px = 0;  // the rows' corner radius
  Rect list;            // the list's viewport (empty when there is no list)
  float content_pt = 0; // the list's full height, points
  float view_pt = 0;    // its viewport's height, points
};

// ---- the list's scrolling: offset in points, driven by the phone's drag stream ----
// 1:1 with the finger, a rubber band past either end (as UIScrollView), momentum after a fling
// (0.45 s time constant, as the map), a spring back (0.09 s). Times are seconds.
class Scroller {
 public:
  void set_range(float max_pt);  // 0 = it all fits
  void press(float y_pt, double t);
  void move(float y_pt, double t);
  void release(double t);
  void catch_();           // a touch while coasting stops it
  void tick(double t);     // advance momentum and springs to time t
  float offset() const { return offset_; }
  bool moving() const;     // coasting or springing back (the group's `moving`)
  bool dragging() const { return drag_; }
  void reset(float to = 0) { offset_ = to, vel_ = 0, drag_ = false; }
  void reveal(float top_pt, float bottom_pt, float view_pt);  // scroll so [top, bottom] shows

 private:
  float banded(float raw) const;
  float max_ = 0, offset_ = 0, vel_ = 0;
  float anchor_y_ = 0, anchor_off_ = 0;
  bool drag_ = false;
  double last_t_ = 0;
  struct Sample {
    double t;
    float y;
  };
  Sample hist_[8] = {};
  int nhist_ = 0;
};

// Draws a list screen (header, list, primary action, bar, detail) and says where its targets went.
// `scroll` is the list's offset in points (Scroller::offset).
MenuPlaced draw_menu(DrawList& dl, const Metrics& m, const MenuScreen& s, float scroll, bool moving = false);

// A picture covering r (pixels), cropped to it about its focus, times alpha (a backdrop).
void draw_picture(DrawList& dl, Rect r, const MenuPic& pic, float radius_px = 0, float alpha = 1);

// A Yes/No dialog in the thumb layout (X-C1). both_hands: NO at the other bottom corner.
struct ConfirmScreen {
  std::u32string title, body, yes = U"YES", no = U"NO";
  std::string yes_id, no_id;
  bool has_no = true;
};
MenuPlaced draw_confirm(DrawList& dl, const Metrics& m, const ConfirmScreen& c, bool both_hands);

}  // namespace aco::ui

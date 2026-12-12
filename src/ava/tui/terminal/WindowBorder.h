#pragma once

#include "BasicWindow.h"
#include "Border.h"
#include "Dimension.h"
#include "Position.h"

namespace ava::tui::terminal {

class WindowBorder
{
 public:
  struct DelayedInitializationData
  {
    columns_t window_width_;            // The width of the outer window; 0 while that is not known yet (see WindowBorder(Rendition, Border const&)).
    Position window_bottom_left_;       // The bottom-left corner of the outer window; only meaningful when window_width_ is not 0.
    Rendition rendition_;               // The rendition that a newly created outer window is cleared with.

    // Construct a DelayedInitializationData object that won't be used.
    DelayedInitializationData() : rendition_{{}} {}
    DelayedInitializationData(columns_t window_width, Position window_bottom_left, Rendition rendition) :
      window_width_(window_width), window_bottom_left_(window_bottom_left), rendition_(rendition) { }

    AVA_DEBUG_PRINT_MEMBERS_ON
  };

 protected:
  DelayedInitializationData data_;      // Data used to create outer_window_ (by set_height, or by Window::recreate).
  BasicWindow outer_window_;            // The margin-inclusive parent, or an empty wrapper when the margin is empty.
  Border border_;                       // The immutable (except for the lhs color) border and margin configuration.
  bool need_border_stage_ = false;      // True iff the outer window (with the border) must be staged before the writable area.
  bool created_ = false;                // True iff the outer window was created; it is never destroyed afterwards (only replaced).

 protected:
  // Construct a Window of `size` at screen position `pos`, using the immutable margin and styling in `border`.
  // `rendition` is used to clear the whole window, including the margin, before drawing the one-character border around
  // the window.

  // The inherited BasicWindow coordinates and dimensions describe the writable interior. The border is drawn on the
  // margin-inclusive outer window. `border.margin()` must leave at least one interior row and column.
  WindowBorder(Dimension size, Position pos, Rendition rendition, Border const& border);

  // Construct a WindowBorder for Window with width `window_width` and its bottom-left corner at `window_bottom_left`.
  // `rendition` and `border` as above. The outer_window_ is not created yet. Call set_height to (re)create outer_window_.
  WindowBorder(uint32_t window_width, Position window_bottom_left, Rendition rendition, Border const& border);

  // Construct a WindowBorder whose width and position are not known yet, for a window that calculates those itself
  // (a modal overlay). `rendition` and `border` as above. The outer_window_ is not created yet: set the width first
  // (data_.window_width_ is 0 until then), then call set_height (or Window::recreate) to create outer_window_.
  WindowBorder(Rendition rendition, Border const& border);

  WindowBorder(WindowBorder const&) = delete;
  WindowBorder& operator=(WindowBorder const&) = delete;
  WindowBorder(WindowBorder&&) = delete;
  WindowBorder& operator=(WindowBorder&&) = delete;

  // Redraw the configured border on the margin-inclusive outer window.
  //
  // Calling this on a Window with an empty margin is a programming error because no separate outer window exists.
  void draw_border();

  // Set or change the height of the outer window to `window_height`, keeping its bottom-left corner in the same place.
  //
  // The first call creates the outer window. Later calls move and resize it, erase it and redraw the border;
  // they are only meant for a WindowBorder constructed with a width and bottom-left (as WindowPad is), whose writable
  // area is a separate ncurses window. The whole window must remain on the screen.
  void set_height(uint32_t window_height);

  // Same as above, but also move the bottom-left corner to `window_bottom_left`, in one step.
  void set_height(uint32_t window_height, Position window_bottom_left);

  // Update the color of the left-hand-side of the border, and redraw the border.
  void change_lhs_border_color_pair(ColorPair lhs_border_color_pair);

 public:
  // Accessors.

  // Return true iff the outer window exists: always true for the size-and-position constructor, otherwise after the first
  // set_height (or Window::recreate). Once true it stays true.
  //
  // This says nothing about whether the window is at the right place: after a resize of the terminal ncurses might have
  // moved or resized it.
  bool is_created() const { return created_; }

  Border const& border() const { return border_; }

  // Return true if this Window has a margin (and border).
  bool has_margin() const { return !border_.empty(); }

  AVA_DEBUG_PRINT_MEMBERS_ON
};

} // namespace ava::tui::terminal

#pragma once

#include "Context.h"
#include "Pad.h"
#include "WindowBorder.h"
#include "ava/tui/config.h"
#include "utils/Badge.h"

#include <optional>

namespace ava::tui {
class TuiWindowPad;
} // namespace ava::tui

namespace ava::tui::terminal {

enum class ScrollPosition
{
  begin,
  end
};

class WindowPad : public WindowBorder, public Pad
{
 private:
  // The following, as well as Pad::has_cursor_, is only valid after calling generate or generate_surface.
  bool last_line_is_full_{false};       // Set to true iff `has_cursor` was true and the bottom line has a width equal to the grapheme surface.
  ScrollPosition scroll_position_{ScrollPosition::begin};       // The part of the pad that stage() shows.
  std::optional<uint32_t> staged_pad_row_;                      // The pad row that the last stage() showed in the top row of the
                                                                // viewport; reset when the pad is (re)built.

 public:
  WindowPad(columns_t window_width, Position window_bottom_left, Rendition rendition, Border border);

  // Regenerate the grapheme surface from the current content and let the height of the window follow from it,
  // up to config::max_composer_viewport_height viewport rows. The first call creates the outer window.
  void generate(bool has_cursor, bool blank_line_between_block_rows)
  {
    generate_surface(has_cursor, blank_line_between_block_rows);
    // generate_surface adjusts the height based on width and content.
    // Pass that on to the WindowBorder / outer_window_.
    set_height(preferred_window_height());
    build_pad();
  }

  // Return the margin-inclusive outer window; it exists after the first set_height (see is_placed).
  BasicWindow const& outer_window() const { return outer_window_; }
  BasicWindow& outer_window() { return outer_window_; }

  // Set the part of the pad that stage() shows: its first line in the top row of this window (ScrollPosition::begin),
  // or its bottom line in the bottom row of this window (ScrollPosition::end), unless the height of the pad is less than
  // the height of the window; in that case ScrollPosition::begin is used.
  void set_scroll_position(ScrollPosition scroll_position) { scroll_position_ = scroll_position; }

  // Stage the visible part of the pad, as set with set_scroll_position, to the virtual screen.
  // The outer window is staged first when its border changed.
  // The first call builds the pad (see build_pad).
  void stage();

  // Set the scroll position to `scroll_position` and stage, as above.
  void stage(ScrollPosition scroll_position)
  {
    set_scroll_position(scroll_position);
    stage();
  }

  // Return the screen position of the cursor of the pad, as shown by the last stage().
  //
  // Returns nothing if the pad was not staged since it was last built, or if its cursor is outside of the part
  // of the pad that was shown.
  std::optional<Position> cursor_screen_position() const;

#if 0   // This application shouldn't call prefresh: all `stage`-ing and subsequent separate `doupdate` must be done by the frame_timer_.
  void prefresh(ScrollPosition scroll_position = ScrollPosition::begin)
  {
    stage(scroll_position);
    Context::doupdate();
  }
#endif

 protected:
  // Regenerate the grapheme surface from the current content, fitted to the viewport width, without changing the height
  // of the window; for windows whose height is dictated by the layout.
  void generate_surface(bool has_cursor, bool blank_line_between_block_rows)
  {
    has_cursor_ = has_cursor;
    columns_t const viewport_width = data_.window_width_ - border_.margin().width();
    generate_grapheme_surface(viewport_width, blank_line_between_block_rows);
    last_line_is_full_ = fitted_horizontal_layouts_.width_last_line() == viewport_width;
  }

  // Return the height (margin included) that the window prefers for the grapheme surface of the last generate_surface
  // call: the content rows (at least one), plus a row for the cursor if needed, capped to config::max_composer_viewport_height,
  // plus the margin.
  //
  // generate uses this as the new window height. A layout may give the window a different height (see TuiWindowPad::regenerate).
  uint32_t preferred_window_height() const
  {
    // Clipped content height.
    uint32_t viewport_height = std::min(std::max(1U, content_rows_), config::max_composer_viewport_height);

    // Make room for the cursor if the last line spans the full width and the viewport can grow.
    if (has_cursor_ && last_line_is_full_ && viewport_height < config::max_composer_viewport_height)
      ++viewport_height;

    return viewport_height + border_.margin().height();
  }

  // (Re)create the ncurses pad from the grapheme surface of the last generate or generate_surface call,
  // and give it the background of the outer window.
  //
  // The new pad has the ncurses defaults, for example leaveok false.
  void build_pad();

 public:
  // Only TuiWindowPad::regenerate may call this function: it follows it with generate_surface and TuiWindowPad::place.
  //
  // Change the width of the window to `window_width` the next time generate_surface is called.
  //
  // That call must be followed by a call to TuiWindowPad::place, which resizes the outer window (with set_height) and
  // tells the window manager about it. Never resize the outer window after changing the width without first generating
  // the grapheme surface for the new width.
  void set_window_width(utils::Badge<TuiWindowPad>, columns_t window_width) { data_.window_width_ = window_width; }

 private:
  // Stage the pad starting with `pad_row`. Called by stage.
  void stage_from_pad_row(uint32_t pad_row);

  AVA_DEBUG_PRINT_MEMBERS_ON
};

} // namespace ava::tui::terminal

#pragma once

#include "Context.h"
#include "Pad.h"
#include "WindowBorder.h"
#include "ava/tui/config.h"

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

 public:
  WindowPad(columns_t window_width, Position window_bottom_left, Rendition rendition, Border border);

  // Regenerate the grapheme surface from the current content and let the height of the window follow from it,
  // up to config::max_composer_viewport_height viewport rows. The first call creates the outer window.
  //
  // Call build_pad afterwards (or let the next stage do that, the first time) to update the ncurses pad itself.
  void generate(bool has_cursor, bool blank_line_between_block_rows)
  {
    generate_surface(has_cursor, blank_line_between_block_rows);
    set_height(content_window_height());
  }

  // Return the height (margin included) that the window needs to show the grapheme surface of the last generate_surface
  // call, at most config::max_composer_viewport_height viewport rows, plus a row for the cursor if needed.
  uint32_t content_window_height() const
  {
    uint32_t window_height = std::min(std::max(1U, content_rows_), config::max_composer_viewport_height) + border_.margin().height();

    // Make room for the cursor if the last line spans the full width and the window can grow.
    if (has_cursor_ && last_line_is_full_ && window_height < config::max_composer_viewport_height)
      ++window_height;

    return window_height;
  }

  // Regenerate the grapheme surface from the current content, fitted to the viewport width, without changing the height
  // of the window; for windows whose height is dictated by the layout.
  void generate_surface(bool has_cursor, bool blank_line_between_block_rows)
  {
    has_cursor_ = has_cursor;
    columns_t const viewport_width = data_.window_width_ - border_.margin().width();
    generate_grapheme_surface(viewport_width, blank_line_between_block_rows);
    last_line_is_full_ = fitted_horizontal_layouts_.width_last_line() == viewport_width;
  }

  // (Re)create the ncurses pad from the grapheme surface of the last generate or generate_surface call,
  // and give it the background of the outer window.
  //
  // The new pad has the ncurses defaults, for example leaveok false.
  void build_pad();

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

  void prefresh(ScrollPosition scroll_position = ScrollPosition::begin)
  {
    stage(scroll_position);
    Context::doupdate();
  }

 private:
  // Stage the pad starting with `pad_row`. Called by stage.
  void stage_from_pad_row(uint32_t pad_row);

  AVA_DEBUG_PRINT_MEMBERS_ON
};

} // namespace ava::tui::terminal

#include "sys.h"
#include "TuiWindowPad.h"

#include <limits>
#include <utility>
#include "debug.h"

namespace ava::tui {

TuiWindowPad::TuiWindowPad(TuiWindowManager& manager, TuiWindowPlacement placement, std::optional<int> modal_priority, terminal::columns_t window_width,
                           terminal::Position window_bottom_left, terminal::Rendition rendition, terminal::Border border)
    : TuiWindowBase(manager, placement, modal_priority), terminal::WindowPad(window_width, window_bottom_left, rendition, border)
{
  // This window can get the focus, and hence have its input_window() read from, before its first frame.
  // Use a placeholder until regenerate builds the real pad.
  pad_ = terminal::BasicWindow::newpad({1, 1});
  pad_.keypad(true);
#if CW_DEBUG
  pad_.reset_initialized();
#endif
}

void TuiWindowPad::place(terminal::Position window_bottom_left, uint32_t window_height)
{
  // A layout typically places every window each time: do nothing (in particular, do not erase the border) if nothing changed.
  terminal::Rectangle const new_rectangle{window_bottom_left - terminal::PositionOffset{window_height, 0}, {window_height, data_.window_width_}};
  if (is_placed() && new_rectangle == outer_rectangle())
    return;
  set_height(window_height, window_bottom_left);
  sync_outer_rectangle();
  // set_height erased and moved the outer window: stage it, and the pad viewport at its new place.
  need_border_stage_ = true;
  mark_needs_stage();
}

void TuiWindowPad::regenerate(bool has_cursor, bool blank_line_between_block_rows)
{
  std::optional<terminal::Rectangle> const pending_rectangle = std::exchange(pending_rectangle_, std::nullopt);
  if (pending_rectangle)
    set_window_width({}, pending_rectangle->size().width());
  // The preferred height that the last layout of the column of this window used.
  uint32_t const previous_preferred_height = preferred_height();
  generate_surface(has_cursor, blank_line_between_block_rows);
  if (is_in_column() && preferred_height() != previous_preferred_height)
    preferred_height_changed();
  if (pending_rectangle)
  {
    uint32_t const height = pending_rectangle->size().height();
    place(pending_rectangle->top_left() + terminal::PositionOffset{height, 0}, height);
  }
  else if (!is_in_column())
    place(data_.window_bottom_left_, preferred_height());
  build_pad();
  // This is a new ncurses pad, which does not have this set: see stage.
  pad_.leaveok(true);
}

void TuiWindowPad::move_to(terminal::Position outer_top_left)
{
  uint32_t const height = outer_rectangle().size().height();
  place(outer_top_left + terminal::PositionOffset{height, 0}, height);
}

void TuiWindowPad::resize_to(terminal::Rectangle outer_rectangle)
{
  uint32_t const height = outer_rectangle.size().height();
  if (is_placed() && outer_rectangle.size().width() == data_.window_width_ && height - border().margin().height() <= pad_viewport_capacity())
  {
    place(outer_rectangle.top_left() + terminal::PositionOffset{height, 0}, height);
    return;
  }
  // The width of the pad must follow the width of the window (see WindowPad::set_window_width).
  pending_rectangle_ = outer_rectangle;
  mark_content_dirty();
}

void TuiWindowPad::scroll_to(terminal::ScrollPosition scroll_position)
{
  set_scroll_position(scroll_position);
  mark_needs_stage();
}

void TuiWindowPad::sync_outer_rectangle()
{
  if (is_placed())
    outer_rectangle_changed({outer_window_.getbegyx(), outer_window_.getmaxyx()});
}

uint32_t TuiWindowPad::minimum_height() const
{
  // A pad scrolls, so all its content stays reachable at any height.
  return border().margin().height() + 1;
}

uint32_t TuiWindowPad::preferred_height() const
{
  return preferred_window_height(maximum_height());
}

uint32_t TuiWindowPad::maximum_height() const
{
  return std::numeric_limits<uint32_t>::max();
}

void TuiWindowPad::stage()
{
  // Call regenerate (not WindowPad::generate) to build the pad, and do not call leaveok(false) on it:
  // staging a window may not set the position of the terminal cursor.
  ASSERT(pad_.is_leaveok());
  // Do not call leaveok(false) on the outer window of a TuiWindowPad: staging a window may not set the position of the terminal cursor.
  ASSERT(outer_window_.is_leaveok());
  // WindowPad::stage stages the outer window first when need_border_stage_ is set.
  terminal::WindowPad::stage();
}

// The cursor of a pad is a position in the pad, which has no screen position of its own: the last stage decided which
// part of the pad is shown. When the cursor is outside of that part, ncurses is told to leave the terminal cursor alone.
void TuiWindowPad::stage_cursor()
{
  if (std::optional<terminal::Position> const cursor = cursor_screen_position())
    terminal::Context::setsyx(*cursor);
  else
    terminal::Context::setsyx();
}

void TuiWindowPad::touch()
{
  outer_window_.touchwin();
  need_border_stage_ = true;
  pad_.touchwin();
}

} // namespace ava::tui

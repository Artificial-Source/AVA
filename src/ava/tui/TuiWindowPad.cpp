#include "sys.h"
#include "TuiWindowPad.h"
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

void TuiWindowPad::place(uint32_t window_height, terminal::Position window_bottom_left)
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
  std::optional<TuiStackSlot> const& slot = stack_slot();
  if (slot)
    set_window_width({}, slot->width);
  generate_surface(has_cursor, blank_line_between_block_rows);
  if (slot)
    place(slot->fill ? slot->available_height : std::min(preferred_window_height(), slot->available_height), slot->bottom_left);
  else
    place(preferred_window_height(), data_.window_bottom_left_);
  build_pad();
  // This is a new ncurses pad, which does not have this set: see stage.
  pad_.leaveok(true);
}

void TuiWindowPad::move_to_slot()
{
  // The manager only calls this for a window in a column.
  TuiStackSlot const& slot = *stack_slot();
  place(slot.fill ? slot.available_height : std::min(preferred_window_height(), slot.available_height), slot.bottom_left);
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

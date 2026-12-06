#include "sys.h"
#include "TuiWindowPad.h"

namespace ava::tui {

TuiWindowPad::TuiWindowPad(TuiWindowManager& manager, TuiWindowPlacement placement, std::optional<int> modal_priority, terminal::columns_t window_width,
                           terminal::Position window_bottom_left, terminal::Rendition rendition, terminal::Border border)
    : TuiWindowBase(manager, placement, modal_priority), terminal::WindowPad(window_width, window_bottom_left, rendition, border)
{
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
  // The pad is (re)built by build_pad, which forgets leaveok: set it every time.
  if (!pad_.is_initialized())
    build_pad();
  pad_.leaveok(!has_focus());
  // WindowPad::stage stages the outer window first when need_border_stage_ is set.
  terminal::WindowPad::stage();
}

void TuiWindowPad::touch()
{
  outer_window_.touchwin();
  need_border_stage_ = true;
  if (pad_.is_initialized())
    pad_.touchwin();
}

} // namespace ava::tui

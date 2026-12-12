#include "sys.h"
#include "WindowPad.h"

namespace ava::tui::terminal {

WindowPad::WindowPad(columns_t window_width, Position window_bottom_left, Rendition rendition, Border border)
    : WindowBorder(window_width, window_bottom_left, rendition, border)
{
}

WindowPad::WindowPad(Rendition rendition, Border border) : WindowBorder(rendition, border)
{
}

void WindowPad::build_pad()
{
  // Construct the ncurses pad and write the grapheme clusters to it.
  // stage_from_pad_row may skip one row to make room for the cursor; the pad needs one row more than the viewport for that.
  uint32_t const viewport_height = is_created() ? outer_window_.getmaxyx().height() - border_.margin().height() : 0;
  build(viewport_height + 1);
  // The new pad was not staged yet.
  staged_pad_row_.reset();
  pad_.keypad(true);
  pad_.set_background(outer_window_.get_background(), false);
}

uint32_t WindowPad::pad_viewport_capacity() const
{
  // See build_pad.
  return dimension().height() - 1;
}

void WindowPad::stage_from_pad_row(uint32_t pad_row)
{
  DoutEntering(dc::terminal, "WindowPad::stage_from_pad_row(" << pad_row << ")");

  // pad_row must be a valid row, or point to one beyond the last content row.
  ASSERT(pad_row <= content_rows_);
  // Call build_pad before calling stage.
  ASSERT(pad_.is_initialized());

  Margin const margin{border_.margin()};
  Position const pos = outer_window_.getbegyx() + margin;
  Dimension const viewport_size = outer_window_.getmaxyx() - border_.margin();

  // 0: ╳ row 0             ⎤
  // 1: ╳ row 1             ⎥
  // 2: ╳                   ⎥- content_rows_ = 8
  // 3: ╳                   ⎥
  // 4: ╳╳╳viewport:╳╳╳╳╳╳╳╳⎥╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳
  // 5: ╳pad_row: text      ⎥                     ⎤  pad_row = 5
  // 6: ╳pad_row+1: text    ⎥                     ⎥
  // 7: ╳pad_row+2: text    ⎦                     ⎥- viewport_size.height()
  // 8: ╳             <empty line>                ⎦
  // 9: ╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳
  //
  bool const empty_line_available = content_rows_ - pad_row > viewport_size.height();

  // Make room for the cursor if the last line spans the full width.
  if (has_cursor_ && last_line_is_full_ && !empty_line_available)
    ++pad_row;

  if (need_border_stage_)
  {
    outer_window_.stage();
    need_border_stage_ = false;
  }

  pad_.pnoutrefresh({}, {pad_row, 0}, pos, viewport_size);
  staged_pad_row_ = pad_row;
}

// The viewport is taken from the current outer window: the window is never moved or resized without being staged again.
std::optional<Position> WindowPad::cursor_screen_position() const
{
  if (!staged_pad_row_)
    return std::nullopt;
  Position const viewport_top_left = outer_window_.getbegyx() + border_.margin();
  Dimension const viewport_size = outer_window_.getmaxyx() - border_.margin();
  Position const cursor = pad_.getyx();
  // Unsigned arithmetic: a cursor above the shown part wraps around to a large row.
  uint32_t const viewport_row = cursor.row() - *staged_pad_row_;
  if (viewport_row >= viewport_size.height() || cursor.col() >= viewport_size.width())
    return std::nullopt;
  return Position{viewport_top_left.row() + viewport_row, viewport_top_left.col() + cursor.col()};
}

void WindowPad::stage()
{
  // Call generate, or generate_surface followed by set_height (TuiWindowPad::place for a TuiWindowPad), before calling this function.
  ASSERT(outer_window_.is_initialized());

  uint32_t const viewport_height = outer_window_.getmaxyx().height() - border_.margin().height();
  uint32_t const content_rows = Pad::content_rows();
  ScrollPosition const scroll_position = content_rows < viewport_height ? ScrollPosition::begin : scroll_position_;

  // We always start appending from the top-left.
  if (scroll_position == ScrollPosition::begin)
    stage_from_pad_row(0);
  else
    stage_from_pad_row(content_rows - viewport_height);
}

} // namespace ava::tui::terminal

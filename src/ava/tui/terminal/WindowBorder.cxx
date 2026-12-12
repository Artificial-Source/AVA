#include "sys.h"
#include "WindowBorder.h"

#include <algorithm>
#include "debug.h"

namespace ava::tui::terminal {

WindowBorder::WindowBorder(Dimension size, Position pos, Rendition rendition, Border const& border) : outer_window_(size, pos), border_(border), created_(true)
{
  // Clear the everything with the rendition that was passed to the border, including the writable area (inner window) before drawing the border.
  outer_window_.set_background(rendition);

  if (has_margin())
    draw_border();
}

WindowBorder::WindowBorder(uint32_t window_width, Position window_bottom_left, Rendition rendition, Border const& border)
    : data_(window_width, window_bottom_left, rendition), border_(border)
{
}

WindowBorder::WindowBorder(Rendition rendition, Border const& border) : data_(0, {}, rendition), border_(border)
{
}

void WindowBorder::draw_border()
{
  // Do not call this function on a window with an empty margin.
  ASSERT(has_margin());
  outer_window_.set_border(border_);
  need_border_stage_ = true;
}

void WindowBorder::set_height(uint32_t window_height)
{
  set_height(window_height, data_.window_bottom_left_);
}

void WindowBorder::set_height(uint32_t window_height, Position window_bottom_left)
{
  // Set the width (for example with WindowPad::set_window_width) of a WindowBorder that was constructed without one, before calling set_height.
  ASSERT(data_.window_width_ != 0);
  data_.window_bottom_left_ = window_bottom_left;
  Dimension const new_size(window_height, data_.window_width_);
  Position const top_left = window_bottom_left - PositionOffset{window_height, 0};

  if (!is_created())
  {
    outer_window_.initialize(new_size, top_left);
    created_ = true;
    outer_window_.set_background(data_.rendition_);
  }
  else
  {
    Dimension const old_size = outer_window_.getmaxyx();
    // mvwin fails when the window would (partially) end up off the screen. Moving the window while it has the smaller
    // of the old and new height and width avoids that: shrink first, then move, then grow.
    Dimension const smallest(std::min(new_size.height(), old_size.height()), std::min(new_size.width(), old_size.width()));
    if (smallest != old_size)
      outer_window_.resize(smallest);
    outer_window_.mvwin(top_left);
    if (smallest != new_size)
      outer_window_.resize(new_size);
    // Remove the old border, which might now be in the middle of the window. This only erases the margin and background,
    // because the writable area of a window that uses this constructor is a separate ncurses window (e.g. the pad of WindowPad).
    outer_window_.erase();
  }

  if (has_margin())
    draw_border();
}

void WindowBorder::change_lhs_border_color_pair(ColorPair lhs_border_color_pair)
{
  border_.set_color(Box::pos_to_index(Box::tl), lhs_border_color_pair);
  border_.set_color(Box::pos_to_index(Box::ls), lhs_border_color_pair);
  border_.set_color(Box::pos_to_index(Box::bl), lhs_border_color_pair);

  // If the window wasn't initialized yet then it wasn't drawn yet either; we therefore also do not need a redraw. Just changed the colors above is sufficient.
  if (is_created())
    draw_border();
}

} // namespace ava::tui::terminal

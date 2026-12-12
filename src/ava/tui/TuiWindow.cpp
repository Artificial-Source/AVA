#include "sys.h"
#include "TuiWindow.h"
#include "ava/tui/terminal/Context.h"
#include "ava/core/Application.h"

#include "debug.h"

namespace ava::tui {

TuiWindow::TuiWindow(TuiWindowManager& manager, TuiWindowPlacement placement, std::optional<int> modal_priority, terminal::Dimension size,
                     terminal::Position pos, terminal::Rendition rendition, terminal::Border const& border)
    : TuiWindowBase(manager, placement, modal_priority), terminal::Window(size, pos, rendition, border), window_height_(size.height())
{
  outer_rectangle_changed({pos, size});
  // The writable area of a window with a margin is a derived window, which does not have the following set.
  terminal::InnerWindow::keypad(true);          // See input_window.
  terminal::InnerWindow::leaveok(true);         // See stage.
}

TuiWindow::TuiWindow(TuiWindowManager& manager, TuiWindowPlacement placement, std::optional<int> modal_priority, terminal::Rendition rendition,
                     terminal::Border const& border)
    : TuiWindowBase(manager, placement, modal_priority), terminal::Window(rendition, border), window_height_(0)
{
  // This window can get the focus, and hence have its input_window() read from, before its first frame.
  // Use a placeholder until resize_to creates the real windows; a pad, because ncurses does not refresh a pad that input is read from.
  terminal::InnerWindow::operator=(terminal::BasicWindow::newpad({1, 1}));
  terminal::InnerWindow::keypad(true);
}

void TuiWindow::place(terminal::Position outer_top_left)
{
  // A layout typically places every window each time: do nothing if the window does not move.
  if (outer_rectangle().top_left() == outer_top_left)
    return;
  terminal::Window::relocate(outer_top_left);
  outer_rectangle_changed({outer_top_left, outer_window().getmaxyx()});
  // mvwin touched both ncurses windows already, but the border must also be staged at its new place.
  need_border_stage_ = has_margin();
  mark_needs_stage();
}

uint32_t TuiWindow::minimum_height() const
{
  // A TuiWindow that was constructed without a size must override minimum_height and preferred_height.
  ASSERT(window_height_ != 0);
  return window_height_;
}

uint32_t TuiWindow::preferred_height() const
{
  // A TuiWindow that was constructed without a size must override minimum_height and preferred_height.
  ASSERT(window_height_ != 0);
  return window_height_;
}

// The rectangle is applied with resize_to even if it did not change: after a resize of the terminal ncurses might have
// changed the ncurses windows, and the first time there are no ncurses windows yet.
void TuiWindow::place_in_terminal()
{
  terminal::Dimension const terminal_size = core::Application::instance().terminal_context().size();
  terminal::Dimension const size{preferred_height(), calculate_width(terminal_size)};
  resize_to({calculate_top_left(terminal_size, size), size});
}

void TuiWindow::stage()
{
  // Do not call leaveok(false) on the writable area of a TuiWindow: staging a window may not set the position of the terminal cursor.
  ASSERT(terminal::InnerWindow::is_leaveok());
  // Do not call leaveok(false) on the outer window of a TuiWindow: staging a window may not set the position of the terminal cursor.
  ASSERT(outer_window().is_leaveok());
  terminal::Window::stage();
}

// The writable area is either the window itself or a window derived from the outer window; in both cases
// getbegyx returns its screen position, so the cursor of the virtual screen is its cursor plus that position.
void TuiWindow::stage_cursor()
{
  terminal::InnerWindow const& writable_area = *this;
  terminal::Position const cursor = writable_area.getyx();
  terminal::Context::setsyx(writable_area.getbegyx() + terminal::PositionOffset{cursor.row(), cursor.col()});
}

// The content of a TuiWindow is drawn into its fixed-size ncurses window, so a new size means drawing everything again:
// simply use new ncurses window(s).
void TuiWindow::resize_to(terminal::Rectangle outer_rectangle)
{
  terminal::Window::recreate(outer_rectangle.size(), outer_rectangle.top_left());
  // The new writable area does not have the following set.
  terminal::InnerWindow::keypad(true);          // See input_window.
  terminal::InnerWindow::leaveok(true);         // See stage.
  outer_rectangle_changed(outer_rectangle);
  // That was all that is required with regard to the terminal resize.
  force_placement_ = false;
  mark_content_dirty();
}

void TuiWindow::touch()
{
  if (has_margin())
  {
    // The outer window contains the border, which must be staged again too.
    outer_window_.touchwin();
    need_border_stage_ = true;
  }
  terminal::InnerWindow::touchwin();
}

} // namespace ava::tui

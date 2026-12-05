#include "sys.h"
#include "TuiWindow.h"

namespace ava::tui {

TuiWindow::TuiWindow(TuiWindowManager& manager, TuiWindowPlacement placement, std::optional<int> modal_priority, terminal::Dimension size,
                     terminal::Position pos, terminal::Rendition rendition, terminal::Border const& border)
    : TuiWindowBase(manager, placement, modal_priority), terminal::Window(size, pos, rendition, border)
{
  outer_rectangle_changed({pos, size});
}

void TuiWindow::place(terminal::Position outer_top_left)
{
  // A layout typically places every window each time: do nothing if the window does not move.
  terminal::Position const current = outer_rectangle().top_left();
  if (current.row() == outer_top_left.row() && current.col() == outer_top_left.col())
    return;
  terminal::Window::relocate(outer_top_left);
  outer_rectangle_changed({outer_top_left, outer_window().getmaxyx()});
  // mvwin touched both ncurses windows already, but the border must also be staged at its new place.
  need_border_stage_ = has_margin();
  mark_needs_stage();
}

void TuiWindow::stage()
{
  terminal::InnerWindow::leaveok(!has_focus());
  terminal::Window::stage();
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

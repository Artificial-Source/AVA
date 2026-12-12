#pragma once

#include "WindowBorder.h"

namespace ava::tui::terminal {

using InnerWindow = BasicWindow;        // The writable area inside the margin.

// Own an ncurses window whose inherited BasicWindow interface addresses only the writable area inside an immutable border margin.
//
// A non-empty margin creates a derived ncurses window for the inherited interface and retains its parent as `outer_window()`.
// An empty margin creates no derived window: the inherited BasicWindow is the sole ncurses handle and is also returned by
// `outer_window()`. Margins must leave at least one writable row and column; an oversized margin is a programming error rather
// than being clamped.
//
// Window always creates and owns a new ncurses window. It cannot wrap `stdscr` or another ncurses-owned WINDOW; use BasicWindow
// directly for those handles. Window is deliberately immovable because replacing either of its related handles would have to
// destroy the derived window before its parent.
class Window : public InnerWindow, public WindowBorder
{
 public:
  Window(Dimension size, Position pos, Rendition rendition, Border const& border = {});

  // Construct a Window without ncurses windows, for a window whose size and position are not known yet; `rendition` and
  // `border` as above. Call recreate to create the ncurses windows; until then nothing may be drawn into this Window.
  Window(Rendition rendition, Border const& border = {});

  // Stage the writable area, staging the outer window first when its border was (re)drawn.
  //
  // Nothing is sent to the terminal until the next `Context::doupdate`.
  void stage();

  // Refresh the writable area, staging a newly drawn outer border first when necessary.
  void refresh();

  // Move this Window so that the top-left cell of its outer window (margin included) is at screen position `outer_top_left`.
  //
  // Contents and dimensions do not change. The whole window must remain on the screen.
  // Unlike a bare mvwin on the outer window, this also moves the derived writable area, which ncurses does not move along with its parent.
  void relocate(Position outer_top_left);

  // Destroy the derived writable-area handle before destroying its margin-inclusive parent.
  ~Window();

 protected:
  // (Re)create the ncurses window(s) with outer dimension `size` at screen position `outer_top_left`.
  //
  // For a Window that was constructed without a size this creates the ncurses windows for the first time, with the
  // rendition that was passed to the constructor as background. Otherwise this replaces them; this is not a resize:
  // the content is lost and the new windows get the background of the old ones.
  // In both cases the border is (re)drawn and the caller must draw the content (again). The margin must leave at least
  // one writable row and column of `size`. The new writable area has the ncurses defaults; for example keypad and leaveok
  // must be set again if needed.
  void recreate(Dimension size, Position outer_top_left);

 public:
  // Accessors.

  BasicWindow const& outer_window() const;
  BasicWindow& outer_window();

#ifdef CWDEBUG
  void print_on(std::ostream& os) const
  {
    os << "{";
    InnerWindow::print_members(os, "InnerWindow:{");
    os << "}, ";
    WindowBorder::print_members(os, "WindowBorder:{");
    os << "}}";
  }
#endif

  // We have a custrom print_on.
  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT
};

} // namespace ava::tui::terminal

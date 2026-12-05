#include "sys.h"
#include "Application.h"
#include "terminal/Context.h"
#include "terminal/Window.h"

#include <iostream>
#include <string>

namespace terminal = ava::tui::terminal;

namespace {

// Outer height of the docked window: three interior rows plus a one-row border at the top and the bottom.
constexpr uint32_t dock_height = 5;
// The composer is at the bottom of the screen and grows upwards by `growth` rows, pushing the docked window up.
constexpr uint32_t composer_small_height = 3;
constexpr uint32_t composer_large_height = 6;
constexpr uint32_t growth = composer_large_height - composer_small_height;
// Column of the left border of the docked window.
constexpr uint32_t dock_left = 2;
constexpr terminal::Margin dock_margin{.top = 1, .bottom = 1, .left = 1, .right = 1};

// Clear `window` and fill each of its rows with `label` followed by the row number.
void fill(terminal::BasicWindow& window, std::string const& label)
{
  window.erase();
  uint32_t const rows = window.getmaxyx().height();
  for (uint32_t row = 0; row < rows; ++row)
    window.addstr(terminal::Position{row, 1}, (label + " " + std::to_string(row)).c_str());
}

// Replace the text of the one-row caption window and stage it.
void show_caption(terminal::BasicWindow& caption, char const* text)
{
  caption.erase();
  caption.addstr(terminal::Position{0, 1}, text);
  caption.stage();
}

// Touch and stage both ncurses windows of `dock`: first the outer window (border and margin), then the derived inner window.
void stage_dock(terminal::Window& dock)
{
  dock.outer_window().touchwin();
  dock.outer_window().stage();
  dock.touchwin();
  dock.stage();
}

} // namespace

/// Visually test whether moving a terminal::Window with a margin (an outer window plus a derwin inner window) only needs a re-stage.
///
/// The screen shows, from top to bottom: a caption row, a "transcript", a docked terminal::Window with a border, and a "composer".
/// The composer then grows upwards by `growth` rows, and the docked window is moved up by the same amount with mvwin.
/// Only the composer and the docked window are staged again: stdscr and the transcript are not, as if they did not change
/// (in AVA the transcript would shrink; here the docked window is simply staged over its bottom rows).
///
/// Four variants exist, each preceded by a reset that restores and re-stages everything (A is currently disabled):
/// A: only the outer window is moved; both the outer and the inner window are touched and staged.
/// B: the outer window is moved and the inner window is moved to the same place relative to it; both are touched and staged.
/// C: only the outer window is moved, and only the outer window is touched and staged (the inner window shares its cells).
/// D: like B, but without touchwin: shows whether mvwin touches the moved window itself.
///
/// The terminal must be at least 20 rows and 100 columns (the width of the captions).
int main()
{
  Application application("linux11-move-window");
  application.initialize_terminal_context();
  terminal::Context& terminal_context = application.terminal_context();

  uint32_t const rows = terminal_context.rows();
  uint32_t const cols = terminal_context.cols();
  if (rows < 20 || cols < 100)
  {
    std::cerr << "linux11-move-window: the terminal must be at least 20x100, it is " << rows << "x" << cols << '\n';
    return 1;
  }

  terminal_context.set_cursor_visible(false);

  constexpr terminal::Color tui_background = 0x0a0a0a;
  terminal_context.stdscr().set_background(terminal_context.create_color_pair({}, tui_background));

  terminal::BasicWindow caption({1, cols}, {0, 0});
  caption.set_background(terminal_context.create_color_pair(0x000000, 0xc0c0c0));

  uint32_t const dock_top = rows - composer_small_height - dock_height;
  uint32_t const moved_dock_top = dock_top - growth;

  // The transcript fills everything between the caption and the docked window.
  terminal::BasicWindow transcript({dock_top - 1, cols}, {1, 0});
  transcript.set_background(terminal_context.create_color_pair(0x808080, 0x1a1a2e));
  fill(transcript, "transcript line");

  terminal::BasicWindow composer({composer_small_height, cols}, {rows - composer_small_height, 0});
  composer.set_background(terminal_context.create_color_pair(0xeeeeee, 0x1e3a1e));
  fill(composer, "composer row");

  terminal::Rendition const dock_rendition(terminal_context.create_color_pair(0xffffff, 0x3a1e1e));
  terminal::Window dock({dock_height, cols - 2 * dock_left}, {dock_top, dock_left}, dock_rendition,
                        terminal::Border{dock_margin, terminal_context.create_color_pair(0xffff00, 0x3a1e1e)});
  dock.addstr(terminal::Position{0, 0}, "inner row 0: this text must stay inside the yellow border.");
  dock.addstr(terminal::Position{1, 0}, "inner row 1: it is written to the derwin inner window.");
  dock.addstr(terminal::Position{2, 0}, "inner row 2: and must never show up anywhere else.");

  // Draw stdscr exactly once.
  terminal_context.stdscr().stage();

  // Set when variant B moved the inner window of `dock` by itself.
  bool inner_moved = false;

  // Put every window back at its initial place and size, and touch and stage everything except stdscr.
  auto reset = [&](char const* text) {
    // Shrink from the top: resize first and then move down (see grow_composer).
    composer.resize({composer_small_height, cols});
    composer.mvwin({rows - composer_small_height, 0});
    fill(composer, "composer row");
    dock.outer_window().mvwin({dock_top, dock_left});
    if (inner_moved)
    {
      dock.mvwin(terminal::Position{dock_top, dock_left} + dock_margin);
      inner_moved = false;
    }
    show_caption(caption, text);
    transcript.touchwin();
    transcript.stage();
    composer.touchwin();
    composer.stage();
    stage_dock(dock);
    terminal_context.doupdate();
    terminal_context.get_wch();
  };

  // Grow the composer upwards. Move it up first and then resize it, because mvwin fails if the window would end up
  // (partially) off the screen. Its contents change, so it is filled again before it is staged.
  auto grow_composer = [&]() {
    composer.mvwin({rows - composer_large_height, 0});
    composer.resize({composer_large_height, cols});
    fill(composer, "composer row");
    composer.stage();
  };

#if 0
  reset("Initial layout. Press a key: variant A, move only the outer window up by 3, then stage outer and inner.");

  // Variant A.
  grow_composer();
  dock.outer_window().mvwin({moved_dock_top, dock_left});
  show_caption(caption, "A: outer moved, inner not. Is the inner text inside the border, or also below it? Press a key to reset.");
  stage_dock(dock);
  terminal_context.doupdate();
  terminal_context.get_wch();
#endif

  reset("Reset. Press a key: variant B, move the outer window up by 3 AND the inner window, then stage both.");

  // Variant B.
  grow_composer();
  dock.outer_window().mvwin({moved_dock_top, dock_left});
  dock.mvwin(terminal::Position{moved_dock_top, dock_left} + dock_margin);
  inner_moved = true;
  show_caption(caption, "B: outer and inner moved. The text should be inside the border, nothing below it. Press a key to reset.");
  stage_dock(dock);
  terminal_context.doupdate();
  terminal_context.get_wch();

  reset("Reset. Press a key: variant C, move only the outer window up by 3 and stage only the outer window.");

  // Variant C.
  grow_composer();
  dock.outer_window().mvwin({moved_dock_top, dock_left});
  dock.outer_window().touchwin();
  dock.outer_window().stage();
  show_caption(caption, "C: only outer moved and staged. Does the inner text follow (shared cells)? Press a key to reset.");
  terminal_context.doupdate();
  terminal_context.get_wch();

  reset("Reset. Press a key: variant D, like B (move outer and inner) but stage both WITHOUT calling touchwin.");

  // Variant D: does mvwin touch the window itself? If it does not, stage copies nothing and the docked window stays
  // at its old place on the screen, apart from the composer that grew over it.
  grow_composer();
  dock.outer_window().mvwin({moved_dock_top, dock_left});
  dock.mvwin(terminal::Position{moved_dock_top, dock_left} + dock_margin);
  inner_moved = true;
  show_caption(caption, "D: moved without touchwin. Identical to B? Then mvwin touches the window itself. Press a key to exit.");
  dock.outer_window().stage();
  dock.stage();
  terminal_context.doupdate();
  terminal_context.get_wch();
}

#include "sys.h"
#include "Application.h"
#include "ComposerArea.h"
#include "TuiWindow.h"
#include "TuiWindowManager.h"
#include "TuiWindowPad.h"
#include "lorem_ipsum_paragraphs.h"
#include "terminal/Context.h"

#include <iostream>

namespace terminal = ava::tui::terminal;
using ava::tui::ComposerArea;
using ava::tui::TuiWindow;
using ava::tui::TuiWindowManager;
using ava::tui::TuiWindowPad;
using ava::tui::TuiWindowPlacement;

namespace {

constexpr terminal::Color tui_background = 0x0a0a0a;
constexpr terminal::Margin screen_margin = ComposerArea::screen_margin;

// The transcript: a tiled pad with lorem ipsum paragraphs, scrolled to its end. Its height is dictated by the layout.
class Transcript final : public TuiWindowPad
{
 public:
  Transcript(TuiWindowManager& manager, terminal::columns_t width, terminal::Position bottom_left, terminal::Rendition rendition)
      : TuiWindowPad(manager, TuiWindowPlacement::Tiled, std::nullopt, width, bottom_left, rendition, terminal::Border{})
  {
    set_scroll_position(terminal::ScrollPosition::end);
  }

  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT

 private:
  // Regenerate the pad at the current width; the layout must have placed this window before (build_pad uses its background).
  void render() override
  {
    generate_surface(false, true);
    build_pad();
  }
};

// A tiled window with a border, docked directly above the composer.
class Dock final : public TuiWindow
{
 public:
  static constexpr uint32_t height = 5;

  Dock(TuiWindowManager& manager, terminal::columns_t width, terminal::Rendition rendition, terminal::ColorPair border_color)
      : TuiWindow(manager, TuiWindowPlacement::Tiled, std::nullopt, {height, width}, {0, screen_margin.left}, rendition,
                  terminal::Border{terminal::Margin{.top = 1, .bottom = 1, .left = 1, .right = 1}, border_color})
  {
  }

  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT

 private:
  void render() override
  {
    erase();
    addstr(terminal::Position{0, 1}, "Docked window (tiled): it moves up when the composer grows, the transcript shrinks.");
    addstr(terminal::Position{1, 1}, "Keys: a = append a paragraph to the composer, d = toggle this dock,");
    addstr(terminal::Position{2, 1}, "      m = toggle the modal overlay, q = quit.");
  }
};

// A centered modal overlay.
class Modal final : public TuiWindow
{
 public:
  static constexpr uint32_t height = 9;
  static constexpr uint32_t width = 56;

  Modal(TuiWindowManager& manager, terminal::Position top_left, terminal::Rendition rendition, terminal::ColorPair border_color)
      : TuiWindow(manager, TuiWindowPlacement::Overlay, 10, {height, width}, top_left, rendition,
                  terminal::Border{terminal::Margin{.top = 1, .bottom = 1, .left = 2, .right = 2}, border_color})
  {
  }

  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT

 private:
  void render() override
  {
    erase();
    addstr(terminal::Position{0, 0}, "Modal overlay.");
    addstr(terminal::Position{2, 0}, "The windows behind me keep being updated:");
    addstr(terminal::Position{3, 0}, "press 'a' or 'd' and see them change behind me.");
    addstr(terminal::Position{5, 0}, "Press m to close me.");
  }
};

// All windows and their manager. The manager is declared first, so that it is destroyed last.
struct Screen
{
  terminal::Context& terminal_context;
  uint32_t const bottom;                // The row below the composer.
  terminal::columns_t const width;      // The width of every tiled window.
  TuiWindowManager manager;
  Transcript transcript;
  ComposerArea composer;
  Dock dock;
  Modal modal;
  int next_paragraph = 0;

  explicit Screen(terminal::Context& context)
      : terminal_context(context),
        bottom(context.rows() - screen_margin.bottom),
        width(context.cols() - screen_margin.width()),
        manager({}, [this]() { relayout(); }),
        transcript(manager, width, {bottom, screen_margin.left}, terminal::Rendition{context.create_color_pair(0xb0b0b0, tui_background)}),
        composer(manager, width, {bottom, screen_margin.left}, 0xeeeeee, 0x1e1e1e, tui_background),
        dock(manager, width, terminal::Rendition{context.create_color_pair(0xffffff, 0x2a1e1e)}, context.create_color_pair(0xffff00, 0x2a1e1e)),
        modal(manager, {(context.rows() - Modal::height) / 2, (context.cols() - Modal::width) / 2},
              terminal::Rendition{context.create_color_pair(0xffffff, 0x1e2a3a)}, context.create_color_pair(0x56b6c2, 0x1e2a3a))
  {
    // Keep the end of the composer content, where its cursor is, in view.
    composer.set_scroll_position(terminal::ScrollPosition::end);
  }

  // Stack the tiled windows bottom-up: the composer (whose height follows from its content), the dock if shown,
  // and give the remaining rows to the transcript.
  void relayout()
  {
    uint32_t top_of_stack = composer.is_placed() ? composer.outer_rectangle().top_left().row() : bottom;
    if (dock.is_shown())
    {
      top_of_stack -= Dock::height;
      dock.place({top_of_stack, screen_margin.left});
    }
    transcript.place(top_of_stack, {top_of_stack, screen_margin.left});
  }

  void append_paragraph_to_composer()
  {
    composer.append(make_lorem_ipsum_paragraph(terminal_context, next_paragraph++ % 10));
    composer.mark_content_dirty();
  }

  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT
};

} // namespace

/// Visually test TuiWindowManager with a transcript, a composer, a docked window and a modal overlay.
///
/// Keys: a appends a paragraph to the composer, which grows (up to its maximum) and pushes the dock and the transcript up;
/// d shows or hides the dock; m shows or hides the modal overlay; q quits.
/// stdscr is drawn exactly once. Every key is followed by one paint_frame.
///
/// The terminal must be at least 32 rows and 70 columns.
int main()
{
  Application application("linux12-window-manager");
  application.initialize_terminal_context();
  terminal::Context& terminal_context = application.terminal_context();

  if (terminal_context.rows() < 32 || terminal_context.cols() < 70)
  {
    uint32_t const rows = terminal_context.rows();
    uint32_t const cols = terminal_context.cols();
    application.terminal_context().stdscr().clear();
    std::cerr << "linux12-window-manager: the terminal must be at least 32x70, it is " << rows << "x" << cols << '\n';
    return 1;
  }

  terminal_context.apply_cursor_settings({terminal::CursorStyle::Block, true});
  terminal_context.stdscr().set_background(terminal_context.create_color_pair({}, tui_background));
  // Draw stdscr exactly once.
  terminal_context.stdscr().stage();

  Screen screen(terminal_context);
  for (int paragraph_number = 0; paragraph_number < 10; ++paragraph_number)
    screen.transcript.append(make_lorem_ipsum_paragraph(terminal_context, paragraph_number));
  screen.append_paragraph_to_composer();

  // The transcript must be placed before its first render (build_pad uses the background of its outer window).
  screen.relayout();
  screen.transcript.mark_content_dirty();
  screen.dock.mark_content_dirty();
  screen.modal.mark_content_dirty();
  screen.transcript.show();
  screen.composer.show();
  screen.dock.show();
  screen.manager.set_default_focus(screen.composer);
  screen.manager.set_wheel_target(screen.transcript);
  screen.manager.paint_frame();

  for (;;)
  {
    int const key = terminal_context.get_wch();
    if (key == 'q')
      break;
    if (key == 'a')
      screen.append_paragraph_to_composer();
    else if (key == 'd')
      screen.dock.is_shown() ? screen.dock.hide() : screen.dock.show();
    else if (key == 'm')
      screen.modal.is_shown() ? screen.modal.hide() : screen.modal.show();
    screen.manager.paint_frame();
  }
}

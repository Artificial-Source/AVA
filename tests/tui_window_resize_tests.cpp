// Check that the windows of a TuiWindowManager keep the right size, position and border after a resize of the terminal,
// and that the manager never reads the cached rectangle of a window while that is not valid.
//
// The scenarios run one after another in a child process, with one ncurses terminal that writes to a temporary file, so that
// nothing is drawn on the terminal that runs this program. The child tells the parent over a pipe when it begins and ends a
// scenario. If a scenario does not end (an ASSERT aborts, it crashes, or it hangs for 30 seconds), the parent reports it and
// starts a new child process that continues with the next scenario; so normally a single child process runs them all.
// Every scenario starts with a blank screen and gives the terminal its start size with resizeterm.
// After that the terminal size is set with resizeterm, followed by TuiWindowManager::terminal_resized, like TuiSession does after SIGWINCH.
// Modal overlays are constructed without a size and place themselves (calculate_width and calculate_top_left): after every
// frame they must be exactly where they would be if they were enabled for the first time in a terminal of that size.
//
// After each frame a scenario checks, for every window that must be visible:
//   - that its cached rectangle (outer_rectangle()) is valid and equal to the expected rectangle,
//   - that its real ncurses (outer) window has that rectangle too,
//   - that its force_placement_ flag was reset, and
//   - for windows that are not covered: that curscr, what was sent to the terminal, shows its border on the edge of that
//     rectangle and its content inside it.
//
// CTest runs all scenarios as ava_tests.tui_window_resize.
//
// Usage: ava_tui_window_resize_tests [-v] [-l] [<scenario prefix>...]
//   -l  list the scenarios with their description.
//   -v  also print the steps of the scenarios that pass.
// Without a prefix all scenarios run. A prefix that is the full name of a scenario selects only that scenario, also if
// it is the prefix of other scenarios. The exit code is 0 iff all selected scenarios passed.
//
// A single scenario that is given by its full name runs in this process, without fork, so that it can be debugged:
//   gdb --args ava_tui_window_resize_tests window_wider
// stops at the ASSERT (otherwise the scenarios run in a child process and the parent reports ABORT).

#include "sys.h"
#include "tests/support/screen_cells.h"
#include "ava/tui/TuiWindow.h"
#include "ava/tui/TuiWindowManager.h"
#include "ava/tui/TuiWindowPad.h"
#include "ava/tui/terminal.h"
#include "ava/tui/terminal/Context.h"
#include "ava/core/Application.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include "debug.h"

namespace {

using ava::tui::InputEvent;
using ava::tui::TuiInputOutcome;
using ava::tui::TuiWindow;
using ava::tui::TuiWindowBase;
using ava::tui::TuiWindowManager;
using ava::tui::TuiWindowPad;
using ava::tui::TuiWindowPlacement;
namespace terminal = ava::tui::terminal;
using terminal::Dimension;
using terminal::Position;
using terminal::Rectangle;

// The preferred height of a window that takes all rows that are left in its column.
constexpr uint32_t all_rows = std::numeric_limits<uint32_t>::max();

// The application object of a child process; the scenarios never run an interactive TUI.
class TestApplication final : public ava::core::Application
{
 public:
  TestApplication() : ava::core::Application(CWDEBUG_ONLY(false)) { }

  [[nodiscard]] std::string_view application_name() const noexcept override { return "ava_tui_window_resize_tests"; }

 private:
  // There is no TuiFrontEnd: the scenarios use a TuiWindowManager of their own.
  ava::tui::TuiFrontEnd& get_tui_frontend() override { AI_NEVER_REACHED }

 public:
  // Can't print ava::core::Application.
  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT
};

//-----------------------------------------------------------------------------
// Reporting. A child process prints to its stdout, which the parent collects.

int s_failures = 0;     // The number of failed checks of the scenario that runs in this process.

// Print the step that a scenario is about to take; after an abort the last printed step tells where it happened.
// The output is flushed (std::endl) because the next step might abort.
void step(std::string const& text)
{
  std::cout << "  step: " << text << std::endl;
}

// Print an observation that is not a failure.
void note(std::string const& text)
{
  std::cout << "  note: " << text << std::endl;
}

// Print a failed check, and count it.
void fail(std::string const& text)
{
  ++s_failures;
  std::cout << "  FAIL: " << text << std::endl;
}

std::string to_string(Rectangle const& rectangle)
{
  return "{" + std::to_string(rectangle.top_left().row()) + ", " + std::to_string(rectangle.top_left().col()) + ", " +
         std::to_string(rectangle.size().height()) + "x" + std::to_string(rectangle.size().width()) + "}";
}

std::string to_string(Position const& position)
{
  return "(" + std::to_string(position.row()) + ", " + std::to_string(position.col()) + ")";
}

// Return a readable description of the character of a screen cell.
std::string describe(wchar_t character)
{
  if (character == L'\0')
    return "nothing (outside of the screen)";
  if (character == L' ')
    return "blank";
  if (character > L' ' && character < 127)
    return std::string("'") + static_cast<char>(character) + "'";
  std::array<char, 16> buffer{};
  std::snprintf(buffer.data(), buffer.size(), "U+%04X", static_cast<unsigned>(character));
  return buffer.data();
}

struct Size
{
  uint32_t rows;
  uint32_t cols;
};

Rectangle rect(uint32_t row, uint32_t col, uint32_t height, uint32_t width)
{
  return {{row, col}, {height, width}};
}

terminal::Rendition plain_rendition()
{
  return terminal::Rendition{terminal::ColorPair{}};
}

// A border of one cell on every side, so that a missing or misplaced edge of a window is visible on the screen.
terminal::Border one_cell_border()
{
  return terminal::Border{terminal::Margin{.top = 1, .bottom = 1, .left = 1, .right = 1}, terminal::ColorPair{}};
}

//-----------------------------------------------------------------------------
// Test windows.

// What the checks need to know of a test window, whatever its kind.
class Probe
{
 private:
  std::string label_;

 public:
  int mouse_events = 0;                         // The number of mouse events that the manager routed to this window.
  std::optional<Position> last_local;           // The window-local position of the last of those.

  explicit Probe(std::string label) : label_(std::move(label)) { }
  virtual ~Probe() = default;

  std::string const& label() const { return label_; }

  // Return the window itself, for calls to the manager.
  virtual TuiWindowBase& base() = 0;
  // Return TuiWindowBase::outer_rectangle_valid_.
  virtual bool rectangle_valid() const = 0;
  // Return TuiWindowBase::force_placement_.
  virtual bool resize_pending() const = 0;
  // Return outer_rectangle(); only call this when rectangle_valid() returns true.
  virtual Rectangle cached_rectangle() const = 0;
  // Return the rectangle of the real (outer) ncurses window, or nothing if that does not exist yet.
  virtual std::optional<Rectangle> real_rectangle() = 0;
  // Return the character that render() fills the writable area with.
  virtual wchar_t fill() const = 0;

  // Not a TuiWindowBase itself.
  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT
};

// Where an overlay is placed in a terminal: the rule that the overlay applies itself (calculate_width and
// calculate_top_left), when it is enabled for the first time and after every resize of the terminal.
struct OverlayLayout
{
  enum Anchor
  {
    centered,           // In the middle of the terminal.
    top,                // In row 2, centered horizontally.
    bottom              // Against the bottom of the terminal, centered horizontally.
  };

  uint32_t height;              // The height of the overlay, margin included.
  uint32_t maximum_width;       // The width of the overlay if the terminal is at least that wide; otherwise the width of the terminal.
  Anchor anchor;

  // Return the width of the overlay in a terminal of `terminal_size`.
  terminal::columns_t width_in(Dimension terminal_size) const { return std::min(maximum_width, terminal_size.width()); }

  // Return the top-left corner of an overlay of `window_size` in a terminal of `terminal_size`.
  Position top_left_in(Dimension terminal_size, Dimension window_size) const
  {
    uint32_t const col = (terminal_size.width() - window_size.width()) / 2;
    switch (anchor)
    {
      case centered:
        return {(terminal_size.height() - window_size.height()) / 2, col};
      case top:
        return {2, col};
      case bottom:
        return {terminal_size.height() - window_size.height(), col};
    }
    AI_NEVER_REACHED
  }

  // Return the rectangle of the overlay in a terminal of `size`: where it must be after the terminal got that size.
  Rectangle rectangle_in(Size size) const
  {
    Dimension const terminal_size{size.rows, size.cols};
    Dimension const window_size{height, width_in(terminal_size)};
    return {top_left_in(terminal_size, window_size), window_size};
  }

  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT
};

// A TuiWindow that fills its writable area with one character. Its height is that of TuiWindow (the height it has).
class Box : public TuiWindow, public Probe
{
 private:
  char fill_;

 protected:
  // Construct an overlay without a size (see OverlayBox).
  Box(TuiWindowManager& manager, std::string label, char fill, int modal_priority)
      : TuiWindow(manager, TuiWindowPlacement::Overlay, modal_priority, plain_rendition(), one_cell_border()), Probe(std::move(label)), fill_(fill)
  {
    mark_content_dirty();
  }

 public:
  Box(TuiWindowManager& manager, std::string label, char fill, Rectangle rectangle, TuiWindowPlacement placement = TuiWindowPlacement::Tiled,
      std::optional<int> modal_priority = std::nullopt)
      : TuiWindow(manager, placement, modal_priority, rectangle.size(), rectangle.top_left(), plain_rendition(), one_cell_border()),
        Probe(std::move(label)),
        fill_(fill)
  {
    mark_content_dirty();
  }

  TuiWindowBase& base() override { return *this; }
  bool rectangle_valid() const override { return outer_rectangle_valid_; }
  bool resize_pending() const override { return force_placement_; }
  Rectangle cached_rectangle() const override { return outer_rectangle(); }
  std::optional<Rectangle> real_rectangle() override
  {
    if (!is_created())
      return std::nullopt;
    return Rectangle{outer_window().getbegyx(), outer_window().getmaxyx()};
  }
  wchar_t fill() const override { return static_cast<wchar_t>(fill_); }

 private:
  void render() override
  {
    terminal::InnerWindow& area = *this;
    area.erase();
    Dimension const size = area.getmaxyx();
    std::string const line(size.width(), fill_);
    // Writing the last cell of the window fails to move the cursor past it, but the cell is written.
    for (uint32_t row = 0; row < size.height(); ++row)
      area.addstr(Position{row, 0}, line.c_str());
  }

  TuiInputOutcome handle_mouse(InputEvent const& UNUSED_ARG(event), std::optional<Position> local) override
  {
    ++mouse_events;
    last_local = local;
    return TuiInputOutcome::Handled;
  }

 public:
  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT
};

// A Box with a fixed minimum and preferred height, which do not depend on the cached rectangle.
class FlexibleBox final : public Box
{
 private:
  uint32_t minimum_height_;
  uint32_t preferred_height_;

 public:
  FlexibleBox(TuiWindowManager& manager, std::string label, char fill, Rectangle rectangle, uint32_t minimum_height, uint32_t preferred_height)
      : Box(manager, std::move(label), fill, rectangle), minimum_height_(minimum_height), preferred_height_(preferred_height)
  {
  }

 private:
  uint32_t minimum_height() const override { return minimum_height_; }
  uint32_t preferred_height() const override { return preferred_height_; }

 public:
  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT
};

// A modal overlay Box, constructed without a size: it places itself with `layout`.
class OverlayBox final : public Box
{
 private:
  OverlayLayout layout_;

 public:
  OverlayBox(TuiWindowManager& manager, std::string label, char fill, OverlayLayout layout, int modal_priority = 10)
      : Box(manager, std::move(label), fill, modal_priority), layout_(layout)
  {
  }

 private:
  uint32_t minimum_height() const override { return layout_.height; }
  uint32_t preferred_height() const override { return layout_.height; }
  terminal::columns_t calculate_width(Dimension terminal_size) const override { return layout_.width_in(terminal_size); }
  Position calculate_top_left(Dimension terminal_size, Dimension window_size) const override { return layout_.top_left_in(terminal_size, window_size); }

 public:
  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT
};

// A TuiWindowPad without content (its writable area is blank).
class TestPad final : public TuiWindowPad, public Probe
{
 private:
  std::optional<uint32_t> preferred_height_;    // If set, the preferred height; otherwise that of TuiWindowPad.
  std::optional<OverlayLayout> layout_;         // Set for a modal overlay pad, which places itself with it.

 public:
  TestPad(TuiWindowManager& manager, std::string label, terminal::columns_t width, Position bottom_left, std::optional<uint32_t> preferred_height,
          TuiWindowPlacement placement = TuiWindowPlacement::Tiled, std::optional<int> modal_priority = std::nullopt)
      : TuiWindowPad(manager, placement, modal_priority, width, bottom_left, plain_rendition(), one_cell_border()),
        Probe(std::move(label)),
        preferred_height_(preferred_height)
  {
    mark_content_dirty();
  }

  // Construct a modal overlay pad without a width and position: it places itself with `layout`; its height is layout.height.
  TestPad(TuiWindowManager& manager, std::string label, OverlayLayout layout, int modal_priority = 10)
      : TuiWindowPad(manager, TuiWindowPlacement::Overlay, modal_priority, plain_rendition(), one_cell_border()),
        Probe(std::move(label)),
        preferred_height_(layout.height),
        layout_(layout)
  {
    mark_content_dirty();
  }

  TuiWindowBase& base() override { return *this; }
  bool rectangle_valid() const override { return outer_rectangle_valid_; }
  bool resize_pending() const override { return force_placement_; }
  Rectangle cached_rectangle() const override { return outer_rectangle(); }
  std::optional<Rectangle> real_rectangle() override
  {
    if (!is_created())
      return std::nullopt;
    return Rectangle{outer_window().getbegyx(), outer_window().getmaxyx()};
  }
  wchar_t fill() const override { return L' '; }

 private:
  void render() override { regenerate(false, false); }
  uint32_t preferred_height() const override { return preferred_height_ ? *preferred_height_ : TuiWindowPad::preferred_height(); }
  terminal::columns_t calculate_width(Dimension terminal_size) const override
  {
    return layout_ ? layout_->width_in(terminal_size) : TuiWindowPad::calculate_width(terminal_size);
  }
  Position calculate_top_left(Dimension terminal_size, Dimension window_size) const override
  {
    return layout_ ? layout_->top_left_in(terminal_size, window_size) : TuiWindowPad::calculate_top_left(terminal_size, window_size);
  }

  TuiInputOutcome handle_mouse(InputEvent const& UNUSED_ARG(event), std::optional<Position> local) override
  {
    ++mouse_events;
    last_local = local;
    return TuiInputOutcome::Handled;
  }

 public:
  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT
};

// The kinds of window that a scenario can put in a column.
enum class Kind
{
  pad,                  // A TestPad that takes all rows of its column.
  window,               // A Box of 10 rows (the height of a TuiWindow does not change), at the bottom of its column.
  flexible_window       // A FlexibleBox with minimum height 3 that takes all rows of its column.
};

constexpr uint32_t box_height = 10;     // The height of a window of Kind::window.

// Return the rectangle that a window of kind `kind` must get in a column with area `area`.
Rectangle expected_in_column(Kind kind, Rectangle area)
{
  if (kind == Kind::window)
    return rect(area.top_left().row() + area.size().height() - box_height, area.top_left().col(), box_height, area.size().width());
  return area;
}

// Create a window of kind `kind`, initially at `rectangle` (a pad is not placed until its first render).
std::unique_ptr<Probe> make_window(Kind kind, TuiWindowManager& manager, std::string label, char fill, Rectangle rectangle)
{
  switch (kind)
  {
    case Kind::pad: {
      Position const bottom_left{rectangle.top_left().row() + rectangle.size().height(), rectangle.top_left().col()};
      return std::make_unique<TestPad>(manager, std::move(label), rectangle.size().width(), bottom_left, all_rows);
    }
    case Kind::window:
      return std::make_unique<Box>(manager, std::move(label), fill, rectangle);
    case Kind::flexible_window:
      return std::make_unique<FlexibleBox>(manager, std::move(label), fill, rectangle, 3, all_rows);
  }
  AI_NEVER_REACHED
}

//-----------------------------------------------------------------------------
// The manager, the terminal and the checks.

// The manager of a scenario; it counts the frames that it requests.
struct Harness
{
  int frame_requests = 0;
  TuiWindowManager manager{[this]() { ++frame_requests; }};

  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT
};

std::string to_string(Size size)
{
  return std::to_string(size.rows) + "x" + std::to_string(size.cols);
}

// Give the terminal the size that a scenario starts with; before any window exists.
void start_terminal(Size size)
{
  step("start with a terminal of " + to_string(size));
  if (!terminal::Context::resizeterm(static_cast<int>(size.rows), static_cast<int>(size.cols)))
    fail("resizeterm(" + to_string(size) + ") failed");
}

// Resize the terminal to `size` and tell the manager, like TuiSession::terminal_resized does after SIGWINCH.
void resize_terminal(Harness& harness, Size size)
{
  step("resize the terminal to " + to_string(size) + " and call terminal_resized()");
  if (!terminal::Context::resizeterm(static_cast<int>(size.rows), static_cast<int>(size.cols)))
    fail("resizeterm(" + to_string(size) + ") failed");
  harness.manager.terminal_resized();
}

// Paint frames until no further frame is requested, like the event loop does.
void paint(Harness& harness, std::string const& why)
{
  step("paint (" + why + ")");
  for (int frame = 0; frame < 4; ++frame)
  {
    harness.frame_requests = 0;
    if (!harness.manager.paint_frame())
      fail("paint_frame returned false");
    if (harness.frame_requests == 0)
      return;
  }
  fail("the frames do not settle: every frame requests another one");
}

// Check that the screen shows window `window` at `rectangle`: its border on the edge and its content inside.
void expect_on_screen(Probe const& window, Rectangle rectangle)
{
  int wrong = 0;
  std::string first;
  uint32_t const top = rectangle.top_left().row();
  uint32_t const left = rectangle.top_left().col();
  uint32_t const bottom = top + rectangle.size().height() - 1;
  uint32_t const right = left + rectangle.size().width() - 1;
  for (uint32_t row = top; row <= bottom; ++row)
    for (uint32_t col = left; col <= right; ++col)
    {
      bool const edge = row == top || row == bottom || col == left || col == right;
      wchar_t const character = screen_character({row, col});
      bool const right_character = edge ? character != L' ' && character != L'\0' && character != window.fill() : character == window.fill();
      if (!right_character && wrong++ == 0)
        first = to_string(Position{row, col}) + " shows " + describe(character) + " instead of " + (edge ? "the border" : describe(window.fill()));
    }
  if (wrong > 0)
    fail(window.label() + ": " + std::to_string(wrong) + " cells of " + to_string(rectangle) + " on the screen are wrong; for example " + first);
}

// Check that window `window` is at `expected`: cached, in ncurses and, if `uncovered`, on the screen.
void expect_window(Probe& window, Rectangle expected, bool uncovered = true)
{
  if (!window.rectangle_valid())
  {
    fail(window.label() + ": the cached rectangle is not valid (outer_rectangle() would assert); expected " + to_string(expected));
    return;
  }
  if (window.cached_rectangle() != expected)
    fail(window.label() + ": outer_rectangle() is " + to_string(window.cached_rectangle()) + ", expected " + to_string(expected));
  std::optional<Rectangle> const real = window.real_rectangle();
  if (!real)
    fail(window.label() + ": there is no ncurses window (a pad that was never placed)");
  else if (*real != expected)
    fail(window.label() + ": the ncurses window is " + to_string(*real) + ", expected " + to_string(expected));
  if (window.resize_pending())
    fail(window.label() + ": force_placement_ is still set");
  if (uncovered)
    expect_on_screen(window, expected);
}

// Return a mouse event with key `key` at screen position `pos`.
InputEvent mouse_event(terminal::Key key, Position pos)
{
  // The mouse positions of an InputEvent are 1-based.
  return InputEvent{.key = key, .character = '\0', .text = {}, .mouse_column = pos.col() + 1, .mouse_row = pos.row() + 1};
}

//-----------------------------------------------------------------------------
// Scenarios.

// One column with one window of kind `kind`. The column has the full height of the terminal and its full width,
// or `column_width` if the terminal is wider than that. Starting at `start`, the terminal is resized to each of `sizes`;
// if `paint_between` is false only the last size is painted (and checked).
void single_column(Kind kind, Size start, std::vector<Size> const& sizes, bool paint_between, std::optional<uint32_t> column_width = std::nullopt)
{
  auto area_for = [&](Size size) { return rect(0, 0, size.rows, column_width ? std::min(*column_width, size.cols) : size.cols); };
  start_terminal(start);
  Harness harness;
  std::unique_ptr<Probe> const window = make_window(kind, harness.manager, "window", 'W', expected_in_column(kind, area_for(start)));
  std::size_t const column = harness.manager.add_column();
  harness.manager.push_to_column(column, window->base());
  window->base().enable();
  harness.manager.set_column_area(column, area_for(start));
  paint(harness, "first frame");
  expect_window(*window, expected_in_column(kind, area_for(start)));
  for (std::size_t i = 0; i < sizes.size(); ++i)
  {
    resize_terminal(harness, sizes[i]);
    harness.manager.set_column_area(column, area_for(sizes[i]));
    if (paint_between || i + 1 == sizes.size())
    {
      paint(harness, "after the resize to " + to_string(sizes[i]));
      expect_window(*window, expected_in_column(kind, area_for(sizes[i])));
    }
  }
}

// One column with a FlexibleBox of 5 rows at the bottom and a window of kind `top_kind` that takes the rows above it.
void stack(Kind top_kind, Size start, Size end)
{
  constexpr uint32_t bottom_height = 5;
  start_terminal(start);
  Harness harness;
  FlexibleBox bottom(harness.manager, "bottom", 'B', rect(start.rows - bottom_height, 0, bottom_height, start.cols), bottom_height, bottom_height);
  std::unique_ptr<Probe> const top = make_window(top_kind, harness.manager, "top", 'T', rect(0, 0, start.rows - bottom_height, start.cols));
  std::size_t const column = harness.manager.add_column();
  harness.manager.push_to_column(column, bottom);
  harness.manager.push_to_column(column, top->base());
  bottom.enable();
  top->base().enable();
  harness.manager.set_column_area(column, rect(0, 0, start.rows, start.cols));
  paint(harness, "first frame");
  expect_window(bottom, rect(start.rows - bottom_height, 0, bottom_height, start.cols));
  expect_window(*top, rect(0, 0, start.rows - bottom_height, start.cols));
  resize_terminal(harness, end);
  harness.manager.set_column_area(column, rect(0, 0, end.rows, end.cols));
  paint(harness, "after the resize");
  expect_window(bottom, rect(end.rows - bottom_height, 0, bottom_height, end.cols));
  expect_window(*top, rect(0, 0, end.rows - bottom_height, end.cols));
}

// Two columns, like the main column and the side rail of AVA: the side rail (a FlexibleBox) takes the 39 columns at the
// right when the terminal is at least 180 columns wide, otherwise it is disabled. The main column has one window of kind
// `main_kind`. The terminal starts at 24x180 and is resized to each of `widths`; if `paint_between` is false only the
// last width is painted (and checked).
void two_columns(Kind main_kind, std::vector<uint32_t> const& widths, bool paint_between)
{
  constexpr uint32_t rows = 24;
  constexpr uint32_t rail_width = 39;
  constexpr uint32_t minimum_width_with_rail = 180;
  start_terminal({rows, minimum_width_with_rail});
  Harness harness;
  std::unique_ptr<Probe> const main =
      make_window(main_kind, harness.manager, "main", 'M', expected_in_column(main_kind, rect(0, 0, rows, minimum_width_with_rail - rail_width)));
  FlexibleBox side_rail(harness.manager, "side rail", 'S', rect(0, minimum_width_with_rail - rail_width, rows, rail_width), 3, all_rows);
  std::size_t const main_column = harness.manager.add_column();
  std::size_t const side_rail_column = harness.manager.add_column();
  harness.manager.push_to_column(main_column, main->base());
  harness.manager.push_to_column(side_rail_column, side_rail);
  main->base().enable();
  // Lay out the columns for a terminal that is `cols` wide, like RuntimeRenderer::lay_out_columns.
  auto lay_out_columns = [&](uint32_t cols) {
    if (cols >= minimum_width_with_rail)
    {
      side_rail.enable();
      harness.manager.set_column_area(main_column, rect(0, 0, rows, cols - rail_width));
      harness.manager.set_column_area(side_rail_column, rect(0, cols - rail_width, rows, rail_width));
    }
    else
    {
      side_rail.disable();
      harness.manager.set_column_area(main_column, rect(0, 0, rows, cols));
      harness.manager.set_column_area(side_rail_column, {});
    }
  };
  auto check = [&](uint32_t cols) {
    if (cols >= minimum_width_with_rail)
    {
      expect_window(*main, expected_in_column(main_kind, rect(0, 0, rows, cols - rail_width)));
      expect_window(side_rail, rect(0, cols - rail_width, rows, rail_width));
    }
    else
      expect_window(*main, expected_in_column(main_kind, rect(0, 0, rows, cols)));
  };
  lay_out_columns(minimum_width_with_rail);
  paint(harness, "first frame");
  check(minimum_width_with_rail);
  for (std::size_t i = 0; i < widths.size(); ++i)
  {
    resize_terminal(harness, {rows, widths[i]});
    lay_out_columns(widths[i]);
    if (paint_between || i + 1 == widths.size())
    {
      paint(harness, "after the resize to " + std::to_string(widths[i]) + " columns");
      check(widths[i]);
    }
  }
}

// One column of 24x80 with a FlexibleBox of 20 rows at the bottom and a window of kind `top_kind` (minimum height 3) above it.
// The terminal is resized to 20 rows, which squeezes out the top window.
// If `with_overlay`, an overlay is then enabled and disabled again, which makes the manager expose the area of the overlay.
// If `back`, the terminal is resized to 24 rows again, so that the top window gets its rows back.
void squeezed_out(Kind top_kind, bool with_overlay, bool back)
{
  constexpr uint32_t bottom_height = 20;
  start_terminal({24, 80});
  Harness harness;
  FlexibleBox bottom(harness.manager, "bottom", 'B', rect(4, 0, bottom_height, 80), bottom_height, bottom_height);
  std::unique_ptr<Probe> const top = make_window(top_kind, harness.manager, "top", 'T', rect(0, 0, 4, 80));
  OverlayLayout const overlay_layout{6, 40, OverlayLayout::centered};
  OverlayBox overlay(harness.manager, "overlay", 'O', overlay_layout);
  std::size_t const column = harness.manager.add_column();
  harness.manager.push_to_column(column, bottom);
  harness.manager.push_to_column(column, top->base());
  bottom.enable();
  top->base().enable();
  harness.manager.set_column_area(column, rect(0, 0, 24, 80));
  paint(harness, "first frame");
  expect_window(bottom, rect(4, 0, bottom_height, 80));
  expect_window(*top, rect(0, 0, 4, 80));
  resize_terminal(harness, {20, 80});
  harness.manager.set_column_area(column, rect(0, 0, 20, 80));
  paint(harness, "the top window is squeezed out");
  expect_window(bottom, rect(0, 0, bottom_height, 80));
  note("the top window is squeezed out; its cached rectangle is " + std::string(top->rectangle_valid() ? "valid" : "not valid"));
  if (with_overlay)
  {
    step("enable the overlay");
    overlay.enable();
    paint(harness, "with the overlay");
    expect_window(overlay, overlay_layout.rectangle_in({20, 80}));
    step("disable the overlay (TuiWindowManager::expose of its area)");
    overlay.disable();
    paint(harness, "without the overlay");
    expect_window(bottom, rect(0, 0, bottom_height, 80));
  }
  if (back)
  {
    resize_terminal(harness, {24, 80});
    harness.manager.set_column_area(column, rect(0, 0, 24, 80));
    paint(harness, "the top window has rows again");
    expect_window(bottom, rect(4, 0, bottom_height, 80));
    expect_window(*top, rect(0, 0, 4, 80));
  }
}

// One column with a FlexibleBox of 20 rows and a pad above it, in a column of only 20 rows: the pad is squeezed out from
// the start, so it is never placed. If `with_overlay`, an overlay is enabled and disabled. Then the column gets 24 rows.
void never_placed_pad(bool with_overlay)
{
  constexpr uint32_t bottom_height = 20;
  start_terminal({24, 80});
  Harness harness;
  FlexibleBox bottom(harness.manager, "bottom", 'B', rect(0, 0, bottom_height, 80), bottom_height, bottom_height);
  TestPad top(harness.manager, "top pad", 80, {4, 0}, all_rows);
  OverlayLayout const overlay_layout{6, 40, OverlayLayout::centered};
  OverlayBox overlay(harness.manager, "overlay", 'O', overlay_layout);
  std::size_t const column = harness.manager.add_column();
  harness.manager.push_to_column(column, bottom);
  harness.manager.push_to_column(column, top);
  bottom.enable();
  top.enable();
  harness.manager.set_column_area(column, rect(0, 0, bottom_height, 80));
  paint(harness, "first frame, the pad does not fit");
  expect_window(bottom, rect(0, 0, bottom_height, 80));
  if (with_overlay)
  {
    step("enable the overlay");
    overlay.enable();
    paint(harness, "with the overlay");
    expect_window(overlay, overlay_layout.rectangle_in({24, 80}));
    step("disable the overlay (TuiWindowManager::expose of its area)");
    overlay.disable();
    paint(harness, "without the overlay");
    expect_window(bottom, rect(0, 0, bottom_height, 80));
  }
  step("give the column 24 rows");
  harness.manager.set_column_area(column, rect(0, 0, 24, 80));
  paint(harness, "the pad fits");
  expect_window(bottom, rect(4, 0, bottom_height, 80));
  expect_window(top, rect(0, 0, 4, 80));
}

// One column with a FlexibleBox of 5 rows at the bottom and a window of kind `top_kind` above it. The top window is
// disabled while the terminal is resized from 24x80 to 24x100, and enabled again afterwards.
void disabled_during_resize(Kind top_kind)
{
  constexpr uint32_t bottom_height = 5;
  start_terminal({24, 80});
  Harness harness;
  FlexibleBox bottom(harness.manager, "bottom", 'B', rect(19, 0, bottom_height, 80), bottom_height, bottom_height);
  std::unique_ptr<Probe> const top = make_window(top_kind, harness.manager, "top", 'T', expected_in_column(top_kind, rect(0, 0, 19, 80)));
  std::size_t const column = harness.manager.add_column();
  harness.manager.push_to_column(column, bottom);
  harness.manager.push_to_column(column, top->base());
  bottom.enable();
  top->base().enable();
  harness.manager.set_column_area(column, rect(0, 0, 24, 80));
  paint(harness, "first frame");
  expect_window(bottom, rect(19, 0, bottom_height, 80));
  expect_window(*top, expected_in_column(top_kind, rect(0, 0, 19, 80)));
  step("disable the top window");
  top->base().disable();
  paint(harness, "without the top window");
  resize_terminal(harness, {24, 100});
  harness.manager.set_column_area(column, rect(0, 0, 24, 100));
  paint(harness, "after the resize, the top window is disabled");
  expect_window(bottom, rect(19, 0, bottom_height, 100));
  step("enable the top window");
  top->base().enable();
  paint(harness, "with the top window");
  expect_window(bottom, rect(19, 0, bottom_height, 100));
  expect_window(*top, expected_in_column(top_kind, rect(0, 0, 19, 100)));
}

// One column with a window of kind `kind` that takes the whole 24x80 terminal. The terminal is resized to 24x100 and,
// before the next frame, a mouse event is dispatched at (5, 5). After the frame the same event must reach the window.
// If `wheel`, the event is a wheel event and the window is the wheel target, otherwise it is a click.
void mouse_after_resize(Kind kind, bool wheel)
{
  start_terminal({24, 80});
  Harness harness;
  std::unique_ptr<Probe> const window = make_window(kind, harness.manager, "window", 'W', rect(0, 0, 24, 80));
  std::size_t const column = harness.manager.add_column();
  harness.manager.push_to_column(column, window->base());
  window->base().enable();
  if (wheel)
    harness.manager.set_wheel_target(window->base());
  harness.manager.set_column_area(column, rect(0, 0, 24, 80));
  paint(harness, "first frame");
  expect_window(*window, rect(0, 0, 24, 80));
  resize_terminal(harness, {24, 100});
  harness.manager.set_column_area(column, rect(0, 0, 24, 100));
  terminal::Key const key = wheel ? terminal::Key::MouseWheelUp : terminal::Key::MouseLeftPress;
  Position const pointer{5, 5};
  step("dispatch a mouse event at " + to_string(pointer) + " before the next frame (TuiWindowManager::dispatch)");
  int const before = window->mouse_events;
  TuiInputOutcome const outcome = harness.manager.dispatch(mouse_event(key, pointer));
  if (window->mouse_events > before)
    note("before the frame the event reached the window" +
         (window->last_local ? " at local position " + to_string(*window->last_local) : std::string(" without a local position")));
  else
    note(std::string("before the frame no window received the event; dispatch returned ") + (outcome == TuiInputOutcome::Pass ? "Pass" : "something else"));
  paint(harness, "after the resize");
  expect_window(*window, rect(0, 0, 24, 100));
  step("dispatch the same mouse event after the frame");
  int const after_frame = window->mouse_events;
  static_cast<void>(harness.manager.dispatch(mouse_event(key, pointer)));
  if (window->mouse_events == after_frame)
    fail("after the frame the mouse event did not reach the window");
  else if (!window->last_local || *window->last_local != pointer)
    fail("after the frame the mouse event reached the window at local position " +
         (window->last_local ? to_string(*window->last_local) : std::string("<none>")) + ", expected " + to_string(pointer));
}

// One column with a FlexibleBox that takes the whole terminal, and a modal overlay (a TuiWindow, or a TuiWindowPad if `pad`)
// that places itself with `layout`. The terminal starts at `start` and is resized to each of `sizes`; if `paint_between`
// is false only the last size is painted (and checked). If `disabled_during_resize`, the overlay is disabled before the first
// resize and enabled again after the last one. After every frame the overlay must be exactly where it would be if it was
// enabled for the first time in a terminal of that size.
void overlay(bool pad, OverlayLayout layout, Size start, std::vector<Size> const& sizes, bool paint_between, bool disabled_during_resize = false)
{
  start_terminal(start);
  Harness harness;
  FlexibleBox window(harness.manager, "window", 'W', rect(0, 0, start.rows, start.cols), 3, all_rows);
  std::unique_ptr<Probe> const overlay = pad ? std::unique_ptr<Probe>{std::make_unique<TestPad>(harness.manager, "overlay pad", layout)}
                                             : std::unique_ptr<Probe>{std::make_unique<OverlayBox>(harness.manager, "overlay", 'O', layout)};
  std::size_t const column = harness.manager.add_column();
  harness.manager.push_to_column(column, window);
  window.enable();
  harness.manager.set_column_area(column, rect(0, 0, start.rows, start.cols));
  paint(harness, "first frame, without the overlay");
  expect_window(window, rect(0, 0, start.rows, start.cols));
  step("enable the overlay, which was never placed (TuiWindowManager::update_focus_and_overlay, place_in_terminal)");
  overlay->base().enable();
  paint(harness, "with the overlay");
  expect_window(window, rect(0, 0, start.rows, start.cols), false);
  expect_window(*overlay, layout.rectangle_in(start));
  if (disabled_during_resize)
  {
    step("disable the overlay");
    overlay->base().disable();
    paint(harness, "without the overlay");
  }
  for (std::size_t i = 0; i < sizes.size(); ++i)
  {
    resize_terminal(harness, sizes[i]);
    harness.manager.set_column_area(column, rect(0, 0, sizes[i].rows, sizes[i].cols));
    if (disabled_during_resize && i + 1 == sizes.size())
    {
      step("enable the overlay again");
      overlay->base().enable();
    }
    if (paint_between || i + 1 == sizes.size())
    {
      paint(harness, "after the resize to " + to_string(sizes[i]));
      expect_window(window, rect(0, 0, sizes[i].rows, sizes[i].cols), !overlay->base().is_enabled());
      if (overlay->base().is_enabled())
        expect_window(*overlay, layout.rectangle_in(sizes[i]));
    }
  }
  Size const end = sizes.empty() ? start : sizes.back();
  step("disable the overlay");
  overlay->base().disable();
  paint(harness, "without the overlay");
  expect_window(window, rect(0, 0, end.rows, end.cols));
}

// One column with a FlexibleBox that takes the whole terminal, and two modal overlays: `dialog` and `alert`, which has
// the higher priority. While both are enabled the terminal goes from 24x80 to 20x100, so that `dialog` is suspended
// during the resize. When `alert` is disabled, `dialog` must be at its new place.
void suspended_overlay_during_resize(bool pad)
{
  OverlayLayout const dialog_layout{10, 50, OverlayLayout::centered};
  OverlayLayout const alert_layout{4, 30, OverlayLayout::top};
  start_terminal({24, 80});
  Harness harness;
  FlexibleBox window(harness.manager, "window", 'W', rect(0, 0, 24, 80), 3, all_rows);
  std::unique_ptr<Probe> const dialog = pad ? std::unique_ptr<Probe>{std::make_unique<TestPad>(harness.manager, "dialog pad", dialog_layout, 10)}
                                            : std::unique_ptr<Probe>{std::make_unique<OverlayBox>(harness.manager, "dialog", 'D', dialog_layout, 10)};
  OverlayBox alert(harness.manager, "alert", 'A', alert_layout, 20);
  std::size_t const column = harness.manager.add_column();
  harness.manager.push_to_column(column, window);
  window.enable();
  dialog->base().enable();
  harness.manager.set_column_area(column, rect(0, 0, 24, 80));
  paint(harness, "first frame, with the dialog");
  expect_window(*dialog, dialog_layout.rectangle_in({24, 80}));
  step("enable the alert over the dialog");
  alert.enable();
  paint(harness, "with the alert");
  expect_window(alert, alert_layout.rectangle_in({24, 80}));
  resize_terminal(harness, {20, 100});
  harness.manager.set_column_area(column, rect(0, 0, 20, 100));
  paint(harness, "after the resize, with the alert");
  expect_window(alert, alert_layout.rectangle_in({20, 100}));
  step("disable the alert");
  alert.disable();
  paint(harness, "the dialog is visible again");
  expect_window(*dialog, dialog_layout.rectangle_in({20, 100}));
}

struct Scenario
{
  char const* name;
  char const* description;
  std::function<void()> run;

  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT
};

// clang-format off
std::vector<Scenario> const scenarios = {
  // A pad that takes a whole column.
  {"pad_first_frame", "a pad in a column must be placed and visible after the first frame",
   [] { single_column(Kind::pad, {24, 80}, {}, false); }},
  {"pad_same", "a pad of 60 columns; the terminal goes 80 -> 60 -> 80 columns without a frame in between: ncurses made the pad window 80 wide",
   [] { single_column(Kind::pad, {24, 80}, {{24, 60}, {24, 80}}, false, 60); }},
  {"pad_same_painted", "as pad_same, with a frame at 60 columns",
   [] { single_column(Kind::pad, {24, 80}, {{24, 60}, {24, 80}}, true, 60); }},
  {"pad_wider", "a full screen pad; the terminal goes from 80 to 100 columns (the border must be redrawn)",
   [] { single_column(Kind::pad, {24, 80}, {{24, 100}}, false); }},
  {"pad_narrower", "a full screen pad; the terminal goes from 100 to 80 columns (ncurses cuts the pad window)",
   [] { single_column(Kind::pad, {24, 100}, {{24, 80}}, false); }},
  {"pad_lower", "a full screen pad; the terminal goes from 24 to 20 rows",
   [] { single_column(Kind::pad, {24, 80}, {{20, 80}}, false); }},
  {"pad_taller", "a full screen pad; the terminal goes from 20 to 24 rows (more rows than the pad viewport has)",
   [] { single_column(Kind::pad, {20, 80}, {{24, 80}}, false); }},
  {"pad_resize_twice", "a full screen pad; the terminal goes 80 -> 100 -> 90 columns without a frame in between",
   [] { single_column(Kind::pad, {24, 80}, {{24, 100}, {24, 90}}, false); }},
  {"pad_shrink_grow", "a full screen pad; the terminal goes 24x80 -> 10x30 -> 24x80 without a frame in between",
   [] { single_column(Kind::pad, {24, 80}, {{10, 30}, {24, 80}}, false); }},
  {"pad_shrink_grow_painted", "as pad_shrink_grow, with a frame at 10x30",
   [] { single_column(Kind::pad, {24, 80}, {{10, 30}, {24, 80}}, true); }},

  // A TuiWindow whose minimum and preferred height are those of TuiWindow: its current height, read from outer_rectangle().
  {"window_first_frame", "a TuiWindow of 10 rows at the bottom of a column must be visible after the first frame",
   [] { single_column(Kind::window, {24, 80}, {}, false); }},
  {"window_same", "a TuiWindow of 10x60; the terminal goes 80 -> 60 -> 80 columns without a frame in between (TuiWindow::minimum_height after terminal_resized)",
   [] { single_column(Kind::window, {24, 80}, {{24, 60}, {24, 80}}, false, 60); }},
  {"window_wider", "a TuiWindow of 10 rows; the terminal goes from 80 to 100 columns",
   [] { single_column(Kind::window, {24, 80}, {{24, 100}}, false); }},
  {"window_narrower", "a TuiWindow of 10 rows; the terminal goes from 100 to 80 columns",
   [] { single_column(Kind::window, {24, 100}, {{24, 80}}, false); }},
  {"window_lower", "a TuiWindow of 10 rows at the bottom; the terminal goes from 24 to 20 rows (it must move up)",
   [] { single_column(Kind::window, {24, 80}, {{20, 80}}, false); }},
  {"window_taller", "a TuiWindow of 10 rows at the bottom; the terminal goes from 20 to 24 rows (it must move down)",
   [] { single_column(Kind::window, {20, 80}, {{24, 80}}, false); }},

  // A TuiWindow with a fixed minimum and preferred height: the same as above, without TuiWindow::minimum_height.
  {"flexible_window_same", "a TuiWindow that takes a column of 60 columns; the terminal goes 80 -> 60 -> 80 columns without a frame in between",
   [] { single_column(Kind::flexible_window, {24, 80}, {{24, 60}, {24, 80}}, false, 60); }},
  {"flexible_window_same_painted", "as flexible_window_same, with a frame at 60 columns",
   [] { single_column(Kind::flexible_window, {24, 80}, {{24, 60}, {24, 80}}, true, 60); }},
  {"flexible_window_wider", "a full screen TuiWindow; the terminal goes from 80 to 100 columns",
   [] { single_column(Kind::flexible_window, {24, 80}, {{24, 100}}, false); }},
  {"flexible_window_narrower", "a full screen TuiWindow; the terminal goes from 100 to 80 columns",
   [] { single_column(Kind::flexible_window, {24, 100}, {{24, 80}}, false); }},
  {"flexible_window_lower", "a full screen TuiWindow; the terminal goes from 24 to 20 rows",
   [] { single_column(Kind::flexible_window, {24, 80}, {{20, 80}}, false); }},
  {"flexible_window_taller", "a full screen TuiWindow; the terminal goes from 20 to 24 rows",
   [] { single_column(Kind::flexible_window, {20, 80}, {{24, 80}}, false); }},
  {"flexible_window_shrink_grow", "a full screen TuiWindow; the terminal goes 24x80 -> 10x30 -> 24x80 without a frame in between",
   [] { single_column(Kind::flexible_window, {24, 80}, {{10, 30}, {24, 80}}, false); }},
  {"flexible_window_shrink_grow_painted", "as flexible_window_shrink_grow, with a frame at 10x30",
   [] { single_column(Kind::flexible_window, {24, 80}, {{10, 30}, {24, 80}}, true); }},

  // Two windows in one column: one moves, the other one is resized.
  {"stack_pad_lower", "a pad above a TuiWindow of 5 rows; the terminal goes from 24 to 20 rows",
   [] { stack(Kind::pad, {24, 80}, {20, 80}); }},
  {"stack_pad_taller", "a pad above a TuiWindow of 5 rows; the terminal goes from 20 to 24 rows",
   [] { stack(Kind::pad, {20, 80}, {24, 80}); }},
  {"stack_pad_wider", "a pad above a TuiWindow of 5 rows; the terminal goes from 80 to 100 columns",
   [] { stack(Kind::pad, {24, 80}, {24, 100}); }},
  {"stack_window_lower", "a TuiWindow above a TuiWindow of 5 rows; the terminal goes from 24 to 20 rows",
   [] { stack(Kind::flexible_window, {24, 80}, {20, 80}); }},
  {"stack_window_taller", "a TuiWindow above a TuiWindow of 5 rows; the terminal goes from 20 to 24 rows",
   [] { stack(Kind::flexible_window, {20, 80}, {24, 80}); }},
  {"stack_window_wider", "a TuiWindow above a TuiWindow of 5 rows; the terminal goes from 80 to 100 columns",
   [] { stack(Kind::flexible_window, {24, 80}, {24, 100}); }},

  // Two columns, like the main column and the side rail.
  {"columns_pad_180_141_180", "a pad in the main column and a side rail; 180 -> 141 -> 180 columns without a frame in between",
   [] { two_columns(Kind::pad, {141, 180}, false); }},
  {"columns_pad_180_141_180_painted", "as columns_pad_180_141_180, with a frame at 141 columns",
   [] { two_columns(Kind::pad, {141, 180}, true); }},
  {"columns_pad_180_30_180", "a pad in the main column and a side rail; 180 -> 30 -> 180 columns without a frame in between",
   [] { two_columns(Kind::pad, {30, 180}, false); }},
  {"columns_pad_180_30_180_painted", "as columns_pad_180_30_180, with a frame at 30 columns",
   [] { two_columns(Kind::pad, {30, 180}, true); }},
  {"columns_window_180_141_180", "a TuiWindow in the main column and a side rail; 180 -> 141 -> 180 columns without a frame in between",
   [] { two_columns(Kind::flexible_window, {141, 180}, false); }},
  {"columns_window_180_141_180_painted", "as columns_window_180_141_180, with a frame at 141 columns",
   [] { two_columns(Kind::flexible_window, {141, 180}, true); }},
  {"columns_window_180_30_180", "a TuiWindow in the main column and a side rail; 180 -> 30 -> 180 columns without a frame in between",
   [] { two_columns(Kind::flexible_window, {30, 180}, false); }},
  {"columns_window_180_30_180_painted", "as columns_window_180_30_180, with a frame at 30 columns",
   [] { two_columns(Kind::flexible_window, {30, 180}, true); }},

  // Windows that are squeezed out, disabled or never placed while the terminal is resized.
  {"squeezed_out_expose_window", "a TuiWindow squeezed out by a resize; then an overlay is enabled and disabled (TuiWindowManager::expose)",
   [] { squeezed_out(Kind::flexible_window, true, false); }},
  {"squeezed_out_expose_pad", "a pad squeezed out by a resize; then an overlay is enabled and disabled (TuiWindowManager::expose)",
   [] { squeezed_out(Kind::pad, true, false); }},
  {"squeezed_back_window", "a TuiWindow squeezed out by a resize gets its rows back by the next resize",
   [] { squeezed_out(Kind::flexible_window, false, true); }},
  {"squeezed_back_pad", "a pad squeezed out by a resize gets its rows back by the next resize",
   [] { squeezed_out(Kind::pad, false, true); }},
  {"never_placed_pad_expose", "a pad that never fitted in its column; an overlay is enabled and disabled (TuiWindowManager::expose)",
   [] { never_placed_pad(true); }},
  {"never_placed_pad_gets_rows", "a pad that never fitted in its column gets rows: it must be placed",
   [] { never_placed_pad(false); }},
  {"disabled_during_resize_window", "a TuiWindow is disabled while the terminal goes from 80 to 100 columns, and enabled again",
   [] { disabled_during_resize(Kind::flexible_window); }},
  {"disabled_during_resize_pad", "a pad is disabled while the terminal goes from 80 to 100 columns, and enabled again",
   [] { disabled_during_resize(Kind::pad); }},

  // Input between terminal_resized() and the next frame.
  {"click_after_resize_window", "a click between terminal_resized() and the next frame (TuiWindowManager::window_at and local_position)",
   [] { mouse_after_resize(Kind::flexible_window, false); }},
  {"click_after_resize_pad", "as click_after_resize_window, on a pad",
   [] { mouse_after_resize(Kind::pad, false); }},
  {"wheel_after_resize_window", "a wheel event for the wheel target between terminal_resized() and the next frame",
   [] { mouse_after_resize(Kind::flexible_window, true); }},
  {"wheel_after_resize_pad", "as wheel_after_resize_window, on a pad",
   [] { mouse_after_resize(Kind::pad, true); }},

  // Modal overlays that place themselves (calculate_width and calculate_top_left): when they are enabled for the first time,
  // and after every resize of the terminal.
  {"overlay_window_enable", "a centered overlay TuiWindow, constructed without a size, is enabled for the first time",
   [] { overlay(false, {6, 40, OverlayLayout::centered}, {24, 80}, {}, false); }},
  {"overlay_window_wider", "an overlay TuiWindow as wide as the terminal at the bottom; the terminal goes from 80 to 100 columns (ncurses widens it)",
   [] { overlay(false, {10, 1000, OverlayLayout::bottom}, {24, 80}, {{24, 100}}, false); }},
  {"overlay_window_same", "a centered overlay TuiWindow of 60 columns; the terminal goes 80 -> 60 -> 80 columns without a frame in between",
   [] { overlay(false, {10, 60, OverlayLayout::centered}, {24, 80}, {{24, 60}, {24, 80}}, false); }},
  {"overlay_window_same_painted", "as overlay_window_same, with a frame at 60 columns (ncurses widens it from 60 to 80)",
   [] { overlay(false, {10, 60, OverlayLayout::centered}, {24, 80}, {{24, 60}, {24, 80}}, true); }},
  {"overlay_window_narrower", "an overlay TuiWindow as wide as the terminal in row 2; the terminal goes from 80 to 60 columns (ncurses cuts it)",
   [] { overlay(false, {10, 1000, OverlayLayout::top}, {24, 80}, {{24, 60}}, false); }},
  {"overlay_window_lower", "an overlay TuiWindow at the bottom; the terminal goes from 24 to 20 rows (ncurses cuts or moves it)",
   [] { overlay(false, {10, 1000, OverlayLayout::bottom}, {24, 80}, {{20, 80}}, false); }},
  {"overlay_window_shrink_grow_painted", "a centered overlay TuiWindow of 10x40; the terminal goes 24x80 -> 10x30 -> 24x80, with a frame at 10x30",
   [] { overlay(false, {10, 40, OverlayLayout::centered}, {24, 80}, {{10, 30}, {24, 80}}, true); }},
  {"overlay_window_disabled_during_resize", "a centered overlay TuiWindow is disabled while the terminal goes from 24x80 to 20x100, and enabled again",
   [] { overlay(false, {10, 50, OverlayLayout::centered}, {24, 80}, {{20, 100}}, false, true); }},
  {"overlay_window_suspended_during_resize", "a centered overlay TuiWindow is suspended by a modal with a higher priority during a resize",
   [] { suspended_overlay_during_resize(false); }},
  {"overlay_pad_enable", "a centered overlay pad, constructed without a width and position, is enabled for the first time",
   [] { overlay(true, {6, 40, OverlayLayout::centered}, {24, 80}, {}, false); }},
  {"overlay_pad_wider", "an overlay pad as wide as the terminal at the bottom; the terminal goes from 80 to 100 columns (ncurses widens its window)",
   [] { overlay(true, {6, 1000, OverlayLayout::bottom}, {24, 80}, {{24, 100}}, false); }},
  {"overlay_pad_same_painted", "a centered overlay pad of 60 columns; the terminal goes 80 -> 60 -> 80 columns, with a frame at 60 columns",
   [] { overlay(true, {10, 60, OverlayLayout::centered}, {24, 80}, {{24, 60}, {24, 80}}, true); }},
  {"overlay_pad_lower", "an overlay pad at the bottom; the terminal goes from 24 to 20 rows",
   [] { overlay(true, {6, 1000, OverlayLayout::bottom}, {24, 80}, {{20, 80}}, false); }},
  {"overlay_pad_disabled_during_resize", "a centered overlay pad is disabled while the terminal goes from 24x80 to 20x100, and enabled again",
   [] { overlay(true, {10, 50, OverlayLayout::centered}, {24, 80}, {{20, 100}}, false, true); }},
  {"overlay_pad_suspended_during_resize", "a centered overlay pad is suspended by a modal with a higher priority during a resize",
   [] { suspended_overlay_during_resize(true); }},
};
// clang-format on

//-----------------------------------------------------------------------------
// Running the scenarios.

// The lines that a child process writes between the output of the scenarios, to tell the parent where it is.
// Both markers are followed by the index of the scenario in the selection; scenario_end_marker then by " pass" or " fail".
constexpr std::string_view scenario_begin_marker = "#begin ";
constexpr std::string_view scenario_end_marker = "#end ";

// Construct the application with an ncurses terminal that reads from and writes to temporary files, then call `body`.
//
// Returns false, after printing why, if the temporary files could not be created; `body` is not called then.
bool with_test_terminal(std::function<void()> const& body)
{
  // The same terminal description everywhere; the output goes to a temporary file anyway.
  static_cast<void>(::setenv("TERM", "xterm-256color", 1));

  std::FILE* const input = std::tmpfile();
  std::FILE* const output = std::tmpfile();
  bool const have_files = input != nullptr && output != nullptr;
  if (!have_files)
    std::cout << "could not create the temporary terminal files: " << std::strerror(errno) << std::endl;
  else
  {
    TestApplication application;
    application.initialize_terminal_context(output, input);
    body();
  }
  if (input != nullptr)
    static_cast<void>(std::fclose(input));
  if (output != nullptr)
    static_cast<void>(std::fclose(output));
  return have_files;
}

// Run scenario `scenario` in this process and return its exit code: 0 if all its checks passed, 1 otherwise.
int run_in_this_process(Scenario const& scenario)
{
  s_failures = 0;
  if (!with_test_terminal(scenario.run))
    return 1;
  return s_failures == 0 ? 0 : 1;
}

// Run the scenarios selected[first], selected[first + 1], ... in this child process, one after another in the same terminal,
// and exit. All output, including the begin and end markers of every scenario, is written to `output_fd`.
//
// The exit code is 0 if the child got to the end, also when checks failed (the end markers report those).
[[noreturn]] void run_child(std::vector<Scenario const*> const& selected, std::size_t first, int output_fd)
{
  ::dup2(output_fd, STDOUT_FILENO);
  ::dup2(output_fd, STDERR_FILENO);
  ::close(output_fd);
  // Do not leave a core file behind for every scenario that asserts.
  rlimit const no_core{0, 0};
  static_cast<void>(::setrlimit(RLIMIT_CORE, &no_core));
  bool const ran = with_test_terminal([&] {
    for (std::size_t i = first; i < selected.size(); ++i)
    {
      std::cout << scenario_begin_marker << i << std::endl;
      // Stop a scenario that hangs.
      ::alarm(30);
      s_failures = 0;
      // Every scenario starts with a blank screen, so that what the previous one drew can not pass a check of this one.
      clear_screen();
      selected[i]->run();
      std::cout << scenario_end_marker << i << (s_failures == 0 ? " pass" : " fail") << std::endl;
    }
    ::alarm(0);
  });
  std::cout.flush();
  std::cerr.flush();
  ::_exit(ran ? 0 : 1);
}

enum class Result
{
  passed,
  failed,
  aborted,
  crashed,
  timed_out
};

// What the parent counts: the results of the scenarios, and failures of a child process outside of a scenario.
struct Summary
{
  std::array<int, 5> counts{};          // The number of scenarios per Result.
  int child_processes = 0;              // The number of child processes that were started.
  int child_failures = 0;               // The number of child processes that failed outside of a scenario.

  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT
};

// Print `verdict` for scenario `scenario`, followed by its output `output` if `result` is not passed, or if `verbose`.
void report(Scenario const& scenario, Result result, std::string const& verdict, std::string const& output, bool verbose)
{
  std::cout << verdict << " " << scenario.name;
  if (result != Result::passed)
    std::cout << ": " << scenario.description;
  std::cout << '\n';
  if (result != Result::passed || verbose)
    std::cout << output << '\n';
}

// Return the result and the verdict of a scenario that did not end, from the wait status `status` of the child process that ran it.
std::pair<Result, std::string> result_of_death(int status)
{
  if (WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT)
    return {Result::aborted, "ABORT"};
  if (WIFSIGNALED(status) && WTERMSIG(status) == SIGALRM)
    return {Result::timed_out, "HANG "};
  if (WIFSIGNALED(status))
    return {Result::crashed, std::string("CRASH (") + ::strsignal(WTERMSIG(status)) + ")"};
  return {Result::crashed, "CRASH (exit code " + std::to_string(WEXITSTATUS(status)) + ")"};
}

// Return the scenario index that follows `marker` at the start of `line`, or nothing if `line` does not start with `marker`.
std::optional<std::size_t> marker_index(std::string_view line, std::string_view marker)
{
  if (!line.starts_with(marker))
    return std::nullopt;
  line.remove_prefix(marker.size());
  std::size_t index = 0;
  auto const [end, error] = std::from_chars(line.data(), line.data() + line.size(), index);
  if (error != std::errc{} || end == line.data())
    return std::nullopt;
  return index;
}

// Start a child process that runs the scenarios selected[first], selected[first + 1], ...; print the result of every scenario
// that it begins, and count it in `summary`.
//
// Returns the index of the scenario to continue with: the one after the scenario that did not end, or selected.size() when
// the child process got to the end, or stopped outside of a scenario.
std::size_t run_children_from(std::vector<Scenario const*> const& selected, std::size_t first, bool verbose, Summary& summary)
{
  std::array<int, 2> pipe_fds{};
  if (::pipe(pipe_fds.data()) != 0)
  {
    std::perror("pipe");
    std::exit(2);
  }
  std::cout.flush();
  pid_t const pid = ::fork();
  if (pid < 0)
  {
    std::perror("fork");
    std::exit(2);
  }
  if (pid == 0)
  {
    ::close(pipe_fds[0]);
    run_child(selected, first, pipe_fds[1]);
  }
  ::close(pipe_fds[1]);
  ++summary.child_processes;

  std::optional<std::size_t> current;   // The scenario that the child began and did not end (yet).
  std::size_t next = first;             // The scenario after the last one that ended.
  std::string output;                   // The output of `current`, or that of the child outside of a scenario.
  auto process_line = [&](std::string_view line) {
    if (std::optional<std::size_t> const begun = marker_index(line, scenario_begin_marker); begun && *begun < selected.size())
    {
      current = begun;
      output.clear();
    }
    else if (std::optional<std::size_t> const ended = marker_index(line, scenario_end_marker); ended && ended == current)
    {
      bool const passed = line.ends_with(" pass");
      Result const result = passed ? Result::passed : Result::failed;
      report(*selected[*current], result, passed ? "PASS " : "FAIL ", output, verbose);
      ++summary.counts.at(static_cast<std::size_t>(result));
      next = *current + 1;
      current.reset();
      output.clear();
    }
    else
      output.append(line).append(1, '\n');
  };

  std::string pending;                  // Read output that does not end on a new-line yet.
  std::array<char, 4096> buffer{};
  for (;;)
  {
    ssize_t const n = ::read(pipe_fds[0], buffer.data(), buffer.size());
    if (n > 0)
    {
      pending.append(buffer.data(), static_cast<std::size_t>(n));
      std::size_t start = 0;
      for (std::size_t newline; (newline = pending.find('\n', start)) != std::string::npos; start = newline + 1)
        process_line(std::string_view{pending}.substr(start, newline - start));
      pending.erase(0, start);
    }
    else if (n == 0 || errno != EINTR)
      break;
  }
  ::close(pipe_fds[0]);
  output += pending;
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR)
    ;

  if (current)
  {
    auto const [result, verdict] = result_of_death(status);
    report(*selected[*current], result, verdict, output, verbose);
    ++summary.counts.at(static_cast<std::size_t>(result));
    return *current + 1;
  }
  bool const exited_normally = WIFEXITED(status) && WEXITSTATUS(status) == 0;
  if (next < selected.size() || !exited_normally)
  {
    ++summary.child_failures;
    std::cout << "ERROR: the child process " << (exited_normally ? "exited" : "failed") << " after "
              << (next == first ? "no scenario" : std::string("scenario ") + selected[next - 1]->name);
    if (!exited_normally)
      std::cout << " (" << result_of_death(status).second << ")";
    std::cout << ":\n" << output << '\n';
    // Scenarios that were not begun are not counted.
  }
  return selected.size();
}

void usage(char const* program)
{
  std::cerr << "Usage: " << program << " [-v] [-l] [<scenario prefix>...]\n"
            << "  -l  list the scenarios with their description.\n"
            << "  -v  also print the steps of the scenarios that pass.\n";
}

} // namespace

int main(int argc, char* argv[])
{
  bool verbose = false;
  bool list = false;
  std::vector<std::string_view> prefixes;
  for (int i = 1; i < argc; ++i)
  {
    std::string_view const arg = argv[i];
    if (arg == "-v")
      verbose = true;
    else if (arg == "-l")
      list = true;
    else if (arg.starts_with('-'))
    {
      usage(argv[0]);
      return 2;
    }
    else
      prefixes.push_back(arg);
  }

  // A prefix that is the full name of a scenario selects only that scenario (for example overlay_window_same,
  // which is also a prefix of overlay_window_same_painted).
  auto selects = [&](std::string_view prefix, std::string_view name) {
    bool const is_full_name = std::ranges::any_of(scenarios, [&](Scenario const& scenario) { return prefix == scenario.name; });
    return is_full_name ? name == prefix : name.starts_with(prefix);
  };
  std::vector<Scenario const*> selected;
  for (Scenario const& scenario : scenarios)
    if (prefixes.empty() || std::ranges::any_of(prefixes, [&](std::string_view prefix) { return selects(prefix, scenario.name); }))
      selected.push_back(&scenario);
  if (selected.empty())
  {
    std::cerr << argv[0] << ": no scenario matches; use -l to list them.\n";
    return 2;
  }

  if (list)
  {
    for (Scenario const* scenario : selected)
      std::cout << scenario->name << "\n    " << scenario->description << '\n';
    return 0;
  }

  // Run a single scenario that was given by its full name in this process, for gdb.
  if (prefixes.size() == 1 && selected.size() == 1 && prefixes.front() == selected.front()->name)
  {
    std::cout << "Running " << selected.front()->name << " in this process: " << selected.front()->description << std::endl;
    int const exit_code = run_in_this_process(*selected.front());
    std::cout << (exit_code == 0 ? "PASS " : "FAIL ") << " " << selected.front()->name << '\n';
    return exit_code;
  }

  // Normally one child process runs all scenarios; a new one is only started after a scenario that did not end.
  Summary summary;
  for (std::size_t next = 0; next < selected.size();)
    next = run_children_from(selected, next, verbose, summary);
  auto const [passed, failed, aborted, crashed, timed_out] = summary.counts;
  std::cout << selected.size() << " scenarios: " << passed << " passed, " << failed << " failed a check, " << aborted << " aborted, " << crashed << " crashed, "
            << timed_out << " hung; " << summary.child_processes << " child process" << (summary.child_processes == 1 ? "" : "es");
  if (summary.child_failures > 0)
    std::cout << ", of which " << summary.child_failures << " failed outside of a scenario";
  std::cout << ".\n";
  return passed == static_cast<int>(selected.size()) && summary.child_failures == 0 ? 0 : 1;
}

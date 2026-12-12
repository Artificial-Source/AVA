#include "sys.h"
#include "support/terminal_test_support.h"
#include "support/test_harness.h"
#include "terminal/ColorPair.h"
#include "terminal/Context.h"
#include "terminal/Rectangle.h"
#include "terminal/ScopedTimeout.h"
#include "terminal/TextSpan.h"
#include "terminal/Window.h"
#include "terminal/WindowPad.h"
#include "ava/tui/TuiWindow.h"
#include "ava/tui/TuiWindowManager.h"
#include "ava/tui/runtime_input_internal.h"
#include "ava/core/Application.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>
#include <string_view>

namespace terminal = ava::tui::terminal;

namespace {

// Verify that Context is the sole cursor-style owner and emits every DECSCUSR mapping while suppressing duplicate settings.
void test_context_cursor_settings()
{
  FILE* output = process_terminal_test_output();
  terminal::Context& terminal_context = ava::core::Application::instance().terminal_context();

  long const untouched_default_begin = std::ftell(output);
  terminal_context.reapply_cursor_settings();
  expect(untouched_default_begin >= 0 && std::ftell(output) == untouched_default_begin,
         "Context leaves the terminal's inherited default cursor unperturbed until AVA explicitly applies a setting");

  long const begin = std::ftell(output);
  terminal_context.apply_cursor_settings({terminal::CursorStyle::Block, true});
  terminal_context.apply_cursor_settings({terminal::CursorStyle::Block, false});
  terminal_context.apply_cursor_settings({terminal::CursorStyle::Underline, true});
  terminal_context.apply_cursor_settings({terminal::CursorStyle::Underline, false});
  terminal_context.apply_cursor_settings({terminal::CursorStyle::Bar, true});
  terminal_context.apply_cursor_settings({terminal::CursorStyle::Bar, false});
  terminal_context.apply_cursor_settings({terminal::CursorStyle::Bar, false});
  terminal_context.apply_cursor_settings({terminal::CursorStyle::Default});
  long const end = std::ftell(output);

  constexpr std::string_view expected = "\x1b[1 q\x1b[2 q\x1b[3 q\x1b[4 q\x1b[5 q\x1b[6 q\x1b[0 q";
  std::string actual(expected.size(), '\0');
  bool const positions_valid = begin >= 0 && end - begin == static_cast<long>(expected.size());
  bool const read_succeeded =
      positions_valid && std::fseek(output, begin, SEEK_SET) == 0 && std::fread(actual.data(), 1, actual.size(), output) == actual.size();
  expect(read_succeeded && actual == expected && terminal_context.cursor_settings() == terminal::CursorSettings{terminal::CursorStyle::Default},
         "Context maps cursor styles and blink settings, suppresses duplicates, and retains the applied default");
}

// Verify that the typed attributes added beyond the original ncurses subset survive both window and cell conversion paths.
void test_rendition_italic_reverse_round_trip()
{
  terminal::Context& terminal_context = ava::core::Application::instance().terminal_context();
  terminal::ColorPair const pair = terminal_context.create_color_pair(terminal::ColorIndex::red, terminal::Color{});
  terminal::Attributes attributes = terminal::Attribute::italic;
  attributes |= terminal::Attribute::reverse;
  terminal::Rendition const expected{pair, attributes};

  terminal::BasicWindow window({1, 2}, {0, 0});
  window.attr_set(expected);
  terminal::Rendition const current = window.get_rendition();
  window.addstr("X");

  terminal::ComplexChar cell;
  window.in_wch({0, 0}, cell);
  auto const pair_content = terminal_context.color_pair_content(cell.rendition().color_pair());
  constexpr terminal::Attributes::attr_t expected_attributes = 16 | 32;
  expect(static_cast<terminal::Attributes::attr_t>(terminal::Attribute::italic) == 16 &&
             static_cast<terminal::Attributes::attr_t>(terminal::Attribute::reverse) == 32 && current == expected && cell.rendition() == expected &&
             cell.rendition().attributes().mask() == expected_attributes && pair_content && pair_content->foreground_index == 1 &&
             pair_content->background_index == -1,
         "BasicWindow and ComplexChar rendition conversion must round-trip italic plus reverse with the context-owned red/default color pair");
}

// Verify that Window exposes writable-area geometry for a non-empty margin and avoids creating a subwindow for an empty one.
//
// Runs ncurses against temporary files and repeatedly destroys margin-aware windows so parent/child handle ordering is exercised
// without writing to a real terminal.
void test_margin_aware_window_geometry_and_lifetime()
{
  FILE* output = process_terminal_test_output();
  terminal::Context& terminal_context = ava::core::Application::instance().terminal_context();

  // A visibility change can reset DECSCUSR state without changing the retained settings. Verify that Context's repair path
  // emits the retained sequence on every call instead of letting CursorState's ordinary duplicate suppression hide it.
  terminal_context.apply_cursor_settings({terminal::CursorStyle::Bar, false});
  long const reapply_begin = std::ftell(output);
  terminal_context.reapply_cursor_settings();
  terminal_context.reapply_cursor_settings();
  long const reapply_end = std::ftell(output);
  char reapplied_sequences[10]{};
  bool const positions_valid = reapply_begin >= 0 && reapply_end >= reapply_begin;
  bool const seek_succeeded = positions_valid && std::fseek(output, reapply_begin, SEEK_SET) == 0;
  std::size_t const bytes_read = seek_succeeded ? std::fread(reapplied_sequences, 1, sizeof(reapplied_sequences), output) : 0;
  expect(positions_valid && reapply_end - reapply_begin == static_cast<long>(sizeof(reapplied_sequences)) && bytes_read == sizeof(reapplied_sequences) &&
             std::string_view{reapplied_sequences, sizeof(reapplied_sequences)} == "\x1b[6 q\x1b[6 q",
         "reapplying cursor settings must always emit the retained shape and blink sequence");
  static_cast<void>(std::fseek(output, 0, SEEK_END));

  terminal::Rendition const background_rendition{{}};

  for (int iteration = 0; iteration != 3; ++iteration)
  {
    terminal::Margin const margin{.top = 1, .bottom = 2, .left = 3, .right = 1};
    terminal::Window window({8, 12}, {2, 4}, background_rendition, {margin, terminal::ColorPair{}});

    terminal::Dimension const inner_size = window.getmaxyx();
    terminal::Position const inner_origin = window.getbegyx();
    expect(inner_size.height() == 5 && inner_size.width() == 8, "a margin-aware Window must expose only its writable dimensions");
    expect(inner_origin.row() == 3 && inner_origin.col() == 7, "a margin-aware Window must expose the writable area's screen origin");
    expect(window.is_subwin(), "a Window with a margin must expose a derived writable window");

    terminal::Dimension const outer_size = window.outer_window().getmaxyx();
    terminal::Position const outer_origin = window.outer_window().getbegyx();
    expect(outer_size.height() == 8 && outer_size.width() == 12, "outer_window must retain the margin-inclusive dimensions");
    expect(outer_origin.row() == 2 && outer_origin.col() == 4, "outer_window must retain the margin-inclusive screen origin");
    expect(!window.outer_window().is_subwin(), "outer_window must be the parent of the writable area");
  }

  {
    terminal::Window window({4, 7}, {1, 2}, background_rendition);
    expect(!window.is_subwin(), "an empty-margin Window must not create an ncurses subwindow");
    expect(&window.outer_window() == static_cast<terminal::BasicWindow*>(&window),
           "an empty-margin Window must use one BasicWindow wrapper for inner and outer access");
  }

  terminal_context.apply_cursor_settings({terminal::CursorStyle::Default});
}

// Verify that a Rectangle includes its top-left and bottom-right cells but not the cells just outside its edges,
// and that intersecting requires at least one shared cell.
void test_rectangle_contains_and_intersects()
{
  terminal::Rectangle const rectangle({2, 3}, {4, 5}); // Rows 2..5, columns 3..7.
  expect(rectangle.contains({2, 3}) && rectangle.contains({5, 7}), "a Rectangle must contain its top-left and bottom-right cells");
  expect(!rectangle.contains({1, 3}) && !rectangle.contains({2, 2}) && !rectangle.contains({6, 3}) && !rectangle.contains({2, 8}),
         "a Rectangle must not contain the cells just outside any of its edges");
  expect(rectangle.intersects(terminal::Rectangle({5, 7}, {1, 1})) && rectangle.intersects(terminal::Rectangle({0, 0}, {3, 4})),
         "Rectangles that share only a corner cell must intersect");
  expect(!rectangle.intersects(terminal::Rectangle({6, 3}, {2, 5})) && !rectangle.intersects(terminal::Rectangle({2, 8}, {4, 1})),
         "Rectangles that are only adjacent must not intersect");
  expect(terminal::Rectangle{}.empty() && !rectangle.intersects(terminal::Rectangle({3, 4}, {0, 2})), "an empty Rectangle must not intersect anything");
  expect(rectangle == terminal::Rectangle({2, 3}, {4, 5}) && !(rectangle == terminal::Rectangle({2, 3}, {4, 6})),
         "Rectangle equality must compare both position and size");
}

// Verify that Window::relocate moves the derived writable area along with the outer window, which a bare mvwin does not do,
// and that it also moves a Window without a margin.
void test_window_relocate_moves_writable_area()
{
  terminal::Rendition const background_rendition{{}};
  {
    terminal::Margin const margin{.top = 1, .bottom = 2, .left = 3, .right = 1};
    terminal::Window window({8, 12}, {2, 4}, background_rendition, {margin, terminal::ColorPair{}});
    window.relocate({5, 10});
    terminal::Position const outer_origin = window.outer_window().getbegyx();
    terminal::Position const inner_origin = window.getbegyx();
    expect(outer_origin.row() == 5 && outer_origin.col() == 10, "relocate must move the outer window to the requested position");
    expect(inner_origin.row() == 6 && inner_origin.col() == 13, "relocate must keep the writable area at the margin offset inside the outer window");
    expect(window.outer_window().getmaxyx().height() == 8 && window.getmaxyx().width() == 8, "relocate must not change the dimensions");
  }
  {
    terminal::Window window({4, 7}, {1, 2}, background_rendition);
    window.relocate({3, 6});
    terminal::Position const origin = window.getbegyx();
    expect(origin.row() == 3 && origin.col() == 6, "relocate must move a Window without a margin");
  }
}

// Verify that WindowBorder::set_height keeps the bottom-left corner of an existing outer window in place while growing and
// shrinking, redraws the border, and can move the window in the same step.
void test_window_pad_set_height_keeps_bottom_left()
{
  terminal::Margin const margin{.top = 1, .bottom = 1, .left = 1, .right = 1};
  TestWindowPad window_pad(20, {15, 3}, terminal::Rendition{{}}, terminal::Border{margin, terminal::ColorPair{}});
  expect(!window_pad.is_created(), "a WindowPad must not have an outer window before the first set_height");

  // Read the single character at `pos` of the outer window.
  auto character_at = [&](terminal::Position pos) {
    wchar_t buffer[2]{};
    window_pad.outer_window().inwstr(pos, buffer, 1);
    return buffer[0];
  };

  window_pad.set_height(5);
  terminal::Position origin = window_pad.outer_window().getbegyx();
  expect(window_pad.is_created() && origin.row() == 10 && origin.col() == 3 && window_pad.outer_window().getmaxyx().height() == 5,
         "the first set_height must create the outer window above its bottom-left corner");
  wchar_t const side = character_at({1, 0});
  wchar_t const corner = character_at({4, 0});

  window_pad.set_height(8);
  origin = window_pad.outer_window().getbegyx();
  expect(origin.row() == 7 && origin.col() == 3 && window_pad.outer_window().getmaxyx().height() == 8, "growing must keep the bottom-left corner in place");
  expect(side != corner && character_at({4, 0}) == side && character_at({7, 0}) == corner,
         "growing must redraw the border: the old bottom-left corner row becomes part of the left side");

  window_pad.set_height(3);
  origin = window_pad.outer_window().getbegyx();
  expect(origin.row() == 12 && window_pad.outer_window().getmaxyx().height() == 3 && character_at({2, 0}) == corner,
         "shrinking must keep the bottom-left corner in place and redraw the border");

  window_pad.set_height(4, {20, 5});
  origin = window_pad.outer_window().getbegyx();
  expect(origin.row() == 16 && origin.col() == 5 && window_pad.outer_window().getmaxyx().height() == 4,
         "set_height with a new bottom-left must move and resize the window in one step");
}

// Verify that the viewport of a WindowPad with a cursor prefers an extra row for that cursor iff the last line is full and
// the window did not reach its maximum height yet; independent of the height of the margin.
void test_window_pad_preferred_height_makes_room_for_cursor()
{
  constexpr uint32_t max_rows = 17;
  constexpr terminal::columns_t viewport_width = 10;
  terminal::Margin const margin{.top = 1, .bottom = 3, .left = 3, .right = 2};

  TestWindowPad full(viewport_width + margin.width(), {23, 0}, terminal::Rendition{{}}, terminal::Border{margin, terminal::ColorPair{}});
  TestWindowPad not_full(viewport_width + margin.width(), {23, 0}, terminal::Rendition{{}}, terminal::Border{margin, terminal::ColorPair{}});
  auto append_line = [](TestWindowPad& window_pad, std::u8string const& text) {
    auto paragraph = terminal::Paragraph::create({.minimum_width = 1});
    paragraph->append(terminal::TextSpan::create(text));
    window_pad.append(std::move(paragraph));
  };

  uint32_t const maximum_window_height = max_rows + margin.height();
  for (uint32_t rows = 1; rows <= max_rows + 2; ++rows)
  {
    // One row of content per paragraph.
    append_line(full, u8"xxxxxxxxxx");
    append_line(not_full, u8"xxxxxxxxx");
    std::string const with_rows = " with " + std::to_string(rows) + " content rows";

    full.generate_surface(true, false);
    expect(full.preferred_window_height(maximum_window_height) == std::min(rows + 1, max_rows) + margin.height(),
           "a full last line must add a row for the cursor, up to the maximum viewport height," + with_rows);
    full.generate_surface(false, false);
    expect(full.preferred_window_height(maximum_window_height) == std::min(rows, max_rows) + margin.height(),
           "a pad without a cursor must not add a row" + with_rows);
    not_full.generate_surface(true, false);
    expect(not_full.preferred_window_height(maximum_window_height) == std::min(rows, max_rows) + margin.height(),
           "a last line with room for the cursor must not add a row" + with_rows);
  }
}

// Resize the active screen through Context, checking geometry and rejection of invalid dimensions before restoring its original size.
void test_context_resizeterm()
{
  auto& context = ava::core::Application::instance().terminal_context();
  auto const original = context.size();
  expect(!terminal::Context::is_term_resized(static_cast<int>(original.height()), static_cast<int>(original.width())),
         "Context resize query must recognize the current screen size");
  expect(terminal::Context::resizeterm(18, 72), "Context resize must accept positive screen dimensions");
  expect(context.rows() == 18 && context.cols() == 72 && context.stdscr().getmaxyx().height() == 18 && context.stdscr().getmaxyx().width() == 72,
         "Context resize must update both screen geometry and stdscr dimensions");
  expect(!terminal::Context::is_term_resized(18, 72) && terminal::Context::is_term_resized(19, 72) && terminal::Context::is_term_resized(18, 73) &&
             !terminal::Context::is_term_resized(0, 72) && context.rows() == 18 && context.cols() == 72,
         "Context resize query must detect either dimension changing without modifying the screen");
  expect(!terminal::Context::resizeterm(0, 72) && !terminal::Context::resizeterm(18, -1) && context.rows() == 18 && context.cols() == 72,
         "Context resize must reject non-positive dimensions without changing screen geometry");
  expect(terminal::Context::resizeterm(static_cast<int>(original.height()), static_cast<int>(original.width())),
         "Context resize test must restore the original screen dimensions");
}

// Verify escape reads return decoded characters, including NUL and Unicode, without encoding them or accepting unrelated special keys.
void test_escape_sequence_character_reads()
{
  auto& context = ava::core::Application::instance().terminal_context();
  auto const original = context.size();
  terminal::ScopedTimeout timeout(context.stdscr(), std::chrono::milliseconds(0));
  static_cast<void>(terminal::Context::flushinp());
  for (wchar_t character : {L'[', L'\x7f', L'\u00e9', L'\0'})
  {
    terminal::BasicWindow::unget_wch(character);
    auto const decoded = context.stdscr().read_escape_sequence_character();
    expect(decoded && *decoded == character, "escape reads must preserve decoded wide characters without converting them to bytes");
  }
  expect(!context.stdscr().read_escape_sequence_character(), "escape reads must return nullopt when no input is available");
  expect(terminal::Context::resizeterm(static_cast<int>(original.height()) + 1, static_cast<int>(original.width())),
         "escape read regression must enqueue a native resize key");
  expect(!context.stdscr().read_escape_sequence_character(), "escape reads must reject native resize keys rather than returning their numeric key code");
  expect(terminal::Context::resizeterm(static_cast<int>(original.height()), static_cast<int>(original.width())),
         "escape read regression must restore the original screen dimensions");
  static_cast<void>(terminal::Context::flushinp());
}

// Verify that read_curses_input reads everything, including the rest of an escape sequence or paste, from the window that is passed,
// and that a ScopedTimeout only changes the timeout of its own window.
void test_input_is_read_from_given_window()
{
  using namespace ava::tui::runtime_input;
  auto& stdscr = ava::core::Application::instance().terminal_context().stdscr();
  terminal::Window window({4, 7}, {1, 2}, terminal::Rendition{{}});
  int const stdscr_delay = stdscr.getdelay();
  int const window_delay = window.getdelay();
  {
    terminal::ScopedTimeout timeout(window, std::chrono::milliseconds(50));
    expect(window.getdelay() == 50 && stdscr.getdelay() == stdscr_delay, "a ScopedTimeout must not change the timeout of another window");
  }
  expect(window.getdelay() == window_delay, "a ScopedTimeout must restore the timeout of its window");

  // ncurses refreshes a touched window when reading from it: that reveals which window was read from.
  reset_input_decoder();
  static_cast<void>(terminal::Context::flushinp());
  for (std::string_view bytes : {"x", "\x1b[1;5D", "\x1b[200~pasted\x1b[201~"})
  {
    for (auto it = bytes.rbegin(); it != bytes.rend(); ++it)
      terminal::BasicWindow::unget_wch(static_cast<unsigned char>(*it));
    stdscr.touchwin();
    window.touchwin();
    auto const polled = read_curses_input(window);
    expect(polled.kind == InputPollKind::Input, "input must be readable from another window than stdscr");
    expect(!window.is_wintouched(), "the passed window must be read from");
    expect(stdscr.is_wintouched(), "stdscr must not be read from when another window is passed");
    expect(window.getdelay() == window_delay && stdscr.getdelay() == stdscr_delay, "reading input must leave all timeouts as they were");
  }
  expect(read_curses_input(window).kind == InputPollKind::Empty, "each sequence must be read as a single input");
  stdscr.untouchwin();
}

} // namespace

// A TuiWindow without content.
class EmptyTuiWindow final : public ava::tui::TuiWindow
{
 public:
  using ava::tui::TuiWindow::TuiWindow;

  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT

 private:
  void render() override { }
};

// Verify that TuiWindow::stage_cursor puts the cursor of the virtual screen at the cursor of the writable area,
// which is inside the margin.
void test_tui_window_stage_cursor()
{
  ava::tui::TuiWindowManager manager(nullptr);
  terminal::Margin const margin{.top = 1, .bottom = 2, .left = 3, .right = 1};
  EmptyTuiWindow window(manager, ava::tui::TuiWindowPlacement::Tiled, std::nullopt, {8, 12}, {2, 4}, terminal::Rendition{{}}, {margin, terminal::ColorPair{}});
  window.move({1, 2});
  window.stage_cursor();
  std::optional<terminal::Position> const cursor = terminal::Context::getsyx();
  expect(cursor && *cursor == terminal::Position(2 + 1 + 1, 4 + 3 + 2), "stage_cursor must put the cursor at the cursor of the writable area");
  terminal::Context::setsyx();
}

// Verify that WindowPad::cursor_screen_position takes the part of the pad that was shown by the last stage into account,
// and that it returns nothing before the first stage, for a cursor outside of that part, and after the pad was rebuilt.
void test_window_pad_cursor_screen_position()
{
  terminal::Margin const margin{.top = 1, .bottom = 1, .left = 2, .right = 1};
  TestWindowPad window_pad(13, {20, 3}, terminal::Rendition{{}}, terminal::Border{margin, terminal::ColorPair{}});
  for (int line = 0; line < 10; ++line)
  {
    auto paragraph = terminal::Paragraph::create({.minimum_width = 1});
    paragraph->append(terminal::TextSpan::create(u8"xxxx"));
    window_pad.append(std::move(paragraph));
  }
  window_pad.generate(false, false, std::numeric_limits<uint32_t>::max());
  // A viewport of 4 rows of the 10 content rows, starting at screen position (20 - 6 + 1, 3 + 2) = (15, 5).
  window_pad.set_height(6);
  expect(!window_pad.cursor_screen_position(), "a pad that was not staged must not have a cursor position on the screen");

  window_pad.stage(terminal::ScrollPosition::begin);
  window_pad.pad().move({2, 3});
  std::optional<terminal::Position> position = window_pad.cursor_screen_position();
  expect(position && *position == terminal::Position(15 + 2, 5 + 3), "the cursor must be relative to the top row of the shown part of the pad");

  // Showing the end shows pad rows 6 to 9.
  window_pad.stage(terminal::ScrollPosition::end);
  expect(!window_pad.cursor_screen_position(), "a cursor above the shown part of the pad must not have a position on the screen");
  window_pad.pad().move({7, 3});
  position = window_pad.cursor_screen_position();
  expect(position && *position == terminal::Position(15 + 1, 5 + 3), "the cursor must be relative to the top row of the scrolled pad");

  window_pad.generate(false, false, std::numeric_limits<uint32_t>::max());
  expect(!window_pad.cursor_screen_position(), "a rebuilt pad that was not staged again must not have a cursor position on the screen");
}

// Configure the terminal before the Application initializes the Context used by window tests.
void prepare_terminal_window_tests(FILE*, FILE*)
{
  static_cast<void>(setenv("TERM", "xterm-256color", 1));
}

void run_terminal_window_tests()
{
  test_context_cursor_settings();
  test_rendition_italic_reverse_round_trip();
  test_margin_aware_window_geometry_and_lifetime();
  test_rectangle_contains_and_intersects();
  test_window_relocate_moves_writable_area();
  test_window_pad_set_height_keeps_bottom_left();
  test_window_pad_preferred_height_makes_room_for_cursor();
  test_tui_window_stage_cursor();
  test_window_pad_cursor_screen_position();
  test_context_resizeterm();
  test_escape_sequence_character_reads();
  test_input_is_read_from_given_window();
}

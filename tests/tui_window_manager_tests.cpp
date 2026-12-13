// Exercise TuiWindowManager with fake windows: hit testing, focus, frame requests, frame phases, overlays and input routing.
#include "sys.h"
#include "tests/support/test_harness.h"
#include "ava/tui/TuiWindowBase.h"
#include "ava/tui/TuiWindowManager.h"
#include "ava/tui/terminal.h"
#include "ava/tui/terminal/Context.h"
#include "ava/core/Application.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using ava::tui::InputEvent;
using ava::tui::TuiInputOutcome;
using ava::tui::TuiWindowBase;
using ava::tui::TuiWindowManager;
using ava::tui::TuiWindowPlacement;
using ava::tui::terminal::Key;
using ava::tui::terminal::Position;
using ava::tui::terminal::Rectangle;

using Log = std::vector<std::string>;

// Return the entries of `log` separated by spaces, for failure messages.
std::string join(Log const& log)
{
  std::string result;
  for (std::string const& entry : log)
    result += (result.empty() ? "" : " ") + entry;
  return result;
}

// A TuiWindowBase without ncurses windows that appends every call made by the manager to a shared log.
class FakeWindow final : public TuiWindowBase
{
 public:
  // Register a window called `name` with `manager` at `outer_rectangle`, logging to `log`.
  // An empty `outer_rectangle` makes a window that is not placed yet, like a TuiWindowPad before its first render: its rectangle is not valid.
  FakeWindow(std::string name, Log& log, TuiWindowManager& manager, TuiWindowPlacement placement, Rectangle outer_rectangle,
             std::optional<int> modal_priority = std::nullopt)
      : TuiWindowBase(manager, placement, modal_priority), name_(std::move(name)), log_(log), rectangle_in_terminal_(outer_rectangle)
  {
    if (!outer_rectangle.empty())
      outer_rectangle_changed(outer_rectangle);
  }

  // A fake window has no ncurses window of its own; the manager does not read input.
  ava::tui::terminal::BasicWindow& input_window() override { return ava::core::Application::instance().terminal_context().stdscr(); }
  // A fake window has no cursor; only paint_frame places the cursor, and these tests use stage_frame.
  void stage_cursor() override { }
  // A fake window fits in a single row; by default it takes all rows that are left in its column.
  uint32_t minimum_height() const override final { return 1; }
  uint32_t preferred_height() const override final { return preferred; }

  // The value returned by preferred_height().
  uint32_t preferred = std::numeric_limits<uint32_t>::max();
  // If set, the next render() changes `preferred` into this value, like a TuiWindowPad whose content grew.
  std::optional<uint32_t> preferred_after_render;

  // The local position passed to the last handle_mouse call.
  std::optional<Position> last_local;

  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT

 private:
  void render() override
  {
    log_.push_back(name_ + ".render");
    if (preferred_after_render)
    {
      preferred = *std::exchange(preferred_after_render, std::nullopt);
      preferred_height_changed();
    }
  }
  void move_to(Position outer_top_left) override
  {
    log_.push_back(name_ + ".move");
    outer_rectangle_changed({outer_top_left, outer_rectangle().size()});
    mark_needs_stage();
  }
  // Like a TuiWindow: the content must be drawn again at the new size.
  void resize_to(Rectangle outer_rectangle) override
  {
    log_.push_back(name_ + ".resize");
    outer_rectangle_changed(outer_rectangle);
    force_placement_ = false;
    mark_content_dirty();
  }
  // Like a TuiWindow: go back to the rectangle that the window was constructed with, which must be drawn again.
  // A window that was constructed without a rectangle stays not placed.
  void place_in_terminal() override
  {
    log_.push_back(name_ + ".place");
    if (rectangle_in_terminal_.empty())
      return;
    outer_rectangle_changed(rectangle_in_terminal_);
    force_placement_ = false;
    mark_content_dirty();
  }
  void stage() override { log_.push_back(name_ + ".stage"); }
  void touch() override { log_.push_back(name_ + ".touch"); }
#if CW_DEBUG
  // A fake window has no ncurses window: its cached rectangle is the real one, if it was placed.
  Rectangle ncurses_outer_rectangle() const override { return outer_rectangle_valid_ ? outer_rectangle() : Rectangle{}; }
#endif
  void focus_changed(bool focused) override { log_.push_back(name_ + (focused ? ".focus" : ".unfocus")); }
  TuiInputOutcome handle_key(InputEvent const&) override
  {
    log_.push_back(name_ + ".key");
    return TuiInputOutcome::Handled;
  }
  TuiInputOutcome handle_mouse(InputEvent const&, std::optional<Position> local) override
  {
    log_.push_back(name_ + ".mouse");
    last_local = local;
    return TuiInputOutcome::Handled;
  }

  std::string const name_;
  Log& log_;
  Rectangle const rectangle_in_terminal_;       // The rectangle that place_in_terminal gives this window.
};

// Return an event for `key` with the pointer at 1-based `row` and `column` (0 means no position).
InputEvent make_event(Key key, std::size_t row = 0, std::size_t column = 0)
{
  return InputEvent{.key = key, .character = '\0', .text = {}, .mouse_column = column, .mouse_row = row};
}

// Verify that hit testing returns the top-most visible window: an overlay over the tiled windows, ignoring disabled windows.
void test_hit_testing_follows_z_order()
{
  Log log;
  TuiWindowManager manager(nullptr);
  FakeWindow transcript("transcript", log, manager, TuiWindowPlacement::Tiled, {{0, 0}, {20, 80}});
  FakeWindow composer("composer", log, manager, TuiWindowPlacement::Tiled, {{20, 0}, {4, 80}});
  FakeWindow modal("modal", log, manager, TuiWindowPlacement::Overlay, {{5, 10}, {6, 40}}, 10);
  transcript.enable();
  composer.enable();

  expect(manager.window_at({2, 5}) == &transcript && manager.window_at({21, 0}) == &composer, "window_at must find the tiled window at a position");
  expect(manager.window_at({24, 0}) == nullptr && manager.window_at({6, 20}) == &transcript, "window_at must ignore disabled windows and empty space");
  modal.enable();
  expect(manager.window_at({6, 20}) == &modal && manager.window_at({2, 5}) == &transcript, "window_at must find a visible overlay first, but only inside it");
  composer.disable();
  expect(manager.window_at({21, 0}) == nullptr, "window_at must ignore a window after it was disabled");
}

// Verify that the focus goes to the enabled modal with the highest priority, and back to the default focus, notifying both sides,
// and that a tiled modal suspends a lower-priority overlay.
void test_focus_follows_modal_priority()
{
  Log log;
  TuiWindowManager manager(nullptr);
  FakeWindow composer("composer", log, manager, TuiWindowPlacement::Tiled, {{20, 0}, {4, 80}});
  FakeWindow prompt("prompt", log, manager, TuiWindowPlacement::Tiled, {{16, 0}, {4, 80}}, 20);
  FakeWindow settings("settings", log, manager, TuiWindowPlacement::Overlay, {{2, 10}, {10, 60}}, 10);
  composer.enable();
  manager.set_default_focus(composer);
  expect(manager.focused_window() == &composer && log == Log{"composer.focus"}, "the enabled default focus must get the focus: got " + join(log));

  log.clear();
  settings.enable();
  expect(manager.focused_window() == &settings && log == Log{"composer.unfocus", "settings.focus"},
         "an enabled modal overlay must take the focus from the default focus: got " + join(log));

  log.clear();
  prompt.enable();
  expect(manager.focused_window() == &prompt && log == Log{"settings.unfocus", "prompt.focus"},
         "a higher-priority modal must take the focus: got " + join(log));
  expect(manager.window_at({5, 20}) == nullptr, "an overlay must be suspended (not hit-tested) while a higher-priority tiled modal has the focus");

  log.clear();
  prompt.disable();
  settings.disable();
  expect(manager.focused_window() == &composer && log == Log{"prompt.unfocus", "settings.focus", "settings.unfocus", "composer.focus"},
         "disabling the modals must return the focus step by step to the default focus: got " + join(log));
}

// Verify that every mark of an enabled window requests a frame (coalescing them is up to request_frame), that disabled windows
// do not request frames, and that a frame without remaining work does not request another one.
void test_frame_requests()
{
  Log log;
  int requests = 0;
  TuiWindowManager manager([&]() { ++requests; });
  FakeWindow composer("composer", log, manager, TuiWindowPlacement::Tiled, {{20, 0}, {4, 80}});
  FakeWindow disabled("disabled", log, manager, TuiWindowPlacement::Tiled, {{0, 0}, {20, 80}});
  manager.stage_frame();
  requests = 0;

  disabled.mark_content_dirty();
  expect(requests == 0, "marking a disabled window must not request a frame");
  composer.enable();
  composer.mark_content_dirty();
  composer.mark_needs_stage();
  composer.mark_content_dirty();
  expect(requests == 4, "enabling and every mark of an enabled window must request a frame");
  manager.stage_frame();
  expect(requests == 4, "a frame that leaves no work behind must not request another frame");
  composer.mark_needs_stage();
  expect(requests == 5, "a mark after a frame must request a new frame");
}

// Verify the phases of a frame: first render dirty windows, then stage in z-order (registration order within a layer),
// whichever window has the focus. Also verify that a window that was not placed yet is asked to place itself, once,
// and is not staged while it is not placed.
void test_frame_renders_then_stages_in_z_order()
{
  Log log;
  TuiWindowManager manager(nullptr);
  FakeWindow transcript("transcript", log, manager, TuiWindowPlacement::Tiled, {{0, 0}, {16, 80}});
  FakeWindow composer("composer", log, manager, TuiWindowPlacement::Tiled, {{20, 0}, {4, 80}});
  FakeWindow dock("dock", log, manager, TuiWindowPlacement::Tiled, {{16, 0}, {4, 80}});
  FakeWindow unplaced("unplaced", log, manager, TuiWindowPlacement::Tiled, {});
  transcript.enable();
  composer.enable();
  dock.enable();
  unplaced.enable();
  manager.set_default_focus(composer);
  manager.stage_frame();
  expect(log == Log{"composer.focus", "unplaced.place", "transcript.touch", "transcript.stage", "composer.touch", "composer.stage", "dock.touch", "dock.stage"},
         "the first frame must place the window that was not placed, then touch and stage every enabled, placed window in z-order: got " + join(log));

  log.clear();
  dock.mark_needs_stage();
  composer.mark_content_dirty();
  transcript.mark_content_dirty();
  unplaced.mark_content_dirty();
  manager.stage_frame();
  expect(log == Log{"transcript.render", "composer.render", "unplaced.render", "transcript.stage", "composer.stage", "dock.stage"},
         "a frame must render dirty windows before staging in z-order: got " + join(log));
}

// Verify that windows below the visible overlay keep being rendered and staged, with the overlay staged (and touched if
// overlapped) on top of them, and that they are touched and staged once the overlay is disabled or destroyed.
void test_overlay_stays_on_top_and_reexposes()
{
  Log log;
  int requests = 0;
  TuiWindowManager manager([&]() { ++requests; });
  FakeWindow transcript("transcript", log, manager, TuiWindowPlacement::Tiled, {{0, 0}, {20, 80}});
  FakeWindow composer("composer", log, manager, TuiWindowPlacement::Tiled, {{20, 0}, {4, 80}});
  transcript.enable();
  composer.enable();
  manager.set_default_focus(composer);
  {
    FakeWindow modal("modal", log, manager, TuiWindowPlacement::Overlay, {{5, 10}, {6, 40}}, 10);
    manager.stage_frame();
    log.clear();

    modal.enable();
    manager.stage_frame();
    expect(log == Log{"composer.unfocus", "modal.focus", "modal.touch", "modal.stage"},
           "enabling an overlay must focus, touch and stage it, and nothing else: got " + join(log));

    log.clear();
    requests = 0;
    transcript.mark_content_dirty();
    manager.stage_frame();
    expect(log == Log{"transcript.render", "transcript.stage", "modal.touch", "modal.stage"},
           "a window below the overlay must be rendered and staged, followed by the touched overlay: got " + join(log));
    expect(requests == 1, "a frame that leaves no work behind must not request another frame");

    log.clear();
    composer.mark_needs_stage();
    manager.stage_frame();
    expect(log == Log{"composer.stage"}, "staging a window that does not overlap the overlay must not touch or stage the overlay: got " + join(log));

    log.clear();
    modal.disable();
    manager.stage_frame();
    expect(log == Log{"modal.unfocus", "composer.focus", "transcript.touch", "transcript.stage"},
           "disabling the overlay must touch and stage what it overlapped, and nothing else: got " + join(log));

    modal.enable();
    manager.stage_frame();
    log.clear();
  }
  manager.stage_frame();
  expect(log == Log{"composer.focus", "transcript.touch", "transcript.stage"}, "destroying a visible overlay must re-expose what it covered: got " + join(log));
}

// Return true iff `window` has outer rectangle `rectangle`.
bool is_at(TuiWindowBase const& window, Rectangle const& rectangle)
{
  return window.outer_rectangle() == rectangle;
}

// Verify the layout of a column with several windows, bottom-up: every enabled window first gets its minimum height, then
// the rows that are left go to the windows in order from the bottom, each up to its preferred height; the top-most
// window prefers all rows, so it takes the rest. A window that only moved is moved; a window whose size changed is
// resized and rendered again. Also verify that a window for which not even its minimum height is left is squeezed out,
// and that it comes back touched.
void test_column_layout()
{
  Log log;
  TuiWindowManager manager(nullptr);
  FakeWindow composer("composer", log, manager, TuiWindowPlacement::Tiled, {});
  FakeWindow dock("dock", log, manager, TuiWindowPlacement::Tiled, {});
  FakeWindow transcript("transcript", log, manager, TuiWindowPlacement::Tiled, {});
  std::size_t const column = manager.add_column();
  manager.push_to_column(column, composer);
  manager.push_to_column(column, dock);
  manager.push_to_column(column, transcript);
  composer.preferred = 4;
  dock.preferred = 3;
  composer.enable();
  dock.enable();
  transcript.enable();
  manager.set_default_focus(composer);
  manager.set_column_area(column, {{0, 0}, {24, 80}});
  manager.stage_frame();
  expect(log == Log{"composer.focus", "composer.resize", "dock.resize", "transcript.resize", "composer.render", "dock.render", "transcript.render",
                    "composer.touch", "composer.stage", "dock.touch", "dock.stage", "transcript.touch", "transcript.stage"},
         "the first layout must resize every window bottom-up, then render, touch and stage them in z-order: got " + join(log));
  expect(is_at(composer, {{20, 0}, {4, 80}}) && is_at(dock, {{17, 0}, {3, 80}}) && is_at(transcript, {{0, 0}, {17, 80}}),
         "the windows must be stacked bottom-up with their preferred height, the top-most taking the remaining rows");

  // The composer gets more content, which makes it prefer six rows.
  log.clear();
  composer.preferred_after_render = 6;
  composer.mark_content_dirty();
  manager.stage_frame();
  expect(log == Log{"composer.render", "composer.resize", "dock.move", "transcript.resize", "composer.render", "transcript.render", "composer.stage",
                    "dock.stage", "transcript.stage"},
         "a growing window must move the window above it that keeps its size, and resize the one that does not: got " + join(log));
  expect(is_at(composer, {{18, 0}, {6, 80}}) && is_at(dock, {{15, 0}, {3, 80}}) && is_at(transcript, {{0, 0}, {15, 80}}),
         "the windows above a growing window must move up");

  log.clear();
  dock.disable();
  manager.stage_frame();
  expect(log == Log{"transcript.resize", "transcript.render", "transcript.stage"} && is_at(transcript, {{0, 0}, {18, 80}}),
         "the top-most window must take the rows of a disabled window: got " + join(log));

  log.clear();
  manager.set_column_area(column, {{0, 0}, {24, 60}});
  manager.stage_frame();
  expect(log == Log{"composer.resize", "transcript.resize", "composer.render", "transcript.render", "composer.stage", "transcript.stage"} &&
             is_at(composer, {{18, 0}, {6, 60}}) && is_at(transcript, {{0, 0}, {18, 60}}),
         "a column that changes width must resize and render its windows: got " + join(log));

  // Four rows: both windows get their minimum height (one row), and the remaining two rows go to the bottom window.
  log.clear();
  manager.set_column_area(column, {{0, 0}, {4, 60}});
  manager.stage_frame();
  expect(log == Log{"composer.resize", "transcript.resize", "composer.render", "transcript.render", "composer.stage", "transcript.stage"} &&
             is_at(composer, {{1, 0}, {3, 60}}) && is_at(transcript, {{0, 0}, {1, 60}}),
         "a low column must give every window its minimum height before giving any window more: got " + join(log));

  // One row: only the bottom window gets its minimum height; the transcript is squeezed out.
  log.clear();
  manager.set_column_area(column, {{0, 0}, {1, 60}});
  manager.stage_frame();
  expect(log == Log{"composer.resize", "composer.render", "composer.stage"} && is_at(composer, {{0, 0}, {1, 60}}),
         "a window must be limited to the available height: got " + join(log));
  expect(manager.window_at({0, 0}) == &composer, "a window without rows left must be squeezed out of hit testing");

  log.clear();
  manager.set_column_area(column, {{0, 0}, {24, 60}});
  manager.stage_frame();
  expect(log == Log{"composer.resize", "transcript.resize", "composer.render", "transcript.render", "composer.stage", "transcript.touch", "transcript.stage"} &&
             is_at(composer, {{18, 0}, {6, 60}}) && is_at(transcript, {{0, 0}, {18, 60}}),
         "a squeezed window must regain its height, and a squeezed-out window must come back touched: got " + join(log));
}

// Verify a column with a single window, which gets the whole area of the column. The column is only laid out when its
// area changed or the window was enabled or disabled. A window that only moves is moved and staged, not rendered;
// a window whose size changes is resized, and then rendered and staged once in the same frame.
void test_single_window_column()
{
  Log log;
  int requests = 0;
  TuiWindowManager manager([&]() { ++requests; });
  FakeWindow screen("screen", log, manager, TuiWindowPlacement::Tiled, {{0, 0}, {24, 80}});
  std::size_t const column = manager.add_column();
  manager.push_to_column(column, screen);
  screen.enable();
  manager.set_default_focus(screen);
  manager.stage_frame();
  expect(log == Log{"screen.focus"} && manager.window_at({0, 0}) == nullptr, "a window in a column without area must not be visible: got " + join(log));

  log.clear();
  manager.set_column_area(column, {{0, 0}, {24, 80}});
  manager.stage_frame();
  expect(log == Log{"screen.touch", "screen.stage"} && is_at(screen, {{0, 0}, {24, 80}}),
         "a window that already has the rectangle of its column must only be staged: got " + join(log));

  log.clear();
  requests = 0;
  manager.set_column_area(column, {{0, 0}, {24, 80}});
  manager.stage_frame();
  expect(requests == 0 && log.empty(), "an unchanged area must not request a frame, nor lay out the column again: got " + join(log));

  log.clear();
  manager.set_column_area(column, {{2, 3}, {24, 80}});
  manager.stage_frame();
  expect(log == Log{"screen.move", "screen.stage"} && is_at(screen, {{2, 3}, {24, 80}}),
         "a window that keeps its size must only be moved and staged: got " + join(log));

  log.clear();
  requests = 0;
  manager.set_column_area(column, {{0, 0}, {30, 100}});
  expect(requests == 1, "a changed area must request a frame");
  manager.stage_frame();
  expect(log == Log{"screen.resize", "screen.render", "screen.stage"} && is_at(screen, {{0, 0}, {30, 100}}),
         "a window whose size changes must be resized, then rendered and staged once: got " + join(log));
  expect(requests == 1, "a frame that leaves no work behind must not request another frame");

  log.clear();
  screen.disable();
  manager.stage_frame();
  screen.enable();
  manager.stage_frame();
  expect(log == Log{"screen.unfocus", "screen.focus", "screen.touch", "screen.stage"} && is_at(screen, {{0, 0}, {30, 100}}),
         "a window that is enabled again in the same area must only be touched and staged: got " + join(log));
}

// Verify that a window in a column gets its preferred height when there is room for it, the top-most window the rest;
// and that a render() that changes the preferred height of a window lays out its column again in the same frame.
void test_preferred_height_change_relayouts_in_same_frame()
{
  Log log;
  int requests = 0;
  TuiWindowManager manager([&]() { ++requests; });
  FakeWindow composer("composer", log, manager, TuiWindowPlacement::Tiled, {});
  FakeWindow transcript("transcript", log, manager, TuiWindowPlacement::Tiled, {});
  composer.preferred = 3;
  std::size_t const column = manager.add_column();
  manager.push_to_column(column, composer);
  manager.push_to_column(column, transcript);
  composer.enable();
  transcript.enable();
  manager.set_column_area(column, {{0, 0}, {24, 80}});
  manager.stage_frame();
  expect(is_at(composer, {{21, 0}, {3, 80}}) && is_at(transcript, {{0, 0}, {21, 80}}),
         "the composer must get its preferred height and the transcript the rows above it");

  log.clear();
  requests = 0;
  composer.preferred_after_render = 5;
  composer.mark_content_dirty();
  expect(requests == 1, "marking the content dirty must request a frame");
  manager.stage_frame();
  expect(log == Log{"composer.render", "composer.resize", "transcript.resize", "composer.render", "transcript.render", "composer.stage", "transcript.stage"},
         "a changed preferred height must lay out the column again before staging: got " + join(log));
  expect(is_at(composer, {{19, 0}, {5, 80}}) && is_at(transcript, {{0, 0}, {19, 80}}), "the composer must grow and the transcript shrink in the same frame");
  expect(requests == 1, "a frame that leaves no work behind must not request another frame");

  log.clear();
  composer.disable();
  composer.preferred = 7;
  manager.stage_frame();
  expect(is_at(transcript, {{0, 0}, {24, 80}}), "the transcript must take the rows of a disabled composer: got " + join(log));
}

// Verify input routing: keys to the focused window, wheel to the wheel target, clicks to the window under the pointer with
// local coordinates; and everything to a visible modal overlay.
void test_input_routing()
{
  Log log;
  TuiWindowManager manager(nullptr);
  FakeWindow transcript("transcript", log, manager, TuiWindowPlacement::Tiled, {{0, 0}, {20, 80}});
  FakeWindow composer("composer", log, manager, TuiWindowPlacement::Tiled, {{20, 0}, {4, 80}});
  FakeWindow modal("modal", log, manager, TuiWindowPlacement::Overlay, {{5, 10}, {6, 40}}, 10);
  transcript.enable();
  composer.enable();
  manager.set_default_focus(composer);
  manager.set_wheel_target(transcript);
  log.clear();

  expect(manager.dispatch(make_event(Key::Enter)) == TuiInputOutcome::Handled && log == Log{"composer.key"}, "keys must go to the focused window");
  log.clear();
  static_cast<void>(manager.dispatch(make_event(Key::MouseWheelUp, 22, 1)));
  expect(log == Log{"transcript.mouse"}, "wheel events must go to the wheel target, even over another window: got " + join(log));
  log.clear();
  static_cast<void>(manager.dispatch(make_event(Key::MouseLeftPress, 22, 3)));
  expect(log == Log{"composer.mouse"} && composer.last_local && composer.last_local->row() == 1 && composer.last_local->col() == 2,
         "clicks must go to the window under the pointer, with window-local coordinates: got " + join(log));
  expect(manager.dispatch(make_event(Key::MouseLeftPress, 30, 1)) == TuiInputOutcome::Pass, "a click outside every window must pass");

  modal.enable();
  log.clear();
  static_cast<void>(manager.dispatch(make_event(Key::Enter)));
  static_cast<void>(manager.dispatch(make_event(Key::MouseWheelDown, 22, 1)));
  static_cast<void>(manager.dispatch(make_event(Key::MouseLeftPress, 1, 1)));
  bool const outside_local_empty = !modal.last_local;
  static_cast<void>(manager.dispatch(make_event(Key::MouseLeftPress, 7, 13)));
  expect(log == Log{"modal.key", "modal.mouse", "modal.mouse", "modal.mouse"}, "a visible modal overlay must receive all input: got " + join(log));
  expect(outside_local_empty && modal.last_local && modal.last_local->row() == 1 && modal.last_local->col() == 2,
         "a modal overlay must get no local position for clicks outside of it, and a local one inside");
}

// After a resize of the terminal every window in a column must be given its rectangle again, also when that did not change:
// ncurses might have changed the size of its windows. A window that is disabled at that time gets it when it is enabled.
void test_terminal_resized_resizes_windows_in_columns()
{
  Log log;
  int requests = 0;
  TuiWindowManager manager([&]() { ++requests; });
  FakeWindow screen("screen", log, manager, TuiWindowPlacement::Tiled, {{0, 0}, {24, 60}});
  FakeWindow side("side", log, manager, TuiWindowPlacement::Tiled, {{0, 60}, {24, 20}});
  std::size_t const main_column = manager.add_column();
  std::size_t const side_column = manager.add_column();
  manager.push_to_column(main_column, screen);
  manager.push_to_column(side_column, side);
  manager.set_column_area(main_column, {{0, 0}, {24, 60}});
  manager.set_column_area(side_column, {{0, 60}, {24, 20}});
  screen.enable();
  manager.stage_frame();

  log.clear();
  requests = 0;
  manager.terminal_resized();
  expect(requests == 1, "a resize of the terminal must request a frame");
  manager.stage_frame();
  expect(log == Log{"screen.resize", "screen.render", "screen.stage"} && is_at(screen, {{0, 0}, {24, 60}}),
         "a window must be resized after a resize of the terminal, even if its rectangle did not change: got " + join(log));

  log.clear();
  side.enable();
  manager.stage_frame();
  expect(log == Log{"side.resize", "side.render", "side.touch", "side.stage"} && is_at(side, {{0, 60}, {24, 20}}),
         "a window that was disabled during a resize of the terminal must be resized when it is enabled: got " + join(log));

  log.clear();
  side.disable();
  side.enable();
  manager.stage_frame();
  expect(log == Log{"side.touch", "side.stage"}, "a resize of the terminal must resize a window only once: got " + join(log));
}

// After a resize of the terminal every window that is not in a column must place itself again (see place_in_terminal),
// in the first frame in which it is enabled: also a suspended overlay, and a window that was disabled during the resize.
void test_terminal_resized_places_windows_outside_columns()
{
  Log log;
  TuiWindowManager manager(nullptr);
  FakeWindow screen("screen", log, manager, TuiWindowPlacement::Tiled, {{0, 0}, {24, 80}});
  FakeWindow dialog("dialog", log, manager, TuiWindowPlacement::Overlay, {{5, 10}, {6, 40}}, 10);
  FakeWindow alert("alert", log, manager, TuiWindowPlacement::Overlay, {{8, 20}, {4, 30}}, 20);
  FakeWindow help("help", log, manager, TuiWindowPlacement::Overlay, {{2, 2}, {10, 60}}, 5);
  std::size_t const column = manager.add_column();
  manager.push_to_column(column, screen);
  manager.set_column_area(column, {{0, 0}, {24, 80}});
  screen.enable();
  dialog.enable();
  alert.enable();
  manager.stage_frame();

  log.clear();
  manager.terminal_resized();
  manager.stage_frame();
  expect(log == Log{"dialog.place", "alert.place", "screen.resize", "screen.render", "alert.render", "screen.stage", "alert.touch", "alert.stage"},
         "after a resize of the terminal the enabled overlays, also the suspended one, must place themselves before anything is rendered: got " + join(log));
  expect(is_at(dialog, {{5, 10}, {6, 40}}) && is_at(alert, {{8, 20}, {4, 30}}), "the overlays must be at the rectangle that they placed themselves at");

  log.clear();
  alert.disable();
  manager.stage_frame();
  expect(log == Log{"alert.unfocus", "dialog.focus", "dialog.render", "screen.touch", "screen.stage", "dialog.touch", "dialog.stage"},
         "the suspended overlay must be shown at its place, without placing itself again: got " + join(log));

  // `help` has a lower priority than `dialog`: it is suspended, but it is placed because it is enabled.
  log.clear();
  help.enable();
  manager.stage_frame();
  expect(log == Log{"help.place"}, "an overlay that was disabled during the resize of the terminal must place itself when it is enabled: got " + join(log));

  log.clear();
  help.disable();
  help.enable();
  manager.stage_frame();
  expect(log.empty(), "a window must place itself only once after a resize of the terminal: got " + join(log));
}

} // namespace

void run_tui_window_manager_tests()
{
  test_hit_testing_follows_z_order();
  test_focus_follows_modal_priority();
  test_frame_requests();
  test_frame_renders_then_stages_in_z_order();
  test_overlay_stays_on_top_and_reexposes();
  test_column_layout();
  test_single_window_column();
  test_terminal_resized_resizes_windows_in_columns();
  test_terminal_resized_places_windows_outside_columns();
  test_preferred_height_change_relayouts_in_same_frame();
  test_input_routing();
}

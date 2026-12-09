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
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using ava::tui::InputEvent;
using ava::tui::TuiInputOutcome;
using ava::tui::TuiStackSlot;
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
  FakeWindow(std::string name, Log& log, TuiWindowManager& manager, TuiWindowPlacement placement, Rectangle outer_rectangle,
             std::optional<int> modal_priority = std::nullopt)
      : TuiWindowBase(manager, placement, modal_priority), name_(std::move(name)), log_(log)
  {
    outer_rectangle_changed(outer_rectangle);
  }

  // A fake window has no ncurses window of its own; the manager does not read input.
  ava::tui::terminal::BasicWindow& input_window() override { return ava::core::Application::instance().terminal_context().stdscr(); }
  // A fake window has no cursor; only paint_frame places the cursor, and these tests use stage_frame.
  void stage_cursor() override { }

  // The height that the content of this window needs when it is stacked in a column and does not fill it.
  uint32_t content_height = 1;
  // The local position passed to the last handle_mouse call.
  std::optional<Position> last_local;

  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT

 private:
  void render() override
  {
    log_.push_back(name_ + ".render");
    // Like TuiWindowPad, a fake window determines its own height when rendered.
    if (stack_slot())
      fit_in_slot();
  }
  void move_to_slot() override
  {
    log_.push_back(name_ + ".move");
    fit_in_slot();
  }
  // Place this window in its stack slot, as described for TuiWindowBase::render.
  void fit_in_slot()
  {
    TuiStackSlot const& slot = *stack_slot();
    uint32_t const height = slot.fill ? slot.available_height : std::min(content_height, slot.available_height);
    outer_rectangle_changed({{slot.bottom_left.row() - height, slot.bottom_left.col()}, {height, slot.width}});
  }
  void stage() override { log_.push_back(name_ + ".stage"); }
  void touch() override { log_.push_back(name_ + ".touch"); }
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
};

// Return an event for `key` with the pointer at 1-based `row` and `column` (0 means no position).
InputEvent make_event(Key key, std::size_t row = 0, std::size_t column = 0)
{
  return InputEvent{.key = key, .character = '\0', .text = {}, .mouse_column = column, .mouse_row = row};
}

// Verify that hit testing returns the top-most visible window: an overlay over the tiled windows, ignoring hidden windows.
void test_hit_testing_follows_z_order()
{
  Log log;
  TuiWindowManager manager(nullptr);
  FakeWindow transcript("transcript", log, manager, TuiWindowPlacement::Tiled, {{0, 0}, {20, 80}});
  FakeWindow composer("composer", log, manager, TuiWindowPlacement::Tiled, {{20, 0}, {4, 80}});
  FakeWindow modal("modal", log, manager, TuiWindowPlacement::Overlay, {{5, 10}, {6, 40}}, 10);
  transcript.show();
  composer.show();

  expect(manager.window_at({2, 5}) == &transcript && manager.window_at({21, 0}) == &composer, "window_at must find the tiled window at a position");
  expect(manager.window_at({24, 0}) == nullptr && manager.window_at({6, 20}) == &transcript, "window_at must ignore hidden windows and empty space");
  modal.show();
  expect(manager.window_at({6, 20}) == &modal && manager.window_at({2, 5}) == &transcript, "window_at must find a visible overlay first, but only inside it");
  composer.hide();
  expect(manager.window_at({21, 0}) == nullptr, "window_at must ignore a window after it was hidden");
}

// Verify that the focus goes to the shown modal with the highest priority, and back to the default focus, notifying both sides,
// and that a tiled modal suspends a lower-priority overlay.
void test_focus_follows_modal_priority()
{
  Log log;
  TuiWindowManager manager(nullptr);
  FakeWindow composer("composer", log, manager, TuiWindowPlacement::Tiled, {{20, 0}, {4, 80}});
  FakeWindow prompt("prompt", log, manager, TuiWindowPlacement::Tiled, {{16, 0}, {4, 80}}, 20);
  FakeWindow settings("settings", log, manager, TuiWindowPlacement::Overlay, {{2, 10}, {10, 60}}, 10);
  composer.show();
  manager.set_default_focus(composer);
  expect(manager.focused_window() == &composer && log == Log{"composer.focus"}, "the shown default focus must get the focus: got " + join(log));

  log.clear();
  settings.show();
  expect(manager.focused_window() == &settings && log == Log{"composer.unfocus", "settings.focus"},
         "a shown modal overlay must take the focus from the default focus: got " + join(log));

  log.clear();
  prompt.show();
  expect(manager.focused_window() == &prompt && log == Log{"settings.unfocus", "prompt.focus"},
         "a higher-priority modal must take the focus: got " + join(log));
  expect(manager.window_at({5, 20}) == nullptr, "an overlay must be suspended (not hit-tested) while a higher-priority tiled modal has the focus");

  log.clear();
  prompt.hide();
  settings.hide();
  expect(manager.focused_window() == &composer && log == Log{"prompt.unfocus", "settings.focus", "settings.unfocus", "composer.focus"},
         "hiding the modals must return the focus step by step to the default focus: got " + join(log));
}

// Verify that every mark of a shown window requests a frame (coalescing them is up to request_frame), that hidden windows
// do not request frames, and that a frame without remaining work does not request another one.
void test_frame_requests()
{
  Log log;
  int requests = 0;
  TuiWindowManager manager([&]() { ++requests; });
  FakeWindow composer("composer", log, manager, TuiWindowPlacement::Tiled, {{20, 0}, {4, 80}});
  FakeWindow hidden("hidden", log, manager, TuiWindowPlacement::Tiled, {{0, 0}, {20, 80}});
  manager.stage_frame();
  requests = 0;

  hidden.mark_content_dirty();
  expect(requests == 0, "marking a hidden window must not request a frame");
  composer.show();
  composer.mark_content_dirty();
  composer.mark_needs_stage();
  composer.mark_content_dirty();
  expect(requests == 4, "showing and every mark of a shown window must request a frame");
  manager.stage_frame();
  expect(requests == 4, "a frame that leaves no work behind must not request another frame");
  composer.mark_needs_stage();
  expect(requests == 5, "a mark after a frame must request a new frame");
}

// Verify the phases of a frame: first render dirty windows, then stage in z-order (registration order within a layer),
// whichever window has the focus. Also verify that a window that was not placed yet is not staged.
void test_frame_renders_then_stages_in_z_order()
{
  Log log;
  TuiWindowManager manager(nullptr);
  FakeWindow transcript("transcript", log, manager, TuiWindowPlacement::Tiled, {{0, 0}, {16, 80}});
  FakeWindow composer("composer", log, manager, TuiWindowPlacement::Tiled, {{20, 0}, {4, 80}});
  FakeWindow dock("dock", log, manager, TuiWindowPlacement::Tiled, {{16, 0}, {4, 80}});
  FakeWindow unplaced("unplaced", log, manager, TuiWindowPlacement::Tiled, {});
  transcript.show();
  composer.show();
  dock.show();
  unplaced.show();
  manager.set_default_focus(composer);
  manager.stage_frame();
  expect(log == Log{"composer.focus", "transcript.touch", "transcript.stage", "composer.touch", "composer.stage", "dock.touch", "dock.stage"},
         "the first frame must touch and stage every shown, placed window in z-order: got " + join(log));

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
// overlapped) on top of them, and that they are touched and staged once the overlay is hidden or destroyed.
void test_overlay_stays_on_top_and_reexposes()
{
  Log log;
  int requests = 0;
  TuiWindowManager manager([&]() { ++requests; });
  FakeWindow transcript("transcript", log, manager, TuiWindowPlacement::Tiled, {{0, 0}, {20, 80}});
  FakeWindow composer("composer", log, manager, TuiWindowPlacement::Tiled, {{20, 0}, {4, 80}});
  transcript.show();
  composer.show();
  manager.set_default_focus(composer);
  {
    FakeWindow modal("modal", log, manager, TuiWindowPlacement::Overlay, {{5, 10}, {6, 40}}, 10);
    manager.stage_frame();
    log.clear();

    modal.show();
    manager.stage_frame();
    expect(log == Log{"composer.unfocus", "modal.focus", "modal.touch", "modal.stage"},
           "showing an overlay must focus, touch and stage it, and nothing else: got " + join(log));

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
    modal.hide();
    manager.stage_frame();
    expect(log == Log{"modal.unfocus", "composer.focus", "transcript.touch", "transcript.stage"},
           "hiding the overlay must touch and stage what it overlapped, and nothing else: got " + join(log));

    modal.show();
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

// Verify that a column is laid out bottom-up: each shown window gets the rows above the windows below it, the top-most
// takes the rest; a window is rendered when its content or width changed and only moved when its slot changed.
// Also verify that windows without rows left are squeezed out and come back touched.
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
  composer.content_height = 4;
  dock.content_height = 3;
  composer.show();
  dock.show();
  transcript.show();
  manager.set_default_focus(composer);
  manager.set_column_area(column, {{0, 0}, {24, 80}});
  manager.stage_frame();
  expect(log == Log{"composer.focus", "composer.render", "dock.render", "transcript.render", "composer.touch", "composer.stage", "dock.touch", "dock.stage",
                    "transcript.touch", "transcript.stage"},
         "the first layout must render every window bottom-up: got " + join(log));
  expect(is_at(composer, {{20, 0}, {4, 80}}) && is_at(dock, {{17, 0}, {3, 80}}) && is_at(transcript, {{0, 0}, {17, 80}}),
         "the windows must be stacked bottom-up, the top-most taking the remaining rows");

  log.clear();
  composer.content_height = 6;
  composer.mark_content_dirty();
  manager.stage_frame();
  expect(log == Log{"composer.render", "dock.move", "transcript.move", "composer.stage", "dock.stage", "transcript.stage"},
         "a growing window must move the windows above it without rendering them: got " + join(log));
  expect(is_at(dock, {{15, 0}, {3, 80}}) && is_at(transcript, {{0, 0}, {15, 80}}), "the windows above a growing window must move up");

  log.clear();
  dock.hide();
  manager.stage_frame();
  expect(log == Log{"transcript.move", "transcript.stage"} && is_at(transcript, {{0, 0}, {18, 80}}),
         "the top-most window must take the rows of a hidden window: got " + join(log));

  log.clear();
  manager.set_column_area(column, {{0, 0}, {24, 60}});
  manager.stage_frame();
  expect(log == Log{"composer.render", "transcript.render", "composer.stage", "transcript.stage"},
         "a column that changes width must render its windows: got " + join(log));

  log.clear();
  manager.set_column_area(column, {{0, 0}, {4, 60}});
  manager.stage_frame();
  expect(log == Log{"composer.move", "composer.stage"} && is_at(composer, {{0, 0}, {4, 60}}),
         "a window must be limited to the available height: got " + join(log));
  expect(manager.window_at({0, 0}) == &composer, "a window without rows left must be squeezed out of hit testing");

  log.clear();
  manager.set_column_area(column, {{0, 0}, {24, 60}});
  manager.stage_frame();
  expect(log == Log{"composer.move", "composer.stage", "transcript.touch", "transcript.stage"} && is_at(composer, {{18, 0}, {6, 60}}) &&
             is_at(transcript, {{0, 0}, {18, 60}}),
         "a squeezed window must regain its height, and a squeezed-out window must come back touched: got " + join(log));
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
  transcript.show();
  composer.show();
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

  modal.show();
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

} // namespace

void run_tui_window_manager_tests()
{
  test_hit_testing_follows_z_order();
  test_focus_follows_modal_priority();
  test_frame_requests();
  test_frame_renders_then_stages_in_z_order();
  test_overlay_stays_on_top_and_reexposes();
  test_column_layout();
  test_input_routing();
}

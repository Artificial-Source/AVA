// Registry of the TUI screen regions: hit testing, focus, input routing and per-frame painting of dirty windows.
#pragma once

#include "ava/debug/print_members_on.h"
#include "ava/tui/TuiInputDispatcher.h"
#include "ava/tui/TuiWindowBase.h"
#include "ava/tui/terminal/Rectangle.h"

#include <functional>
#include <optional>
#include <vector>

namespace ava::tui {

struct InputEvent;

// TuiWindowManager
//
// Keeps track of all TuiWindowBase objects, which register themselves upon construction.
//
// Z-order: Tiled windows first, then Overlay windows; within a layer in registration order.
// Overlay windows must be modal. Only one overlay is visible at a time: the active modal, if that is an overlay; every other
// overlay is suspended: not staged, not hit-tested. The windows below the visible overlay keep being rendered and staged;
// the overlay is staged after them. When the overlay goes away, the windows it overlapped are touched and staged again.
//
// Focus: the shown modal window with the highest modal priority (on a tie the one registered last), or else the default
// focus if that is shown.
//
// Columns: tiled windows can be stacked in a column (see add_column), bottom to top; for example the composer, a docked
// prompt and the transcript. The windows of a column share its width and are stacked without gaps from the bottom of
// its area. A column is only laid out when its area changed, a window was added to or removed from it, one of its
// windows was shown or hidden, or the preferred height of one of its shown windows changed (for example because it
// rendered more content). layout_column then decides the height of every window; each shown window that only moved
// is moved (TuiWindowBase::move_to) and each shown window whose size changed is resized (TuiWindowBase::resize_to).
// A window that gets no rows is squeezed out: not rendered, staged or hit-tested.
//
// A frame (paint_frame) consists of three phases:
// 1. lay out the columns that need it (see above), then render() every visible window whose content is dirty; repeated
//    (a few times at most) while rendering changed the preferred height of a window in a column;
// 2. touch() and stage() every visible window that needs it, in z-order. Staging a window overwrites the virtual screen
//    in its area, therefore every window staged after it in the same frame that overlaps it is touched too;
// 3. if the focused window wants a visible terminal cursor, put the cursor of the virtual screen at the cursor of its
//    input_window(); doupdate, make the terminal cursor visible iff the focused window wants that, and let every visible
//    window write the output that ncurses can not draw (write_direct_output), in z-order.
//
// Not copyable or movable: windows keep a reference to their manager. Used by the TUI thread only.
class TuiWindowManager
{
 public:
  // Construct a manager without windows.
  //
  // `request_frame` is called every time a window needs painting (outside of a frame); it must arrange for paint_frame
  // to be called (normally at the next frame deadline), and coalesce requests that arrive before that. It may be empty.
  explicit TuiWindowManager(std::function<void()> request_frame);

  TuiWindowManager(TuiWindowManager const&) = delete;
  TuiWindowManager& operator=(TuiWindowManager const&) = delete;

  // Every registered window must have been destroyed already.
  ~TuiWindowManager();

  // Replace the `request_frame` that was passed to the constructor; an empty one ignores the frame requests from now on.
  void set_request_frame(std::function<void()> request_frame);

  // Let `window` have the focus while no modal window is shown (normally the composer).
  void set_default_focus(TuiWindowBase& window);

  // Send mouse-wheel events to `window` while no modal overlay is visible (normally the transcript).
  void set_wheel_target(TuiWindowBase& window);

  // Add an empty column without an area, and return its index.
  std::size_t add_column();

  // Let column `column` occupy `area` from the next frame on.
  void set_column_area(std::size_t column, terminal::Rectangle area);

  // Stack tiled window `window` in column `column`, on top of the windows that were stacked in it before.
  //
  // A window can be stacked in one column only, and stays there until it is destroyed.
  void push_to_column(std::size_t column, TuiWindowBase& window);

  // Return the top-most visible window that contains `pos`, or nullptr if there is none.
  TuiWindowBase* window_at(terminal::Position pos) const;

  // Return the window that has the focus, or nullptr if there is none.
  TuiWindowBase* focused_window() const { return focused_window_; }

  // Route `event` to a window: keyboard events to the focused window; wheel events to the visible overlay, or else to
  // the wheel target; other mouse events to the visible overlay, or else to the window under the pointer.
  //
  // Returns what that window returned, or TuiInputOutcome::Pass if there was no window to route the event to.
  TuiInputOutcome dispatch(InputEvent const& event);

  // Run phases 1 and 2 of a frame (see above), without updating the terminal.
  void stage_frame();

  // Run a complete frame: stage_frame, followed by phase 3 (see above).
  //
  // Returns false when a window failed to write its direct output to the terminal.
  [[nodiscard]] bool paint_frame();

  AVA_DEBUG_PRINT_MEMBERS_ON

 private:
  // A vertical stack of tiled windows.
  struct Column
  {
    terminal::Rectangle area;                   // The screen area of the column; nothing is laid out while it is empty.
    std::vector<TuiWindowBase*> windows;        // The windows stacked in this column, bottom to top.
    bool needs_layout{false};                   // The column must be laid out in the next frame.

    AVA_DEBUG_PRINT_MEMBERS_ON
  };

  friend class TuiWindowBase;

  // Called by TuiWindowBase.
  void add(TuiWindowBase& window);
  void remove(TuiWindowBase& window);
  void window_needs_frame(TuiWindowBase const& window);
  void window_shown_or_hidden(TuiWindowBase& window);
  void window_preferred_height_changed(TuiWindowBase const& window);
  void window_rectangle_changed();

  // Return the height that every window of `column` gets, in the order of column.windows. Only the heights of the shown
  // windows matter; those add up to at most the height of the area of the column. A shown window that gets 0 rows is squeezed out.
  //
  // Every shown window gets its minimum height, bottom-up, while that fits; the windows that do not fit get 0 rows.
  // The rows that are left go to the windows that got rows, bottom-up, each up to its preferred height.
  std::vector<uint32_t> layout_column(Column const& column) const;
  // Lay out `column` (see layout_column) and move or resize its shown windows accordingly, bottom-up.
  void apply_column_layout(Column& column);

  // Call request_frame_, unless a frame is being painted.
  void need_frame();
  // Return true iff `window` is shown, not squeezed out of its column and not a suspended modal overlay.
  bool is_visible(TuiWindowBase const& window) const;
  // Recompute focused_window_ and visible_overlay_ after a change of the set of shown windows, or of the overlay's rectangle;
  // notify windows that gained or lost the focus and mark windows that were exposed.
  void update_focus_and_overlay();
  // Mark every visible non-overlay window that intersects `area` as needing touch and stage.
  void expose(terminal::Rectangle const& area);
  // Return true iff a visible window has something to render, touch or stage.
  bool has_pending_work() const;

  std::vector<TuiWindowBase*> windows_;                 // All registered windows, in z-order (see above).
  std::vector<Column> columns_;                         // The columns, indexed by the value returned by add_column.
  TuiWindowBase* default_focus_{nullptr};               // Has the focus when no modal is shown.
  TuiWindowBase* wheel_target_{nullptr};                // Receives wheel events when no overlay is visible.
  TuiWindowBase* focused_window_{nullptr};              // The window that was last told it has the focus.
  TuiWindowBase* visible_overlay_{nullptr};             // The overlay that is currently visible, if any.
  terminal::Rectangle visible_overlay_rectangle_;       // The outer rectangle of visible_overlay_ when it was last checked.
  std::optional<bool> cursor_visible_;                  // The last cursor visibility set by paint_frame.
  bool in_frame_{false};                                // True while stage_frame runs.
  std::function<void()> request_frame_;                 // See the constructor and set_request_frame.
};

} // namespace ava::tui

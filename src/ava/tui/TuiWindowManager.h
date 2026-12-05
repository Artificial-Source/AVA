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
// A frame (paint_frame) consists of four phases:
// 1. render() every visible window whose content is dirty;
// 2. call the relayout callback if, since the last relayout, a window changed its outer rectangle (in phase 1 or before),
//    or a tiled window was shown, hidden or destroyed;
// 3. touch() and stage() every visible window that needs it, in z-order, and always the focused window last:
//    ncurses takes the terminal cursor position from the last staged window. Staging a window overwrites the virtual
//    screen in its area, therefore every window staged after it in the same frame that overlaps it is touched too;
// 4. doupdate, and make the terminal cursor visible iff the focused window wants that.
//
// Not copyable or movable: windows keep a reference to their manager. Used by the TUI thread only.
class TuiWindowManager
{
 public:
  // Construct a manager without windows.
  //
  // `request_frame` is called when a window needs painting and no frame was requested since the last one;
  // it must arrange for paint_frame to be called (normally at the next frame deadline).
  // `relayout` is called by paint_frame, after rendering, when a window changed its outer rectangle; it must position all
  // windows (for example the transcript gets the rows that the composer does not need) and be idempotent.
  // Either may be empty.
  TuiWindowManager(std::function<void()> request_frame, std::function<void()> relayout);

  TuiWindowManager(TuiWindowManager const&) = delete;
  TuiWindowManager& operator=(TuiWindowManager const&) = delete;

  // Every registered window must have been destroyed already.
  ~TuiWindowManager();

  // Let `window` have the focus while no modal window is shown (normally the composer).
  void set_default_focus(TuiWindowBase& window);

  // Send mouse-wheel events to `window` while no modal overlay is visible (normally the transcript).
  void set_wheel_target(TuiWindowBase& window);

  // Return the top-most visible window that contains `pos`, or nullptr if there is none.
  TuiWindowBase* window_at(terminal::Position pos) const;

  // Return the window that has the focus, or nullptr if there is none.
  TuiWindowBase* focused() const { return focused_; }

  // Route `event` to a window: keyboard events to the focused window; wheel events to the visible overlay, or else to
  // the wheel target; other mouse events to the visible overlay, or else to the window under the pointer.
  //
  // Returns what that window returned, or TuiInputOutcome::Pass if there was no window to route the event to.
  TuiInputOutcome dispatch(InputEvent const& event);

  // Run phases 1 to 3 of a frame (see above), without updating the terminal.
  void stage_frame();

  // Run a complete frame: stage_frame, followed by doupdate and the cursor visibility update.
  void paint_frame();

  AVA_DEBUG_PRINT_MEMBERS_ON

 private:
  friend class TuiWindowBase;

  // Called by TuiWindowBase.
  void add(TuiWindowBase& window);
  void remove(TuiWindowBase& window);
  void window_needs_frame(TuiWindowBase const& window);
  void window_shown_or_hidden(TuiWindowBase& window);
  void window_rectangle_changed();

  // Call request_frame_, unless a frame was already requested (or is being painted).
  void need_frame();
  // Return the shown modal window with the highest priority, or nullptr.
  TuiWindowBase* active_modal() const;
  // Return true iff `window` is shown and not a suspended modal overlay.
  bool is_visible(TuiWindowBase const& window) const;
  // Recompute focused_ and visible_overlay_ after a change of the set of shown windows, or of the overlay's rectangle;
  // notify windows that gained or lost the focus and mark windows that were exposed.
  void update_focus_and_overlay();
  // Mark every visible non-overlay window that intersects `area` as needing touch and stage.
  void expose(terminal::Rectangle const& area);
  // Return true iff a visible window has something to render, touch or stage.
  bool has_pending_work() const;

  std::vector<TuiWindowBase*> windows_;                 // All registered windows, in z-order (see above).
  TuiWindowBase* default_focus_{nullptr};               // Has the focus when no modal is shown.
  TuiWindowBase* wheel_target_{nullptr};                // Receives wheel events when no overlay is visible.
  TuiWindowBase* focused_{nullptr};                     // The window that was last told it has the focus.
  TuiWindowBase* visible_overlay_{nullptr};             // The overlay that is currently visible, if any.
  terminal::Rectangle visible_overlay_rectangle_;       // The outer rectangle of visible_overlay_ when it was last checked.
  std::optional<bool> cursor_visible_;                  // The last cursor visibility set by paint_frame.
  bool frame_requested_{false};                         // True from calling request_frame_ until the next stage_frame ends.
  bool in_frame_{false};                                // True while stage_frame runs.
  bool relayout_needed_{false};                         // The relayout callback must be called in the next frame (see phase 2).
  std::function<void()> const request_frame_;           // See the constructor.
  std::function<void()> const relayout_;                // See the constructor.
};

} // namespace ava::tui

// The part of a TUI screen region that TuiWindowManager needs: geometry, visibility, dirtiness, painting and input hooks.
#pragma once

#include "ava/debug/print_members_on.h"
#include "ava/tui/TuiInputDispatcher.h"
#include "ava/tui/terminal/Rectangle.h"

#include <cstddef>
#include <optional>
#include "debug.h"            // CW_DEBUG

namespace ava::tui {

struct InputEvent;
class TuiWindowManager;

namespace terminal {
class BasicWindow;
} // namespace terminal

// Where a TuiWindowBase lives in the z-order, from bottom to top.
enum class TuiWindowPlacement
{
  // Part of the tiled layout (transcript, docked strips, docked prompts, composer, side rail); tiled windows do not overlap
  // each other. A full-screen window (for example the sidebar drawer) is tiled too: the layout hides the other tiled windows
  // while it is enabled.
  Tiled,
  // Drawn over everything else, for example a centered modal; it is staged after the windows below it.
  Overlay
};

// TuiWindowBase
//
// Base class of every object that owns a region of the TUI screen and the ncurses window(s) that show it.
// The object is responsible for the content of its ncurses window or pad; TuiWindowManager only decides
// when to call render() and stage(), and in which order, and routes input to it.
//
// A derived object that changed its content has two options:
// - it updates its ncurses window or pad itself and calls mark_needs_stage(), or
// - it calls mark_content_dirty(), deferring the (expensive) regeneration to render(), which the manager
//   calls just in time for the next frame; several changes before that frame cost one render().
//
// The constructor registers the object with `manager`, the destructor unregisters it: the manager must outlive it.
// All member functions must be called from the TUI thread.
class TuiWindowBase
{
 private:
  TuiWindowManager& manager_;                   // The manager that this window is registered with.
  TuiWindowPlacement const placement_;          // The z-order layer of this window.
  std::optional<int> const modal_priority_;     // Set iff this window takes the focus (and all keyboard input) while enabled.
  terminal::Rectangle outer_rectangle_;         // Cached screen rectangle, margin included; empty until the window is placed.
  bool enabled_{false};                         // Set by enable(), reset by disable(): this window is ready to be displayed
                                                // if that is not obstructed by some external reason.
  bool content_dirty_{false};                   // render() must be called before the next stage.
  bool needs_stage_{false};                     // stage() must be called in the next frame.
  bool needs_touch_{false};                     // touch() must be called before the next stage: the window was re-exposed.
  std::optional<std::size_t> column_;           // The index of the column of the manager that this window is stacked in, if any.
  bool squeezed_out_{false};                    // True iff the last layout of that column gave this window no rows.

 protected:
  bool outer_rectangle_valid_{false};           // True if outer_rectangle_ is synchronized with the ncurses window.
  bool force_placement_{false};                 // The next placement of this window must apply its rectangle to the ncurses window(s), even
                                                // if outer_rectangle_ claims that nothing changed. Set by TuiWindowManager::terminal_resized
                                                // (ncurses might have moved or resized the window), reset by the placement that followed.

  // The manager reads and clears the flags above and calls the private virtual functions below.
  friend class TuiWindowManager;

 protected:
  // Register a new, not yet enabled window with `manager`, in z-order layer `placement`.
  //
  // If `modal_priority` is set the window takes the focus while it is enabled, unless another enabled modal window
  // has a higher priority.
  TuiWindowBase(TuiWindowManager& manager, TuiWindowPlacement placement, std::optional<int> modal_priority = std::nullopt);

  // Update the cached outer rectangle after the window was created, moved or resized.
  //
  // The manager then exposes what this window no longer covers if it is a visible overlay.
  // The caller must still mark the window for staging.
  void outer_rectangle_changed(terminal::Rectangle outer_rectangle);

  // Return true iff this window is stacked in a column of the manager, which then decides its rectangle (see move_to and resize_to).
  bool is_in_column() const { return column_.has_value(); }

  // Return the width (margin included) that this window has in a terminal of `terminal_size`.
  //
  // Called by TuiWindow::place_in_terminal and TuiWindowPad::place_in_terminal, for a window that is not in a column and
  // calculates its own rectangle (a modal overlay): before it is visible for the first time, and after every resize of the terminal.
  // Such a window must override this function; the default asserts.
  virtual terminal::columns_t calculate_width(terminal::Dimension terminal_size) const;

  // Return the top-left corner of the outer window of this window, of size `window_size` (margin included), in a terminal
  // of `terminal_size`; for example to center it.
  //
  // Called after calculate_width; the height is preferred_height(), which for a TuiWindowPad follows from its content.
  // A window that overrides calculate_width must override this function too; the default asserts.
  virtual terminal::Position calculate_top_left(terminal::Dimension terminal_size, terminal::Dimension window_size) const;

  // Tell the manager that preferred_height() changed, so that the column of this window is laid out again.
  //
  // Typically called from render(); the column is then laid out again in the same frame. Does nothing for a window that
  // is not enabled or not in a column.
  void preferred_height_changed();

 public:
  // Unregister from the manager.
  virtual ~TuiWindowBase();

  // The manager keeps the address of this object.
  TuiWindowBase(TuiWindowBase const&) = delete;
  TuiWindowBase& operator=(TuiWindowBase const&) = delete;

  // Request a render() followed by a stage in the next frame.
  void mark_content_dirty();

  // Request a stage in the next frame; for example after updating the ncurses window directly or after scrolling a pad.
  void mark_needs_stage();

  // Ask for this window to be visible from the next frame on; while enabled it can take the focus.
  //
  // The window is only really visible while it is not squeezed out of its column and, for an overlay, while no other
  // modal window with a higher priority is enabled. A window that becomes visible is touched and staged.
  // Enabling a modal window gives it the focus unless a modal window with a higher priority is enabled; any other window
  // only gets the focus if it is the default focus window and no modal window is enabled.
  // Must not be called while a frame is being painted (for example from a render()).
  void enable();

  // Make this window invisible: it is no longer staged, hit-tested or focused. Its content is kept.
  // Must not be called while a frame is being painted (for example from a render()).
  void disable();

  // Accessors.

  // Return true iff enable() was called and disable() was not called since; the window might still not be visible (see enable).
  bool is_enabled() const { return enabled_; }
  TuiWindowPlacement placement() const { return placement_; }
  std::optional<int> modal_priority() const { return modal_priority_; }
  bool is_modal() const { return modal_priority_.has_value(); }
  terminal::Rectangle const& outer_rectangle() const
  {
    // Do not use outer_rectangle_ while this is set; that should first be re-synced with the real ncurses window size.
    ASSERT(outer_rectangle_valid_);
    return outer_rectangle_;
  }

  // Return true iff this window currently has the focus (receives the keys).
  bool has_focus() const;

  // Return the ncurses window that terminal input must be read from while this window has the focus.
  //
  // Do not keep the returned reference: rendering this window might replace the ncurses window.
  virtual terminal::BasicWindow& input_window() = 0;

 private:
  // Called by the manager in a frame, after laying out the columns and before staging, when content_dirty_ was set:
  // bring the ncurses window or pad up to date with the content of this object.
  //
  // A window that is not in a column may change its size or position here, in which case it must call outer_rectangle_changed.
  // A window in a column must keep the rectangle that the layout gave it (see resize_to).
  virtual void render() = 0;

  // Called by the manager when the layout of the column of this window moved it to `outer_top_left`, without changing its size:
  // move the window there, call outer_rectangle_changed and mark the window for staging. Nothing has to be rendered.
  virtual void move_to(terminal::Position outer_top_left) = 0;

  // Called by the manager when the layout of the column of this window gave it `outer_rectangle`, of another size than
  // the window has (or when it was not placed yet, or when the terminal was resized): give the window that rectangle,
  // call outer_rectangle_changed and mark the window for staging.
  //
  // After a resize of the terminal the ncurses window(s) can have another size than outer_rectangle(), see
  // TuiWindowManager::terminal_resized.
  //
  // A window whose content depends on its size calls mark_content_dirty instead, so that the manager calls render() in
  // the same frame, after the layout. Such a window may also leave giving itself the rectangle to that render().
  virtual void resize_to(terminal::Rectangle outer_rectangle) = 0;

  // Called by the manager in the first frame after a window that is not in a column, and whose rectangle is not valid,
  // was enabled, or after a resize of the terminal (see TuiWindowManager::terminal_resized), before anything is rendered:
  // give the window the rectangle that it has in the current terminal, as if it was enabled for the first time.
  //
  // Either call outer_rectangle_changed, or mark the content dirty and leave that to render() (a TuiWindowPad does that).
  // The implementations of TuiWindow and TuiWindowPad use calculate_width and calculate_top_left.
  virtual void place_in_terminal() = 0;

  // Called by the manager when it lays out the column of this window (see TuiWindowManager::layout_column).
  // Return the number of rows (margin included) that this window needs at least: a window that can not get that many
  // rows is squeezed out.
  virtual uint32_t minimum_height() const = 0;

  // Called by the manager when it lays out the column of this window (see TuiWindowManager::layout_column).
  // Return the number of rows (margin included) that this window wants now; at least minimum_height().
  // Return std::numeric_limits<uint32_t>::max() for a window that takes all rows that are left.
  //
  // When the returned value changes, call preferred_height_changed.
  virtual uint32_t preferred_height() const = 0;

  // Called by the manager in a frame, in z-order: copy the changed part of the ncurses window(s) to the virtual screen
  // (BasicWindow::stage or WindowPad::stage). Must not call doupdate.
  virtual void stage() = 0;

  // Called by the manager in a frame, right before `doupdate`. Positions the cursor of input_window on the virtual screen.
  virtual void stage_cursor() = 0;

  // Called by the manager before stage() when this window was re-exposed (for example because an overlay that covered it
  // was closed): mark all of its ncurses window(s) as changed, so that the next stage() copies everything.
  virtual void touch() = 0;

#if CW_DEBUG
  virtual bool debug_is_pad() const { return false; }

  // Called by the manager in assertions: return the rectangle, margin included, that the outer ncurses window of this window
  // really has (empty if there is none yet). Unlike outer_rectangle(), this is not cached.
  virtual terminal::Rectangle ncurses_outer_rectangle() const = 0;
#endif

  // Called by the manager when this window gained (`focused` is true) or lost the focus.
  virtual void focus_changed(bool focused) { static_cast<void>(focused); }

  // Return true iff the terminal cursor must be visible while this window has the focus.
  virtual bool shows_cursor() const { return false; }

  // Called by the manager after the doupdate of every frame in which this window is visible: write what ncurses can not
  // draw (for example OSC hyperlinks and terminal graphics) directly to the terminal, and flush it.
  //
  // Return false when writing to the terminal failed; the default writes nothing and returns true.
  virtual bool write_direct_output() { return true; }

  // Handle a keyboard event while this window has the focus.
  // Return TuiInputOutcome::Pass to let the session-level handlers have it.
  virtual TuiInputOutcome handle_key(InputEvent const& UNUSED_ARG(event)) { return TuiInputOutcome::Pass; }

  // Handle a mouse event routed to this window; `local` is the position relative to the top-left of outer_rectangle(),
  // or empty when the pointer is outside of this window (a modal overlay receives those too).
  virtual TuiInputOutcome handle_mouse(InputEvent const& UNUSED_ARG(event), std::optional<terminal::Position> UNUSED_ARG(local))
  {
    return TuiInputOutcome::Pass;
  }

 public:
  AVA_DEBUG_PRINT_MEMBERS_ON
};

} // namespace ava::tui

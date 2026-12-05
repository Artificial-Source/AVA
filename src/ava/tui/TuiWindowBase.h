// The part of a TUI screen region that TuiWindowManager needs: geometry, visibility, dirtiness, painting and input hooks.
#pragma once

#include "ava/debug/print_members_on.h"
#include "ava/tui/TuiInputDispatcher.h"
#include "ava/tui/terminal/Rectangle.h"

#include <optional>

namespace ava::tui {

struct InputEvent;
class TuiWindowManager;

// Where a TuiWindowBase lives in the z-order, from bottom to top.
enum class TuiWindowPlacement
{
  // Part of the tiled layout (transcript, docked strips, docked prompts, composer, sidebar rail); tiled windows do not overlap
  // each other. A full-screen window (for example the sidebar drawer) is tiled too: the layout hides the other tiled windows
  // while it is shown.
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
  std::optional<int> const modal_priority_;     // Set iff this window takes the focus (and all keyboard input) while shown.
  terminal::Rectangle outer_rectangle_;         // Cached screen rectangle, margin included; empty until the window is placed.
  bool shown_{false};                           // Set by show(), reset by hide().
  bool content_dirty_{false};                   // render() must be called before the next stage.
  bool needs_stage_{false};                     // stage() must be called in the next frame.
  bool needs_touch_{false};                     // touch() must be called before the next stage: the window was re-exposed.

  // The manager reads and clears the flags above and calls the private virtual functions below.
  friend class TuiWindowManager;

 protected:
  // Register a new, not yet shown window with `manager`, in z-order layer `placement`.
  //
  // If `modal_priority` is set the window takes the focus while it is shown, unless another shown modal window
  // has a higher priority.
  TuiWindowBase(TuiWindowManager& manager, TuiWindowPlacement placement, std::optional<int> modal_priority = std::nullopt);

  // Update the cached outer rectangle after the window was created, moved or resized.
  //
  // The manager then re-runs the layout in the next frame, and exposes what this window no longer covers if it is a
  // visible overlay. The caller must still mark the window for staging.
  void outer_rectangle_changed(terminal::Rectangle outer_rectangle);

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

  // Make this window visible: it will be touched and staged in the next frame and can take the focus.
  void show();

  // Make this window invisible: it is no longer staged, hit-tested or focused. Its content is kept.
  void hide();

  // Accessors.
  bool is_shown() const { return shown_; }
  TuiWindowPlacement placement() const { return placement_; }
  std::optional<int> modal_priority() const { return modal_priority_; }
  bool is_modal() const { return modal_priority_.has_value(); }
  terminal::Rectangle const& outer_rectangle() const { return outer_rectangle_; }

  // Return true iff this window currently has the focus (receives the keys).
  //
  // Only the focused window may leave the terminal cursor at its own cursor position (leaveok false):
  // stage() implementations should call leaveok(!has_focus()) right before staging.
  bool has_focus() const;

 private:
  // Called by the manager in a frame, before staging, when content_dirty_ was set:
  // bring the ncurses window or pad up to date with the content of this object.
  // This may change the size of the window, in which case it must call outer_rectangle_changed.
  virtual void render() = 0;

  // Called by the manager in a frame, in z-order: copy the changed part of the ncurses window(s) to the virtual screen
  // (BasicWindow::stage or WindowPad::stage). Must not call doupdate.
  virtual void stage() = 0;

  // Called by the manager before stage() when this window was re-exposed (for example because an overlay that covered it
  // was closed): mark all of its ncurses window(s) as changed, so that the next stage() copies everything.
  virtual void touch() = 0;

  // Called by the manager when this window gained (`focused` is true) or lost the focus.
  virtual void focus_changed(bool focused) { static_cast<void>(focused); }

  // Return true iff the terminal cursor must be visible while this window has the focus.
  virtual bool shows_cursor() const { return false; }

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

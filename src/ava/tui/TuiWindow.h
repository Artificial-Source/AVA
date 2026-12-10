// A TuiWindowBase whose content is a fixed-size terminal::Window (with optional border), for regions that do not scroll.
#pragma once

#include "ava/debug/print_members_on.h"
#include "ava/tui/TuiWindowBase.h"
#include "ava/tui/terminal/Window.h"

namespace ava::tui {

// TuiWindow
//
// Implements the ncurses side of TuiWindowBase (stage, touch, move_to, resize_to) for a terminal::Window.
// Derived classes implement render(): drawing their content into the writable area (the inherited terminal::Window).
//
// The size of the window is fixed, unless it is stacked in a column: then a layout that changes its size replaces its
// ncurses window(s) by new ones, and its content is rendered again.
class TuiWindow : public TuiWindowBase, public terminal::Window
{
 public:
  // Register a not yet shown window with `manager`, in z-order layer `placement`, optionally modal with `modal_priority`;
  // and create its ncurses window(s) with outer dimension `size` at screen position `pos`, cleared with `rendition`
  // and surrounded by `border`.
  TuiWindow(TuiWindowManager& manager, TuiWindowPlacement placement, std::optional<int> modal_priority, terminal::Dimension size, terminal::Position pos,
            terminal::Rendition rendition, terminal::Border const& border = {});

  // Move this window so that the top-left of its outer window is at `outer_top_left`, and stage it in the next frame.
  //
  // Use this instead of terminal::Window::relocate, so that the manager knows where this window is.
  void place(terminal::Position outer_top_left);

  // Return the writable area.
  terminal::BasicWindow& input_window() override final { return *this; }

  // Implement virtual function of TuiWindowBase.
  void stage_cursor() override final;

 private:
  // Implementation of TuiWindowBase::minimum_height: the current height. A TuiWindow keeps the height it was constructed with,
  // unless a derived class overrides this and preferred_height.
  uint32_t minimum_height() const override;
  // Implementation of TuiWindowBase::preferred_height: the current height (see minimum_height).
  uint32_t preferred_height() const override;
  // Stage the outer window when its border was (re)drawn, then the writable area; this does not set the position of the terminal cursor.
  void stage() override final;
  // Touch the outer window and the writable area.
  void touch() override final;
  // Move the window to `outer_top_left` (see place).
  void move_to(terminal::Position outer_top_left) override final { place(outer_top_left); }

 protected:
  // Replace the ncurses window(s) by new ones that cover `outer_rectangle`, and mark the content dirty: everything must be drawn again.
  // A derived class that keeps state about what it drew into the old window must override this, and call this function.
  void resize_to(terminal::Rectangle outer_rectangle) override;

 public:
  AVA_DEBUG_PRINT_MEMBERS_ON
};

} // namespace ava::tui

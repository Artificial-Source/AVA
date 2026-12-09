// A TuiWindowBase whose content is a fixed-size terminal::Window (with optional border), for regions that do not scroll.
#pragma once

#include "ava/debug/print_members_on.h"
#include "ava/tui/TuiWindowBase.h"
#include "ava/tui/terminal/Window.h"

namespace ava::tui {

// TuiWindow
//
// Implements the ncurses side of TuiWindowBase (stage, touch, focus) for a terminal::Window.
// Derived classes implement render(): drawing their content into the writable area (the inherited terminal::Window).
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
  // Stage the outer window when its border was (re)drawn, then the writable area; this does not set the position of the terminal cursor.
  void stage() override;
  // Touch the outer window and the writable area.
  void touch() override;
  // Move the window to the bottom of its stack slot. A TuiWindow keeps its size: its width must equal that of the slot,
  // it can not be the window that fills the slot, and it is squeezed out when the slot is too low.
  void move_to_slot() override;

 public:
  AVA_DEBUG_PRINT_MEMBERS_ON
};

} // namespace ava::tui

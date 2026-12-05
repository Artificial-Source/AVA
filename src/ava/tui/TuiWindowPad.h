// A TuiWindowBase whose content is a terminal::WindowPad: a scrollable pad shown through a bottom-left anchored window.
#pragma once

#include "ava/debug/print_members_on.h"
#include "ava/tui/TuiWindowBase.h"
#include "ava/tui/terminal/WindowPad.h"

namespace ava::tui {

// TuiWindowPad
//
// Implements the ncurses side of TuiWindowBase (stage, touch, focus) for a terminal::WindowPad.
// Derived classes implement render(): bring the HorizontalLayout's of the pad up to date, regenerate the pad
// (generate or generate_surface, followed by build_pad) and then call sync_outer_rectangle.
//
// The window has no screen position until the first generate or place.
class TuiWindowPad : public TuiWindowBase, public terminal::WindowPad
{
 public:
  // Register a not yet shown window with `manager`, in z-order layer `placement`, optionally modal with `modal_priority`;
  // for a pad window of `window_width` columns with its bottom-left corner at `window_bottom_left`,
  // a background of `rendition` and surrounded by `border`.
  TuiWindowPad(TuiWindowManager& manager, TuiWindowPlacement placement, std::optional<int> modal_priority, terminal::columns_t window_width,
               terminal::Position window_bottom_left, terminal::Rendition rendition, terminal::Border border);

  // Give the window `window_height` rows (margin included) above `window_bottom_left`, and stage it in the next frame.
  //
  // Use this instead of WindowBorder::set_height, so that the manager knows where this window is.
  void place(uint32_t window_height, terminal::Position window_bottom_left);

  // Show the part of the pad selected by `scroll_position` from the next frame on; only stages, nothing is rendered.
  void scroll_to(terminal::ScrollPosition scroll_position);

 protected:
  // Update the cached outer rectangle after generate (which might have changed the height of the window).
  void sync_outer_rectangle();

 private:
  // Stage the outer window when its border was (re)drawn, then the visible part of the pad (building the pad if needed);
  // the terminal cursor is left at the cursor of the pad iff this window has the focus and that cursor is in view.
  void stage() override;
  // Touch the outer window and the pad.
  void touch() override;

 public:
  AVA_DEBUG_PRINT_MEMBERS_ON
};

} // namespace ava::tui

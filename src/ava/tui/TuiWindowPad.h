// A TuiWindowBase whose content is a terminal::WindowPad: a scrollable pad shown through a bottom-left anchored window.
#pragma once

#include "ava/debug/print_members_on.h"
#include "ava/tui/TuiWindowBase.h"
#include "ava/tui/terminal/WindowPad.h"

namespace ava::tui {

// TuiWindowPad
//
// Implements the ncurses side of TuiWindowBase (stage, touch, move_to_slot) for a terminal::WindowPad.
// Derived classes implement render(): bring the HorizontalLayout's of the pad up to date and call regenerate.
//
// The window has no screen position until the first regenerate or place.
class TuiWindowPad : public TuiWindowBase, public terminal::WindowPad
{
 public:
  // Register a not yet shown window with `manager`, in z-order layer `placement`, optionally modal with `modal_priority`;
  // for a pad window of `window_width` columns with its bottom-left corner at `window_bottom_left`,
  // a background of `rendition` and surrounded by `border`.
  TuiWindowPad(TuiWindowManager& manager, TuiWindowPlacement placement, std::optional<int> modal_priority, terminal::columns_t window_width,
               terminal::Position window_bottom_left, terminal::Rendition rendition, terminal::Border border);

  // Show the part of the pad selected by `scroll_position` from the next frame on; only stages, nothing is rendered.
  void scroll_to(terminal::ScrollPosition scroll_position);

  // Returns the inner window: ncurses refreshes the window that it reads from if that changed (except when it is a pad).
  // Therefore using the outer window to read from would overwrite the pad on the screen.
  terminal::BasicWindow& input_window() override final { return pad_; }

 protected:
  // Regenerate the grapheme surface and the pad from the current content, and place the window.
  // `has_cursor` and `blank_line_between_block_rows` are passed to generate_surface.
  //
  // In a column the window fits its stack slot: it gets the width of the slot and, unless it must fill the slot, the
  // height that the content prefers (see preferred_window_height), limited to the available height.
  // Otherwise the window keeps its width and bottom-left corner and gets the height that the content needs.
  void regenerate(bool has_cursor, bool blank_line_between_block_rows);

  // Update the cached outer rectangle after the window was created, moved or resized.
  void sync_outer_rectangle();

 private:
  // Stage the outer window when its border was (re)drawn, then the visible part of the pad (building the pad if needed);
  // the terminal cursor is left at the cursor of the pad iff this window has the focus and that cursor is in view.
  void stage() override;
  // Touch the outer window and the pad.
  void touch() override;
  // Move and/or resize the window into its stack slot, with the height that the last generated content needs (limited to
  // the available height) unless it must fill the slot; the pad itself is not regenerated.
  void move_to_slot() override;
  // Move and/or resize the outer window to `window_height` rows (margin included) above `window_bottom_left`, at the
  // current width, and stage it in the next frame. Does nothing if the window already has that rectangle.
  //
  // This is WindowBorder::set_height(window_height, window_bottom_left) plus updating the outer rectangle that the
  // window manager uses for layout and hit testing: a TuiWindowPad must always use this instead of set_height.
  // After generate_surface (in regenerate) this must be called before anything else uses the outer window.
  void place(uint32_t window_height, terminal::Position window_bottom_left);

 public:
  AVA_DEBUG_PRINT_MEMBERS_ON
};

} // namespace ava::tui

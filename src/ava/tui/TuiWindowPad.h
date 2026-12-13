// A TuiWindowBase whose content is a terminal::WindowPad: a scrollable pad shown through a bottom-left anchored window.
#pragma once

#include "ava/debug/print_members_on.h"
#include "ava/tui/TuiWindowBase.h"
#include "ava/tui/terminal/WindowPad.h"

#include <optional>

namespace ava::tui {

// TuiWindowPad
//
// Implements the ncurses side of TuiWindowBase (stage, touch, move_to, resize_to) for a terminal::WindowPad.
// Derived classes implement render(): bring the HorizontalLayout's of the pad up to date and call regenerate.
//
// The window has no screen position until the first regenerate or place.
class TuiWindowPad : public TuiWindowBase, public terminal::WindowPad
{
 private:
  bool const calculates_its_rectangle_;         // Constructed without a width and position (a modal overlay): gets its width from
                                                // calculate_width and its position from calculate_top_left (see regenerate).

 public:
  // Register a not yet enabled window with `manager`, in z-order layer `placement`, optionally modal with `modal_priority`;
  // for a pad window of `window_width` columns with its bottom-left corner at `window_bottom_left`,
  // a background of `rendition` and surrounded by `border`.
  TuiWindowPad(TuiWindowManager& manager, TuiWindowPlacement placement, std::optional<int> modal_priority, terminal::columns_t window_width,
               terminal::Position window_bottom_left, terminal::Rendition rendition, terminal::Border border);

  // Register a not yet enabled modal overlay with `manager`, in z-order layer `placement`, with `modal_priority`, whose
  // width and position are not known yet; with a background of `rendition` and surrounded by `border`.
  //
  // Only for windows that are not in a column. The derived class must override calculate_width and calculate_top_left:
  // the window calculates its rectangle each time it is placed (see place_in_terminal and regenerate).
  TuiWindowPad(TuiWindowManager& manager, TuiWindowPlacement placement, std::optional<int> modal_priority, terminal::Rendition rendition,
               terminal::Border border);

  // Show the part of the pad selected by `scroll_position` from the next frame on; only stages, nothing is rendered.
  void scroll_to(terminal::ScrollPosition scroll_position);

  // Returns the inner window: ncurses refreshes the window that it reads from if that changed (except when it is a pad).
  // Therefore using the outer window to read from would overwrite the pad on the screen.
  terminal::BasicWindow& input_window() override final { return pad_; }

  // Implement virtual function of TuiWindowBase.
  void stage_cursor() override final;

 protected:
  // Regenerate the grapheme surface and the pad from the current content, and place the window.
  // `has_cursor` and `blank_line_between_block_rows` are passed to generate_surface.
  //
  // In a column the window keeps the rectangle that the layout of its column gave it, or takes the one that resize_to
  // left to this function; if the preferred height changed, the column is laid out again (see preferred_height_changed).
  // Otherwise the window gets its preferred height and keeps its width and bottom-left corner, or, if it was constructed
  // without a width and position, gets the top-left corner that calculate_top_left returns for that height.
  void regenerate(bool has_cursor, bool blank_line_between_block_rows);

  // Implementation of TuiWindowBase::preferred_height: the height of the window that shows all content, but at most
  // maximum_height() (see preferred_window_height). A window that takes all rows that are left overrides this.
  uint32_t preferred_height() const override;

  // Update the cached outer rectangle after the window was created, moved or resized.
  void sync_outer_rectangle();

 private:
  // Give pad_ a placeholder until the first regenerate builds the real pad (see input_window).
  void create_placeholder_pad();

 private:
  // Implementation of TuiWindowBase::minimum_height: the margin plus one row of viewport.
  uint32_t minimum_height() const override;
  // Return the largest height (margin included) that this window prefers, whatever its content; for example a composer
  // that starts scrolling instead of growing beyond a configured height. The default has no limit.
  // Must leave room for at least one row of viewport.
  virtual uint32_t maximum_height() const;
  // Stage the outer window when its border was (re)drawn, then the visible part of the pad; this does not set the position of the terminal cursor.
  void stage() override final;
  // Touch the outer window and the pad.
  void touch() override;
#if CW_DEBUG
  // For debugging purposes.
  bool debug_is_pad() const override { return true; }

  // Implementation of TuiWindowBase::ncurses_outer_rectangle: the outer window does not exist before the window was placed.
  terminal::Rectangle ncurses_outer_rectangle() const override final
  {
    return is_created() ? terminal::Rectangle{outer_window().getbegyx(), outer_window().getmaxyx()} : terminal::Rectangle{};
  }
#endif
  // Implementation of TuiWindowBase::place_in_terminal: a window that calculates its own rectangle takes the width of
  // calculate_width; regenerate, called by the render() that follows in the same frame, places it.
  void place_in_terminal() override final;
  // Move the window to `outer_top_left`, keeping its height; the pad itself is not regenerated.
  void move_to(terminal::Position outer_top_left) override;
  // Give the window `outer_rectangle`. If only the height changes and the pad has enough rows, only the viewport on the
  // pad changes; otherwise the pad must be regenerated, which is left to regenerate (the content is marked dirty).
  void resize_to(terminal::Rectangle outer_rectangle) override;
  // Move and/or resize the outer window to `window_height` rows (margin included) above `window_bottom_left`, at the
  // current width, and stage it in the next frame. Does nothing if the window already has that rectangle.
  //
  // This is WindowBorder::set_height(window_height, window_bottom_left) plus updating the outer rectangle that the
  // window manager uses for layout and hit testing: a TuiWindowPad must always use this instead of set_height.
  // After generate_surface (in regenerate) this must be called before anything else uses the outer window.
  void place(terminal::Position window_bottom_left, uint32_t window_height);

  std::optional<terminal::Rectangle> pending_rectangle_;        // The rectangle that resize_to left to regenerate, if any.

 public:
#if CW_DEBUG
  bool has_pending_rectangle() const { return static_cast<bool>(pending_rectangle_); }
#endif

  AVA_DEBUG_PRINT_MEMBERS_ON
};

} // namespace ava::tui

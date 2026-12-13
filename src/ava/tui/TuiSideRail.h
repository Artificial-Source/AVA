// The side rail: the column at the right of the screen that shows the sidebar data, next to the main column.
#pragma once

#include "ava/debug/print_members_on.h"
#include "ava/tui/TuiActionableElement.h"
#include "ava/tui/TuiOpenElement.h"
#include "ava/tui/TuiWindow.h"

#include <cstdint>
#include <limits>

namespace ava::tui {

class RuntimePresentationState;
class TuiWindowManager;

// TuiSideRail
//
// The read-only column at the right of the screen: a vertical separator over its full height, followed by the sidebar data
// (the active todos, the session, the running activity, the modified files and the context). It never scrolls and never
// takes the focus. Disabling it removes the separator too.
//
// It always shows the live sidebar data, also while the transcript is scrolled back.
//
// This class does not enable or disable itself: its owner must do that, according to should_display. Its owner must also call
// mark_content_dirty when the data that it shows changed.
class TuiSideRail final : public TuiWindow
{
 public:
  // The number of columns of sidebar text, including its indentation, to the right of the separator.
  static constexpr uint32_t text_width = 38;
  // The number of columns of the side rail: the separator and the sidebar text.
  static constexpr uint32_t width = 1 + text_width;
  // The minimum number of columns of the terminal to show the side rail, while the live sidebar contains actionable data.
  static constexpr uint32_t actionable_min_terminal_width = 144;
  // The minimum number of columns of the terminal to show the side rail, while the live sidebar contains no actionable data.
  static constexpr uint32_t idle_min_terminal_width = 176;
  // The minimum number of rows of the terminal to show the side rail.
  static constexpr uint32_t min_terminal_height = 16;
  // The open elements that hide the side rail: all of them, except the palettes of the composer.
  static constexpr TuiOpenElement hiding_elements = ~(TuiOpenElement::SlashPalette | TuiOpenElement::FileReferencePalette | TuiOpenElement::PathPalette);

  // Register a not yet enabled side rail with `manager`, that shows the live sidebar of `presentation`.
  //
  // Both must outlive this object. The terminal must have been initialized: this creates an ncurses window.
  TuiSideRail(TuiWindowManager& manager, RuntimePresentationState const& presentation);

  // Return true iff the side rail must be shown, according to the open elements and actionable data recorded in `manager`
  // and the current size of the terminal.
  //
  // That is the case while none of hiding_elements is open and the side rail fits (see fits).
  static bool should_display(TuiWindowManager const& manager);

  // Return true iff a terminal of size `terminal_size` is large enough for the side rail, while the live sidebar contains
  // the actionable data `actionable_elements`.
  //
  // That is the case if it has at least min_terminal_height rows and idle_min_terminal_width columns
  // (actionable_min_terminal_width if there is any actionable data).
  static bool fits(TuiActionableElement actionable_elements, terminal::Dimension terminal_size);

 private:
  // Draw the separator and the sidebar data. What does not fit is cut off.
  void render() override;
  // The side rail is only shown on a terminal with at least this many rows.
  uint32_t minimum_height() const override { return min_terminal_height; }
  // The side rail takes all rows of its column.
  uint32_t preferred_height() const override { return std::numeric_limits<uint32_t>::max(); }

  RuntimePresentationState const& presentation_;        // The owner of the live sidebar that is shown.

 public:
  AVA_DEBUG_PRINT_MEMBERS_ON
};

} // namespace ava::tui

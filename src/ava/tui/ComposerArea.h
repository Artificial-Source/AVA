#pragma once

#include "TuiWindowPad.h"
#include "terminal/Box.h"
#include "terminal/Color.h"

#include <atomic>

namespace ava::tui {

class ComposerAreaColorPairs
{
 protected:
  // The colors used for the remaining box characters of the border.
  terminal::ColorPair const border_color_pair_;
  // The rendition used for the margin and the pad viewport.
  terminal::Rendition const rendition_;

 public:
  ComposerAreaColorPairs(terminal::Color foreground, terminal::Color background, terminal::Color tui_background);

  AVA_DEBUG_PRINT_MEMBERS_ON
};

// The composer area: a tiled TuiWindowPad whose height follows from its content (up to config::max_composer_viewport_height rows),
// keeping its bottom-left corner in place; it shows the terminal cursor while it has the focus.
class ComposerArea : public ComposerAreaColorPairs, public TuiWindowPad
{
 public:
  static constexpr terminal::Box composer_box{
      L"┃██"
      L"┃ █"
      L"╹▀▀"};
  //                                accent bar--^
  //                                             ^^-- top, right and bottom.

  // The margin used by the composer:
  //
  //  ╳  123 (left)                      (right) 12  ╳
  //  ╳  ╾─╼                                     ╾╼  ╳
  //  ╳  ┃█████████████████████████████████████████]1╳ (top)    █ : composer_box characters
  //  ╳  ┃░░·← 0,0▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒░█  ╳          ░ : additional composer_margin area
  //  ╳╾╼┃░░▒▒▒▒▒▒▒▒▒▒▒pad viewport▒▒▒▒▒▒▒▒▒▒▒▒▒▒░█╾╼╳          ▒ : pad viewport area
  //  ╳12┃░░▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒▒░█12╳          ╳ : terminal edge
  //  ╳  ┃░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░█⎤3╳
  //  ╳  ┃░░Coder░·░GPT-5.6░Sol░OpenAI░░░░░░░░░░░░█⎥2╳ (bottom)
  //  ╳  ╹▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀▀⎦1╳
  //  ╳  /project/path          2 (screen margin)    ╳
  //  ╳  ↑ accent bar           1                    ╳
  //  ╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳╳

  static constexpr terminal::Margin const screen_margin{.top = 0, .bottom = 2, .left = 2, .right = 2};
  static constexpr terminal::Margin const composer_margin{.top = 1, .bottom = 3, .left = 3, .right = 2};
  static constexpr terminal::Color default_accent_bar_color = 0x477ab8;

 public:
  // Register a not yet enabled composer area with `manager`, of `width` columns with its bottom-left corner at `bottom_left`,
  // using `foreground` and `background` for the text area and `tui_background` for the background around its border.
  ComposerArea(TuiWindowManager& manager, terminal::columns_t width, terminal::Position bottom_left, terminal::Color foreground, terminal::Color background,
               terminal::Color tui_background);

  // Change the color of the accent bar (the left side of the border) to `accent_bar_color_pair`; staged in the next frame.
  void set_accent_bar_color_pair(terminal::ColorPair accent_bar_color_pair);

 private:
  // Implementation of TuiWindowPad::maximum_height: config::max_composer_viewport_height rows of viewport, plus the margin.
  uint32_t maximum_height() const override final;
  // Regenerate the pad from the current content; the height of the window follows from it.
  void render() override;
  // The composer shows the terminal cursor while it has the focus.
  bool shows_cursor() const override { return true; }

 public:
  AVA_DEBUG_PRINT_MEMBERS_ON
};

} // namespace ava::tui

// The semantic styles of text on the screen, and their translation to what ncurses draws with in the active theme.
#pragma once

#include "ava/debug/print_members_on.h"
#include "ava/tui/terminal/Attributes.h"
#include "ava/tui/terminal/Rendition.h"

namespace ava::tui {

// What the foreground color of a piece of text means; the active theme decides which color that is.
enum class NcursesColorRole
{
  Text,
  Muted,
  Success,
  Warning,
  Error,
  Accent,
};

// The kind of surface that a piece of text is on; the active theme decides which background color that is.
enum class BackgroundRole
{
  Screen,
  Composer,
  Tool,
  Question,
};

// TerminalStyle
//
// How a piece of text must look, independent of the theme. The default is ordinary text on the screen.
struct TerminalStyle
{
  terminal::Attributes attributes = {};
  NcursesColorRole color = NcursesColorRole::Text;
  BackgroundRole background = BackgroundRole::Screen;

  AVA_DEBUG_PRINT_MEMBERS_ON
};

// Return the Rendition to draw text of style `style` with in the active theme.
//
// Plain output (see tui_plain_output) has neither colors nor attributes; a terminal without colors only has attributes.
// The terminal must have been initialized. Call this again for every frame: the active theme can change in between.
[[nodiscard]] terminal::Rendition rendition_for(TerminalStyle const& style);

} // namespace ava::tui

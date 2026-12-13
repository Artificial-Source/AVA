// Read what ncurses believes is on the terminal, for tests that check where windows ended up.
#pragma once

#include "ava/tui/terminal/Position.h"

// Return the first character of the cell at screen position `pos` of curscr (what the last doupdate put on the terminal).
//
// Returns L'\0' when `pos` is outside of the screen. Border characters are returned as ncurses stores them,
// which can be an ACS letter (for example 'q') or a Unicode box-drawing character.
wchar_t screen_character(ava::tui::terminal::Position pos);

// Clear stdscr and the terminal, so that curscr is blank.
//
// Call this between tests that share one terminal, so that what an earlier test drew can not be mistaken for the output of the next one.
void clear_screen();

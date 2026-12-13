#include "sys.h"
#include "screen_cells.h"

#include <array>

// Use the C API of ncurses directly: AVA's terminal wrappers have no accessor for curscr.
// This is a separate translation unit because the curses macros conflict with the member functions of the wrappers.
#define NCURSES_NOMACROS
#include <curses.h>

// Out of range positions are reported as L'\0' instead of failing, so that a caller can compare whole rectangles
// against a screen that became smaller.
wchar_t screen_character(ava::tui::terminal::Position pos)
{
  if (::curscr == nullptr || static_cast<int>(pos.row()) >= getmaxy(::curscr) || static_cast<int>(pos.col()) >= getmaxx(::curscr))
    return L'\0';
  cchar_t cell;
  if (::mvwin_wch(::curscr, static_cast<int>(pos.row()), static_cast<int>(pos.col()), &cell) == ERR)
    return L'\0';
  std::array<wchar_t, CCHARW_MAX + 1> characters{};
  attr_t attributes = 0;
  short color_pair = 0;
  if (::getcchar(&cell, characters.data(), &attributes, &color_pair, nullptr) == ERR)
    return L'\0';
  return characters.front();
}

// wclear sets clearok, so that the wrefresh clears the terminal and with it every cell of curscr.
void clear_screen()
{
  if (::stdscr == nullptr)
    return;
  static_cast<void>(::wclear(::stdscr));
  static_cast<void>(::wrefresh(::stdscr));
}

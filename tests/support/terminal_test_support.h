#pragma once

#include "ava/tui/InputPollResult.h"
#include "ava/tui/terminal/WindowPad.h"

#include <cstdio>

enum class SupportedMode
{
  KittyProtocol,
  ModifyOtherKeys,
  None
};

// Give testsuite access to certain protected members.
struct TestWindowPad : public ava::tui::terminal::WindowPad
{
  using ava::tui::terminal::WindowPad::generate_surface;
  using ava::tui::terminal::WindowPad::preferred_window_height;
  using ava::tui::terminal::WindowPad::WindowPad;
  using WindowBorder::is_created;
  using WindowBorder::set_height;

  // Return the ncurses pad, for example to move its cursor.
  ava::tui::terminal::BasicWindow& pad() { return pad_; }
};

void reset_output_file(FILE* file);
// Replace the process terminal's simulated input with a fresh byte sequence after initialization has consumed its startup replies.
void reset_terminal_input_file(FILE* file);
void write_OSC4_reply(FILE* file, int number_of_colors);
// Write realistic, phase-ordered Kitty and fallback keyboard negotiation replies without flushing `file`.
void write_KeyboardInputMode_reply(FILE* file, SupportedMode mode);
// Replace earlier negotiation bytes and rewind for an independent keyboard exchange.
void prepare_keyboard_test_input(FILE* input, SupportedMode mode);
// Preload a complete indexed-color terminal exchange for rendering tests, not protocol tests.
void prepare_xterm_test_input(FILE& input);

// Return the process-lifetime input stream used by the Application-owned terminal Context.
FILE* process_terminal_test_input();

// Return the process-lifetime output stream used by the Application-owned terminal Context.
FILE* process_terminal_test_output();

// Read one input with runtime_input::read_curses_input from stdscr of the Application-owned terminal Context.
[[nodiscard]] ava::tui::runtime_input::InputPollResult read_stdscr_input();

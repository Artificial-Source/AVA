// Defines owned decoded input and the polling seam between terminal decoding and
// TuiSession's input budget, including replay of input captured during startup.
#pragma once

#include "InputPollResult.h"

#include <chrono>
#include <cstddef>
#include <optional>
#include <string>

namespace ava::tui::terminal {
class BasicWindow;
class Context;
}

namespace ava::tui::runtime_input {

// TUI input stage: borrow an event and copy its first character as a jump candidate.
// Reject paste, control keys, ASCII controls and invalid UTF-8 byte shapes; this does
// not check full Unicode scalar validity. Returned bytes own their storage; no terminal read occurs.
[[nodiscard]] std::optional<std::string> printable_jump_target(RuntimeInput const& input);
// Decode the input that the terminal Context buffered while it negotiated the keyboard protocol, and append it to the startup
// queue that read_curses_input reads first.
//
// Call this on the TUI thread after each such negotiation, that is, after the terminal Context was initialized and after
// Context::restore_terminal_after_handoff, and before any other input is read. Because all buffered input must be taken,
// the capacity of the startup queue doesn't apply here.
// This is cheap when nothing was buffered. An escape sequence or paste that is buffered only partially is completed
// from the terminal, using the normal timeouts for that.
void queue_buffered_keyboard_input();
// TUI thread with an initialized Application terminal: take startup replay first,
// otherwise decode input read from focused_window, the window that has the keyboard
// focus, without waiting for an initial key. Restore the previous timeout of that window
// before returning. Escape/paste assembly may still wait after the first byte; poll
// again after Discarded and apply the turn budget before deciding to block.
[[nodiscard]] InputPollResult read_curses_input(terminal::BasicWindow& focused_window);

// TUI thread: discard owned startup replay without changing native input, timeout
// or incomplete-paste tracking. Prompt input cleanup uses this while preserving
// the rule that delayed paste tails are discarded rather than handled as ordinary keys.
void clear_startup_input_queue();
// TUI thread at actual terminal-session entry/exit: clear both startup replay
// and incomplete-paste tracking. Never use this when opening or closing a prompt.
void reset_input_decoder();
// TUI thread: inspect preserved startup events without consuming them. This can exceed the
// capacity of enqueue_startup_input (64) after queue_buffered_keyboard_input.
// No producer thread may read or mutate this unsynchronized queue.
[[nodiscard]] std::size_t startup_input_queue_size();
// TUI thread after decoding an actionable startup event: move it into FIFO replay
// for later normal reads. False means capacity is full and the passed event was not saved.
[[nodiscard]] bool enqueue_startup_input(RuntimeInput input);
// Decode one item read from focused_window; terminal_context is the live initialized Context of the TUI thread.
//
// Reads native input using the current timeout of focused_window,
// bypassing this module's startup queue. Only a native ERR returns std::nullopt: no input
// arrived before the timeout, or the bytes could not be decoded. Unsupported input still
// returns a value (see empty_curses_input), so callers cannot mistake it for drained input.
// Escape/paste may consume additional reads; the returned event owns all of its text.
[[nodiscard]] std::optional<RuntimeInput> decode_terminal_input(terminal::Context& terminal_context, terminal::BasicWindow& focused_window);
// TUI startup probe with an initialized terminal: preserve complete events while
// consuming protocol replies until the requested duration elapses or 64 events are
// queued. Check the deadline between decodes; a decode already started can overrun it.
// Escape continuation uses config::default_terminal_escape_delay_ms (100 ms) per
// native read, in addition to ncurses ESCDELAY; paste uses a 1 s per-read timeout.
// These are not whole-operation time limits. Restore scoped timeouts and leave
// unread input for normal polling when capacity or the outer deadline is reached.
void drain_startup_probe_input(std::chrono::milliseconds deadline);

}  // namespace ava::tui::runtime_input

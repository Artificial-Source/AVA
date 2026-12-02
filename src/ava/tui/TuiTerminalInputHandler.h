#pragma once

#include "TuiWakeup.h"
#include "ava/debug/print_members_on.h"
#include "utils/threading/EventLoop.h"

namespace ava::tui {

class TuiSessionStopRequest;
class ActiveRun;
class ActiveRunInput;
class TuiInputDispatcher;
class RuntimePromptCoordinator;

// TuiTerminalInputHandler
//
// Receives the terminal input events of the TUI thread's event loop: readiness of the terminal input descriptor,
// and requests to service terminal input that is waiting above that descriptor (TuiFrontEnd::terminal_input_wakeup).
//
// This is the only reader of terminal input: it reads that input and dispatches it to the session's input stages,
// which the session still owns and passes in with every event.
class TuiTerminalInputHandler
{
 private:
  // Token that makes TuiFrontEnd::run service the terminal input (see maybe_have_pending_input).
  TuiWakeup terminal_input_wakeup_;

  // TUI-thread latch for an error reported on the terminal input fd; it never resets.
  bool terminal_error_ = false;

 public:
  TuiTerminalInputHandler(TuiWakeup terminal_input_wakeup) : terminal_input_wakeup_(std::move(terminal_input_wakeup)) { }

  // TUI thread: the terminal input fd reported `ready`, which may include a hangup or error.
  // A hangup or error stops the session at once (an error is also reported by shutdown());
  // otherwise services the input.
  void input_ready(TuiSessionStopRequest& session, int fd, utils::threading::EventLoop::ReadyEvents ready, ActiveRun const& active_run_controller,
                   ActiveRunInput& active_run_input, TuiInputDispatcher& input_dispatcher, RuntimePromptCoordinator& prompt_coordinator);

  // TUI thread: read terminal input that need not make the descriptor readable, as well as input that does,
  // and dispatch it with session, active_run_controller, active_run_input, input_dispatcher and prompt_coordinator.
  //
  // Stops early, after one batch or when an active run published its final result; when input may remain
  // it requests another service (maybe_have_pending_input).
  // Does nothing when the session is stopping.
  void input_pending(TuiSessionStopRequest& session, ActiveRun const& active_run_controller, ActiveRunInput& active_run_input,
                     TuiInputDispatcher& input_dispatcher, RuntimePromptCoordinator& prompt_coordinator);

  // Discards terminal input from every buffer that it can be in:
  // - the startup replay queue;
  // - the keyboard negotiation buffer (try_get_buffered_keyboard_input);
  // - ncurses' own FIFO and the kernel's tty input queue (flushinp()).
  // Returns false if flushinp() failed (terminal_error_ was set).
  bool discard_buffered_terminal_input();

  // TUI thread: wake up the TUI thread to read (possible) pending input without terminal fd readiness.
  void maybe_have_pending_input() const { terminal_input_wakeup_.notify(); }

  // Return true iff an error was reported on the terminal input fd (input_ready) or discarding input failed
  // (discard_buffered_terminal_input).
  bool terminal_error() const { return terminal_error_; }

 private:
  // TUI thread, from input_pending only: poll at most 32 input results, including discarded replies, and dispatch them.
  //
  // Returns true when the batch limit was reached, so that input may remain.
  // Returns false when no input was left, when the session is stopping, or when the active run published its final
  // result: the input then waits until service_application_updates settled that run, which requests another service.
  bool service_input_batch(TuiSessionStopRequest& session, ActiveRun const& active_run_controller, ActiveRunInput& active_run_input,
                           TuiInputDispatcher& input_dispatcher, RuntimePromptCoordinator& prompt_coordinator);

 public:
  AVA_DEBUG_PRINT_MEMBERS_ON
};

} // namespace ava::tui

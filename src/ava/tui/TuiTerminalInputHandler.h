#pragma once

#include "RuntimeInput.h"
#include "TuiWakeup.h"
#include "ava/debug/print_members_on.h"
#include "utils/threading/EventLoop.h"

#include <deque>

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
// While the terminal input fd is blocked (TuiEventBlockManager::block_fd) it still reads the input, so that the
// descriptor is drained, but holds it back until the last block is released; then it dispatches that input first.
// It also holds input back while no window has the focus (TuiWindowManager::focused_window).
class TuiTerminalInputHandler
{
 private:
  // Token that makes TuiFrontEnd::run service the terminal input (see maybe_have_pending_input).
  TuiWakeup terminal_input_wakeup_;

  // TUI-thread latch for an error reported on the terminal input fd; it never resets.
  bool terminal_error_ = false;

  // TUI thread: decoded input that was read while the terminal input fd was blocked, or while no window had the focus,
  // in the order of arrival. Dispatched before any newly read input once neither is the case anymore.
  std::deque<runtime_input::RuntimeInput> held_input_;

 public:
  TuiTerminalInputHandler(TuiWakeup terminal_input_wakeup) : terminal_input_wakeup_(std::move(terminal_input_wakeup)) { }

  // TUI thread: the terminal input fd reported `ready`, which may include a hangup or error.
  // A hangup or error stops the session at once (an error is also reported by shutdown());
  // otherwise services the input.
  void input_ready(TuiSessionStopRequest& session, int fd, utils::threading::EventLoop::ReadyEvents ready, ActiveRun& active_run_controller,
                   ActiveRunInput& active_run_input, TuiInputDispatcher& input_dispatcher, RuntimePromptCoordinator& prompt_coordinator);

  // TUI thread: read terminal input that need not make the descriptor readable, as well as input that does,
  // and dispatch it with session, active_run_controller, active_run_input, input_dispatcher and prompt_coordinator.
  //
  // Input that was held back while the terminal input fd was blocked is dispatched first; input that is read while
  // the fd is blocked is held back. An active run that published its final result blocks the fd until it is settled
  // (ActiveRun::hold_input_until_settled), because the input that follows belongs to the idle input dispatcher.
  // Stops after one batch; then input may remain and it requests another service (maybe_have_pending_input).
  // Does nothing when the session is stopping.
  void input_pending(TuiSessionStopRequest& session, ActiveRun& active_run_controller, ActiveRunInput& active_run_input, TuiInputDispatcher& input_dispatcher,
                     RuntimePromptCoordinator& prompt_coordinator);

  // Discards terminal input from every buffer that it can be in:
  // - the startup replay queue, which also has the input that was read during keyboard negotiation
  //   (runtime_input::queue_buffered_keyboard_input);
  // - ncurses' own FIFO and the kernel's tty input queue (flushinp()).
  // Input that was held back while the fd was blocked is not touched: this is only called when no input was found
  // while the fd was not blocked (RuntimePromptCoordinator::terminal_input_exhausted), and then none is held back.
  // Returns false if flushinp() failed (terminal_error_ was set).
  bool discard_buffered_terminal_input();

  // TUI thread: wake up the TUI thread to read (possible) pending input without terminal fd readiness.
  void maybe_have_pending_input() const { terminal_input_wakeup_.notify(); }

  // Return true iff an error was reported on the terminal input fd (input_ready) or discarding input failed
  // (discard_buffered_terminal_input).
  bool terminal_error() const { return terminal_error_; }

 private:
  // TUI thread, from input_pending only: handle at most 32 input results, including held back input and discarded replies.
  // Held back input is dispatched first, unless the fd is blocked; read input is held back while the fd is blocked.
  //
  // Returns true when the batch limit was reached, so that input may remain.
  // Returns false when no input was left to read, or when the session is stopping. Input that is held back then is
  // dispatched after the last fd block is released, which requests another service.
  bool service_input_batch(TuiSessionStopRequest& session, ActiveRun& active_run_controller, ActiveRunInput& active_run_input,
                           TuiInputDispatcher& input_dispatcher, RuntimePromptCoordinator& prompt_coordinator);

  // TUI thread, from service_input_batch only: dispatch input to active_run_input while active_run_controller has an
  // active run, otherwise to input_dispatcher.
  //
  // Asks session to stop when the input wants to leave the TUI.
  void dispatch(TuiSessionStopRequest& session, ActiveRun const& active_run_controller, ActiveRunInput& active_run_input, TuiInputDispatcher& input_dispatcher,
                runtime_input::RuntimeInput const& input);

 public:
  AVA_DEBUG_PRINT_MEMBERS_ON
};

} // namespace ava::tui

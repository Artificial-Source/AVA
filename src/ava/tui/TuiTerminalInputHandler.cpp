#include "sys.h"
#include "ActiveRun.h"
#include "ActiveRunInput.h"
#include "TuiFrontEnd.h"
#include "TuiInputDispatcher.h"
#include "TuiSessionStopRequest.h"
#include "TuiTerminalInputHandler.h"
#include "runtime_input_internal.h"
#include "runtime_prompts_internal.h"
#include "terminal.h"
#include "ava/core/Application.h"

namespace ava::tui {
namespace {
// Fairness budget includes discarded replies, so buffered keys cannot starve updates.
constexpr std::size_t kInputBatchLimit = 32;
} // namespace

void TuiTerminalInputHandler::input_ready(TuiSessionStopRequest& session, int UNUSED_ARG(fd), utils::threading::EventLoop::ReadyEvents ready_events,
                                          ActiveRun& active_run_controller, ActiveRunInput& active_run_input, TuiInputDispatcher& input_dispatcher,
                                          RuntimePromptCoordinator& prompt_coordinator)
{
  using ReadyEvents = utils::threading::EventLoop::ReadyEvents;
  // An error is a failure: shutdown() reports it (see terminal_io_failed).
  if (has_event(ready_events, ReadyEvents::error | ReadyEvents::hangup))
  {
    if (has_event(ready_events, ReadyEvents::error))
      terminal_error_ = true;
    // Without a terminal, nothing can be shown anymore. Stop at once; input that is still buffered is not read:
    // the user could not see what it would act on. shutdown() retires an active run and the application's teardown
    // a running branch summary.
    session.request_stop();
  }
  input_pending(session, active_run_controller, active_run_input, input_dispatcher, prompt_coordinator);
}

void TuiTerminalInputHandler::input_pending(TuiSessionStopRequest& session, ActiveRun& active_run_controller, ActiveRunInput& active_run_input,
                                            TuiInputDispatcher& input_dispatcher, RuntimePromptCoordinator& prompt_coordinator)
{
  if (session.is_stopping())
    return;
  if (service_input_batch(session, active_run_controller, active_run_input, input_dispatcher, prompt_coordinator))
    maybe_have_pending_input();
}

// Count dispatched, held back and discarded results alike. A full batch makes input_pending request another
// turn, which services providers, signals and timers before polling buffered input again.
bool TuiTerminalInputHandler::service_input_batch(TuiSessionStopRequest& session, ActiveRun& active_run_controller, ActiveRunInput& active_run_input,
                                                  TuiInputDispatcher& input_dispatcher, RuntimePromptCoordinator& prompt_coordinator)
{
  TuiFrontEnd& frontend = core::Application::tui_frontend();
  TuiEventBlockManager& event_block_manager = frontend.event_block_manager();
  TuiWindowManager& window_manager = frontend.window_manager();

  // A failed paint stops the session at once (a handoff paint also during this batch), so that no input is dispatched that
  // the user can no longer see the effect of.
  for (std::size_t count = 0; count < kInputBatchLimit && !session.is_stopping(); ++count)
  {
    // The active run is ending, or published its final result, but was not settled yet: the input that follows belongs to the
    // idle input dispatcher. Hold it back until the run is settled.
    if (active_run_controller.active() && !active_run_controller.accepts_input())
      active_run_controller.hold_input_until_settled();
    // Determine the window for each input again: dispatching input can change the focus.
    TuiWindowBase* focused_window = window_manager.focused_window();
    // Without a window that has the focus the input is held back too, until there is one.
    bool const blocked = event_block_manager.queue_fd_blocked() || !focused_window;
    // Input that was held back precedes any input that is still to be read.
    if (!blocked && !held_input_.empty())
    {
      // Only this loop changes held_input_, and dispatching does not reenter it: the reference stays valid.
      dispatch(session, active_run_controller, active_run_input, input_dispatcher, held_input_.front());
      held_input_.pop_front();
      continue;
    }
    runtime_input::InputPollResult polled;
    if (AI_LIKELY(focused_window))
      polled = runtime_input::read_curses_input(focused_window->input_window());
    else
    {
      // Read input from stdscr and hold it.
      polled = runtime_input::read_curses_input(core::Application::instance().terminal_context().stdscr());
      // Do not print the input itself: it is what the user typed or pasted.
      Dout(dc::warning(polled.kind == runtime_input::InputPollKind::Input), "Read terminal input while no TuiWindow[Pad] has the input focus?!");
    }
    if (polled.kind == runtime_input::InputPollKind::Empty)
    {
      // A quarantine ends only when no input is left at all: not while input is held back, which must still be
      // swallowed by the quarantine once it is dispatched.
      if (!blocked && prompt_coordinator.input_quarantined())
        prompt_coordinator.terminal_input_exhausted();
      return false;
    }
    // Discarded control replies consumed input too. Count them toward fairness,
    // but keep draining before an empty fd can hide ncurses-buffered keys.
    if (polled.kind == runtime_input::InputPollKind::Discarded)
      continue;
    // Read the input anyway while the fd is blocked: that drains the descriptor so that the TUI thread can sleep.
    if (blocked)
      held_input_.push_back(std::move(polled.input));
    else
      dispatch(session, active_run_controller, active_run_input, input_dispatcher, polled.input);
  }
  // A full batch may leave bytes in ncurses even without fd readiness. Give
  // application work and due timers another turn, then poll input without sleep.
  return !session.is_stopping();
}

void TuiTerminalInputHandler::dispatch(TuiSessionStopRequest& session, ActiveRun const& active_run_controller, ActiveRunInput& active_run_input,
                                       TuiInputDispatcher& input_dispatcher, runtime_input::RuntimeInput const& input)
{
  TuiInputOutcome const outcome = active_run_controller.active() ? active_run_input.dispatch(input) : input_dispatcher.dispatch(input);
  if (outcome == TuiInputOutcome::Exit)
    session.request_stop();
}

bool TuiTerminalInputHandler::discard_buffered_terminal_input()
{
  // ncurses ERR also covers invalid/incomplete UTF-8, not just an empty fd.
  // Clear every replay source and flush native buffering before accepting keys;
  // otherwise a stale 'a' after a bad byte could become a permission answer.
  runtime_input::clear_startup_input_queue();
  if (!terminal::Context::flushinp())
  {
    terminal_error_ = true;
    return false;
  }
  // Success.
  return true;
}

} // namespace ava::tui

#include "sys.h"
#include "ActiveRun.h"
#include "ActiveRunInput.h"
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
                                          ActiveRun const& active_run_controller, ActiveRunInput& active_run_input, TuiInputDispatcher& input_dispatcher,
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

void TuiTerminalInputHandler::input_pending(TuiSessionStopRequest& session, ActiveRun const& active_run_controller, ActiveRunInput& active_run_input,
                                            TuiInputDispatcher& input_dispatcher, RuntimePromptCoordinator& prompt_coordinator)
{
  if (session.is_stopping())
    return;
  if (service_input_batch(session, active_run_controller, active_run_input, input_dispatcher, prompt_coordinator))
    maybe_have_pending_input();
}

// Count decoded and discarded results alike. A full batch makes input_pending request another
// turn, which services providers, signals and timers before polling buffered input again.
bool TuiTerminalInputHandler::service_input_batch(TuiSessionStopRequest& session, ActiveRun const& active_run_controller, ActiveRunInput& active_run_input,
                                                  TuiInputDispatcher& input_dispatcher, RuntimePromptCoordinator& prompt_coordinator)
{
  // A failed handoff paint stops the session at once (also during this batch), so that no input is dispatched that the
  // user can no longer see the effect of. A failed frame timer paint stops it in the flush that follows the timers.
  for (std::size_t count = 0; count < kInputBatchLimit && !session.is_stopping(); ++count)
  {
    // Process a published final result before decoding more keys: settling the run in service_application_updates
    // requests another input service.
    if (active_run_controller.active() && !active_run_controller.accepts_input())
      return false;
    auto polled = runtime_input::read_curses_input();
    if (polled.kind == runtime_input::InputPollKind::Empty)
    {
      if (prompt_coordinator.input_quarantined())
        prompt_coordinator.terminal_input_exhausted();
      return false;
    }
    // Discarded control replies consumed input too. Count them toward fairness,
    // but keep draining before an empty fd can hide ncurses-buffered keys.
    if (polled.kind == runtime_input::InputPollKind::Discarded)
      continue;
    auto const& input = polled.input;
    TuiInputOutcome const outcome = active_run_controller.active() ? active_run_input.dispatch(input) : input_dispatcher.dispatch(input);
    if (outcome == TuiInputOutcome::Exit)
      session.request_stop();
  }
  // A full batch may leave bytes in ncurses even without fd readiness. Give
  // application work and due timers another turn, then poll input without sleep.
  return !session.is_stopping();
}

bool TuiTerminalInputHandler::discard_buffered_terminal_input()
{
  // ncurses ERR also covers invalid/incomplete UTF-8, not just an empty fd.
  // Clear every replay source and flush native buffering before accepting keys;
  // otherwise a stale 'a' after a bad byte could become a permission answer.
  runtime_input::clear_startup_input_queue();
  auto& terminal = ava::core::Application::instance().terminal_context();
  wchar_t discarded = 0;
  while (terminal.try_get_buffered_keyboard_input(&discarded))
  {
  }
  if (!terminal::Context::flushinp())
  {
    terminal_error_ = true;
    return false;
  }
  // Success.
  return true;
}

} // namespace ava::tui

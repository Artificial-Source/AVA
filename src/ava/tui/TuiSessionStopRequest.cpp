#include "sys.h"
#include "TuiSessionStopRequest.h"
#include "TuiTimeoutHandler.h"
#include "ava/core/Application.h"

namespace ava::tui {

void TuiSessionStopRequest::request_stop()
{
  if (stopping_)
    return;
  stopping_ = true;
  // A stopping session runs no more timers; they must not keep waking the TUI thread.
  stop_timers();
  // The TUI does not end its own event loop: the application decides when to shut down.
  core::Application::instance().request_shutdown();
}

void TuiSessionStopRequest::stop_timers()
{
  timeout_handler_.stop();
}

} // namespace ava::tui

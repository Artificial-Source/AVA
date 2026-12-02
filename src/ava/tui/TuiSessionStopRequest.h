// The stop latch of a TuiSession, for the collaborators that only need to stop the session.
#pragma once

#include "ava/debug/print_members_on.h"

namespace ava::tui {

class TuiTimeoutHandler;

class TuiSessionStopRequest
{
 protected:
  // TUI-thread latch set by request_stop(); once set the session does no more work until shutdown().
  bool stopping_ = false;

 private:
  // Owner of the timers, borrowed for its registry and to stop it; it outlives this session and all feature timers.
  TuiTimeoutHandler& timeout_handler_;

 protected:
  TuiSessionStopRequest(TuiTimeoutHandler& timeout_handler) : timeout_handler_(timeout_handler) { }

 public:
  // TUI thread: stop all further work of this session and ask the application to shut down.
  //
  // The session then stays inert until TuiFrontEnd::run leaves its loop and calls shutdown().
  // Never call this from a timer callback: that deadlocks. Stopping the timers (TuiTimeoutHandler::stop) takes the callback
  // lock of every running timer, including the one whose callback is running, which TuiTimeoutHandler::expire holds
  // until that callback returns.
  void request_stop();

  // Return true if request_stop was called.
  bool is_stopping() const { return stopping_; }

  AVA_DEBUG_PRINT_MEMBERS_ON

 private:
  // Stop all timers.
  void stop_timers();
};

} // namespace ava::tui

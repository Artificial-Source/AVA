#pragma once

#include "ava/debug/print_members_on.h"
#include "utils/threading/EventLoop.h"

namespace ava::tui {

class TuiSession;

// TuiTerminalInputHandler
//
// Receives the terminal input events of the TUI thread's event loop: readiness of the terminal input descriptor,
// and requests to service terminal input that is waiting above that descriptor (TuiFrontEnd::terminal_input_wakeup).
//
// For now this is a shell around the TuiSession that still does all the work.
class TuiTerminalInputHandler
{
 private:
  //FIXME: this should not be here.
  TuiSession* session_; // The object that still does the actual work.

 public:
  //FIXME: setting a TuiSession* is a hack. This function should be removed.
  void set_tui_session(TuiSession* session) { session_ = session; }

  // Handle that the terminal input fd is ready, with ready being the reported conditions, which may include a hangup or error.
  //
  // Reads and dispatches the available input (see TuiSession::terminal_input_ready).
  void input_ready(int fd, utils::threading::EventLoop::ReadyEvents ready);

  // Handle a request to service terminal input that does not make the descriptor readable.
  //
  // Reads and dispatches that input (see TuiSession::service_terminal_input).
  void input_pending();

  AVA_DEBUG_PRINT_MEMBERS_ON
};

} // namespace ava::tui

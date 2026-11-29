#include "sys.h"
#include "TuiSession.h"
#include "TuiTerminalInputHandler.h"

namespace ava::tui {

void TuiTerminalInputHandler::input_ready(int UNUSED_ARG(fd), utils::threading::EventLoop::ReadyEvents ready_events)
{
  session_->terminal_input_ready(ready_events);
}

void TuiTerminalInputHandler::input_pending()
{
  session_->service_terminal_input();
}

} // namespace ava::tui

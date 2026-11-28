#include "sys.h"
#include "ScopedTimeout.h"
#include "ava/core/Application.h"

namespace ava::tui::terminal {

ScopedTimeout::ScopedTimeout(std::chrono::milliseconds delay_ms)
{
  Context& terminal_context = core::Application::instance().terminal_context();
  previous_delay_ms_ = terminal_context.stdscr().getdelay();
  terminal_context.stdscr().timeout(static_cast<int>(delay_ms.count()));
}

ScopedTimeout::~ScopedTimeout()
{
  Context& terminal_context = core::Application::instance().terminal_context();
  terminal_context.stdscr().timeout(previous_delay_ms_);
}

} // namespace ava::tui::terminal

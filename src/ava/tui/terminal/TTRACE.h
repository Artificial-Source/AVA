#pragma once

#ifdef CWDEBUG
#define DEBUG_TERMINAL_TRACE 1
#else
#define DEBUG_TERMINAL_TRACE 0
#endif

#if DEBUG_TERMINAL_TRACE
#include "debug.h"

namespace ava::tui::terminal {

template <typename ...Args>
void ttrace(char const* funcname, Args... args)
{
  Dout(dc::terminal, funcname << '(' << join(", ", args...) << ')');
}

} // namespace ava::tui::terminal


#define TTRACE(...) ttrace(__VA_ARGS__)

#else // DEBUG_TERMINAL_TRACE

#define TTRACE(...) do {} while(0)

#endif // DEBUG_TERMINAL_TRACE

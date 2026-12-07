#include "sys.h"
#include "ScopedTimeout.h"

namespace ava::tui::terminal {

ScopedTimeout::ScopedTimeout(BasicWindow& window, std::chrono::milliseconds delay_ms) : window_(window), previous_delay_ms_(window.getdelay())
{
  window_.timeout(static_cast<int>(delay_ms.count()));
}

ScopedTimeout::~ScopedTimeout()
{
  window_.timeout(previous_delay_ms_);
}

} // namespace ava::tui::terminal

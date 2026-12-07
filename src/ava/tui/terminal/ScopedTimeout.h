#pragma once

#include "BasicWindow.h"
#include "ava/debug/print_members_on.h"

#include <chrono>

namespace ava::tui::terminal {

// Temporarily set the input timeout of a window, restoring the previous one on destruction.
//
// In ncurses the input timeout is a property of a window: it only has effect on reads from that same window.
// Construct and destroy on the TUI thread; the window must outlive this object.
// Nested scopes are supported: destroying an inner scope restores the timeout of the enclosing scope, not blocking reads.
// Not copyable or movable, so that each scope restores exactly once.
struct ScopedTimeout
{
  // Save the current input delay of window, then make reads from window wait at most delay_ms (0 means do not wait).
  ScopedTimeout(BasicWindow& window, std::chrono::milliseconds delay_ms);
  // Restore the input delay that the window had when this scope was constructed.
  ~ScopedTimeout();

  ScopedTimeout(ScopedTimeout const&) = delete;
  ScopedTimeout& operator=(ScopedTimeout const&) = delete;
  ScopedTimeout(ScopedTimeout&&) = delete;
  ScopedTimeout& operator=(ScopedTimeout&&) = delete;

 private:
  // The window whose input timeout was changed.
  BasicWindow& window_;
  // The wgetdelay value of window_ before construction: negative for blocking reads, 0 for nodelay, otherwise milliseconds.
  int previous_delay_ms_;

 public:
  AVA_DEBUG_PRINT_MEMBERS_ON
};

} // namespace ava::tui::terminal

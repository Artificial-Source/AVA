#pragma once

#include "ava/debug/print_members_on.h"
#include <chrono>

namespace ava::tui::terminal {

// Temporarily set the input timeout of stdscr, restoring the previous one on destruction.
//
// Construct on the TUI thread with the Application's terminal Context alive, and destroy it there too.
// Nested scopes are supported: destroying an inner scope restores the timeout of the enclosing scope, not blocking reads.
// Not copyable or movable, so that each scope restores exactly once.
struct ScopedTimeout
{
  // Save the current input delay of stdscr, then make reads on stdscr wait at most delay_ms (0 means do not wait).
  ScopedTimeout(std::chrono::milliseconds delay_ms);
  // Restore the input delay that stdscr had when this scope was constructed.
  ~ScopedTimeout();

  ScopedTimeout(ScopedTimeout const&) = delete;
  ScopedTimeout& operator=(ScopedTimeout const&) = delete;
  ScopedTimeout(ScopedTimeout&&) = delete;
  ScopedTimeout& operator=(ScopedTimeout&&) = delete;

 private:
  // The wgetdelay value of stdscr before construction: negative for blocking reads, 0 for nodelay, otherwise milliseconds.
  int previous_delay_ms_;

 public:
  AVA_DEBUG_PRINT_MEMBERS_ON
};

} // namespace ava::tui::terminal

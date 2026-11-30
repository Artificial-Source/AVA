// Tells the TUI session whether to continue or exit after submission cleanup.
#pragma once

#include "ava/debug/print_members_on.h"

namespace ava::tui {
// A TUI-thread value returned after completion or shutdown: whether the session must stop, and whether cleanup failed.
// A paint failure is not recorded here; the renderer latches it (RuntimeRenderer::render_failed).
// ActiveRun creates the value and TuiSession consumes it after worker retirement.
// It owns no resources; copies require no lifetime coordination beyond TUI dispatch.
class ActiveRunOutcome final
{
 public:
  // Successful completion leaves the session available for another submission.
  [[nodiscard]] static ActiveRunOutcome continue_session() { return {}; }
  // Normal quit or queue failure asks the session to end without inventing a failure.
  [[nodiscard]] static ActiveRunOutcome close_session()
  {
    ActiveRunOutcome result;
    result.break_loop_ = true;
    return result;
  }
  // Record failed shutdown cleanup on the TUI thread. It requires a nonzero exit.
  [[nodiscard]] ActiveRunOutcome with_cleanup_failure() const
  {
    auto result = *this;
    result.break_loop_ = true;
    result.cleanup_failed_ = true;
    return result;
  }
  // The session reads this after the worker and its prompt callbacks are retired.
  [[nodiscard]] bool break_loop() const { return break_loop_; }
  // Session keeps this after per-run state is destroyed.
  [[nodiscard]] bool cleanup_failed() const { return cleanup_failed_; }
  // Only control flags are retained; no submitted or backend content is printable here.
  AVA_DEBUG_PRINT_MEMBERS_ON

 private:
  // Factories alone establish the initial decision; instances contain no borrowed resources.
  ActiveRunOutcome() = default;
  bool break_loop_ = false;                     // Factory/modifiers request session exit on the TUI thread.
  bool cleanup_failed_ = false;                 // Cleanup modifier records a failed release or retirement on the TUI thread.
};
} // namespace ava::tui

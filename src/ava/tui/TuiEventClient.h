#pragma once

#include "TuiWakeup.h"
#include "ava/debug/print_members_on.h"
#include "utils/macros.h"

#include <atomic>

namespace ava::tui {

class TuiEventClient
{
 private:
  TuiWakeup& notify_wakeup_;            // Reference to a TuiWakeup created from notify_event (e.g. RuntimePromptCoordinator::notify_wakeup_).
  mutable std::atomic_bool ready_;      // True iff it is time to call `handle`.

 public:
  TuiEventClient(TuiWakeup& notify_wakeup) : notify_wakeup_(notify_wakeup) { }
  virtual ~TuiEventClient() = default;

  // Called by any thread when they are ready to have `handle` called.
  void trigger() /*threadsafe-*/ const
  {
    ready_.store(true, std::memory_order::relaxed);
    notify_wakeup_.notify();
  }

  // Called from TuiNotificationHandler::notified by the TUI thread every time that woke up and a notify_event was received.
  void process()
  {
    bool ready = ready_.exchange(false, std::memory_order::relaxed);
    // Having multiple registered events it is more likely that it wasn't this event.
    if (AI_UNLIKELY(ready))
      handle();
  }

  AVA_DEBUG_PRINT_MEMBERS_ON

 private:
  // Called by the TUI thread when ready_ is true.
  virtual void handle() = 0;
};

} // namespace ava::tui

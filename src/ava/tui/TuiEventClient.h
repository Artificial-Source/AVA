#pragma once

#include "TuiWakeup.h"
#include "ava/debug/print_members_on.h"
#include "utils/macros.h"

#include <atomic>

namespace ava::tui {

// TuiEventClient
//
// Base class of an object whose handle() the TUI thread calls after any thread called trigger().
// While registered with the TuiEventClientsRegistry, trigger() notifies the event-clients Event, whose dispatch processes
// every registered client; only a client that was triggered since its previous process() calls handle().
class TuiEventClient
{
 private:
  TuiWakeup const event_clients_wakeup_;        // A copy of TuiFrontEnd::event_clients_wakeup(), taken at construction.
  mutable std::atomic_bool ready_;              // True iff it is time to call `handle`.

 public:
  // Construct a client that is not triggered yet.
  //
  // TUI thread: fetches the wakeup of the event-clients Event from the application's TUI frontend, so that trigger() never
  // has to use that accessor from another thread.
  TuiEventClient();
  virtual ~TuiEventClient() = default;

  // Called by any thread when they are ready to have `handle` called.
  void trigger() /*threadsafe-*/ const
  {
    ready_.store(true, std::memory_order::relaxed);
    event_clients_wakeup_.notify();
  }

  // Called from TuiEventClientsRegistry::process_event_clients by the TUI thread every time the event-clients Event was dispatched.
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

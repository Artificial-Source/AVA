#pragma once

#include "ava/debug/print_members_on.h"

#include <vector>

namespace ava::tui {

class TuiEventClient;

// TuiEventClientsRegistry
//
// The TuiEventClients that the TUI thread processes every time the event-clients Event (TuiFrontEnd::event_clients_wakeup)
// is notified. A client notifies that Event through TuiEventClient::trigger, and only a client that triggered handles it.
//
// Every member function is TUI-thread only.
class TuiEventClientsRegistry
{
 private:
  // The clients that process_event_clients() processes.
  // A slot is nullptr when its client was unregistered while process_event_clients() was iterating; it erases it afterwards.
  std::vector<TuiEventClient*> event_clients_;
  bool dispatching_ = false;    // True while process_event_clients() iterates event_clients_.

 public:
  // Register client, so that every notification of the event-clients Event calls client.process().
  //
  // The client must not be registered already, and must be unregistered before it is destroyed.
  // Allowed from inside a client's handle().
  void register_client(TuiEventClient& client);

  // Unregister client, which must be registered.
  //
  // Allowed from inside a client's handle(), including that of client itself.
  void unregister_client(TuiEventClient& client);

  // Called by TuiFrontEnd::run when the event-clients Event was notified: call process() on every registered client.
  void process_event_clients();

  AVA_DEBUG_PRINT_MEMBERS_ON
};

} // namespace ava::tui

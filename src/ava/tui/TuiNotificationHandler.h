#pragma once

#include "ava/debug/print_members_on.h"

#include <vector>

namespace ava::tui {

class TuiSession;
class TuiEventClient;

// TuiNotificationHandler
//
// Receives the software notification events of the TUI thread's event loop.
//
// Every member function is TUI-thread only.
// For now this is also a shell around the TuiSession that still does most of the work.
class TuiNotificationHandler
{
 private:
  //FIXME: this should not be here.
  TuiSession* session_; // The object that still does the actual work.

  // The clients that notified() passes every notification to.
  // A slot is nullptr when its client was unregistered while notified() was iterating; notified() erases it afterwards.
  std::vector<TuiEventClient*> clients_;
  bool dispatching_ = false;    // True while notified() iterates clients_.

 public:
  //FIXME: setting a TuiSession* is a hack. This function should be removed.
  void set_tui_session(TuiSession* session) { session_ = session; }

  // Register client, so that every notification calls client.process().
  //
  // The client must not be registered already, and must be unregistered before it is destroyed.
  // Allowed from inside a client's handle().
  void register_client(TuiEventClient& client);

  // Unregister client, which must be registered.
  //
  // Allowed from inside a client's handle(), including that of client itself.
  void unregister_client(TuiEventClient& client);

  // Handle that a producer notified notify_event.
  //
  // Lets the session handle it, then calls process() on every registered client.
  void notified();

  AVA_DEBUG_PRINT_MEMBERS_ON
};

} // namespace ava::tui

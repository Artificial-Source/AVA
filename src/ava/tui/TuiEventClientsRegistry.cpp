#include "sys.h"
#include "TuiEventClient.h"
#include "TuiEventClientsRegistry.h"
#include "debug.h"
#if CW_DEBUG
#include "TuiFrontEnd.h"                // TuiFrontEnd::is_tui_thread.
#endif

#include <algorithm>

namespace ava::tui {

void TuiEventClientsRegistry::register_client(TuiEventClient& client)
{
  // A client was registered twice; every register_client must be paired with one unregister_client.
  ASSERT(std::ranges::find(event_clients_, &client) == event_clients_.end());
  event_clients_.push_back(&client);
}

void TuiEventClientsRegistry::unregister_client(TuiEventClient& client)
{
  auto const slot = std::ranges::find(event_clients_, &client);
  // Unregistering a client that is not registered; only call unregister_client after a matching register_client.
  ASSERT(slot != event_clients_.end());
  // While process_event_clients() iterates, keep the indices stable; it erases the empty slot afterwards.
  if (dispatching_)
    *slot = nullptr;
  else
    event_clients_.erase(slot);
}

void TuiEventClientsRegistry::process_event_clients()
{
  dispatching_ = true;
  // Iterate by index: process() may register or unregister clients, which can reallocate event_clients_.
  // A client registered during this loop is processed in the same loop.
  try
  {
    for (std::size_t i = 0; i < event_clients_.size(); ++i)
      if (TuiEventClient* client = event_clients_[i])
        client->process();
  }
  catch (...)
  {
    dispatching_ = false;
    std::erase(event_clients_, nullptr);
    throw;
  }
  dispatching_ = false;
  std::erase(event_clients_, nullptr);
}

} // namespace ava::tui

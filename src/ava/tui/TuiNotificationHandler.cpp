#include "sys.h"
#include "TuiNotificationHandler.h"
#include "TuiEventClient.h"
#include "TuiRunningTimers.h"
#include "TuiSession.h"
#include "debug.h"
#if CW_DEBUG
#include "TuiFrontEnd.h"                // TuiFrontEnd::is_tui_thread.
#endif

#include <algorithm>

namespace ava::tui {

void TuiNotificationHandler::register_client(TuiEventClient& client)
{
  // A client was registered twice; every register_client must be paired with one unregister_client.
  ASSERT(std::ranges::find(clients_, &client) == clients_.end());
  clients_.push_back(&client);
}

void TuiNotificationHandler::unregister_client(TuiEventClient& client)
{
  auto const slot = std::ranges::find(clients_, &client);
  // Unregistering a client that is not registered; only call unregister_client after a matching register_client.
  ASSERT(slot != clients_.end());
  // While notified() iterates, keep the indices stable; it erases the empty slot afterwards.
  if (dispatching_)
    *slot = nullptr;
  else
    clients_.erase(slot);
}

void TuiNotificationHandler::notified()
{
  session_->notified();
  dispatching_ = true;
  // Iterate by index: process() may register or unregister clients, which can reallocate clients_.
  // A client registered during this loop is processed in the same loop.
  try
  {
    for (std::size_t i = 0; i < clients_.size(); ++i)
      if (TuiEventClient* client = clients_[i])
        client->process();
  }
  catch (...)
  {
    dispatching_ = false;
    std::erase(clients_, nullptr);
    throw;
  }
  dispatching_ = false;
  std::erase(clients_, nullptr);
}

} // namespace ava::tui

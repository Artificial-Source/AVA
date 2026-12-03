#include "sys.h"
#include "AutoResolvingQuestion.h"
#include "TuiFrontEnd.h"
#include "runtime_prompts_internal.h"
#include "ava/core/Application.h"
#include "debug.h"

namespace ava::tui {

void AutoResolvingQuestion::start()
{
  // start() was called twice; the coordinator must call stop() when it retires a question, before it shows the next one.
  ASSERT(!registered_);
  core::Application::tui_frontend().event_clients_registry().register_client(*this);
  registered_ = true;
}

void AutoResolvingQuestion::stop()
{
  if (!registered_)
    return;
  core::Application::tui_frontend().event_clients_registry().unregister_client(*this);
  registered_ = false;
}

// Called from TuiEventClientsRegistry::process_event_clients() after trigger().
// auto_resolve_question() returns nothing when no question is open, or when its check is still false.
// Completing the question calls stop() (through retire_active_callbacks), which unregisters this client.
void AutoResolvingQuestion::handle()
{
  if (auto answer = coordinator_.auto_resolve_question())
    static_cast<void>(coordinator_.complete_question(std::move(*answer)));
}

} // namespace ava::tui

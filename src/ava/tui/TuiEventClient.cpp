#include "sys.h"
#include "TuiEventClient.h"
#include "TuiFrontEnd.h"
#include "ava/core/Application.h"

namespace ava::tui {

TuiEventClient::TuiEventClient() : event_clients_wakeup_(core::Application::tui_frontend().event_clients_wakeup()), ready_(false)
{
}

} // namespace ava::tui

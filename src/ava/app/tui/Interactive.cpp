#include "sys.h"
#include "Interactive.h"
#include "ava/app/runtime/Session.h"
#include "ava/agent/subagent_coordinator.h"

#include <utility>

namespace ava::app {

Interactive::Interactive(runtime::session_ts& unlocked_session, ApplicationCatalogCache&& application_catalog_cache, std::size_t title_catalog_cursor,
                         tui::TuiRuntimeOptions&& options)
    : application_catalog_(std::move(application_catalog_cache), title_catalog_cursor),
      tui_frontend_(unlocked_session, application_catalog_, std::move(options)),
      branch_summary_(unlocked_session, application_catalog_, tui_frontend_.branch_summary_wakeup({}))
{
  // Wake the TUI thread whenever a subagent changed. This is the only subagent coordinator: every later session reuses it,
  // and no subagent can have started yet. The wakeup stays harmless after the TUI stopped (notify() then does nothing).
  if (auto const& coordinator = runtime::session_ts::rat(unlocked_session)->subagent_coordinator())
    coordinator->set_wake_frontend([wakeup = tui_frontend_.subagents_wakeup({})]() { wakeup.notify(); });
}

} // namespace ava::app

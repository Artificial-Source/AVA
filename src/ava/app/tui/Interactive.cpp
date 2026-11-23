#include "sys.h"
#include "Interactive.h"

#include <utility>

namespace ava::app {

Interactive::Interactive(runtime::session_ts& unlocked_session, ApplicationCatalogCache&& application_catalog_cache, std::size_t title_catalog_cursor,
                         tui::TuiRuntimeOptions&& options)
    : application_catalog_(std::move(application_catalog_cache), title_catalog_cursor),
      tui_frontend_(unlocked_session, application_catalog_, std::move(options)),
      branch_summary_(unlocked_session, application_catalog_, tui_frontend_.branch_summary_wakeup({}))
{
}

} // namespace ava::app

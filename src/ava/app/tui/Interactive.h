#pragma once

#include "BranchSummary.h"
#include "TuiFrontEnd.h"
#include "ava/debug/print_members_on.h"
#include "ava/app/command_palette.h"    // ApplicationCatalogCoordinator, ApplicationCatalogCache
#include "ava/app/runtime/session_ts.h"
#include "ava/tui/runtime.h"            // tui::TuiRuntimeOptions

#include <cstddef>

namespace ava::app {

// Everything that only exists while AVA runs as an interactive TUI.
//
// Owned by app::Application, see Application::interactive(), from just before the TUI thread starts until
// right after it was joined. Construction and destruction happen on the main thread; the members may be
// accessed by any thread in between, each according to its own thread-safety rules.
class Interactive
{
 private:
  // The order of these members is important: each may use the members declared before it,
  // up to and including in its destructor.
  ApplicationCatalogCoordinator application_catalog_;   // The session, slash-command and file-reference catalog shown by the TUI.
  TuiFrontEnd tui_frontend_;                            // The TUI frontend; its run() is the TUI thread.
  BranchSummary branch_summary_;                        // Summarizing abandoned parent sessions; wakes tui_frontend_.

 public:
  // Create the interactive state for unlocked_session.
  //
  // application_catalog_cache and title_catalog_cursor initialize the catalog; options the frontend's startup presentation.
  // Throws core::Error when one of the application workers can't be created.
  // unlocked_session must outlive this object.
  Interactive(runtime::session_ts& unlocked_session, ApplicationCatalogCache&& application_catalog_cache, std::size_t title_catalog_cursor,
              tui::TuiRuntimeOptions&& options);

  // Accessors.
  TuiFrontEnd& tui_frontend()
  {
    // Non-const access is only allowed by the TUI thread.
    ASSERT(tui::TuiFrontEnd::is_tui_thread());
    return tui_frontend_;
  }
  BranchSummary& branch_summary() { return branch_summary_; }
  ApplicationCatalogCoordinator& application_catalog() { return application_catalog_; }

  // Holds the frontend and workers; nothing useful to print.
  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT
};

} // namespace ava::app

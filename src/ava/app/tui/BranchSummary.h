#pragma once

#include "ava/debug/print_members_on.h"
#include "ava/app/runtime/session_ts.h"
#include "ava/tui/TuiWakeup.h"
#include "ava/tui/runtime.h"            // tui::TuiBranchSummarySnapshot
#include "ava/core/result.h"
#include "threadsafe/threadsafe.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <string_view>

namespace ava::app {

// Forward declarations.
class ApplicationCatalogCoordinator;
class BranchSummaryCoordinator;
struct BranchSummarySnapshot;

// The interactive-mode owner of "summarize abandoned parent" work.
//
// Owns the BranchSummaryCoordinator, whose worker prepares, generates and appends the summary to the parent session,
// and refreshes the session catalog after a finished summary changed the session tree.
// The TUI starts, confirms and cancels an operation through app::TuiFrontEnd, and is woken through the wakeup
// that was passed to the constructor every time the operation has a new state; it then reads that state with snapshot().
//
// prepare, confirm, cancel, snapshot and shutdown are called by the TUI thread.
// The rest runs on whichever thread the coordinator publishes a new state from.
class BranchSummary
{
 private:
  // The result of the catalog refresh that published() does for a finished branch summary.
  struct State
  {
    // The generation of the last finished branch summary for which the session catalog was refreshed; 0 if none.
    std::uint64_t refreshed_generation = 0;
    // Whether that refresh succeeded.
    bool refresh_succeeded = false;

    AVA_DEBUG_PRINT_MEMBERS_ON
  };
  using state_ts = threadsafe::Unlocked<State, threadsafe::policy::Primitive<std::mutex>>;

  runtime::session_ts& unlocked_session_;               // The session of the interactive TUI.
  ApplicationCatalogCoordinator& application_catalog_;  // The session catalog that is refreshed after a summary changed the session tree.
  tui::TuiWakeup const wakeup_;                         // Wakes the TUI thread after every published state; created from TuiFrontEnd::branch_summary_event_.

  // Written by whichever thread publishes a branch-summary state (normally the coordinator's worker), read by the TUI thread.
  // Mutable because it is thread-safe.
  mutable state_ts state_;

  // Declared last, so that its worker is joined before the members above are destroyed.
  std::shared_ptr<BranchSummaryCoordinator> coordinator_;

  // Called by the coordinator, without its lock, every time it publishes snapshot.
  //
  // Runs on the publishing thread: the coordinator's worker, or the caller of prepare() or shutdown().
  // When snapshot reports a finished operation that changed the session tree, this first refreshes the
  // session catalog (which reads the workspace's sessions) and records the result for that generation.
  // It then wakes the TUI thread, so that the TUI only has to read the new state.
  void published(BranchSummarySnapshot const& snapshot);

 public:
  // Create the coordinator and its worker, for unlocked_session, refreshing application_catalog and notifying wakeup.
  //
  // Throws core::Error when the coordinator can't be created.
  // unlocked_session and application_catalog must outlive this object.
  BranchSummary(runtime::session_ts& unlocked_session, ApplicationCatalogCoordinator& application_catalog, tui::TuiWakeup wakeup);

  // Prepare an operation that summarizes the abandoned parent session session_id, a session of the catalog.
  //
  // Returns the state of the new operation, or an error when session_id isn't in the catalog or another operation is active.
  core::Result<tui::TuiBranchSummarySnapshot> prepare(std::string_view session_id) const;

  // Return the current state of the latest operation, projected for the TUI.
  //
  // A finished operation that changed the session tree reports TuiBranchSummaryCatalogRefresh::Pending until
  // published() refreshed the catalog; the notification that follows makes the TUI read the state again.
  tui::TuiBranchSummarySnapshot snapshot() const;

  // Confirm the operation with generation; it then generates the summary.
  core::Result<bool> confirm(std::uint64_t generation) const;
  // Cancel the operation with generation.
  core::Result<bool> cancel(std::uint64_t generation) const;

  // Cancel any active operation and join the worker.
  void shutdown();

  // Holds a session reference and a worker; nothing useful to print.
  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT
};

} // namespace ava::app

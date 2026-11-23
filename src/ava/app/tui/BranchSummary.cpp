#include "sys.h"
#include "BranchSummary.h"
#include "interactive_tui_internal.h"   // interactive_internal::tui_branch_summary_snapshot
#include "ava/app/branch_summary_coordinator.h"
#include "ava/app/command_palette.h"    // ApplicationCatalogCoordinator

#include <utility>

namespace ava::app {

BranchSummary::BranchSummary(runtime::session_ts& unlocked_session, ApplicationCatalogCoordinator& application_catalog, tui::TuiWakeup wakeup)
    : unlocked_session_(unlocked_session), application_catalog_(application_catalog), wakeup_(std::move(wakeup))
{
  // The coordinator calls published for every state it publishes. Its worker is joined (shutdown(), or the
  // coordinator's destructor, which runs before the other members of this object are destroyed) before
  // the members used by that call die.
  auto created = BranchSummaryCoordinator::create({.on_snapshot = [this](BranchSummarySnapshot const& snapshot) { published(snapshot); }});
  if (!created)
    throw std::move(created.error());
  coordinator_ = std::move(*created);
}

void BranchSummary::published(BranchSummarySnapshot const& snapshot)
{
  // Only a finished operation that appended (or found) a summary changes the session tree.
  // Do the slow refresh here, on the publishing worker, so that the TUI thread never has to.
  if (snapshot.terminal() && snapshot.refresh_required)
  {
    bool succeeded = false;
    try
    {
      succeeded = application_catalog_.refresh_session_tree(unlocked_session_).has_value();
    }
    catch (...)
    {
    }
    state_ts::wat state_w{state_};
    state_w->refreshed_generation = snapshot.generation;
    state_w->refresh_succeeded = succeeded;
  }
  // Wake the TUI thread only after the refresh result is recorded: snapshot() reports Pending until then,
  // and this notification is what makes the TUI read the state again.
  wakeup_.notify();
}

core::Result<tui::TuiBranchSummarySnapshot> BranchSummary::prepare(std::string_view session_id) const
{
  auto source = application_catalog_.session_summary(session_id);
  if (!source)
    return std::unexpected(std::move(source.error()));
  if (!*source)
    return std::unexpected(core::Error(core::ErrorCategory::NotFound, "selected parent session is unavailable"));
  auto request = make_branch_summary_operation_request(unlocked_session_, std::move(**source));
  if (!request)
    return std::unexpected(std::move(request.error()));
  auto prepared = coordinator_->prepare(std::move(*request));
  if (!prepared)
    return std::unexpected(std::move(prepared.error()));
  auto operation = coordinator_->snapshot();
  if (operation.generation != *prepared)
    return std::unexpected(core::Error(core::ErrorCategory::Unknown, "parent summary generation is unavailable"));
  return interactive_internal::tui_branch_summary_snapshot(operation);
}

tui::TuiBranchSummarySnapshot BranchSummary::snapshot() const
{
  auto operation = interactive_internal::tui_branch_summary_snapshot(coordinator_->snapshot());
  // The coordinator publishes a finished state before published() refreshed the catalog.
  // Report whether that refresh is done; until it is, the TUI keeps waiting for the next notification.
  if (operation.catalog_refresh == tui::TuiBranchSummaryCatalogRefresh::Pending)
  {
    state_ts::rat state_r{state_};
    if (state_r->refreshed_generation == operation.generation)
      operation.catalog_refresh = state_r->refresh_succeeded ? tui::TuiBranchSummaryCatalogRefresh::Refreshed : tui::TuiBranchSummaryCatalogRefresh::Failed;
  }
  return operation;
}

core::Result<bool> BranchSummary::confirm(std::uint64_t generation) const
{
  return coordinator_->confirm(generation);
}

core::Result<bool> BranchSummary::cancel(std::uint64_t generation) const
{
  return coordinator_->cancel(generation);
}

void BranchSummary::shutdown()
{
  coordinator_->shutdown();
}

} // namespace ava::app

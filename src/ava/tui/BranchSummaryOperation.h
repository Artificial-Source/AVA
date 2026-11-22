// Presents asynchronous parent-summary progress through frontend snapshots.
// See docs/engineering/tui-architecture.md for the owner relationships.
#pragma once

#include "runtime_state_internal.h"
#include "ava/debug/print_members_on.h"

namespace ava::tui {

class BranchSummaryActions;

class RuntimeRenderer;
class SelectorHost;
namespace terminal {
class Context;
}

// TUI-thread result consumed by Session; finishing the modal does not transfer worker ownership.
enum class BranchSummaryOutcome
{
  // No summary UI operation is active, so normal input may proceed.
  Inactive,
  // Keep the modal alive while backend work or confirmation remains.
  Pending,
  // The modal finished or prepare failed. A successfully prepared operation restores its prior list.
  Settled,
  // Modal cleanup permits the requested exit and closes the selector; app teardown still joins work.
  ExitReady,
  // The renderer reports a known failure when a frame is requested; Session must shut down.
  RenderFailed
};

// TUI-thread cancellation intent; neither choice synchronously joins the backend worker.
enum class BranchSummaryCancelMode
{
  // After handling cancellation's result, return to the prior session selector.
  ContinueSession,
  // Remember exit intent until modal cleanup permits Session to stop.
  ExitAfterSettlement
};

// Session owns this TUI-thread summary modal. The app-owned branch summary coordinator
// owns the worker, mutex and result snapshots. All methods here run on the TUI thread;
// frontend calls copy snapshots or submit generation-tagged commands across that boundary.
// This owner has no worker or UI mutex, and no timer: every time the worker publishes a
// new state it notifies a dedicated event of the TUI event loop, which then calls
// state_changed(). Its borrowed owners outlive it. Cancellation is not a join: the app
// must stop/join the coordinator before destroying anything captured by its worker callbacks.
class BranchSummaryOperation final
{
 public:
  // TUI thread: start inactive without launching work.
  // Frontend and session collaborators outlive this owner; backend execution remains frontend-owned.
  BranchSummaryOperation(BranchSummaryActions& frontend, RuntimePresentationState& presentation, SelectorHost& selectors, RuntimeRenderer& renderer,
                         terminal::Context& terminal_context);
  // Not copyable: one owner restores the prior selector.
  BranchSummaryOperation(BranchSummaryOperation const&) = delete;
  BranchSummaryOperation& operator=(BranchSummaryOperation const&) = delete;

  // TUI thread: the worker published a new state; read the latest snapshot once and update the modal.
  //
  // Several notifications may have merged into this one call. That is fine because a snapshot is a state,
  // not an event: it replaces the previous one and contains everything the modal needs. Returns Inactive
  // when no summary is active (for example a late notification after the modal finished).
  [[nodiscard]] BranchSummaryOutcome state_changed();
  // TUI thread: tell Session whether summary input must capture ordinary editor actions.
  [[nodiscard]] bool active() const noexcept;
  // TUI thread: call with no active summary; prepare backend work and save the list
  // checkpoint before consuming its generation. Later progress arrives through state_changed().
  [[nodiscard]] BranchSummaryOutcome start(SelectListView session_view, std::size_t selected_index, std::string selected_value);
  // TUI thread: request cooperative cancellation for this generation and latch exit intent.
  // Pending means the worker may still use app callbacks; its final state arrives through state_changed().
  // Finishing the modal does not establish that all worker callbacks have returned.
  [[nodiscard]] BranchSummaryOutcome cancel(BranchSummaryCancelMode mode);
  // TUI thread: route cancel/exit/confirmation for the current phase; other modal input
  // is rejected with a bell and cannot edit the underlying draft.
  [[nodiscard]] BranchSummaryOutcome handle_input(InputEvent const& input);

  // The owned session catalog checkpoint contains user paths and labels; keep them
  // out of generated debug output.
  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT

 private:
  // TUI thread: restore the prior query/selection identity into refreshed or checkpoint rows.
  void restore_selector(SelectListView view);
  // TUI thread: keep transient status and open selector subtitle consistent for callback failures.
  void present_status(std::string status);
  // TUI thread: consume a finished-operation snapshot, restore the (refreshed) session list
  // or the checkpoint, and finish the modal. This does not join the app worker.
  [[nodiscard]] BranchSummaryOutcome settle(TuiBranchSummarySnapshot const& operation);
  // TUI thread: ignore stale generations; matching snapshots update or finish the modal.
  // A finished operation whose catalog refresh is still pending keeps the modal open.
  // The supplied snapshot is owned by the caller and retained only by value as needed.
  [[nodiscard]] BranchSummaryOutcome consume(TuiBranchSummarySnapshot const& operation);
  // TUI thread: only AwaitingConfirmation submits consent for the current generation;
  // callback rejection preserves the modal and reports failure for continued polling.
  [[nodiscard]] BranchSummaryOutcome confirm();
  // TUI thread: copy a backend snapshot through the frontend; an exception finishes
  // the local UI as failed. Backend shutdown responsibility remains with the app.
  [[nodiscard]] BranchSummaryOutcome poll();

  // Frontend-owned narrow summary interface outlives this TUI-thread operation.
  BranchSummaryActions& frontend_;
  // Borrowed from Session; display state; receives status updates for this operation.
  RuntimePresentationState& presentation_state_;
  // Borrowed from Session; sole modal storage, replaced by progress and restored when finished.
  SelectorHost& selectors_;
  // Session's already-constructed renderer outlives this operation; application
  // servicing requests frames through it after applying a changed snapshot.
  RuntimeRenderer& renderer_;
  // Terminal outlives this owner and supplies TUI-thread modal rejection bells.
  terminal::Context& terminal_context_;
  // TUI-thread active-modal flag, set after successful prepare and cleared when the modal finishes.
  bool active_ = false;
  // TUI-thread sticky exit intent for this operation; cancellation failure does not erase it.
  bool exit_requested_ = false;
  // TUI-thread backend generation accepted by start; guards against stale snapshots and commands.
  std::uint64_t generation_ = 0;
  // TUI-thread latest matching phase; controls whether Enter can confirm the summary.
  TuiBranchSummaryPhase phase_ = TuiBranchSummaryPhase::Idle;
  // TUI-thread owned checkpoint for cancellation/failure or catalog-refresh failure.
  SelectListView prior_session_view_;
  // TUI-thread fallback row when restoration cannot find the original selected identity.
  std::size_t prior_selected_index_ = 0;
  // TUI-thread source session identity, copied before the prior list is replaced.
  ava::core::NoLogString selected_source_value_;
};

} // namespace ava::tui

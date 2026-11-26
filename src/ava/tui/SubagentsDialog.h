// The subagents modal dialog: a job list and an inspector of one job; the backend owns the jobs themselves.
#pragma once

#include "TuiTimerHandle.h"
#include "ava/debug/print_members_on.h"
#include "ava/tui/runtime.h"

#include <chrono>
#include <cstddef>
#include <optional>
#include <string>

namespace ava::tui {

class RuntimePresentationState;

class SelectorHost;
class TuiTimeoutHandler;

// Owned TUI-thread dispatch result returned to session routing; no borrowed data survives the synchronous
// handler.
struct SubagentsDialogInputResult
{
  // Tell the dispatcher that the subagents modal dialog consumed this key even when its view did not change.
  bool handled = false;
  // Ask session rendering to repaint the updated job list or inspector.
  bool changed = false;
  // Request terminal feedback at the caller without giving this result terminal ownership.
  bool beep = false;

  AVA_DEBUG_PRINT_MEMBERS_ON
};

// SubagentsDialog
//
// The subagents modal dialog (opened with /subagents), shown in one of two modes:
// the job list (all subagent jobs of the session) and the inspector (the transcript of one job).
// The jobs themselves are owned by the backend; this dialog only keeps what it currently shows,
// and everything is cleared again when it closes.
//
// Session-owned and TUI-thread only. Frontend, projection, selector host and timer registry outlive it.
// Discovery runs only while open; close/destruction cancels it before releasing view data and never stops backend jobs.
class SubagentsDialog final
{
 public:
  // TUI-thread monotonic clock shared with discovery timer scheduling.
  using Clock = std::chrono::steady_clock;
  // Schedule discovery every 150 ms while open; loop work may delay dispatch. Closed mode has no discovery wake.
  static constexpr auto kPollInterval = std::chrono::milliseconds(150);

  // Projection and selector host outlive this TUI-owned presentation.
  // Destruction clears only what the dialog shows; backend jobs keep their owner.
  SubagentsDialog(RuntimePresentationState& presentation, SelectorHost& selectors);
  // TUI thread: close presentation and timer while borrowed host/projection still live.
  ~SubagentsDialog();
  // Not copyable: one dialog owns its job list, inspector and the discovery callback target.
  SubagentsDialog(SubagentsDialog const&) = delete;
  SubagentsDialog& operator=(SubagentsDialog const&) = delete;

  // TUI setup: register the discovery timer at this stable address. The registry
  // outlives this owner; callbacks only mark a read due, never call the frontend.
  void create_timers(TuiTimeoutHandler const& tui_timeout_handler);
  // TUI application stage: consume pending discovery once, even after several
  // timer ticks. Return true only when visible state changed and needs a frame.
  // Service before the host-prompt guard; discovery of the subagents dialog remains eligible.
  [[nodiscard]] bool service_if_due();
  // TUI thread: initialize a fresh job list or unavailable placeholder, publish it, and start discovery
  // cadence.
  [[nodiscard]] bool open(Clock::time_point now = Clock::now());
  // TUI thread while open: route job-list/inspector actions and return changed/beep feedback; backend
  // callbacks are synchronous borrowed calls.
  [[nodiscard]] SubagentsDialogInputResult handle_input(InputEvent const& event, Clock::time_point now = Clock::now());
  // Close the dialog and stop polling while the borrowed host/snapshot live.
  void close();

  // TUI thread: report whether the dialog is open, so that it still uses discovery and its own input routing.
  [[nodiscard]] bool active() const noexcept;
  // TUI thread: report whether the dialog shows its job list.
  [[nodiscard]] bool job_list_active() const noexcept;
  // TUI thread: report whether the dialog shows its inspector.
  [[nodiscard]] bool inspector_active() const noexcept;
  // TUI thread: borrow selected job identity until close/cycle/open mutates it or this dialog dies.
  [[nodiscard]] std::string_view active_job_id() const noexcept;
  // TUI thread: copy last accepted inspector generation for conditional refresh; reset when selected job
  // changes.
  [[nodiscard]] std::optional<std::uint64_t> known_generation() const noexcept;

  // Inspector messages and job-list checkpoints contain arbitrary user text;
  // the borrowed projection must not become generated debug output.
  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT

 private:
  // TUI-thread mode of the dialog; publish ensures job list and inspector are never displayed together.
  enum class Mode
  {
    // The dialog is closed: no input routing or periodic discovery is active.
    Closed,
    // The job list is shown; SelectorHost owns the visible list's current query and selection.
    JobList,
    // The inspector is shown; job_list_ retains a checkpoint to return to.
    Inspector,
  };

  // TUI thread: preserve selected job identity/query while refreshing list facts; mark missing inspected jobs
  // evicted.
  [[nodiscard]] bool refresh_job_list();
  // TUI thread: apply generation-aware inspector frames; retain prior content on unavailability and follow tail
  // only if already there.
  [[nodiscard]] bool refresh_inspector();
  // TUI thread: validate enabled row, reset job generation, inspect it, then replace the job list with the
  // inspector.
  [[nodiscard]] bool open_inspector();
  // TUI thread: cycle only enabled rows and reuse open_inspector so old generation/scroll cannot leak
  // to another job.
  [[nodiscard]] bool cycle_inspector(bool forward);
  // TUI thread: apply signed movement through clamping and publish only if visible scroll changes.
  [[nodiscard]] bool scroll_inspector(std::ptrdiff_t delta);
  // TUI thread: clamp against current screen geometry before publishing inspector scroll.
  [[nodiscard]] bool set_inspector_scroll(std::size_t offset);
  // TUI thread: retire inspected-job state and restore list checkpoint while leaving discovery active.
  void close_to_job_list();
  // TUI thread: show the job list or the inspector (never both) and clamp its selection/scroll before
  // updating the screen data.
  void publish();
  // TUI thread discovery: refresh list first, inspect only after a successful list read, then publish once if
  // changed.
  [[nodiscard]] bool refresh();
  // TUI timer callback: mark one application-stage read due. Several ticks
  // coalesce; no frontend call, view mutation or rendering happens here.
  void discover_progress(Clock::time_point now);

  // Borrowed projection owner outlives the dialog; close/destruction publishes the retirement here.
  RuntimePresentationState& presentation_;
  // Borrowed session host outlives this dialog; while the job list is shown, it owns the query and
  // current selection.
  SelectorHost& selectors_;
  // TUI-thread visible mode changed by open/close/cycle transitions and consumed by input/discovery.
  Mode mode_ = Mode::Closed;
  // TUI-thread job-list checkpoint for returning from the inspector. Refresh from SelectorHost before leaving
  // the job list or reconciling backend rows; the host owns the visible query and selection.
  SelectListView job_list_;
  // TUI-thread owned inspector content and scroll; reset whenever selected job changes or the dialog closes.
  SubagentInspectorView inspector_;
  // TUI-thread selected opaque backend job identity; empty outside inspector mode.
  std::string job_id_;
  // TUI-thread most recent nonzero inspector generation; permits not-modified replies without replacing
  // messages.
  std::optional<std::uint64_t> known_generation_ = std::nullopt;
  // TUI-thread local read-failure indicator combined with backend frame status at publication; success clears
  // it.
  bool refresh_unavailable_ = false;
  // TUI-thread guard preventing inspection against an unavailable latest list; reset on fresh open/close.
  bool last_list_refresh_succeeded_ = true;
  // TUI timer sets this while open; application service consumes it once.
  // Opening or closing clears stale work so it cannot refresh a different view.
  bool discovery_due_ = false;
  // TUI-thread periodic refresh timer; disarmed on close and destroyed before borrowed owners can
  // retire.
  TuiTimerHandle discovery_timer_;
};

}  // namespace ava::tui

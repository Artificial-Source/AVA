// Composes the interactive TUI; start with docs/engineering/tui-architecture.md.
#pragma once

#include "ActiveRun.h"
#include "ActiveRunInput.h"
#include "BranchSummaryOperation.h"
#include "CommandOutput.h"
#include "Composer.h"
#include "PendingAttachments.h"
#include "SelectorHost.h"
#include "SelectorInputController.h"
#include "SessionSelector.h"
#include "SessionTransitionCoordinator.h"
#include "SettingsDialog.h"
#include "SubagentsDialog.h"
#include "TuiInputDispatcher.h"
#include "TuiSessionStopRequest.h"
#include "TuiTimeoutHandler.h"
#include "TuiWakeup.h"
#include "prompt_stash_internal.h"
#include "runtime_actions_internal.h"
#include "runtime_input_internal.h"
#include "runtime_mermaid_internal.h"
#include "runtime_navigation_internal.h"
#include "runtime_plugin_ui_internal.h"
#include "runtime_prompts_internal.h"
#include "runtime_render_internal.h"
#include "runtime_state_internal.h"
#include "runtime_submit_internal.h"
#include "runtime_transcript_search_internal.h"
#include "runtime_views_internal.h"
#include "session_grants.h"
#include "ava/debug/print_members_on.h"
#include "ava/app/ExitCode.h"

namespace ava::tui {
class TuiSessionActions;

// TuiFrontEnd::run owns this object for one interactive session on the TUI thread.
// The application-owned frontend and initialized terminal Context outlive it.
// Feature owners keep their own state; this object performs transitions between owners.
// Workers receive synchronized endpoints, never this object. Member order preserves
// borrows through shutdown and reverse destruction.
//
// TuiFrontEnd::run owns the event loop and drives this session through its public members,
// partly via the handlers TuiTerminalInputHandler and TuiNotificationHandler:
// it calls start() once, then for every wakeup the handlers of the Events that it received: TuiTerminalInputHandler::input_ready,
// TuiTerminalInputHandler::input_pending, terminal_resized(), terminal_signal_received(), branch_summary_changed(), subagents_changed(),
// service_run_prompt(), poll_run_plugin_ui(), consume_run_events(), complete_run() and/or mermaid_changed(),
// until the application terminates the loop; and finally shutdown().
// Timers do not go through this object: TuiTimeoutHandler owns them and runs them at the start of every turn.
// The one exception is the frame timer of the renderer, which paints through paint_due_frame() when a frame becomes due.
// No handler paints: changes request a frame, which the frame timer paints when it becomes due.
// Terminal input is read only by TuiTerminalInputHandler::input_pending.
// Read docs/engineering/tui-architecture.md before adding a feature or timer.
class TuiSession final : public TuiSessionStopRequest
{
 public:
  // TUI thread: construct once after terminal initialization. Members may register
  // timers on timeout_handler while being built, but only timeout_handler dispatches them.
  // Frontend, Context and timeout_handler outlive the session; status text is copied during initialization.
  // The TuiEventClients of the session (the auto-resolving question) wake the TUI thread through copies of notify_wakeup;
  // the other producers through the wakeups of frontend.
  TuiSession(TuiFrontEnd& frontend, terminal::Context& terminal_context, std::string const& initial_status_line, TuiTimeoutHandler& timeout_handler,
             TuiWakeup&& notify_wakeup);
  // TUI thread: stop new worker requests and join active work while all feature
  // owners are still alive. This also covers exceptions.
  ~TuiSession();
  // Not copyable or movable: timers and input callbacks hold member addresses.
  TuiSession(TuiSession const&) = delete;
  TuiSession& operator=(TuiSession const&) = delete;
  TuiSession(TuiSession&&) = delete;
  TuiSession& operator=(TuiSession&&) = delete;

  // TUI thread, once before the first wait: paint the initial frame.
  //
  // A paint failure stops the session at once.
  // Requests a first service of the terminal input: input captured while the terminal was initialized
  // waits above the descriptor and would otherwise not be read until the user types again.
  void start();
  // TUI thread: the terminal was resized (SIGWINCH).
  //
  // Resizes the ncurses screen to the kernel's terminal size; when that changed it, which queues KEY_RESIZE,
  // requests an input service, which decodes that and requests the resized frame, and a poll of the active run's
  // plugin UI, which rechecks whether its surfaces still fit.
  void terminal_resized();
  // TUI thread: SIGINT or SIGTERM arrived.
  //
  // Stops the session at once, regardless of its state, and makes shutdown() return ExitCode::interrupted.
  // An active run or branch summary is not waited for: shutdown() and the application's teardown cancel and join them.
  // Does nothing when the session is already stopping.
  void terminal_signal_received(int signum);
  // TUI thread: the branch-summary worker published a new operation state.
  //
  // Reads that state once and updates the summary modal.
  // Stops the session when the summary permits a requested exit.
  void branch_summary_changed();
  // TUI thread: a subagent changed.
  //
  // Refreshes the subagents modal dialog if it is open and requests a frame when what it shows changed.
  void subagents_changed();
  // TUI thread: a diagram finished rendering, or the transcript, the session or the Mermaid configuration changed.
  //
  // Services the Mermaid presentation, which requests a frame when what it shows changed.
  // Not called while a prompt is active: the event is held back until the prompt retired.
  void mermaid_changed();
  // TUI thread: a prompt request was queued, a stop was requested or a prompt completed (TuiFrontEnd::run_prompt_wakeup).
  //
  // Services the prompts of the active run (ActiveRun::service_prompt). Does nothing without an active run.
  void service_run_prompt();
  // TUI thread: the plugin transport changed, or the terminal was resized (TuiFrontEnd::run_plugin_ui_wakeup).
  //
  // Polls the plugin UI of the active run (ActiveRun::poll_plugin_ui). Does nothing without an active run.
  // Not called while a prompt is active: the event is held back until the prompt retired.
  void poll_run_plugin_ui();
  // TUI thread: the worker queued events (TuiFrontEnd::run_events_wakeup).
  //
  // Consumes at most ActiveRun::kMaxEvents of them; a batch that leaves events behind notifies the event again.
  // Does nothing without an active run. Not called while a prompt is active: the event is held back until the prompt retired.
  void consume_run_events();
  // TUI thread: the worker published its final result (TuiFrontEnd::run_result_wakeup).
  //
  // Settles the active run (ActiveRun::complete); stops the session when the run asked for that.
  // Does nothing without an active run.
  void complete_run();
  // TUI thread, once after the event loop terminated: retire work before invoking before_shutdown.
  //
  // The callback is borrowed only for this call. Returns ExitCode::interrupted after a signal,
  // ExitCode::terminal_io_failed or ExitCode::cleanup_incomplete after such a failure, otherwise ExitCode::success.
  [[nodiscard]] app::ExitCode shutdown(std::function<bool()> const& before_shutdown);

  // Owned Composer and presentation members retain user content and deliberately
  // opt out of printing; this aggregate must not traverse those values.
  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT

 private:
  // Resolve configured bindings on the TUI thread without repeating lookup policy.
  [[nodiscard]] bool is_action(TuiAction action, InputEvent const& event) const;
  // TUI thread: consume editor feedback at its dispatch stage before rendering.
  // Executes only the cross-owner request after Composer resolves key precedence.
  TuiInputOutcome handle_composer_input(ComposerInputPhase phase, runtime_input::RuntimeInput const& input);
  // TUI thread: translate summary completion/cancellation into session exit policy.
  //
  // Returns true when the summary permits a requested exit.
  bool stop_for_branch_summary(BranchSummaryOutcome outcome);
  // TUI thread: close the settings preview before opening the competing overview
  // so its snapshot reflects restored display settings.
  void toggle_startup_overview();
  // TUI thread: cross from editor/selector intent into submission policy.
  //
  // Returns whether the submission consumed the input.
  bool handle_submit(std::optional<std::string> forced_submission = std::nullopt);
  // TUI thread after a successful backend open: read committed identity, reset
  // dependent UI owners and publish optional feedback for the new session.
  void settle_opened_session(std::string status);
  // TUI thread after a backend action: reset UI state only if committed identity
  // changed. The coordinator owns the ordered cross-feature reset.
  bool synchronize_committed_session();
  // TUI thread: paint the frame that became due; the callback of the frame timer of renderer_.
  void paint_due_frame();
  // TUI thread: whether writing to or reading from the terminal failed.
  //
  // That is the case after a paint failure (latched by the renderer), an error reported on the terminal input fd,
  // or a failure to discard quarantined input. The cause is never reset.
  [[nodiscard]] bool terminal_io_failed() const;
  // TUI input stage: retire wheel cadence and refresh search geometry before
  // requesting the resize frame. Pass leaves ordinary input to later stages.
  TuiInputOutcome handle_resize_input(runtime_input::RuntimeInput const& input);
  // TUI input stage: filter burst wheel reports once before modal/view dispatch
  // so rejected reports cannot reach a second scroll owner.
  TuiInputOutcome handle_wheel_input(runtime_input::RuntimeInput const& input);
  // TUI input stage: honor output-modal capture or typing pass-through before
  // subagents-dialog/editor policy. Request a frame only for a published modal change.
  TuiInputOutcome handle_command_output_input(runtime_input::RuntimeInput const& input);
  // TUI input stage: an open subagents modal dialog owns the key and its feedback. Leave
  // backend subagent ownership unchanged while requesting any changed frame.
  TuiInputOutcome handle_subagents_dialog_input(runtime_input::RuntimeInput const& input);
  // TUI input stage: let the summary owner interpret its modal, then preserve
  // any eventual-exit or rendering-failure decision in the session outcome.
  TuiInputOutcome handle_branch_summary_input(runtime_input::RuntimeInput const& input);
  // TUI input stage: clear transient input feedback before offering the key to
  // transcript search; an absent result preserves dispatch to ordinary selectors.
  TuiInputOutcome handle_search_input(runtime_input::RuntimeInput const& input);
  // TUI input stage: ask the visible selector owner for a typed result, then
  // perform cross-owner navigation/submission/session transitions before painting.
  TuiInputOutcome handle_selector_input(runtime_input::RuntimeInput const& input);
  // TUI input stage: preserve copy/stash priority, then primary editor input,
  // before terminal handoffs such as external editor, suspend or image paste.
  TuiInputOutcome handle_primary_input(runtime_input::RuntimeInput const& input);
  // TUI input stage after editor clearing: resolve session/mode/exit bindings
  // before transcript navigation, delegating backend actions through the frontend.
  TuiInputOutcome handle_session_input(runtime_input::RuntimeInput const& input);
  // TUI input stage: transcript bindings precede composer cursor/history keys.
  // Navigation owns scrolling and pointer hit-testing; this stage requests paint.
  TuiInputOutcome handle_transcript_input(runtime_input::RuntimeInput const& input);
  // TUI input stage after navigation: let Composer decide Cancel/Submit/Space
  // precedence, then perform any returned cross-owner request.
  TuiInputOutcome handle_tail_input(runtime_input::RuntimeInput const& input);
  // TUI thread after an input mutation: publish current completion fields before
  // scheduling the next frame. This does not synchronously paint.
  TuiInputOutcome render_input();

  // Declaration order is dependency order for owned collaborators. Reverse
  // destruction keeps each borrowed owner alive until its borrowers have retired.
  // Borrowed narrow session actions; the application frontend outlives this
  // session and its joined worker. Backend validation stays in its implementation.
  TuiSessionActions& frontend_;
  // External initialized terminal, borrowed for TUI-thread input/output until destruction.
  terminal::Context& terminal_context_;
  // Token of the notification Event for the TuiEventClients of this session; created from notify_event in TuiFrontEnd::run.
  TuiWakeup notify_wakeup_;
  // TUI-owned display data; readers borrow const views and features update them through named operations.
  RuntimePresentationState presentation_state_;
  // TUI-thread output-modal policy shared by idle and active dispatch. Its current
  // view lives in presentation_state_, which outlives this owner.
  CommandOutput command_output_;
  // TUI-thread staging owner; submission takes attachments and session transitions clear them.
  PendingAttachments attachments_;
  // Session-local command-prompt grants, read by the prompt coordinator and cleared on session transition.
  TuiSessionGrantRegistry command_session_grants_;
  // Synchronized plugin request queue with TUI-only views; stop new requests before destroying the screen.
  RuntimePluginUiCoordinator plugin_ui_;
  // TUI-thread latch set by terminal_signal_received; makes shutdown() return ExitCode::interrupted.
  bool terminal_signal_received_ = false;
  // TUI-thread cleanup failure copied from completed or stopped runs; survives their reset.
  bool cleanup_failed_ = false;
  // The session's one TUI-thread editor; declared before every owner that borrows draft state.
  Composer draft_state_;
  // TUI-thread caches, viewport and frame scheduler; its timer handles retire before the registry.
  RuntimeRenderer renderer_;
  // TUI-thread transcript/sidebar navigation using the editor and renderer declared above.
  RuntimeNavigationController navigation_;
  // TUI-thread owner of visible selector kind/query/rows; feature policy objects borrow this host.
  SelectorHost selectors_;
  // TUI-thread generic selector policy; returns values for cross-owner actions rather than mutating their internals.
  SelectorInputController selector_input_;
  // TUI-thread staged settings/preview lifetime; close restores or commits before a competing modal opens.
  SettingsDialog settings_;
  // TUI-thread session-browser policy; the application still validates and opens selected sessions.
  SessionSelector session_selector_;
  // TUI-thread presentation of application-owned summary work, including cancel/exit settlement.
  BranchSummaryOperation branch_summary_;
  // TUI-thread stash editing and selector policy, sharing the one editor and attachment owner.
  RuntimePromptStashController prompt_stash_;

  // TUI-thread search view and saved scroll position; close search before opening a worker prompt.
  TranscriptSearchController transcript_search_;
  // Synchronized worker request queues and TUI-only active prompt; remove borrowed
  // callbacks and release its pending request before joining the worker.
  RuntimePromptCoordinator prompt_coordinator_;
  // TUI-thread diagram views and retry timers; copied worker callbacks retain only
  // shared readiness state and a weak wake handle, so they can outlive this owner.
  RuntimeMermaidPresentationController mermaid_presentation_;
  // TUI-thread frontend action policy and display-discovery timer; backend decisions remain in frontend callbacks.
  RuntimeActionController action_controller_;
  // TUI-thread subagents modal dialog; closing it never destroys the backend jobs.
  SubagentsDialog subagents_dialog_;
  // TUI-thread ordered reset across editor, viewport, search, subagents dialog, selectors, attachments and grants.
  SessionTransitionCoordinator session_transitions_;
  // TUI-thread submission lifetime; shutdown joins its worker before any borrowed feature is destroyed.
  ActiveRun active_run_controller_;
  // TUI-thread ordinary active keys; borrows ActiveRun without exposing its private
  // operation or queues. ActiveRun remains alive and joins its worker before teardown.
  ActiveRunInput active_run_input_;
  // TUI-thread entry from draft intent to local commands or ActiveRun; records history before launch.
  RuntimeSubmitController submit_controller_;
  // TUI-thread idle handlers in precedence order. Their targets above outlive this
  // dispatcher and stay at stable addresses for the session.
  TuiInputDispatcher input_dispatcher_;

 public:
  // Accessors.

  // Temporary access.
  ActiveRun const& active_run_controller() const { return active_run_controller_; }
  ActiveRun& active_run_controller() { return active_run_controller_; }
  ActiveRunInput& active_run_input() { return active_run_input_; }
  TuiInputDispatcher& input_dispatcher() { return input_dispatcher_; }
  RuntimePromptCoordinator& prompt_coordinator() { return prompt_coordinator_; }
};

} // namespace ava::tui

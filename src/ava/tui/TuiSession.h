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
#include "TuiInputDispatcher.h"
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
#include "SubagentsDialog.h"
#include "runtime_submit_internal.h"
#include "runtime_transcript_search_internal.h"
#include "runtime_views_internal.h"
#include "session_grants.h"
#include "ava/debug/print_members_on.h"
#include "ava/app/ExitCode.h"

namespace ava::tui {
class TuiSessionActions;

// TuiPaintFailure
//
// Thrown by the callback of the frame timer (TuiSession::paint_due_frame) when painting the frame that became due failed.
//
// TuiFrontEnd::run catches it around TuiTimeoutHandler::expire and calls TuiSession::frame_paint_failed there.
// The callback can not stop the session itself: that stops every timer, including the one whose callback is running,
// which would deadlock.
struct TuiPaintFailure {
  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT
};

// TuiFrontEnd::run owns this object for one interactive session on the TUI thread.
// The application-owned frontend and initialized terminal Context outlive it.
// Feature owners keep their own state; this object performs transitions between owners.
// Workers receive synchronized endpoints, never this object. Member order preserves
// borrows through shutdown and reverse destruction.
//
// TuiFrontEnd::run owns the event loop and drives this session through its public members,
// partly via the handlers TuiTerminalInputHandler and TuiNotificationHandler:
// it calls start() once, then for every wakeup terminal_input_ready(), service_terminal_input(), terminal_resized(),
// terminal_signal_received(), branch_summary_changed(), subagents_changed() and/or notified(), followed by flush(),
// until the application terminates the loop; and finally shutdown().
// Timers do not go through this object: TuiTimeoutHandler owns them and runs them just before flush().
// The one exception is the frame timer of the renderer, which paints through paint_due_frame() when a frame becomes due.
// For now flush() still services every mailbox itself; that part will move into the handlers.
// Terminal input is read only by service_terminal_input(), never by flush().
// Read docs/engineering/tui-architecture.md before adding a feature or timer.
class TuiSession final
{
 public:
  // TUI thread: construct once after terminal initialization. Members may register
  // timers on timeout_handler while being built, but only timeout_handler dispatches them.
  // Frontend, Context and timeout_handler outlive the session; status text is copied during initialization.
  // Producers wake the TUI thread through copies of notify_wakeup.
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
  // A paint failure stops the session immediately.
  // Requests a first service of the terminal input: input captured while the terminal was initialized
  // waits above the descriptor and would otherwise not be read until the user types again.
  void start();
  // TUI thread: the terminal input fd reported ready, with ready being the reported conditions, which may include a hangup or error.
  //
  // Records a hangup or error, so that the following input service only drains the final input, then services the input.
  void terminal_input_ready(utils::threading::EventLoop::ReadyEvents ready);
  // TUI thread: read and dispatch terminal input until none is left.
  //
  // This is the only place that reads terminal input. It stops early, after one batch or when an active run published
  // its final result; when input may remain it requests another service (request_terminal_input_service).
  // Does nothing when the session is stopping.
  void service_terminal_input();
  // TUI thread: the terminal was resized (SIGWINCH).
  //
  // Resizes the ncurses screen to the kernel's terminal size, which queues KEY_RESIZE,
  // and requests an input service, which decodes that and requests the resized frame.
  void terminal_resized();
  // TUI thread: the terminal signal signum (SIGINT or SIGTERM) arrived.
  //
  // Handles it directly (see handle_terminal_signal): depending on the state this cancels the active run or branch summary,
  // clears a non-empty draft, or stops the session. Does nothing when the session is already stopping.
  void terminal_signal_received(int signum);
  // TUI thread: a producer notified the wakeup token of this session.
  //
  // Does nothing for now: flush() checks every producer mailbox.
  void notified();
  // TUI thread: the branch-summary worker published a new operation state.
  //
  // Reads that state once and updates the summary modal; the following flush() paints it.
  // Stops the session when the summary reports a paint failure or permits a requested exit.
  void branch_summary_changed();
  // TUI thread: a subagent changed.
  //
  // Refreshes the subagents modal dialog if it is open and requests a frame when what it shows changed;
  // the following flush() paints it.
  void subagents_changed();
  // TUI thread, once after all events of one wakeup were dispatched: process the pending work.
  //
  // This handles terminal closure, consumes application updates and services presentations; it reads no terminal input.
  // It does not paint: changes request a frame, which the frame timer paints when it becomes due (paint_due_frame).
  // Work that is left behind notifies the session's own wakeup, so that the next wait returns immediately.
  void flush();
  // TUI thread, outside any timer callback: the frame timer failed to paint (it threw TuiPaintFailure).
  //
  // Stops the session; shutdown() then reports ExitCode::terminal_io_failed.
  void frame_paint_failed();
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
  // TUI thread: translate summary completion/cancellation into session exit policy
  // without losing a terminal failure reported by the feature.
  bool stop_for_branch_summary(BranchSummaryOutcome outcome);
  // TUI thread: close the settings preview before opening the competing overview
  // so its snapshot reflects restored display settings.
  bool toggle_startup_overview();
  // TUI thread: cross from editor/selector intent into submission policy. Retain
  // the returned run outcome before interpreting whether dispatch continues.
  RuntimeSubmitDisposition handle_submit(std::optional<std::string> forced_submission = std::nullopt);
  // TUI thread after a successful backend open: read committed identity, reset
  // dependent UI owners and publish optional feedback for the new session.
  void settle_opened_session(std::string status);
  // TUI thread after a backend action: reset UI state only if committed identity
  // changed. The coordinator owns the ordered cross-feature reset.
  bool synchronize_committed_session();
  // TUI thread: paint the frame that became due; the callback of the frame timer of renderer_.
  //
  // Throws TuiPaintFailure when painting failed.
  void paint_due_frame();
  // TUI thread, at the start of flush() and before servicing input after a hangup or error. Observe paint and terminal
  // failures; cancellation may release workers, so it must run outside timer callbacks.
  void service_control();
  // TUI thread after due timers: consume at most 256 events, then attempt final
  // settlement. Return whether another turn can process accepted application work.
  // A settled run requests an input service, because its final result held back input.
  [[nodiscard]] bool service_application_updates();
  // TUI thread after run updates: consume feature failure/outcome flags and diagram
  // readiness before decoding input. Never waits.
  // Host prompts hold diagram work.
  void service_presentations();
  // TUI thread, from service_terminal_input only: poll at most 32 input results, including discarded replies,
  // and dispatch them; closing input is drained only.
  //
  // Returns true when the batch limit was reached, so that input may remain.
  // Returns false when no input was left, when the session is stopping, or when the active run published its final
  // result: the input then waits until service_application_updates settled that run, which requests another service.
  [[nodiscard]] bool service_input_batch();
  // TUI thread: centralize stop and I/O-failure latches after a stage returns.
  // Pass/Handled leave the next input or loop phase available.
  void apply_input_outcome(TuiInputOutcome outcome);
  // TUI thread: make TuiFrontEnd::run call service_terminal_input in its next turn, without waiting for the
  // terminal descriptor to become readable (see TuiFrontEnd::terminal_input_wakeup).
  void request_terminal_input_service() const { terminal_input_wakeup_.notify(); }
  // TUI thread: stop all further work of this session and ask the application to shut down.
  //
  // The session then stays inert until TuiFrontEnd::run leaves its loop and calls shutdown().
  void request_stop();
  // TUI thread, from terminal_signal_received: apply the policy for the terminal signal signum, which must be SIGINT or SIGTERM.
  //
  // An already answerable question resolves automatically before the signal cancels the active prompt.
  // Never returns Pass: the signal is always handled.
  [[nodiscard]] TuiInputOutcome handle_terminal_signal(int signum);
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
  // Owner of the timers, borrowed for its registry and to stop it; it outlives this session and all feature timers.
  TuiTimeoutHandler& timeout_handler_;
  // Token copied for every producer; created from notify_event in TuiFrontEnd::run.
  TuiWakeup notify_wakeup_;
  // Token that makes TuiFrontEnd::run service the terminal input (see request_terminal_input_service).
  TuiWakeup terminal_input_wakeup_;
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
  // TUI-thread failure latch set by rendering, descriptor, notification or shutdown failure; retained until run returns.
  bool terminal_write_failed_ = false;
  // TUI-thread latch for a claimed signal that requests exit, preserving ExitCode::interrupted through cleanup.
  bool terminal_signal_received_ = false;
  // TUI-thread cleanup failure copied from completed or stopped runs; survives their reset.
  bool cleanup_failed_ = false;
  // TUI-thread terminal-closure latch; once set, only drain buffered input and retire work.
  bool terminal_closing_ = false;
  // TUI-thread latches for a hangup or an error reported on the terminal input fd; they never reset.
  bool terminal_hangup_ = false;
  bool terminal_error_ = false;
  // TUI-thread latch set by request_stop(); once set the session does no more work until shutdown().
  bool stopping_ = false;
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
};

} // namespace ava::tui

# TUI architecture

This guide describes the current ownership and control flow of the terminal UI
under `src/ava/tui/`. Use it when changing TUI internals. The
[application architecture](../development/architecture.md) explains the backend
that the TUI calls. The [C++ safety rules](../development/cpp-safety-rules.md)
still apply to every change.

## Start here

Read `TuiFrontEnd::run` in [TuiFrontEnd.cpp](../../src/ava/tui/TuiFrontEnd.cpp) for the
event loop, then [TuiSession.h](../../src/ava/tui/TuiSession.h) for ownership and
the Event handlers in [TuiSession.cpp](../../src/ava/tui/TuiSession.cpp) for the work done per wakeup.
Read [TuiTimer.h](../../src/ava/tui/TuiTimer.h) next for how to use a timer and for timer lifetimes.
These files coordinate work. Keep feature algorithms in the owners listed below.

For a submitted message, follow `RuntimeSubmitController::submit`,
`ActiveRun::start`, `ActiveRunInbox`, and `ActiveRun::complete`. For a key,
follow `runtime_input::read_curses_input`, the dispatch order in the session
constructor, and the first handler that consumes the key. Active submissions use
`ActiveRunInput` for ordinary keys.

## Glossary

Prefer the concrete object or operation in comments. These terms still appear in
some APIs and explain the boundaries between features:

| Term | Meaning here |
| --- | --- |
| Authority | The component or data that decides a particular operation. For example, backend validation decides whether a session can open; the renderer's supplied layout maps a mouse click to a transcript item. That layout may be prepared before the next paint. A display view alone does not grant backend access. |
| Receipt | A request ID returned in `TuiSubmitResult::ordinary_turn_request_ids` to confirm a real model turn. For a slash command, an event enters the conversation only when its nonempty request ID exactly matches one of those IDs. |
| Admission | Whether a named queue or input route currently accepts new work. Closing a queue, stopping key handling, and requesting worker cancellation are separate actions. |
| Claim | The TUI coordinator's hold on a pending prompt request. The worker stays blocked until an answer exists and the hold is released, after callbacks borrowing worker data are removed. |
| Projection | Data prepared for display. A const display view is borrowed on the TUI thread; it is not a synchronized snapshot for workers. |
| Publication | Storing data so its consumer can read it. A producer stores a queued event before notifying the loop. Updating display data does not mean a frame has been painted. |
| Settle | Apply a finished operation's result and run its completion cleanup. Comments should name those steps when their order matters. |
| Chrome | Decorations around the content, such as the scroll position and new-output count. Comments should name the particular decoration. |
| Final result | The submission worker's returned `TuiSubmitResult` or captured exception, carried by `ActiveRunResult`. The separate `ActiveRunOutcome` tells the session whether to continue or exit. “Terminal” elsewhere means the user's TTY. |

## Ownership and destruction

The application owns the concrete `TuiFrontEnd` and `terminal::Context`.
`TuiFrontEnd::run` initializes terminal presentation, sets the default disposition of
SIGTSTP and SIGHUP, performs the startup background-color probe, and constructs a
`TuiSession`. SIGINT, SIGTERM and SIGWINCH stay blocked in every thread, as
`core::Signals` reserved them: the TUI reads them through its event loop instead of
running a signal handler, so a signal always wakes the TUI thread, whichever thread is running.
(ncurses installs a SIGWINCH handler anyway, but since the signal is blocked everywhere it never runs.) The frontend and context outlive that session.

The frontend is part of `app::Interactive`, which `app::Application` owns from just
before the TUI thread starts until right after it was joined. During that period any
code can get the frontend with `core::Application::tui_frontend()`; code in
`ava::app` uses `app::Application::tui_frontend()`, which returns the derived
`app::TuiFrontEnd`. Code that runs while `Interactive` is constructed or destroyed
must use the references it was given instead.

When a function needs the frontend, decide how it gets it as follows:

- A class keeps a `frontend_` reference member only when at least five of its member
  functions would otherwise need it, counting both the functions that use it and the
  ones that would receive it as an argument.
- Any other function takes it as a parameter only when every caller already has it
  (fetched, as a parameter or as a member) and the function uses it itself or passes
  it on to two or more functions. A function that would only pass it on to one other
  function does not take it.
- Otherwise the function fetches it at the top:
  `TuiFrontEnd const& frontend = core::Application::tui_frontend();`
  (without `const` when it calls non-const members).

Five features borrow small interfaces implemented by the same frontend. Their
backend-action declarations remain protected on `TuiFrontEnd`; virtual calls
through the feature interface reach the existing application validation.

| Feature | Frontend interface |
| --- | --- |
| `TuiSession` | [TuiSessionActions](../../src/ava/tui/TuiSessionActions.h): mode, committed identity, diagram callbacks and bindings. |
| `SettingsDialog` | [SettingsDialogActions](../../src/ava/tui/SettingsDialogActions.h): Settings actions, trust, bindings and copied model labels. |
| `SessionSelector` | [SessionSelectorActions](../../src/ava/tui/SessionSelectorActions.h): session catalogs, archive and open actions. |
| `BranchSummaryOperation` | [BranchSummaryActions](../../src/ava/tui/BranchSummaryActions.h): summary snapshots, generation-checked commands and bindings. |
| `SelectorInputController` | [SelectorInputActions](../../src/ava/tui/SelectorInputActions.h): model and user-turn choices, plus bindings. |

These interfaces make feature dependencies explicit. A deliberate public-base
cast remains possible; the interfaces do not replace backend validation.
`TuiSession` accepts the full frontend only to construct its collaborators, then
retains its narrow interface. The presentation owner keeps its own frontend and
uses it for coordinated display updates. Apply a new binding map through
`RuntimePresentationState::apply_local_key_bindings` so dispatch and displayed
hints agree. The frontend replaces the map's value while preserving the object
address borrowed by existing features.

The session constructs its members in dependency order. A feature's borrowed
references point to earlier members. C++ destroys members in reverse order,
so timer handles, input callbacks and features disappear before the objects
they borrow. Do not reorder those declarations without checking every borrow.
Neither the session nor a registered callback target may move.

Composer edits establish a valid cursor before returning. `project()` only copies
editor fields into the screen. `RuntimeActionController::clear_draft_for_interrupt()`
publishes the full edit before its caller decides what to do next. Run display
updates use separate operations for a frame, live progress and a final summary.
An empty live update clears current activity and todos; an omitted final summary
preserves those facts. Neither updates the detached sidebar until its viewport
owner prepares a frame.

| Owner | Responsibility and owned state |
| --- | --- |
| `TuiFrontEnd` | Owns the TUI thread's `utils::threading::EventLoop`. `run()` is the only code that waits on it and dispatches its events; `terminate()` ends it. |
| `TuiWindowManager` | Member of `TuiFrontEnd`. Registry of the windows of the screen: focus, input routing and painting a frame. `RuntimeRenderer` schedules its frames. |
| `TuiSession` | Composition, the order of work per wakeup, control decisions and transitions between owners. |
| `TuiTimeoutHandler` | Member of `TuiFrontEnd`, found by timers through `TuiTimeoutHandler::instance()`. Keeps the running `TuiTimer`s sorted by expiration point, calls the callbacks of the expired ones and reports the next deadline. It does not own the timers, wait, own feature state or decode keys, and knows nothing about `TuiSession`. |
| `TuiTimer` | A one-shot timer that its feature owns. Any thread may start and stop it; its callback is called by the TUI thread. |
| `RuntimePresentationState` | The screen and sidebar projections. Readers get const views; features publish through named operations that preserve bounds and generations. |
| `Composer` | Draft, cursor, selection, editing history, completion choices and Escape state. |
| `RuntimeRenderer` | Frame scheduling, completion/layout caches and `TranscriptView`. It prepares layout around viewport changes. |
| `TuiSideRail` | Window (a `TuiWindow`) of the side rail: draws the separator and the live sidebar. `RuntimeRenderer` owns it, gives it a column of its own, and shows or hides it before every paint according to `TuiSideRail::should_display`. |
| `TranscriptView` | Live versus detached scrolling, selection, deferred updates and position indicator; and the sidebar copy that the todo dock, retry hint and `/sidebar` drawer show while detached (the side rail stays live). |
| `SelectorHost` | The one visible selector projection and its kind. Settings, session and generic selector owners decide its behavior. |
| `RuntimePromptCoordinator` | Permission/question queues, the single active claim, modal input callbacks and the `AutoResolvingQuestion` that answers a question once its worker triggers it. |
| `RuntimePluginUiCoordinator` | A private synchronized transport for plugin requests and the current submission's UI binding. |
| `ActiveRun` | One optional `Operation`: inbox, reducer, worker future, backend queue capabilities and completion flags. |
| `ActiveRunInput` | Ordered ordinary input policy while a run is active. It requests queue operations without borrowing mutable queue storage. |
| `SubagentsDialog` | The `/subagents` modal dialog: its job list and inspector. While open it is refreshed whenever the subagent coordinator wakes the frontend through its own event. |
| `BranchSummaryOperation` | TUI presentation of an application-owned summary operation; woken by its own event whenever the worker publishes a new state. |
| `RuntimeMermaidPresentationController` | Diagram readiness, retry timing and transcript projection; the application owns rendering workers. |
| `PendingAttachments` | Staged attachment references and their visible badges until submission takes or clears them. |

```mermaid
flowchart TD
  App[Application] --> Frontend[TuiFrontEnd]
  App --> Context[terminal::Context]
  Frontend --> Session[TuiSession]
  Frontend --> Timeout[TuiTimeoutHandler]
  Timeout --> Registry[TuiTimeoutHandler]
  Session -->|create timers, stop| Timeout
  Session --> State[RuntimePresentationState]
  Session --> Features[Editor and feature owners]
  Session --> Run[ActiveRun]
  Run --> Operation[Optional Operation]
  Operation --> Inbox[ActiveRunInbox]
  Operation --> Worker[Submission worker]
  Worker -->|publish values, then wake| Inbox
  Inbox -->|drain on TUI thread| State
```

The TUI never ends its own event loop. When it wants to exit (a quit key, a signal,
terminal closure or a failure) it stops its own work and calls
`core::Application::request_shutdown()`. The main thread waits for that request in
`app::Application::wait_for_shutdown`, then calls `TuiFrontEnd::terminate()`, which
returns once the TUI thread left its loop, and joins the TUI thread.
Normal exit then shuts down the active run, stops
Mermaid/plugin/prompt requests and invokes the frontend shutdown hook while
the terminal is still available. The session destructor also covers early
returns and exceptions. Active-run cleanup releases waiting prompts and plugin
requests before joining its worker. Joining before releasing those waits can
deadlock. If any release step throws, shutdown logs only the failed stage, records
the failure and terminates instead of joining a worker that may never return.
Failures after the join produce a nonzero session outcome. The frontend's outer
shutdown guard covers exits that never reach
the session's normal exit path. An exception on the TUI thread still requests
the shutdown and waits for the termination before it propagates, because
`terminate()` blocks until the TUI thread acknowledges it.

Selector input returns an owned `SelectorDispatchResult` variant. Each
alternative carries only its needed fields; a parent summary always carries the
view it will restore. `TuiSession::handle_selector_input` applies that result
after selector cleanup and before requesting paint. Session success and error
both reconcile the backend's committed identity before displaying feedback.

`RuntimePluginUiCoordinator` requires the timer registry of `TuiTimeoutHandler` in its
constructor; `RuntimeRenderer` uses `TuiTimer`s, which need a `TuiTimeoutHandler` to exist.
Tests also supply a real loop, whose pipe and registry outlive the feature.
`request_render()` requests a frame and `render()` an urgent one; the frame timer of
`FrameScheduler` calls `TuiSession::paint_due_frame`, which calls `paint_ready_frame()`,
and `paint_for_handoff()` supplies synchronous output when a prompt or terminal handoff requires it. Plugin expiry
comes from its timer; polling only consumes the resulting transport updates.

Pointer navigation returns owned editor feedback to `TuiSession`. A clicked
completion row consumes the pointer event even when that row cannot insert text;
the event does not start a transcript selection underneath the palette.

Tests inspect public screen publications and editing behavior. Tests that need
to prove a prompt was painted use a scoped observer of real drawing, without
servicing pending frames during observation. Keep that distinction when changing
tests for prompts or frame order.

## Debug output

Print TUI owners on the TUI thread. Generated printers show reference and raw
pointer members as addresses; they do not inspect the borrowed objects.
For its operation, `ActiveRun` prints only the lifecycle flags. Plugin transport stays
opaque, so logging does not read its synchronized request queue.

Use the explicit `NoLogString` annotation for owned strings that can contain
prompts, paths or other user text. The generator omits the whole annotated
member, including optional or container forms. A new alias that hides that
spelling needs its own generator support; ordinary `std::string` still prints.
The [debug privacy tests](../../tests/debug_pointer_security_tests.cpp) protect
this distinction. A debug marker alone does not sanitize content.

## One wakeup of the loop

`TuiFrontEnd::run` registers the terminal input descriptor, one signals event
(`EventLoop::watch_signals`: a `signalfd` on Linux) for SIGINT, SIGTERM and SIGWINCH,
one notification event and one event for timers started on other threads (see `TuiTimeoutHandler::attach`).
The constructor of `TuiFrontEnd` already registered a dedicated branch-summary event and a dedicated
subagents event, so that the application can give their wakeups to the summary worker and the
subagent coordinator before `run` starts. Then `run` repeats:

1. **Expired timers.** `TuiTimeoutHandler::expire` calls the callbacks of the timers that
   expired, earliest first. After the session called `TuiTimeoutHandler::stop` no timer is
   running anymore. Timer callbacks update their feature or request a frame. The frame timer paints:
   it runs while a frame is pending and expires when that frame is due (16 ms after the previous
   paint, or in the next turn for an urgent `render()`); its callback `TuiSession::paint_due_frame`
   calls `RuntimeRenderer::paint_ready_frame`. A callback may stop the session: `TuiTimeoutHandler::stop`
   stops the timer whose callback is running as that callback could itself, so it becomes idle when the
   callback returns. The renderer latches a failed paint (`RuntimeRenderer::render_failed`), after which
   it paints and schedules nothing anymore, and stops the session at once from within the frame timer callback.
   Running this before the wait
   also catches timers that expired while the previous events were handled. When nothing
   expired it only looks at the first running timer.
2. **Wait.** Sleep until terminal input is ready, a signal arrives, a producer notifies, or the
   first running timer expires.
   Terminal input is never left behind above the descriptor (in ncurses' own queue or in
   the startup replay queue) when the loop gets here:
   the last input service read until it found no input, or the terminal-input-pending Event was
   notified, which makes this wait return at once. `expire` returns that deadline and records it,
   so that a timer that another thread starts, to expire before it, wakes the TUI thread. A deadline in the past, of a timer that was started during this
   turn, makes the wait a poll.
   The only way out of the loop is the `terminated` status set by `terminate()`.
3. **Dispatch.** The Events of one wakeup are dispatched in the order in which they were registered, which is also
   their priority (listed at `TuiFrontEnd::event_loop_`). A modal object can hold back the software Events that follow
   a given one with `TuiEventBlockManager::block`, for as long as it keeps the returned token: `run()` asks
   `TuiEventBlockManager::queue_blocked` before dispatching each software Event, and a blocked Event that arrived is notified
   again once no token blocks it anymore. The terminal input fd, the signals and the timer-started Event are never held back.
   An active host prompt (`RuntimePromptCoordinator`) blocks every software Event after the run-prompt Event, except the
   run-result Event, from claim until retirement; that holds back the run's plugin UI and events and the Mermaid Event,
   so that they do not change the frame the user answers. A final result is still settled: that cancels the prompt.
   An active run is driven by four Events, in this priority order, each notified by the producer of its work
   (no handler polls):
   1. The run-prompt Event (`TuiFrontEnd::run_prompt_wakeup`) calls `TuiSession::service_run_prompt`, which services
      the active prompt and claims the next queued prompt request (`ActiveRun::service_prompt`). It is notified by
      `RuntimePromptCoordinator` when a worker queued a request, a request was cancelled or a prompt completed, and by
      the run's inbox on the first stop request. Once no prompt is active anymore it resumes the spinner.
   2. The run-plugin-UI Event (`TuiFrontEnd::run_plugin_ui_wakeup`) calls `TuiSession::poll_run_plugin_ui`
      (`ActiveRun::poll_plugin_ui`). It is notified by the plugin UI transport and by a resize that changed the size.
   3. The run-events Event (`TuiFrontEnd::run_events_wakeup`) calls `TuiSession::consume_run_events`, which reduces
      at most `ActiveRun::kMaxEvents` (256) queued run events. It is notified by the run's inbox for each queued event;
      a batch that leaves events behind notifies it again, so that input and other work get a turn in between.
   4. The run-result Event (`TuiFrontEnd::run_result_wakeup`) calls `TuiSession::complete_run`, which settles the run
      once its worker published the final result (`ActiveRun::complete`).

   Each of them does nothing without an active run, so a notification that outlived its run is harmless.
   The Mermaid Event (`TuiFrontEnd::mermaid_wakeup`) calls `TuiSession::mermaid_changed`, which services
   `RuntimeMermaidPresentationController`. It is notified by the rendering workers when a diagram finished, and by
   `RuntimePresentationState` when the transcript text, the session or the Mermaid configuration changed;
   nothing polls the Mermaid presentation. A service looks for fences only in the transcript items that changed since
   the previous one (`RuntimePresentationState::take_transcript_change`), and keeps the records of the other items.
   Pass input readiness, including hangup and error, to
   `TuiTerminalInputHandler::input_ready`, the terminal-input-pending Event to
   `TuiTerminalInputHandler::input_pending`, and the event-clients Event (`TuiFrontEnd::event_clients_wakeup`) to
   `TuiEventClientsRegistry::process_event_clients`, which processes the registered `TuiEventClient`s
   (such as the auto-resolving question); a client notifies it with `TuiEventClient::trigger`. Both terminal input handlers end in `TuiTerminalInputHandler::input_pending`,
   the only place that reads terminal input; it dispatches that input to the input stages that the
   session passes in (`ActiveRunInput` during a run, `TuiInputDispatcher` otherwise). It polls up to 32 input results
   (a discarded control reply consumed input and counts toward that budget) until none is left.
   A full batch notifies the terminal-input-pending Event (`TuiFrontEnd::terminal_input_wakeup`),
   so that timers, run work and signals get a turn before the next batch.
   That Event is also notified by everything that can leave input which does not make the
   descriptor readable: session start (input captured during terminal initialization),
   every geometry refresh that may queue `KEY_RESIZE`, a new host prompt (which quarantines
   input until a service finds none left), and the settlement of a run whose final result held back
   input. A hangup or error on the terminal input stops the session at once; input that is still
   buffered is not read.
   The signals event calls `TuiSession::terminal_resized` for SIGWINCH, which
   resizes the ncurses screen to the kernel's size and so queues `KEY_RESIZE` for an input service;
   for SIGINT or SIGTERM, which are treated the same (in raw mode Ctrl-C arrives as a key, so either
   signal comes from another process), it calls `TuiSession::terminal_signal_received`, which stops the
   session at once without waiting for an active run or branch summary: `TuiSession::shutdown` and the
   application's teardown cancel and join those, and the exit status becomes `ExitCode::interrupted`.
   No pending-signal bits (`core::Signals`) are involved. The branch-summary event calls `TuiSession::branch_summary_changed`,
   which reads the latest summary state once and updates its modal.
   The subagents event calls `TuiSession::subagents_changed`, which refreshes the subagents
   modal dialog if it is open and requests a frame when what it shows changed.
   The event of a timer started on another thread needs no handling:
   step 1 of the next turn takes the new deadline into account.

No Event handler paints. A timer that expires while the Events are handled, the frame timer included,
is called at the start of the next turn, after a wait that does not sleep.
Scheduled frames normally use a 16 ms interval from the previous completed paint;
urgent redraws are painted in the next turn and terminal handoffs paint synchronously.
Once the session stopped it does no more work; it waits for the termination.

One exception is deliberate. After a worker
publishes completion, `complete()` joins it and freezes further publication,
then drains the finite final backlog in chunks of at most 256 events and settles
in that same call. A large final backlog can therefore lengthen that turn.

A signal that arrives while the TUI thread is busy waits in its signalfd until the next wait,
which then returns at once; a long turn delays it, but it is never lost. Signals do not
interrupt the TUI thread, so the waiter never sees `EINTR` for them.
Escape decoding has a separate default of 100 ms in `config.h`; ncurses uses
`ESCDELAY` when configured. Neither mechanism promises a 50 ms Escape response.
Native reads have their own timeout: Escape continuation uses 100 ms and paste
continuation uses one second. Those are per-read timeout settings, not a bound
for decoding an entire input sequence or for completing the startup probe.
ncurses' own Escape handling can add delay to a continuation read.

## Threads and publication

The TUI thread owns ncurses, input decoding, presentation, editing, layouts,
selectors and feature timer callbacks. Const screen views are ordinary borrowed
references, not snapshots that a worker may read concurrently. Named publication
operations do not make presentation state thread safe.

The submission worker calls the frontend with request-local context. It may
publish runtime events, request a permission or answer, or call a plugin UI
endpoint. Other backend threads can retain those endpoints too. They transfer
owning values through synchronized inboxes or pending requests. They never touch
ncurses or mutate the screen. Application-owned Mermaid workers publish render
completions; branch-summary work also remains application-owned (`app::BranchSummary`,
part of `app::Interactive`). The branch-summary worker refreshes the session catalog
itself after appending a summary and only then
notifies its dedicated event, so the TUI thread never performs that refresh.

A producer publishes its payload **before** calling `TuiWakeup::notify`.
Notifications carry no payload and may coalesce. For now all producers except the
branch summary, the subagents and Mermaid share one notification event, so the TUI re-examines every mailbox after
each wakeup rather than treat a notification count as an event count. The branch summary
can coalesce safely because it publishes a state, not a sequence of events: the latest
snapshot replaces the previous ones, and its worker cannot advance past a point that
needs the TUI (confirmation, or the next start) before the TUI has read it.
`ActiveRunInbox` protects its queue, captured request context and final result
with one mutex. Its `RuntimeEventQueue` member is only FIFO storage and has no
independent lock. FIFO means first in, first out: draining preserves publication
order within the queue.

`TuiWakeup` holds a weak pointer to the OS wait resources. Locking it briefly
keeps those resources alive during notification, possibly after `TuiFrontEnd`
has released its own share. The last producer pin may destroy them. This does
not join a producer or protect any other object it uses. Owners must still stop
and join workers before destroying their dependencies. A copied Mermaid callback
can likewise run after it is unregistered; it retains shared readiness state and
a weak wake handle, not a pointer to the presentation controller.

Mermaid producers retain a shared copy of the registered callback while holding
the queue mutex, then invoke it after releasing that mutex. The application
bridge also releases its mutex before any operation that can notify or join.
A callback can therefore query or drain results. Callbacks may overlap and must
protect their own mutable state. They must not destroy the coordinator or join
its worker from a worker callback. Result drainage reserves space for the bounded
batch before taking it; allocation failure requests a retry without losing results.

## Queue and buffer limits

These are local implementation limits, not a bound on all TUI memory. The
refactor keeps the baseline capacities. In particular, bounded work per turn
does not imply bounded queue storage.

| Owner or buffer | Current bound |
| --- | --- |
| `ActiveRunInbox` event FIFO | No local item or byte cap, as in the baseline. Live turns drain at most 256 events; that is a fairness limit. The final result occupies one separate slot. |
| Permission and question request queues | No local queue cap, as in the baseline. Each producer blocks on its request, but upstream concurrency is not a local capacity guarantee. |
| Plugin UI ordinary records | 63 queued records. A detached batch can hold another 63 while producers refill; this is not a global 64-record limit. There is one interactive modal reservation, an 8-KiB validated text budget per request, at most 32 widget lines, and four displayed widgets. |
| Mermaid coordinator | 32 undrained request identities across queued, active, and completed work. Source is at most 64 KiB; accepted output is at most 256 KiB per result. Cache limits are 128 sources and 4 MiB of accepted output. A detached drain batch is additional temporary storage. |
| Mermaid TUI presentation | 128 retained records and 4 MiB of accepted output; at most 32 pending backend requests. Candidate scanning can temporarily examine the full transcript, so retained-record limits are not peak-allocation limits. |
| Startup input replay | 64 decoded events. A paste has at most 1 MiB of text, stored in both the full event and its key-event view. The internal enqueue helper has no independent byte cap; production decoding supplies the size limit. |
| Paste and escape decoding | 1 MiB of retained paste text and 16 KiB per escape sequence. A truncated paste tail retains only a flag and a closing-marker position, and is discarded through normal polling. |
| Native input and keyboard negotiation | A raw read is at most 4096 bytes. Startup keyboard negotiation has two 50-ms collection phases but no total byte cap, unchanged from the baseline. Everything that it read besides the replies is decoded into the startup replay queue before any other input is read; the 64-event capacity of that queue does not apply to it. ncurses and the kernel own their own buffers. |
| One input turn | At most 32 decoded or discarded results. Escape/paste continuation can perform multiple native reads within one result. |

The limits live in [input decoding](../../src/ava/tui/runtime_input.cpp),
[plugin UI transport](../../src/ava/tui/runtime_plugin_ui_internal.cpp), and
the [Mermaid coordinator](../../src/ava/app/mermaid_render_coordinator.h).
Adding hard limits to the event or prompt queues would need an explicit overflow
policy; silently dropping tool results or permission requests is not acceptable.

## Submission, prompt and plugin flows

`RuntimeSubmitController` validates the draft and completion choice, performs
recognized local commands, records submitted history and starts `ActiveRun`.
The operation creates its inbox and backend queue capabilities, opens prompt and
plugin admission, and launches the worker. `ActiveRunEvents` reduces received
values on the TUI thread. For slash commands, an event may enter the conversation only when its request
ID matches a backend-returned `ordinary_turn_request_ids` entry. Other command
output stays outside that transcript.

The worker publishes exactly one final result after its backend callback
scopes have ended. Taking that result does not permit a second publication:
the inbox retains a consumed state. Completion retires worker-borrowing prompt
callbacks, joins the worker, authorizes receipts, applies any committed session
transition and finishes backend queues. Queue finishing can publish final
receipts, so inbox admission closes afterward. Old-session events are discarded
only after that closure. Final draining and settlement then retire the operation.

A permission or question request owns its prompt and a prebuilt interruption
result in `PendingRequest`. The worker waits for a result and for release of any
UI claim. The coordinator moves one queued request into its sole active claim,
prepares or automatically resolves it, and routes input while it is visible.
The UI must retire callbacks that borrow the prompt before releasing the claim.
Permission Escape is special: publish run stop first, then cancel the active
claim. A failed deferred paint completes the active prompt with an I/O error
before generic shutdown can answer it as interrupted.

Question prompts may contain a callable that checks for an automatic answer.
Copying or destroying that callable can run arbitrary code. The coordinator
therefore constructs question requests outside its queue mutex, then checks
again whether shutdown has closed the queue before inserting them. Cancellation
interrupts all queued waiters before releasing request ownership outside the
lock. Queue removal itself remains locked. Once closed, the queue refuses new UI claims, including calls made
from a retiring callback. Audit endpoints follow the same rule: retain shared
ownership under the audit mutex, then copy, invoke and destroy the callable
without the mutex. Each audit event uses a fresh callable copy.

Opening a host prompt and delivering its answer are synchronous rendering
handoffs. Queuing a frame is not proof that a choice was displayed successfully.
After opening, the coordinator discards input until the session decoder reports
empty, then flushes native and replay input. This prevents buffered keys from
answering a prompt they preceded. The flush also covers decoding errors, which
ncurses reports like empty input. Failure cancels the request with an I/O error.

Pasted text cannot invoke permission or question shortcuts. Only explicit text
fields accept it. A paste that reaches its one-MiB limit or times out still owns
later bytes: polling discards that tail until its closing marker arrives. Each
discarded character counts toward the usual 32-item input budget. A prompt flush
does not reset incomplete-paste tracking; only an actual terminal-session boundary
does. Permission resolution checks cancellation again after painting, before
releasing its worker. An already available automatic question answer retains its
existing precedence over ordinary cancellation.

Plugin endpoints hold weak references to private synchronized transport state.
Requests retain their submission binding and deadline. The TUI polls and
publishes them only when host modal policy permits. A host permission/question
keeps a plugin request queued until the prompt retires. Timeout, cancellation
and submission completion release waiting callers without requiring an allocated
"clear" record. Backend authority remains with the application; a displayed
plugin dialog does not grant access to mutable session or permission state.

## Adding a key, selector or timer

### Add a configurable key binding

1. Add the action and its binding storage in
   [keybindings.h](../../src/ava/tui/keybindings.h). In
   [keybindings.cpp](../../src/ava/tui/keybindings.cpp), update `kActions`,
   `keys_for_action`, `config_action_id`, `default_key_bindings`, `action_for_key`,
   `action_name`, `action_label` and `action_description` as needed. These keep
   configuration, defaults and help text consistent.
2. Implement the behavior in the feature that owns the state. Editing belongs in
   [Composer](../../src/ava/tui/Composer.h). For an ordinary editing action, add it
   to the ordered table in `Composer::handle_edit_actions` in
   [Composer.cpp](../../src/ava/tui/Composer.cpp) and implement its reset behavior
   in `Composer::apply_edit`. For another editor interaction, use the appropriate
   private phase method called by `Composer::handle_key`. Return a typed request
   for work owned elsewhere, such as submission or transcript copying.
3. Place the handler at its intended precedence in `TuiSession::input_dispatcher_`
   in the [session constructor](../../src/ava/tui/TuiSession.cpp). If the binding
   is available during submission, also place it in `ActiveRunInput::dispatcher_`
   in [ActiveRunInput.cpp](../../src/ava/tui/ActiveRunInput.cpp). Both dispatchers
   call Composer's phase policy; do not add a second editor action table in active
   input. Active cancellation, queue submission and local commands stay in
   `ActiveRunInput`. Earlier handlers win when configured keys overlap. Host
   modals capture keys first; Submit must remain ahead of ordinary Space insertion.
4. Extend [keybinding tests](../../tests/tui_keybinding_tests.cpp) for parsing and
   defaults, and [composer dispatch tests](../../tests/tui_composer_dispatch_tests.cpp)
   for editing and collisions. Add idle/active differences to the
   [shared policy tests](../../tests/tui_composer_policy_tests.cpp).
    Check both idle and active-run handling where the binding is supported.

### Add a selector or modal

1. Give a selector its kind in `ActiveSelectList` in
   [runtime_state_internal.h](../../src/ava/tui/runtime_state_internal.h).
   Put its state and behavior in a feature owner, rather than adding state to
   the session. For a non-selector modal, follow the corresponding prompt or
   plugin owner instead of adding an unused selector kind.
2. Use `SelectorHost::open`, `replace` and `close` to manage the visible
   `SelectListView`. The host publishes it through `RuntimePresentationState`.
   Specify which existing modal wins and whether typing passes through. Restore
   previews before another feature opens a competing view.
3. Add the selector branch in
   [SelectorHost::dispatch](../../src/ava/tui/SelectorHost.cpp). Return a typed
   result when another feature must act, and handle it in
   `TuiSession::handle_selector_input`. For an earlier capturing modal, add its
   handler to the session and active-run dispatcher lists where it is supported.
   A selector is not automatically available during submission.
4. Test opening, cancellation, preview restoration and overlapping input in
   [feature-owner tests](../../tests/tui_feature_owner_tests.cpp) or the relevant
   [composer rendering case](../../tests/tui_composer_rendering_tests.cpp).
   A blocking worker request also needs cancellation and shutdown tests proving
   that borrowed callbacks are removed before its worker is released. Keep all
   backend validation in the existing frontend/application operation.

### Add a timer

1. Let the feature own a `TuiTimer`, constructed with its callback or default constructed.
   A timer can not be copied or moved, so the feature needs a stable address. Declare the timer
   after the state that its callback uses. Any thread may construct a timer; nothing is
   registered until it is started.
2. Call `start(interval)` to have the callback called once, by the TUI thread, after that
   interval. While the timer is running only `stop` and `has_expired` may be called on it.
   Starting it on another thread wakes the TUI thread when the timer expires before the
   deadline that it sleeps until. There is no repeating timer: a callback that wants to be
   called again restarts its timer with `start(interval)`.
3. In the callback, mark work due or request a frame, then return.
   For work that calls the frontend or other features, give it its own software Event
   (registered in `TuiFrontEnd` at the priority that it needs) with a `TuiSession` handler,
   like `TuiSession::mermaid_changed`, and notify that from the callback; or hand it to the
   appropriate existing owner. See
   [BranchSummaryOperation](../../src/ava/tui/BranchSummaryOperation.cpp).
4. Call `stop` before what the callback uses is destroyed. It returns true when it prevented
   the callback. When it returns false the callback was called or is being called: call
   `wait_for_possible_expire_to_finish` before destroying anything that it uses, unless you
   are on the TUI thread. The destructor of the timer does both, but by then the rest of
   the feature may already be half destroyed. Never destroy a timer from its own callback.
5. Add feature tests for the work it triggers; the spinner test in
   [timeout handler tests](../../tests/tui_timeout_handler_tests.cpp) drives a timer through
   `TuiTimeoutHandler::expire`.

The comment above `class TuiTimer` in [TuiTimer.h](../../src/ava/tui/TuiTimer.h) lists everything
that is and is not allowed, per thread and inside the callback.
`TuiTimeoutHandler::expire` takes the expired timers out of the running timers one at a time and
calls each callback without holding a lock, so a callback can start, stop and destroy other timers.
Do not decode input, paint, handle signals, call `TuiTimeoutHandler::expire` or wait
inside a callback.

## Validation and limits

Use the development build and a UTF-8 locale. Focused tests such as
`ava_tests.tui_timeout_handler`, `ava_tests.tui_pending_requests`,
`ava_tests.plugin_ui`, `ava_tests.tui_composer` and the isolated
`ava_tests.tui_composer_rendering.*` cases cover different parts of the mechanism.
The isolated `ava_tests.tui_session.*` cases drive the real session with native
buffered input, worker queues and test-only call-through linker wrappers. They
check turn order, budgets, closure, signals and scoped I/O failures. The tmux
scenarios check whole terminal interactions. A scheduler unit test alone
does not prove the ordering of the Event handlers, and compiling does not prove
cancellation or lifetime behavior.

Record the build and behavioral checks run for each change. When changing an
invariant, update its local comments and the test that exercises the observable
behavior. Keep this guide synchronized when ownership or loop order
changes; developers should not need the historical refactor plan to understand
the implementation.

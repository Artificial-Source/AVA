// Coordinates TUI-thread layout, immutable view access, frame scheduling, and terminal painting.
#pragma once

#include "ava/debug/print_members_on.h"
#include "ava/tui/Composer.h"
#include "ava/tui/TranscriptScrollbar.h"
#include "ava/tui/TranscriptView.h"
#include "ava/tui/TuiSideRail.h"
#include "ava/tui/TuiTimer.h"
#include "ava/tui/TuiWindow.h"
#include "ava/tui/composer_internal.h"

#include <chrono>
#include <cstddef>
#include <functional>
#include <limits>
#include <optional>
#include <utility>

namespace ava::tui {

class RuntimePresentationState;

class TuiFrontEnd;

namespace terminal {
class Context;
}

// TUI thread: read application terminal dimensions, falling back to 80x24 before usable geometry is available.
[[nodiscard]] std::pair<std::size_t, std::size_t> terminal_size();

// TUI-thread wheel burst identity; reversing direction must take effect without waiting for throttling.
enum class WheelDirection
{
  // Older-history direction used to recognize repeated upward wheel reports.
  Up,
  // Live-tail direction; an immediate reversal resets the accepted burst timestamp.
  Down,
};

// Shared transcript mouse-wheel step for idle and active-run paths. Selectors,
// prompts, the sidebar drawer, and selection edge-autoscroll keep one-row steps.
inline constexpr std::size_t kTranscriptWheelScrollRows = 3;

// WheelBurstGovernor
//
// Limits repeated same-direction mouse-wheel input, so that one flick of a wheel or touchpad (a burst of reports)
// does not move a selection or scroll position many steps at once.
//
// It is purely event driven: every accepted wheel event remembers its direction and a deadline of
// kAcceptedEventInterval from the time it was received. The next wheel event is compared against that deadline;
// no timer is involved. Used by the TUI thread only.
class WheelBurstGovernor final
{
 public:
  // TUI-thread monotonic time keeps scheduling independent of wall-clock changes.
  using Clock = std::chrono::steady_clock;
  // Minimum TUI-thread spacing between accepted same-direction reports; dropped reports do not extend it.
  static constexpr auto kAcceptedEventInterval = std::chrono::milliseconds(40);

  // Decide whether a wheel report in direction, received at now, should be processed.
  //
  // Returns false when direction equals that of the last accepted report and now is before its deadline;
  // a dropped report does not extend that deadline.
  // Otherwise returns true and makes this report the new baseline: its direction, with deadline now + kAcceptedEventInterval.
  // A reversal is therefore always accepted at once.
  [[nodiscard]] bool accept(WheelDirection direction, Clock::time_point now = Clock::now());
  // TUI thread: throttle wheel key input at time now as accept() does.
  //
  // Returns true when key should be processed: always for non-wheel keys.
  // Other keys do not affect the deadline of the last accepted wheel report.
  [[nodiscard]] bool accept_input(terminal::Key key, Clock::time_point now = Clock::now());
  // TUI thread: discard the deadline when the wheel gets a different target (another prompt or session),
  // so the next wheel report is accepted.
  void reset();

  AVA_DEBUG_PRINT_MEMBERS_ON

 private:
  // Until this time, reports in last_accepted_direction_ are dropped; reset removes it.
  std::optional<Clock::time_point> ignore_same_direction_until_ = std::nullopt;
  // Direction of the last accepted report, paired with ignore_same_direction_until_; an opposite report is accepted immediately.
  std::optional<WheelDirection> last_accepted_direction_ = std::nullopt;
};

// Renderer-owned TUI-thread object that coalesces invalidations and latches paint failure.
// While a frame is pending its frame_timer_ runs; when the frame becomes due, the timer calls frame_due,
// which paints it (see RuntimeRenderer::paint_ready_frame).
class FrameScheduler final
{
 public:
  // TUI-thread monotonic time keeps scheduling independent of wall-clock changes.
  using Clock = std::chrono::steady_clock;
  // A 16 ms cadence measured from the last completed paint bounds ordinary repaint frequency.
  static constexpr auto kFrameInterval = std::chrono::milliseconds(16);

  // Construct a scheduler without a pending frame that calls frame_due, on the TUI thread, when a pending frame becomes due.
  //
  // frame_due is called from a TuiTimer callback (inside TuiTimeoutHandler::expire): see TuiTimer for what it may do.
  explicit FrameScheduler(std::function<void()> frame_due);

  // TUI thread: request a frame at now; failure rejects new work.
  //
  // The first request after a paint sets the deadline, kFrameInterval after that paint completed, and starts frame_timer_;
  // later requests keep that deadline. Requests are cheap: any number of them before the frame cost one frame.
  void request(Clock::time_point now);
  // TUI thread: indicate queued invalidation, independent of whether its deadline has arrived.
  [[nodiscard]] bool pending() const { return pending_; }
  // TUI thread: return the time point at which the pending frame becomes due.
  //
  // Only meaningful while pending(); it does not change until the frame is taken or discarded.
  [[nodiscard]] Clock::time_point deadline() const noexcept { return deadline_; }
  // TUI thread paint stage: consume the pending frame only when due (as take_pending), otherwise return false.
  // The caller records the eventual paint result.
  [[nodiscard]] bool take_due(Clock::time_point now);
  // TUI thread urgent handoff: consume the pending frame regardless of cadence and stop frame_timer_.
  // Returns false if no frame was pending.
  [[nodiscard]] bool take_pending();
  // TUI thread: let the pending frame become due right away, so that frame_due is called in the next turn
  // of the event loop instead of at the deadline. Does nothing when no frame is pending.
  void expedite();
  // TUI thread: record cadence origin and latch terminal failure before further requests or timer
  // synchronization.
  void paint_completed(Clock::time_point completed_at, bool succeeded);
  // TUI thread before synchronous handoff: remove stale invalidation without clearing the failure latch.
  void discard_pending();
  // TUI thread: report a latched paint failure so session shutdown can stop further terminal writes.
  [[nodiscard]] bool failed() const;

  AVA_DEBUG_PRINT_MEMBERS_ON

 private:
  // TUI thread: start frame_timer_, which must be idle, to expire after interval.
  void start_frame_timer(Clock::duration interval);
  // TUI thread: stop frame_timer_ if it was started and did not expire yet.
  void stop_frame_timer();
  // Callback of frame_timer_, called by the TUI thread: the pending frame became due.
  void frame_timer_expired();

  // TUI-thread coalesced invalidation; set by a request until take/discard consumes it.
  bool pending_ = false;
  // TUI-thread eligibility time, set by the first request while nothing is pending; only meaningful while pending().
  Clock::time_point deadline_{};
  // TUI-thread cadence origin set after each actual paint; unset until the first attempt.
  std::optional<Clock::time_point> last_paint_completed_ = std::nullopt;
  // TUI-thread terminal-write failure latch; no operation resets it or resumes painting.
  bool failed_ = false;
  // Called by frame_timer_expired when the pending frame became due; set by the constructor.
  std::function<void()> const frame_due_;
  // True from starting frame_timer_ until it expires or is stopped.
  // frame_timer_expired clears it first, so that taking the frame from within that callback (frame_due_ paints it)
  // does not stop the timer from inside its own callback: that would also stop a restart by a request made while painting.
  bool frame_timer_started_ = false;
  // One-shot timer that runs while a frame is pending: started by request when a frame becomes pending (or by expedite),
  // stopped by take_pending and discard_pending. Declared last, so that it is destroyed (and stopped) before the members
  // that its callback uses.
  TuiTimer frame_timer_;
};

// TUI thread: callers choose the existing live-tail transition they intend.
enum class LiveTailReason
{
  Requested, // Defer clearing the detached count/sidebar until the next paint.
  LocalCommand, // Clear the count/sidebar now but retain pending layout work.
  Navigation, // Explicit navigation also discards pending detached work.
};

// TUI-thread policy after transcript mutation: preserve painted rows for incoming output, but prepare new
// layout immediately for a user expansion/collapse.
enum class TranscriptUpdateMode
{
  // Keep the painted detached layout until navigation or a synchronization point.
  Deferred,
  // Prepare the changed layout immediately to preserve the reader's anchor after expansion/collapse.
  Immediate
};

// Session-owned TUI-thread coordinator for layout caches, TranscriptView, and painting. Feature
// owners mutate viewport only through its named operations and read const views. The session serializes all
// access; there is no UI mutex. Borrowed projection, Composer, Context, and TuiTimeoutHandler outlive it;
// member timers retire before callback targets are destroyed.
class RuntimeRenderer final
{
 public:
  // How long the scrollbar of the transcript stays visible after the transcript was last scrolled.
  static constexpr auto kScrollbarVisibleDuration = std::chrono::milliseconds(1000);

  // TUI thread: borrow presentation, Composer and optional Context. A supplied Context applies cursor settings.
  //
  // frame_due is called, on the TUI thread from a timer callback, when a requested frame becomes due;
  // it should call paint_ready_frame.
  // paint_failed, when not empty, is called on the TUI thread when a paint fails, so that the owner can stop the session at once.
  // It is called from paint_for_handoff, or from paint_ready_frame, inside the frame_due timer callback.
  //
  // Until it is destroyed, the renderer schedules the frames of TuiFrontEnd::window_manager() of the application's frontend,
  // which must outlive it. Only one renderer may exist at a time.
  RuntimeRenderer(std::function<void()> frame_due, RuntimePresentationState& presentation, Composer& draft_state, terminal::Context* terminal_context = nullptr,
                  std::function<void()> paint_failed = {});
  // TUI thread: stop scheduling the frames of the window manager.
  ~RuntimeRenderer();
  // Not copyable or movable: timer callbacks hold this address, and one owner manages caches and frames.
  RuntimeRenderer(RuntimeRenderer const&) = delete;
  RuntimeRenderer& operator=(RuntimeRenderer const&) = delete;
  RuntimeRenderer(RuntimeRenderer&&) = delete;
  RuntimeRenderer& operator=(RuntimeRenderer&&) = delete;

  // TUI thread: request an urgent full paint that thaws detached layout, in the next turn of the event loop
  // instead of at the frame deadline. Use paint_for_handoff only when synchronous output is required.
  //
  // Does nothing after a paint failure (see render_failed).
  void render();
  // TUI thread: coalesce invalidation without painting.
  //
  // Does nothing after a paint failure (see render_failed).
  void request_render();
  // TUI thread, from the frame_due callback: paint the pending frame if it is due, or urgent (render).
  //
  // A failed paint is latched (see render_failed) and calls paint_failed; does nothing once that happened.
  void paint_ready_frame();
  // Paint synchronously when a prompt or terminal handoff needs completed output; never call from a timer.
  //
  // Returns false when painting failed, now or before (see render_failed), so that the caller can refrain
  // from the handoff that needs the user to have seen this frame. A paint that fails now calls paint_failed.
  [[nodiscard]] bool paint_for_handoff();
  // TUI thread: whether a paint failed. This latch is never reset: the session stops when it is set
  // (through paint_failed), and shutdown reports a terminal I/O failure.
  [[nodiscard]] bool render_failed() const;
  // TUI thread before navigation: update the output count that reserves rows, rebuild as needed, then restore viewport and
  // selection from the same deferred anchor.
  void synchronize_detached_transcript_layout();

  // TUI thread: prepare selection layout before synchronous selection/header callbacks;
  // callbacks must keep renderer and view alive.
  [[nodiscard]] TranscriptSelectionMouseResult handle_transcript_selection_mouse(InputEvent const& event, std::function<bool(std::size_t)> const& toggle_tool,
                                                                                 std::function<bool(std::size_t)> const& toggle_thinking);
  // Report that the transcript was scrolled, or that a navigation action tried to.
  //
  // Moves the scrollbar and shows it until kScrollbarVisibleDuration after the last call.
  // Must be called by the TUI thread: see scrollbar_shown_.
  void transcript_scrolled();
  // TUI thread: copy from the retained layout cache. Copy does not
  // rebuild it, but earlier layout preparation may have changed it since the last paint.
  [[nodiscard]] bool copy_transcript_selection();
  // TUI thread: clear the range and pending item-index adjustments.
  void clear_transcript_selection();
  // Ends Selecting/HeaderArmed and draft mouse-select without discarding a committed
  // transcript range. Used on Shift cancel, suspend/editor handoff, and mouse rearm.
  void cancel_pointer_interaction();
  // TUI thread before replacement session data: clear viewport/selection, hide the scrollbar, invalidate old
  // layout/frame caches, and reset wheel history.
  void reset_for_session_transition();

  // TUI thread: synchronize deferred updates and prepare the scroll limit before scrolling; positive rows
  // move toward older history.
  void scroll_transcript(std::ptrdiff_t rows);
  // TUI thread: clamp explicit offset against prepared layout and discard deferred viewport updates.
  void navigate_transcript(std::size_t offset);
  // TUI thread: choose when to clear the detached count/sidebar and saved anchor, without painting.
  void show_live_tail(LiveTailReason reason);
  // TUI thread after transcript/search mutation: consume the matching begin token using immediate anchor
  // restoration or deferred output preservation.
  void complete_transcript_update(TranscriptUpdate const& update, std::ptrdiff_t shift, std::size_t event_count,
                                  TranscriptUpdateMode mode = TranscriptUpdateMode::Deferred);
  // TUI thread after fallback cap eviction, with no deferred viewport: queue live selection index
  // adjustments for its next layout preparation.
  void note_transcript_eviction(std::ptrdiff_t shift);
  // TUI thread: borrow read-only viewport facts until this renderer dies; mutate through named renderer
  // transitions.
  [[nodiscard]] TranscriptView const& transcript() const noexcept;
  // TUI thread: share wheel throttling across idle/active handlers.
  [[nodiscard]] bool accept_wheel_input(terminal::Key key, WheelBurstGovernor::Clock::time_point now = WheelBurstGovernor::Clock::now());
  // TUI thread: refresh geometry caches from published screen dimensions and return the maximum scroll;
  // invalidates prior layout borrows.
  [[nodiscard]] std::size_t prepare_transcript_layout();
  // TUI thread before transcript mutation: prepare layout and copy the content-relative viewport anchor.
  [[nodiscard]] detail::TranscriptViewportAnchor capture_transcript_viewport();
  // TUI thread before mutation: capture the first detached anchor and freeze sidebar; pair with completion
  // after search/transcript publication.
  [[nodiscard]] TranscriptUpdate begin_transcript_update();
  // TUI thread: borrow current layout without refreshing it; do not retain this reference across the next
  // preparation or paint, which may change its validity and rows.
  [[nodiscard]] detail::TranscriptLayoutCache const& prepared_transcript_layout() const noexcept;
  // TUI thread: borrow renderer-owned completion matches until the next refresh/paint mutates it.
  [[nodiscard]] detail::CompletionMatchCache const& completion_cache() const noexcept;
  // TUI thread: rebuild from published Composer/catalog facts; returned model pointer expires on cache refresh
  // or renderer destruction.
  [[nodiscard]] detail::CompletionMatchModel const* refresh_completion_cache();
  // TUI thread: refresh completion matches before clamping an owner's selected index.
  [[nodiscard]] std::size_t clamp_completion(std::size_t selected);
  // TUI thread: refresh matches and return an owned rejection explanation for the selected completion.
  [[nodiscard]] std::optional<std::string> selected_completion_disabled_reason(std::size_t selected);
  // TUI thread: refresh matches and copy insertion data so Composer need not retain cache references.
  [[nodiscard]] FileReferenceSelectionText selected_completion_text(std::size_t selected);
  // TUI thread: hit-test the published file-reference palette using cached completion matches; absent means no
  // matching row.
  [[nodiscard]] std::optional<std::size_t> file_reference_completion_at(std::size_t row, std::size_t column);
  // TUI thread: hit-test the published path palette; callers apply the choice to current Composer state
  // separately.
  [[nodiscard]] std::optional<std::size_t> path_completion_at(std::size_t row, std::size_t column);
  // TUI thread: derive drawer bounds from published projection/frontend rendering facts without mutating
  // viewport ownership.
  [[nodiscard]] std::size_t sidebar_drawer_max_scroll() const;

  // Renderer-owned caches and borrowed presentation contain arbitrary message
  // bodies; generated member printing must not expose them.
  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT

 private:
  //FIXME: ScreenWindow is a temporary stand-in for all of the screen that has no window of its own yet. The plan is to take the regions of
  // the screen out of it one at a time, each becoming its own TuiWindowBase in a column of TuiFrontEnd::window_manager_. The side rail
  // was the first (TuiSideRail). The rest follows bottom-up (first ComposerArea with the status line in its bottom margin, then
  // the docks and prompts, then the transcript; the overlays as Overlay windows),
  // with ScreenWindow as the top-most window of that column that gets the remaining rows, while draw_screen_cells stops
  // drawing the regions that were taken out. The request_render() calls for a region that was taken out become
  // mark_content_dirty() or mark_needs_stage() on its window; request_render() and ScreenWindow shrink until they are gone.
  // frame_scheduler_ and the paint failure handling do not belong in RuntimeRenderer: windows like ComposerArea have nothing
  // to do with the transcript layout caches of the renderer. Move them to TuiFrontEnd too, next to its window_manager_, once
  // most of the screen was taken out of ScreenWindow.
  //
  // ScreenWindow
  //
  // Everything on the screen except the side rail, as one window of TuiFrontEnd::window_manager_, while the regions of the screen are not
  // windows of their own yet.
  // render() draws the rows of the full frame that changed into its writable area (see draw_frame_cells); write_direct_output()
  // writes its OSC sequences and terminal graphics after the doupdate, and commits the frame to screen_row_cache_.
  class ScreenWindow final : public TuiWindow
  {
   public:
    // Register an enabled screen window with `manager`, as large as the terminal, drawing the frames of `renderer`.
    //
    // The terminal must have been initialized: this creates an ncurses window.
    ScreenWindow(TuiWindowManager& manager, RuntimeRenderer& renderer);

    // The drawn frame contains message bodies.
    AVA_DEBUG_PRINT_MEMBERS_OPT_OUT

   private:
    // Draw the changed rows of the next frame into the writable area.
    void render() override;
    // Replace the ncurses window by one that covers `outer_rectangle` (see TuiWindow::resize_to); all rows must be drawn again.
    void resize_to(terminal::Rectangle outer_rectangle) override;
    // The screen window can be drawn in a single row.
    uint32_t minimum_height() const override { return 1; }
    // The screen window takes all rows of its column.
    uint32_t preferred_height() const override { return std::numeric_limits<uint32_t>::max(); }
    // True iff the last frame has a visible input cursor.
    bool shows_cursor() const override { return cursor_visible_; }
    // Write the direct output of the last rendered frame, if not written yet.
    bool write_direct_output() override;

    RuntimeRenderer& renderer_;                         // The renderer whose frames this window draws.
    std::optional<detail::DrawnScreen> drawn_;          // The last rendered frame, until its direct output was written.
    bool cursor_visible_{false};                        // True iff the last rendered frame has a visible input cursor.
  };

  // TUI thread, from ScreenWindow::render: update geometry, sidebar, and output count; choose live or frozen layout
  // (see freeze_transcript_layout_); prepare selection highlights; then draw the changed rows of the full frame into `window`.
  [[nodiscard]] detail::DrawnScreen draw_frame_cells(terminal::BasicWindow& window);
  // TUI thread: enable or disable the side rail (see TuiSideRail::should_display), and give the columns of TuiFrontEnd::window_manager_
  // their part of the terminal. Only requests a frame when something changed.
  void lay_out_columns();
  // TUI thread: paint a frame through TuiFrontEnd::window_manager_ with the given transcript freezing, and record the result.
  // A failed paint calls stop_after_paint_failure. Returns true iff the paint succeeded.
  bool paint_frame(bool freeze_transcript_layout);
  // TUI thread: refresh only live layout; deferred detached selection must remain bound to rows actually drawn.
  [[nodiscard]] bool prepare_transcript_selection_authority();
  // Callback of scrollbar_timer_, hence called by the TUI thread: hide the scrollbar,
  // kScrollbarVisibleDuration after the transcript was last scrolled.
  void scrollbar_timed_out();
  // Callback of autoscroll_timer_, hence called by the TUI thread: use validated selection geometry to advance one
  // edge-scroll step and invalidate a frame without painting.
  void autoscroll_due();
  // TUI thread, right after a paint failed and was latched: stop what would otherwise keep a closing session busy
  // (edge autoscroll), then call paint_failed_ so that the owner stops the session.
  void stop_after_paint_failure();

  // Borrowed session projection, outliving this renderer; only TUI-thread feature publications alter it.
  RuntimePresentationState& presentation_;
  // Borrowed editor, outliving this renderer; paint projects/clamps its current TUI-thread state.
  Composer& draft_state_;
  // Optional borrowed terminal context for cursor settings; when supplied it outlives the renderer and is
  // touched only on the TUI thread.
  terminal::Context* terminal_context_ = nullptr;
  // Called on the TUI thread when a paint failed; may be empty.
  std::function<void()> const paint_failed_;
  // Exclusive TUI-thread viewport/selection owner; timers declared later retire before its destruction.
  TranscriptView transcript_;
  // TUI-thread derived matches reused for completion hit-testing and layout; refresh invalidates exposed
  // borrows.
  detail::CompletionMatchCache completion_cache_;
  // TUI-thread layout rows retained across detached paints; selection reads the same cache rather than
  // independently rendering.
  detail::TranscriptLayoutCache transcript_layout_cache_;
  // TUI-thread last-painted rows used to minimize terminal output; session reset invalidates them.
  detail::ScreenRowCache screen_row_cache_;
  // TUI-thread wheel history shared by all navigation paths, cleared on session reset.
  WheelBurstGovernor wheel_governor_;
  // TUI-thread pending frame and deadline; its timer calls the frame_due callback when the pending frame becomes due.
  FrameScheduler frame_scheduler_;
  // TUI-thread urgent full-frame request set by render(); the next paint synchronizes detached layout.
  // Ordinary scheduled paints preserve compatible frozen rows.
  bool pending_thaw_ = false;
  // Whether the frame that is being painted keeps a compatible frozen transcript layout; set by paint_frame.
  bool freeze_transcript_layout_ = false;
  // The column of TuiFrontEnd::window_manager_ with screen_window_; gets the part of the terminal that is not used by side_rail_column_.
  std::size_t const main_column_;
  // The column of TuiFrontEnd::window_manager_ with side_rail_: the right-most TuiSideRail::width columns of the terminal.
  // Its area is not updated while the side rail is disabled.
  std::size_t const side_rail_column_;
  // The window that draws everything but the side rail; registered with TuiFrontEnd::window_manager_, which requests its frames from frame_scheduler_.
  ScreenWindow screen_window_;
  // The side rail, enabled and disabled by lay_out_columns.
  TuiSideRail side_rail_;
  // The scrollbar of the transcript; publishes into presentation_ and requests frames through screen_window_.
  TranscriptScrollbar scrollbar_;
  // Whether `show` (true) or `hide` (false) was called last on scrollbar_. While true, scrollbar_timer_ is running.
  //
  // scrollbar_shown_, scrollbar_ and scrollbar_timer_ are single-threaded: only the TUI thread uses them, which is
  // also the thread that calls the callback of scrollbar_timer_. That is what makes the code that uses them correct:
  // - The owner side can never run while scrollbar_timed_out is running, so reading scrollbar_shown_, calling
  //   `show` or `hide`, and then updating scrollbar_shown_ can not interleave with the callback.
  // - Outside the callback, scrollbar_timer_.force_idle() always stops the timer in time; on another thread the
  //   TUI thread could already have committed to calling scrollbar_timed_out, which would then call `hide` a
  //   second time after reset_for_session_transition hid the scrollbar.
  // transcript_scrolled, scrollbar_timed_out and reset_for_session_transition assert that they run on the TUI thread.
  bool scrollbar_shown_ = false;
  // One-shot timer that calls scrollbar_timed_out; only used by the TUI thread (see scrollbar_shown_).
  // Declared after scrollbar_ and scrollbar_shown_, so that it is destroyed before them: its destructor stops it
  // before what its callback uses is destroyed.
  TuiTimer scrollbar_timer_;
  // Periodic timer that calls autoscroll_due while a selecting drag is held at a viewport edge.
  // Lent to transcript_: only its selection state starts and stops it, on the TUI thread (see
  // RuntimeTranscriptSelectionState::edge_autoscroll_running_).
  // Declared last, so that it is destroyed first: its destructor stops it before transcript_, the layout cache,
  // frame_scheduler_ and the scrollbar members, which its callback uses, are destroyed.
  TuiTimer autoscroll_timer_;
};

} // namespace ava::tui

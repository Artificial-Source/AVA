// Prepares feature display data and transcript layout before the session's single paint stage.
#include "sys.h"
#include "TuiFrontEnd.h"
#include "TuiRunningTimers.h"
#include "TuiTimeoutHandler.h"
#include "runtime_state_internal.h"
#include "ava/tui/command_output.h"
#include "ava/tui/mermaid_projection.h"
#include "ava/tui/runtime_render_internal.h"
#include "ava/tui/terminal.h"
#include "ava/tui/terminal/Context.h"
#include "ava/core/Application.h"

#include <algorithm>
#include <chrono>
#include <string>
#include <utility>
#include "debug.h"

namespace ava::tui {
std::pair<std::size_t, std::size_t> terminal_size()
{
  auto const& terminal_context = ava::core::Application::instance().terminal_context();
  auto const height = terminal_context.rows();
  auto const width = terminal_context.cols();
  if (width > 0 && height > 0)
    return {width, height};
  return {80, 24};
}

bool WheelBurstGovernor::accept(WheelDirection direction, Clock::time_point now)
{
  if (ignore_same_direction_until_ && last_accepted_direction_ == direction && now < *ignore_same_direction_until_)
    return false;
  ignore_same_direction_until_ = now + kAcceptedEventInterval;
  last_accepted_direction_ = direction;
  return true;
}

void WheelBurstGovernor::reset()
{
  ignore_same_direction_until_.reset();
  last_accepted_direction_.reset();
}

bool WheelBurstGovernor::accept_input(terminal::Key key, Clock::time_point now)
{
  using Key = terminal::Key;
  if (key == Key::MouseWheelUp)
    return accept(WheelDirection::Up, now);
  if (key == Key::MouseWheelDown)
    return accept(WheelDirection::Down, now);
  return true;
}

FrameScheduler::FrameScheduler(std::function<void()> frame_due) : frame_due_(std::move(frame_due)), frame_timer_([this]() { frame_timer_expired(); })
{
}

void FrameScheduler::start_frame_timer(Clock::duration interval)
{
  frame_timer_started_ = true;
  frame_timer_.start(interval);
}

void FrameScheduler::stop_frame_timer()
{
  // Nothing to do when the timer was not started, or when it expired: then its callback cleared frame_timer_started_.
  if (!std::exchange(frame_timer_started_, false))
    return;
  frame_timer_.force_idle();
}

void FrameScheduler::frame_timer_expired()
{
  // The one-shot timer is not running anymore (see frame_timer_started_).
  frame_timer_started_ = false;
  frame_due_();
}

void FrameScheduler::request(Clock::time_point now)
{
  if (failed_)
    return;
  if (!pending())
  {
    // A frame becomes pending: let frame_due_ be called when it becomes due. Later requests keep this deadline.
    deadline_ = last_paint_completed_.value_or(now) + kFrameInterval;
    start_frame_timer(deadline_ > now ? deadline_ - now : Clock::duration::zero());
  }
  pending_ = true;
}

bool FrameScheduler::take_due(Clock::time_point now)
{
  if (!pending() || now < deadline_)
    return false;
  return take_pending();
}

bool FrameScheduler::take_pending()
{
  // No frame is pending anymore, so frame_due_ does not need to be called for it.
  stop_frame_timer();
  return std::exchange(pending_, false);
}

void FrameScheduler::expedite()
{
  if (!pending())
    return;
  stop_frame_timer();
  start_frame_timer(Clock::duration::zero());
}

void FrameScheduler::paint_completed(Clock::time_point completed_at, bool succeeded)
{
  last_paint_completed_ = completed_at;
  if (!succeeded)
    failed_ = true;
}

void FrameScheduler::discard_pending()
{
  stop_frame_timer();
  pending_ = false;
}

bool FrameScheduler::failed() const
{
  return failed_;
}

RuntimeRenderer::RuntimeRenderer(std::function<void()> frame_due, RuntimePresentationState& presentation, Composer& composer,
                                 terminal::Context* terminal_context, std::function<void()> paint_failed)
    : presentation_(presentation),
      draft_state_(composer),
      terminal_context_(terminal_context),
      paint_failed_(std::move(paint_failed)),
      // Only the address of autoscroll_timer_ is stored here; it is constructed before anything can start it.
      transcript_(presentation, composer, autoscroll_timer_),
      frame_scheduler_(std::move(frame_due)),
      main_column_(core::Application::tui_frontend().window_manager().add_column()),
      side_rail_column_(core::Application::tui_frontend().window_manager().add_column()),
      screen_window_(core::Application::tui_frontend().window_manager(), *this),
      side_rail_(core::Application::tui_frontend().window_manager(), presentation),
      scrollbar_(presentation, screen_window_),
      scrollbar_timer_([this]() { scrollbar_timed_out(); }),
      autoscroll_timer_([this]() { autoscroll_due(); })
{
  TuiWindowManager& window_manager = core::Application::tui_frontend().window_manager();
  window_manager.push_to_column(main_column_, screen_window_);
  window_manager.push_to_column(side_rail_column_, side_rail_);
  lay_out_columns();
  window_manager.set_default_focus(screen_window_);
  // Enabling, laying out and focusing the screen window must not request a frame; nothing is painted until something else
  // requests one. Therefore only start scheduling frames now.
  window_manager.set_request_frame([this]() { frame_scheduler_.request(FrameScheduler::Clock::now()); });
}

// The window manager outlives frame_scheduler_: it must not request frames from it anymore.
RuntimeRenderer::~RuntimeRenderer()
{
  core::Application::tui_frontend().window_manager().set_request_frame(nullptr);
}

// The background is set by the first render (draw_screen_cells), when the theme is known.
RuntimeRenderer::ScreenWindow::ScreenWindow(TuiWindowManager& manager, RuntimeRenderer& renderer)
    : TuiWindow(manager, TuiWindowPlacement::Tiled, std::nullopt,
                {core::Application::instance().terminal_context().rows(), core::Application::instance().terminal_context().cols()}, {0, 0},
                terminal::Rendition{terminal::ColorPair{}}),
      renderer_(renderer)
{
  enable();
}

void RuntimeRenderer::ScreenWindow::render()
{
  drawn_ = renderer_.draw_frame_cells(*this);
  cursor_visible_ = drawn_->cursor_visible;
}

void RuntimeRenderer::ScreenWindow::resize_to(terminal::Rectangle outer_rectangle)
{
  TuiWindow::resize_to(outer_rectangle);
  // The new window is empty: the rows of the last frame are no longer on it.
  renderer_.screen_row_cache_.valid = false;
}

bool RuntimeRenderer::ScreenWindow::write_direct_output()
{
  if (!drawn_)
    return true;
  bool const succeeded = detail::write_screen_direct_output(std::move(*drawn_), renderer_.screen_row_cache_);
  drawn_.reset();
  return succeeded;
}

void RuntimeRenderer::scrollbar_timed_out()
{
  // Paranoia check: TuiTimeoutHandler::expire calls this callback, and only the TUI thread calls `expire`.
  // The single-threaded use of scrollbar_shown_ depends on that (see its declaration).
  ASSERT(TuiFrontEnd::is_tui_thread());
  scrollbar_.hide();
  scrollbar_shown_ = false;
}

void RuntimeRenderer::autoscroll_due()
{
  // Paranoia check: TuiTimeoutHandler::expire calls this callback, and only the TUI thread calls `expire`.
  // The selection state relies on that to start and stop autoscroll_timer_ (see its edge_autoscroll_running_).
  ASSERT(TuiFrontEnd::is_tui_thread());
  // Preparing the authority clears the selection, which stops autoscroll_timer_, when the layout became unusable.
  auto const authority_ready = prepare_transcript_selection_authority();
  auto const before = transcript_.scroll_offset();
  if (transcript_.service_autoscroll(transcript_layout_cache_, authority_ready))
    request_render();
  if (transcript_.scroll_offset() != before)
    transcript_scrolled();
}

void RuntimeRenderer::stop_after_paint_failure()
{
  // Ending the pointer interaction ends a held edge drag, which stops autoscroll_timer_.
  transcript_.cancel_pointer_interaction();
  if (paint_failed_)
    paint_failed_();
}

TranscriptView const& RuntimeRenderer::transcript() const noexcept
{
  return transcript_;
}

void RuntimeRenderer::scroll_transcript(std::ptrdiff_t rows)
{
  synchronize_detached_transcript_layout();
  auto const maximum = prepare_transcript_layout();
  if (rows >= 0)
    transcript_.scroll_up(static_cast<std::size_t>(rows), maximum);
  else
    transcript_.scroll_down(static_cast<std::size_t>(-(rows + 1)) + 1, maximum);
  request_render();
  transcript_scrolled();
}

void RuntimeRenderer::navigate_transcript(std::size_t offset)
{
  transcript_.navigate_to_offset(offset, prepare_transcript_layout());
}

void RuntimeRenderer::show_live_tail(LiveTailReason reason)
{
  switch (reason)
  {
    case LiveTailReason::Requested:
      transcript_.request_live_tail();
      break;
    case LiveTailReason::LocalCommand:
      transcript_.reset_for_local_command();
      break;
    case LiveTailReason::Navigation:
      transcript_.return_to_live_tail();
      break;
  }
}

void RuntimeRenderer::complete_transcript_update(TranscriptUpdate const& update, std::ptrdiff_t shift, std::size_t event_count, TranscriptUpdateMode mode)
{
  if (mode == TranscriptUpdateMode::Immediate)
  {
    if (update.detached())
    {
      auto const maximum = prepare_transcript_layout();
      transcript_.restore_layout_anchor(update.anchor(), transcript_layout_cache_, maximum, shift);
    }
  }
  else
    transcript_.complete_transcript_update(update, shift, event_count);
}

void RuntimeRenderer::note_transcript_eviction(std::ptrdiff_t shift)
{
  transcript_.note_live_selection_item_shift(shift);
}

bool RuntimeRenderer::accept_wheel_input(terminal::Key key, WheelBurstGovernor::Clock::time_point now)
{
  return wheel_governor_.accept_input(key, now);
}

std::size_t RuntimeRenderer::prepare_transcript_layout()
{
  return detail::composer_max_transcript_scroll_offset_cached(presentation_.screen(), presentation_.screen().width, presentation_.screen().height,
                                                              completion_cache_, presentation_.screen().file_references_generation, transcript_layout_cache_,
                                                              presentation_.screen().transcript_generation);
}

detail::TranscriptViewportAnchor RuntimeRenderer::capture_transcript_viewport()
{
  auto const maximum = prepare_transcript_layout();
  return detail::capture_transcript_viewport_anchor(transcript_layout_cache_.layout, maximum, transcript_.scroll_offset());
}

TranscriptUpdate RuntimeRenderer::begin_transcript_update()
{
  auto const detached = transcript_.scroll_offset() > 0;
  auto anchor = detail::TranscriptViewportAnchor{};
  if (detached && !transcript_.has_deferred_update())
    anchor = capture_transcript_viewport();
  if (detached)
    transcript_.freeze_sidebar();
  return TranscriptUpdate(detached, anchor);
}

detail::TranscriptLayoutCache const& RuntimeRenderer::prepared_transcript_layout() const noexcept
{
  return transcript_layout_cache_;
}

detail::CompletionMatchCache const& RuntimeRenderer::completion_cache() const noexcept
{
  return completion_cache_;
}

detail::CompletionMatchModel const* RuntimeRenderer::refresh_completion_cache()
{
  detail::refresh_completion_match_cache(completion_cache_, presentation_.screen(), presentation_.screen().file_references_generation);
  return completion_cache_.model ? &*completion_cache_.model : nullptr;
}

std::size_t RuntimeRenderer::clamp_completion(std::size_t selected)
{
  static_cast<void>(refresh_completion_cache());
  return detail::clamp_completion_selection(completion_cache_, selected);
}

std::optional<std::string> RuntimeRenderer::selected_completion_disabled_reason(std::size_t selected)
{
  static_cast<void>(refresh_completion_cache());
  return detail::completion_selection_disabled_reason(completion_cache_, presentation_.screen().file_references, selected);
}

FileReferenceSelectionText RuntimeRenderer::selected_completion_text(std::size_t selected)
{
  static_cast<void>(refresh_completion_cache());
  return detail::completion_selection_text(completion_cache_, presentation_.screen(), selected);
}

std::optional<std::size_t> RuntimeRenderer::file_reference_completion_at(std::size_t row, std::size_t column)
{
  return detail::file_reference_palette_selection_for_screen_position_cached(presentation_.screen(), row, column, completion_cache_,
                                                                             presentation_.screen().file_references_generation);
}

std::optional<std::size_t> RuntimeRenderer::path_completion_at(std::size_t row, std::size_t column)
{
  return detail::path_completion_palette_selection_for_screen_position_cached(presentation_.screen(), row, column, completion_cache_,
                                                                              presentation_.screen().file_references_generation);
}
std::size_t RuntimeRenderer::sidebar_drawer_max_scroll() const
{
  return sidebar_drawer_max_scroll_offset(presentation_.screen());
}

void RuntimeRenderer::synchronize_detached_transcript_layout()
{
  // Update the output count before computing maximum scroll so its reserved row matches the next paint.
  // This is the navigation boundary at which deferred output can change layout.
  transcript_.publish_chrome();
  if (!transcript_.has_deferred_update())
    return;
  auto const maximum = transcript_.scroll_offset() > 0 ? prepare_transcript_layout() : 0;
  transcript_.synchronize_deferred(transcript_layout_cache_, maximum);
}

bool RuntimeRenderer::prepare_transcript_selection_authority()
{
  // A deferred detached viewport stays bound to the cache actually drawn.
  if (!transcript_.has_deferred_update())
  {
    auto const height = std::max<std::size_t>(detail::kMinHeight, presentation_.screen().height);
    auto const width = composer_canvas_layout(presentation_.screen()).content_width;
    auto const compact = detail::composer_layout_policy(presentation_.screen(), height).compact_transcript_spacing;
    detail::refresh_transcript_layout_cache(transcript_layout_cache_, presentation_.screen().transcript, presentation_.screen().transcript_generation, width,
                                            presentation_.screen().tool_presentation, presentation_.screen().thinking_visible, compact,
                                            detail::active_mermaid_projection(presentation_.screen()));
  }
  return transcript_.prepare_selection_authority(transcript_layout_cache_);
}

TranscriptSelectionMouseResult RuntimeRenderer::handle_transcript_selection_mouse(InputEvent const& event, std::function<bool(std::size_t)> const& toggle_tool,
                                                                                  std::function<bool(std::size_t)> const& toggle_thinking)
{
  if (event.key != terminal::Key::MousePointerCancel && !prepare_transcript_selection_authority())
    return TranscriptSelectionMouseResult::Ignored;
  auto const before = transcript_.scroll_offset();
  auto const result = transcript_.handle_mouse(event, transcript_layout_cache_, toggle_tool, toggle_thinking);
  if (transcript_.scroll_offset() != before)
  {
    request_render();
    transcript_scrolled();
  }
  return result;
}

void RuntimeRenderer::transcript_scrolled()
{
  // Only call transcript_scrolled from the TUI thread, the thread that also calls scrollbar_timed_out.
  // The single-threaded use of scrollbar_shown_ depends on that (see its declaration).
  ASSERT(TuiFrontEnd::is_tui_thread());
  scrollbar_.update();
  if (scrollbar_shown_)
  {
    // The scrollbar is shown, so scrollbar_timer_ is running: stop it before restarting it below.
    // Because only the TUI thread uses it, and this is not its callback, the timer is never inside its callback here:
    // force_idle neither waits nor misses a call to scrollbar_timed_out.
    scrollbar_timer_.force_idle();
  }
  else
  {
    scrollbar_.show();
    scrollbar_shown_ = true;
  }
  scrollbar_timer_.start(kScrollbarVisibleDuration);
}

bool RuntimeRenderer::copy_transcript_selection()
{
  auto const copied = transcript_.copy_selection(transcript_layout_cache_);
  return copied;
}

void RuntimeRenderer::clear_transcript_selection()
{
  transcript_.clear_selection();
}

void RuntimeRenderer::cancel_pointer_interaction()
{
  transcript_.cancel_pointer_interaction();
}

void RuntimeRenderer::reset_for_session_transition()
{
  transcript_.reset_for_session_transition();
  // Only call reset_for_session_transition from the TUI thread, the thread that also calls scrollbar_timed_out.
  // The single-threaded use of scrollbar_shown_ depends on that (see its declaration).
  ASSERT(TuiFrontEnd::is_tui_thread());
  if (scrollbar_shown_)
  {
    // On the TUI thread this stops the timer before it can call scrollbar_timed_out.
    scrollbar_timer_.force_idle();
    scrollbar_.hide();
    scrollbar_shown_ = false;
  }
  transcript_layout_cache_ = {};
  screen_row_cache_.valid = false;
  wheel_governor_.reset();
}

void RuntimeRenderer::render()
{
  if (frame_scheduler_.failed())
    return;
  request_render();
  pending_thaw_ = true;
  // Paint in the next turn of the event loop, without waiting for the frame deadline.
  frame_scheduler_.expedite();
}

bool RuntimeRenderer::paint_for_handoff()
{
  if (frame_scheduler_.failed())
    return false;
  // Before discarding the pending frame: these request one.
  lay_out_columns();
  request_render();
  // This paint replaces the pending frame, if any.
  frame_scheduler_.discard_pending();
  pending_thaw_ = false;
  return paint_frame(false);
}

// Called before every paint, so that the columns follow the size of the terminal, the open elements and the actionable data
// whatever caused the paint.
void RuntimeRenderer::lay_out_columns()
{
  TuiWindowManager& window_manager = core::Application::tui_frontend().window_manager();
  auto const [terminal_width, terminal_height] = terminal_size();
  uint32_t const height = static_cast<uint32_t>(terminal_height);
  uint32_t main_width = static_cast<uint32_t>(terminal_width);
  if (TuiSideRail::should_display(window_manager))
  {
    main_width -= TuiSideRail::width;
    window_manager.set_column_area(side_rail_column_, {{0, main_width}, {height, TuiSideRail::width}});
    side_rail_.enable();
  }
  else
    side_rail_.disable();
  window_manager.set_column_area(main_column_, {{0, 0}, {height, main_width}});
}

bool RuntimeRenderer::paint_frame(bool freeze_transcript_layout)
{
  freeze_transcript_layout_ = freeze_transcript_layout;
  auto const succeeded = core::Application::tui_frontend().window_manager().paint_frame();
  frame_scheduler_.paint_completed(std::chrono::steady_clock::now(), succeeded);
  if (!succeeded)
    stop_after_paint_failure();
  return succeeded;
}

detail::DrawnScreen RuntimeRenderer::draw_frame_cells(terminal::BasicWindow& window)
{
  bool const freeze_transcript_layout = freeze_transcript_layout_;
  auto const& snapshot = presentation_.screen();
  {
    // Update editor, scroll, and output-count data before computing geometry. The new-output badge must
    // reserve its row even when the preceding stream update was not painted.
    presentation_.publish_composer(draft_state_);
    transcript_.begin_frame();
    auto const [width, height] = terminal_size();
    presentation_.publish_dimensions(width, height);
    // Paranoia check: lay_out_columns and the geometry of the snapshot must agree on whether there is a side rail, or the frame
    // does not fit its window. If not, then something was opened, closed or changed without recording that with
    // TuiWindowManager::set_open or set_actionable.
    ASSERT(composer_canvas_layout(snapshot).side_rail_visible == side_rail_.is_enabled());
    auto const compact_spacing = detail::composer_layout_policy(snapshot, height).compact_transcript_spacing;
    auto const presentation_settings_compatible = transcript_layout_cache_.valid && transcript_layout_cache_.tool_presentation == snapshot.tool_presentation &&
                                                  transcript_layout_cache_.thinking_visible == snapshot.thinking_visible &&
                                                  transcript_layout_cache_.compact_spacing == compact_spacing;
    auto const frozen_cache_compatible = presentation_settings_compatible && transcript_layout_cache_.width == composer_canvas_layout(snapshot).content_width;
    auto const freeze_modal_transcript_layout =
        (snapshot.command_output.has_value() || (snapshot.select_list.has_value() && snapshot.select_list->freeze_underlying_transcript_layout) ||
         snapshot.subagent_inspector.has_value()) &&
        presentation_settings_compatible;
    // Detached freeze keeps a width-compatible cache across scheduled paints. Modal freeze keeps the
    // pre-modal underlying layout even when the active selector canvas width differs, and freezes the
    // draw itself whether or not a deferred detached viewport is pending.
    auto const freeze_detached_viewport =
        freeze_modal_transcript_layout || (freeze_transcript_layout && transcript_.has_deferred_update() && frozen_cache_compatible);
    auto const synchronized_detached_viewport = transcript_.has_deferred_update() && !freeze_detached_viewport;
    if (synchronized_detached_viewport)
      synchronize_detached_transcript_layout();
    // Clamp independent surfaces after deciding which transcript layout can remain frozen; none may reuse an
    // offset beyond current geometry.
    presentation_.publish_sidebar_drawer(snapshot.sidebar_drawer_visible,
                                         std::min(snapshot.sidebar_drawer_scroll_offset, sidebar_drawer_max_scroll_offset(snapshot)));
    if (snapshot.command_output)
    {
      auto const geometry = command_output_geometry(width, height);
      presentation_.publish_command_output_scroll(
          std::min(snapshot.command_output->scroll_offset,
                   command_output_max_scroll_offset(*snapshot.command_output, geometry.width, geometry.height, snapshot.tool_presentation)));
    }
    draft_state_.clamp_scroll(draft_state_.max_draft_scroll_offset(snapshot, height));
    presentation_.publish_composer(draft_state_);
    if (transcript_.scroll_offset() > 0 && !synchronized_detached_viewport && !freeze_detached_viewport)
      transcript_.clamp_for_frame(prepare_transcript_layout());
    transcript_.finish_frame_viewport();
    detail::refresh_completion_match_cache(completion_cache_, snapshot, snapshot.file_references_generation);
    auto const completion_palette_visible = completion_cache_.model && completion_cache_.model->palette_visible;
    auto const slash_palette_is_visible =
        !snapshot.slash_palette_suppressed && slash_palette_visible(snapshot.input, snapshot.input_cursor, snapshot.slash_commands);
    auto const selection_blocked = snapshot.permission_prompt || snapshot.question_prompt || snapshot.command_output || snapshot.plugin_ui_modal ||
                                   snapshot.select_list || snapshot.subagent_inspector || snapshot.sidebar_drawer_visible || slash_palette_is_visible ||
                                   completion_palette_visible;
    if (!selection_blocked && transcript_.has_selection() && !freeze_detached_viewport)
    {
      auto const width = composer_canvas_layout(snapshot).content_width;
      auto const compact = detail::composer_layout_policy(snapshot, height).compact_transcript_spacing;
      detail::refresh_transcript_layout_cache(transcript_layout_cache_, snapshot.transcript, snapshot.transcript_generation, width, snapshot.tool_presentation,
                                              snapshot.thinking_visible, compact, detail::active_mermaid_projection(snapshot));
    }
    // Choose selection endpoints only after determining which modal is visible and which layout will be
    // drawn, so the highlight and transcript rows agree.
    auto const selection_projection = selection_blocked          ? TranscriptSelectionProjection::Suppressed
                                      : freeze_detached_viewport ? TranscriptSelectionProjection::Frozen
                                                                 : TranscriptSelectionProjection::Live;
    transcript_.publish_selection(transcript_layout_cache_, selection_projection);
    return detail::draw_screen_cells(window, snapshot, completion_cache_, snapshot.file_references_generation, transcript_layout_cache_,
                                     snapshot.transcript_generation, screen_row_cache_, freeze_detached_viewport, freeze_modal_transcript_layout);
  }
}

void RuntimeRenderer::request_render()
{
  // The screen window redraws its whole frame (minimizing the rows written).
  screen_window_.mark_content_dirty();
  //FIXME: mark the side rail dirty where the data that it shows changes, instead of here. The data that comes from the frontend (the git
  // branch, the token count and so on) can not do that yet: it only reports a change to whoever reads it first.
  side_rail_.mark_content_dirty();
}

void RuntimeRenderer::paint_ready_frame()
{
  if (frame_scheduler_.failed())
    return;
  // Before taking the pending frame: the frame that a changed terminal size requests is then the pending one, instead of an extra one.
  lay_out_columns();
  // An urgent render keeps its existing end-of-batch priority. Ordinary
  // requests become paintable by time, without another timer-dispatch turn.
  auto const due = pending_thaw_ ? frame_scheduler_.take_pending() : frame_scheduler_.take_due(std::chrono::steady_clock::now());
  if (!due)
    return;
  auto const freeze_transcript_layout = !std::exchange(pending_thaw_, false);
  if (terminal_context_)
    terminal_context_->apply_cursor_settings(presentation_.screen().cursor);
  // The frame was consumed (stopping its timer) before terminal output, so a later invalidation starts a fresh
  // pending frame; then latch failure.
  static_cast<void>(paint_frame(freeze_transcript_layout));
}

bool RuntimeRenderer::render_failed() const
{
  return frame_scheduler_.failed();
}

}  // namespace ava::tui

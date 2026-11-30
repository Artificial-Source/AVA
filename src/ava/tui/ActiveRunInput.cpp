// Routes ordinary active-turn input; ActiveRun handles waiting worker prompts.
#include "sys.h"
#include "ActiveRunInput.h"
#include "CommandOutput.h"
#include "ava/tui/ActiveRun.h"
#include "ava/tui/Composer.h"
#include "ava/tui/TuiFrontEnd.h"
#include "ava/tui/command_output.h"
#include "ava/tui/composer.h"
#include "ava/tui/composer_editor.h"
#include "ava/tui/composer_internal.h"
#include "ava/tui/keybindings.h"
#include "ava/tui/prompt_stash_internal.h"
#include "ava/tui/runtime_actions_internal.h"
#include "ava/tui/runtime_commands_internal.h"
#include "ava/tui/runtime_input_internal.h"
#include "ava/tui/runtime_internal.h"
#include "ava/tui/runtime_navigation_internal.h"
#include "ava/tui/runtime_render_internal.h"
#include "ava/tui/SubagentsDialog.h"
#include "ava/tui/runtime_transcript_internal.h"
#include "ava/tui/runtime_transcript_search_internal.h"
#include "ava/tui/terminal.h"
#include "ava/tui/terminal/Context.h"
#include "ava/tui/tool_cards.h"
#include "ava/core/Application.h"

#include <chrono>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include "debug.h"

namespace ava::tui {
using runtime_commands::search_command_argument;
using runtime_commands::shell_helper_submission;
using runtime_commands::tool_command_argument;
namespace {
constexpr std::size_t kKeyboardScrollRows = 3; // TUI keyboard scroll policy shared by these stages.
}

ActiveRunInput::ActiveRunInput(RuntimePresentationState& presentation, Composer& composer, RuntimeRenderer& renderer, RuntimePromptStashController& stash,
                               RuntimeNavigationController& navigation, RuntimeActionController& actions, TranscriptSearchController& search,
                               SubagentsDialog& subagents_dialog, ActiveRun& run, CommandOutput& output, terminal::Context& terminal_context)
    : presentation_state_(presentation),
      draft_state_(composer),
      renderer_(renderer),
      prompt_stash_(stash),
      navigation_(navigation),
      action_controller_(actions),
      transcript_search_(search),
      subagents_dialog_(subagents_dialog),
      run_(run),
      command_output_(output),
      terminal_context_(terminal_context),
      // Bind modal/surface capture before ordinary edits. Submit precedes the final
      // Space fallback, and previous navigation precedes next when user bindings collide.
      dispatcher_({std::bind_front(&ActiveRunInput::handle_modal_input, this), std::bind_front(&ActiveRunInput::handle_surface_input, this),
                   std::bind_front(&ActiveRunInput::handle_preemptive_input, this), std::bind_front(&ActiveRunInput::handle_completion_acceptance, this),
                   std::bind_front(&ActiveRunInput::handle_active_command_input, this), std::bind_front(&ActiveRunInput::handle_composer_edit, this),
                   std::bind_front(&ActiveRunInput::handle_navigation_input, this), std::bind_front(&ActiveRunInput::handle_mouse_input, this),
                   std::bind_front(&ActiveRunInput::handle_restricted_toggle_input, this)})
{
}

TuiInputOutcome ActiveRunInput::dispatch(runtime_input::RuntimeInput const& input)
{
  auto const result = dispatcher_.dispatch(input);
  // Unrecognized keys remain consumed by the active turn, never idle dispatch.
  return result == TuiInputOutcome::Pass ? TuiInputOutcome::Handled : result;
}

TuiInputOutcome ActiveRunInput::handle_modal_input(runtime_input::RuntimeInput const& input)
{
  return run_.handle_modal_input(input) ? TuiInputOutcome::Handled : TuiInputOutcome::Pass;
}

TuiInputOutcome ActiveRunInput::handle_surface_input(runtime_input::RuntimeInput const& input)
{
  using Key = terminal::Key;
  // Modal lifecycle arbitration already ran. Filter each wheel only once before
  // routing output/subagents-dialog/stash input, preserving their capture precedence.
  bool const wheel = input.event.key == Key::MouseWheelUp || input.event.key == Key::MouseWheelDown;
  if (input.resize)
  {
    renderer_.render();
    return TuiInputOutcome::Handled;
  }
  if (wheel && !renderer_.accept_wheel_input(input.event.key))
    return TuiInputOutcome::Handled;
  switch (command_output_.handle_input(input.event))
  {
    case CommandOutputDisposition::Consumed:
      return TuiInputOutcome::Handled;
    case CommandOutputDisposition::Redraw:
      renderer_.request_render();
      return TuiInputOutcome::Handled;
    case CommandOutputDisposition::Pass:
      break;
  }
  if (subagents_dialog_.active())
  {
    auto const result = subagents_dialog_.handle_input(input.event);
    if (result.beep)
      terminal_context_.beep();
    if (result.changed)
      renderer_.request_render();
    return TuiInputOutcome::Handled;
  }
  if (prompt_stash_.handle_selector_input(input.event))
    return TuiInputOutcome::Handled;
  return TuiInputOutcome::Pass;
}

TuiInputOutcome ActiveRunInput::apply_composer_result(ComposerInputResult result)
{
  if (!result.handled)
    return TuiInputOutcome::Pass;
  if (result.status)
    presentation_state_.publish_status(std::move(*result.status));
  if (result.beep)
    terminal_context_.beep();
  // Apply view requests before scheduling the frame that will show the edit.
  // Queue submission stays with the command stage and must never arrive here.
  switch (result.request)
  {
    case ComposerInputRequest::None:
      break;
    case ComposerInputRequest::CopyTranscript:
      static_cast<void>(renderer_.copy_transcript_selection());
      break;
    case ComposerInputRequest::ClearTranscriptSelection:
      renderer_.clear_transcript_selection();
      break;
    case ComposerInputRequest::ScrollUp:
      navigation_.scroll_up(kKeyboardScrollRows);
      break;
    case ComposerInputRequest::ScrollDown:
      navigation_.scroll_down(kKeyboardScrollRows);
      break;
    case ComposerInputRequest::Submit:
      // Route active submissions through handle_active_command_input, not a shared
      // editor phase: only that stage enforces local-command and queue policy.
      ASSERT(result.request != ComposerInputRequest::Submit);
      return TuiInputOutcome::Exit;
  }
  renderer_.request_render();
  return TuiInputOutcome::Handled;
}

TuiInputOutcome ActiveRunInput::handle_composer_input(runtime_input::RuntimeInput const& input, ComposerInputPhase phase)
{
  TuiFrontEnd const& frontend = core::Application::tui_frontend();
  return apply_composer_result(draft_state_.handle_key(input, frontend.key_bindings(), presentation_state_.screen(), renderer_.completion_cache(),
                                                       renderer_.transcript().has_selection(), phase, ComposerEditContext::ActiveRun));
}

bool ActiveRunInput::is_action(InputEvent const& event, TuiAction action) const
{
  TuiFrontEnd const& frontend = core::Application::tui_frontend();
  return key_matches_action(frontend.key_bindings(), action, event.key);
}

ComposerSnapshot const& ActiveRunInput::completion_snapshot()
{
  auto const& snapshot = presentation_state_.screen();
  presentation_state_.publish_completion(draft_state_);
  static_cast<void>(renderer_.refresh_completion_cache());
  return snapshot;
}

void ActiveRunInput::restore_latest_queued_message()
{
  auto restored = run_.restore_message();
  if (!restored)
  {
    renderer_.request_render();
    return;
  }
  auto const restored_text = restored->steering ? "/steer " + restored->message : restored->message;
  draft_state_.restore_draft(restored_text);
  presentation_state_.publish_status(restored->steering ? "steering restored" : "follow-up restored");
  renderer_.request_render();
}

bool ActiveRunInput::run_active_command()
{
  TuiFrontEnd& frontend = core::Application::tui_frontend();
  auto const& snapshot = presentation_state_.screen();
  auto const& draft = draft_state_.draft();
  // Handle view-only commands locally while the worker remains owned by ActiveRun;
  // reset drafts only along the branch that accepted the local command.
  if (draft.text == "/sidebar")
  {
    draft_state_.record_submission(draft.text);
    draft_state_.reset_local_command();
    presentation_state_.publish_sidebar_drawer(true, 0);
    renderer_.show_live_tail(LiveTailReason::LocalCommand);
    presentation_state_.publish_status("session overview opened");
    renderer_.request_render();
    return true;
  }
  if (runtime_commands::exact_command(draft.text, "/overview"))
  {
    draft_state_.record_submission(draft.text);
    draft_state_.reset_local_command();
    action_controller_.toggle_startup_overview();
    return true;
  }
  if (draft.text.empty())
    return false;
  auto const submitted_command = expanded_composer_draft_text(draft);
  if (auto stash_argument = runtime_commands::stash_command_argument(submitted_command))
  {
    draft_state_.record_submission(submitted_command);
    draft_state_.reset_local_command();
    if (stash_argument->empty())
    {
      prompt_stash_.open_selector();
      return true;
    }
    if (*stash_argument == "pop")
    {
      prompt_stash_.pop_latest();
      return true;
    }
    if (*stash_argument == "clear")
    {
      prompt_stash_.clear();
      return true;
    }
    presentation_state_.publish_status("invalid_argument: usage: /stash [pop|clear]");
    terminal_context_.beep();
    renderer_.request_render();
    return true;
  }
  if (runtime_commands::exact_command(submitted_command, "/jobs"))
  {
    draft_state_.record_submission(submitted_command);
    draft_state_.reset_local_command();
    static_cast<void>(subagents_dialog_.open());
    renderer_.request_render();
    return true;
  }
  if (auto search_query = search_command_argument(submitted_command))
  {
    draft_state_.record_submission(submitted_command);
    draft_state_.reset_local_command();
    static_cast<void>(transcript_search_.open(std::move(*search_query)));
    renderer_.request_render();
    return true;
  }
  if (runtime_commands::local_display_settings_command(submitted_command))
  {
    draft_state_.record_submission(submitted_command);
    draft_state_.reset_local_command();
    auto applied = frontend.on_local_display_settings_action(submitted_command);
    if (!applied)
    {
      presentation_state_.publish_local_error(submitted_command, applied.error().format());
      terminal_context_.beep();
    }
    else
    {
      presentation_state_.apply_local_display_settings(std::move(applied->settings));
      presentation_state_.publish_local_completion(submitted_command, std::move(applied->output));
    }
    renderer_.request_render();
    return true;
  }
  if (submitted_command == "/details" || submitted_command == "/details compact" || submitted_command == "/details rich" ||
      submitted_command == "/details expanded")
  {
    draft_state_.record_submission(submitted_command);
    renderer_.synchronize_detached_transcript_layout();
    if (submitted_command == "/details compact")
      presentation_state_.publish_tool_presentation(ToolPresentation::Compact);
    else if (submitted_command == "/details rich")
      presentation_state_.publish_tool_presentation(ToolPresentation::Rich);
    else if (submitted_command == "/details expanded")
      presentation_state_.publish_tool_presentation(ToolPresentation::Expanded);
    else
      presentation_state_.publish_tool_presentation(snapshot.tool_presentation == ToolPresentation::Expanded ? ToolPresentation::Rich
                                                                                                             : ToolPresentation::Expanded);
    draft_state_.reset_local_command();
    renderer_.show_live_tail(LiveTailReason::LocalCommand);
    presentation_state_.publish_local_status("tool details " + std::string(to_string(snapshot.tool_presentation)));
    renderer_.request_render();
    return true;
  }
  if (submitted_command == "/thinking" || submitted_command == "/thinking details")
  {
    draft_state_.record_submission(submitted_command);
    draft_state_.reset_local_command();
    if (submitted_command == "/thinking details")
    {
      if (!navigation_.toggle_latest_thinking_details())
      {
        presentation_state_.publish_status("no completed long thinking block to expand");
        terminal_context_.beep();
      }
    }
    else
    {
      presentation_state_.publish_thinking_visibility(!snapshot.thinking_visible);
      presentation_state_.invalidate_transcript_layout();
      presentation_state_.publish_status(snapshot.thinking_visible ? "thinking visible" : "thinking hidden");
    }
    renderer_.request_render();
    return true;
  }
  if (auto const tool_query = tool_command_argument(submitted_command))
  {
    draft_state_.record_submission(submitted_command);
    auto const indexed_tool = latest_matching_indexed_tool(snapshot, *tool_query);
    auto const transcript_index = indexed_tool ? indexed_provider_tool_transcript_index(snapshot, *indexed_tool) : std::nullopt;
    if (transcript_index && navigation_.toggle_tool_details_at(*transcript_index))
    {
      auto const& tool = *snapshot.transcript[*transcript_index].tool;
      presentation_state_.publish_status((tool_query->empty() ? "latest tool details " : "matching tool details ") +
                                         std::string(to_string(detail::tool_card_presentation(tool, snapshot.tool_presentation))));
    }
    else if (indexed_tool)
    {
      presentation_state_.publish_local_output(submitted_command, {}, {indexed_tool->tool});
    }
    else
    {
      presentation_state_.publish_status(tool_query->empty() ? "no tool details to show" : "no matching tool details to show");
      terminal_context_.beep();
    }
    draft_state_.reset_local_command();
    renderer_.request_render();
    return true;
  }
  // Other active commands require the backend queue capability plus completion
  // gating. Unrecognized text remains available for the queue/submission decision.
  auto const dispatch = run_.dispatch_command(completion_snapshot(), submitted_command);
  if (dispatch.kind == TuiActiveNonblockingCommandDispatchKind::Unrecognized)
    return false;
  if (dispatch.kind == TuiActiveNonblockingCommandDispatchKind::Blocked)
  {
    presentation_state_.publish_status(dispatch.status);
    terminal_context_.beep();
    renderer_.request_render();
    return true;
  }
  draft_state_.record_submission(submitted_command);
  presentation_state_.publish_local_completion(submitted_command, dispatch.output);
  draft_state_.reset_local_command();
  renderer_.show_live_tail(LiveTailReason::Requested);
  if (dispatch.output.empty())
    presentation_state_.publish_status("job command complete");
  renderer_.request_render();
  return true;
}

bool ActiveRunInput::reject_disabled_visible_completion()
{
  auto const& current = completion_snapshot();
  if (auto const disabled_status = detail::disabled_visible_completion_selection_status(current, renderer_.completion_cache()))
  {
    presentation_state_.publish_status(*disabled_status);
    terminal_context_.beep();
    renderer_.request_render();
    return true;
  }
  return false;
}

void ActiveRunInput::queue_active_draft(bool follow_up_only)
{
  auto const& draft = draft_state_.draft();
  if (reject_disabled_visible_completion())
    return;
  if (draft.text.empty())
  {
    presentation_state_.publish_status("type a follow-up before queueing");
    renderer_.request_render();
    return;
  }
  if (!follow_up_only && draft.text == "/restore")
  {
    restore_latest_queued_message();
    return;
  }
  // Only an explicit steering prefix may turn command-looking text into queue text.
  // Keep all rejected drafts intact so the user can edit or submit them between runs.
  auto const steering_prefix = std::string_view("/steer ");
  bool const steering_draft = !follow_up_only && draft.text.starts_with(steering_prefix);
  if ((draft.text.starts_with('/') || shell_helper_submission(draft.text)) && !steering_draft)
  {
    presentation_state_.publish_status("commands run between turns");
    renderer_.request_render();
    return;
  }
  auto queued_text = expanded_composer_draft_text(draft);
  if (!run_.queue_message(steering_draft ? queued_text.substr(steering_prefix.size()) : queued_text, steering_draft))
  {
    renderer_.request_render();
    return;
  }
  // Backend acceptance is the commit point for history and editor reset.
  draft_state_.record_submission(queued_text);
  draft_state_.reset_after_queue();
  presentation_state_.publish_status(steering_draft ? "steering queued" : "follow-up queued");
  renderer_.request_render();
}

// Pure TUI selection policy: dismiss the nearest active selection before allowing
// Cancel to request worker stop.
detail::ActiveRunCancelDisposition detail::active_run_cancel_disposition(bool has_draft_selection, bool has_transcript_selection) noexcept
{
  if (has_draft_selection)
    return ActiveRunCancelDisposition::ClearDraftSelection;
  if (has_transcript_selection)
    return ActiveRunCancelDisposition::ClearTranscriptSelection;
  return ActiveRunCancelDisposition::RequestStop;
}

// TUI input precedence keeps current selection/jump ownership ahead of run stop
// and ordinary edits. These keys must not fall through to completion or queues.
TuiInputOutcome ActiveRunInput::handle_preemptive_input(runtime_input::RuntimeInput const& active_input)
{
  using Key = terminal::Key;
  auto const& active_event = active_input.event;
  auto const& draft = draft_state_.draft();

  // A drawer or armed character jump consumes its input before global cancel/edit
  // keys. An unrelated key disarms jump and continues through the normal precedence.
  if (navigation_.handle_sidebar_drawer_input(active_event))
    return TuiInputOutcome::Handled;
  if (auto result = handle_composer_input(active_input, ComposerInputPhase::Jump); result != TuiInputOutcome::Pass)
    return result;
  if (is_action(active_event, TuiAction::CopyLatestAssistant))
  {
    action_controller_.copy_latest_assistant_message();
    return TuiInputOutcome::Handled;
  }
  if (is_action(active_event, TuiAction::PromptStash))
  {
    prompt_stash_.trigger();
    return TuiInputOutcome::Handled;
  }
  if (active_event.key == Key::Escape || is_action(active_event, TuiAction::Cancel))
  {
    switch (detail::active_run_cancel_disposition(draft_state_.selection_bounds().has_value(), renderer_.transcript().has_selection()))
    {
      case detail::ActiveRunCancelDisposition::ClearDraftSelection:
        draft_state_.clear_selection();
        presentation_state_.publish_status({});
        renderer_.request_render();
        return TuiInputOutcome::Handled;
      case detail::ActiveRunCancelDisposition::ClearTranscriptSelection:
        renderer_.clear_transcript_selection();
        presentation_state_.publish_status({});
        renderer_.request_render();
        return TuiInputOutcome::Handled;
      case detail::ActiveRunCancelDisposition::RequestStop:
        run_.request_stop();
        return TuiInputOutcome::Handled;
    }
  }
  if (is_action(active_event, TuiAction::CopySelection) && draft_state_.selection_bounds())
  {
    draft_state_.cancel_escape();
    auto result = draft_state_.copy_selection();
    // Copy already owns this key; even clipboard failure must not fall through to editing.
    result.handled = true;
    return apply_composer_result(std::move(result));
  }
  if (is_action(active_event, TuiAction::CopySelection) && renderer_.transcript().has_selection())
  {
    draft_state_.cancel_escape();
    static_cast<void>(renderer_.copy_transcript_selection());
    renderer_.request_render();
    return TuiInputOutcome::Handled;
  }
  // A nonempty draft gives Interrupt a local clear operation. Only an empty draft
  // requests session close; Ctrl+D retains its delete behavior when text exists.
  if (is_action(active_event, TuiAction::Interrupt))
  {
    if (!draft.text.empty())
    {
      static_cast<void>(action_controller_.clear_draft_for_interrupt());
      renderer_.render();
      return TuiInputOutcome::Handled;
    }
    run_.request_close_after_submit();
    return TuiInputOutcome::Handled;
  }
  bool const active_ctrl_d_delete_forward = active_event.key == Key::CtrlD && is_action(active_event, TuiAction::DeleteForward) && !draft.text.empty();
  if (is_action(active_event, TuiAction::Exit) && !active_ctrl_d_delete_forward)
  {
    run_.request_close_after_submit();
    return TuiInputOutcome::Handled;
  }
  if (active_event.key == Key::Character)
    presentation_state_.clear_local_feedback();
  return handle_composer_input(active_input, ComposerInputPhase::Primary);
}

// TUI completion accepts one enabled candidate without submitting it. Palette
// priority follows the visible surface so a key cannot act on a hidden candidate.
TuiInputOutcome ActiveRunInput::handle_completion_acceptance(runtime_input::RuntimeInput const& active_input)
{
  if (!is_action(active_input.event, TuiAction::AutocompleteAccept))
    return TuiInputOutcome::Pass;
  static_cast<void>(completion_snapshot());
  return handle_composer_input(active_input, ComposerInputPhase::Completion);
}

// TUI editor handoffs and local commands precede queue submission. Retain the
// draft until the selected action or backend queue has actually accepted it.
TuiInputOutcome ActiveRunInput::handle_active_command_input(runtime_input::RuntimeInput const& active_input)
{
  auto const& active_event = active_input.event;

  // Newline/editor actions capture matching bindings before Submit, so editor
  // operations cannot accidentally enqueue text when user bindings overlap.
  if (is_action(active_event, TuiAction::NewLine))
  {
    draft_state_.insert_newline();
    renderer_.request_render();
    return TuiInputOutcome::Handled;
  }
  if (is_action(active_event, TuiAction::ExternalEditor))
  {
    action_controller_.open_external_editor();
    return TuiInputOutcome::Handled;
  }
  if (is_action(active_event, TuiAction::Suspend))
  {
    action_controller_.suspend_to_background();
    return TuiInputOutcome::Handled;
  }
  if (is_action(active_event, TuiAction::ClipboardPasteImage))
  {
    action_controller_.paste_clipboard_image();
    return TuiInputOutcome::Handled;
  }
  if (is_action(active_event, TuiAction::MessageDequeue))
  {
    restore_latest_queued_message();
    return TuiInputOutcome::Handled;
  }
  if (auto result = handle_composer_input(active_input, ComposerInputPhase::JumpStart); result != TuiInputOutcome::Pass)
    return result;
  if (is_action(active_event, TuiAction::MessageFollowUp))
  {
    renderer_.clear_transcript_selection();
    queue_active_draft(true);
    return TuiInputOutcome::Handled;
  }
  // Reject disabled visible choices before interpreting Enter or dispatching commands.
  // Backslash-Enter remains an edit; accepted local commands never enter the queue.
  if (is_action(active_event, TuiAction::Submit))
  {
    if (reject_disabled_visible_completion())
      return TuiInputOutcome::Handled;
    if (active_event.key == terminal::Key::Enter)
      if (auto result = apply_composer_result(draft_state_.convert_backslash_enter_to_newline()); result != TuiInputOutcome::Pass)
        return result;
    renderer_.clear_transcript_selection();
    if (run_active_command())
      return TuiInputOutcome::Handled;
    queue_active_draft(false);
    return TuiInputOutcome::Handled;
  }
  return TuiInputOutcome::Pass;
}

// TUI edits share Composer policy while retaining active-turn reset behavior
// and the earlier Interrupt/Exit decisions.
TuiInputOutcome ActiveRunInput::handle_composer_edit(runtime_input::RuntimeInput const& active_input)
{
  return handle_composer_input(active_input, ComposerInputPhase::Editor);
}

// TUI navigation gives explicit transcript actions priority, then shared
// completion/history policy, with Previous ahead of Next on overlapping keys.
TuiInputOutcome ActiveRunInput::handle_navigation_input(runtime_input::RuntimeInput const& active_input)
{
  auto const& active_event = active_input.event;
  // Prepare before transcript bindings, as before; shared navigation then borrows
  // this unchanged cache for both Previous and Next without a second refresh.
  static_cast<void>(completion_snapshot());

  // Explicit transcript navigation wins before palette/history actions; this keeps
  // custom binding collisions from mutating the draft when a view action matched.
  if (is_action(active_event, TuiAction::TranscriptHalfPageUp))
  {
    navigation_.scroll_up(navigation_.transcript_page_size());
    renderer_.request_render();
    return TuiInputOutcome::Handled;
  }
  if (is_action(active_event, TuiAction::TranscriptHalfPageDown))
  {
    navigation_.scroll_down(navigation_.transcript_page_size());
    renderer_.request_render();
    return TuiInputOutcome::Handled;
  }
  if (is_action(active_event, TuiAction::PageUp))
  {
    navigation_.scroll_up(navigation_.transcript_page_size());
    renderer_.request_render();
    return TuiInputOutcome::Handled;
  }
  if (is_action(active_event, TuiAction::PageDown))
  {
    navigation_.scroll_down(navigation_.transcript_page_size());
    renderer_.request_render();
    return TuiInputOutcome::Handled;
  }
  if (is_action(active_event, TuiAction::MessagePrev))
  {
    navigation_.scroll_to_message_boundary(true);
    renderer_.request_render();
    return TuiInputOutcome::Handled;
  }
  if (is_action(active_event, TuiAction::MessageNext))
  {
    navigation_.scroll_to_message_boundary(false);
    renderer_.request_render();
    return TuiInputOutcome::Handled;
  }
  if (is_action(active_event, TuiAction::JumpToBottom))
  {
    navigation_.jump_to_bottom("live tail");
    renderer_.request_render();
    return TuiInputOutcome::Handled;
  }
  return handle_composer_input(active_input, ComposerInputPhase::Navigation);
}

// TUI pointer dispatch chooses one visible hit target; selection drags remain
// with their owning view instead of activating unrelated controls.
TuiInputOutcome ActiveRunInput::handle_mouse_input(runtime_input::RuntimeInput const& active_input)
{
  auto const& active_event = active_input.event;
  auto const& snapshot = presentation_state_.screen();
  auto const& draft = draft_state_.draft();

  using Key = terminal::Key;
  if (active_event.key == Key::MouseLeftPress || active_event.key == Key::MouseLeftClick || active_event.key == Key::MouseLeftDrag ||
      active_event.key == Key::MouseLeftRelease || active_event.key == Key::MousePointerCancel)
  {
    auto const begins_click = active_event.key == Key::MouseLeftPress || active_event.key == Key::MouseLeftClick;
    // Palette hit targets precede transcript/editor selection; accepted candidates
    // use pointer-origin reset rules and do not submit the resulting text.
    if (begins_click)
    {
      if (auto const clicked = slash_palette_selection_for_screen_position(snapshot, active_event.mouse_row, active_event.mouse_column))
      {
        renderer_.clear_transcript_selection();
        draft_state_.select_completion(*clicked);
        if (auto const disabled_reason = slash_command_selection_disabled_reason(draft.text, draft.cursor, snapshot.slash_commands, *clicked))
        {
          presentation_state_.publish_status("command disabled: " + *disabled_reason);
          terminal_context_.beep();
        }
        else
        {
          auto selection = slash_command_selection_text(draft.text, draft.cursor, snapshot.slash_commands, *clicked);
          draft_state_.accept_completion(std::move(selection.text), selection.cursor, ComposerCompletionOrigin::Pointer);
          presentation_state_.publish_status("command selected - press Enter to queue");
        }
        renderer_.request_render();
        return TuiInputOutcome::Handled;
      }
      if (auto const clicked = renderer_.file_reference_completion_at(active_event.mouse_row, active_event.mouse_column))
      {
        renderer_.clear_transcript_selection();
        draft_state_.select_completion(*clicked);
        if (auto const disabled_reason = navigation_.selected_completion_disabled_reason(*clicked))
        {
          presentation_state_.publish_status("reference disabled: " + *disabled_reason);
          terminal_context_.beep();
        }
        else
        {
          auto selection = navigation_.selected_completion_text(*clicked);
          draft_state_.accept_completion(std::move(selection.text), selection.cursor, ComposerCompletionOrigin::Pointer);
          presentation_state_.publish_status("file reference selected");
        }
        renderer_.request_render();
        return TuiInputOutcome::Handled;
      }
      if (auto const clicked = renderer_.path_completion_at(active_event.mouse_row, active_event.mouse_column))
      {
        renderer_.clear_transcript_selection();
        draft_state_.select_completion(*clicked);
        if (auto const disabled_reason = navigation_.selected_completion_disabled_reason(*clicked))
        {
          presentation_state_.publish_status("path disabled: " + *disabled_reason);
          terminal_context_.beep();
        }
        else
        {
          auto selection = navigation_.selected_completion_text(*clicked);
          draft_state_.accept_completion(std::move(selection.text), selection.cursor, ComposerCompletionOrigin::PointerPath);
          presentation_state_.publish_status("path selected");
        }
        renderer_.request_render();
        return TuiInputOutcome::Handled;
      }
    }

    // After palette misses, transcript selection and detail toggles get first refusal.
    // Only their ignored events may start or extend a draft selection.
    auto const transcript_mouse =
        renderer_.handle_transcript_selection_mouse(active_event, std::bind_front(&RuntimeNavigationController::toggle_tool_details_at, &navigation_),
                                                    std::bind_front(&RuntimeNavigationController::toggle_thinking_at, &navigation_));
    if (transcript_mouse != TranscriptSelectionMouseResult::Ignored)
    {
      renderer_.request_render();
      return TuiInputOutcome::Handled;
    }

    if (begins_click)
    {
      if (auto const cursor = composer_input_cursor_for_screen_position(snapshot, active_event.mouse_row, active_event.mouse_column))
      {
        renderer_.clear_transcript_selection();
        draft_state_.begin_pointer_selection(*cursor, active_event.key == Key::MouseLeftPress, ComposerEditContext::ActiveRun);
        presentation_state_.publish_status("cursor moved");
        renderer_.request_render();
        return TuiInputOutcome::Handled;
      }
    }
    else if (draft_state_.mouse_selecting())
    {
      if (auto const cursor = composer_input_cursor_for_screen_position(snapshot, active_event.mouse_row, active_event.mouse_column))
      {
        draft_state_.extend_pointer_selection(*cursor, ComposerEditContext::ActiveRun);
        presentation_state_.publish_status(draft_state_.selection_bounds() ? "selection active" : "cursor moved");
      }
      if (active_event.key == Key::MouseLeftRelease)
        draft_state_.end_pointer_selection();
      renderer_.request_render();
      return TuiInputOutcome::Handled;
    }
  }
  if (active_event.key == Key::MouseWheelUp)
  {
    navigation_.scroll_up(kTranscriptWheelScrollRows);
    renderer_.request_render();
    return TuiInputOutcome::Handled;
  }
  if (active_event.key == Key::MouseWheelDown)
  {
    navigation_.scroll_down(kTranscriptWheelScrollRows);
    renderer_.request_render();
    return TuiInputOutcome::Handled;
  }
  return TuiInputOutcome::Pass;
}

// TUI display toggles can act during a worker run; backend configuration actions
// stay deferred. Space reaches the editor only after higher-priority bindings.
TuiInputOutcome ActiveRunInput::handle_restricted_toggle_input(runtime_input::RuntimeInput const& active_input)
{
  auto const& active_event = active_input.event;
  auto const& snapshot = presentation_state_.screen();

  // Display changes are safe during work; backend model/reasoning changes receive
  // status feedback and remain deferred until a later turn.
  if (is_action(active_event, TuiAction::DetailsToggle))
  {
    renderer_.synchronize_detached_transcript_layout();
    presentation_state_.publish_tool_presentation(snapshot.tool_presentation == ToolPresentation::Expanded ? ToolPresentation::Rich
                                                                                                           : ToolPresentation::Expanded);
    presentation_state_.publish_status("tool details " + std::string(to_string(snapshot.tool_presentation)));
    renderer_.request_render();
    return TuiInputOutcome::Handled;
  }
  if (is_action(active_event, TuiAction::OverviewToggle))
  {
    action_controller_.toggle_startup_overview();
    return TuiInputOutcome::Handled;
  }
  if (is_action(active_event, TuiAction::VariantCycle))
  {
    presentation_state_.publish_status("reasoning can be changed between turns");
    renderer_.request_render();
    return TuiInputOutcome::Handled;
  }
  if (is_action(active_event, TuiAction::ReasoningSelect))
  {
    presentation_state_.publish_status("thinking mode can be changed between turns");
    renderer_.request_render();
    return TuiInputOutcome::Handled;
  }
  if (is_action(active_event, TuiAction::ThinkingToggle))
  {
    action_controller_.toggle_thinking_visibility();
    renderer_.request_render();
    return TuiInputOutcome::Handled;
  }
  if (is_action(active_event, TuiAction::ModelSelect))
  {
    presentation_state_.publish_status("model selection is available between turns");
    renderer_.request_render();
    return TuiInputOutcome::Handled;
  }
  if (is_action(active_event, TuiAction::ModelCycleForward) || is_action(active_event, TuiAction::ModelCycleBackward))
  {
    presentation_state_.publish_status("model cycling is available between turns");
    renderer_.request_render();
    return TuiInputOutcome::Handled;
  }
  if (is_action(active_event, TuiAction::MessageDequeue))
  {
    presentation_state_.publish_status("queued-message restore is available during active runs");
    renderer_.request_render();
    return TuiInputOutcome::Handled;
  }
  // Space is ordinary text only after all configured actions, including Submit,
  // have declined it; moving this earlier changes overlapping bindings.
  if (active_event.key == terminal::Key::Space)
  {
    presentation_state_.clear_local_feedback();
    return handle_composer_input(active_input, ComposerInputPhase::Tail);
  }
  return TuiInputOutcome::Pass;
}

} // namespace ava::tui

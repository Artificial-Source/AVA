// Refreshes path-free subagent views and routes workspace input without owning backend job lifetimes.
#include "sys.h"
#include "SelectorHost.h"
#include "TuiTimeoutHandler.h"
#include "ava/tui/TuiFrontEnd.h"
#include "ava/tui/runtime_state_internal.h"
#include "ava/tui/runtime_subagent_workspace_internal.h"
#include "ava/core/Application.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ava::tui {
namespace {

// TUI-thread pure comparison of rendered row facts; selector query/selection remain owned by SelectorHost.
bool item_equal(SelectListItemView const& left, SelectListItemView const& right)
{
  return left.non_searchable_suffix == right.non_searchable_suffix && left.value == right.value && left.label == right.label &&
         left.description == right.description && left.group == right.group && left.detail == right.detail && left.badge == right.badge &&
         left.current == right.current && left.enabled == right.enabled && left.disabled_reason == right.disabled_reason;
}

// TUI-thread pure comparison of backend list facts; user filter/selection are preserved independently when
// refreshing.
bool selector_metadata_equal(SelectListView const& left, SelectListView const& right)
{
  return left.title == right.title && left.subtitle == right.subtitle && left.placeholder == right.placeholder && left.empty_text == right.empty_text &&
         left.footer_hint == right.footer_hint && left.items.size() == right.items.size() && std::ranges::equal(left.items, right.items, item_equal);
}

// TUI-thread pure comparison of owned path-free inspector messages to avoid unnecessary frame invalidation.
bool messages_equal(std::vector<ava::agent::SubagentLiveMessage> const& left, std::vector<ava::agent::SubagentLiveMessage> const& right)
{
  return left.size() == right.size() &&
         std::ranges::equal(left, right, [](auto const& lhs, auto const& rhs) { return lhs.role == rhs.role && lhs.text == rhs.text; });
}

// TUI-thread value factory: provide a disabled fallback row that freezes underlying transcript layout until
// list service recovers.
SelectListView unavailable_selector()
{
  SelectListView view;
  view.title = "Subagents";
  view.placeholder = "Search subagents";
  view.empty_text = "No matching subagents";
  view.footer_hint = "Esc close";
  view.freeze_underlying_transcript_layout = true;
  SelectListItemView item;
  item.label = "Subagent workspace unavailable";
  item.enabled = false;
  view.items.push_back(std::move(item));
  return view;
}

}  // namespace

RuntimeSubagentWorkspaceController::RuntimeSubagentWorkspaceController(RuntimePresentationState& presentation, SelectorHost& selectors)
    : presentation_(presentation), selectors_(selectors)
{
}

RuntimeSubagentWorkspaceController::~RuntimeSubagentWorkspaceController()
{
  close();
}

void RuntimeSubagentWorkspaceController::create_timers(TuiTimeoutHandler const& tui_timeout_handler)
{
#if 0
  discovery_timer_ = tui_timeout_handler.create_timer(*this, &RuntimeSubagentWorkspaceController::discover_progress);
  if (active())
    discovery_timer_.arm_every(kPollInterval);
#endif
}

bool RuntimeSubagentWorkspaceController::service_if_due()
{
  // Take eligibility before frontend calls so another application pass cannot
  // repeat the same discovery. Only changed views ask Session for a new frame.
  return std::exchange(discovery_due_, false) && refresh();
}

void RuntimeSubagentWorkspaceController::discover_progress(Clock::time_point)
{
  discovery_due_ = true;
}

bool RuntimeSubagentWorkspaceController::active() const noexcept
{
  return mode_ != Mode::Closed;
}

bool RuntimeSubagentWorkspaceController::selector_active() const noexcept
{
  return mode_ == Mode::Selector;
}

bool RuntimeSubagentWorkspaceController::workspace_active() const noexcept
{
  return mode_ == Mode::Workspace;
}

std::string_view RuntimeSubagentWorkspaceController::active_job_id() const noexcept
{
  return job_id_;
}

std::optional<std::uint64_t> RuntimeSubagentWorkspaceController::known_generation() const noexcept
{
  return known_generation_;
}

void RuntimeSubagentWorkspaceController::publish()
{
  if (mode_ == Mode::Closed)
  {
    if (selectors_.kind() == ActiveSelectList::SubagentWorkspace)
      selectors_.close();
    presentation_.publish_workspace(std::nullopt);
    return;
  }
  if (mode_ == Mode::Selector)
  {
    selector_.selected_item_index = clamp_select_list_selection(selector_, selector_.selected_item_index);
    selectors_.open(ActiveSelectList::SubagentWorkspace, selector_);
    presentation_.publish_workspace(std::nullopt);
    return;
  }
  // Showing the inspector clears the selector view first and clamps its own scroll, keeping one visible
  // workspace surface.
  workspace_.scroll_offset =
      std::min(workspace_.scroll_offset, subagent_workspace_max_scroll_offset(workspace_, presentation_.screen().width, presentation_.screen().height));
  selectors_.close();
  auto published = workspace_;
  published.refresh_unavailable = published.refresh_unavailable || refresh_unavailable_;
  presentation_.publish_workspace(std::move(published));
}

bool RuntimeSubagentWorkspaceController::open_selector(Clock::time_point now)
{
  TuiFrontEnd const& frontend = core::Application::tui_frontend();
  discovery_due_ = false;
  mode_ = Mode::Selector;
  job_id_.clear();
  known_generation_.reset();
  workspace_ = {};
  selector_ = unavailable_selector();
  refresh_unavailable_ = false;
  last_list_refresh_succeeded_ = true;
  // Begin from a complete disabled placeholder so failure still produces a usable modal; only successful
  // application reads replace its facts.
  auto listed = frontend.list_subagents();
  if (listed)
  {
    selector_ = std::move(*listed);
  }
  else
  {
    refresh_unavailable_ = true;
    last_list_refresh_succeeded_ = false;
  }
  selector_.freeze_underlying_transcript_layout = true;
  selector_.selected_item_index = clamp_select_list_selection(selector_, selector_.selected_item_index);
#if 0
  // Start discovery only after local mode/checkpoint state is coherent, then publish the complete selector.
  discovery_timer_.arm_every(kPollInterval, now);
#endif
  publish();
  return true;
}

void RuntimeSubagentWorkspaceController::close()
{
#if 0
  discovery_timer_.disarm();
#endif
  discovery_due_ = false;
  mode_ = Mode::Closed;
  selector_ = {};
  workspace_ = {};
  job_id_.clear();
  known_generation_.reset();
  refresh_unavailable_ = false;
  last_list_refresh_succeeded_ = true;
  publish();
}

void RuntimeSubagentWorkspaceController::close_to_selector()
{
  mode_ = Mode::Selector;
  workspace_ = {};
  job_id_.clear();
  known_generation_.reset();
  refresh_unavailable_ = false;
  publish();
}

bool RuntimeSubagentWorkspaceController::refresh_selector()
{
  TuiFrontEnd const& frontend = core::Application::tui_frontend();
  if (mode_ == Mode::Selector && selectors_.view())
    selector_ = *selectors_.view();
  auto listed = frontend.list_subagents();
  if (!listed)
  {
    last_list_refresh_succeeded_ = false;
    bool const changed = !refresh_unavailable_ || selector_.subtitle != "Refresh unavailable";
    refresh_unavailable_ = true;
    selector_.subtitle = "Refresh unavailable";
    return changed;
  }
  last_list_refresh_succeeded_ = true;
  listed->freeze_underlying_transcript_layout = true;
  listed->query = selector_.query;

  // Preserve selected job by opaque identity across row reorder; visible query/selection came from SelectorHost
  // before this refresh.
  std::string selected_value;
  if (selector_.selected_item_index < selector_.items.size())
    selected_value = selector_.items[selector_.selected_item_index].value;
  // In inspector mode the selected job, rather than a list row number, determines the refreshed checkpoint.
  if (mode_ == Mode::Workspace)
    selected_value = job_id_;
  if (!selected_value.empty())
  {
    for (std::size_t index = 0; index < listed->items.size(); ++index)
    {
      if (listed->items[index].value == selected_value)
      {
        listed->selected_item_index = index;
        break;
      }
    }
  }
  listed->selected_item_index = clamp_select_list_selection(*listed, listed->selected_item_index);

  bool changed = !selector_metadata_equal(selector_, *listed);
  if (mode_ == Mode::Selector && refresh_unavailable_)
  {
    refresh_unavailable_ = false;
    changed = true;
  }
  selector_ = std::move(*listed);
  if (mode_ == Mode::Workspace)
  {
    auto const current = std::ranges::find_if(selector_.items, [&](auto const& item) { return item.value == job_id_; });
    if (current == selector_.items.end())
    {
      if (!workspace_.unavailable || !workspace_.evicted)
      {
        workspace_.unavailable = true;
        workspace_.evicted = true;
        refresh_unavailable_ = false;
        changed = true;
      }
    }
    else
    {
      if (workspace_.title != current->label || workspace_.status != current->badge || workspace_.launch_detail != current->non_searchable_suffix ||
          workspace_.unavailable || workspace_.evicted)
      {
        workspace_.title = current->label;
        workspace_.status = current->badge;
        workspace_.launch_detail = current->non_searchable_suffix;
        workspace_.unavailable = false;
        workspace_.evicted = false;
        changed = true;
      }
    }
  }
  return changed;
}

bool RuntimeSubagentWorkspaceController::refresh_inspection()
{
  TuiFrontEnd const& frontend = core::Application::tui_frontend();
  if (mode_ != Mode::Workspace || job_id_.empty())
    return false;
  auto inspected = frontend.inspect_subagent(job_id_, known_generation_);
  if (!inspected || !*inspected)
  {
    bool const changed = !refresh_unavailable_ || (workspace_.messages.empty() && !workspace_.unavailable);
    refresh_unavailable_ = true;
    if (workspace_.messages.empty())
      workspace_.unavailable = true;
    return changed;
  }
  auto const& frame = **inspected;
  bool const prior_refresh_unavailable = refresh_unavailable_;
  refresh_unavailable_ = false;
  // Remember whether the reader followed the old tail before replacing content; detached inspection must not
  // jump on new output.
  auto const old_max = subagent_workspace_max_scroll_offset(workspace_, presentation_.screen().width, presentation_.screen().height);
  bool const followed_tail = workspace_.scroll_offset >= old_max;
  bool changed = prior_refresh_unavailable;
  if (frame.not_modified)
  {
    if (workspace_.terminal != frame.terminal || workspace_.freeze_pending != frame.freeze_pending || workspace_.unavailable != frame.unavailable ||
        workspace_.refresh_unavailable != frame.refresh_unavailable)
    {
      workspace_.terminal = frame.terminal;
      workspace_.freeze_pending = frame.freeze_pending;
      workspace_.unavailable = frame.unavailable;
      workspace_.refresh_unavailable = frame.refresh_unavailable;
      changed = true;
    }
  }
  else
  {
    if (!messages_equal(workspace_.messages, frame.messages) || workspace_.terminal != frame.terminal || workspace_.freeze_pending != frame.freeze_pending ||
        workspace_.unavailable != frame.unavailable || workspace_.refresh_unavailable != frame.refresh_unavailable)
    {
      workspace_.messages = frame.messages;
      workspace_.terminal = frame.terminal;
      workspace_.freeze_pending = frame.freeze_pending;
      workspace_.unavailable = frame.unavailable;
      workspace_.refresh_unavailable = frame.refresh_unavailable;
      changed = true;
    }
  }
  // Commit generation only after applying frame facts, then follow the new tail only for readers who were
  // already following it.
  if (frame.generation > 0)
    known_generation_ = frame.generation;
  if (changed && followed_tail)
    workspace_.scroll_offset = subagent_workspace_max_scroll_offset(workspace_, presentation_.screen().width, presentation_.screen().height);
  return changed;
}

bool RuntimeSubagentWorkspaceController::open_selected_workspace()
{
  if (mode_ == Mode::Selector && selectors_.view())
    selector_ = *selectors_.view();
  if (selector_.selected_item_index >= selector_.items.size())
    return false;
  auto const& item = selector_.items[selector_.selected_item_index];
  if (!item.enabled || item.value.empty())
    return false;
  mode_ = Mode::Workspace;
  job_id_ = item.value;
  known_generation_.reset();
  workspace_ = {};
  workspace_.title = item.label;
  workspace_.status = item.badge;
  workspace_.launch_detail = item.non_searchable_suffix;
  bool changed = true;
  changed = refresh_inspection() || changed;
  publish();
  return changed;
}

bool RuntimeSubagentWorkspaceController::cycle_workspace(bool forward)
{
  std::vector<std::size_t> enabled;
  for (std::size_t index = 0; index < selector_.items.size(); ++index)
  {
    if (selector_.items[index].enabled && !selector_.items[index].value.empty())
      enabled.push_back(index);
  }
  if (enabled.empty())
    return false;
  auto current = std::ranges::find_if(enabled, [&](std::size_t index) { return selector_.items[index].value == job_id_; });
  auto position = current == enabled.end() ? std::size_t{0} : static_cast<std::size_t>(current - enabled.begin());
  position = forward ? (position + 1) % enabled.size() : (position == 0 ? enabled.size() - 1 : position - 1);
  selector_.selected_item_index = enabled[position];
  return open_selected_workspace();
}

bool RuntimeSubagentWorkspaceController::set_workspace_scroll(std::size_t offset)
{
  auto const clamped = std::min(offset, subagent_workspace_max_scroll_offset(workspace_, presentation_.screen().width, presentation_.screen().height));
  if (clamped == workspace_.scroll_offset)
    return false;
  workspace_.scroll_offset = clamped;
  publish();
  return true;
}

bool RuntimeSubagentWorkspaceController::scroll_workspace(std::ptrdiff_t delta)
{
  if (delta < 0)
  {
    auto const amount = static_cast<std::size_t>(-delta);
    return set_workspace_scroll(amount > workspace_.scroll_offset ? 0 : workspace_.scroll_offset - amount);
  }
  auto const amount = static_cast<std::size_t>(delta);
  auto const max = subagent_workspace_max_scroll_offset(workspace_, presentation_.screen().width, presentation_.screen().height);
  return set_workspace_scroll(amount > max - std::min(max, workspace_.scroll_offset) ? max : workspace_.scroll_offset + amount);
}

bool RuntimeSubagentWorkspaceController::refresh()
{
  if (!active())
    return false;
  bool changed = refresh_selector();
  if (mode_ == Mode::Workspace && last_list_refresh_succeeded_)
    changed = refresh_inspection() || changed;
  if (changed)
    publish();
  return changed;
}

RuntimeSubagentWorkspaceInputResult RuntimeSubagentWorkspaceController::handle_input(InputEvent const& event, Clock::time_point /*now*/)
{
  TuiFrontEnd const& frontend = core::Application::tui_frontend();
  if (!active())
    return {};
  using Key = terminal::Key;
  RuntimeSubagentWorkspaceInputResult result{.handled = true};
  // Chooser input stays with SelectorHost state; resolving or canceling performs a named mode transition before
  // returning feedback.
  if (mode_ == Mode::Selector)
  {
    SelectListInputResult input;
    if (event.key == Key::MouseLeftPress || event.key == Key::MouseLeftClick)
    {
      auto clicked = select_list_selection_for_screen_position(presentation_.screen(), event.mouse_row, event.mouse_column);
      if (!clicked)
        return result;
      input = SelectListInputResult{.selected_item_index = *clicked, .query = selectors_.view()->query, .action = SelectListInputAction::Resolve};
    }
    else
    {
      input = handle_select_list_input(*selectors_.view(), event);
    }
    if (input.action == SelectListInputAction::Cancel)
    {
      close();
      result.changed = true;
      return result;
    }
    if (input.action == SelectListInputAction::Resolve)
    {
      result.changed = open_selected_workspace();
      result.beep = !result.changed;
      return result;
    }
    if (input.action == SelectListInputAction::Redraw)
    {
      auto view = *selectors_.view();
      view.query = std::move(input.query);
      view.selected_item_index = clamp_select_list_selection(view, input.selected_item_index);
      selectors_.replace(std::move(view));
      result.changed = true;
    }
    return result;
  }

  // Inspector actions use opaque job identity for backend requests; transcript scrolling below affects only
  // this bounded presentation.
  auto const character_text = !event.text.empty() ? event.text : (event.character == '\0' ? std::string{} : std::string(1, event.character));
  if (event.key == Key::Escape || event.key == Key::CtrlC)
  {
    close_to_selector();
    result.changed = true;
  }
  else if (event.key == Key::Tab)
  {
    result.changed = cycle_workspace(true);
  }
  else if (event.key == Key::ShiftTab)
  {
    result.changed = cycle_workspace(false);
  }
  else if (character_text == "C")
  {
    auto const outcome = frontend.cancel_subagent(job_id_);
    switch (outcome)
    {
      case SubagentWorkspaceCancelOutcome::CancellationRequested:
        workspace_.notice = "Cancellation requested";
        break;
      case SubagentWorkspaceCancelOutcome::AlreadyFinished:
        workspace_.notice = "Already finished";
        break;
      case SubagentWorkspaceCancelOutcome::CancelUnavailable:
        workspace_.notice = "Cancel unavailable";
        result.beep = true;
        break;
    }
    publish();
    result.changed = true;
  }
  else if (character_text == "P")
  {
    auto const outcome = frontend.promote_subagent(job_id_);
    switch (outcome)
    {
      case SubagentWorkspacePromoteOutcome::CurrentlyBackground:
        workspace_.notice = "Currently background";
        break;
      case SubagentWorkspacePromoteOutcome::AlreadyFinished:
        workspace_.notice = "Already finished";
        break;
      case SubagentWorkspacePromoteOutcome::PromotionUnavailable:
        workspace_.notice = "Promotion unavailable";
        result.beep = true;
        break;
    }
    publish();
    result.changed = true;
  }
  else if (event.key == Key::ArrowUp || event.key == Key::MouseWheelUp)
  {
    result.changed = scroll_workspace(-3);
  }
  else if (event.key == Key::ArrowDown || event.key == Key::MouseWheelDown)
  {
    result.changed = scroll_workspace(3);
  }
  else if (event.key == Key::PageUp)
  {
    result.changed = scroll_workspace(-5);
  }
  else if (event.key == Key::PageDown)
  {
    result.changed = scroll_workspace(5);
  }
  else if (event.key == Key::Home || event.key == Key::CtrlHome)
  {
    result.changed = set_workspace_scroll(0);
  }
  else if (event.key == Key::End || event.key == Key::CtrlEnd)
  {
    result.changed = set_workspace_scroll(subagent_workspace_max_scroll_offset(workspace_, presentation_.screen().width, presentation_.screen().height));
  }
  return result;
}

}  // namespace ava::tui

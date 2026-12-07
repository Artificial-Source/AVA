#include "sys.h"
#include "TuiWindowManager.h"
#include "ava/tui/config.h"
#include "ava/tui/terminal.h"
#include "ava/tui/terminal/Context.h"
#include "ava/core/Application.h"

#include <algorithm>
#include <iterator>
#include <ranges>
#include <utility>
#include <vector>
#include "debug.h"

namespace ava::tui {
namespace {

// Return the screen position of the pointer of mouse event `event`, or nothing if it has no (1-based) position.
std::optional<terminal::Position> mouse_position(InputEvent const& event)
{
  if (event.mouse_row == 0 || event.mouse_column == 0)
    return std::nullopt;
  return terminal::Position{static_cast<uint32_t>(event.mouse_row - 1), static_cast<uint32_t>(event.mouse_column - 1)};
}

// Return true iff `rectangle` is exactly where a window that keeps its height `rectangle` has should be in `slot`.
bool fits(terminal::Rectangle const& rectangle, TuiStackSlot const& slot)
{
  uint32_t const height = rectangle.size().height();
  return !rectangle.empty() && rectangle.top_left().col() == slot.bottom_left.col() && rectangle.size().width() == slot.width &&
         rectangle.top_left().row() + height == slot.bottom_left.row() && height <= slot.available_height && (!slot.fill || height == slot.available_height);
}

// Return `pos` relative to the top-left of `window`, or nothing if `pos` is empty or outside of `window`.
std::optional<terminal::Position> local_position(TuiWindowBase const& window, std::optional<terminal::Position> pos)
{
  terminal::Rectangle const& rectangle = window.outer_rectangle();
  if (!pos || !rectangle.contains(*pos))
    return std::nullopt;
  return terminal::Position{pos->row() - rectangle.top_left().row(), pos->col() - rectangle.top_left().col()};
}

} // namespace

TuiWindowManager::TuiWindowManager(std::function<void()> request_frame) : request_frame_(std::move(request_frame))
{
}

TuiWindowManager::~TuiWindowManager()
{
  // Destroy every TuiWindowBase registered with this manager before the manager itself: their destructor unregisters them.
  ASSERT(windows_.empty());
}

// Requests that were already passed to the previous request_frame_ are not repeated.
void TuiWindowManager::set_request_frame(std::function<void()> request_frame)
{
  request_frame_ = std::move(request_frame);
}

void TuiWindowManager::add(TuiWindowBase& window)
{
  // Only one overlay is visible at a time, which is decided by modal priority:
  // construct an Overlay window with a modal_priority.
  ASSERT(window.placement_ != TuiWindowPlacement::Overlay || window.is_modal());
  // Do not create windows from within render() or stage(): stage_frame is iterating over the registered windows.
  ASSERT(!in_frame_);
  // Keep windows_ sorted on placement, and in registration order within a placement.
  auto const position = std::ranges::find_if(windows_, [&](TuiWindowBase const* other) { return other->placement_ > window.placement_; });
  windows_.insert(position, &window);
}

void TuiWindowManager::remove(TuiWindowBase& window)
{
  // Do not destroy windows from within render() or stage(): stage_frame is iterating over the registered windows.
  ASSERT(!in_frame_);
  std::erase(windows_, &window);
  if (window.column_)
    std::erase(columns_[*window.column_].windows, &window);
  if (default_focus_ == &window)
    default_focus_ = nullptr;
  if (wheel_target_ == &window)
    wheel_target_ = nullptr;
  // `window` is being destroyed: it can not be told that it lost the focus anymore.
  if (focused_window_ == &window)
    focused_window_ = nullptr;
  update_focus_and_overlay();
  // The other windows of its column might move into its place.
  if (window.shown_ && window.column_)
    need_frame();
}

void TuiWindowManager::set_default_focus(TuiWindowBase& window)
{
  default_focus_ = &window;
  update_focus_and_overlay();
}

void TuiWindowManager::set_wheel_target(TuiWindowBase& window)
{
  wheel_target_ = &window;
}

std::size_t TuiWindowManager::add_column()
{
  columns_.emplace_back();
  return columns_.size() - 1;
}

void TuiWindowManager::set_column_area(std::size_t column, terminal::Rectangle area)
{
  // Pass an index returned by add_column.
  ASSERT(column < columns_.size());
  if (columns_[column].area == area)
    return;
  columns_[column].area = area;
  need_frame();
}

void TuiWindowManager::push_to_column(std::size_t column, TuiWindowBase& window)
{
  // Pass an index returned by add_column.
  ASSERT(column < columns_.size());
  // Only tiled windows can be stacked in a column; position overlays yourself.
  ASSERT(window.placement_ == TuiWindowPlacement::Tiled);
  // A window can be stacked in one column only, and only once.
  ASSERT(!window.column_);
  // Do not change columns from within render() or stage(): stage_frame is iterating over them.
  ASSERT(!in_frame_);
  window.column_ = column;
  columns_[column].windows.push_back(&window);
  if (window.shown_)
    need_frame();
}

void TuiWindowManager::window_needs_frame(TuiWindowBase const& window)
{
  // A hidden window is painted once it is shown; show() requests a frame then.
  if (window.shown_)
    need_frame();
}

void TuiWindowManager::window_shown_or_hidden(TuiWindowBase& UNUSED_ARG(window))
{
  update_focus_and_overlay();
  // The other windows of a column make room for, or take the room of, a window of that column in the next layout.
  need_frame();
}

void TuiWindowManager::window_rectangle_changed()
{
  // The visible overlay might have moved, exposing what it covered before.
  update_focus_and_overlay();
  need_frame();
}

void TuiWindowManager::layout_column(Column& column)
{
  if (column.area.empty())
    return;
  std::vector<TuiWindowBase*> shown;
  for (TuiWindowBase* window : column.windows)
    if (window->shown_)
      shown.push_back(window);
  uint32_t const top = column.area.top_left().row();
  uint32_t bottom = top + column.area.size().height();  // The row below the next window to lay out.
  for (std::size_t i = 0; i < shown.size(); ++i)
  {
    TuiWindowBase& window = *shown[i];
    uint32_t const available_height = bottom - top;
    bool const was_squeezed_out = window.squeezed_out_;
    window.squeezed_out_ = available_height == 0;
    if (window.squeezed_out_)
      continue;
    TuiStackSlot const slot{.bottom_left = terminal::Position{bottom, column.area.top_left().col()},
                            .width = column.area.size().width(),
                            .available_height = available_height,
                            .fill = i + 1 == shown.size()};
    std::optional<TuiStackSlot> const previous_slot = std::exchange(window.stack_slot_, slot);
    bool const width_changed = !previous_slot || previous_slot->width != slot.width;
    if (window.content_dirty_ || width_changed)
    {
      window.content_dirty_ = false;
      window.render();
      window.needs_stage_ = true;
      // A window that does not size itself (for example a TuiWindow) is moved into its slot after rendering.
      if (!fits(window.outer_rectangle_, slot))
        window.move_to_slot();
    }
    else if (previous_slot != slot || !fits(window.outer_rectangle_, slot))
    {
      // Let the window decide its height in the new slot; for example a composer that was squeezed can grow again.
      terminal::Rectangle const before = window.outer_rectangle_;
      window.move_to_slot();
      if (!(window.outer_rectangle_ == before))
        window.needs_stage_ = true;
    }
    // A window that does not fit in the available height (for example a TuiWindow, which has a fixed height) is squeezed out.
    window.squeezed_out_ = window.outer_rectangle_.size().height() > available_height;
    if (window.squeezed_out_)
      continue;
    // render() and move_to_slot() must place the window in its slot; see TuiWindowBase::render for the rules.
    ASSERT(fits(window.outer_rectangle_, slot));
    // A window that was squeezed out before was not staged; other windows might have been staged over its area since.
    if (was_squeezed_out)
      window.needs_touch_ = true;
    bottom -= window.outer_rectangle_.size().height();
  }
}

void TuiWindowManager::need_frame()
{
  // While a frame is being painted, new work is picked up by that frame, or requested at its end (see has_pending_work).
  if (in_frame_)
    return;
  if (request_frame_)
    request_frame_();
}

bool TuiWindowManager::is_visible(TuiWindowBase const& window) const
{
  return window.shown_ && !window.squeezed_out_ && (window.placement_ != TuiWindowPlacement::Overlay || &window == visible_overlay_);
}

void TuiWindowManager::update_focus_and_overlay()
{
  // Find the shown modal window with the highest priority if any.
  TuiWindowBase* modal = nullptr;
  for (TuiWindowBase* window : windows_)
    if (window->shown_ && window->is_modal() && (!modal || *window->modal_priority_ >= *modal->modal_priority_))
      modal = window;

  TuiWindowBase* const overlay = modal && modal->placement_ == TuiWindowPlacement::Overlay ? modal : nullptr;
  if (overlay != visible_overlay_ || (overlay && !(overlay->outer_rectangle_ == visible_overlay_rectangle_)))
  {
    // Whatever the previous overlay covered must be shown again, unless the new overlay covers it.
    if (visible_overlay_)
      expose(visible_overlay_rectangle_);
    visible_overlay_ = overlay;
    if (overlay)
    {
      visible_overlay_rectangle_ = overlay->outer_rectangle_;
      // A suspended overlay might have been covered by something staged after it was visible last.
      overlay->needs_touch_ = true;
      need_frame();
    }
  }

  TuiWindowBase* const focus = modal ? modal : (default_focus_ && default_focus_->shown_ ? default_focus_ : nullptr);
  if (focus != focused_window_)
  {
    // Cache the found focused window in focused_window_.
    TuiWindowBase* const previous = std::exchange(focused_window_, focus);
    if (previous)
      previous->focus_changed(false);
    if (focus)
    {
      focus->focus_changed(true);
      // The terminal cursor is placed by staging the focused window (see stage_frame).
      focus->needs_stage_ = true;
      need_frame();
    }
  }
}

void TuiWindowManager::expose(terminal::Rectangle const& area)
{
  for (TuiWindowBase* window : windows_)
    if (window->shown_ && window->placement_ != TuiWindowPlacement::Overlay && window->outer_rectangle_.intersects(area))
      window->needs_touch_ = true;
  need_frame();
}

bool TuiWindowManager::has_pending_work() const
{
  // A window that was not placed yet can only make progress by rendering (see the stage lambda in stage_frame),
  // and a window in a column without area is not laid out at all.
  return std::ranges::any_of(windows_, [this](TuiWindowBase const* window) {
    return is_visible(*window) && !(window->column_ && columns_[*window->column_].area.empty()) &&
           (window->content_dirty_ || (!window->outer_rectangle_.empty() && (window->needs_stage_ || window->needs_touch_)));
  });
}

TuiWindowBase* TuiWindowManager::window_at(terminal::Position pos) const
{
  for (TuiWindowBase* window : windows_ | std::views::reverse)
    if (is_visible(*window) && window->outer_rectangle_.contains(pos))
      return window;
  return nullptr;
}

TuiInputOutcome TuiWindowManager::dispatch(InputEvent const& event)
{
  using Key = terminal::Key;
  TuiWindowBase* target = nullptr;
  switch (event.key)
  {
    case Key::MouseWheelUp:
    case Key::MouseWheelDown:
      target = visible_overlay_;
      if (!target)
        target = wheel_target_ && is_visible(*wheel_target_) ? wheel_target_ : nullptr;
      if (!target)
        if (auto const pos = mouse_position(event))
          target = window_at(*pos);
      break;
    case Key::MouseLeftPress:
    case Key::MouseLeftClick:
    case Key::MouseLeftDrag:
    case Key::MouseLeftRelease:
    case Key::MousePointerCancel:
      // A modal overlay also receives the mouse events outside of it, so that they do not reach the windows below.
      target = visible_overlay_;
      if (!target)
        if (auto const pos = mouse_position(event))
          target = window_at(*pos);
      break;
    default:
      return focused_window_ ? focused_window_->handle_key(event) : TuiInputOutcome::Pass;
  }
  if (!target)
    return TuiInputOutcome::Pass;
  return target->handle_mouse(event, local_position(*target, mouse_position(event)));
}

void TuiWindowManager::stage_frame()
{
  in_frame_ = true;

  // Phase 1: lay out the columns, then render the other windows whose content is dirty.
  for (Column& column : columns_)
    layout_column(column);
  for (TuiWindowBase* window : windows_)
    if (!window->column_ && window->content_dirty_ && is_visible(*window))
    {
      window->content_dirty_ = false;
      window->render();
      window->needs_stage_ = true;
    }

  // Phase 2: stage in z-order. The focused window is staged last, even if nothing changed in it, because ncurses takes the
  // position of the terminal cursor (and whether to leave it alone) from the last window that was staged.
  // Returns true iff `window` was staged.
  auto stage = [](TuiWindowBase& window) {
    // A window that was not placed yet (for example a TuiWindowPad before its first render) has nothing to stage; keep its flags.
    if (window.outer_rectangle_.empty())
      return false;
    if (window.needs_touch_)
    {
      window.needs_touch_ = false;
      window.touch();
      window.needs_stage_ = true;
    }
    if (!window.needs_stage_)
      return false;
    window.needs_stage_ = false;
    window.stage();
    return true;
  };
  std::vector<TuiWindowBase*> staging_order;
  for (TuiWindowBase* window : windows_)
    if (window != focused_window_ && is_visible(*window))
      staging_order.push_back(window);
  if (focused_window_ && is_visible(*focused_window_))
  {
    focused_window_->needs_stage_ = true;
    staging_order.push_back(focused_window_);
  }
  for (auto window = staging_order.begin(); window != staging_order.end(); ++window)
  {
    if (!stage(**window))
      continue;
    // Staging overwrote the virtual screen in the area of this window: a window staged after it that overlaps it
    // must be copied entirely, otherwise the shared cells that were not touched in it would show this window.
    for (auto later = std::next(window); later != staging_order.end(); ++later)
      if ((*later)->outer_rectangle_.intersects((*window)->outer_rectangle_))
        (*later)->needs_touch_ = true;
  }

  in_frame_ = false;
  // Work that was requested while painting (for example by a render() that marked another window) needs another frame.
  if (has_pending_work())
    need_frame();
}

bool TuiWindowManager::paint_frame()
{
  stage_frame();

  // Phase 3: update the terminal. A cursor that must disappear is hidden before the update and a cursor that must appear
  // is shown after it, so that it is never seen moving over the screen while ncurses draws.
  terminal::Context& terminal_context = core::Application::instance().terminal_context();
  // A cursor_visibility of 0 configures a TUI without a visible cursor.
  bool const cursor_visible = config::cursor_visibility != 0 && focused_window_ && focused_window_->shows_cursor();
  bool const visibility_changes = cursor_visible_ != cursor_visible;
  cursor_visible_ = cursor_visible;
  if (visibility_changes && !cursor_visible)
    terminal_context.set_cursor_visible(false);
  terminal_context.doupdate();
  if (visibility_changes && cursor_visible)
    terminal_context.set_cursor_visible(true);
  bool succeeded = true;
  for (TuiWindowBase* window : windows_)
    if (is_visible(*window) && !window->write_direct_output())
      succeeded = false;
  return succeeded;
}

} // namespace ava::tui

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

// Return `pos` relative to the top-left of `window`, or nothing if `pos` is empty or outside of `window`.
std::optional<terminal::Position> local_position(TuiWindowBase const& window, std::optional<terminal::Position> pos)
{
  terminal::Rectangle const& rectangle = window.outer_rectangle();
  if (!pos || !rectangle.contains(*pos))
    return std::nullopt;
  return terminal::Position{pos->row() - rectangle.top_left().row(), pos->col() - rectangle.top_left().col()};
}

} // namespace

TuiWindowManager::TuiWindowManager(std::function<void()> request_frame, std::function<void()> relayout)
    : request_frame_(std::move(request_frame)), relayout_(std::move(relayout))
{
}

TuiWindowManager::~TuiWindowManager()
{
  // Destroy every TuiWindowBase registered with this manager before the manager itself: their destructor unregisters them.
  ASSERT(windows_.empty());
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
  if (default_focus_ == &window)
    default_focus_ = nullptr;
  if (wheel_target_ == &window)
    wheel_target_ = nullptr;
  // `window` is being destroyed: it can not be told that it lost the focus anymore.
  if (focused_ == &window)
    focused_ = nullptr;
  if (window.shown_ && window.placement_ != TuiWindowPlacement::Overlay)
    relayout_needed_ = true;
  update_focus_and_overlay();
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

void TuiWindowManager::window_needs_frame(TuiWindowBase const& window)
{
  // A hidden window is painted once it is shown; show() requests a frame then.
  if (window.shown_)
    need_frame();
}

void TuiWindowManager::window_shown_or_hidden(TuiWindowBase& window)
{
  // The other tiled windows must make room for, or take the room of, a tiled window.
  if (window.placement_ != TuiWindowPlacement::Overlay)
    relayout_needed_ = true;
  update_focus_and_overlay();
  need_frame();
}

void TuiWindowManager::window_rectangle_changed()
{
  relayout_needed_ = true;
  // The visible overlay might have moved, exposing what it covered before.
  update_focus_and_overlay();
  need_frame();
}

void TuiWindowManager::need_frame()
{
  // While a frame is being painted, new work is picked up by that frame, or requested at its end (see has_pending_work).
  if (in_frame_ || frame_requested_)
    return;
  frame_requested_ = true;
  if (request_frame_)
    request_frame_();
}

TuiWindowBase* TuiWindowManager::active_modal() const
{
  TuiWindowBase* modal = nullptr;
  for (TuiWindowBase* window : windows_)
    if (window->shown_ && window->is_modal() && (!modal || *window->modal_priority_ >= *modal->modal_priority_))
      modal = window;
  return modal;
}

bool TuiWindowManager::is_visible(TuiWindowBase const& window) const
{
  return window.shown_ && (window.placement_ != TuiWindowPlacement::Overlay || &window == visible_overlay_);
}

void TuiWindowManager::update_focus_and_overlay()
{
  TuiWindowBase* const modal = active_modal();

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
  if (focus != focused_)
  {
    TuiWindowBase* const previous = std::exchange(focused_, focus);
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
  // A window that was not placed yet can only make progress by rendering (see the stage lambda in stage_frame).
  return std::ranges::any_of(windows_, [this](TuiWindowBase const* window) {
    return is_visible(*window) && (window->content_dirty_ || (!window->outer_rectangle_.empty() && (window->needs_stage_ || window->needs_touch_)));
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
      return focused_ ? focused_->handle_key(event) : TuiInputOutcome::Pass;
  }
  if (!target)
    return TuiInputOutcome::Pass;
  return target->handle_mouse(event, local_position(*target, mouse_position(event)));
}

void TuiWindowManager::stage_frame()
{
  in_frame_ = true;

  // Phase 1: render the windows whose content is dirty.
  auto render_dirty_windows = [this]() {
    for (TuiWindowBase* window : windows_)
      if (window->content_dirty_ && is_visible(*window))
      {
        window->content_dirty_ = false;
        window->render();
        window->needs_stage_ = true;
      }
  };
  render_dirty_windows();

  // Phase 2: let the layout respond to windows that changed size (for example the composer) or were shown or hidden.
  // Moves made by relayout_ itself must not trigger another relayout.
  if (relayout_needed_)
  {
    if (relayout_)
      relayout_();
    relayout_needed_ = false;
    // Relayout can make windows dirty (for example by resizing them).
    render_dirty_windows();
  }

  // Phase 3: stage in z-order. The focused window is staged last, even if nothing changed in it, because ncurses takes the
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
    if (window != focused_ && is_visible(*window))
      staging_order.push_back(window);
  if (focused_ && is_visible(*focused_))
  {
    focused_->needs_stage_ = true;
    staging_order.push_back(focused_);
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
  frame_requested_ = false;
  // Work that was requested while painting (for example by a render() that marked another window) needs another frame.
  if (has_pending_work())
    need_frame();
}

void TuiWindowManager::paint_frame()
{
  stage_frame();

  // Phase 4: update the terminal.
  terminal::Context& terminal_context = core::Application::instance().terminal_context();
  terminal_context.doupdate();
  // A cursor_visibility of 0 configures a TUI without a visible cursor.
  bool const cursor_visible = config::cursor_visibility != 0 && focused_ && focused_->shows_cursor();
  if (cursor_visible_ != cursor_visible)
  {
    cursor_visible_ = cursor_visible;
    terminal_context.set_cursor_visible(cursor_visible);
  }
}

} // namespace ava::tui

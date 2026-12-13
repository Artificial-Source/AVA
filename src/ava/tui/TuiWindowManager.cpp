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
#if CW_DEBUG
#include "TuiWindowPad.h"
#endif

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
  {
    // Remove the window from its column and request a relayout of that column.
    columns_[*window.column_].remove(window);
    columns_[*window.column_].request_layout();
  }
  if (default_focus_ == &window)
    default_focus_ = nullptr;
  if (wheel_target_ == &window)
    wheel_target_ = nullptr;
  // `window` is being destroyed: it can not be told that it lost the focus anymore.
  if (focused_window_ == &window)
    focused_window_ = nullptr;
  update_focus_and_overlay();
  // The other windows of its column might move into its place.
  if (window.enabled_ && window.column_)
    need_frame();
}

void TuiWindowManager::set_open(TuiOpenElement elements, bool open)
{
  if (open)
    open_elements_ |= elements;
  else
    open_elements_ &= ~elements;
}

void TuiWindowManager::set_actionable(TuiActionableElement elements, bool actionable)
{
  if (actionable)
    actionable_elements_ |= elements;
  else
    actionable_elements_ &= ~elements;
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
  if (columns_[column].area() == area)
    return;
  columns_[column].set_area(area);
  // The height or width or a column changed.
  columns_[column].request_layout();
  need_frame();
}

// Disabled windows are included: ncurses resized their windows too, and they must be placed again when they are enabled.
void TuiWindowManager::terminal_resized()
{
  for (TuiWindowBase* window : windows_)
  {
    window->force_placement_ = true;
    window->outer_rectangle_valid_ = false;
  }
  for (Column& column : columns_)
    column.request_layout();
  // The windows that are not in a column are placed by stage_frame.
  has_windows_to_place_ = true;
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
  // Add the window to a column and request a relayout of that column.
  columns_[column].add(window);
  columns_[column].request_layout();
  if (window.enabled_)
    need_frame();
}

void TuiWindowManager::window_needs_frame(TuiWindowBase const& window)
{
  // A disabled window is painted once it is enabled; enable() requests a frame then.
  if (window.enabled_)
    need_frame();
}

void TuiWindowManager::window_enable_toggled(TuiWindowBase& window)
{
  // Do not call enable() or disable() while a frame is being painted, for example from a render(): which windows are enabled
  // is decided before the frame (see stage_frame). Enable or disable the window from the code that requests the frame instead.
  ASSERT(!in_frame_);
  // A window that is not in a column and was never placed, or was disabled during a resize of the terminal, is placed by stage_frame.
  if (window.enabled_ && !window.column_ && !window.outer_rectangle_valid_)
    has_windows_to_place_ = true;
  update_focus_and_overlay();
  // The other windows of a column make room for, or take the room of, a window of that column in the next layout.
  if (window.column_)
  {
    // A window was added to or removed from a column (by enabling or disabling it).
    columns_[*window.column_].request_layout();
  }
  need_frame();
}

void TuiWindowManager::window_preferred_height_changed(TuiWindowBase const& window)
{
  // A disabled window is laid out again when it is enabled.
  if (!window.enabled_ || !window.column_)
    return;
  columns_[*window.column_].request_layout();
  need_frame();
}

void TuiWindowManager::window_rectangle_changed()
{
  // The visible overlay might have moved, exposing what it covered before.
  update_focus_and_overlay();
  need_frame();
}

// Called by apply_column_layout.
std::vector<uint32_t> TuiWindowManager::layout_column(Column const& column) const
{
  std::vector<uint32_t> heights(column.number_of_windows(), 0);
  std::vector<bool> too_large(column.number_of_windows(), false);

  // Run over all enabled windows in the column, bottom to top.
  uint32_t available_height = column.area().size().height();
  for (std::size_t i = 0; i < column.number_of_windows(); ++i)
  {
    TuiWindowBase* window = column.window(i);
    if (!window->enabled_)
      continue;
    // If we run out of space then do not show the top window(s).
    if (available_height < window->minimum_height())
    {
      too_large[i] = true;
      // Lets still try to fit any windows above this one (or mark them as squeezed out too).
      continue;
    }
    available_height -= window->minimum_height();
  }

  // Hand out the remaining available_height to each window that is enabled and not squeezed out, starting with the bottom window.
  for (std::size_t i = 0; i < column.number_of_windows(); ++i)
  {
    TuiWindowBase* window = column.window(i);
    if (!window->enabled_ || too_large[i])
      continue;

    // A window must not prefer fewer rows than it needs: make preferred_height() of `window` return at least minimum_height().
    ASSERT(window->preferred_height() >= window->minimum_height());
    // Give window `i` as much as it wants up till available_height.
    uint32_t const extra_height = std::min(available_height, window->preferred_height() - window->minimum_height());
    heights[i] = window->minimum_height() + extra_height;
    available_height -= extra_height;
  }

  return heights;
}

void TuiWindowManager::apply_column_layout(Column& column)
{
  DoutEntering(dc::tui, "TuiWindowManager::apply_column_layout(" << column << ")");

  column.reset_needs_layout();
  std::vector<uint32_t> const heights = layout_column(column);
  terminal::columns_t const width = column.area().size().width();
  terminal::Position const top_left = column.area().top_left();
  uint32_t top_left_row = top_left.row() + column.area().size().height();     // The top row of the window (below the next window to place).
  for (std::size_t i = 0; i < column.number_of_windows(); ++i)
  {
    TuiWindowBase& window = *column.window(i);
    if (!window.enabled_)
      continue;
    // Paranoia check: layout_column never gives the enabled windows of a column more rows than the area of the column has.
    ASSERT(heights[i] <= top_left_row - top_left.row());
    bool const was_squeezed_out = std::exchange(window.squeezed_out_, heights[i] == 0);
    if (window.squeezed_out_)
      continue;
    // Advance top_left_row to the top row of window `i`.
    top_left_row -= heights[i];
    // Calculate the (new) size and position of window `i`.
    terminal::Rectangle const rectangle{{top_left_row, top_left.col()}, {heights[i], width}};
    // Paranoia check: this state only happens between the layout and the render() of that pad in the same frame.
    ASSERT(!(window.force_placement_ && window.outer_rectangle_valid_));
    // If it really changed, move and/or resize the window into place.
    // After a resize of the terminal the real size of the window is unknown: outer_rectangle_ is what it was before that.
    if (!window.outer_rectangle_valid_ || window.outer_rectangle().size() != rectangle.size())
    {
      window.resize_to(rectangle);
#if CW_DEBUG
      TuiWindowPad const* pad = dynamic_cast<TuiWindowPad const*>(&window);
      // resize_to is responsible to resync outer_rectangle_, if needed, and reset this flag.
      ASSERT(!pad || !pad->is_created() || window.outer_rectangle() == window.ncurses_outer_rectangle());
      // However, if pending_rectangle_ is set then the flag wasn't reset yet: then it is needed (and reset) in TuiWindowPad::regenerate.
      ASSERT(!window.force_placement_ || (pad && pad->has_pending_rectangle()));
#endif
    }
    else if (window.outer_rectangle().top_left() != rectangle.top_left())
      window.move_to(rectangle.top_left());
    // move_to and resize_to must call outer_rectangle_changed with the rectangle that they were given;
    // a resize_to that marked the content dirty may leave that to render(), which is called below in the same frame.
    ASSERT(window.outer_rectangle_ == rectangle || window.content_dirty_);
    // A window that was squeezed out was not staged; other windows might have been staged over its area since.
    if (was_squeezed_out)
      window.needs_touch_ = true;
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

bool TuiWindowManager::is_laid_out(TuiWindowBase const& window) const
{
  return window.enabled_ && !window.squeezed_out_ && !(window.column_ && columns_[*window.column_].unknown_area()) &&
         (window.placement_ != TuiWindowPlacement::Overlay || &window == visible_overlay_);
}

bool TuiWindowManager::is_visible(TuiWindowBase const& window) const
{
  return is_laid_out(window) && window.outer_rectangle_valid_;
}

void TuiWindowManager::update_focus_and_overlay()
{
  // Find the enabled modal window with the highest priority if any.
  TuiWindowBase* modal = nullptr;
  for (TuiWindowBase* window : windows_)
    if (window->enabled_ && window->is_modal() && (!modal || *window->modal_priority_ >= *modal->modal_priority_))
      modal = window;

  TuiWindowBase* const overlay = modal && modal->placement_ == TuiWindowPlacement::Overlay ? modal : nullptr;
  // An overlay whose rectangle is not known yet covers nothing that must be exposed later; its rectangle becomes known
  // when it is placed (for example by the first render of a TuiWindowPad), which calls this function again.
  terminal::Rectangle const overlay_rectangle = overlay && overlay->outer_rectangle_valid_ ? overlay->outer_rectangle() : terminal::Rectangle{};
  if (overlay != visible_overlay_ || (overlay && !(overlay_rectangle == visible_overlay_rectangle_)))
  {
    // Whatever the previous overlay covered must be shown again, unless the new overlay covers it.
    if (visible_overlay_)
      expose(visible_overlay_rectangle_);
    visible_overlay_ = overlay;
    if (overlay)
    {
      visible_overlay_rectangle_ = overlay_rectangle;
      // A suspended overlay might have been covered by something staged after it was visible last.
      overlay->needs_touch_ = true;
      need_frame();
    }
  }

  TuiWindowBase* const focus = modal ? modal : (default_focus_ && default_focus_->enabled_ ? default_focus_ : nullptr);
  if (focus != focused_window_)
  {
    // Cache the found focused window in focused_window_.
    TuiWindowBase* const previous = std::exchange(focused_window_, focus);
    if (previous)
      previous->focus_changed(false);
    if (focus)
    {
      focus->focus_changed(true);
      // The terminal cursor must move to the window that got the focus (see paint_frame).
      need_frame();
    }
  }
}

// A window that is laid out but not visible yet is skipped: its rectangle is not known, but the frame that makes it
// visible draws all of it anyway (TuiWindow::resize_to creates new ncurses windows; TuiWindowPad::regenerate a new pad
// and border). A squeezed-out window is not on the screen; it is touched when it gets rows again (see apply_column_layout).
void TuiWindowManager::expose(terminal::Rectangle const& area)
{
  for (TuiWindowBase* window : windows_)
    if (window->placement_ != TuiWindowPlacement::Overlay && is_visible(*window) && window->outer_rectangle().intersects(area))
      window->needs_touch_ = true;
  need_frame();
}

bool TuiWindowManager::has_pending_work() const
{
  // A column without area is not laid out at all.
  if (std::ranges::any_of(columns_, [](Column const& column) { return column.needs_layout(); }))
    return true;
  // A window whose rectangle is not known yet can only make progress by rendering (a TuiWindowPad is placed by its
  // first render), it can not be staged.
  return std::ranges::any_of(windows_, [this](TuiWindowBase const* window) {
    return (is_laid_out(*window) && window->content_dirty_) || (is_visible(*window) && (window->needs_stage_ || window->needs_touch_));
  });
}

TuiWindowBase* TuiWindowManager::window_at(terminal::Position pos) const
{
  for (TuiWindowBase* window : windows_ | std::views::reverse)
    if (is_visible(*window) && window->outer_rectangle().contains(pos))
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

  // Phase 1: place the windows that are not in a column and need it (see TuiWindowBase::place_in_terminal: give the window
  // the rectangle that it would get if it was enabled for the first time in a terminal of the current size), lay out the
  // columns that need it, then render the windows whose content is dirty.
  if (std::exchange(has_windows_to_place_, false))
    for (TuiWindowBase* window : windows_)
      // Test enabled_, not is_laid_out: an overlay that is suspended by a modal window with a higher priority is placed too,
      // so that it has its rectangle as soon as that window is disabled. A disabled window is placed in the first frame after
      // it is enabled (see window_enable_toggled).
      if (window->enabled_ && !window->column_ && !window->outer_rectangle_valid_)
        window->place_in_terminal();

  // A column without area is not laid out: its windows are not visible.
  // A render() can change the preferred height of a window in a column (see TuiWindowBase::preferred_height_changed);
  // lay out and render again so that this frame already shows the result. A window that renders the same content at the
  // same width keeps its preferred height, therefore this normally ends after the second round. If work is left after
  // the last round, it is done in the next frame (see has_pending_work).
  constexpr int max_layout_rounds = 3;
  for (int round = 0; round < max_layout_rounds; ++round)
  {
    for (Column& column : columns_)
      if (column.needs_layout())
        apply_column_layout(column);
    // A window whose rectangle is not known yet is rendered too: a TuiWindowPad is placed by its render().
    for (TuiWindowBase* window : windows_)
      if (window->content_dirty_ && is_laid_out(*window))
      {
        window->content_dirty_ = false;
        window->render();
        window->needs_stage_ = true;
      }
    if (std::ranges::none_of(columns_, [](Column const& column) { return column.needs_layout(); }))
      break;
  }

  // Phase 2: stage in z-order.

  // Returns true iff `window` was staged.
  auto stage = [](TuiWindowBase& window) {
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
  // A window whose rectangle is not known (for example a TuiWindowPad that was not placed yet) is not staged; its flags are kept.
  std::vector<TuiWindowBase*> staging_order;
  for (TuiWindowBase* window : windows_)
    if (is_visible(*window))
      staging_order.push_back(window);
  for (auto window = staging_order.begin(); window != staging_order.end(); ++window)
  {
    if (!stage(**window))
      continue;
    // Staging overwrote the virtual screen in the area of this window: a window staged after it that overlaps it
    // must be copied entirely, otherwise the shared cells that were not touched in it would show this window.
    for (auto later = std::next(window); later != staging_order.end(); ++later)
      if ((*later)->outer_rectangle().intersects((*window)->outer_rectangle()))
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
  // No window sets the cursor of the virtual screen while it is staged (they all have leaveok set),
  // so put it at the cursor of the window with the keyboard focus now.
  if (AI_LIKELY(cursor_visible))
    focused_window_->stage_cursor();
  else
    terminal::Context::setsyx();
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

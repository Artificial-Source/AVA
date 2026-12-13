#include "sys.h"
#include "TuiWindowBase.h"
#include "TuiWindowManager.h"

namespace ava::tui {

TuiWindowBase::TuiWindowBase(TuiWindowManager& manager, TuiWindowPlacement placement, std::optional<int> modal_priority)
    : manager_(manager), placement_(placement), modal_priority_(modal_priority)
{
  manager_.add(*this);
}

TuiWindowBase::~TuiWindowBase()
{
  manager_.remove(*this);
}

terminal::columns_t TuiWindowBase::calculate_width(terminal::Dimension UNUSED_ARG(terminal_size)) const
{
  // A window that is not in a column must calculate its own rectangle: override calculate_width and calculate_top_left.
  ASSERT(false);
  return 0;
}

terminal::Position TuiWindowBase::calculate_top_left(terminal::Dimension UNUSED_ARG(terminal_size), terminal::Dimension UNUSED_ARG(window_size)) const
{
  // A window that overrides calculate_width must also override calculate_top_left.
  ASSERT(false);
  return {};
}

void TuiWindowBase::outer_rectangle_changed(terminal::Rectangle outer_rectangle)
{
  if (outer_rectangle_valid_ && outer_rectangle == outer_rectangle_)
    return;
  outer_rectangle_ = outer_rectangle;
  outer_rectangle_valid_ = true;
  manager_.window_rectangle_changed();
}

bool TuiWindowBase::has_focus() const
{
  return manager_.focused_window() == this;
}

void TuiWindowBase::mark_content_dirty()
{
  content_dirty_ = true;
  manager_.window_needs_frame(*this);
}

void TuiWindowBase::mark_needs_stage()
{
  needs_stage_ = true;
  manager_.window_needs_frame(*this);
}

void TuiWindowBase::preferred_height_changed()
{
  manager_.window_preferred_height_changed(*this);
}

void TuiWindowBase::enable()
{
  if (enabled_)
    return;
  enabled_ = true;
  // Whatever was staged at our place in the meantime must be overwritten.
  needs_touch_ = true;
  manager_.window_enable_toggled(*this);
}

void TuiWindowBase::disable()
{
  if (!enabled_)
    return;
  enabled_ = false;
  manager_.window_enable_toggled(*this);
}

} // namespace ava::tui

// Connects TranscriptScrollbar to the window that draws it.
#include "sys.h"
#include "TranscriptScrollbar.h"
#include "TuiWindowBase.h"
#include "runtime_state_internal.h"

namespace ava::tui {

TranscriptScrollbar::TranscriptScrollbar(RuntimePresentationState& presentation, TuiWindowBase& window) : presentation_(presentation), window_(window)
{
}

void TranscriptScrollbar::update()
{
  // The paint stage derives the position of the scrollbar from the scroll offset that TranscriptView publishes
  // while preparing a frame; all that is needed here is that such a frame is painted.
  window_.mark_content_dirty();
}

void TranscriptScrollbar::show()
{
  presentation_.publish_position_indicator(true);
  window_.mark_content_dirty();
}

void TranscriptScrollbar::hide()
{
  presentation_.publish_position_indicator(false);
  window_.mark_content_dirty();
}

} // namespace ava::tui

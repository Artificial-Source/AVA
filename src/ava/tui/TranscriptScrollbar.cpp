// Connects TranscriptScrollbar to the paint stage of RuntimeRenderer.
#include "sys.h"
#include "TranscriptScrollbar.h"
#include "runtime_render_internal.h"
#include "runtime_state_internal.h"

namespace ava::tui {

TranscriptScrollbar::TranscriptScrollbar(RuntimePresentationState& presentation, FrameScheduler& frame_scheduler)
    : presentation_(presentation), frame_scheduler_(frame_scheduler)
{
}

void TranscriptScrollbar::update()
{
  // The paint stage derives the position of the scrollbar from the scroll offset that TranscriptView publishes
  // while preparing a frame; all that is needed here is that such a frame is painted.
  frame_scheduler_.request(FrameRenderKind::Full, FrameScheduler::Clock::now());
}

void TranscriptScrollbar::show()
{
  presentation_.publish_position_indicator(true);
  frame_scheduler_.request(FrameRenderKind::Full, FrameScheduler::Clock::now());
}

void TranscriptScrollbar::hide()
{
  presentation_.publish_position_indicator(false);
  frame_scheduler_.request(FrameRenderKind::Full, FrameScheduler::Clock::now());
}

} // namespace ava::tui

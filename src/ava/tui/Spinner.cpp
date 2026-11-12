// Updates the spinner phase on timer ticks; TuiSession paints the requested frame later.
#include "sys.h"
#include "Spinner.h"
#include "composer_internal.h"

#include <utility>
#include "debug.h"

namespace ava::tui {

Spinner::Spinner(TuiTimeoutHandler const& tui_timeout_handler, std::function<void(std::size_t)> publish_frame)
    : publish_frame_(std::move(publish_frame))
#if 0
      ,
      timer_(tui_timeout_handler.create_timer(*this, &Spinner::tick))
#endif
{
  // Supply a live presentation member binding; an empty callback cannot publish animation frames.
  ASSERT(publish_frame_);
}

void Spinner::start(std::size_t current_frame)
{
  frame_ = current_frame;
#if 0
  if (publish_frame_)
    timer_.arm_every(detail::kProcessingIndicatorFrameDelay);
#endif
}

void Spinner::stop()
{
#if 0
  timer_.disarm();
#endif
}

bool Spinner::active()
{
#if 0
  return timer_.armed();
#endif
  return false;
}

void Spinner::tick(TuiTimeoutHandler::Clock::time_point)
{
  ++frame_;
#if 0
  publish_frame_(frame_);
#endif
}

} // namespace ava::tui

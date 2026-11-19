// Updates the spinner phase on timer ticks; TuiSession paints the requested frame later.
#include "sys.h"
#include "Spinner.h"
#include "composer_internal.h"

#include <utility>
#include "debug.h"

namespace ava::tui {

Spinner::Spinner(std::function<void(std::size_t)> publish_frame)
    : publish_frame_(std::move(publish_frame)),
      timer_([this]() { tick(); })
{
  // Supply a live presentation member binding; an empty callback cannot publish animation frames.
  ASSERT(publish_frame_);
}

void Spinner::start(std::size_t current_frame)
{
  frame_ = current_frame;
  // Start a periodic timer that calls `tick` every kProcessingIndicatorFrameDelay.
  timer_.start(detail::kProcessingIndicatorFrameDelay, true);
}

void Spinner::stop()
{
  // Outside the callback of timer_ this makes the timer idle at once; from within publish_frame_ it becomes idle when that returns.
  timer_.stop();
}

void Spinner::tick()
{
  ++frame_;
  publish_frame_(frame_);
}

} // namespace ava::tui

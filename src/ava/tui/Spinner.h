// Updates the displayed animation phase through a timer; rendering stays in the
// session's paint stage rather than running inside a timer callback.
#pragma once

#include "TuiTimeoutHandler.h"
#include "ava/debug/print_members_on.h"

#include <cstddef>
#include <functional>

namespace ava::tui {

// ActiveRun owns this TUI-thread animation state and its timer.
// All calls and destruction run on the TUI thread; do not destroy a Spinner from its publish_frame_.
// The implicit destructor stops the timer before releasing publish_frame_.
// `stop` stops the animation but keeps the timer available for another start.
// The Spinner does not track whether it was started: the owner must know whether it called `start` or `stop` last.
//
// The Spinner only advances the animation phase; whether the indicator is visible at all is decided by the owner.
class Spinner
{
 public:
  // Construct a Spinner that, if started, calls `publish_frame` at regular intervals.
  // `publish_frame` must be nonempty and only update display data or request a frame;
  // it must not paint, poll input, run session control checks, wait or dispatch timers recursively.
  Spinner(std::function<void(std::size_t)> publish_frame);
  // Not copyable or movable: one spinner owns the animation and its timer borrows this address.
  Spinner(Spinner const&) = delete;
  Spinner& operator=(Spinner const&) = delete;
  Spinner(Spinner&&) = delete;
  Spinner& operator=(Spinner&&) = delete;

  // TUI thread, while stopped: continue the animation from current_frame.
  //
  // Every kProcessingIndicatorFrameDelay the next phase is passed to publish_frame_, starting with current_frame + 1
  // one interval from now.
  void start(std::size_t current_frame);
  // TUI thread: stop advancing the phase; frame_ keeps its last value.
  //
  // The indicator stays visible (frozen): hiding it is up to the owner.
  // May be called from publish_frame_.
  void stop();

  AVA_DEBUG_PRINT_MEMBERS_ON

 private:
  // Called by timer_ on the TUI thread, every kProcessingIndicatorFrameDelay while the spinner is started:
  // advance one phase and pass it to publish_frame_.
  //
  // A late tick still advances a single phase: after a stall the animation continues where it was, without skipping phases.
  void tick();

  // Constructor-installed binding, invoked only by TUI timer ticks. Its borrowed
  // presentation target outlives this owner; the timer is removed first.
  std::function<void(std::size_t)> publish_frame_;
  // TUI-thread phase seeded by start and incremented by tick; the consumer maps
  // this running counter to a glyph, so stopping preserves the current animation.
  std::size_t frame_ = 0;
  // Periodic timer that calls `tick`, owned by the TUI thread. Declared last, so that it is destroyed first:
  // its destructor stops it and waits until the TUI thread is done with it, before frame_ and publish_frame_ are released.
  TuiTimer timer_;
};

} // namespace ava::tui

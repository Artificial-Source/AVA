#include "sys.h"
#include "TuiTimeoutHandler.h"
#include "utils/sorted_vector_insert.h"

#include <optional>
#include <thread>
#include <utility>
#include "utils/at_scope_end.h"
#include "debug.h"

namespace ava::tui {

//static
TuiTimeoutHandler* TuiTimeoutHandler::s_instance = nullptr;

TuiTimeoutHandler::TuiTimeoutHandler()
{
  // There can only be one TuiTimeoutHandler at a time: timers find it through instance().
  // Destroy the previous TuiFrontEnd (or test fixture) before constructing another one.
  ASSERT(s_instance == nullptr);
  s_instance = this;
}

TuiTimeoutHandler::~TuiTimeoutHandler()
{
#if CW_DEBUG
  // Do not destroy the TuiTimeoutHandler from a timer callback.
  ASSERT(!inside_expire_);
#endif
  // Timers that are still running never expire anymore. Mark them as stopped, so that stopping
  // or destroying them later does not use this object.
  stop();
  s_instance = nullptr;
}

std::optional<TuiTimeoutHandler::Clock::time_point> TuiTimeoutHandler::expire(Clock::time_point now)
{
#if CW_DEBUG
  // Do not call expire from a timer callback; start a timer with a zero interval to get called in the next turn of the loop instead.
  ASSERT(!inside_expire_);
  inside_expire_ = true;
  auto&& reset_inside_expire = at_scope_end([this]() { inside_expire_ = false; });
#endif

  // Take the expired timers out one at a time, because every callback can start, stop and destroy any other timer.
  // This ends: a timer that a callback starts expires after now, unless the clock did not advance since now was taken.
  for (;;)
  {
    TuiTimer* timer;
    std::optional<TuiTimer::callback_ts::wat> opt_callback_w;
    {
      running_timers_ts::wat running_timers_w(running_timers_);

      // The first timer to expire, if it expired.
      timer = running_timers_w->next_expired(now);
      if (!timer)                       // No timer, or timer didn't expire yet?
        return running_timers_w->record_sleep();

      // This timer expired.
      //
      // This is where is decided whether the callback is called: under the lock, so that the timer
      // can not be stopped and started again between taking it out and calling its callback.
      // A periodic timer is moved to its next period before calling its callback.
      if (timer->expire({}, opt_callback_w))
        running_timers_w->next_period(timer, now);
    }
    if (opt_callback_w != std::nullopt)
    {
      // From here until the callback returned, `stop` must not lock the callback of timer again (see TuiRunningTimers::stop_all).
      active_timer_ = timer;
      // Leave the callback state after the callback returned, also when it throws: the exception then propagates
      // out of `expire`, with timer in the same state as after a normal return.
      auto&& leave_callback = at_scope_end([this, timer, &opt_callback_w]() {
        // The callback returned.
        active_timer_ = nullptr;
        // `not_running` writes the current state, that was used to determine if we're running, into this variable.
        timer::State state;
        bool removed = false;
        do
        {
          if (timer->not_running({}, state).is_true() &&              // Definitely not running.
              !removed)
          {
            running_timers_ts::wat{running_timers_}->remove(timer);
            removed = true;
          }
          // We're now leaving the `inside_callback` state and must return to either `idle`, `running_oneshot` or `running_periodic`.
        }
        while (!timer->leave({}, state)); // Note: this fails at most once: when the owner thread called `stop` and the state
                                          // suddenly became callback_must_idle. Then the timer went from running to
                                          // (definitely) not running, and `removed` is still false.
        // Unlock the callback. This must be the last access to timer: the owner thread may destroy it as soon as it obtained this lock.
        timer->reset_callback_w_ptr({});
        opt_callback_w.reset();
      });
      // Do the callback with timer->callback_ locked, but without holding a lock on running_timers_.
#if CW_DEBUG
      // Let the destructor, wait_until_idle and start(interval, callback) of timer assert instead of deadlocking when called from fn.
      TuiTimer::set_calling_callback_of({}, timer);
      auto&& reset_calling_callback_of = at_scope_end([]() { TuiTimer::set_calling_callback_of({}, nullptr); });
#endif
      (*opt_callback_w)->fn();
    }
  }
}

std::optional<TuiTimeoutHandler::Clock::time_point> TuiTimeoutHandler::next_deadline()
{
  return running_timers_ts::wat(running_timers_)->record_sleep();
}

void TuiTimeoutHandler::add_to_running_timers(utils::Badge<TuiTimer>, TuiTimer* timer, Clock::duration interval, Clock::time_point now) /*threadsafe-*/ const
{
  // Notify after releasing the lock; an inert token does nothing.
  TuiWakeup wakeup = running_timers_ts::wat{running_timers_}->add(timer, interval, now);
  wakeup.notify();
}

} // namespace ava::tui

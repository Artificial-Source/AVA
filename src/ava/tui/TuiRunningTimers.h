#pragma once

#include "TuiTimer.h"
#include "TuiWakeup.h"

#include <algorithm>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace ava::tui {

// TuiRunningTimers
//
// The running timers of TuiTimeoutHandler, each with the time point at which it expires, sorted by that time point.
// TuiTimeoutHandler keeps this object behind a mutex; every member function is called while holding that lock.
//
// The expiration points and intervals are stored here, and not in the timers, so that they can be used while holding
// that lock without locking anything else: the TUI thread locks the callback of a timer for as long as it is calling it,
// and needs this lock while doing so.
//
class TuiRunningTimers
{
 public:
  using Clock = TuiTimer::Clock;

  // A running timer, the time point at which it expires, and the interval that it was last started with.
  struct Entry
  {
    Clock::time_point expiration_point{};
    // The interval passed to the most recent TuiTimer::start; a periodic timer uses it to compute the expiration point of its next period.
    Clock::duration interval{};
    TuiTimer* timer{};

    AVA_DEBUG_PRINT_MEMBERS_ON
  };

 private:
  // The running timers, sorted by expiration point; timers with the same expiration point are kept in the order that they were added.
  // A timer whose callback is being called stays here, with the expiration point that just passed, until
  // that callback returns, unless the callback (or a periodic timer) gave it a new expiration point.
  std::vector<Entry> timers_;
  Clock::time_point sleeping_until_ = Clock::time_point::max();
  bool stopped_ = false;
  // Set by attach; created from timer_started_event in TuiFrontEnd::run.
  TuiWakeup wakeup_;

  // Return the time point that lies interval after now, without overflowing.
  //
  // An interval that is zero or negative gives now, and a time point that is too far away
  // to be represented gives the last one that can be.
  static Clock::time_point expiration_point_after(Clock::duration interval, Clock::time_point now);

  // Let the entry at timer_iter, which must point into timers_, expire at expiration_point, keeping timers_ sorted.
  void move_entry(std::vector<Entry>::iterator timer_iter, Clock::time_point expiration_point);

 public:
  TuiRunningTimers() = default;

  // Record the calling thread as the TUI thread, and wakeup as the way to wake it up when another thread adds a timer that expires earlier.
  void attach(TuiWakeup wakeup);

  // Add timer, which may not be here already, with interval, to expire interval after now.
  //
  // Returns the wakeup that the caller must notify, after releasing the lock, or an inert one when the TUI thread does not need waking up.
  // After `stop_all` the timer is not added but marked as terminating, as `stop_all` does with the timers that it removes,
  // and nothing needs waking up.
  TuiWakeup add(TuiTimer* timer, Clock::duration interval, Clock::time_point now);

  // Remove timer, which must be here, unless `stop_all` removed it already.
  void remove(TuiTimer const* timer);

  // Give timer, which must be here, the new interval, and let it expire interval after now instead.
  void reschedule(TuiTimer const* timer, Clock::duration interval, Clock::time_point now);

  // Move timer, which must be here, to its next period: let it expire its interval after now.
  void next_period(TuiTimer const* timer, Clock::time_point now);

  // Return the time point at which timer expires, or nothing when timer is not here.
  [[nodiscard]] std::optional<Clock::time_point> expiration_point_of(TuiTimer const* timer) const;

  // Return the first timer to expire if it expired at now, or nullptr when no timer expired.
  //
  // Cheap: only looks at the first timer.
  [[nodiscard]] TuiTimer* next_expired(Clock::time_point now) const;

  // Record, and return, the earliest expiration point as the deadline that the TUI thread sleeps until, or nothing when no timer is running.
  std::optional<Clock::time_point> record_sleep();

  // Unless this is the TUI thread, set wakeup to the wakeup of the TUI thread and forget the deadline that it sleeps until.
  void set_wakeup_if_required(TuiWakeup& wakeup);

  // Remove every timer and refuse to add timers from now on. Every timer except active_timer is marked as terminating,
  // as if TuiTimer::stop was called on it and returned true.
  //
  // Called by the TUI thread, possibly from a timer callback. active_timer is the timer whose callback TuiTimeoutHandler::expire
  // is calling, or nullptr when no callback is being called. That timer is only stopped, as its callback may do:
  // it becomes idle when the callback returns, and `add` marks it as terminating when it is started again.
  void stop_all(TuiTimer const* active_timer);

  AVA_DEBUG_PRINT_MEMBERS_ON
};

} // namespace ava::tui

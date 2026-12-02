#pragma once

#include "TuiTimer.h"
#include "TuiWakeup.h"
#include "TuiRunningTimers.h"
#include "threadsafe/threadsafe.h"
#include "utils/Badge.h"

#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include "debug.h"

namespace ava::tui {

// TuiTimeoutHandler
//
// Keeps the running TuiTimer's sorted by expiration point and, on the TUI thread, calls the callbacks of those that expired.
// See TuiTimer for how to use a timer, and docs/engineering/tui-architecture.md for the event loop.
//
// There is at most one TuiTimeoutHandler at a time, a member of TuiFrontEnd, which timers find through `instance`.
// TuiFrontEnd::run calls `expire` at the start of every turn of its loop; that calls the callbacks of the timers
// that expired and returns until when the loop may sleep.
//
// This class uses `const` on member functions to mean thread-safe: any thread may call the member functions that
// are marked /*threadsafe-*/ const. The non-const member functions may only be called by the TUI thread
// (see TuiFrontEnd::is_tui_thread).
// Once `attach` was called, starting a timer on another thread wakes the TUI thread when needed.
//
// A running timer is only pointed to: ~TuiTimer stops it, and waits until the TUI thread is done with it, before it disappears.
//
class TuiTimeoutHandler
{
 public:
  // Use the monotonic clock of the timers throughout, so that wall-clock changes cannot reschedule work.
  using Clock = TuiTimer::Clock;

 private:
  using running_timers_ts = threadsafe::Unlocked<TuiRunningTimers, threadsafe::policy::Primitive<std::mutex>>;

  // The one TuiTimeoutHandler, or nullptr when there is none.
  // Set by the constructor and reset by the destructor; see `instance`.
  static TuiTimeoutHandler* s_instance;

  //---------------------------------------------------------------------------
  // These members may be accessed by any thread.

  // The running timers and their bookkeeping.
  // Mutable because it is thread-safe. Callbacks are called without holding its lock,
  // so that they may start, stop and destroy timers.
  mutable running_timers_ts running_timers_;

  //---------------------------------------------------------------------------
  // These members may only be accessed by the TUI thread.

  // The timer whose callback `expire` is calling, or nullptr when no callback is being called.
  // Passed to TuiRunningTimers::stop_all, so that `stop` can be called from that callback: `expire` holds the lock on its callback.
  TuiTimer const* active_timer_ = nullptr;

#if CW_DEBUG
  // True while `expire` is running, including the callbacks that it calls; used to reject recursive calls.
  bool inside_expire_ = false;
#endif

 public:
  // Create the one TuiTimeoutHandler, without running timers. This may happen before the TUI thread exists.
  //
  // From now on `instance` returns this object and timers can be started.
  TuiTimeoutHandler();

  // Stop every timer that is still running, as `stop` does; their callbacks are never called.
  //
  // Must not be called while `expire` is running, or while another thread is starting or stopping a timer:
  // end every thread that uses timers first. Timers may be destroyed later, but not started anymore.
  ~TuiTimeoutHandler();

  // Not copyable or movable: `instance` and the timers refer to this object by address.
  TuiTimeoutHandler(TuiTimeoutHandler const&) = delete;
  TuiTimeoutHandler& operator=(TuiTimeoutHandler const&) = delete;
  TuiTimeoutHandler(TuiTimeoutHandler&&) = delete;
  TuiTimeoutHandler& operator=(TuiTimeoutHandler&&) = delete;

  // Return the one TuiTimeoutHandler.
  //
  // Any thread may call this between the construction and the destruction of that object; no lock is involved,
  // because the /*threadsafe-*/ const member functions of the returned object are thread-safe by themselves
  // and its other member functions are only called by the TUI thread.
  static TuiTimeoutHandler& instance()
  {
    // Construct the TuiTimeoutHandler (a member of TuiFrontEnd) before using timers,
    // and stop using timers before it is destroyed.
    ASSERT(s_instance != nullptr);
    return *s_instance;
  }

  //===========================================================================
  // The member functions below may only be called by the TUI thread.
  // Therefore they must be non-const: otherwise they become publicly accessible through TuiFrontEnd::timeout_handler().

  // Let timers that other threads start wake the TUI thread through wakeup.
  //
  // Call this before the TUI thread starts calling `expire`; calling it again replaces the wakeup.
  // Before this call, or after attaching an empty wakeup, starting a timer on another thread wakes nothing.
  void attach(TuiWakeup wakeup) { running_timers_ts::wat{running_timers_}->attach(std::move(wakeup)); }

  // Stop every running timer, as if TuiTimer::stop was called on each of them and returned true: no callback is called anymore.
  //
  // From now on `expire` and `next_deadline` return nothing, starting a timer leaves it stopped, and nothing
  // wakes the TUI thread for a timer anymore. This can not be undone. Calling it again has no effect.
  // May be called from a timer callback. That timer is stopped as if its callback called TuiTimer::stop, which returns false
  // there: it becomes idle when its callback returns, and `start` leaves it stopped from then on.
  void stop() { running_timers_ts::wat{running_timers_}->stop_all(active_timer_); }

  // Call the callbacks of all timers that expired at now, earliest first, then return until when the caller may
  // sleep: the earliest expiration point of the timers that are still running, or nothing when no timer is running.
  //
  // Call this at the start of every turn of the event loop, and sleep at most until the returned time point.
  // When that lies in the past (a callback started a timer with an interval of zero) then poll for events without
  // sleeping, and call this again.
  // When nothing expired this takes the lock once and only looks at the first running timer.
  //
  // May not be called recursively, from a callback. The callbacks are called one at a time, without holding
  // the lock on the running timers, and may start, stop and destroy timers; a timer that was stopped in time is not called.
  // A periodic timer is moved to its next period, interval after now, before its callback is called.
  // A callback may throw: the timer is then left as after a normal return, and the exception propagates out of this
  // function. Timers that expired too but were not called yet are called by the next call.
  std::optional<Clock::time_point> expire(Clock::time_point now);

  // Return the earliest expiration point of the running timers, or nothing when no timer is running, without calling anything.
  //
  // Like `expire`, this records the returned time point as the deadline that the TUI thread is about to sleep until:
  // call it instead of using the return value of `expire` when timers might have been started on the TUI thread since.
  // Cheap: it only looks at the first running timer.
  [[nodiscard]] std::optional<Clock::time_point> next_deadline();

  // End of TUI-thread-only functions.
  //===========================================================================

  //===========================================================================
  // The member functions below can only be called by TuiTimer.

  // Add timer, which must not be running, with interval to the running timers, to expire interval after now.
  //
  // Called by TuiTimer::start. Wakes the TUI thread when this is called on another thread and the expiration point
  // lies before the deadline that the TUI thread sleeps until.
  // After `stop` the timer is not added but marked as stopped instead.
  void add_to_running_timers(utils::Badge<TuiTimer>, TuiTimer* timer, Clock::duration interval, Clock::time_point now) /*threadsafe-*/ const;

  // Give timer, which is in the running timers, the new interval, and let it expire interval after now instead.
  //
  // Called by TuiTimer::start when the callback of timer restarts it. Never wakes the TUI thread: that is calling the callback.
  void reschedule_running_timer(utils::Badge<TuiTimer>, TuiTimer const* timer, Clock::duration interval, Clock::time_point now) /*threadsafe-*/ const
  {
    running_timers_ts::wat{running_timers_}->reschedule(timer, interval, now);
  }

  // Return the time point at which timer expires, or nothing when it is not in the running timers.
  //
  // Called by TuiTimer::get_expiration_point.
  [[nodiscard]] std::optional<Clock::time_point> running_timer_expiration_point(utils::Badge<TuiTimer>, TuiTimer const* timer) /*threadsafe-*/ const
  {
    return running_timers_ts::crat{running_timers_}->expiration_point_of(timer);
  }

  // Remove timer from the running timers; it must be there, unless `stop` removed it already.
  //
  // Called by TuiTimer::stop after it changed the state of timer from running to idle.
  // Never wakes the TUI thread: a removed timer at most causes one wakeup in which nothing expired.
  void remove_from_running_timers(utils::Badge<TuiTimer>, TuiTimer const* timer) /*threadsafe-*/ const
  {
    running_timers_ts::wat{running_timers_}->remove(timer);
  }

  // End of TuiTimer-only functions.
  //===========================================================================

  AVA_DEBUG_PRINT_MEMBERS_ON
};

} // namespace ava::tui

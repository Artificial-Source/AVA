#pragma once

#include "TuiTimer.h"
#include "TuiTimerHandle.h"                     // Only needed by users that were not ported to TuiTimer yet.
#include "TuiWakeup.h"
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
// are marked /*threadsafe-*/ const. The non-const member functions may only be called by the TUI thread,
// which is the thread that called `attach`.
// Once `attach` was called, starting a timer on another thread wakes the TUI thread when needed.
//
// A running timer is only pointed to: its owner keeps it alive for as long as it is running (see ~TuiTimer).
//
class TuiTimeoutHandler
{
 public:
  // Use the monotonic clock of the timers throughout, so that wall-clock changes cannot reschedule work.
  using Clock = TuiTimer::Clock;

 private:
  // All state that is protected by the mutex of timers_ts.
  struct Timers
  {
    // Sorts the running timers by expiration point, and timers that expire at the same time in the order in which
    // they were started. The sequence number also makes every key unique.
    using key_type = std::pair<Clock::time_point, std::uint64_t>;

    // The running timers, the one that expires first in front.
    //
    // `push` adds a timer; it is removed again by whichever comes first: `expire` (in order to call its callback),
    // `cancel` or `stop`. A timer is in here if and only if its state is `running`, apart from the moment
    // in which TuiTimer::stop already changed that state but did not call `cancel` yet.
    // Hence none of these pointers dangles: a TuiTimer can not be destroyed without leaving the running state first,
    // and its destructor does not return before `cancel` did, or before `expire` finished using it.
    std::map<key_type, TuiTimer*> running;
    // The sequence number for the next timer that is started. It can not overflow in practice.
    std::uint64_t next_sequence = 0;
    // Until when the TUI thread sleeps, as far as starting timers on other threads is concerned:
    // a timer that expires before this must wake the TUI thread.
    // Clock::time_point::max() means "without deadline", which is also the initial value.
    // Clock::time_point::min() means that waking it is pointless: it is already being woken, or `stop` was called.
    Clock::time_point sleeping_until = Clock::time_point::max();
    // The TUI thread, as recorded by `attach`. Starting a timer on the TUI thread never needs to wake it.
    std::thread::id tui_thread;
    // Wakes the TUI thread; inert until `attach`.
    TuiWakeup wakeup;
    // Set by `stop`: no timer is added to `running` anymore.
    bool stopped = false;

    // Return true when a timer that the current thread just started, to expire at expiration_point, must wake the TUI thread.
    //
    // Returning true sets sleeping_until to Clock::time_point::min(), so that timers that are started later do not wake it again.
    [[nodiscard]] bool must_wake_for(Clock::time_point expiration_point);

    // Return the earliest expiration point of the running timers, or nothing when no timer is running,
    // and record it as the deadline that the TUI thread is about to sleep until.
    std::optional<Clock::time_point> record_sleep() noexcept;

    AVA_DEBUG_PRINT_MEMBERS_ON
  };

  using timers_ts = threadsafe::Unlocked<Timers, threadsafe::policy::Primitive<std::mutex>>;

  // The one TuiTimeoutHandler, or nullptr when there is none.
  // Set by the constructor and reset by the destructor; see `instance`.
  static TuiTimeoutHandler* s_instance;

  //---------------------------------------------------------------------------
  // These members may be accessed by any thread.

  // The running timers and their bookkeeping.
  // Mutable because it is thread-safe. Callbacks are called without holding its lock,
  // so that they may start, stop and destroy timers.
  mutable timers_ts timers_;

  //---------------------------------------------------------------------------
  // These members may only be accessed by the TUI thread.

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
  // end every thread that uses timers first. Timers that are not running may be destroyed later.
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

  // Let timers that other threads start wake the TUI thread through wakeup, and record the calling thread as the TUI thread.
  //
  // Call this once, before the TUI thread starts calling `expire`.
  // Before this call, starting a timer on another thread wakes nothing.
  void attach(TuiWakeup wakeup);

  // Stop every running timer, as if TuiTimer::stop was called on each of them and returned true: no callback is called anymore.
  //
  // From now on `expire` and `next_deadline` return nothing, starting a timer leaves it stopped, and nothing
  // wakes the TUI thread for a timer anymore. This can not be undone. Calling it again has no effect.
  // May be called from a timer callback.
  void stop() noexcept;

  // Call the callbacks of all timers that expired at now, earliest first, then return until when the caller may
  // sleep: the earliest expiration point of the timers that are still running, or nothing when no timer is running.
  //
  // Call this at the start of every turn of the event loop, and sleep at most until the returned time point.
  // When that lies in the past (a callback started a timer with an interval of zero) then poll for events without
  // sleeping, and call this again.
  // When nothing expired this takes the lock once and only looks at the first running timer.
  //
  // May not be called recursively, from a callback. The callbacks are called one at a time, without holding
  // the lock, and may start, stop and destroy timers; a timer that was stopped in time is not called.
  // An exception thrown by a callback propagates; timers that expired but were not called yet then stay running.
  std::optional<Clock::time_point> expire(Clock::time_point now);

  // Return the earliest expiration point of the running timers, or nothing when no timer is running, without calling anything.
  //
  // Like `expire`, this records the returned time point as the deadline that the TUI thread is about to sleep until:
  // call it instead of using the return value of `expire` when timers might have been started on the TUI thread since.
  // Cheap: it only looks at the first running timer.
  [[nodiscard]] std::optional<Clock::time_point> next_deadline() noexcept;

  // End of TUI-thread-only functions.
  //===========================================================================

  //===========================================================================
  // The member functions below can only be called by TuiTimer.

  // Add timer, which must not be running, to the running timers, to expire at expiration_point.
  //
  // Called by TuiTimer::start. Wakes the TUI thread when this is called on another thread and expiration_point
  // lies before the deadline that the TUI thread sleeps until.
  // After `stop` the timer is not added but marked as stopped instead.
  // When this throws (out of memory) the timer was not started.
  void push(utils::Badge<TuiTimer>, TuiTimer& timer, Clock::time_point expiration_point) /*threadsafe-*/ const;

  // Remove timer from the running timers, if it is still there.
  //
  // Called by TuiTimer::stop after it changed the state of timer from running to stopped.
  // Never wakes the TUI thread: a removed timer at most causes one wakeup in which nothing expired.
  void cancel(utils::Badge<TuiTimer>, TuiTimer const& timer) /*threadsafe-*/ const noexcept;

  // End of TuiTimer-only functions.
  //===========================================================================

  AVA_DEBUG_PRINT_MEMBERS_ON
};

#if 0
// Fragments of the previous implementation, which kept TuiTimer objects by ID and handed out TuiTimerHandle's.
// Kept for reference until every user is ported.

    using by_id_type = std::map<TuiTimerId, TuiTimer>;

    // All timers, with entries created and removed through TuiTimerHandle handles.
    by_id_type by_id;
    // The deadline of every armed timer in by_id, earliest first.
    // Every change of a deadline in by_id must be followed by a call to reindex.
    std::set<std::pair<Clock::time_point, TuiTimerId>> by_deadline;
    // Until when the TUI thread sleeps, as far as arming timers on other threads is concerned:
    // an armed deadline before this must wake the TUI thread.
    // Clock::time_point::max() means "without deadline", which is also the initial value.
    // Clock::time_point::min() means that waking it is pointless: it is already being woken, or `stop` was called.
    Clock::time_point sleeping_until = Clock::time_point::max();
    // The TUI thread, as recorded by `attach`. Arming a timer on the TUI thread never needs to wake it.
    std::thread::id tui_thread;

    // Update by_deadline after the deadline of timer, an entry of by_id, changed from old_deadline.
    //
    // When by_deadline can not be updated, timer is disarmed before the exception propagates,
    // so that by_id and by_deadline always agree.
    void reindex(by_id_type::iterator timer, std::optional<Clock::time_point> old_deadline);

    // Return true when a timer that was just armed for deadline on the current thread must wake the TUI thread.
    //
    // Returning true sets sleeping_until to Clock::time_point::min(), so that later arms do not wake it again.
    [[nodiscard]] bool must_wake_for(Clock::time_point deadline);

    // Return the earliest armed deadline, or nothing when no timer is armed, and record it as the
    // deadline that the TUI thread is about to sleep until.
    std::optional<Clock::time_point> record_sleep() noexcept;

  // Assigns increasing IDs and rejects exhaustion to avoid confusing a
  // removed timer or dispatch snapshot with a later timer. Mutable because it is thread-safe.
  mutable std::atomic<TuiTimerId> next_timer_id_{1};

#if CW_DEBUG
  // TUI thread holds this through `expire`, including callbacks; rejects recursive
  // dispatch and is cleared on both normal return and exception propagation.
  bool inside_expire_ = false;
#endif

  // Set by `stop`; from then on there are no more deadlines and no timer runs.
  bool stopping_ = false;

  // Thread-safe: register an initially disarmed member callback of target and return the handle that owns it.
  //
  // target must stay at this address until the timer is removed and any executing callback returns.
  // Callbacks run on the TUI thread. They may update feature state or request a frame, but must not
  // paint, poll input, run session control checks, recursively dispatch timers or wait.
  template <typename Target>
  [[nodiscard]] TuiTimerHandle create_timer(Target& target, void (Target::*callback)(Clock::time_point)) const
  {
    return register_timer(std::bind_front(callback, &target));
  }

  // Return the earliest deadline, or nothing when no timer is armed or after `stop`, without running anything.
  //
  // Like `expire`, this records the returned deadline as the one the TUI thread is about to sleep until:
  // call it instead of using the return value of `expire` when timers might have been armed since.
  // Cheap: it does not search the timers.
  [[nodiscard]] std::optional<Clock::time_point> next_deadline() noexcept;

  // Return true when a timer is due at now, without running anything.
  //
  // Thread-safe, but only meaningful on the TUI thread. Cheap: it does not search the timers.
  [[nodiscard]] bool has_due_work(Clock::time_point now = Clock::now()) noexcept;

 private:
  // Handles alone may mutate timers by ID; feature clients use their handles.
  friend class TuiTimerHandle;
  // Store a nonempty callback under a never-reused ID and return its only handle responsible for removing it.
  // Targets stay alive until removal and any active call returns.
  [[nodiscard]] TuiTimerHandle register_timer(TuiTimer::Callback callback) /*threadsafe-*/ const;
  // Remove the ID when its handle dies; copied callbacks already executing
  // are unaffected, so their targets must survive until the invocation returns.
  void remove_timer(TuiTimerId timer_id) /*threadsafe-*/ const noexcept;
  // Distinguish an armed deadline from a disarmed or removed timer.
  [[nodiscard]] bool timer_armed(TuiTimerId timer_id) /*threadsafe-*/ const noexcept;
  // Disarm an existing ID and invalidate its pending dispatch snapshot;
  // retain the timer so the same handle can arm it again.
  //
  // Never wakes the TUI thread: a removed deadline at most causes a wakeup in which nothing is due.
  void disarm_timer(TuiTimerId timer_id) /*threadsafe-*/ const noexcept;

  // The arm functions below wake the TUI thread when they are called on another thread
  // and the new deadline lies before the deadline that the TUI thread sleeps until.

  // Apply arm to the timer of timer_id, if it still exists, keep the deadline index in sync and wake the TUI thread if needed.
  template <typename Arm>
  void arm_timer(TuiTimerId timer_id, Arm&& arm) /*threadsafe-*/ const;
  // Replace an existing ID's schedule with one absolute deadline;
  // invalidate an older dispatch snapshot without invoking a callback here.
  void arm_timer_at(TuiTimerId timer_id, Clock::time_point deadline) /*threadsafe-*/ const;
  // Arm one shot relative to now, clamping nonpositive delay to now
  // and overflow to the last representable deadline; missing IDs are ignored.
  void arm_timer_after(TuiTimerId timer_id, Clock::duration delay, Clock::time_point now) /*threadsafe-*/ const;
  // Replace an existing schedule with positive-interval repetition;
  // the first tick follows now and missed ticks will be coalesced during dispatch.
  void arm_timer_every(TuiTimerId timer_id, Clock::duration interval, Clock::time_point now) /*threadsafe-*/ const;
#endif

} // namespace ava::tui

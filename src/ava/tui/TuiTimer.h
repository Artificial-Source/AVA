// A one-shot timer whose callback is called by the TUI thread; TuiTimeoutHandler keeps the running ones.
#pragma once

#include "utils/Badge.h"
#include "utils/FuzzyBool.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <iosfwd>
#include <mutex>
#include "debug.h"

namespace ava::tui {

class TuiTimeoutHandler;

// TuiTimer
//
// A one-shot timer: `start` it with an interval and the TUI thread calls its callback once,
// after that interval has passed, unless the timer is stopped first.
//
// The API, and the way it is made thread-safe (an atomic state plus a mutex that is held while
// the callback is being called), follow threadpool::Timer.
// TuiTimeoutHandler takes the role of threadpool::RunningTimers.
//
// Usage:
//
//   TuiTimer timer([this]() { timed_out(); });         // Or default construct it and pass the callback to `start`.
//   ...
//   timer.start(std::chrono::milliseconds(250));
//   // The timer is running now: do not access it anymore until its callback is called.
//   ...
//   // Except that it may be stopped before that happens:
//   if (timer.stop())
//   {
//     // The callback was not called and will not be called: the timer is not running anymore.
//   }
//
// A timer is "running" from the moment that `start` added it to the running timers of TuiTimeoutHandler
// until either the TUI thread takes it out again in order to call its callback, or it is stopped; whichever
// happens first. Hence for every `start` the callback is called at most once, and never after `stop` returned true.
//
// What is allowed, and when:
//
// * Any thread may construct, start, stop and destroy a timer.
//   A timer is neither copyable nor movable: TuiTimeoutHandler points to it while it is running.
//
// * `stop` and `has_expired` are thread-safe: any thread may call them at any time during the lifetime of the timer.
//   The other member functions are not: only one thread at a time may be calling any of those on the same timer.
//   The TUI thread that is calling the callback only counts as such a thread when the callback itself
//   calls one of those member functions of its timer.
//
// * `start` may only be called on a timer that is not running: one that was never started, for which
//   `stop` returned true, or whose callback was called (even if that call did not return yet).
//   While a timer is running, call nothing but `stop` and `has_expired`.
//
// * `stop` returns true when it prevented the callback: the timer is no longer running and can be
//   started again or destroyed.
//   It returns false when there was nothing to prevent because the timer was not running.
//   In that case, if it was started before, its callback was called already or is being called right now;
//   call `wait_for_possible_expire_to_finish` to be sure that it returned.
//
// * The callback is called by the TUI thread, from TuiTimeoutHandler::expire at the start of a turn of the
//   event loop in TuiFrontEnd::run. It is never called before the interval has passed, but it can be late.
//   It must be short, must not wait for anything and must not call TuiTimeoutHandler::expire.
//   The timer is no longer running when its callback is called. The callback of a timer may
//     - restart that timer with `start(interval)`,
//     - call its `get_expiration_point`, `has_expired` (returns WasFalse) and `stop` (returns false),
//     - construct, start, stop and destroy other timers.
//   It may not
//     - destroy that timer,
//     - call its `start(interval, callback)`, `release_callback` or `wait_for_possible_expire_to_finish`.
//   Each of those waits until the callback returned, hence would wait forever.
//
// * For the same reason `start(interval, callback)`, `release_callback`, `wait_for_possible_expire_to_finish`
//   and the destructor block while the callback is being called. Do not call them while holding a lock
//   that the callback locks too.
//
// * When the callback restarts its timer, then other threads can no longer tell what `stop` returning false
//   means: the callback may be about to start the timer again. Let such a callback test a flag of your own
//   before it restarts the timer when another thread has to be able to stop it.
//   Likewise, never let both the callback and another thread start the same timer.
//
// * The destructor stops the timer and waits for a callback that is being called to return, so a timer
//   can be destroyed at any moment without the TUI thread using it afterwards. As for any object,
//   no other thread may be calling a member function of the timer while it is being destroyed.
//   The destructor protects only the timer itself. A timer that is a member of an object is destroyed while that
//   object is already being destroyed, which the callback might still be using. Therefore, before
//   destroying what the callback uses, call `stop`, and `wait_for_possible_expire_to_finish` if that returned false.
//
// * Starting a timer, and stopping a running one, use TuiTimeoutHandler::instance(), which must exist.
//   TuiTimeoutHandler::stop, and the destruction of the TuiTimeoutHandler, stop every running timer as if
//   `stop` was called on it and returned true. From then on `start` leaves a timer stopped; its callback is never called.
//   A timer that is not running may outlive the TuiTimeoutHandler.
//
class TuiTimer
{
 public:
  // The monotonic clock that every timer uses, so that wall-clock changes cannot reschedule them.
  using Clock = std::chrono::steady_clock;

  // What TuiTimeoutHandler has to do with an expired timer; returned by `expired_start`.
  enum class ExpiredStart
  {
    call_expire,        // Remove the timer from the running timers, release the lock and call `expire`.
    was_stopped,        // `stop` was first: remove the timer from the running timers and do not use it anymore.
    try_again           // Another thread holds calling_expire_ for a moment: leave the timer where it is and try again.
  };

 private:
  // What became of the most recent `start`.
  //
  // The changes of state, and what guards them:
  //
  //   never_started, expiring, expired, stopped --> running    TuiTimeoutHandler::push, called by `start`.
  //   never_started, expiring, expired          --> stopped    TuiTimeoutHandler::push, after TuiTimeoutHandler::stop.
  //   running                                   --> expiring   `expired_start`, on the TUI thread.
  //   expiring                                  --> expired    `expire`, on the TUI thread, when the callback returned.
  //   running                                   --> stopped    `stop` on any thread, or TuiTimeoutHandler::stop.
  //
  // Whoever changes `running` into something else first, the TUI thread or `stop`, decides whether or
  // not the callback is called. All changes except `expiring --> expired` and the one made by `stop` happen while
  // holding the lock of TuiTimeoutHandler. The TUI thread also holds calling_expire_ from before `running --> expiring`
  // until after `expiring --> expired`.
  //
  // Lock order: calling_expire_ is locked before the lock of TuiTimeoutHandler (a callback that starts or stops a timer).
  // The TUI thread, that needs them in the opposite order to take an expired timer out, therefore only tries to lock calling_expire_.
  enum class State : int
  {
    never_started,      // `start` was not called yet.
    running,            // In the running timers of TuiTimeoutHandler.
    expiring,           // The TUI thread took it out of the running timers and is calling, or about to call, the callback.
    expired,            // The callback was called and returned.
    stopped             // The callback was prevented.
  };

  // Atomic, because `stop` and `has_expired` read and change it without holding any lock.
  std::atomic<State> state_{State::never_started};

  // Together with expiration_point_ the key of this timer in the running timers of TuiTimeoutHandler.
  // Both are only written by `set_running`, and read by TuiTimeoutHandler::cancel, under the lock of TuiTimeoutHandler.
  // Meaningless before the first `start`.
  std::uint64_t sequence_ = 0;

  // The time point at which the most recent `start` expires.
  Clock::time_point expiration_point_{};

  // The function that `expire` calls. Only changed while holding calling_expire_.
  std::function<void()> callback_;

  // Locked by the TUI thread for as long as it is using this timer in order to call the callback:
  // from `expired_start` until the end of `expire`.
  // Everything that must not happen during that time, like destroying the timer or replacing the callback, locks it too,
  // but never for longer than a moment and never while waiting for something else.
  std::mutex calling_expire_;

#if CW_DEBUG
  // The timer whose callback the current thread is calling, if any.
  // Used to catch calls that would wait for that callback to return from within that callback.
  static thread_local TuiTimer const* s_calling_callback_of;
#endif

 public:
  // Construct a timer that is not running and has no callback yet; pass that to `start`.
  TuiTimer() = default;

  // Construct a timer that is not running, with the callback that `start(interval)` is going to use.
  explicit TuiTimer(std::function<void()> callback);

  // Stop the timer if it is running and wait until its callback, if that is being called, returned.
  //
  // May not be called from the callback of this timer. See the class comment for what else to consider.
  ~TuiTimer();

  // Not copyable or movable: TuiTimeoutHandler points to a running timer, and a mutex can not be moved.
  TuiTimer(TuiTimer const&) = delete;
  TuiTimer& operator=(TuiTimer const&) = delete;
  TuiTimer(TuiTimer&&) = delete;
  TuiTimer& operator=(TuiTimer&&) = delete;

  // Start the timer, to expire after interval, using the callback that it already has.
  //
  // The timer may not be running, and must have a callback.
  // An interval that is zero or negative makes the timer expire at the next turn of the event loop of the TUI thread.
  // Starting a timer on another thread than the TUI thread wakes the TUI thread up when needed.
  // After TuiTimeoutHandler::stop the timer is not started but left stopped, as if `stop` returned true.
  void start(Clock::duration interval);

  // Start the timer, to expire after interval, after first replacing its callback with callback.
  //
  // As `start(interval)`, except that this waits for a still being called callback to return before replacing it:
  // do not call this from the callback of this timer.
  void start(Clock::duration interval, std::function<void()> callback);

  // Stop the timer if it is still running.
  //
  // Returns true if the callback was prevented from being called: it was not called since the timer was last started
  // and will not be called anymore. Calling this again then also returns true, until the timer is started again.
  // Returns false if the timer was not running: it was never started, or its callback was called or is being called.
  // Thread-safe.
  bool stop() noexcept;

  // Block until the TUI thread is not, or no longer, calling the callback of this timer.
  //
  // Call this after `stop` returned false, before destroying or changing what the callback uses.
  // It does not stop the timer: unless the callback restarts the timer there is nothing left to stop then.
  // Do not call this from the callback of this timer.
  void wait_for_possible_expire_to_finish();

  // Take the callback out of the timer and return it; destroying the returned object destroys whatever the callback holds.
  //
  // The timer may not be running. This waits for a still being called callback to return:
  // do not call this from the callback of this timer.
  // Afterwards the timer has no callback anymore; pass a new one to `start`.
  [[nodiscard]] std::function<void()> release_callback();

  // Return the current time of the clock that timers use.
  [[nodiscard]] static Clock::time_point now() { return Clock::now(); }

  // Report whether the timer expired since it was last started.
  //
  // Returns True if the callback was called and returned,
  // False if it will not be called, because the timer was stopped in time or never started, and
  // WasFalse if it was not called yet, or did not return yet: that can change at any moment.
  // True and False remain valid until the timer is started again.
  // Thread-safe.
  [[nodiscard]] utils::FuzzyBool has_expired() const;

  // Return the time point at which the timer expires, or expired, as set by the most recent `start`.
  //
  // Only meaningful once the timer was started. Calling this from the callback gives the time at which that
  // callback should have been called.
  [[nodiscard]] Clock::time_point get_expiration_point() const { return expiration_point_; }

  //===========================================================================
  // The member functions below can only be called by TuiTimeoutHandler,
  // and except for `expire` only while it holds the lock on its running timers.

  // Record that the timer was added to the running timers under the key (expiration_point, sequence).
  void set_running(utils::Badge<TuiTimeoutHandler>, Clock::time_point expiration_point, std::uint64_t sequence);

  // Record that the callback of the most recent `start` will not be called.
  //
  // Called for a timer that is in the running timers, when TuiTimeoutHandler removes it without expiring it,
  // and for a timer that is not running, when TuiTimeoutHandler refuses to add it.
  void set_stopped(utils::Badge<TuiTimeoutHandler>);

  // Return true if the timer is in the running timers and was not stopped.
  [[nodiscard]] bool is_running(utils::Badge<TuiTimeoutHandler>) const { return state_.load() == State::running; }

  // Return the sequence number that was passed to `set_running`.
  [[nodiscard]] std::uint64_t sequence(utils::Badge<TuiTimeoutHandler>) const { return sequence_; }

  // Called by the TUI thread when it finds that this timer, which is in the running timers, expired.
  //
  // This is where is decided whether the callback is called; see ExpiredStart for what the caller has to do.
  // After call_expire was returned the timer can not be destroyed, nor can its callback be replaced, until `expire` returned.
  // Never blocks.
  [[nodiscard]] ExpiredStart expired_start(utils::Badge<TuiTimeoutHandler>);

  // Call the callback. Called by the TUI thread after `expired_start` returned call_expire, without holding any lock.
  //
  // The callback may start this timer again. An exception thrown by the callback propagates.
  // The timer may be destroyed by another thread as soon as this returned, so the caller must not use it afterwards.
  void expire(utils::Badge<TuiTimeoutHandler>);

  // End of the TuiTimeoutHandler-only functions.
  //===========================================================================

  AVA_DEBUG_PRINT_MEMBERS_ON

#ifdef CWDEBUG
  // Print the state of a timer, for print_members.
  friend std::ostream& operator<<(std::ostream& os, std::atomic<State> const& state);
#endif
};

#if 0
// The previous TuiTimer, which TuiTimerHandle and TuiTimeoutHandler used. Kept for reference until every user is ported.

// Stored by value in TuiTimeoutHandler's map.
//
// This class is not thread-safe, and its const members are const in the C++ sense only.
// It is safe anyway because a TuiTimer can only be reached through TuiTimeoutHandler::timers_,
// so every access, from whichever thread, happens under that map's lock.
// Only the callback, invoked by TuiTimeoutHandler::expire, is bound to the TUI thread.
//
// TuiTimerHandle operations update its schedule; the registry snapshots its generation to
// reject work changed by an earlier callback. prepare_dispatch copies the callback
// and advances/disarms the schedule before invocation, so removing a timer
// inside a callback is safe. Callback targets must survive the executing call as
// well as their handle; destroying this record does not destroy borrowed targets.
class TuiTimer
{
 public:
  // Use the same monotonic clock as the registry and public timer handles.
  using Clock = std::chrono::steady_clock;
  // Callback, run on the TUI thread, that updates feature state or requests a frame. It must not
  // paint, poll input, run session control checks, wait or recursively dispatch timers. Its target
  // stays alive until the callback returns.
  using Callback = std::function<void(Clock::time_point)>;

  // Own a nonempty binding in a disarmed record. The binding's borrowed
  // targets must survive removal of this timer and any copied invocation in progress.
  explicit TuiTimer(Callback callback);
  // Read the revision used to reject a stale due-work snapshot; this
  // does not retain the record, so dispatch must look up its ID again before use.
  [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }
  // Copy the current wake deadline; absence means disarmed. Later
  // scheduling changes may invalidate this value, so callers retain no reference.
  [[nodiscard]] std::optional<Clock::time_point> deadline() const noexcept { return deadline_; }
  // Check whether the deadline is due at now without changing the schedule
  // or running the callback; the registry rechecks after earlier callbacks have run.
  [[nodiscard]] bool due(Clock::time_point now) const noexcept;
  // Remove deadline/repetition and advance the generation so a saved
  // due entry cannot fire; preserve the callback so this timer can be armed again.
  void disarm() noexcept;
  // Replace any repeating/one-shot schedule and advance generation.
  // A deadline at or before now becomes eligible on the next dispatch pass.
  void arm_at(Clock::time_point deadline);
  // Arm once relative to now, mapping nonpositive delay to now and
  // overflow to time_point::max; invalidates old dispatch work through arm_at.
  void arm_after(Clock::duration delay, Clock::time_point now);
  // Require a positive interval and replace the schedule, first due
  // after now. Invalidates old work; invalid intervals disarm in nonasserting builds.
  void arm_every(Clock::duration interval, Clock::time_point now);
  // After checking due(now) and the saved generation: copy the binding,
  // advance generation and disarm one shots or advance repeats beyond now. The copy
  // may run after this record is removed, provided its target stays alive through return.
  [[nodiscard]] Callback prepare_dispatch(Clock::time_point now);

  AVA_DEBUG_PRINT_MEMBERS_ON

 private:
  // Binding installed on construction and copied for dispatch. It owns
  // the callable, not the lifetime of create_timer's borrowed target.
  Callback callback_;
  // Scheduling methods set/clear the next eligible time; prepare_dispatch clears
  // one shots or advances repeats before the callback is allowed to mutate the registry.
  std::optional<Clock::time_point> deadline_;
  // Records positive repeat cadence, or zero for one shot/disarmed.
  // Dispatch skips missed periods instead of calling back once per missed tick.
  Clock::duration interval_{};
  // Incremented on every arm/disarm and prepare_dispatch. The registry
  // snapshots (id, generation) before callbacks, then skips entries changed by earlier
  // callbacks; no callback retains a registry iterator across an invocation.
  std::uint64_t generation_ = 0;
};
#endif

} // namespace ava::tui

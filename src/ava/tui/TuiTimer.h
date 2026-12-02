// A one-shot or periodic timer whose callback is called by the TUI thread; TuiTimeoutHandler keeps the running ones.
#pragma once

#include "ava/debug/print_members_on.h"
#include "utils/Badge.h"
#include "utils/FuzzyBool.h"
#include "threadsafe/threadsafe.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <iosfwd>
#include <mutex>
#include <optional>
#include <utility>
#include "debug.h"

namespace ava::tui {
class TuiRunningTimers;

namespace timer {

// The bits that make up the states of a TuiTimer: the seven states listed in TuiTimer, plus Terminating on its own.
// See docs/engineering/TuiTimer-state-machine.dot for the transitions between them.
enum class State : int
{
  Running        = 1 << 0,      // Another expiration/callback is expected.
  MustIdle       = 1 << 1,      // Must become idle when the callback returns.
  Periodic       = 1 << 2,      // Automatically rearm after the callback.
  InsideCallback = 1 << 3,      // Callback in progress (or committed to execute).
  Terminating    = 1 << 4       // TuiTimeoutHandler::stop was called: the timer stays idle, `start` does nothing anymore.
};

constexpr State operator|(State b1, State b2) { return static_cast<State>(std::to_underlying(b1) | std::to_underlying(b2)); }
constexpr State operator&(State b1, State b2) { return static_cast<State>(std::to_underlying(b1) & std::to_underlying(b2)); }
constexpr State operator~(State b) { return static_cast<State>(std::to_underlying(b) ^ 0x1f); }
constexpr bool operator!(State b) { return std::to_underlying(b) == 0; }
constexpr bool operator==(State b1, State b2) { return std::to_underlying(b1) == std::to_underlying(b2); }
constexpr bool operator!=(State b1, State b2) { return std::to_underlying(b1) != std::to_underlying(b2); }

constexpr State& operator|=(State& lhs, State rhs)
{
  lhs = static_cast<State>(std::to_underlying(lhs) | std::to_underlying(rhs));
  return lhs;
}

constexpr State& operator&=(State& lhs, State rhs)
{
  lhs = static_cast<State>(std::to_underlying(lhs) & std::to_underlying(rhs));
  return lhs;
}

constexpr bool is_idle(State state) { return std::to_underlying(state & (State::Running | State::InsideCallback)) == 0; }
constexpr bool is_running(State state) { return (state & State::Running) == State::Running; }
constexpr bool is_periodic(State state) { return (state & State::Periodic) == State::Periodic; }
constexpr bool is_inside_callback(State state) { return (state & State::InsideCallback) == State::InsideCallback; }
constexpr bool is_must_idle(State state) { return state == (State::MustIdle | State::InsideCallback); }
constexpr bool is_terminating(State state) { return state == State::Terminating; }

#ifdef CWDEBUG
// Print the state of a timer, for TuiTimer::print_members.
std::ostream& operator<<(std::ostream& os, std::atomic<State> const& state);
#endif

} // namespace timer

class TuiTimeoutHandler;

// TuiTimer
//
// A timer whose callback is called by the TUI thread. `start` it with an interval and the TUI thread calls
// its callback once that interval has passed, unless the timer is stopped first.
// A periodic timer keeps calling its callback, once every interval, until it is stopped.
//
// Usage:
//
//   TuiTimer timer([this]() { timed_out(); });         // Or default construct it and pass the callback to `start`.
//   ...
//   timer.start(std::chrono::milliseconds(250));       // Or `timer.start(interval, true)` for a periodic timer.
//   ...
//   timer.force_idle();                                // Stop it, and wait for a callback that is being called to return.
//   // The timer is idle: its callback is not being called and will not be called anymore.
//   // It might have been called before, though; let the callback record that when you need to know.
//   timer.start(std::chrono::milliseconds(250));       // So it may be started again.
//
// The threads involved:
//
// * The owner thread constructs, starts, stops and destroys the timer. There is one owner thread at a time;
//   ownership may be passed on to another thread, provided that the two synchronize.
// * The TUI thread calls the callback, from TuiTimeoutHandler::expire at the start of a turn of the event loop
//   in TuiFrontEnd::run. The TUI thread can be the owner thread too.
//
// The states, as far as a user of the class is concerned:
//
// * Running: the callback is going to be called (again), unless the timer is stopped first.
//   A one-shot timer stops running when the TUI thread commits to calling its callback; a periodic timer keeps running.
// * Inside the callback: the TUI thread is calling the callback, or committed to calling it.
//   It holds the lock on the callback during that time.
// * Idle: neither of the above. A timer is idle when it was never started, when `stop` returned true,
//   after `force_idle` returned, or after TuiTimeoutHandler::stop.
//
// What is allowed, and when:
//
// * `stop`, `force_idle`, `wait_until_idle` and `get_expiration_point` are thread-safe:
//   any thread may call them at any time during the lifetime of the timer.
//   The other member functions are for the owner thread, or for the callback as described below.
//
// * The owner thread may only start the timer, or call `release_callback`, while the timer is idle.
//   `force_idle` makes sure that it is, and is cheap when it already is.
//   `start(interval, callback)` is the exception: it first waits for a callback that is being called to return,
//   so it only requires that the timer is not running.
//
// * `stop` returns true when the timer is idle afterwards. It then stays idle until the owner thread starts it again.
//   It returns false when the callback is being called (or is about to be): the timer then becomes idle as soon
//   as the callback returns, even when that callback restarts it. Call `wait_until_idle` to wait for that.
//   `force_idle` does both.
//
// * The callback is never called before the interval has passed, but it can be late. The next period of a periodic
//   timer starts at the turn of the event loop in which it expired, so a periodic timer accumulates that lateness.
//   The callback must be short, must not wait for anything and must not call TuiTimeoutHandler::expire.
//   It may throw: the exception propagates out of TuiTimeoutHandler::expire, with the timer as after a normal return.
//   The callback of a timer may
//     - restart that timer with `start(interval, periodic)`, whether or not it is running, which replaces its
//       interval, periodic flag and expiration point; unless that timer was stopped since the callback was entered,
//       by another thread or by the callback itself: then the timer stays stopped,
//     - call `stop` (returns false) and `get_expiration_point` of that timer,
//     - take its own callback away with `release_callback`, after calling `stop` when the timer is running;
//       see there for what that implies,
//     - construct, start, stop and destroy other timers,
//     - call TuiTimeoutHandler::stop, which stops this timer as if the callback called `stop`.
//   It may not, because each of these waits until the callback returned, hence would wait forever:
//     - destroy that timer,
//     - call its `force_idle`, `wait_until_idle` or `start(interval, callback)`.
//   Debug builds assert on those instead of deadlocking.
//
// * For the same reason the destructor, `force_idle`, `wait_until_idle` and `start(interval, callback)`
//   block while the callback is being called. Do not call them while holding a lock that the callback takes too.
//
// * The destructor stops the timer and waits until the TUI thread is done with it, so the owner thread may destroy
//   a timer at any moment, except from its own callback. As for any object, no other thread may be calling a member
//   function of the timer while it is being destroyed.
//   The destructor protects only the timer itself. A timer that is a member of an object is destroyed after the
//   destructor of that object and the members declared after the timer, which the callback might still be using.
//   Therefore call `force_idle` before destroying what the callback uses.
//
// * Starting a timer, stopping a running one and `get_expiration_point` use TuiTimeoutHandler::instance(), which must exist.
//   TuiTimeoutHandler::stop, also called by the destructor of TuiTimeoutHandler, stops every running timer as if
//   `stop` was called on it and returned true; except the timer whose callback called it, which becomes idle when
//   that callback returns. From then on `start` leaves a timer stopped; its callback is never called anymore.
//   A timer may outlive the TuiTimeoutHandler, but may not be started after it was destroyed.
//
// A timer is neither copyable nor movable: TuiTimeoutHandler points to it while it is running.
//
class TuiTimer
{
 public:
  // The monotonic clock that every timer uses, so that wall-clock changes cannot reschedule them.
  using Clock = std::chrono::steady_clock;

  struct Callback
  {
    // The function that the TUI thread calls when the timer expires.
    //
    // The interval and the expiration point are not stored here but in the running timers of TuiTimeoutHandler:
    // this struct is locked for as long as the callback is being called.
    std::function<void()> fn;

    AVA_DEBUG_PRINT_MEMBERS_ON
  };

  using callback_ts = threadsafe::Unlocked<Callback, threadsafe::policy::Primitive<std::mutex>>;

  // Only these seven states are used, plus State::Terminating once TuiTimeoutHandler::stop was called:
  using State = timer::State;
  static constexpr State idle = static_cast<State>(0);
  static constexpr State running_oneshot  = State::Running;
  static constexpr State running_periodic = State::Running | State::Periodic;
  static constexpr State callback_oneshot          = State::InsideCallback | idle;
  static constexpr State callback_running_oneshot  = State::InsideCallback | running_oneshot;
  static constexpr State callback_running_periodic = State::InsideCallback | running_periodic;
  static constexpr State callback_must_idle        = State::InsideCallback | State::MustIdle;

 private:
  // The state of the timer.
  mutable std::atomic<State> state_{idle};

  // The callback function.
  // The TUI thread holds its lock from deciding to call the callback until after the timer left the callback state;
  // `wait_until_idle` and the destructor wait for that.
  mutable callback_ts callback_;

  // This variable may only be accessed by the tui-thread.
  callback_ts::wat* callback_w_{};      // Points to the `wat` of callback_ while inside the callback.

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

  // Stop the timer if it is running and wait until the TUI thread is done with it.
  //
  // May not be called from the callback of this timer.
  // This does not protect what the callback uses: see the class comment.
  ~TuiTimer();

  // Not copyable or movable: TuiTimeoutHandler points to a running timer, and a mutex can not be moved.
  TuiTimer(TuiTimer const&) = delete;
  TuiTimer& operator=(TuiTimer const&) = delete;
  TuiTimer(TuiTimer&&) = delete;
  TuiTimer& operator=(TuiTimer&&) = delete;

  // Start the timer, as a periodic timer when periodic is true, to expire interval from now, using the callback that it already has.
  //
  // The owner thread may only call this while the timer is idle, and the timer must have a callback.
  // The callback of this timer may call this at any time, to restart the timer with a new interval and periodic flag,
  // unless the timer was stopped since the callback was entered: then this does nothing.
  // An interval that is zero or negative makes a one-shot timer expire at the next turn of the event loop of the TUI thread.
  // A periodic timer needs a positive interval: otherwise it expires again in the same call to TuiTimeoutHandler::expire, forever.
  // Starting a timer on another thread than the TUI thread wakes the TUI thread up when needed.
  // After TuiTimeoutHandler::stop the timer is not started but left stopped, as if `stop` returned true.
  void start(Clock::duration interval, bool periodic = false);

  // Replace the callback with callback, then start the timer as `start(interval, periodic)` does.
  //
  // Waits for a callback that is being called to return before replacing it; the timer may not be running though.
  // Do not call this from the callback of this timer.
  void start(Clock::duration interval, std::function<void()> callback, bool periodic = false);

  // Stop the timer if it is running.
  //
  // Returns true if the timer is idle afterwards: its callback will not be called anymore and is not being called.
  // It stays idle until the owner thread starts it again; calling `stop` again also returns true until then.
  // That does not tell whether the callback was called since the timer was last started: `stop` might have prevented
  // that, or the callback might have returned already.
  // Returns false if the callback is being called (or is about to be): the timer becomes idle when that returns,
  // also when the callback restarts the timer. Call `wait_until_idle` to wait for that.
  // Called from the callback of this timer, this always returns false.
  bool stop() /*threadsafe-*/ const;

  // Block until the TUI thread is not calling the callback of this timer, or is done with it.
  //
  // Call this after `stop` returned false: the timer is idle when this returns.
  // It does not stop the timer: without that, a running timer may call its callback right after this returned.
  // Do not call this from the callback of this timer.
  void wait_until_idle() const;

  // Stop the timer and, if its callback is being called, wait until that returned.
  //
  // Afterwards the timer is idle, so the owner thread may start it again and what the callback uses may be destroyed.
  // Cheap when the timer is idle already. Do not call this from the callback of this timer.
  void force_idle() /*threadsafe-*/ const;

  // Take the callback out of the timer and return it; destroying the returned object destroys whatever the callback holds.
  //
  // The timer must be idle: call `force_idle` first. Afterwards the timer has no callback anymore; pass a new one to `start`.
  // The callback of this timer may call this too, provided that the timer is not running: call `stop` first if it is
  // (periodic, or restarted by the callback).
  // A callback that releases itself may not use its captures anymore after this call, not even when it keeps the
  // returned object alive: std::function may store a small closure inside itself, so that moving it into the
  // returned object moves the closure that is being executed. Copy what is still needed from the captures first.
  [[nodiscard]] std::function<void()> release_callback();

  // Return the current time of the clock that timers use.
  [[nodiscard]] static Clock::time_point now() { return Clock::now(); }

  // Return the time point at which this timer expires, or nothing when it is not running.
  //
  // While the callback of a one-shot timer is being called, this returns the time point at which the timer
  // expired, unless the callback restarted the timer: then it returns the new expiration point.
  // For a periodic timer it returns the expiration point of the next period.
  // Thread-safe, and may be called from the callback of this timer. Takes the lock of the running timers of TuiTimeoutHandler.
  [[nodiscard]] std::optional<Clock::time_point> get_expiration_point() const;

#ifdef CWDEBUG
  // Returns the current state; exclusively for debugging purposes.
  State state_snapshot() const { return state_.load(); }
#endif

  //===========================================================================
  // The member functions below can only be called by TuiTimeoutHandler and TuiRunningTimers, on the TUI thread.
  // `expire` and `terminating` are called while holding the lock on the running timers.

  // Store the current state in state_out, and return whether the timer is running.
  //
  // Only for the TUI thread while the timer is in a callback state (after the callback returned, before `leave`).
  // Returns WasFalse when it is running: the owner thread may stop it at any moment.
  // Returns True when it is not running (callback_oneshot or callback_must_idle): nobody can start it anymore before `leave`.
  utils::FuzzyBool not_running(utils::Badge<TuiTimeoutHandler>, timer::State& state_out) const;

  // Called by the TUI thread, while holding the lock on the running timers, when it finds that this timer,
  // which is in the running timers, expired; locks the callback into opt_callback_w when that must be called.
  //
  // This is where it is decided whether the callback is called: it must be called when opt_callback_w
  // was set, while keeping it locked until the callback returned. Otherwise opt_callback_w is left empty:
  // `stop` was first and the callback should not be called.
  // Returns true when this is a periodic timer whose callback is going to be called:
  // the caller must then move this timer to its next period.
  [[nodiscard]] bool expire(utils::Badge<TuiTimeoutHandler, TuiRunningTimers>, std::optional<callback_ts::wat>& opt_callback_w);

#if CW_DEBUG
  // Record timer as the timer whose callback the current thread is calling, or nullptr when it returned.
  //
  // Only used to catch calls from a callback that would wait for that same callback to return.
  static void set_calling_callback_of(utils::Badge<TuiTimeoutHandler>, TuiTimer const* timer) { s_calling_callback_of = timer; }
#endif

  // Leave the callback state current_state, as returned by `not_running`, after the callback returned.
  //
  // Called while still holding the lock on the callback; that must be released right after this returned true,
  // without touching the timer anymore: the owner thread may destroy it as soon as it obtained that lock.
  // Returns false when the owner thread stopped the timer since current_state was read, and the timer was running then:
  // the caller must then remove the timer from the running timers, and call this again with the new state from `not_running`.
  bool leave(utils::Badge<TuiTimeoutHandler, TuiRunningTimers>, State current_state);

  // Make the timer stay idle: `stop` returns true and `start` does nothing anymore.
  //
  // Called by TuiRunningTimers::stop_all for every timer that it removes, except the one whose callback is being called,
  // and for every timer that is started after that.
  void terminating(utils::Badge<TuiRunningTimers>)
  {
    state_ = State::Terminating;
  }

  void reset_callback_w_ptr(utils::Badge<TuiTimeoutHandler, TuiRunningTimers>)
  {
    callback_w_ = nullptr;
  }

  // End of the TuiTimeoutHandler-only functions.
  //===========================================================================

#ifdef CWDEBUG
  // We have a custom print_members.
  AVA_PRINT_ON_MEMBERS
#endif
};

} // namespace ava::tui

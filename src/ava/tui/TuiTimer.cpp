// Implements the state changes of one TuiTimer; TuiTimeoutHandler decides when a timer expires.
#include "sys.h"
#include "TuiTimeoutHandler.h"
#include "TuiTimer.h"
#include "utils/at_scope_end.h"
#include "utils/to_string.h"
#include "utils/macros.h"

#include <utility>
#include "debug.h"
#ifdef CWDEBUG
#include "cwds/debug_ostream_operators.h"
#endif
#if CW_DEBUG
#include "ava/tui/TuiFrontEnd.h"           // TuiFrontEnd::is_tui_thread()
#endif

namespace ava::tui {
#if CW_DEBUG
namespace terminal {
bool is_tui_thread();
} // namespace terminal
#endif

#if CW_DEBUG
//static
thread_local TuiTimer const* TuiTimer::s_calling_callback_of = nullptr;
#endif

TuiTimer::TuiTimer(std::function<void()> callback) : callback_(std::move(callback))
{
}

TuiTimer::~TuiTimer()
{
  // Do not destroy a timer from its own callback: the destructor waits for that callback to return.
  // Let the callback request the destruction instead, and do that after it returned.
  ASSERT(s_calling_callback_of != this);
  stop();
  // Wait even when `stop` returned true: after calling the callback, the TUI thread makes the timer idle right
  // before it releases the lock on callback_, so `stop` can find the timer idle while that lock is still held.
  // Only after obtaining that lock ourselves does the TUI thread no longer touch this timer (and may it be destroyed).
  wait_until_idle();
}

void TuiTimer::force_idle() /*threadsafe-*/ const
{
  if (!stop())
    wait_until_idle();
}

void TuiTimer::start(Clock::duration interval, bool periodic)
{
#if CW_DEBUG
  bool const is_tui_thread = TuiFrontEnd::is_tui_thread();
#endif
  State current_state = state_.load();
  if (AI_UNLIKELY(is_terminating(current_state)))
    return;
  bool const inside_callback = is_inside_callback(current_state);
  // If `start` is called from the callback then this is the TUI thread and is_inside_callback(current_state) will be true.
  ASSERT(!inside_callback || is_tui_thread);
  bool const must_idle = is_must_idle(current_state);
  // Paranoia check: can only be MustIdle inside the callback.
  ASSERT(!must_idle || inside_callback);
#if CW_DEBUG
  if (!inside_callback)
  {
    // If the timer was default constructed or release_callback was called then pass a callback;
    // use `start(interval, callback, periodic)` the first time the timer is (re)started.
    ASSERT(callback_ts::rat{callback_}->fn);
  }
#endif
  State required_state;
  if (!must_idle)
  {
    do
    {
#if CW_DEBUG
      // Call stop() first: a timer that is running can not be started again
      // (unless this is the TUI thread and we're inside the callback, then it is always allowed to call `start`).
      // If this fails after the `compare_exchange_strong` below returned false, which should only be possible
      // because `!inside_callback && is_running(current_state)` where some other thread just toggled `is_running` to true:
      // only one thread at a time is allowed to call `start`; do not call `start` while another thread can do that too.
      ASSERT(inside_callback || !is_running(current_state));
#endif
      required_state = current_state | State::Running;
      if (periodic)
        required_state |= State::Periodic;
      else
        required_state &= ~State::Periodic;
    }
    while (!state_.compare_exchange_strong(current_state, required_state));
  }

  if (inside_callback)
  {
    // The timer is still in the running timers: it is only removed after the callback returned, if it is not running then.
    // A timer that was stopped while inside the callback (must_idle) is removed then; no need to give it a new interval and expiration point.
    if (!must_idle)
      TuiTimeoutHandler::instance().reschedule_running_timer({}, this, interval, now());
  }
  else
    TuiTimeoutHandler::instance().add_to_running_timers({}, this, interval, now());
}

void TuiTimer::start(Clock::duration interval, std::function<void()> callback, bool periodic)
{
  // Do not replace the callback of a timer from within that callback; use start(interval, periodic) to restart the timer.
  ASSERT(s_calling_callback_of != this);

  callback_ts::wat{callback_}->fn.swap(callback);
  start(interval, periodic);
  // The previous callback is destroyed here, as `callback`, without holding the lock on callback_.
}

bool TuiTimer::stop() /*threadsafe-*/ const
{
  State current_state = state_.load();
  State required_state;
  do
  {
    // If the state is already idle, do nothing.
    if (is_idle(current_state))
      return true;

    required_state = current_state & ~(State::Running | State::Periodic);
    if (is_inside_callback(current_state))
      required_state |= State::MustIdle;
  }
  // Retry when the TUI thread changed the state in the meantime: when it just entered the callback of a periodic timer
  // (callback_running_periodic) then giving up would leave the timer running after the callback returns.
  while (!state_.compare_exchange_weak(current_state, required_state));

  // Paranoia check: these are the only two states that we can end up in, starting from a state that is not idle.
  ASSERT(required_state == idle || required_state == callback_must_idle);
  // state_ was atomically set to the value of required_state.
  bool const timer_is_idle = required_state == idle;
  // If the timer became `idle` then this is not the callback, and the TUI thread does
  // not change the state of an idle timer, therefore the timer will stay idle.
  // If the timer did not become `idle` then it became `callback_must_idle` and we should not
  // remove the timer from running_timers (that must be done when leaving the callback).
  if (timer_is_idle)
  {
    // We were first: the TUI thread will not call the callback anymore. It finds the timer idle if it expired
    // in the meantime, and leaves removing it to us, which we can do once it released the lock on the running timers.
    TuiTimeoutHandler::instance().remove_from_running_timers({}, this);
  }
  return timer_is_idle;
}

std::optional<TuiTimer::Clock::time_point> TuiTimer::get_expiration_point() const
{
  return TuiTimeoutHandler::instance().running_timer_expiration_point({}, this);
}

void TuiTimer::wait_until_idle() const
{
  // Do not wait for the callback of a timer to return from within that callback.
  ASSERT(s_calling_callback_of != this);
  [[maybe_unused]] callback_ts::wat callback_w{callback_};
}

std::function<void()> TuiTimer::release_callback()
{
  // An idle timer stays idle until its owner starts it again; a timer inside its callback stays inside it until the callback
  // returned. Therefore this state tells which of the two cases below applies for the duration of this call.
  State const state = state_.load();
#if CW_DEBUG
  bool const is_tui_thread = TuiFrontEnd::is_tui_thread();

  // A running timer can not have its callback taken away: call `force_idle` first.
  // From the callback of this timer, call `stop` first when the timer is running (periodic, or restarted by the callback).
  ASSERT(is_idle(state) || (is_tui_thread && is_inside_callback(state) && !is_running(state)));
#endif
  std::function<void()> result;
  if (is_idle(state))
  {
    // At most the TUI thread can still hold this lock, for the moment between making
    // the timer idle and releasing the lock after the callback returned.
    callback_ts::wat{callback_}->fn.swap(result);
  }
  else
  {
    // This is the callback of this timer: the TUI thread holds the lock already.
    (*callback_w_)->fn.swap(result);
  }
  return result;
}

utils::FuzzyBool TuiTimer::not_running(utils::Badge<TuiTimeoutHandler>, timer::State& state_out) const
{
  state_out = state_.load();
#if CW_DEBUG
  bool const is_tui_thread = TuiFrontEnd::is_tui_thread();
  // This function should only be called from inside the callback.
  ASSERT(is_tui_thread && is_inside_callback(state_out));
#endif
  return is_running(state_out) ? fuzzy::WasFalse : fuzzy::True;
}

bool TuiTimer::expire(utils::Badge<TuiTimeoutHandler, TuiRunningTimers>, std::optional<callback_ts::wat>& opt_callback_w)
{
  // Lock this before changing the state: a destructor that finds the timer no longer running must
  // subsequently block on this mutex until the callback returned, see TuiTimeoutHandler::expire.
  opt_callback_w.emplace(callback_);
  callback_w_ = opt_callback_w.operator->();

  State current_state = state_.load();
  if (is_running(current_state))
  {
    // Paranoia check: a running timer that is not inside its callback is in one of these two states.
    // It can not have expired by another thread; the only other possible state is `idle`, which isn't running.
    ASSERT(current_state == running_oneshot || current_state == running_periodic);
    // Required state transition.
    State const required_state = is_periodic(current_state) ? callback_running_periodic : callback_oneshot;
    if (state_.compare_exchange_strong(current_state, required_state))
    {
      // The callback is going to be called. A periodic timer continues with its next period.
      return required_state == callback_running_periodic;
    }
  }

  // `stop` was first. That thread waits for the lock on the running timers, which the caller holds, to remove the timer;
  // after that it may destroy the timer. Do not touch the timer anymore after releasing that lock.
  callback_w_ = nullptr;
  opt_callback_w.reset();
  return false;
}

bool TuiTimer::leave(utils::Badge<TuiTimeoutHandler, TuiRunningTimers>, State current_state)
{
  // Note: callback_ is locked while this function is called.
  // Paranoia check: we are still inside the callback.
  ASSERT(is_inside_callback(current_state));
  State const required_state = current_state & ~(State::MustIdle | State::InsideCallback);
  if (!state_.compare_exchange_strong(current_state, required_state))
  {
    // The only reason the compare_exchange fails is when the owner thread called stop; we now must be in the callback_must_idle state.
    ASSERT(current_state == callback_must_idle);
    if (is_running(required_state))
      return false;             // Must first remove this timer from running_timers_.
    state_ = idle;
  }
  // Success.
  return true;
}

#ifdef CWDEBUG
void TuiTimer::print_members(std::ostream& os, char const* prefix) const
{
  LIBCWD_USING_OSTREAM_PRELUDE;
  os << prefix;
  os << "state:" << utils::to_string(state_.load());
}

namespace timer {

std::ostream& operator<<(std::ostream& os, std::atomic<State> const& state)
{
  return os << utils::to_string(state.load());
}

} // namespace timer
#endif

} // namespace ava::tui

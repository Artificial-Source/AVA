// Implements the state changes of one TuiTimer; TuiTimeoutHandler decides when a timer expires.
#include "sys.h"
#include "TuiTimeoutHandler.h"
#include "TuiTimer.h"
#include "utils/at_scope_end.h"

#include <utility>
#include "debug.h"

namespace ava::tui {

namespace {

// Return the time point that lies interval after now, without overflowing.
//
// An interval that is zero or negative gives now, and a time point that is too far away
// to be represented gives the last one that can be.
TuiTimer::Clock::time_point expiration_point_after(TuiTimer::Clock::duration interval)
{
  using Clock = TuiTimer::Clock;
  Clock::time_point const now = TuiTimer::now();
  if (interval <= Clock::duration::zero())
    return now;
  if (now.time_since_epoch() > Clock::duration::max() - interval)
    return Clock::time_point::max();
  return now + interval;
}

} // namespace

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
  for (;;)
  {
    stop();
    // Wait for a callback that is being called to return.
    std::lock_guard<std::mutex> lk(calling_expire_);
    // While holding calling_expire_ the callback is not being called, and it will not be called anymore when the
    // timer is not running either: then the TUI thread no longer knows about this timer.
    // It is still running only when the callback that we just waited for restarted it: stop it again.
    if (state_.load() != State::running)
      break;
  }
}

void TuiTimer::start(Clock::duration interval)
{
  // Call stop() first: a timer that is running can not be started again.
  ASSERT(state_.load() != State::running);
  // Pass a callback to the constructor or to start(interval, callback) before starting a timer.
  ASSERT(callback_);
  TuiTimeoutHandler::instance().push({}, *this, expiration_point_after(interval));
}

void TuiTimer::start(Clock::duration interval, std::function<void()> callback)
{
  // Call stop() first: a timer that is running can not be started again.
  ASSERT(state_.load() != State::running);
  // Do not replace the callback of a timer from within that callback; use start(interval) to restart the timer.
  ASSERT(s_calling_callback_of != this);
  {
    // Wait for a callback that is still being called to return before replacing it.
    std::lock_guard<std::mutex> lk(calling_expire_);
    callback_.swap(callback);
  }
  start(interval);
  // The previous callback is destroyed here, as `callback`, without holding calling_expire_.
}

bool TuiTimer::stop() noexcept
{
  State state = State::running;
  if (state_.compare_exchange_strong(state, State::stopped))
  {
    // We were first: the callback was not called and the TUI thread will not call it anymore, even if it
    // is taking this timer out of the running timers right now. Remove it from there if it is still there.
    TuiTimeoutHandler::instance().cancel({}, *this);
    return true;
  }
  // The timer was not running. It might have been stopped before; in every other case there was nothing to prevent.
  return state == State::stopped;
}

void TuiTimer::wait_for_possible_expire_to_finish()
{
  // Do not wait for the callback of a timer to return from within that callback.
  ASSERT(s_calling_callback_of != this);
  std::lock_guard<std::mutex> lk(calling_expire_);
}

std::function<void()> TuiTimer::release_callback()
{
  // Call stop() first, followed by wait_for_possible_expire_to_finish() if that returned false:
  // the callback of a running timer can not be taken away.
  ASSERT(state_.load() != State::running);
  // No lock: either this is called from the callback itself, on the thread that is calling it, or the caller
  // made sure that the callback is not being called (see the header), in which case nobody else accesses callback_.
  std::function<void()> result;
  result.swap(callback_);
  return result;
}

utils::FuzzyBool TuiTimer::has_expired() const
{
  State const state = state_.load();
  if (state == State::expired)
    return fuzzy::True;
  if (state == State::running || state == State::expiring)
    return fuzzy::WasFalse;
  return fuzzy::False;
}

void TuiTimer::set_running(utils::Badge<TuiTimeoutHandler>, Clock::time_point expiration_point, std::uint64_t sequence)
{
  expiration_point_ = expiration_point;
  sequence_ = sequence;
  // Last: from here on `stop` on another thread may read the key that was just written, under the lock that the caller holds now.
  state_.store(State::running);
}

void TuiTimer::set_stopped(utils::Badge<TuiTimeoutHandler>)
{
  state_.store(State::stopped);
}

TuiTimer::ExpiredStart TuiTimer::expired_start(utils::Badge<TuiTimeoutHandler>)
{
  // Lock this before changing the state: a destructor that finds the timer no longer running must
  // subsequently block on this mutex until `expire` returned.
  // Only try: the caller holds the lock of TuiTimeoutHandler, which everybody else locks after calling_expire_.
  // It fails when another thread is just replacing the callback or is done waiting for it, which takes but a moment.
  if (!calling_expire_.try_lock())
    return ExpiredStart::try_again;
  State state = State::running;
  if (state_.compare_exchange_strong(state, State::expiring))
    return ExpiredStart::call_expire;
  // `stop` was first. That thread may destroy the timer once it obtained the lock of TuiTimeoutHandler, in `cancel`.
  calling_expire_.unlock();
  return ExpiredStart::was_stopped;
}

void TuiTimer::expire(utils::Badge<TuiTimeoutHandler>)
{
  // `expired_start` locked calling_expire_. Unlocking it is the last thing that happens to this timer here,
  // because after that another thread may destroy it.
  std::lock_guard<std::mutex> lk(calling_expire_, std::adopt_lock);
  auto&& callback_returned = at_scope_end([this]() {
    Debug(s_calling_callback_of = nullptr);
    // Unless the callback started the timer again, or that was refused because the TuiTimeoutHandler stopped.
    State state = State::expiring;
    state_.compare_exchange_strong(state, State::expired);
  });
  Debug(s_calling_callback_of = this);
  // `start` asserts that there is a callback and `release_callback` asserts that the timer is not running,
  // so there always is one here; only release builds, which omit those assertions, can get here without it.
  if (callback_)
    callback_();
}

#ifdef CWDEBUG
std::ostream& operator<<(std::ostream& os, std::atomic<TuiTimer::State> const& state)
{
  switch (state.load())
  {
    case TuiTimer::State::never_started:
      return os << "never_started";
    case TuiTimer::State::running:
      return os << "running";
    case TuiTimer::State::expiring:
      return os << "expiring";
    case TuiTimer::State::expired:
      return os << "expired";
    case TuiTimer::State::stopped:
      return os << "stopped";
  }
  return os << "State(" << static_cast<int>(state.load()) << ")";
}
#endif

} // namespace ava::tui

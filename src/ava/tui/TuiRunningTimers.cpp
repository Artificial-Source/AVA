#include "sys.h"
#include "TuiRunningTimers.h"
#include "TuiFrontEnd.h"                // TuiFrontEnd::is_tui_thread.
#include "utils/sorted_vector_insert.h"
#include "utils/macros.h"
#include "debug.h"

namespace ava::tui {

namespace {

// Order entries by expiration point only, so that sorted_vector_insert puts a new entry after the entries with the same expiration point.
bool expires_before(TuiRunningTimers::Entry const& lhs, TuiRunningTimers::Entry const& rhs)
{
  return lhs.expiration_point < rhs.expiration_point;
}

} // namespace

//static
TuiRunningTimers::Clock::time_point TuiRunningTimers::expiration_point_after(Clock::duration interval, Clock::time_point now)
{
  if (AI_UNLIKELY(interval <= Clock::duration::zero()))
    return now;
  if (AI_UNLIKELY(now.time_since_epoch() > Clock::duration::max() - interval))
    return Clock::time_point::max();
  return now + interval;
}

void TuiRunningTimers::attach(TuiWakeup wakeup)
{
  wakeup_ = std::move(wakeup);
}

TuiWakeup TuiRunningTimers::add(TuiTimer* timer, Clock::duration interval, Clock::time_point now)
{
  if (stopped_)
  {
    // Leave the timer stopped instead: stopping it later does not try to remove it, and starting it again does nothing.
    timer->terminating({});
    return {};
  }

  // Should never try to add the same timer twice.
  ASSERT(std::ranges::find(timers_, timer, &Entry::timer) == timers_.end());

  Clock::time_point const expiration_point = expiration_point_after(interval, now);
  utils::sorted_vector_insert(timers_, Entry{expiration_point, interval, timer}, expires_before);

  if (expiration_point < sleeping_until_)
  {
    sleeping_until_ = expiration_point;
    // The TUI thread is awake when it starts a timer itself, and calls `expire` or `next_deadline` before it sleeps again.
    if (!TuiFrontEnd::is_tui_thread())
      return wakeup_;
  }

  return {};
}

void TuiRunningTimers::remove(TuiTimer const* timer)
{
  auto const timer_iter = std::ranges::find(timers_, timer, &Entry::timer);
  if (timer_iter == timers_.end() && stopped_)
  {
    // `stop_all` already removed it: the owner of timer stopped it, but did not get the lock before `stop_all` did.
    return;
  }
  // Only remove a timer that was added and not removed since: call `remove` once for every successful `add`.
  // A second occurrence is impossible because `add` refuses to add a timer that is already present.
  ASSERT(timer_iter != timers_.end() && std::find_if(std::next(timer_iter), timers_.end(), [timer](Entry const& entry) {
           return entry.timer == timer;
         }) == timers_.end());
  timers_.erase(timer_iter);
  record_sleep();
}

void TuiRunningTimers::move_entry(std::vector<Entry>::iterator timer_iter, Clock::time_point expiration_point)
{
  Entry entry = *timer_iter;
  entry.expiration_point = expiration_point;
  timers_.erase(timer_iter);
  // Inserting can not throw (out of memory): the erase above left room for one entry.
  utils::sorted_vector_insert(timers_, entry, expires_before);
}

void TuiRunningTimers::reschedule(TuiTimer const* timer, Clock::duration interval, Clock::time_point now)
{
  auto const timer_iter = std::ranges::find(timers_, timer, &Entry::timer);
  // Only reschedule a timer that is running, or whose callback is being called: one that was added and not removed since.
  ASSERT(timer_iter != timers_.end());
  timer_iter->interval = interval;
  move_entry(timer_iter, expiration_point_after(interval, now));
}

void TuiRunningTimers::next_period(TuiTimer const* timer, Clock::time_point now)
{
  auto const timer_iter = std::ranges::find(timers_, timer, &Entry::timer);
  // Paranoia check: TuiTimeoutHandler::expire calls this for the timer that `next_expired` just returned, without releasing the lock.
  ASSERT(timer_iter != timers_.end());
  move_entry(timer_iter, expiration_point_after(timer_iter->interval, now));
}

std::optional<TuiRunningTimers::Clock::time_point> TuiRunningTimers::expiration_point_of(TuiTimer const* timer) const
{
  auto const timer_iter = std::ranges::find(timers_, timer, &Entry::timer);
  if (timer_iter == timers_.end())
    return std::nullopt;
  return timer_iter->expiration_point;
}

TuiTimer* TuiRunningTimers::next_expired(Clock::time_point now) const
{
  if (timers_.empty() || stopped_ || timers_.front().expiration_point > now)
    return nullptr;

  return timers_.front().timer;
}

std::optional<TuiRunningTimers::Clock::time_point> TuiRunningTimers::record_sleep()
{
  if (timers_.empty() || stopped_)
  {
    sleeping_until_ = Clock::time_point::max();
    return std::nullopt;
  }

  sleeping_until_ = timers_.front().expiration_point;
  return sleeping_until_;
}

void TuiRunningTimers::set_wakeup_if_required(TuiWakeup& wakeup)
{
  // The TUI thread is awake when it starts a timer itself, and calls `expire` or `next_deadline` before it sleeps again.
  if (TuiFrontEnd::is_tui_thread())
    return;

  // The TUI thread will call `expire` after this wakeup, which records a new sleeping_until.
  sleeping_until_ = Clock::time_point::min();
  wakeup = wakeup_;
}

void TuiRunningTimers::stop_all(TuiTimer const* active_timer)
{
  stopped_ = true;
  while (!timers_.empty())
  {
    TuiTimer* timer = timers_.back().timer;
    if (timer == active_timer)
    {
      // This is the TUI thread and the TUI thread is inside the callback of a timer right now (active_timer);
      // we are being called from the callback of `timer`. TuiTimeoutHandler::expire holds the lock on that callback,
      // so faking an expiration would deadlock. Stop it normally as the callback may.
      // That leaves it in state callback_must_idle, which does not touch the running timers;
      // when the callback returns, `remove` finds it gone already and `leave` makes it idle.
      timers_.pop_back();
      static_cast<void>(timer->stop());
      continue;
    }
    // Fake an expiration. Do not move a periodic timer to its next period: the timer is removed below.
    std::optional<TuiTimer::callback_ts::wat> opt_callback_w;
    static_cast<void>(timer->expire({}, opt_callback_w));
    if (!opt_callback_w)
    {
      // This timer is idle! Remove it.
      timers_.pop_back();
      timer->terminating({});
      continue;
    }
    // The state was just successfully set to callback_running_periodic or callback_oneshot.
    // Because that isn't `idle` it is safe to call `stop` without first unlocking running_timers_; it acts as-if called from inside the callback.
    timer->stop();
    // The state is now `callback_must_idle`. Next fake returning from a callback.
    timers_.pop_back();
    timer::State state = TuiTimer::callback_must_idle;
    timer->leave({}, state);
    // The state is now `idle`.
    timer->terminating({});
    timer->reset_callback_w_ptr({});
    opt_callback_w.reset();
  }
  // No timer expires anymore, so there is no point in waking the TUI thread for one.
  sleeping_until_ = Clock::time_point::min();
}

} // namespace ava::tui

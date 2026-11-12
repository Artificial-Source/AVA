#include "sys.h"
#include "TuiTimeoutHandler.h"

#include <optional>
#include <thread>
#include <utility>
#include "debug.h"
#if CW_DEBUG
#include "utils/at_scope_end.h"
#endif

namespace ava::tui {

//static
TuiTimeoutHandler* TuiTimeoutHandler::s_instance = nullptr;

bool TuiTimeoutHandler::Timers::must_wake_for(Clock::time_point expiration_point)
{
  // The TUI thread is awake when it starts a timer itself, and calls `expire` or `next_deadline` before it sleeps again.
  if (expiration_point >= sleeping_until || std::this_thread::get_id() == tui_thread)
    return false;
  // The TUI thread will call `expire` after this wakeup, which records a new sleeping_until.
  sleeping_until = Clock::time_point::min();
  return true;
}

std::optional<TuiTimeoutHandler::Clock::time_point> TuiTimeoutHandler::Timers::record_sleep() noexcept
{
  std::optional<Clock::time_point> deadline;
  if (!running.empty())
    deadline = running.begin()->first.first;
  sleeping_until = deadline.value_or(Clock::time_point::max());
  return deadline;
}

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

void TuiTimeoutHandler::attach(TuiWakeup wakeup)
{
  timers_ts::wat timers_w(timers_);
  timers_w->tui_thread = std::this_thread::get_id();
  timers_w->wakeup = std::move(wakeup);
}

void TuiTimeoutHandler::stop() noexcept
{
  timers_ts::wat timers_w(timers_);
  timers_w->stopped = true;
  // A timer whose owner is stopping it at this moment is stopped already; its call to `cancel` then finds nothing.
  // The owner of a timer can not destroy it before we are done with it: either its TuiTimer::stop is still
  // waiting in `cancel` for the lock that we hold, or it found the state that we set here, after which we no longer use the timer.
  for (auto const& running_timer : timers_w->running)
    running_timer.second->set_stopped({});
  timers_w->running.clear();
  // No timer expires anymore, so there is no point in waking the TUI thread for one.
  timers_w->sleeping_until = Clock::time_point::min();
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
    TuiTimer::ExpiredStart expired_start;
    {
      timers_ts::wat timers_w(timers_);
      auto const first = timers_w->running.begin();
      // The common case: nothing expired (anymore), so record and return the next deadline under this same lock.
      if (first == timers_w->running.end() || first->first.first > now)
        return timers_w->record_sleep();
      timer = first->second;
      // This is where is decided whether the callback is called: under the lock, so that the timer can not be
      // stopped and started again between taking it out and calling its callback.
      expired_start = timer->expired_start({});
      // If TuiTimer::stop was first then forget the timer: its owner may destroy it as soon as we release the lock.
      if (expired_start != TuiTimer::ExpiredStart::try_again)
        timers_w->running.erase(first);
    }
    if (expired_start == TuiTimer::ExpiredStart::call_expire)
    {
      // `expired_start` keeps the timer alive until this returns. No lock is held: see above.
      timer->expire({});
    }
    else if (expired_start == TuiTimer::ExpiredStart::try_again)
    {
      // Another thread holds the mutex of the timer, without waiting for anything; give it the chance to release it.
      std::this_thread::yield();
    }
  }
}

std::optional<TuiTimeoutHandler::Clock::time_point> TuiTimeoutHandler::next_deadline() noexcept
{
  return timers_ts::wat(timers_)->record_sleep();
}

void TuiTimeoutHandler::push(utils::Badge<TuiTimer>, TuiTimer& timer, Clock::time_point expiration_point) /*threadsafe-*/ const
{
  // Notify after releasing the lock; an inert token does nothing.
  TuiWakeup wakeup;
  {
    timers_ts::wat timers_w(timers_);
    // TuiTimer::start asserts that the timer is not running. Should it be running anyway, then stop it first:
    // two entries for one timer would leave a dangling pointer behind when that timer is destroyed.
    if (timer.is_running({}))
    {
      timers_w->running.erase(Timers::key_type{timer.get_expiration_point(), timer.sequence({})});
      timer.set_stopped({});
    }
    if (timers_w->stopped)
    {
      timer.set_stopped({});
      return;
    }
    std::uint64_t const sequence = timers_w->next_sequence++;
    timers_w->running.emplace(Timers::key_type{expiration_point, sequence}, &timer);
    // Only now that the timer was added: when emplace throws the timer is not running.
    timer.set_running({}, expiration_point, sequence);
    if (timers_w->must_wake_for(expiration_point))
      wakeup = timers_w->wakeup;
  }
  wakeup.notify();
}

void TuiTimeoutHandler::cancel(utils::Badge<TuiTimer>, TuiTimer const& timer) /*threadsafe-*/ const noexcept
{
  timers_ts::wat timers_w(timers_);
  // The key of timer is read under the lock, under which TuiTimer::set_running wrote it.
  // Nothing is erased when `expire` or `stop` took the timer out first, which is fine.
  timers_w->running.erase(Timers::key_type{timer.get_expiration_point(), timer.sequence({})});
}

} // namespace ava::tui

#if 0
// Fragments of the previous implementation, which kept TuiTimer objects by ID and handed out TuiTimerHandle's.
// Kept for reference until every user is ported.

void TuiTimeoutHandler::Timers::reindex(by_id_type::iterator timer, std::optional<Clock::time_point> old_deadline)
{
  std::optional<Clock::time_point> const new_deadline = timer->second.deadline();
  if (new_deadline == old_deadline)
    return;
  if (new_deadline)
  {
    try
    {
      by_deadline.emplace(*new_deadline, timer->first);
    }
    catch (...)
    {
      // Out of memory: leave the timer disarmed, which by_deadline then correctly reflects.
      timer->second.disarm();
      if (old_deadline)
        by_deadline.erase({*old_deadline, timer->first});
      throw;
    }
  }
  if (old_deadline)
    by_deadline.erase({*old_deadline, timer->first});
}

bool TuiTimeoutHandler::Timers::must_wake_for(Clock::time_point deadline)
{
  // The TUI thread is awake when it arms a timer itself, and calls `expire` before it sleeps again.
  if (deadline >= sleeping_until || std::this_thread::get_id() == tui_thread)
    return false;
  // The TUI thread will call `expire` after this wakeup, which records a new sleeping_until.
  sleeping_until = Clock::time_point::min();
  return true;
}

std::optional<TuiTimeoutHandler::Clock::time_point> TuiTimeoutHandler::Timers::record_sleep() noexcept
{
  std::optional<Clock::time_point> deadline;
  if (!by_deadline.empty())
    deadline = by_deadline.begin()->first;
  sleeping_until = deadline.value_or(Clock::time_point::max());
  return deadline;
}

  // Destroy every TuiTimerHandle before its registry, including disarmed handles; declare the registry before its clients.
  ASSERT(timers_ts::crat(timers_)->by_id.empty());

TuiTimerHandle TuiTimeoutHandler::register_timer(TuiTimer::Callback callback) /*threadsafe-*/ const
{
  // Claim the next ID, but never move past the last one: once exhausted, every later call throws too.
  // Relaxed is enough, because the ID only has to be unique; the map insertion below is ordered by its lock.
  TuiTimerId timer_id = next_timer_id_.load(std::memory_order_relaxed);
  do
  {
    if (timer_id == std::numeric_limits<TuiTimerId>::max())
      throw std::overflow_error("TUI timer registration IDs exhausted");
  }
  while (!next_timer_id_.compare_exchange_weak(timer_id, timer_id + 1, std::memory_order_relaxed));
  timers_ts::wat(timers_)->by_id.try_emplace(timer_id, std::move(callback));
  return TuiTimerHandle({}, *this, timer_id);
}

void TuiTimeoutHandler::remove_timer(TuiTimerId timer_id) /*threadsafe-*/ const noexcept
{
  timers_ts::wat timers_w(timers_);
  auto const timer = timers_w->by_id.find(timer_id);
  if (timer == timers_w->by_id.end())
    return;
  if (auto const deadline = timer->second.deadline())
    timers_w->by_deadline.erase({*deadline, timer_id});
  timers_w->by_id.erase(timer);
}

void TuiTimeoutHandler::disarm_timer(TuiTimerId timer_id) /*threadsafe-*/ const noexcept
{
  timers_ts::wat timers_w(timers_);
  auto const timer = timers_w->by_id.find(timer_id);
  if (timer == timers_w->by_id.end())
    return;
  if (auto const deadline = timer->second.deadline())
    timers_w->by_deadline.erase({*deadline, timer_id});
  timer->second.disarm();
}

bool TuiTimeoutHandler::timer_armed(TuiTimerId timer_id) /*threadsafe-*/ const noexcept
{
  timers_ts::crat timers_r(timers_);
  auto const timer = timers_r->by_id.find(timer_id);
  return timer != timers_r->by_id.end() && timer->second.deadline().has_value();
}

template <typename Arm>
void TuiTimeoutHandler::arm_timer(TuiTimerId timer_id, Arm&& arm) /*threadsafe-*/ const
{
  // Notify after releasing the lock; an inert token does nothing.
  TuiWakeup wakeup;
  {
    timers_ts::wat timers_w(timers_);
    auto const timer = timers_w->by_id.find(timer_id);
    if (timer == timers_w->by_id.end())
      return;
    std::optional<Clock::time_point> const old_deadline = timer->second.deadline();
    std::forward<Arm>(arm)(timer->second);
    timers_w->reindex(timer, old_deadline);
    if (auto const deadline = timer->second.deadline(); deadline && timers_w->must_wake_for(*deadline))
      wakeup = timers_w->wakeup;
  }
  wakeup.notify();
}

void TuiTimeoutHandler::arm_timer_at(TuiTimerId timer_id, Clock::time_point deadline) /*threadsafe-*/ const
{
  arm_timer(timer_id, [deadline](TuiTimer& timer) { timer.arm_at(deadline); });
}

void TuiTimeoutHandler::arm_timer_after(TuiTimerId timer_id, Clock::duration delay, Clock::time_point now) /*threadsafe-*/ const
{
  arm_timer(timer_id, [delay, now](TuiTimer& timer) { timer.arm_after(delay, now); });
}

void TuiTimeoutHandler::arm_timer_every(TuiTimerId timer_id, Clock::duration interval, Clock::time_point now) /*threadsafe-*/ const
{
  arm_timer(timer_id, [interval, now](TuiTimer& timer) { timer.arm_every(interval, now); });
}

  timers_w->tui_thread = std::this_thread::get_id();

  stopping_ = true;
  // No timer runs anymore, so there is no point in waking the TUI thread for one.
  timers_ts::wat(timers_)->sleeping_until = Clock::time_point::min();

#if CW_DEBUG
  // Do not call expire from a timer callback; arm it for the next loop turn instead.
  ASSERT(!inside_expire_);
  inside_expire_ = true;
  auto&& reset_inside_expire = at_scope_end([this]() { inside_expire_ = false; });
#endif

  if (stopping_)
    return std::nullopt;

  // Fix this pass's eligible work before invoking clients: callbacks can add,
  // remove or reschedule timers, and newly armed work belongs to a later pass.
  // Only the due prefix of by_deadline is visited.
  std::vector<std::pair<TuiTimerId, std::uint64_t>> due;
  {
    timers_ts::wat timers_w(timers_);
    for (auto const& [deadline, timer_id] : timers_w->by_deadline)
    {
      if (deadline > now)
        break;
      due.emplace_back(timer_id, timers_w->by_id.find(timer_id)->second.generation());
    }
    // The common case: nothing is due, so record and return the next deadline under this same lock.
    if (due.empty())
      return timers_w->record_sleep();
  }
  for (auto const& [timer_id, generation] : due)
  {
    TuiTimer::Callback callback;
    {
      // Re-find by ID and generation because an earlier callback may have
      // invalidated this entry even though it was due when the pass began.
      timers_ts::wat timers_w(timers_);
      auto const timer = timers_w->by_id.find(timer_id);
      if (timer == timers_w->by_id.end() || timer->second.generation() != generation || !timer->second.due(now))
        continue;
      std::optional<Clock::time_point> const old_deadline = timer->second.deadline();
      callback = timer->second.prepare_dispatch(now);
      timers_w->reindex(timer, old_deadline);
    }
    // No lock, registry reference or iterator survives this call. The callback may
    // create a timer or disarm, rearm or destroy any timer, including its own.
    callback(now);
  }
  // A callback may have called `stop`.
  if (stopping_)
    return std::nullopt;
  return timers_ts::wat(timers_)->record_sleep();

std::optional<TuiTimeoutHandler::Clock::time_point> TuiTimeoutHandler::next_deadline() noexcept
{
  if (stopping_)
    return std::nullopt;
  return timers_ts::wat(timers_)->record_sleep();
}

bool TuiTimeoutHandler::has_due_work(Clock::time_point now) noexcept
{
  if (stopping_)
    return false;
  timers_ts::crat timers_r(timers_);
  return !timers_r->by_deadline.empty() && timers_r->by_deadline.begin()->first <= now;
}
#endif

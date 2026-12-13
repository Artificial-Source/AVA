// Standalone stress test for ava::tui::TuiTimer and TuiTimeoutHandler.
#include "sys.h"
#include "ava/tui/TuiFrontEnd.h"
#include "ava/tui/TuiTimeoutHandler.h"
#include "ava/tui/TuiTimer.h"
#include "ava/tui/TuiWakeup.h"
#include "utils/threading/EventLoop.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <random>
#include <semaphore>
#include <thread>
#include <vector>

#ifndef CWDEBUG
#error "TuiTimer-stress-test.cpp can not be compiled without CWDEBUG."
#endif

using namespace std::chrono_literals;
using ava::tui::TuiTimeoutHandler;
using ava::tui::TuiWakeup;
using utils::threading::EventLoop;
using ava::tui::timer::State;

struct TuiThreadRegistration : ava::tui::TuiFrontEnd
{
  // Make the calling thread the TUI thread (TuiFrontEnd::is_tui_thread), like TuiFrontEnd::run does.
  static void make_calling_thread_the_tui_thread() { s_tui_thread_ = std::this_thread::get_id(); }
};

#define CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "CHECK FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); std::abort(); } } while (0)

class TuiTimer : public ava::tui::TuiTimer
{
 private:
  std::atomic<bool> expired_ = false;
  State expected_state_after_callback_{};

 public:
  TuiTimer() = default;
  explicit TuiTimer(std::function<void()> callback) : ava::tui::TuiTimer([this, callback](){
        callback();
        // The owner thread may have stopped the timer while this callback was running (force_idle or the destructor),
        // which turns any callback state into callback_must_idle.
        State const state = state_snapshot();
        CHECK(state == expected_state_after_callback_ || state == callback_must_idle);
        // We mark a timer as expired after it returned from the callback.
        expired_ = true;
      })
  {
  }

  void start(Clock::duration interval, State expected_state_after_callback, bool periodic = false)
  {
    expired_ = false;
    expected_state_after_callback_ = expected_state_after_callback;
    ava::tui::TuiTimer::start(interval, periodic);
  }

  void start(Clock::duration interval, State expected_state_after_callback, std::function<void()> callback, bool periodic = false)
  {
    expired_ = false;
    expected_state_after_callback_ = expected_state_after_callback;
    ava::tui::TuiTimer::start(interval, [this, callback](){ callback(); expired_ = true; }, periodic);
  }

  [[nodiscard]] utils::FuzzyBool has_expired() const
  {
    auto const state = state_snapshot();
    if (expired_)
    {
      // Wait for TuiTimeoutHandler::expire to exit.
      wait_until_idle();
      // Even though we only waited until callback_ was unlocked, the state now should be idle!
      ASSERT(is_idle(state_snapshot()));
      return fuzzy::True;
    }
    if (is_inside_callback(state) || is_running(state))
      return fuzzy::WasFalse;
    return fuzzy::False;
  }

};

// Mimics TuiFrontEnd::run: expire at the top, then wait until the returned deadline.
struct Loop
{
  std::shared_ptr<EventLoop> event_loop = std::make_shared<EventLoop>();
  TuiTimeoutHandler handler;
  std::atomic<std::uint64_t> turns{0};
  std::atomic<bool> ready{false};
  std::atomic<bool> stop_requested{false};
  // Set by the loop thread right after it called handler.stop(); callbacks run on that same thread.
  std::atomic<bool> handler_stopped{false};
  // A copy of what was passed to handler.attach; written by the loop thread before `ready` is set.
  TuiWakeup wakeup;
  std::thread thread;

  Loop()
  {
    thread = std::thread([this]() {
      Debug(NAMESPACE_DEBUG::init_thread());
      TuiThreadRegistration::make_calling_thread_the_tui_thread();

      EventLoop::Event const started_event = event_loop->watch_event();
      wakeup = TuiWakeup(event_loop, started_event);
      handler.attach(wakeup);
      ready = true;
      for (;;)
      {
        // Like TuiSession::request_stop: stop the handler on the loop thread, between two turns, outside of expire.
        if (stop_requested && !handler_stopped)
        {
          handler.stop();
          handler_stopped = true;
        }
        auto deadline = handler.expire(TuiTimeoutHandler::Clock::now());
        ++turns;
        if (deadline)
          event_loop->wait_until(*deadline);
        else
          event_loop->wait();
        if (!event_loop->result().events().any() && event_loop->result().status() == EventLoop::WaitStatus::terminated)
          break;
      }
    });
    while (!ready)
      std::this_thread::yield();
  }

  ~Loop()
  {
    if (thread.joinable())
      join();
  }

  void join()
  {
    event_loop->terminate();
    thread.join();
    TuiThreadRegistration::make_calling_thread_the_tui_thread();
  }

  // Stop the handler on the loop thread, between two turns, and wait until that happened.
  void stop_handler()
  {
    stop_requested = true;
    wakeup.notify();
    while (!handler_stopped)
      std::this_thread::yield();
  }
};

constexpr State does_not_expire = static_cast<State>(42);

// Lets the owner thread act on a timer while the TUI thread is blocked inside the callback of that timer.
//
// A real callback must not wait for anything; the test does this anyway to make the states that the owner
// thread observes, and causes, while the callback is being called deterministic.
// Call `reset` before starting the timer whose callback calls `pause`, and `pause` at most once per `reset`.
struct CallbackPause
{
  // 0: the callback did not call `pause` yet, 1: the callback is paused, 2: the owner thread resumed the callback.
  std::atomic<int> stage_{0};

  // Prepare for the next call to `pause`.
  void reset() { stage_ = 0; }

  // Called by the callback (TUI thread): tell the owner thread that it is paused and block until `resume` was called.
  void pause()
  {
    stage_ = 1;
    stage_.notify_all();
    stage_.wait(1);
  }

  // Called by the owner thread: block until the callback called `pause`.
  void wait_until_paused()
  {
    for (int stage = stage_.load(); stage != 1; stage = stage_.load())
      stage_.wait(stage);
  }

  // Called by the owner thread: let the paused callback continue.
  void resume()
  {
    stage_ = 2;
    stage_.notify_all();
  }
};

// 1. Basic: every edge of the state machine in timer_state_machine.dot; a timer expires once, not before its interval.
//
// Timers that are not stopped quickly by the owner thread expire after a few milliseconds.
// Each state is checked without racing the TUI thread: either from inside the callback while the owner thread
// leaves the timer alone, or by the owner thread while the callback is paused, or after the callback left
// while the next expiration lies far in the future.
void test_basic()
{
  Loop loop;

  //---------------------------------------------------------------------------
  // Construct a TuiTimer.
  bool release_test = false;
  TuiTimer timer([&]() { release_test = true; });
  CHECK(timer.has_expired().is_false());

  // release_callback is allowed and retrieves the stored lambda.
  auto released0 = timer.release_callback();
  CHECK(!release_test);
  released0();
  CHECK(release_test);

  // idle -> idle [event="stop", caller="owner", result="true"];
  CHECK(timer.stop());  // The timer is (still) idle.
  CHECK(timer.state_snapshot() == TuiTimer::idle);

  // Wait until the callback of timer was entered at least count times, as counted by calls,
  // and the TUI thread left that callback again (called TuiTimer::leave).
  // Only use this when the callback is not going to be called again soon, or not at all.
  auto wait_until_left = [&timer](std::atomic<int> const& calls, int count) {
    while (calls < count)
      std::this_thread::sleep_for(1ms);
    // The TUI thread keeps callback_ locked from before calling the callback until after `leave` returned.
    timer.wait_until_idle();
  };

  //---------------------------------------------------------------------------
  // A one-shot timer that expires.

  auto const before = TuiTimer::now();
  std::atomic<int> calls{0};
  // idle -> running_oneshot              [event="start", caller="owner", mode="oneshot"];
  timer.start(20ms, TuiTimer::callback_oneshot, [&]() {
    // running_oneshot -> callback_oneshot  [event="expire"];
    CHECK(timer.state_snapshot() == TuiTimer::callback_oneshot);
    ++calls;
  });
  CHECK(timer.get_expiration_point() >= before + 20ms);
  // Wait for the timer to expire.
  // callback_oneshot -> idle             [event="leave"];
  while (!timer.has_expired().is_true())
    std::this_thread::sleep_for(1ms);
  CHECK(TuiTimer::now() >= before + 20ms);
  // The callback has happened.
  CHECK(calls == 1);

  //---------------------------------------------------------------------------
  // A one-shot timer that is stopped in time.

  calls = 0;
  // idle -> running_oneshot [event="start", caller="owner", mode="oneshot"];
  timer.start(10s, does_not_expire);
  CHECK(timer.state_snapshot() == TuiTimer::running_oneshot);
  CHECK(timer.has_expired().is_transitory_false());
  // running_oneshot -> idle [event="stop", caller="owner", result="true"];
  CHECK(timer.stop());  // Stopping a timer in time makes it go directly to idle.
  CHECK(timer.has_expired().is_false());
  // The callback did not happen.
  CHECK(calls == 0);
  CHECK(timer.state_snapshot() == TuiTimer::idle);

  //---------------------------------------------------------------------------
  // A periodic timer that is stopped in time.

  // idle -> running_periodic [event="start", caller="owner", mode="periodic"];
  timer.start(10s, does_not_expire, [&]() { ++calls; }, true);
  CHECK(timer.state_snapshot() == TuiTimer::running_periodic);
  CHECK(timer.has_expired().is_transitory_false());
  // running_periodic -> idle [event="stop", caller="owner", result="true"];
  CHECK(timer.stop());
  CHECK(timer.state_snapshot() == TuiTimer::idle);
  CHECK(timer.has_expired().is_false());
  CHECK(calls == 0);

  //---------------------------------------------------------------------------
  // A periodic timer that expires three times, after which its own callback stops it.

  // idle -> running_periodic [event="start", caller="owner", mode="periodic"];
  timer.start(1ms, TuiTimer::callback_must_idle, [&]() {
    // running_periodic -> callback_running_periodic [event="expire"];
    CHECK(timer.state_snapshot() == TuiTimer::callback_running_periodic);
    // The first two calls return in state callback_running_periodic; getting called again proves the rearm.
    // callback_running_periodic -> running_periodic [event="leave", effect="rearm"];
    if (++calls < 3)
      return;
    // callback_running_periodic -> callback_must_idle [event="stop", caller="tui"];
    static_cast<void>(timer.stop());  // The result of a stop by the TUI thread has no meaning.
    CHECK(timer.state_snapshot() == TuiTimer::callback_must_idle);
    // callback_must_idle -> callback_must_idle [event="start", caller="tui", mode="oneshot", effect="ignored"];
    timer.start(10s, TuiTimer::callback_must_idle);
    CHECK(timer.state_snapshot() == TuiTimer::callback_must_idle);
    // callback_must_idle -> callback_must_idle [event="start", caller="tui", mode="periodic", effect="ignored"];
    timer.start(10s, TuiTimer::callback_must_idle, true);
    CHECK(timer.state_snapshot() == TuiTimer::callback_must_idle);
    // callback_must_idle -> callback_must_idle [event="stop", caller="tui"];
    static_cast<void>(timer.stop());
    CHECK(timer.state_snapshot() == TuiTimer::callback_must_idle);
    // callback_must_idle -> idle [event="leave"];
  }, true);
  // Can't use has_expired here: it already returns true after the first call, while the timer is still periodic.
  wait_until_left(calls, 3);
  CHECK(timer.state_snapshot() == TuiTimer::idle);
  CHECK(calls == 3);

  //---------------------------------------------------------------------------
  // The owner thread stops a periodic timer, twice, while its callback is being called.

  CallbackPause callback_pause;
  callback_pause.reset();
  calls = 0;
  // idle -> running_periodic [event="start", caller="owner", mode="periodic"];
  timer.start(1ms, TuiTimer::callback_must_idle, [&]() {
    ++calls;
    // running_periodic -> callback_running_periodic [event="expire"];
    CHECK(timer.state_snapshot() == TuiTimer::callback_running_periodic);
    callback_pause.pause();
    // The owner thread stopped the timer.
    CHECK(timer.state_snapshot() == TuiTimer::callback_must_idle);
  }, true);
  callback_pause.wait_until_paused();
  CHECK(timer.state_snapshot() == TuiTimer::callback_running_periodic);
  CHECK(timer.has_expired().is_transitory_false());
  // callback_running_periodic -> callback_must_idle [event="stop", caller="owner", result="false"];
  CHECK(!timer.stop());
  CHECK(timer.state_snapshot() == TuiTimer::callback_must_idle);
  // callback_must_idle -> callback_must_idle [event="stop", caller="owner", result="false"];
  CHECK(!timer.stop());
  CHECK(timer.state_snapshot() == TuiTimer::callback_must_idle);
  callback_pause.resume();
  // callback_must_idle -> idle [event="leave"];
  wait_until_left(calls, 1);
  CHECK(timer.state_snapshot() == TuiTimer::idle);
  CHECK(calls == 1);

  //---------------------------------------------------------------------------
  // The owner thread stops a one-shot timer while its callback is being called.

  callback_pause.reset();
  // idle -> running_oneshot [event="start", caller="owner", mode="oneshot"];
  timer.start(1ms, TuiTimer::callback_must_idle, [&]() {
    // running_oneshot -> callback_oneshot [event="expire"];
    CHECK(timer.state_snapshot() == TuiTimer::callback_oneshot);
    callback_pause.pause();
    // The owner thread stopped the timer.
    CHECK(timer.state_snapshot() == TuiTimer::callback_must_idle);
  });
  callback_pause.wait_until_paused();
  CHECK(timer.state_snapshot() == TuiTimer::callback_oneshot);
  // callback_oneshot -> callback_must_idle [event="stop", caller="owner", result="false"];
  CHECK(!timer.stop());
  CHECK(timer.state_snapshot() == TuiTimer::callback_must_idle);
  callback_pause.resume();
  // callback_must_idle -> idle [event="leave"];
  while (!timer.has_expired().is_true())
    std::this_thread::sleep_for(1ms);

  //---------------------------------------------------------------------------
  // The owner thread stops a one-shot timer that its callback restarted, before that callback returns.

  callback_pause.reset();
  // idle -> running_oneshot [event="start", caller="owner", mode="oneshot"];
  timer.start(1ms, TuiTimer::callback_must_idle, [&]() {
    // running_oneshot -> callback_oneshot [event="expire"];
    CHECK(timer.state_snapshot() == TuiTimer::callback_oneshot);
    // callback_oneshot -> callback_running_oneshot [event="start", caller="tui", mode="oneshot"];
    timer.start(10s, TuiTimer::callback_must_idle);     // Stopped by the owner thread before this callback returns.
    CHECK(timer.state_snapshot() == TuiTimer::callback_running_oneshot);
    callback_pause.pause();
    // After the owner thread stops the live timer, the callback cannot rearm it.
    timer.start(1ms, TuiTimer::callback_must_idle);
    CHECK(timer.state_snapshot() == TuiTimer::callback_must_idle);
  });
  callback_pause.wait_until_paused();
  CHECK(timer.state_snapshot() == TuiTimer::callback_running_oneshot);
  // callback_running_oneshot -> callback_must_idle [event="stop", caller="owner", result="false"];
  CHECK(!timer.stop());
  CHECK(timer.state_snapshot() == TuiTimer::callback_must_idle);
  callback_pause.resume();
  // callback_must_idle -> idle [event="leave"];
  while (!timer.has_expired().is_true())
    std::this_thread::sleep_for(1ms);

  //---------------------------------------------------------------------------
  // The callback stops its own one-shot timer.

  // idle -> running_oneshot [event="start", caller="owner", mode="oneshot"];
  timer.start(1ms, TuiTimer::callback_must_idle, [&]() {
    // running_oneshot -> callback_oneshot  [event="expire"];
    CHECK(timer.state_snapshot() == TuiTimer::callback_oneshot);
    // callback_oneshot -> callback_must_idle  [event="stop", caller="tui"];
    CHECK(!timer.stop());
    CHECK(timer.state_snapshot() == TuiTimer::callback_must_idle);
  });
  // callback_must_idle -> idle [event="leave"];
  while (!timer.has_expired().is_true())
    std::this_thread::sleep_for(1ms);

  //---------------------------------------------------------------------------
  // The callback restarts its own one-shot timer and then stops it again.

  // idle -> running_oneshot [event="start", caller="owner", mode="oneshot"];
  timer.start(1ms, TuiTimer::callback_must_idle, [&]() {
    // running_oneshot -> callback_oneshot [event="expire"];
    CHECK(timer.state_snapshot() == TuiTimer::callback_oneshot);
    // callback_oneshot -> callback_running_oneshot [event="start", caller="tui", mode="oneshot"];
    timer.start(10s, TuiTimer::callback_must_idle);     // Stopped again below.
    CHECK(timer.state_snapshot() == TuiTimer::callback_running_oneshot);
    // callback_running_oneshot -> callback_must_idle [event="stop", caller="tui"];
    static_cast<void>(timer.stop());
    CHECK(timer.state_snapshot() == TuiTimer::callback_must_idle);
  });
  // callback_must_idle -> idle [event="leave"];
  while (!timer.has_expired().is_true())
    std::this_thread::sleep_for(1ms);

  //---------------------------------------------------------------------------
  // The callback restarts its own timer several times, alternating the mode; the last restart (one-shot) survives the callback.

  calls = 0;
  // idle -> running_oneshot [event="start", caller="owner", mode="oneshot"];
  timer.start(1ms, TuiTimer::callback_running_oneshot, [&]() {
    // running_oneshot -> callback_oneshot [event="expire"];
    CHECK(timer.state_snapshot() == TuiTimer::callback_oneshot);
    // The owner thread stops the timer that is left running quickly; use a long interval so that it is never called again.
    // callback_oneshot -> callback_running_oneshot [event="start", caller="tui", mode="oneshot"];
    timer.start(10s, TuiTimer::callback_running_oneshot);
    CHECK(timer.state_snapshot() == TuiTimer::callback_running_oneshot);
    // callback_running_oneshot -> callback_running_oneshot [event="start", caller="tui", mode="oneshot"];
    timer.start(10s, TuiTimer::callback_running_oneshot);
    CHECK(timer.state_snapshot() == TuiTimer::callback_running_oneshot);
    // callback_running_oneshot -> callback_running_periodic [event="start", caller="tui", mode="periodic"];
    timer.start(10s, TuiTimer::callback_running_periodic, true);
    CHECK(timer.state_snapshot() == TuiTimer::callback_running_periodic);
    // callback_running_periodic -> callback_running_periodic [event="start", caller="tui", mode="periodic"];
    timer.start(10s, TuiTimer::callback_running_periodic, true);
    CHECK(timer.state_snapshot() == TuiTimer::callback_running_periodic);
    // callback_running_periodic -> callback_running_oneshot [event="start", caller="tui", mode="oneshot"];
    timer.start(10s, TuiTimer::callback_running_oneshot);
    CHECK(timer.state_snapshot() == TuiTimer::callback_running_oneshot);
    ++calls;
  });
  // callback_running_oneshot -> running_oneshot [event="leave", effect="rearm"];
  wait_until_left(calls, 1);
  CHECK(timer.state_snapshot() == TuiTimer::running_oneshot);
  // Rearmed with the interval of the last start.
  CHECK(timer.get_expiration_point() > TuiTimer::now() + 5s);
  // running_oneshot -> idle [event="stop", caller="owner", result="true"];
  CHECK(timer.stop());
  CHECK(timer.state_snapshot() == TuiTimer::idle);
  CHECK(calls == 1);

  //---------------------------------------------------------------------------
  // The callback restarts its own one-shot timer as periodic timer, which survives the callback.

  calls = 0;
  // idle -> running_oneshot [event="start", caller="owner", mode="oneshot"];
  timer.start(1ms, TuiTimer::callback_running_periodic, [&]() {
    // running_oneshot -> callback_oneshot [event="expire"];
    CHECK(timer.state_snapshot() == TuiTimer::callback_oneshot);
    // callback_oneshot -> callback_running_periodic [event="start", caller="tui", mode="periodic"];
    timer.start(10s, TuiTimer::callback_running_periodic, true);    // Stopped quickly by the owner thread.
    CHECK(timer.state_snapshot() == TuiTimer::callback_running_periodic);
    ++calls;
  });
  // callback_running_periodic -> running_periodic [event="leave", effect="rearm"];
  wait_until_left(calls, 1);
  CHECK(timer.state_snapshot() == TuiTimer::running_periodic);
  // running_periodic -> idle [event="stop", caller="owner", result="true"];
  CHECK(timer.stop());
  CHECK(timer.state_snapshot() == TuiTimer::idle);
  CHECK(calls == 1);

  //---------------------------------------------------------------------------
  // The callback restarts its own one-shot timer once; the rearmed timer expires again.

  calls = 0;
  // idle -> running_oneshot [event="start", caller="owner", mode="oneshot"];
  timer.start(1ms, TuiTimer::callback_oneshot, [&]() {
    // running_oneshot -> callback_oneshot [event="expire"];
    CHECK(timer.state_snapshot() == TuiTimer::callback_oneshot);
    if (++calls == 1)
    {
      // callback_oneshot -> callback_running_oneshot [event="start", caller="tui", mode="oneshot"];
      timer.start(1ms, TuiTimer::callback_running_oneshot);
      CHECK(timer.state_snapshot() == TuiTimer::callback_running_oneshot);
    }
  });
  // callback_running_oneshot -> running_oneshot [event="leave", effect="rearm"];
  // running_oneshot -> callback_oneshot [event="expire"];
  // callback_oneshot -> idle [event="leave"];
  wait_until_left(calls, 2);
  CHECK(timer.state_snapshot() == TuiTimer::idle);
  CHECK(calls == 2);

  //---------------------------------------------------------------------------
  // New callback through start.

  calls = 0;
  std::atomic<int> other{0};
  timer.start(1ms, TuiTimer::callback_oneshot, [&]() { ++other; });
  // callback_oneshot -> idle             [event="leave"];
  while (!timer.has_expired().is_true())
    std::this_thread::sleep_for(1ms);
  CHECK(calls == 0 && other == 1);
  auto released = timer.release_callback();
  CHECK(released);
  released();
  CHECK(other == 2);
  std::puts("basic ok");
}

// 2. Order: timers expire in order of expiration point, ties in start order.
void test_order()
{
  Loop loop;
  std::vector<int> order;                               // Only touched by the loop thread, read after join.
  std::vector<std::unique_ptr<TuiTimer>> timers;
  for (int i = 0; i < 50; ++i)
    timers.push_back(std::make_unique<TuiTimer>([&order, i]() { order.push_back(i); }));

  for (int i = 49; i >= 0; --i)
    timers[i]->start(std::chrono::milliseconds(5 + i), TuiTimer::callback_oneshot);
  for (;;)
  {
    bool all = true;
    for (auto& t : timers)
      all &= t->has_expired().is_true();
    if (all)
      break;
    std::this_thread::sleep_for(1ms);
  }
  loop.join();
  CHECK(order.size() == 50);
  for (int i = 0; i < 50; ++i)
    CHECK(order[i] == i);
  std::puts("order ok");
}

// 3. Race stop() against expiry: exactly one of the two wins, and the callback count agrees with stop's result.
void test_stop_race(int iterations)
{
  Loop loop;
  std::mt19937 rng(42);
  int stopped = 0, expired = 0;
  for (int i = 0; i < iterations; ++i)
  {
    std::atomic<int> calls{0};
    TuiTimer timer([&]() { ++calls; });
    auto const interval = std::chrono::microseconds(rng() % 300);

    timer.start(interval, TuiTimer::callback_oneshot);
    std::this_thread::sleep_for(std::chrono::microseconds(rng() % 300));
    bool const prevented = timer.stop() && timer.has_expired().is_false();
    if (prevented)
    {
      CHECK(calls == 0);
      CHECK(timer.has_expired().is_false());
      ++stopped;
      // Immediately start again: an old expiry must not call the callback early.
      timer.start(1h, does_not_expire);
      std::this_thread::sleep_for(std::chrono::microseconds(rng() % 100));
      CHECK(calls == 0);
      CHECK(timer.stop());
    }
    else
    {
      timer.wait_until_idle();
      CHECK(calls == 1);
      CHECK(timer.has_expired().is_true());
      ++expired;
    }
    // Destructor of timer runs here, calls refers to the stack: it must not be used afterwards.
  }
  std::printf("stop race ok: %d stopped, %d expired\n", stopped, expired);
  CHECK(stopped > 0 && expired > 0);
}

// 4. Destroy at a random moment: the callback must never run on a destroyed timer or after destruction.
void test_destroy_race(int iterations)
{
  Loop loop;
  std::mt19937 rng(7);
  for (int i = 0; i < iterations; ++i)
  {
    auto alive = std::make_unique<std::atomic<int>>(0);
    std::atomic<int>* const flag = alive.get();
    {
      TuiTimer timer([flag]() {
        flag->fetch_add(1);
        std::this_thread::sleep_for(std::chrono::microseconds(20));
        flag->fetch_add(1);
      });
      timer.start(std::chrono::microseconds(rng() % 200), TuiTimer::callback_oneshot);
      std::this_thread::sleep_for(std::chrono::microseconds(rng() % 250));
    }
    int const calls = flag->load();
    CHECK(calls == 0 || calls == 2);                    // Never destroyed halfway the callback.
    alive.reset();                                      // TSan/ASan would catch a later use by the loop thread.
  }
  std::puts("destroy race ok");
}

// 5. Destroy a timer as its callback finishes, after that callback has rearmed it.
void test_restart_and_destroy(int iterations)
{
  using RawTimer = ava::tui::TuiTimer;
  constexpr auto interval = 50us;
  constexpr auto wait_limit = 2s;
  Loop loop;
  std::mt19937 rng(99);
  for (int i = 0; i < iterations; ++i)
  {
    int const rearms = 2 + rng() % 8;
    std::binary_semaphore rearmed{0}, destruction_requested{0};
    std::atomic<int> started{0}, finished{0};
    {
      RawTimer timer;
      timer.start(interval, [&]() {
        int const call = ++started;
        if (call <= rearms)
        {
          CHECK(timer.state_snapshot() == RawTimer::callback_oneshot);
          timer.start(interval);
          CHECK(timer.state_snapshot() == RawTimer::callback_running_oneshot);
        }
        auto& completed = finished;
        if (call == rearms)
        {
          // From here on, neither this callback nor any subsequent call accesses timer members.
          auto& request = destruction_requested;
          rearmed.release();
          CHECK(request.try_acquire_for(wait_limit));
        }
        ++completed;
      });
      CHECK(rearmed.try_acquire_for(wait_limit));
      destruction_requested.release();
    }
    int const calls = started.load();
    CHECK(calls >= rearms);
    CHECK(finished == calls);

    // Wait for the loop to service a deadline past any rearm by the destroyed timer.
    std::binary_semaphore serviced{0};
    RawTimer later([&]() { serviced.release(); });
    later.start(interval);
    CHECK(serviced.try_acquire_for(wait_limit));
    CHECK(started == calls);
  }
  std::puts("restart and destroy ok");
}

// 6. Many threads starting and stopping their own timers; counts must add up and waking must work.
void test_many_threads(int threads, int iterations)
{
  Loop loop;
  std::atomic<long> expired_total{0}, prevented_total{0}, callbacks_total{0};
  std::vector<std::thread> workers;
  for (int t = 0; t < threads; ++t)
    workers.emplace_back([&, t]() {
      Debug(NAMESPACE_DEBUG::init_thread());
      std::mt19937 rng(1000 + t);
      for (int i = 0; i < iterations; ++i)
      {
        std::atomic<int> calls{0};
        TuiTimer timer([&]() { ++calls; ++callbacks_total; });

        timer.start(std::chrono::microseconds(rng() % 400), TuiTimer::callback_oneshot);
        if (rng() % 2)
        {
          // Wait for the callback: this only ends when the TUI thread is woken for timers started here.
          while (!timer.has_expired().is_true())
            std::this_thread::yield();
          CHECK(calls == 1);
          ++expired_total;
        }
        else
        {
          std::this_thread::sleep_for(std::chrono::microseconds(rng() % 400));
          // `stop` returning true only means that the timer is idle: the callback might have returned already.
          if (timer.stop() && timer.has_expired().is_false())
          {
            CHECK(calls == 0);
            ++prevented_total;
          }
          else
          {
            timer.wait_until_idle();
            CHECK(calls == 1);
            ++expired_total;
          }
        }
      }
    });
  for (auto& w : workers)
    w.join();
  CHECK(expired_total + prevented_total == static_cast<long>(threads) * iterations);
  CHECK(callbacks_total == expired_total);
  std::printf("many threads ok: %ld expired, %ld prevented, %llu loop turns\n", expired_total.load(), prevented_total.load(),
              static_cast<unsigned long long>(loop.turns.load()));
}

// TuiTimeoutHandler::stop is only called while no expire runs: on the TUI thread between two turns
// (TuiSession::request_stop), or by the destructor of the handler after the loop ended. Never from a callback.

// 7a. TuiTimeoutHandler::stop between two turns, with timers in every state. This thread plays the TUI thread.
void test_handler_stop_states()
{
  using Clock = TuiTimeoutHandler::Clock;
  auto event_loop = std::make_shared<EventLoop>();
  TuiTimeoutHandler handler;
  handler.attach(TuiWakeup(event_loop, event_loop->watch_event()));

  std::atomic<int> calls{0};
  auto count = [&]() { ++calls; };
  TuiTimer never(count), finished(count), stopped(count), oneshot(count), periodic(count), due(count);

  finished.start(0ms, TuiTimer::callback_oneshot);
  periodic.start(1ms, TuiTimer::callback_running_periodic, true);
  stopped.start(1h, does_not_expire);
  CHECK(stopped.stop());
  std::this_thread::sleep_for(2ms);
  static_cast<void>(handler.expire(Clock::now()));      // Calls `finished` and `periodic` once each.
  CHECK(calls == 2);

  oneshot.start(1h, does_not_expire);
  due.start(0ms, TuiTimer::callback_oneshot);
  std::this_thread::sleep_for(2ms);                     // `due` and `periodic` are due now, but expire is not called.

  handler.stop();
  CHECK(!handler.expire(Clock::now()));                 // Nothing runs anymore, not even what was already due.
  CHECK(!handler.next_deadline());
  CHECK(calls == 2);

  for (TuiTimer* timer : {&never, &finished, &stopped, &oneshot, &periodic, &due})
  {
    CHECK(!timer->has_expired().is_transitory_false()); // Idle: not running and not inside a callback.
    CHECK(timer->stop());
  }
  CHECK(oneshot.has_expired().is_false());
  CHECK(due.has_expired().is_false());

  // Starting after stop leaves a timer idle.
  oneshot.start(0ms, TuiTimer::callback_oneshot);
  periodic.start(0ms, TuiTimer::callback_running_periodic, true);
  CHECK(oneshot.has_expired().is_false());
  CHECK(oneshot.stop());
  CHECK(periodic.stop());

  handler.stop();                                       // Again: no effect.
  CHECK(!handler.expire(Clock::now()));
  CHECK(calls == 2);
  std::puts("handler stop states ok");
}

// 7b. TuiTimeoutHandler::stop racing with threads that start, stop and destroy their own timers.
void test_handler_stop_concurrent()
{
  Loop loop;
  std::atomic<int> late_calls{0};
  std::vector<std::thread> workers;
  for (int t = 0; t < 8; ++t)
    workers.emplace_back([&, t]() {
      std::mt19937 rng(t);
      // Callbacks run on the loop thread, which sets handler_stopped right after stop(): any call that sees it is too late.
      auto callback = [&]() { if (loop.handler_stopped) ++late_calls; };
      int after = 0;
      while (after < 200)
      {
        bool const stopped_before = loop.handler_stopped;  // Read before starting.
        TuiTimer timer(callback);
        // Not zero: a periodic timer must expire after the `now` of the turn that called it.
        auto const interval = std::chrono::microseconds(1 + rng() % 2000);
        bool const periodic = rng() % 2 == 0;
        timer.start(interval, periodic ? TuiTimer::callback_running_periodic : TuiTimer::callback_oneshot, periodic);
        if (stopped_before)
        {
          // The handler was stopped before this start: the start was refused.
          CHECK(timer.has_expired().is_false());
          CHECK(timer.stop());
          ++after;
          continue;
        }
        if (rng() % 2)
          std::this_thread::sleep_for(std::chrono::microseconds(rng() % 1000));
        if (rng() % 2)
          timer.force_idle();
        // Otherwise the destructor does it.
      }
    });
  std::this_thread::sleep_for(50ms);
  loop.stop_handler();
  for (auto& worker : workers)
    worker.join();
  CHECK(late_calls == 0);

  // A refused start does not wake the loop thread.
  auto const turns = loop.turns.load();
  {
    TuiTimer timer([&]() { ++late_calls; });
    for (int i = 0; i < 20; ++i)
    {
      timer.start(0ms, TuiTimer::callback_oneshot);
      CHECK(timer.stop());
    }
  }
  std::this_thread::sleep_for(20ms);
  CHECK(loop.turns == turns);
  CHECK(late_calls == 0);
  std::puts("handler stop concurrent ok");
}

// 7c. TuiTimeoutHandler::stop and destruction stop running timers, one-shot and periodic; later starts stay stopped.
void test_handler_stop()
{
  std::atomic<int> calls{0};
  std::atomic<int> periodic_calls{0};
  TuiTimer outlives([&]() { ++calls; });
  TuiTimer outlives_periodic([&]() { ++periodic_calls; });
  {
    Loop loop;
    TuiTimer a([&]() { ++calls; });

    a.start(1h, does_not_expire);
    outlives.start(1h, does_not_expire);
    loop.stop_handler();                                // As TuiSession::request_stop does: between two turns.
    CHECK(a.has_expired().is_false());
    CHECK(a.stop());                                    // As if stop() was called and returned true.
    CHECK(outlives.stop());
    a.start(1ms, TuiTimer::callback_oneshot);           // Left stopped.
    CHECK(a.has_expired().is_false());
    std::this_thread::sleep_for(5ms);
    CHECK(calls == 0);
  }
  // The handler is gone; stopping and destroying timers that are not running must not use it.
  CHECK(outlives.stop());
  {
    Loop loop;                                          // A new handler, destroyed while a periodic timer is running.

    outlives_periodic.start(1ms, TuiTimer::callback_running_periodic, true);
    while (periodic_calls < 2)
      std::this_thread::sleep_for(1ms);
  }
  int const periodic_calls_at_destruction = periodic_calls;
  CHECK(!outlives_periodic.has_expired().is_transitory_false());  // Idle.
  CHECK(outlives_periodic.stop());
  std::this_thread::sleep_for(5ms);
  CHECK(periodic_calls == periodic_calls_at_destruction);
  std::puts("handler stop ok");
}

// 8. Destroying the handler with running timers.
void test_handler_destruction()
{
  std::atomic<int> calls{0};
  TuiTimer timer([&]() { ++calls; });
  {
    Loop loop;

    timer.start(1h, does_not_expire);
    loop.join();
  }
  CHECK(timer.has_expired().is_false());
  CHECK(timer.stop());
  CHECK(calls == 0);
  {
    // A new handler, unrelated to the previous one: stopping a handler is part of application shutdown,
    // so timers of a stopped handler are never used with another one. Use a new timer too.
    Loop loop;
    std::atomic<int> new_calls{0};
    TuiTimer new_timer([&]() { ++new_calls; });

    new_timer.start(1ms, TuiTimer::callback_oneshot);
    while (!new_timer.has_expired().is_true())
      std::this_thread::sleep_for(1ms);
    CHECK(new_calls == 1);
  }
  CHECK(calls == 0);
  std::puts("handler destruction ok");
}

// 9. A timer started on another thread, while the loop sleeps without or with a later deadline, wakes it in time.
void test_wakeup()
{
  Loop loop;
  std::this_thread::sleep_for(20ms);                    // Let the loop go to sleep without deadline.
  std::atomic<int> calls{0};
  TuiTimer late([&]() { ++calls; });
  TuiTimer early([&]() { ++calls; });
  auto const t0 = TuiTimer::now();
  late.start(10s, does_not_expire);
  std::this_thread::sleep_for(20ms);                    // The loop now sleeps until `late`.

  early.start(5ms, TuiTimer::callback_oneshot);
  while (!early.has_expired().is_true())
    std::this_thread::sleep_for(1ms);
  auto const elapsed = TuiTimer::now() - t0;
  CHECK(elapsed < 2s);
  CHECK(late.stop());
  CHECK(calls == 1);
  std::puts("wakeup ok");
}

// 10. release_callback: by the owner thread on an idle timer, and by the callback of the timer itself.
//
// Uses ava::tui::TuiTimer directly: the wrapper above checks the state after its callback returned,
// while release_callback hands out that wrapper.
//
// A callback that releases itself may not use its captures afterwards: the released std::function might
// store the closure inside itself, in which case moving it (into the returned object) moves the closure that
// is being executed. Therefore these callbacks copy what they need from their captures first.
void test_release_callback(int iterations)
{
  using RawTimer = ava::tui::TuiTimer;
  Loop loop;

  // Wait until the callback of timer was entered at least count times, as counted by calls,
  // and the TUI thread is done with timer. Only use this when the callback is not going to be called again soon.
  auto wait_until_left = [](RawTimer const& timer, std::atomic<int> const& calls, int count) {
    while (calls < count)
      std::this_thread::sleep_for(1ms);
    timer.wait_until_idle();
  };

  //---------------------------------------------------------------------------
  // The owner thread releases the callback of a timer that was never started, that was stopped in time, and that expired.
  {
    std::atomic<int> calls{0};
    RawTimer timer([&]() { ++calls; });

    std::function<void()> released = timer.release_callback();
    CHECK(released);
    CHECK(!timer.release_callback());                   // The timer has no callback anymore.
    released();
    CHECK(calls == 1);

    timer.start(1h, std::move(released));
    timer.force_idle();                                 // Stopped in time.
    released = timer.release_callback();
    CHECK(released);
    CHECK(calls == 1);

    timer.start(1ms, std::move(released));
    wait_until_left(timer, calls, 2);
    timer.force_idle();                                 // Idle already.
    released = timer.release_callback();
    CHECK(released);
    released();
    CHECK(calls == 3);
  }

  //---------------------------------------------------------------------------
  // The owner thread stops a timer while its callback is being called, waits until it returned, then releases it.
  {
    CallbackPause callback_pause;
    callback_pause.reset();
    std::atomic<int> calls{0};
    RawTimer timer;

    timer.start(1ms, [&]() { ++calls; callback_pause.pause(); });
    callback_pause.wait_until_paused();
    CHECK(!timer.stop());
    callback_pause.resume();
    timer.wait_until_idle();
    CHECK(is_idle(timer.state_snapshot()));
    CHECK(timer.release_callback());
    CHECK(!timer.release_callback());
    CHECK(calls == 1);
  }

  //---------------------------------------------------------------------------
  // The callback of a one-shot timer releases itself, keeping the result alive by moving it out of the callback.
  {
    std::atomic<int> calls{0};
    std::function<void()> kept;                         // Written by the callback; read after the TUI thread is done with timer.
    RawTimer timer;

    timer.start(1ms, [&]() {
      // Copy what is needed from the captures: release_callback moves this closure.
      std::atomic<int>* const calls_ptr = &calls;
      std::function<void()>* const kept_ptr = &kept;
      RawTimer* const timer_ptr = &timer;
      // callback_oneshot is not running, so the callback may release itself.
      CHECK(timer_ptr->state_snapshot() == RawTimer::callback_oneshot);
      *kept_ptr = timer_ptr->release_callback();
      // Do not use the captures anymore.
      CHECK(timer_ptr->state_snapshot() == RawTimer::callback_oneshot);
      ++*calls_ptr;
    });
    wait_until_left(timer, calls, 1);
    CHECK(timer.state_snapshot() == RawTimer::idle);
    CHECK(kept);
    CHECK(!timer.release_callback());                   // The callback took it.

    // The timer can be given a new callback.
    timer.start(1ms, [&]() { ++calls; });
    wait_until_left(timer, calls, 2);
    CHECK(timer.release_callback());
  }

  //---------------------------------------------------------------------------
  // The callback of a one-shot timer releases itself and discards the result, which destroys the closure that is being executed.
  {
    std::atomic<int> calls{0};
    RawTimer timer;

    timer.start(1ms, [&]() {
      ++calls;
      static_cast<void>(timer.release_callback());
      // Do not use the captures anymore: the closure was destroyed.
    });
    wait_until_left(timer, calls, 1);
    CHECK(timer.state_snapshot() == RawTimer::idle);
    CHECK(!timer.release_callback());
  }

  //---------------------------------------------------------------------------
  // The callback of a periodic timer stops itself, so that it is no longer running, and then releases itself.
  {
    std::atomic<int> calls{0};
    std::function<void()> kept;
    RawTimer timer;

    timer.start(1ms, [&]() {
      // Copy what is needed from the captures: release_callback moves this closure.
      std::atomic<int>* const calls_ptr = &calls;
      std::function<void()>* const kept_ptr = &kept;
      RawTimer* const timer_ptr = &timer;
      if (*calls_ptr + 1 < 3)
      {
        ++*calls_ptr;
        return;
      }
      CHECK(timer_ptr->state_snapshot() == RawTimer::callback_running_periodic);
      CHECK(!timer_ptr->stop());
      CHECK(timer_ptr->state_snapshot() == RawTimer::callback_must_idle);
      *kept_ptr = timer_ptr->release_callback();
      // Do not use the captures anymore.
      ++*calls_ptr;
    }, true);
    wait_until_left(timer, calls, 3);
    CHECK(timer.state_snapshot() == RawTimer::idle);
    CHECK(!timer.get_expiration_point());               // Not in the running timers anymore.
    CHECK(kept);
    CHECK(!timer.release_callback());
    std::this_thread::sleep_for(5ms);
    CHECK(calls == 3);
  }

  //---------------------------------------------------------------------------
  // Race: the owner thread makes the timer idle at a random moment and releases the callback,
  // while the callback might have released itself already, or might be about to.
  {
    std::mt19937 rng(314);
    int released_by_owner = 0, released_by_callback = 0;
    for (int i = 0; i < iterations; ++i)
    {
      struct Context
      {
        std::atomic<int> calls{0};
        std::function<void()> kept;                     // Written by the callback, read after force_idle.
        RawTimer* timer{};
        bool release_in_callback{};
      } context;
      context.release_in_callback = rng() % 2;
      RawTimer timer;                                   // Destroyed before context.
      context.timer = &timer;

      timer.start(std::chrono::microseconds(rng() % 300), [ctx = &context]() {
        // Copy the only capture: release_callback moves this closure.
        Context* const context = ctx;
        context->calls.fetch_add(1);
        if (context->release_in_callback)
          context->kept = context->timer->release_callback();
      });
      std::this_thread::sleep_for(std::chrono::microseconds(rng() % 300));
      timer.force_idle();
      std::function<void()> released = timer.release_callback();
      bool const callback_released_itself = context.calls == 1 && context.release_in_callback;
      CHECK(static_cast<bool>(released) == !callback_released_itself);
      CHECK(static_cast<bool>(context.kept) == callback_released_itself);
      CHECK(!timer.release_callback());
      if (callback_released_itself)
        ++released_by_callback;
      else
        ++released_by_owner;
    }
    CHECK(released_by_owner > 0 && released_by_callback > 0);
    std::printf("release callback race: %d released by the owner thread, %d by the callback\n", released_by_owner, released_by_callback);
  }

  //---------------------------------------------------------------------------
  // The TUI thread is the owner thread of an idle timer that was never started:
  // the callback of another timer releases the callback of that timer.
  {
    std::atomic<int> calls{0};
    std::atomic<int> other_calls{0};
    RawTimer owned([&]() { ++calls; });                 // Handed over to the TUI thread by starting `other`.
    std::function<void()> released;                     // Written by the callback of `other`.
    RawTimer other;

    other.start(1ms, [&]() {
      // `owned` is idle, and this is not its callback.
      released = owned.release_callback();
      ++other_calls;
    });
    wait_until_left(other, other_calls, 1);
    CHECK(released);
    CHECK(!owned.release_callback());
    released();
    CHECK(calls == 1);
  }

  //---------------------------------------------------------------------------
  // The TUI thread is the owner thread of a timer that it started, and that expired:
  // a later callback of another timer releases the callback of that timer.
  {
    std::atomic<int> calls{0};
    std::atomic<int> other_calls{0};
    std::atomic<bool> done{false};                      // Set by the callback of `other` after it wrote `released`.
    RawTimer owned([&]() { ++calls; });                 // Handed over to the TUI thread by starting `other`.
    std::function<void()> released;                     // Written by the callback of `other`.
    RawTimer other;

    other.start(1ms, [&]() {
      if (other_calls++ == 0)
        owned.start(1ms);                               // Started by its owner, the TUI thread.
      else if (calls == 1 && !done)
      {
        // The callback of `owned` returned before this callback was called: `owned` is idle.
        CHECK(owned.state_snapshot() == RawTimer::idle);
        released = owned.release_callback();
        CHECK(!other.stop());
        done = true;
      }
    }, true);
    while (!done)
      std::this_thread::sleep_for(1ms);
    other.force_idle();
    CHECK(other.state_snapshot() == RawTimer::idle);
    CHECK(!owned.release_callback());
    released();
    CHECK(calls == 2);
  }

  std::puts("release callback ok");
}

// 11. The TUI thread releases the callbacks of the timers that it owns after TuiTimeoutHandler::stop. This thread plays the TUI thread.
//
// TuiTimeoutHandler::stop fakes an expiration of every running timer, which locks its callback for a moment, as the TUI thread does.
void test_release_callback_after_handler_stop()
{
  using RawTimer = ava::tui::TuiTimer;
  auto event_loop = std::make_shared<EventLoop>();
  TuiTimeoutHandler handler;
  handler.attach(TuiWakeup(event_loop, event_loop->watch_event()));

  std::atomic<int> calls{0};
  auto count = [&]() { ++calls; };
  RawTimer never(count), oneshot(count), periodic(count);

  oneshot.start(1h);
  periodic.start(1h, true);
  handler.stop();

  for (RawTimer* timer : {&never, &oneshot, &periodic})
  {
    CHECK(timer->stop());                               // Idle.
    std::function<void()> released = timer->release_callback();
    CHECK(released);
    CHECK(!timer->release_callback());
    released();
  }
  CHECK(calls == 3);
  std::puts("release callback after handler stop ok");
}

int main(int argc, char** argv)
{
  std::setvbuf(stdout, nullptr, _IOLBF, 0); // Preserve progress if CTest terminates a hung test.
  Debug(NAMESPACE_DEBUG::init());
  TuiThreadRegistration::make_calling_thread_the_tui_thread();

  int const scale = argc > 1 ? std::atoi(argv[1]) : 1;
  test_basic();
  test_order();
  test_handler_stop_states();
  test_handler_stop_concurrent();
  test_handler_stop();
  test_handler_destruction();
  test_wakeup();
  test_release_callback(1000 * scale);
  test_release_callback_after_handler_stop();
  test_stop_race(3000 * scale);
  test_destroy_race(3000 * scale);
  test_restart_and_destroy(300 * scale);
  test_many_threads(8, 1500 * scale);
  std::puts("ALL OK");
}

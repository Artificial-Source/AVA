// Scratch stress test for ava::tui::TuiTimer / TuiTimeoutHandler. Not part of the repository.
#include "sys.h"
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
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using ava::tui::TuiTimeoutHandler;
using ava::tui::TuiTimer;
using ava::tui::TuiWakeup;
using utils::threading::EventLoop;

#define CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "CHECK FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); std::abort(); } } while (0)

// Mimics TuiFrontEnd::run: expire at the top, then wait until the returned deadline.
struct Loop
{
  std::shared_ptr<EventLoop> event_loop = std::make_shared<EventLoop>();
  TuiTimeoutHandler handler;
  std::atomic<std::uint64_t> turns{0};
  std::atomic<bool> ready{false};
  std::thread thread;

  Loop()
  {
    thread = std::thread([this]() {
      EventLoop::Event const started_event = event_loop->watch_event();
      handler.attach(TuiWakeup(event_loop, started_event));
      ready = true;
      for (;;)
      {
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
  }
};

// 1. Basic: a timer expires once, not before its interval; has_expired/stop report it.
void test_basic()
{
  Loop loop;
  std::atomic<int> calls{0};
  TuiTimer timer([&]() { ++calls; });
  CHECK(timer.has_expired().is_false());
  CHECK(!timer.stop());
  auto const before = TuiTimer::now();
  timer.start(20ms);
  CHECK(timer.get_expiration_point() >= before + 20ms);
  while (!timer.has_expired().is_true())
    std::this_thread::sleep_for(1ms);
  CHECK(TuiTimer::now() >= before + 20ms);
  CHECK(calls == 1);
  CHECK(!timer.stop());
  // Stopped in time.
  timer.start(10s);
  CHECK(timer.has_expired().is_transitory_false());
  CHECK(timer.stop());
  CHECK(timer.stop());
  CHECK(timer.has_expired().is_false());
  CHECK(calls == 1);
  // New callback through start.
  std::atomic<int> other{0};
  timer.start(1ms, [&]() { ++other; });
  while (!timer.has_expired().is_true())
    std::this_thread::sleep_for(1ms);
  CHECK(calls == 1 && other == 1);
  auto released = timer.release_callback();
  CHECK(released);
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
    timers[i]->start(std::chrono::milliseconds(5 + i));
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
    timer.start(interval);
    std::this_thread::sleep_for(std::chrono::microseconds(rng() % 300));
    bool const prevented = timer.stop();
    if (prevented)
    {
      CHECK(calls == 0);
      CHECK(timer.has_expired().is_false());
      ++stopped;
      // Immediately start again: an old expiry must not call the callback early.
      timer.start(1h);
      std::this_thread::sleep_for(std::chrono::microseconds(rng() % 100));
      CHECK(calls == 0);
      CHECK(timer.stop());
    }
    else
    {
      timer.wait_for_possible_expire_to_finish();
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
      timer.start(std::chrono::microseconds(rng() % 200));
      std::this_thread::sleep_for(std::chrono::microseconds(rng() % 250));
    }
    int const calls = flag->load();
    CHECK(calls == 0 || calls == 2);                    // Never destroyed halfway the callback.
    alive.reset();                                      // TSan/ASan would catch a later use by the loop thread.
  }
  std::puts("destroy race ok");
}

// 5. A callback that restarts its own timer; another thread destroys it at a random moment.
void test_restart_and_destroy(int iterations)
{
  Loop loop;
  std::mt19937 rng(99);
  for (int i = 0; i < iterations; ++i)
  {
    auto count = std::make_unique<std::atomic<int>>(0);
    std::atomic<int>* const counter = count.get();
    {
      TuiTimer timer;
      TuiTimer* const self = &timer;
      timer.start(std::chrono::microseconds(50), [self, counter]() {
        counter->fetch_add(1);
        CHECK(self->has_expired().is_transitory_false());
        CHECK(!self->stop());
        self->start(std::chrono::microseconds(50));
      });
      std::this_thread::sleep_for(std::chrono::microseconds(rng() % 2000));
    }
    int const calls = counter->load();
    std::this_thread::sleep_for(std::chrono::microseconds(300));
    CHECK(counter->load() == calls);                    // No calls after the destructor returned.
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
      std::mt19937 rng(1000 + t);
      for (int i = 0; i < iterations; ++i)
      {
        std::atomic<int> calls{0};
        TuiTimer timer([&]() { ++calls; ++callbacks_total; });
        timer.start(std::chrono::microseconds(rng() % 400));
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
          if (timer.stop())
          {
            CHECK(calls == 0);
            ++prevented_total;
          }
          else
          {
            timer.wait_for_possible_expire_to_finish();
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

// 7. TuiTimeoutHandler::stop and destruction stop running timers; later starts stay stopped.
void test_handler_stop()
{
  std::atomic<int> calls{0};
  TuiTimer outlives([&]() { ++calls; });
  TuiTimer in_callback;
  {
    Loop loop;
    TuiTimer a([&]() { ++calls; });
    a.start(1h);
    outlives.start(1h);
    // Stop the handler from within a callback, as TuiSession::request_stop does, then try to restart.
    std::atomic<bool> done{false};
    in_callback.start(1ms, [&]() {
      loop.handler.stop();
      in_callback.start(1ms);
      done = true;
    });
    while (!done)
      std::this_thread::sleep_for(1ms);
    in_callback.wait_for_possible_expire_to_finish();
    CHECK(in_callback.has_expired().is_false());        // The restart was refused: it will not expire.
    CHECK(in_callback.stop());
    CHECK(a.has_expired().is_false());
    CHECK(a.stop());                                    // As if stop() was called and returned true.
    CHECK(outlives.stop());
    a.start(1ms);                                       // Left stopped.
    CHECK(a.has_expired().is_false());
    std::this_thread::sleep_for(5ms);
    CHECK(calls == 0);
  }
  // The handler is gone; stopping and destroying timers that are not running must not use it.
  CHECK(outlives.stop());
  std::puts("handler stop ok");
}

// 8. Destroying the handler with running timers.
void test_handler_destruction()
{
  std::atomic<int> calls{0};
  TuiTimer timer([&]() { ++calls; });
  {
    Loop loop;
    timer.start(1h);
    loop.join();
  }
  CHECK(timer.has_expired().is_false());
  CHECK(timer.stop());
  CHECK(calls == 0);
  {
    Loop loop;                                          // A new handler: the timer can be used again.
    timer.start(1ms);
    while (!timer.has_expired().is_true())
      std::this_thread::sleep_for(1ms);
    CHECK(calls == 1);
  }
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
  late.start(10s);
  std::this_thread::sleep_for(20ms);                    // The loop now sleeps until `late`.
  early.start(5ms);
  while (!early.has_expired().is_true())
    std::this_thread::sleep_for(1ms);
  auto const elapsed = TuiTimer::now() - t0;
  CHECK(elapsed < 2s);
  CHECK(late.stop());
  CHECK(calls == 1);
  std::puts("wakeup ok");
}

int main(int argc, char** argv)
{
  int const scale = argc > 1 ? std::atoi(argv[1]) : 1;
  test_basic();
  test_order();
  test_handler_stop();
  test_handler_destruction();
  test_wakeup();
  test_stop_race(3000 * scale);
  test_destroy_race(3000 * scale);
  test_restart_and_destroy(300 * scale);
  test_many_threads(8, 1500 * scale);
  std::puts("ALL OK");
}

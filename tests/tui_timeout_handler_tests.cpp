// Exercise OS readiness, wakeups and timer-driven owners without a terminal decoder or provider.
#include "sys.h"
#include "tests/support/TuiEventLoopFixture.h"
#include "tests/support/test_harness.h"
#include "ava/tui/Spinner.h"
#include "ava/tui/TuiTimeoutHandler.h"
#include "ava/tui/TuiTimer.h"
#include "ava/tui/composer_internal.h"
#include "ava/core/UniqueFd.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <functional>
#include <vector>
#include <fcntl.h>
#include <unistd.h>

namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using ava::tui::TuiTimeoutHandler;
using Fixture = tui_test_support::TuiEventLoopFixture;

// Test-thread RAII pipe for readiness and hangup cases; the loop borrows its read end.
class EventLoopPipe
{
 public:
  // Open both ends before constructing the loop; failure leaves valid() false.
  EventLoopPipe()
  {
    std::array<int, 2> descriptors{-1, -1};
    if (::pipe(descriptors.data()) != 0)
      return;
    read_.reset(descriptors[0]);
    write_.reset(descriptors[1]);
    valid_ = ::fcntl(read_.get(), F_SETFL, O_NONBLOCK) == 0 && ::fcntl(write_.get(), F_SETFL, O_NONBLOCK) == 0 &&
             ::fcntl(read_.get(), F_SETFD, FD_CLOEXEC) == 0 && ::fcntl(write_.get(), F_SETFD, FD_CLOEXEC) == 0;
  }

  // Test-thread admission check before any descriptor-dependent assertion.
  [[nodiscard]] bool valid() const { return valid_; }
  // Borrow the read descriptor while this fixture outlives its loop.
  [[nodiscard]] int input() const { return read_.get(); }
  // Test producer: make one byte readable without going through the wake channel.
  [[nodiscard]] bool publish() const { return ::write(write_.get(), "x", 1) == 1; }
  // Test-thread consumer: acknowledge one readable byte after the loop reports input.
  [[nodiscard]] bool consume() const
  {
    char value = 0;
    return ::read(read_.get(), &value, 1) == 1 && value == 'x';
  }
  // Test thread: create HUP while leaving the read end and buffered bytes alive.
  void close_writer() { write_.reset(); }

  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT

 private:
  ava::core::UniqueFd read_; // Test-owned input end; destroyed after the borrowing loop.
  ava::core::UniqueFd write_; // Test producer end; explicit close drives the HUP case.
  bool valid_ = false; // Construction result; immutable after setup on the test thread.
};

// Test-thread spinner sink that records published frame identities, not terminal output.
class SpinnerFrames
{
 public:
  // Spinner callback: retain each published phase for stop/restart assertions.
  void publish(std::size_t frame) { frames_.push_back(frame); }
  // Test-thread inspection after timer dispatch; borrow expires with the sink.
  [[nodiscard]] std::vector<std::size_t> const& frames() const { return frames_; }

  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT

 private:
  std::vector<std::size_t> frames_; // Test-thread callback history; no renderer is involved.
};

// Protect the spinner's starting phase, and avoid catch-up animation after a delayed turn.
void test_spinner_preserves_phase_and_skips_missed_ticks()
{
  EventLoopPipe pipe;
  if (!ava::tests::require(pipe.valid(), "create spinner test input pipe"))
    return;
  // The fixture provides the TuiTimeoutHandler that the spinner's TuiTimer uses; this thread is its TUI thread.
  Fixture event_loop(pipe.input());
  TuiTimeoutHandler& tui_timeout_handler = event_loop.tui_timeout_handler();
  SpinnerFrames frames;
  ava::tui::Spinner spinner(std::bind_front(&SpinnerFrames::publish, &frames));
  auto const before_start = Clock::now();
  spinner.start(7);
  auto const after_start = Clock::now();
  tui_timeout_handler.expire(before_start + 119ms);
  expect(frames.frames().empty() && ava::tui::detail::kProcessingIndicatorFrameDelay == 120ms,
         "spinner preserves the starting phase and schedules its first update after 120ms");
  tui_timeout_handler.expire(after_start + 120ms);
  tui_timeout_handler.expire(after_start + 900ms);
  expect(frames.frames() == std::vector<std::size_t>{8, 9}, "late spinner servicing advances one visible phase without catch-up frames");
  spinner.stop();
  tui_timeout_handler.expire(after_start + 1200ms);
  expect(frames.frames() == std::vector<std::size_t>{8, 9}, "stopping the spinner retires future phase publication");
}

// Protect stopping every timer from within a timer callback (as a session stop after a failed frame paint does).
// TuiTimeoutHandler::expire holds the lock on that callback, so TuiTimeoutHandler::stop must not take it again;
// a regression deadlocks this test instead of failing an expectation.
void test_stop_from_timer_callback()
{
  EventLoopPipe pipe;
  if (!ava::tests::require(pipe.valid(), "create stop-from-callback test input pipe"))
    return;
  Fixture event_loop(pipe.input());
  TuiTimeoutHandler& tui_timeout_handler = event_loop.tui_timeout_handler();
  std::size_t stopping_calls = 0;
  std::size_t other_calls = 0;
  bool stop_inside_callback_returned = true;
  ava::tui::TuiTimer other([&other_calls] { ++other_calls; });
  // A periodic timer, so that its callback runs in the callback_running_periodic state, which `stop` must end too.
  // It also restarts itself after stopping everything: that must leave it stopped.
  ava::tui::TuiTimer stopping;
  stopping.start(
      10ms,
      [&] {
        ++stopping_calls;
        tui_timeout_handler.stop();
        stop_inside_callback_returned = stopping.stop();
        stopping.start(10ms, true);
      },
      true);
  // Due at the same expiration point, but called after `stopping` because it was started later.
  other.start(10ms);
  auto const started = Clock::now();
  auto const deadline = tui_timeout_handler.expire(started + 1s);
  expect(stopping_calls == 1 && other_calls == 0 && !deadline,
         "stopping every timer from a timer callback returns, and no other expired timer is called anymore");
  expect(!stop_inside_callback_returned, "the timer whose callback stopped every timer stays inside its callback until that returns");
  expect(stopping.stop() && other.stop(), "every timer is idle once the stopping callback returned");
  stopping.start(0ms);
  other.start(0ms);
  expect(!tui_timeout_handler.expire(started + 2s) && stopping_calls == 1 && other_calls == 0 && !tui_timeout_handler.next_deadline(),
         "timers that are started after a stop from a timer callback stay stopped");
  // Destroying the timers here (and force_idle) waits for their callback locks: those must have been released.
  stopping.force_idle();
  other.force_idle();
}

// Protect publication before waiting and retain both notification and input readiness in one result.
void test_notification_before_wait_and_simultaneous_input()
{
  EventLoopPipe pipe;
  if (!ava::tests::require(pipe.valid(), "create notification test input pipe"))
    return;
  Fixture event_loop(pipe.input());
  TuiTimeoutHandler& tui_timeout_handler = event_loop.tui_timeout_handler();
  std::size_t fallback_ticks = 0;
  ava::tui::TuiTimer fallback([&fallback_ticks] { ++fallback_ticks; });
  auto wake = event_loop.wakeup();
  auto copied_wake = wake;

  // A fallback deadline bounds a regressed lost notification without requiring
  // another thread or a sleep to establish that publication preceded the wait.
  fallback.start(2s);
  auto const notification_deadline = fallback.get_expiration_point();
  wake.notify();
  copied_wake.notify();
  wake.notify();
  event_loop.wait();
  tui_timeout_handler.expire(Clock::now());
  if (!ava::tests::require(fallback_ticks == 0 && event_loop.notified(), "notifications published before wait wake it without reaching the fallback deadline"))
    return;

  // Only the first wait needs a long watchdog. With the notification already
  // consumed, even a short real deadline must be the next reason to wake up.
  if (!ava::tests::require(
          notification_deadline && fallback.get_expiration_point() == notification_deadline && tui_timeout_handler.next_deadline() == notification_deadline,
          "the first wake preserves the pending watchdog deadline"))
    return;
  fallback.force_idle();
  fallback.start(50ms);
  event_loop.wait();
  tui_timeout_handler.expire(Clock::now());
  if (!ava::tests::require(fallback_ticks == 1 && !event_loop.notified(), "repeated notifications coalesce and are consumed by one wait"))
    return;

  if (!ava::tests::require(pipe.publish(), "publish a final byte alongside a fresh notification"))
    return;
  fallback.start(2s);
  auto const input_deadline = fallback.get_expiration_point();
  copied_wake.notify();
  event_loop.wait();
  tui_timeout_handler.expire(Clock::now());
  if (!ava::tests::require(fallback_ticks == 1 && event_loop.notified() && pipe.consume(),
                           "simultaneous input and a fresh wake return together without consuming the input byte"))
    return;
  if (!ava::tests::require(input_deadline && fallback.get_expiration_point() == input_deadline && tui_timeout_handler.next_deadline() == input_deadline,
                           "simultaneous readiness preserves the pending watchdog deadline"))
    return;
  fallback.force_idle();
  fallback.start(50ms);
  event_loop.wait();
  tui_timeout_handler.expire(Clock::now());
  expect(fallback_ticks == 2 && !event_loop.notified(), "simultaneous fd readiness does not leave its notification pending for another wait");
}

// Protect the final readable bytes when hangup and input arrive together.
void test_hangup_preserves_final_input()
{
  EventLoopPipe pipe;
  if (!ava::tests::require(pipe.valid(), "create hangup test input pipe"))
    return;
  Fixture event_loop(pipe.input());
  if (!ava::tests::require(pipe.publish(), "publish input before terminal hangup"))
    return;
  pipe.close_writer();
  event_loop.wait(Fixture::Wait::ReadyOnly);
  expect(event_loop.terminal_hangup() && !event_loop.terminal_error() && pipe.consume(), "terminal hangup preserves the final readable byte");
  event_loop.wait(Fixture::Wait::ReadyOnly);
  expect(event_loop.terminal_hangup() && !event_loop.terminal_error(), "terminal hangup stays observable after final input is drained");
}

// Protect safe notification through an expired weak wake handle.
void test_retired_wakeup()
{
  EventLoopPipe pipe;
  if (!ava::tests::require(pipe.valid(), "create retired wakeup test input pipe"))
    return;
  ava::tui::TuiWakeup retired_wake;
  retired_wake.notify();
  {
    Fixture event_loop(pipe.input());
    retired_wake = event_loop.wakeup();
  }
  // Expired capabilities must remain safe to call without retaining a loop or
  // touching a destroyed session. The wake API deliberately exposes no mailbox.
  auto retired_copy = retired_wake;
  retired_wake.notify();
  retired_copy.notify();
}

}  // namespace

// Public owner contracts also cover inbox changes used by the event loop.
// Run the direct inbox and dispatcher contracts from their separate test file.
void run_tui_runtime_owner_tests();

// Run the runtime owner contracts, then spinner, readiness and wakeup regressions without decoding terminal input.
void run_tui_timeout_handler_tests()
{
  run_tui_runtime_owner_tests();
  test_spinner_preserves_phase_and_skips_missed_ticks();
  test_stop_from_timer_callback();
  test_notification_before_wait_and_simultaneous_input();
  test_hangup_preserves_final_input();
  test_retired_wakeup();
}

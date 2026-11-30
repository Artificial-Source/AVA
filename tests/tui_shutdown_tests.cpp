// Exercise value-only TUI shutdown outcome composition.
#include "sys.h"
#include "tests/support/test_harness.h"
#include "ava/tui/ActiveRunOutcome.h"

namespace {

void test_outcome()
{
  using ava::tui::ActiveRunOutcome;
  auto const continuing = ActiveRunOutcome::continue_session();
  auto const closed = ActiveRunOutcome::close_session();
  expect(!continuing.break_loop() && !continuing.cleanup_failed() && !closed.cleanup_failed(), "ordinary outcomes contain no cleanup failure");
  auto const cleanup = continuing.with_cleanup_failure();
  expect(cleanup.break_loop() && cleanup.cleanup_failed(), "cleanup failure requests exit");
  auto const closed_cleanup = closed.with_cleanup_failure();
  auto const twice = closed_cleanup.with_cleanup_failure();
  for (auto const& result : {closed_cleanup, twice})
    expect(result.break_loop() && result.cleanup_failed(), "cleanup failure composes with close and is idempotent");
  expect(!continuing.break_loop() && !continuing.cleanup_failed(), "cleanup modifier leaves its source value unchanged");
}

} // namespace

void run_tui_shutdown_tests()
{
  test_outcome();
}

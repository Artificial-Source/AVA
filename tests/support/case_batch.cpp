#include "sys.h"
#include "tests/support/case_batch.h"
#include "tests/support/process_test_support.h"
#include "tests/support/test_timeout.h"
#include "ava/debug/print_members_on.h"
#include "ava/core/UniqueFd.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <iostream>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

namespace ava::tests {
namespace {

// Progress packets are separate from arbitrary stdout/stderr bytes. When capturing, the worker waits at
// each boundary until the parent has drained the log pipe, so no bytes from the next case can get ahead.
enum class Event : std::uint8_t
{
  begin,
  pass,
  fail
};

struct Progress
{
  std::size_t index;
  Event event;

  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT
};

void flush_output()
{
  std::cout.flush();
  std::cerr.flush();
  std::fflush(stdout);
  std::fflush(stderr);
}

[[noreturn]] void run_child(CaseBatch const& batch, std::size_t first, int control, ava::core::UniqueFd const& output) noexcept
{
  rlimit const no_core{.rlim_cur = 0, .rlim_max = 0};
  static_cast<void>(::setrlimit(RLIMIT_CORE, &no_core));
  if (output && (::dup2(output.get(), STDOUT_FILENO) < 0 || ::dup2(output.get(), STDERR_FILENO) < 0))
    ::_exit(1);

  auto send = [&](std::size_t index, Event event) {
    flush_output();
    Progress const progress{.index = index, .event = event};
    ssize_t written = 0;
    do
      written = ::write(control, &progress, sizeof(progress));
    while (written < 0 && errno == EINTR);
    if (written != sizeof(progress))
      ::_exit(1);
    if (output)
    {
      char ack{};
      ssize_t received = 0;
      do
        received = ::read(control, &ack, 1);
      while (received < 0 && errno == EINTR);
      if (received != 1)
        ::_exit(1);
    }
  };
  auto run = [&] {
    for (std::size_t index = first; index < batch.size; ++index)
    {
      if (std::chrono::steady_clock::now() >= batch.deadline)
        break;
      send(index, Event::begin);
      bool passed = false;
      try
      {
        passed = batch.run(index);
      }
      catch (std::exception const& error)
      {
        std::cerr << "exception: " << error.what() << '\n';
      }
      catch (...)
      {
        std::cerr << "unexpected exception\n";
      }
      send(index, passed ? Event::pass : Event::fail);
    }
  };
  bool success = true;
  if (batch.with_fixture)
    success = batch.with_fixture(run);
  else
    run();
  flush_output();
  ::_exit(success ? 0 : 1);
}

// Snapshot only the bytes already queued. A noisy writer must not keep us in the drain loop past a deadline,
// and even after killing a worker we must not wait for EOF from a descendant that inherited stdout.
void drain_output(int log, std::string& text)
{
  int pending = 0;
  while (::ioctl(log, FIONREAD, &pending) < 0)
    if (errno != EINTR)
      throw std::system_error(errno, std::generic_category(), "measure case output");

  constexpr auto limit = std::size_t{4} * 1024 * 1024;
  while (pending > 0)
  {
    auto const count = std::min(limit / 8, static_cast<std::size_t>(pending));
    // Drop a chunk from the middle, preserving both the first diagnostics and the final failure.
    if (text.size() + count > limit)
      text.replace(limit / 2, limit / 4, "\n[case output truncated]\n");
    auto const start = text.size();
    int error = 0;
    text.resize_and_overwrite(start + count, [&](char* buffer, std::size_t size) {
      auto const tail = std::span(buffer, size).subspan(start);
      auto const bytes = ::read(log, tail.data(), tail.size());
      if (bytes < 0)
      {
        error = errno;
        return start;
      }
      return start + static_cast<std::size_t>(bytes);
    });
    if (error == EINTR)
      continue;
    if (error != 0)
      throw std::system_error(error, std::generic_category(), "read case output");
    if (text.size() == start)
      throw std::runtime_error("incomplete case output");
    pending -= static_cast<int>(text.size() - start);
  }
}

// A false return is EOF or the deadline. In either case the owner still has to wait for (or kill) the child.
bool read_progress(int control, Progress& progress, int log, std::string& text, std::chrono::steady_clock::time_point deadline)
{
  std::array descriptors{pollfd{.fd = control, .events = POLLIN, .revents = 0}, pollfd{.fd = log, .events = POLLIN, .revents = 0}};
  for (;;)
  {
    auto const remaining = deadline - std::chrono::steady_clock::now();
    auto const ms = std::chrono::ceil<std::chrono::milliseconds>(remaining).count();
    int const ready =
        ::poll(descriptors.data(), descriptors.size(), static_cast<int>(std::clamp<std::chrono::milliseconds::rep>(ms, 0, std::numeric_limits<int>::max())));
    if (ready < 0 && errno != EINTR)
      throw std::system_error(errno, std::generic_category(), "poll case progress");
    if (ready <= 0 || descriptors[0].revents == 0)
    {
      if (std::chrono::steady_clock::now() >= deadline)
        return false;
      if (ready > 0)
      {
        drain_output(log, text);
        if ((descriptors[1].revents & POLLHUP) != 0)
          descriptors[1].fd = -1;
      }
      continue;
    }
    auto const bytes = ::read(control, &progress, sizeof(progress));
    if (bytes < 0 && errno == EINTR)
      continue;
    if (bytes == 0 || (bytes < 0 && errno == ECONNRESET))
      return false;
    if (bytes < 0)
      throw std::system_error(errno, std::generic_category(), "read case progress");
    if (bytes != sizeof(progress))
      throw std::runtime_error("incomplete case progress record");
    return true;
  }
}

void acknowledge(int control)
{
  while (::send(control, "x", 1, MSG_NOSIGNAL) < 0)
  {
    if (errno == EPIPE || errno == ECONNRESET)
      return;  // The worker died at the boundary. Preserve the result and collect its exit status.
    if (errno != EINTR)
      throw std::system_error(errno, std::generic_category(), "acknowledge case progress");
  }
}

CaseResult interrupted_case(std::optional<int> status)
{
  if (!status && errno == ETIMEDOUT)
    return {.outcome = CaseOutcome::timed_out, .verdict = "HANG", .output = {}};
  if (!status)
    return {.outcome = CaseOutcome::crashed, .verdict = std::string("waitpid: ") + std::strerror(errno), .output = {}};
  if (WIFSIGNALED(*status) && WTERMSIG(*status) == SIGALRM)
    return {.outcome = CaseOutcome::timed_out, .verdict = "HANG", .output = {}};
  if (WIFSIGNALED(*status) && WTERMSIG(*status) == SIGABRT)
    return {.outcome = CaseOutcome::aborted, .verdict = "ABORT", .output = {}};
  if (WIFSIGNALED(*status))
    return {.outcome = CaseOutcome::crashed, .verdict = std::string("CRASH (") + ::strsignal(WTERMSIG(*status)) + ")", .output = {}};
  return {.outcome = CaseOutcome::crashed, .verdict = "CRASH (exit code " + std::to_string(WEXITSTATUS(*status)) + ")", .output = {}};
}

void run_from(CaseBatch const& batch, std::size_t& next, CaseBatchSummary& summary)
{
  std::array<int, 2> pair{};
  if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair.data()) != 0)
    throw std::system_error(errno, std::generic_category(), "create case progress channel");
  ava::core::UniqueFd parent_control(pair[0]);
  ava::core::UniqueFd child_control(pair[1]);
  ava::core::UniqueFd log;
  ava::core::UniqueFd output;
  if (batch.output != CaseOutput::inherit)
  {
    if (::pipe2(pair.data(), O_CLOEXEC) != 0)
      throw std::system_error(errno, std::generic_category(), "create case output pipe");
    log.reset(pair[0]);
    output.reset(pair[1]);
  }
  flush_output();
  pid_t const child = ::fork();
  if (child < 0)
    throw std::system_error(errno, std::generic_category(), "fork case batch");
  if (child == 0)
  {
    parent_control.reset();
    log.reset();
    run_child(batch, next, child_control.get(), output);
  }
  ScopedChild owner(child);
  child_control.reset();
  output.reset();
  ++summary.child_processes;
  std::string text;
  auto report = [&](CaseResult result) {
    if (log && (result.outcome != CaseOutcome::passed || batch.output == CaseOutput::all))
      result.output = std::move(text);
    ++summary.counts.at(static_cast<std::size_t>(result.outcome));
    batch.report(next, result);
    ++next;
  };
  bool active = false;
  auto const next_deadline = [&] { return std::min(batch.deadline, now_plus_seconds(batch.timeout)); };
  auto deadline = next_deadline();
  Progress progress{};
  while (read_progress(parent_control.get(), progress, log.get(), text, deadline))
  {
    bool const begin = progress.event == Event::begin;
    if (progress.index != next || next == batch.size || begin == active)
      throw std::runtime_error("unexpected case progress record");
    if (log)
    {
      drain_output(log.get(), text);
      acknowledge(parent_control.get());
    }
    if (!begin)
    {
      bool const passed = progress.event == Event::pass;
      report({.outcome = passed ? CaseOutcome::passed : CaseOutcome::failed, .verdict = passed ? "PASS" : "FAIL", .output = {}});
    }
    active = begin;
    text.clear();
    deadline = next_deadline();
  }
  auto const status = owner.wait_until(deadline);
  if (!active && status && WIFEXITED(*status) && WEXITSTATUS(*status) == 0 && (next == batch.size || std::chrono::steady_clock::now() >= batch.deadline))
    return;
  auto result = interrupted_case(status);
  if (log)
    drain_output(log.get(), text);
  if (active)
    report(std::move(result));
  else
  {
    ++summary.child_failures;
    std::cerr << "ERROR: child failed outside a case after " << next << " of " << batch.size << " (" << result.verdict << ")\n";
    std::cerr << text;
  }
}

}  // namespace

CaseBatchSummary run_case_batch(CaseBatch const& batch)
{
  CaseBatchSummary summary;
  std::size_t next = 0;
  try
  {
    while (next < batch.size && std::chrono::steady_clock::now() < batch.deadline)
    {
      auto const first = next;
      run_from(batch, next, summary);
      if (first == next)  // Fixture startup failed. Retrying the same suffix forever cannot make progress.
        break;
    }
  }
  catch (std::exception const& error)
  {
    ++summary.child_failures;
    std::cerr << "ERROR: case batch stopped after " << next << " of " << batch.size << ": " << error.what() << '\n';
  }
  summary.not_run = batch.size - next;
  if (summary.not_run != 0 && std::chrono::steady_clock::now() >= batch.deadline)
    std::cerr << "ERROR: batch deadline reached; " << summary.not_run << " of " << batch.size << " cases not run\n";
  summary.exit_code = std::cmp_equal(summary.counts[0], batch.size) && summary.child_failures == 0 ? 0 : 1;
  return summary;
}

}  // namespace ava::tests

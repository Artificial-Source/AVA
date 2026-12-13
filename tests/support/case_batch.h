#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <functional>
#include <string>

namespace ava::tests {

// ThreadSanitizer runs a background thread. A forked worker that creates threads can be stranded on a runtime lock.
#if defined(__SANITIZE_THREAD__)
inline constexpr bool kRunningUnderTSan = true;
#elif defined(__has_feature)
inline constexpr bool kRunningUnderTSan = __has_feature(thread_sanitizer);
#else
inline constexpr bool kRunningUnderTSan = false;
#endif

enum class CaseOutcome
{
  passed,
  failed,
  aborted,
  crashed,
  timed_out
};

struct CaseResult
{
  CaseOutcome outcome;
  std::string verdict;
  std::string output;
};

enum class CaseOutput
{
  inherit,
  failures,
  all
};

struct CaseBatch
{
  std::size_t size;
  std::chrono::milliseconds timeout;
  std::function<bool(std::size_t)> run;
  std::function<void(std::size_t, CaseResult const&)> report;
  // Optional child-local setup and teardown around the entire remaining batch.
  bool (*with_fixture)(std::function<void()> const&) = nullptr;
  CaseOutput output = CaseOutput::inherit;
  // Shared by setup, all cases, restarts and teardown. Use now_plus_seconds() for a finite deadline.
  std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max();
};

struct CaseBatchSummary
{
  std::array<int, 5> counts{};  // In CaseOutcome order.
  int child_processes = 0;
  int child_failures = 0;  // Failures outside a case (including setup/teardown).
  std::size_t not_run = 0;
  int exit_code = 0;
};

// Call only from a single-threaded parent. A healthy child runs all cases, including those after a failed check.
// The parent reports each case in order, kills and reaps a stalled child, and resumes after an interrupted case.
[[nodiscard]] CaseBatchSummary run_case_batch(CaseBatch const& batch);

}  // namespace ava::tests

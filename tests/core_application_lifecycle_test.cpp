#include "sys.h"
#include "ava/app/signal_policy.h"
#include "ava/tui/terminal/MouseEvent.h"
#include "ava/core/Application.h"
#include "ava/core/thread.h"

#include <csignal>
#include <cstdlib>
#include <future>
#include <iostream>
#include <optional>
#include <string_view>
#include <fcntl.h>
#include <pthread.h>
#include <sys/resource.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <unistd.h>

namespace {

constexpr int lifecycle_child_setup_failed = 125;
constexpr int lifecycle_child_still_dumpable = 126;

int failures = 0;

// Record a scenario failure without aborting so ordinary lifecycle cleanup can still be exercised.
void check(bool condition, std::string_view description)
{
  if (condition)
    return;
  ++failures;
  std::cerr << "FAIL: " << description << '\n';
}

// Supply the minimal concrete Application used by one isolated lifecycle scenario.
class TestApplication final : public ava::core::Application
{
 public:
  TestApplication() : ava::core::Application(CWDEBUG_ONLY(false)) { }
  [[nodiscard]] std::string_view application_name() const noexcept override { return "test application"; }

 private:
  // The lifecycle scenarios never run an interactive TUI.
  ava::tui::TuiFrontEnd& get_tui_frontend() override { AI_NEVER_REACHED }
};

// Own initialized streams for newterm scenarios without requiring a live terminal.
class TerminalStreams
{
 public:
  TerminalStreams() : input_(std::tmpfile()), output_(std::tmpfile())
  {
    check(input_ != nullptr && output_ != nullptr, "terminal lifecycle fixture opens temporary input and output streams");
  }

  TerminalStreams(TerminalStreams const&) = delete;
  TerminalStreams& operator=(TerminalStreams const&) = delete;

  ~TerminalStreams()
  {
    if (input_ != nullptr)
      static_cast<void>(std::fclose(input_));
    if (output_ != nullptr)
      static_cast<void>(std::fclose(output_));
  }

  [[nodiscard]] bool valid() const { return input_ != nullptr && output_ != nullptr; }
  FILE* input() const { return input_; }
  FILE* output() const { return output_; }

 private:
  FILE* input_;
  FILE* output_;
};

// Provide a recognizable unrelated disposition without performing non-async-signal-safe work.
void unrelated_signal_handler(int) noexcept
{
}

// Read one process-wide signal disposition for contract checks.
struct sigaction read_signal_action(int signal_number)
{
  struct sigaction action{};
  check(::sigaction(signal_number, nullptr, &action) == 0, "sigaction reads the requested disposition");
  return action;
}

// Install a simple handler with a non-default flag so preservation checks include the complete disposition.
void install_test_signal_action(int signal_number)
{
  struct sigaction action{};
  action.sa_handler = unrelated_signal_handler;
  action.sa_flags = SA_RESTART;
  ::sigemptyset(&action.sa_mask);
  check(::sigaction(signal_number, &action, nullptr) == 0, "sigaction installs the test disposition");
}

// Return the calling thread's mask for main- and worker-thread inheritance checks.
sigset_t current_thread_signal_mask()
{
  sigset_t mask{};
  check(::pthread_sigmask(SIG_SETMASK, nullptr, &mask) == 0, "pthread_sigmask reads the current thread signal mask");
  return mask;
}

// Convert sigismember's tri-state result into a scenario predicate.
bool signal_is_blocked(sigset_t const& mask, int signal_number)
{
  return ::sigismember(&mask, signal_number) == 1;
}

// Establish unrelated mask and disposition state that Application must preserve.
void establish_unrelated_signal_state()
{
  install_test_signal_action(SIGUSR1);
  sigset_t mask = current_thread_signal_mask();
  ::sigaddset(&mask, SIGUSR1);
  ::sigdelset(&mask, SIGUSR2);
  check(::pthread_sigmask(SIG_SETMASK, &mask, nullptr) == 0, "test precondition installs unrelated signal mask bits");
}

// Disable core handling before a scenario intentionally triggers a lifecycle assertion.
int prepare_expected_death()
{
  rlimit const core_limit{.rlim_cur = 0, .rlim_max = 0};
  if (::setrlimit(RLIMIT_CORE, &core_limit) != 0)
    return lifecycle_child_setup_failed;
#ifdef __linux__
  if (::prctl(PR_SET_DUMPABLE, 0L, 0L, 0L, 0L) != 0)
    return lifecycle_child_setup_failed;
  if (::prctl(PR_GET_DUMPABLE, 0L, 0L, 0L, 0L) != 0)
    return lifecycle_child_still_dumpable;
#endif
  return EXIT_SUCCESS;
}

// Verify that a live Application publishes its concrete process singleton.
void scenario_initialized_instance()
{
  TestApplication application;
  auto const& instance = ava::core::Application::instance();
  check(&instance == &application && instance.application_name() == "test application",
        "Application publishes its initialized concrete instance and virtual application name");
}

// Exercise the contract that singleton access before Application construction is rejected.
void scenario_instance_before_initialize()
{
  static_cast<void>(ava::core::Application::instance());
}

// Exercise the contract that singleton access after ordinary destruction is rejected.
void scenario_instance_after_destruction()
{
  {
    TestApplication application;
  }
  static_cast<void>(ava::core::Application::instance());
}

// Exercise the contract that constructing a second simultaneously live Application is rejected.
void scenario_duplicate_live_instance()
{
  TestApplication first;
  TestApplication second;
  static_cast<void>(first);
  static_cast<void>(second);
}

// Verify ignored startup policy, activation, SIGHUP delivery, permanent SIGPIPE suppression, and atomic claims in one Application lifetime.
void scenario_signal_construction()
{
  establish_unrelated_signal_state();
  struct sigaction default_action{};
  default_action.sa_handler = SIG_DFL;
  ::sigemptyset(&default_action.sa_mask);
  check(::sigaction(SIGINT, &default_action, nullptr) == 0 && ::sigaction(SIGTERM, &default_action, nullptr) == 0 &&
            ::sigaction(SIGHUP, &default_action, nullptr) == 0 && ::sigaction(SIGPIPE, &default_action, nullptr) == 0,
        "signal construction starts with default process-signal dispositions");

  TestApplication application;
  auto const interrupt_action = read_signal_action(SIGINT);
  auto const terminate_action = read_signal_action(SIGTERM);
  auto const hangup_action = read_signal_action(SIGHUP);
  auto const pipe_action = read_signal_action(SIGPIPE);
  auto const unrelated_action = read_signal_action(SIGUSR1);
  auto const startup_mask = current_thread_signal_mask();
  check(interrupt_action.sa_handler == SIG_IGN && terminate_action.sa_handler == SIG_IGN && hangup_action.sa_handler == SIG_IGN &&
            pipe_action.sa_handler == SIG_IGN,
        "Application construction deliberately ignores reserved process signals until policy selection");
  check(unrelated_action.sa_handler == unrelated_signal_handler && (unrelated_action.sa_flags & SA_RESTART) != 0,
        "Application construction preserves an unrelated signal disposition");
  check(signal_is_blocked(startup_mask, SIGINT) && signal_is_blocked(startup_mask, SIGTERM) && signal_is_blocked(startup_mask, SIGHUP) &&
            signal_is_blocked(startup_mask, SIGPIPE) && signal_is_blocked(startup_mask, SIGUSR1) && !signal_is_blocked(startup_mask, SIGUSR2),
        "Application construction blocks process signals without changing unrelated mask bits");

  check(::raise(SIGINT) == 0 && ::raise(SIGTERM) == 0 && ::raise(SIGHUP) == 0, "foreground signals can be raised while startup keeps them blocked");
  check(!ava::core::Signals::received(ava::core::Signals::to_mask(SIGINT) | ava::core::Signals::to_mask(SIGTERM) | ava::core::Signals::to_mask(SIGHUP)),
        "signals raised under the ignored startup disposition do not set shared bits");

  application.signals_manager().activate_handlers({SIGHUP, SIGINT, SIGTERM});
  auto const active_mask = current_thread_signal_mask();
  check(!signal_is_blocked(active_mask, SIGINT) && !signal_is_blocked(active_mask, SIGTERM) && !signal_is_blocked(active_mask, SIGHUP) &&
            signal_is_blocked(active_mask, SIGUSR1) && !signal_is_blocked(active_mask, SIGUSR2),
        "activation unblocks only the selected foreground signals in its calling thread");
  check(::raise(SIGINT) == 0 && ::raise(SIGTERM) == 0 && ::raise(SIGHUP) == 0, "active foreground signals reach the shared callback");
  check(ava::core::Signals::received(ava::core::Signals::to_mask(SIGINT) | ava::core::Signals::to_mask(SIGTERM) | ava::core::Signals::to_mask(SIGHUP)),
        "activation records SIGINT, SIGTERM, and SIGHUP bits");
  check(ava::core::Signals::try_obtain(SIGINT) && ava::core::Signals::received(ava::core::Signals::to_mask(SIGTERM)) &&
            !ava::core::Signals::try_obtain(SIGINT) && ava::core::Signals::try_obtain(SIGTERM) && ava::core::Signals::try_obtain(SIGHUP) &&
            !ava::core::Signals::try_obtain(SIGHUP),
        "atomic signal claim clears only its selected bit and a second claim is false");

  auto const active_pipe_action = read_signal_action(SIGPIPE);
  check(active_pipe_action.sa_handler == SIG_IGN && signal_is_blocked(active_mask, SIGPIPE),
        "foreground-signal activation leaves SIGPIPE permanently ignored and blocked");
}

// Verify that selecting conventional signal delivery for immediate output does not restore or unblock SIGPIPE.
void scenario_signal_immediate_output()
{
  TestApplication application;
  ava::app::apply_invocation_signal_policy(ava::app::InvocationMode::ImmediateOutput);

  auto const terminate_action = read_signal_action(SIGTERM);
  auto const pipe_action = read_signal_action(SIGPIPE);
  auto const mask = current_thread_signal_mask();
  check(terminate_action.sa_handler == SIG_DFL && !signal_is_blocked(mask, SIGTERM), "immediate-output policy restores conventional SIGTERM delivery");
  check(pipe_action.sa_handler == SIG_IGN && signal_is_blocked(mask, SIGPIPE), "immediate-output policy leaves SIGPIPE permanently ignored and blocked");
}

// Verify ordinary teardown blocks and ignores foreground signals, preserves unrelated state, and clears recorded bits.
void scenario_signal_teardown()
{
  establish_unrelated_signal_state();
  install_test_signal_action(SIGINT);
  install_test_signal_action(SIGTERM);
  {
    TestApplication application;
    auto const interrupt_action = read_signal_action(SIGINT);
    auto const terminate_action = read_signal_action(SIGTERM);
    check(interrupt_action.sa_handler == SIG_IGN && terminate_action.sa_handler == SIG_IGN,
          "Application construction replaces prior foreground dispositions with its ignored startup policy");
    check(!ava::core::Signals::received(ava::core::Signals::to_mask(SIGINT) | ava::core::Signals::to_mask(SIGTERM)),
          "Application construction starts without recorded signal bits");
    application.signals_manager().activate_handlers({SIGINT, SIGTERM});
    check(::raise(SIGINT) == 0 && ::raise(SIGTERM) == 0, "the Application handler receives both foreground signals");
    check(ava::core::Signals::received(ava::core::Signals::to_mask(SIGINT) | ava::core::Signals::to_mask(SIGTERM)),
          "the Application handler records both foreground signals");
    // Leave both bits set so ordinary destruction must establish the clear-bit postcondition.
  }

  auto const unrelated_action = read_signal_action(SIGUSR1);
  auto const teardown_mask = current_thread_signal_mask();
  check(!signal_is_blocked(teardown_mask, SIGUSR2), "ordinary Application destruction does not block unrelated signals");
  check(unrelated_action.sa_handler == unrelated_signal_handler && (unrelated_action.sa_flags & SA_RESTART) != 0,
        "ordinary Application destruction preserves an unrelated signal disposition");
}

// Verify a production worker inherits startup blocking and is joined before its Application is destroyed.
void scenario_joined_worker()
{
  TestApplication application;
  std::promise<sigset_t> startup_mask_promise;
  std::future<sigset_t> startup_mask_future = startup_mask_promise.get_future();
  std::promise<void> main_activated_promise;
  std::shared_future<void> main_activated = main_activated_promise.get_future().share();
  std::promise<sigset_t> active_mask_promise;
  std::future<sigset_t> active_mask_future = active_mask_promise.get_future();
  std::promise<void> release_promise;
  std::shared_future<void> release = release_promise.get_future().share();

  auto worker = ava::core::JoinThread::create("signal_lifecycle_worker", [&] {
    startup_mask_promise.set_value(current_thread_signal_mask());
    main_activated.wait();
    active_mask_promise.set_value(current_thread_signal_mask());
    release.wait();
  });
  auto const worker_startup_mask = startup_mask_future.get();
  application.signals_manager().activate_handlers({SIGINT, SIGTERM});
  main_activated_promise.set_value();
  auto const worker_active_mask = active_mask_future.get();
  auto const main_active_mask = current_thread_signal_mask();
  check(signal_is_blocked(worker_startup_mask, SIGINT) && signal_is_blocked(worker_startup_mask, SIGTERM),
        "worker inherits both foreground signals blocked from Application construction");
  check(signal_is_blocked(worker_active_mask, SIGINT) && signal_is_blocked(worker_active_mask, SIGTERM) && !signal_is_blocked(main_active_mask, SIGINT) &&
            !signal_is_blocked(main_active_mask, SIGTERM),
        "main-thread activation leaves the worker blocked while unblocking the caller");
  release_promise.set_value();
  worker.join();
  check(!worker.joinable(), "the production worker is joined before Application destruction");
}

#ifdef CWDEBUG
enum class WrongThreadTerminalOperation
{
  application_accessor,
  retained_window,
  retained_context,
  static_context,
  mouse_event,
};

// Initialize terminal state on main, then exercise one terminal API from a worker.
void scenario_wrong_thread_terminal_operation(WrongThreadTerminalOperation operation)
{
  static_cast<void>(::setenv("TERM", "xterm-256color", 1));
  TerminalStreams streams;
  if (!streams.valid())
    return;

  TestApplication application;
  application.initialize_terminal_context(streams.output(), streams.input());
  auto* retained_context = &application.terminal_context();
  auto* retained_window = &retained_context->stdscr();
  auto worker = ava::core::JoinThread::create("wrong_thread_terminal_operation", [&] {
    switch (operation)
    {
      case WrongThreadTerminalOperation::application_accessor:
        static_cast<void>(application.terminal_context());
        break;
      case WrongThreadTerminalOperation::retained_window:
        static_cast<void>(retained_window->getyx());
        break;
      case WrongThreadTerminalOperation::retained_context:
        static_cast<void>(retained_context->rows());
        break;
      case WrongThreadTerminalOperation::static_context:
        static_cast<void>(ava::tui::terminal::Context::have_direct_color());
        break;
      case WrongThreadTerminalOperation::mouse_event:
        static_cast<void>(ava::tui::terminal::get_mouse_event());
        break;
    }
  });

  // If the expected assertion did not terminate this helper, join before Application destruction on main.
  worker.join();
}
#endif

#if CW_DEBUG && defined(__linux__)
// Verify destroying Application while a synchronized worker remains live triggers the single-thread invariant.
void scenario_live_worker_destruction()
{
  std::optional<TestApplication> application;
  application.emplace();
  std::promise<void> ready_promise;
  std::future<void> ready = ready_promise.get_future();
  std::promise<void> release_promise;
  std::shared_future<void> release = release_promise.get_future().share();
  auto worker = ava::core::JoinThread::create("live_application_destructor_worker", [&] {
    ready_promise.set_value();
    release.wait();
  });
  ready.get();
  application.reset();
  // If the target destructor returns, release and join so thread destruction cannot produce a false-positive abort.
  release_promise.set_value();
  worker.join();
}
#endif

// Return whether the named scenario intentionally exercises an abort contract.
bool is_expected_death_scenario(std::string_view scenario)
{
  return scenario == "instance-before-initialize" || scenario == "instance-after-destruction" || scenario == "duplicate-live-instance" ||
         scenario == "live-worker-destruction" || scenario == "terminal-accessor-wrong-thread" || scenario == "retained-window-wrong-thread" ||
         scenario == "retained-context-wrong-thread" || scenario == "static-context-wrong-thread" || scenario == "mouse-event-wrong-thread";
}

// Dispatch exactly one lifecycle scenario so every Application starts in a fresh process.
bool run_scenario(std::string_view scenario)
{
  if (scenario == "initialized-instance")
    scenario_initialized_instance();
  else if (scenario == "instance-before-initialize")
    scenario_instance_before_initialize();
  else if (scenario == "instance-after-destruction")
    scenario_instance_after_destruction();
  else if (scenario == "duplicate-live-instance")
    scenario_duplicate_live_instance();
  else if (scenario == "signal-construction")
    scenario_signal_construction();
  else if (scenario == "signal-immediate-output")
    scenario_signal_immediate_output();
  else if (scenario == "signal-teardown")
    scenario_signal_teardown();
  else if (scenario == "joined-worker")
    scenario_joined_worker();
#ifdef CWDEBUG
  else if (scenario == "terminal-accessor-wrong-thread")
    scenario_wrong_thread_terminal_operation(WrongThreadTerminalOperation::application_accessor);
  else if (scenario == "retained-window-wrong-thread")
    scenario_wrong_thread_terminal_operation(WrongThreadTerminalOperation::retained_window);
  else if (scenario == "retained-context-wrong-thread")
    scenario_wrong_thread_terminal_operation(WrongThreadTerminalOperation::retained_context);
  else if (scenario == "static-context-wrong-thread")
    scenario_wrong_thread_terminal_operation(WrongThreadTerminalOperation::static_context);
  else if (scenario == "mouse-event-wrong-thread")
    scenario_wrong_thread_terminal_operation(WrongThreadTerminalOperation::mouse_event);
#endif
#if CW_DEBUG && defined(__linux__)
  else if (scenario == "live-worker-destruction")
    scenario_live_worker_destruction();
#endif
  else
    return false;
  return true;
}

} // namespace

int main(int argc, char** argv)
{
  if (argc != 2)
  {
    std::cerr << "usage: ava_core_application_lifecycle_test <scenario>\n";
    return 2;
  }

  std::string_view const scenario = argv[1];
  if (is_expected_death_scenario(scenario))
  {
    int const setup_result = prepare_expected_death();
    if (setup_result != EXIT_SUCCESS)
      return setup_result;
  }
  if (!run_scenario(scenario))
  {
    std::cerr << "unknown lifecycle scenario: " << scenario << '\n';
    return 2;
  }
  return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

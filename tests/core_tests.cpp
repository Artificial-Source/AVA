#include "sys.h"
#include "tests/support/terminal_test_support.h"
#include "tests/support/test_harness.h"
#include "tests/support/tui_test_support.h"
#include "ava/core/Application.h"
#include "ava/core/path.h"
#include "ava/core/trusted_home.h"
#ifdef CWDEBUG
#include "ava/debug/libcwd_output_sink.h"
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <fcntl.h>
#include <sys/ioctl.h>
#ifdef __linux__
#include <linux/magic.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#endif
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include "debug.h"

void run_core_mode_tests();
void run_core_utf8_tests();
void run_core_fd_helpers_tests();
void run_test_harness_tests();
void run_diagnostics_tests();
void run_acp_tests(std::string_view group);
void run_session_tests();
void run_session_run_controller_tests();
void run_session_title_coordinator_tests();
void run_branch_summary_coordinator_tests();
void run_subagent_coordinator_tests();
void run_subagent_delivery_manager_tests();
void run_core_json_permission_tests();
void run_curl_transport_process_tests(std::string_view group);
void run_clipboard_image_process_tests(std::string_view group);
void run_app_command_classification_tests();
void run_app_command_registry_tests();
void run_tools_tests();
void run_config_context_auth_oauth_tests();
void run_provider_config_tests();
void run_provider_user_catalog_tests();
void run_provider_builtin_generic_tests();
void run_command_tests();
void run_app_compaction_tests();
void run_app_interactive_tests();
void run_app_print_tests();
void run_app_event_serialization_tests();
void run_app_rpc_queue_tests();
void run_app_rpc_resolver_tests();
void run_app_rpc_tests();
void run_app_runtime_tests();
void run_app_event_bus_tests();
void run_provider_openai_tests();
void run_provider_anthropic_tests();
void run_provider_gemini_tests();
void run_provider_smoke_boundary_tests();
void run_provider_live_smoke_tests();
void run_agent_loop_resilience_tests();
void run_agent_loop_tests();
void run_agent_tool_dispatcher_tests();
void run_agent_todo_tests();
void run_tool_scheduler_tests();
void run_lsp_tests(std::string_view group);
void run_plugin_tests();
void run_plugin_runner_process_tests();
void run_plugin_ui_tests();
void run_process_adoption_posix_tests();
void run_process_capability_posix_tests();
void run_process_deadline_tests(std::string_view group);
void run_process_environment_tests();
void run_process_launch_protocol_posix_tests();
void run_process_monitor_tests();
void run_process_readiness_tests();
void run_process_supervisor_tests();
void run_process_supervisor_posix_tests();
void run_mcp_tests(std::string_view group);
void run_mermaid_render_coordinator_tests();
// Reentry and retry guarantees exercise real coordinator/bridge synchronization.
void run_mermaid_notification_tests();
void run_tui_shutdown_tests();
void run_permission_rules_tests();
void run_tui_composer_tests();
void run_tui_timeout_handler_tests();
void run_tui_event_block_tests();
void run_tui_pending_request_tests();
void run_terminal_horizontal_layout_tests();
void run_terminal_paragraph_tests();
void run_terminal_window_tests();
void run_tui_window_manager_tests();
void run_tui_terminal_lifecycle_protocol_tests();
void run_tui_terminal_mouse_sgr_tests(int master_fd);
void prepare_terminal_keyboard_input_mode_test_case(std::string_view, FILE*, FILE*);
void run_terminal_keyboard_input_mode_test_case(std::string_view);
void prepare_terminal_mouse_input_mode_test_case(std::string_view, FILE*, FILE*);
void run_terminal_mouse_input_mode_test_case(std::string_view);
void verify_terminal_mouse_input_mode_test_case(std::string_view, FILE* output);
void prepare_terminal_color_test_case(std::string_view, FILE*, FILE*);
void run_terminal_color_test_case(std::string_view);
void prepare_tui_terminal_virtual_smoke_test_case(std::string_view, FILE*, FILE*);
void run_tui_terminal_virtual_smoke_test_case(std::string_view);
void run_tui_composer_rendering_terminal_test_case(std::string_view);
bool is_tui_paste_security_case(std::string_view);
void run_tui_prompt_callback_lock_test_case(std::string_view);
void run_tui_mermaid_missing_notifier_test();
void run_run_observer_tests();
void run_runtime_diagnostics_tests();
void run_containment_tests();
#ifdef CWDEBUG
void run_debug_tests();
#endif

namespace {

struct TestSuite
{
  std::string_view name;
  void (*run)();
  void (*run_with_pty)(int master_fd) = nullptr;
  void (*run_group)(std::string_view group) = nullptr;
  std::span<std::string_view const> groups = {};
};

// These groups inspect process-wide state (environment, descriptor limits
// or waitpid(-1)). Let CTest overlap them in separate processes, not threads.
constexpr std::array<std::string_view, 9> kAcpGroups{"protocol", "sessions", "history", "pagination", "permissions", "client", "peer", "delivery", "fail_stop"};
constexpr std::array<std::string_view, 4> kCurlGroups{"transport", "progress", "deadline_eof", "deadline_sink_error"};
constexpr std::array<std::string_view, 3> kClipboardGroups{"helpers", "list_deadline", "image_deadline"};
constexpr std::array<std::string_view, 3> kLspGroups{"protocol", "requests", "startup"};
constexpr std::array<std::string_view, 3> kMcpGroups{"broker", "stdio", "lifecycle"};
constexpr std::array<std::string_view, 2> kProcessDeadlineGroups{"running", "launch"};

constexpr std::array kTestSuites{
    TestSuite{"core_mode", run_core_mode_tests},
    TestSuite{"core_utf8", run_core_utf8_tests},
    TestSuite{"core_fd_helpers", run_core_fd_helpers_tests},
    TestSuite{"test_harness", run_test_harness_tests},
    TestSuite{"diagnostics", run_diagnostics_tests},
    TestSuite{.name = "acp", .run = nullptr, .run_group = run_acp_tests, .groups = kAcpGroups},
    TestSuite{"session", run_session_tests},
    TestSuite{"session_run_controller", run_session_run_controller_tests},
    TestSuite{"session_title_coordinator", run_session_title_coordinator_tests},
    TestSuite{"branch_summary_coordinator", run_branch_summary_coordinator_tests},
    TestSuite{"subagent_coordinator", run_subagent_coordinator_tests},
    TestSuite{"subagent_delivery_manager", run_subagent_delivery_manager_tests},
    TestSuite{"core_json_permission", run_core_json_permission_tests},
    TestSuite{.name = "curl_transport_process", .run = nullptr, .run_group = run_curl_transport_process_tests, .groups = kCurlGroups},
    TestSuite{.name = "clipboard_image_process", .run = nullptr, .run_group = run_clipboard_image_process_tests, .groups = kClipboardGroups},
    TestSuite{"app_command_classification", run_app_command_classification_tests},
    TestSuite{"app_command_registry", run_app_command_registry_tests},
    TestSuite{"tools", run_tools_tests},
    TestSuite{"config_context_auth_oauth", run_config_context_auth_oauth_tests},
    TestSuite{"provider_config", run_provider_config_tests},
    TestSuite{"provider_user_catalog", run_provider_user_catalog_tests},
    TestSuite{"provider_builtin_generic", run_provider_builtin_generic_tests},
    TestSuite{"command", run_command_tests},
    TestSuite{"app_compaction", run_app_compaction_tests},
    TestSuite{"app_interactive", run_app_interactive_tests},
    TestSuite{"app_print", run_app_print_tests},
    TestSuite{"app_event_serialization", run_app_event_serialization_tests},
    TestSuite{"app_event_bus", run_app_event_bus_tests},
    TestSuite{"app_rpc_queue", run_app_rpc_queue_tests},
    TestSuite{"app_rpc_resolver", run_app_rpc_resolver_tests},
    TestSuite{"app_rpc", run_app_rpc_tests},
    TestSuite{"app_runtime", run_app_runtime_tests},
    TestSuite{"provider_openai", run_provider_openai_tests},
    TestSuite{"provider_anthropic", run_provider_anthropic_tests},
    TestSuite{"provider_gemini", run_provider_gemini_tests},
    TestSuite{"provider_smoke_boundary", run_provider_smoke_boundary_tests},
    TestSuite{"provider_live_smoke", run_provider_live_smoke_tests},
    TestSuite{"agent_loop_resilience", run_agent_loop_resilience_tests},
    TestSuite{"agent_loop", run_agent_loop_tests},
    TestSuite{"agent_tool_dispatcher", run_agent_tool_dispatcher_tests},
    TestSuite{"agent_todo", run_agent_todo_tests},
    TestSuite{"tool_scheduler", run_tool_scheduler_tests},
    TestSuite{.name = "lsp", .run = nullptr, .run_group = run_lsp_tests, .groups = kLspGroups},
    TestSuite{"plugin", run_plugin_tests},
    TestSuite{"plugin_runner_process", run_plugin_runner_process_tests},
    TestSuite{"plugin_ui", run_plugin_ui_tests},
    TestSuite{"process_adoption_posix", run_process_adoption_posix_tests},
    TestSuite{"process_capability_posix", run_process_capability_posix_tests},
    TestSuite{.name = "process_deadline", .run = nullptr, .run_group = run_process_deadline_tests, .groups = kProcessDeadlineGroups},
    TestSuite{"process_environment", run_process_environment_tests},
    TestSuite{"process_launch_protocol_posix", run_process_launch_protocol_posix_tests},
    TestSuite{"process_monitor", run_process_monitor_tests},
    TestSuite{"process_readiness", run_process_readiness_tests},
    TestSuite{"process_supervisor", run_process_supervisor_tests},
    TestSuite{"process_supervisor_posix", run_process_supervisor_posix_tests},
    TestSuite{.name = "mcp", .run = nullptr, .run_group = run_mcp_tests, .groups = kMcpGroups},
    TestSuite{"mermaid_render", run_mermaid_render_coordinator_tests},
    TestSuite{"mermaid_notifications", run_mermaid_notification_tests},
    TestSuite{"tui_shutdown", run_tui_shutdown_tests},
    TestSuite{"permission_rules", run_permission_rules_tests},
    TestSuite{"tui_composer", run_tui_composer_tests},
    TestSuite{"tui_timeout_handler", run_tui_timeout_handler_tests},
    TestSuite{"tui_event_block", run_tui_event_block_tests},
    TestSuite{"tui_pending_requests", run_tui_pending_request_tests},
    TestSuite{"terminal_horizontal_layout", run_terminal_horizontal_layout_tests},
    TestSuite{"terminal_paragraph", run_terminal_paragraph_tests},
    TestSuite{"terminal_window", run_terminal_window_tests},
    TestSuite{"tui_window_manager", run_tui_window_manager_tests},
    TestSuite{"tui_terminal_geometry", run_tui_terminal_lifecycle_protocol_tests},
    TestSuite{"tui_terminal_mouse_sgr", nullptr, run_tui_terminal_mouse_sgr_tests},
    TestSuite{"run_observer", run_run_observer_tests},
    TestSuite{"runtime_diagnostics", run_runtime_diagnostics_tests},
    TestSuite{"containment", run_containment_tests},
#ifdef CWDEBUG
    TestSuite{"debug", run_debug_tests},
#endif
};

using TerminalCasePrepare = void (*)(std::string_view, FILE*, FILE*);
using TerminalCaseRun = void (*)(std::string_view);
using TerminalCaseVerify = void (*)(std::string_view, FILE* output);

struct IsolatedTerminalSuite
{
  std::string_view name;
  std::span<std::string_view const> cases;
  TerminalCasePrepare prepare;
  TerminalCaseRun run;
  TerminalCaseVerify verify;
};

constexpr std::array<std::string_view, 14> kKeyboardCases{
    "escape_delay_default", "escape_delay_configured", "kitty_reply",        "fallback_reply",      "modify_other_keys_reply",
    "unrelated_input",      "startup_input_replay",    "split_utf8_replay",  "invalid_utf8",        "handoff_input",
    "destructor_stop",      "scoped_timeout_nesting",  "split_paste_replay", "handoff_queue_order",
};
constexpr std::array<std::string_view, 2> kMouseCases{"context_lifecycle", "handoff_lifecycle"};
constexpr std::array<std::string_view, 5> kColorCases{"srgb_round_trip", "osc4_protocol", "mutable_palette", "xterm_indexed", "portable_pairs"};
constexpr std::array<std::string_view, 6> kVirtualTerminalCases{"baseline", "no_color", "screen", "tmux", "kitty", "wezterm"};
// Each prompt-wakeup case gets its own terminal and independent readiness state.
constexpr std::array<std::string_view, 11> kComposerRenderingCases{"search_tail",
                                                                   "changed_session",
                                                                   "session_transition",
                                                                   "atomic_search",
                                                                   "message_navigation",
                                                                   "message_navigation_empty",
                                                                   "settings_archive_and_color_pairs",
                                                                   "screen_window",
                                                                   "paste_security",
                                                                   "prompt_completion_wakeup_permission",
                                                                   "prompt_completion_wakeup_question"};
constexpr std::array<std::string_view, 5> kPromptCallbackCases{"prompt_audit_replacement", "prompt_audit_copy", "prompt_question_copy",
                                                               "prompt_question_admission", "prompt_event_block"};
// The deliberate assertion case is accepted only for explicit single-case dispatch.
// Keeping it out of this list prevents aggregate runs from executing the expected death.
constexpr std::array<std::string_view, 0> kMermaidContractCases{};

// Prepare the same xterm and display defaults as the composer suite before the isolated case initializes ncurses.
void prepare_tui_composer_rendering_terminal_test_case(std::string_view, FILE* input, FILE*)
{
  prepare_xterm_test_input(*input);
  static_cast<void>(setenv("TERM", "xterm-256color", 1));
  static_cast<void>(setenv("NO_COLOR", "", 1));
  static_cast<void>(setenv("AVA_TUI_THEME", "", 1));
  static_cast<void>(setenv("COLORFGBG", "", 1));
  static_cast<void>(setenv("AVA_TUI_TMUX_HYPERLINKS", "", 1));
}

constexpr std::array kIsolatedTerminalSuites{
    IsolatedTerminalSuite{"terminal_keyboard_input_mode", kKeyboardCases, prepare_terminal_keyboard_input_mode_test_case,
                          run_terminal_keyboard_input_mode_test_case, nullptr},
    IsolatedTerminalSuite{"terminal_mouse_input_mode", kMouseCases, prepare_terminal_mouse_input_mode_test_case, run_terminal_mouse_input_mode_test_case,
                          verify_terminal_mouse_input_mode_test_case},
    IsolatedTerminalSuite{"terminal_color", kColorCases, prepare_terminal_color_test_case, run_terminal_color_test_case, nullptr},
    IsolatedTerminalSuite{"tui_terminal_virtual_smoke", kVirtualTerminalCases, prepare_tui_terminal_virtual_smoke_test_case,
                          run_tui_terminal_virtual_smoke_test_case, nullptr},
    IsolatedTerminalSuite{"tui_composer_rendering", kComposerRenderingCases, prepare_tui_composer_rendering_terminal_test_case,
                          run_tui_composer_rendering_terminal_test_case, nullptr},
    IsolatedTerminalSuite{"tui_prompt_callback_lock", kPromptCallbackCases, prepare_tui_composer_rendering_terminal_test_case,
                          run_tui_prompt_callback_lock_test_case, nullptr},
    IsolatedTerminalSuite{"tui_mermaid_contract", kMermaidContractCases, prepare_tui_composer_rendering_terminal_test_case,
                          [](std::string_view) { run_tui_mermaid_missing_notifier_test(); }, nullptr},
};

// Own the test executable's Application lifecycle and install its per-suite
// libcwd sink before core::Application initializes debugging and allocators.
//
// The suite token determines the private log filename in CWDEBUG builds. The
// sink and Application remain process-owned for the complete test run.
class TestRunnerApplication final : public ava::core::Application
{
 public:
  explicit TestRunnerApplication(CWDEBUG_ONLY(std::string_view debug_suite_token)) : ava::core::Application(CWDEBUG_ONLY(prepare_debug(debug_suite_token)))
  {
#ifdef CWDEBUG
    if (s_marker_pending_)
    {
      Dout(dc::notice, "AVA libcwd routing marker: suite=" << debug_suite_token);
      s_marker_pending_ = false;
    }
#endif
  }

  [[nodiscard]] std::string_view application_name() const noexcept override { return "ava_tests"; }

 private:
  // The test runner never runs an interactive TUI; code that fetches the frontend gets that of the current TuiFrontEndFixture.
  ava::tui::TuiFrontEnd& get_tui_frontend() override
  {
    ava::tui::TuiFrontEnd* frontend = tui_test_support::current_tui_frontend();
    // The tested code uses core::Application::tui_frontend(): construct a tui_test_support::TuiFrontEndFixture first.
    ASSERT(frontend != nullptr);
    return *frontend;
  }

 public:
#ifdef CWDEBUG
  // Return false only when the requested private debug destination could not be prepared safely.
  [[nodiscard]] static bool debug_setup_succeeded() noexcept { return s_output_sink_->setup_succeeded(); }

  // Return the private debug destination setup error, or an empty string after successful setup.
  [[nodiscard]] static std::string const& debug_setup_error() noexcept { return s_output_sink_->setup_error(); }
#endif

  // Can't print ava::core::Application.
  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT

 private:
#ifdef CWDEBUG
  // Install the process-owned per-suite sink and return whether it requires
  // libcwd initialization. The defensive reuse path avoids replacing a sink.
  static bool prepare_debug(std::string_view debug_suite_token)
  {
    if (s_output_sink_)
      return false;
    s_output_sink_ = std::make_unique<ava::debug::LibcwdOutputSink>("ava_tests." + std::string(debug_suite_token));
    s_marker_pending_ = s_output_sink_->enabled();
    return s_output_sink_->enabled();
  }

  static std::unique_ptr<ava::debug::LibcwdOutputSink> s_output_sink_;
  static bool s_marker_pending_;
#endif
};

#ifdef CWDEBUG
//static
std::unique_ptr<ava::debug::LibcwdOutputSink> TestRunnerApplication::s_output_sink_;
//static
bool TestRunnerApplication::s_marker_pending_ = false;
#endif

bool has_group(TestSuite const& suite, std::string_view group)
{
  return std::ranges::find(suite.groups, group) != suite.groups.end();
}

// Accept the deliberate assertion case only for explicit single-case dispatch.
// It is absent from suite.cases, so aggregate runs never execute an expected death.
bool has_terminal_case(IsolatedTerminalSuite const& suite, std::string_view test_case)
{
  return std::ranges::find(suite.cases, test_case) != suite.cases.end() || (suite.name == "tui_composer_rendering" && is_tui_paste_security_case(test_case)) ||
         (suite.name == "tui_mermaid_contract" && test_case == "mermaid_missing_notifier");
}

// Return the ordinary suite descriptor matching `name`, or null when it is not registered.
TestSuite const* find_test_suite(std::string_view name)
{
  for (auto const& suite : kTestSuites)
  {
    if (suite.name == name)
      return &suite;
  }
  return nullptr;
}

// Return the isolated terminal suite descriptor matching `name`, or null for an ordinary suite.
IsolatedTerminalSuite const* find_isolated_terminal_suite(std::string_view name)
{
  for (auto const& suite : kIsolatedTerminalSuites)
  {
    if (suite.name == name)
      return &suite;
  }
  return nullptr;
}

// Report whether an ordinary suite needs the process Application's terminal Context.
bool is_direct_terminal_suite(std::string_view name)
{
  return name == "tui_composer" || name == "terminal_horizontal_layout" || name == "terminal_paragraph" || name == "terminal_window" ||
         name == "tui_terminal_geometry" || name == "tui_terminal_mouse_sgr";
}

// Run a registered suite, passing the fixture's master descriptor only to PTY-backed tests that request it.
void run_suite(TestSuite const& suite, int master_fd = -1, std::string_view group = {})
{
  ava::tests::clear_skip();
  try
  {
    if (suite.run_group)
    {
      if (group.empty())
      {
        for (auto const part : suite.groups)
          suite.run_group(part);
      }
      else
        suite.run_group(group);
    }
    else if (suite.run_with_pty)
      suite.run_with_pty(master_fd);
    else
      suite.run();
  }
  catch (std::exception const& ex)
  {
    expect(false, std::string(suite.name) + " tests threw: " + ex.what());
  }
  catch (...)
  {
    expect(false, std::string(suite.name) + " tests threw an unknown exception");
  }

  int const failures = ava::tests::failures();
  if (failures == 0 && ava::tests::skip_requested() && !ava::tests::all_cases_skipped())
  {
    std::cout << suite.name << " tests passed with " << ava::tests::skipped_case_count() << " skipped case(s)\n";
    return;
  }
  if (failures == 0 && ava::tests::skip_requested())
  {
    std::cout << suite.name << " tests skipped: " << ava::tests::skip_message() << '\n';
  }
  else if (failures == 0)
  {
    std::cout << suite.name << " tests passed\n";
  }
}

// Run one isolated terminal case through the same exception boundary as ordinary suites.
void run_isolated_terminal_case(IsolatedTerminalSuite const& suite, std::string_view test_case)
{
  ava::tests::clear_skip();
  try
  {
    suite.run(test_case);
  }
  catch (std::exception const& ex)
  {
    expect(false, std::string(suite.name) + "." + std::string(test_case) + " threw: " + ex.what());
  }
  catch (...)
  {
    expect(false, std::string(suite.name) + "." + std::string(test_case) + " threw an unknown exception");
  }
}

// Use only for disposable fixtures. Keep storage, crash recovery, package,
// executable and aggregate tests on their normal paths.
void select_fixture_tmpdir(std::string_view suite, std::string_view group)
{
#ifdef __linux__
  bool const disposable = suite == "app_print" || suite == "app_rpc_queue" || suite == "app_rpc_resolver" || suite == "app_interactive" ||
                          suite == "app_command_registry" || suite == "agent_loop_resilience" || (suite == "acp" && group == "pagination");
  if (!disposable)
    return;
  if (std::getenv("TMPDIR") || std::getenv("TMP") || std::getenv("TEMP") || std::getenv("TEMPDIR"))
    return;

  // Leave headroom for concurrent suites on small container mounts, and
  // never treat a non-sticky shared directory as /tmp.
  constexpr char scratch[] = "/dev/shm";
  struct stat directory{};
  struct statfs mount{};
  if (::lstat(scratch, &directory) == 0 && S_ISDIR(directory.st_mode) && directory.st_uid == 0 && (directory.st_mode & S_ISVTX) != 0 &&
      ::access(scratch, W_OK | X_OK) == 0 && ::statfs(scratch, &mount) == 0 && mount.f_type == TMPFS_MAGIC && mount.f_bsize > 0 && mount.f_ffree >= 4096 &&
      mount.f_bavail > (16 * 1024 * 1024) / static_cast<unsigned long>(mount.f_bsize))
    static_cast<void>(::setenv("TMPDIR", scratch, 0));
#else
  static_cast<void>(suite);
  static_cast<void>(group);
#endif
}

struct OwnedTestFixtureGuard
{
  // Create streams before initialization so setup can preload replies consumed by Context startup.
  void prepare_terminal_streams()
  {
    terminal_input.emplace();
    terminal_output.emplace();
  }

  // Create process-lifetime PTY streams before the Application initializes ncurses.
  void prepare_terminal_pty_streams()
  {
    saved_stdout = ::dup(STDOUT_FILENO);
    master_fd = ::posix_openpt(O_RDWR | O_NOCTTY);
    if (saved_stdout < 0 || master_fd < 0 || ::grantpt(master_fd) != 0 || ::unlockpt(master_fd) != 0)
      throw std::runtime_error("failed to create terminal test PTY");
    char* slave_name = ::ptsname(master_fd);
    int const slave_fd = slave_name == nullptr ? -1 : ::open(slave_name, O_RDWR | O_NOCTTY);
    int const output_fd = slave_fd < 0 ? -1 : ::dup(slave_fd);
    winsize size{};
    size.ws_row = 24;
    size.ws_col = 80;
    if (slave_fd < 0 || output_fd < 0 || ::ioctl(slave_fd, TIOCSWINSZ, &size) != 0 || ::dup2(slave_fd, STDOUT_FILENO) < 0)
      throw std::runtime_error("failed to configure terminal test PTY");
    pty_input = ::fdopen(slave_fd, "r+");
    pty_output = ::fdopen(output_fd, "w");
    if (pty_input == nullptr || pty_output == nullptr)
      throw std::runtime_error("failed to open terminal test PTY streams");
  }

  // Initialize the Application-owned Context exactly once from process-lifetime streams.
  void initialize_terminal_for(TestRunnerApplication& application) { application.initialize_terminal_context(output(), input()); }

  // Return the prepared process terminal input stream.
  FILE* input() { return pty_input != nullptr ? pty_input : terminal_input->get(); }

  // Return the prepared process terminal output stream.
  FILE* output() { return pty_output != nullptr ? pty_output : terminal_output->get(); }

  // Return the owned PTY master used to inject test input into the Application's terminal.
  int master() const { return master_fd; }

  // Release PTY resources only after the Application and its Context have been destroyed.
  ~OwnedTestFixtureGuard() noexcept
  {
    if (pty_input != nullptr)
      static_cast<void>(std::fclose(pty_input));
    if (pty_output != nullptr)
      static_cast<void>(std::fclose(pty_output));
    if (saved_stdout >= 0)
    {
      static_cast<void>(::dup2(saved_stdout, STDOUT_FILENO));
      static_cast<void>(::close(saved_stdout));
    }
    if (master_fd >= 0)
      static_cast<void>(::close(master_fd));
    static_cast<void>(cleanup_owned_test_directories());
  }

 private:
  std::optional<ScopedTmpFile> terminal_input;
  std::optional<ScopedTmpFile> terminal_output;
  FILE* pty_input = nullptr;
  FILE* pty_output = nullptr;
  int master_fd = -1;
  int saved_stdout = -1;
};

// Configure one ordinary terminal suite before Context initialization.
void prepare_direct_terminal_suite(std::string_view suite_name, OwnedTestFixtureGuard& fixtures)
{
  if (suite_name == "tui_terminal_geometry" || suite_name == "tui_terminal_mouse_sgr")
  {
    // Match the mouse regression's original Ghostty preference before Context caches terminfo at startup.
    char const* term = "xterm-256color";
    if (suite_name == "tui_terminal_mouse_sgr" && ::access("/usr/share/terminfo/x/xterm-ghostty", R_OK) == 0)
      term = "xterm-ghostty";
    static_cast<void>(setenv("TERM", term, 1));
    if (suite_name == "tui_terminal_mouse_sgr")
    {
      static_cast<void>(setenv("TMUX", "", 1));
      static_cast<void>(setenv("TERM_PROGRAM", "", 1));
    }
    fixtures.prepare_terminal_pty_streams();
    return;
  }

  fixtures.prepare_terminal_streams();
  static_cast<void>(setenv("TERM", "xterm-256color", 1));
  prepare_xterm_test_input(*fixtures.input());
}

// Run one ava_tests child and fold its result into the parent no-argument or aggregate-suite run.
void run_test_child(std::string_view suite_name, std::optional<std::string_view> test_case = std::nullopt)
{
  pid_t const pid = ::fork();
  if (pid == 0)
  {
    if (test_case)
      ::execl("/proc/self/exe", "ava_tests", suite_name.data(), test_case->data(), static_cast<char*>(nullptr));
    else
      ::execl("/proc/self/exe", "ava_tests", suite_name.data(), static_cast<char*>(nullptr));
    _exit(127);
  }
  if (pid < 0)
  {
    expect(false, "failed to fork isolated test process for " + std::string(suite_name));
    return;
  }

  int status = 0;
  pid_t wait_result;
  do
  {
    wait_result = ::waitpid(pid, &status, 0);
  }
  while (wait_result < 0 && errno == EINTR);
  bool const passed = wait_result == pid && WIFEXITED(status) && (WEXITSTATUS(status) == 0 || WEXITSTATUS(status) == 77);
  expect(passed, "isolated test process failed for " + std::string(suite_name) + (test_case ? "." + std::string(*test_case) : std::string{}));
}

// Run all cases in a suite through fresh processes so Context initialization cannot leak between cases.
void run_isolated_terminal_suite(IsolatedTerminalSuite const& suite)
{
  for (std::string_view const test_case : suite.cases)
    run_test_child(suite.name, test_case);
}

int finalize_test_run(bool report_all_passed, bool allow_skip)
{
  static_cast<void>(cleanup_owned_test_directories());
  int const failures = ava::tests::failures();
  if (failures != 0)
  {
    std::cerr << failures << " test failure(s)\n";
    return 1;
  }
  allow_skip = allow_skip && ava::tests::all_cases_skipped();
  if (allow_skip && ava::tests::skip_requested())
    return 77;
  if (report_all_passed)
    std::cout << "ava tests passed\n";
  return 0;
}

} // namespace

int main(int argc, char** argv)
{
  if (argc > 3)
  {
    std::cerr << "usage: ava_tests [suite [case]]\n";
    return 2;
  }

  std::string_view const requested_suite = argc >= 2 ? argv[1] : "";
  std::string_view const requested_case = argc == 3 ? argv[2] : "";
  TestSuite const* const ordinary_suite = argc >= 2 ? find_test_suite(requested_suite) : nullptr;
  IsolatedTerminalSuite const* const isolated_suite = argc >= 2 ? find_isolated_terminal_suite(requested_suite) : nullptr;
  bool const selected_group = argc == 3 && ordinary_suite && has_group(*ordinary_suite, requested_case);
  bool const unknown_case = argc == 3 && !selected_group && (!isolated_suite || !has_terminal_case(*isolated_suite, requested_case));
  bool const unknown_suite = argc == 2 && ordinary_suite == nullptr && isolated_suite == nullptr;

  if (ordinary_suite && !unknown_case)
    select_fixture_tmpdir(requested_suite, requested_case);

  OwnedTestFixtureGuard owned_fixtures;
  bool const initialize_direct_terminal = argc == 2 && ordinary_suite != nullptr && is_direct_terminal_suite(ordinary_suite->name);
  bool const pure_color_case = requested_suite == "terminal_color" && (requested_case == "srgb_round_trip" || requested_case == "osc4_protocol");
  bool const initialize_isolated_terminal = argc == 3 && !unknown_case && isolated_suite != nullptr && !pure_color_case;
  try
  {
    if (initialize_direct_terminal)
      prepare_direct_terminal_suite(ordinary_suite->name, owned_fixtures);
    else if (initialize_isolated_terminal)
    {
      owned_fixtures.prepare_terminal_streams();
      isolated_suite->prepare(requested_case, owned_fixtures.input(), owned_fixtures.output());
    }
  }
  catch (std::exception const& ex)
  {
    std::cerr << "failed to prepare terminal test fixture: " << ex.what() << '\n';
    return 1;
  }

#ifdef CWDEBUG
  // Only names accepted by the suite and case registries may enter a log filename.
  std::string debug_suite_token = "invalid";
  if (argc == 1)
    debug_suite_token = "all";
  else if (!unknown_suite && !unknown_case)
  {
    debug_suite_token = requested_suite;
    if (argc == 3)
      debug_suite_token.append(".").append(requested_case);
  }
#endif

  bool debug_setup_failed = false;
  {
    // Construct the process Application in this single composition-root location. Its base initializes debugging before allocator-owned members.
    TestRunnerApplication application{CWDEBUG_ONLY(debug_suite_token)};

#ifdef CWDEBUG
    if (!TestRunnerApplication::debug_setup_succeeded())
    {
      std::cerr << "failed to configure libcwd test output: " << TestRunnerApplication::debug_setup_error() << '\n';
      debug_setup_failed = true;
    }
#endif

    if (debug_setup_failed)
      return 2;

    if (unknown_case || unknown_suite)
    {
      std::cerr << (unknown_case ? (ordinary_suite ? "unknown test group: " : "unknown terminal test case: ") : "unknown test suite: ") << requested_suite;
      if (unknown_case)
        std::cerr << '.' << requested_case;
      std::cerr << '\n';
      return 2;
    }

    if (initialize_direct_terminal || initialize_isolated_terminal)
      owned_fixtures.initialize_terminal_for(application);

    // CTest may change the working directory without updating $PWD, which
    // would cause logical_cwd() to throw. Verify and fix $PWD to match the
    // actual working directory (falling back to the physical path).
    try
    {
      ava::core::logical_cwd();
    }
    catch (...)
    {
      Dout(dc::warning, "For correct testing, the environment variable PWD should be set to the Working Directory that ctest is using.");
      Dout(dc::warning, "Run `ctest` as follows:");
      Dout(dc::warning, "    export PWD=\"$BUILDDIR/tests\" && ctest --test-dir \"$BUILDDIR\" --output-on-failure test \"$@\"");
      Dout(dc::warning, "where $BUILDDIR is your build directory and \"$@\" stands for any optional arguments that you want to pass.");

      // Use the physical path for now.
      char buffer[4096];
      if (::getcwd(buffer, sizeof(buffer)) != nullptr)
        ::setenv("PWD", buffer, 1);
    }

    // Resolve and freeze the trusted account once for the whole process before any suite runs.
    if (auto result = ava::core::load_account_once_and_freeze(); !result)
      std::cerr << "warning: failed to load trusted account: " << result.error().format() << '\n';

    if (ordinary_suite)
      run_suite(*ordinary_suite, owned_fixtures.master(), requested_case);
    else if (argc == 3)
      run_isolated_terminal_case(*isolated_suite, requested_case);
    else if (argc == 2)
      run_isolated_terminal_suite(*isolated_suite);
    else
    {
      for (auto const& suite : kTestSuites)
      {
        if (is_direct_terminal_suite(suite.name))
          run_test_child(suite.name);
        else
          run_suite(suite);
      }
      for (auto const& suite : kIsolatedTerminalSuites)
        run_isolated_terminal_suite(suite);
    }
  }

  // Mouse lifecycle assertions include output emitted by the Application-owned Context destructor.
  if (initialize_isolated_terminal && isolated_suite->verify != nullptr)
    isolated_suite->verify(requested_case, owned_fixtures.output());

  return finalize_test_run(argc == 1, argc != 1);
}

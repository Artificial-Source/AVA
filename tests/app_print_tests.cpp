#include "sys.h"
#include "tests/support/agent_loop_test_support.h"
#include "tests/support/app_runtime_support.h"
#include "tests/support/fake_transport.h"
#include "tests/support/session_test_support.h"
#include "tests/support/stream_redirect.h"
#include "tests/support/test_env.h"
#include "tests/support/test_harness.h"
#include "tests/support/test_timeout.h"
#include "ava/http/transport.h"
#include "ava/process/supervisor.h"
#include "ava/app/command_tools.h"
#include "ava/app/connect_openai.h"
#include "ava/app/headless_policy.h"
#include "ava/app/print_mode.h"
#include "ava/app/runtime.h"
#include "ava/app/runtime/Session.h"
#include "ava/app/signal_policy.h"
#include "ava/config/auth.h"
#include "ava/config/openai_oauth.h"
#include "ava/permissions/permission.h"
#include "ava/permissions/permission_rules.h"
#include "ava/provider/openai_provider.h"
#include "ava/core/json.h"
#include "utils/AIAlert.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

namespace {

using namespace ava::tests;

// ScopedStdinTerminalState snapshots the process stdin terminal attributes for
// tests that deliberately exercise interactive code with synthetic streams
// while still reporting `stdin_is_tty=true`.  It has no inputs beyond
// STDIN_FILENO, produces no values, and restores the saved attributes with
// TCSANOW when explicitly requested or when destroyed.  If the test is run
// without a real terminal, tcgetattr fails and the guard becomes a no-op.
class ScopedStdinTerminalState
{
 public:
  ScopedStdinTerminalState() : active_(::tcgetattr(STDIN_FILENO, &original_) == 0) { }

  ScopedStdinTerminalState(ScopedStdinTerminalState const&) = delete;
  ScopedStdinTerminalState& operator=(ScopedStdinTerminalState const&) = delete;

  ~ScopedStdinTerminalState() { restore(); }

  void restore() noexcept
  {
    if (!active_)
      return;
    static_cast<void>(::tcsetattr(STDIN_FILENO, TCSANOW, &original_));
    active_ = false;
  }

 private:
  termios original_{};
  bool active_ = false;
};

void test_app_print_prompt_merging()
{
  auto explicit_only = ava::app::merge_print_prompt(ava::app::PrintPromptInputs{.explicit_prompt = std::string("explicit"), .stdin_prompt = std::nullopt});
  expect(explicit_only && *explicit_only == "explicit", "print prompt uses explicit prompt when stdin is absent");

  auto stdin_only = ava::app::merge_print_prompt(ava::app::PrintPromptInputs{.explicit_prompt = std::nullopt, .stdin_prompt = std::string("stdin")});
  expect(stdin_only && *stdin_only == "stdin", "print prompt uses stdin when explicit prompt is absent");

  auto merged = ava::app::merge_print_prompt(ava::app::PrintPromptInputs{.explicit_prompt = std::string("explicit"), .stdin_prompt = std::string("stdin")});
  expect(merged && *merged == "explicit\n\nstdin", "print prompt merges explicit and stdin prompts deterministically");

  auto missing = ava::app::merge_print_prompt(ava::app::PrintPromptInputs{.explicit_prompt = std::nullopt, .stdin_prompt = std::nullopt});
  expect(!missing && missing.error().message().find("requires a prompt") != std::string::npos, "print prompt rejects missing prompt input");
}

void test_invocation_signal_policy_mapping()
{
  using ava::app::InvocationMode;
  using ava::app::InvocationSignalPolicy;
  using ava::app::signal_policy_for;

  for (auto const mode :
       {InvocationMode::Acp, InvocationMode::Rpc, InvocationMode::Print, InvocationMode::Connect, InvocationMode::Doctor, InvocationMode::SupportExport})
    expect(signal_policy_for(mode) == InvocationSignalPolicy::SharedBits, "blocking noninteractive modes use shared signal bits");
  expect(signal_policy_for(InvocationMode::ImmediateOutput) == InvocationSignalPolicy::Default,
         "immediate output and parser errors use conventional default signal dispositions");
  expect(signal_policy_for(InvocationMode::Interactive) == InvocationSignalPolicy::Deferred, "interactive frontends retain deferred signal activation");

  char const* print_argv[] = {"ava", "--session-dir", "/path/that/need/not/exist", "--print", "hello"};
  auto print = ava::app::parse_command_line(5, print_argv);
  auto const* print_command = std::get_if<ava::app::RuntimeInvocation>(&print);
  expect(print_command && print_command->frontend == ava::app::RuntimeFrontend::Print && print_command->print_prompt == "hello" &&
             ava::app::invocation_mode(print) == InvocationMode::Print,
         "pure command-line resolution selects print mode without touching the requested filesystem path");

  char const* conflict_argv[] = {"ava", "--print", "hello", "--rpc"};
  auto conflict = ava::app::parse_command_line(4, conflict_argv);
  auto const* conflict_output = std::get_if<ava::app::ImmediateInvocation>(&conflict);
  if (!conflict_output)
    Dout(dc::warning, "!conflict_output");
  else if (conflict_output->status != ava::app::ExitCode::usage)
    Dout(dc::warning, "conflict_output->status = " << conflict_output->status);
  else if (conflict_output->text != "use either --print or --rpc, not both")
    Dout(dc::warning, "conflict_output->text = \"" << conflict_output->text << "\".");
  expect(conflict_output && conflict_output->status == ava::app::ExitCode::usage && conflict_output->text == "use either --print or --rpc, not both" &&
             ava::app::invocation_mode(conflict) == InvocationMode::ImmediateOutput,
         "parser resolves validation failures as exact immediate-error invocations");

  char const* acp_precedence_argv[] = {"ava", "--help", "--acp"};
  auto acp_precedence = ava::app::parse_command_line(3, acp_precedence_argv);
  auto const* acp_output = std::get_if<ava::app::ImmediateInvocation>(&acp_precedence);
  expect(acp_output && acp_output->status == ava::app::ExitCode::usage && acp_output->text.find("--acp is a standalone mode") != std::string::npos &&
             ava::app::invocation_mode(acp_precedence) == InvocationMode::ImmediateOutput,
         "ACP standalone validation retains precedence over help output");

  char const* login_argv[] = {"ava", "auth", "login", "openai", "--headless-oauth"};
  auto login = ava::app::parse_command_line(5, login_argv);
  auto const* connect = std::get_if<ava::app::ConnectInvocation>(&login);
  expect(connect && connect->provider == "openai" && connect->source == ava::app::ConnectCredentialSource::HeadlessOAuth &&
             ava::app::invocation_mode(login) == InvocationMode::Connect,
         "auth login alias resolves completely to connect mode before dispatch");
}

void test_parallel_read_search_cli_flags()
{
  auto expect_immediate = [](ava::app::CommandLineInvocation const& invocation, ava::app::ExitCode status, std::string_view needle, std::string_view message) {
    auto const* output = std::get_if<ava::app::ImmediateInvocation>(&invocation);
    expect(output && output->status == status && output->text.find(std::string(needle)) != std::string::npos, std::string(message));
  };
  auto expect_runtime = [](ava::app::CommandLineInvocation const& invocation, ava::app::RuntimeFrontend frontend, bool enabled, std::size_t workers,
                           std::string_view message) {
    auto const* command = std::get_if<ava::app::RuntimeInvocation>(&invocation);
    expect(command && command->frontend == frontend && command->parallel_read_search_tools == enabled && command->parallel_read_search_max_workers == workers,
           std::string(message));
  };

  char const* print_argv[] = {"ava", "--print", "hello"};
  expect_runtime(ava::app::parse_command_line(3, print_argv), ava::app::RuntimeFrontend::Print, false, 4,
                 "print mode defaults keep parallel read/search disabled with max workers 4");

  char const* rpc_argv[] = {"ava", "--rpc"};
  expect_runtime(ava::app::parse_command_line(2, rpc_argv), ava::app::RuntimeFrontend::Rpc, false, 4,
                 "RPC mode defaults keep parallel read/search disabled with max workers 4");

  char const* print_enable_argv[] = {"ava", "--print", "hello", "--parallel-read-search-tools"};
  expect_runtime(ava::app::parse_command_line(4, print_enable_argv), ava::app::RuntimeFrontend::Print, true, 4,
                 "print mode accepts --parallel-read-search-tools with default max workers 4");

  char const* rpc_enable_argv[] = {"ava", "--rpc", "--parallel-read-search-tools"};
  expect_runtime(ava::app::parse_command_line(3, rpc_enable_argv), ava::app::RuntimeFrontend::Rpc, true, 4,
                 "RPC mode accepts --parallel-read-search-tools with default max workers 4");

  char const* order_argv[] = {"ava", "--parallel-read-search-tools", "--print", "hello", "--parallel-read-search-max-workers", "2"};
  expect_runtime(ava::app::parse_command_line(6, order_argv), ava::app::RuntimeFrontend::Print, true, 2,
                 "parallel read/search flags are accepted before --print");

  char const* rpc_order_argv[] = {"ava", "--parallel-read-search-max-workers", "1", "--rpc", "--parallel-read-search-tools"};
  expect_runtime(ava::app::parse_command_line(5, rpc_order_argv), ava::app::RuntimeFrontend::Rpc, true, 1,
                 "max-workers may appear before the enabling flag and --rpc");

  char const* mode_rpc_argv[] = {"ava", "--mode", "rpc", "--parallel-read-search-tools", "--parallel-read-search-max-workers", "4"};
  expect_runtime(ava::app::parse_command_line(6, mode_rpc_argv), ava::app::RuntimeFrontend::Rpc, true, 4, "--mode rpc accepts the public parallel opt-in");

  for (char const* workers : {"1", "4"})
  {
    char const* endpoint_argv[] = {"ava", "--print", "hello", "--parallel-read-search-tools", "--parallel-read-search-max-workers", workers};
    expect_runtime(ava::app::parse_command_line(6, endpoint_argv), ava::app::RuntimeFrontend::Print, true, static_cast<std::size_t>(workers[0] - '0'),
                   "parallel max-workers accepts 1 and 4 inclusive");
  }

  char const* missing_argv[] = {"ava", "--print", "hello", "--parallel-read-search-tools", "--parallel-read-search-max-workers"};
  expect_immediate(ava::app::parse_command_line(5, missing_argv), ava::app::ExitCode::usage,
                   "--parallel-read-search-max-workers requires an integer from 1 to 4", "missing max-workers value is rejected");

  char const* option_value_argv[] = {"ava", "--print", "hello", "--parallel-read-search-max-workers", "--parallel-read-search-tools"};
  expect_immediate(ava::app::parse_command_line(5, option_value_argv), ava::app::ExitCode::usage,
                   "--parallel-read-search-max-workers requires an integer from 1 to 4",
                   "max-workers followed by another option is treated as a missing value");

  for (char const* bad : {"0", "5", "01", "+2", "-1", "2.0", "abc", ""})
  {
    char const* bad_argv[] = {"ava", "--print", "hello", "--parallel-read-search-tools", "--parallel-read-search-max-workers", bad};
    expect_immediate(ava::app::parse_command_line(6, bad_argv), ava::app::ExitCode::usage, "--parallel-read-search-max-workers requires an integer from 1 to 4",
                     "malformed or out-of-bounds max-workers values are rejected");
  }

  char const* workers_without_enable_argv[] = {"ava", "--print", "hello", "--parallel-read-search-max-workers", "2"};
  expect_immediate(ava::app::parse_command_line(5, workers_without_enable_argv), ava::app::ExitCode::usage,
                   "--parallel-read-search-max-workers requires --parallel-read-search-tools", "max-workers without the enabling flag is rejected");

  char const* duplicate_enable_argv[] = {"ava", "--print", "hello", "--parallel-read-search-tools", "--parallel-read-search-tools"};
  expect_immediate(ava::app::parse_command_line(5, duplicate_enable_argv), ava::app::ExitCode::usage, "--parallel-read-search-tools may be specified only once",
                   "duplicate enabling flags are rejected");

  char const* duplicate_workers_argv[] = {
      "ava", "--print", "hello", "--parallel-read-search-tools", "--parallel-read-search-max-workers", "2", "--parallel-read-search-max-workers", "2"};
  expect_immediate(ava::app::parse_command_line(8, duplicate_workers_argv), ava::app::ExitCode::usage,
                   "--parallel-read-search-max-workers may be specified only once", "duplicate max-workers values are rejected");

  char const* conflict_workers_argv[] = {
      "ava", "--print", "hello", "--parallel-read-search-tools", "--parallel-read-search-max-workers", "2", "--parallel-read-search-max-workers", "3"};
  expect_immediate(ava::app::parse_command_line(8, conflict_workers_argv), ava::app::ExitCode::usage,
                   "--parallel-read-search-max-workers has conflicting values", "conflicting max-workers values are rejected");

  char const* interactive_argv[] = {"ava", "--parallel-read-search-tools"};
  expect_immediate(ava::app::parse_command_line(2, interactive_argv), ava::app::ExitCode::usage,
                   "--parallel-read-search-tools is only supported with --print or --rpc", "interactive mode rejects the public parallel opt-in");

  char const* connect_after_argv[] = {"ava", "--parallel-read-search-tools", "connect", "openai"};
  expect_immediate(ava::app::parse_command_line(4, connect_after_argv), ava::app::ExitCode::usage,
                   "--parallel-read-search-tools is only supported with --print or --rpc", "connect after the public parallel opt-in is rejected");

  char const* connect_before_argv[] = {"ava", "connect", "--parallel-read-search-tools"};
  expect_immediate(ava::app::parse_command_line(3, connect_before_argv), ava::app::ExitCode::usage, "unknown connect option",
                   "connect rejects the public parallel opt-in as an unknown connect option");

  char const* doctor_argv[] = {"ava", "doctor", "--parallel-read-search-tools"};
  expect_immediate(ava::app::parse_command_line(3, doctor_argv), ava::app::ExitCode::usage, "usage: ava doctor [--json]",
                   "doctor rejects extra parallel opt-in flags");

  char const* acp_argv[] = {"ava", "--acp", "--parallel-read-search-tools"};
  expect_immediate(ava::app::parse_command_line(3, acp_argv), ava::app::ExitCode::usage, "--acp is a standalone mode",
                   "ACP standalone validation rejects the public parallel opt-in");

  char const* acp_before_help_argv[] = {"ava", "--parallel-read-search-tools", "--help", "--acp"};
  expect_immediate(ava::app::parse_command_line(4, acp_before_help_argv), ava::app::ExitCode::usage, "--acp is a standalone mode",
                   "ACP standalone validation retains precedence over help when parallel flags are present");

  char const* help_after_argv[] = {"ava", "--parallel-read-search-tools", "--help"};
  auto help = ava::app::parse_command_line(3, help_after_argv);
  auto const* help_output = std::get_if<ava::app::ImmediateInvocation>(&help);
  expect(help_output && help_output->kind == ava::app::ImmediateOutputKind::Help && help_output->status == ava::app::ExitCode::success,
         "help retains precedence when it is reached after the parallel opt-in flag");
}

void test_headless_permission_policy()
{
  auto const root = create_empty_root("test_headless_permission_policy");
  auto const workspace = root / "headless-policy" / "workspace";
  auto const outside = root / "headless-policy" / "outside.txt";

  ava::permissions::PermissionPrompt const read_prompt{.operation = ava::permissions::Operation::ReadFile,
                                                       .mode = ava::agent::Mode::Build,
                                                       .workspace_dir = workspace,
                                                       .target_path = outside,
                                                       .command = "",
                                                       .tool_name = "read_file",
                                                       .reason = "target is outside the workspace"};
  ava::permissions::PermissionPrompt const search_prompt{.operation = ava::permissions::Operation::SearchFiles,
                                                         .mode = ava::agent::Mode::Build,
                                                         .workspace_dir = workspace,
                                                         .target_path = workspace,
                                                         .command = "",
                                                         .tool_name = "glob",
                                                         .reason = "search requires approval"};
  ava::permissions::PermissionPrompt const write_prompt{.operation = ava::permissions::Operation::EditFile,
                                                        .mode = ava::agent::Mode::Build,
                                                        .workspace_dir = workspace,
                                                        .target_path = outside,
                                                        .command = "",
                                                        .tool_name = "write_file",
                                                        .reason = "target is outside the workspace"};
  ava::permissions::PermissionPrompt const bash_prompt{.operation = ava::permissions::Operation::RunCommand,
                                                       .mode = ava::agent::Mode::Build,
                                                       .workspace_dir = workspace,
                                                       .target_path = workspace,
                                                       .command = "true",
                                                       .tool_name = "bash",
                                                       .reason = "command risk is unknown"};
  ava::permissions::PermissionPrompt const webfetch_prompt{.operation = ava::permissions::Operation::NetworkFetch,
                                                           .mode = ava::agent::Mode::Build,
                                                           .workspace_dir = workspace,
                                                           .target_path = {},
                                                           .command = "https://example.com",
                                                           .tool_name = "webfetch",
                                                           .reason = "network fetch requires explicit approval"};
  ava::permissions::PermissionPrompt const websearch_prompt{.operation = ava::permissions::Operation::NetworkSearch,
                                                            .mode = ava::agent::Mode::Build,
                                                            .workspace_dir = workspace,
                                                            .target_path = {},
                                                            .command = "current docs",
                                                            .tool_name = "websearch",
                                                            .reason = "network search requires explicit approval"};
  ava::permissions::PermissionPrompt const skill_prompt{.operation = ava::permissions::Operation::SkillLoad,
                                                        .mode = ava::agent::Mode::Build,
                                                        .workspace_dir = workspace,
                                                        .target_path = workspace / ".ava" / "skills" / "demo" / "SKILL.md",
                                                        .command = "demo",
                                                        .tool_name = "skill",
                                                        .reason = "skill loading requires explicit approval"};
  ava::permissions::PermissionPrompt const task_prompt{.operation = ava::permissions::Operation::TaskRun,
                                                       .mode = ava::agent::Mode::Build,
                                                       .workspace_dir = workspace,
                                                       .target_path = workspace,
                                                       .command = "general",
                                                       .tool_name = "task",
                                                       .reason = "subagent task execution requires explicit approval"};
  ava::permissions::PermissionPrompt const mcp_prompt{.operation = ava::permissions::Operation::McpToolCall,
                                                      .mode = ava::agent::Mode::Build,
                                                      .workspace_dir = workspace,
                                                      .target_path = workspace / ".ava" / "mcp.json",
                                                      .command = "demo:echo",
                                                      .tool_name = "mcp_demo_echo",
                                                      .reason = "MCP tool calls require explicit approval"};
  auto const plugin_tool_name = std::string("plugin_com_example_todo_todo_add");
  ava::permissions::PermissionPrompt const plugin_execute_prompt{.operation = ava::permissions::Operation::PluginExecute,
                                                                 .mode = ava::agent::Mode::Build,
                                                                 .workspace_dir = workspace,
                                                                 .target_path = workspace / ".ava" / "plugins" / "com.example.todo" / "plugin.json",
                                                                 .command = "com.example.todo",
                                                                 .tool_name = plugin_tool_name,
                                                                 .reason = "plugin subprocess execution requires explicit approval"};
  ava::permissions::PermissionPrompt const plugin_tool_prompt{.operation = ava::permissions::Operation::PluginToolCall,
                                                              .mode = ava::agent::Mode::Build,
                                                              .workspace_dir = workspace,
                                                              .target_path = workspace / ".ava" / "plugins" / "com.example.todo" / "plugin.json",
                                                              .command = "com.example.todo:todo_add",
                                                              .tool_name = plugin_tool_name,
                                                              .reason = "plugin tool calls require explicit approval"};
  ava::permissions::PermissionPrompt const plugin_command_execute_prompt{.operation = ava::permissions::Operation::PluginExecute,
                                                                         .mode = ava::agent::Mode::Build,
                                                                         .workspace_dir = workspace,
                                                                         .target_path = workspace / ".ava" / "plugins" / "com.example.cmd" / "plugin.json",
                                                                         .command = "com.example.cmd",
                                                                         .tool_name = "plugin_command",
                                                                         .reason = "plugin subprocess execution requires explicit approval"};
  ava::permissions::PermissionPrompt const plugin_command_prompt{.operation = ava::permissions::Operation::PluginCommandRun,
                                                                 .mode = ava::agent::Mode::Build,
                                                                 .workspace_dir = workspace,
                                                                 .target_path = workspace / ".ava" / "plugins" / "com.example.cmd" / "plugin.json",
                                                                 .command = "com.example.cmd:todo",
                                                                 .tool_name = "plugin_command",
                                                                 .reason = "plugin commands require explicit approval"};
  ava::permissions::PermissionPrompt const plugin_event_execute_prompt{.operation = ava::permissions::Operation::PluginExecute,
                                                                       .mode = ava::agent::Mode::Build,
                                                                       .workspace_dir = workspace,
                                                                       .target_path = workspace / ".ava" / "plugins" / "com.example.events" / "plugin.json",
                                                                       .command = "com.example.events",
                                                                       .tool_name = "plugin_event_observe",
                                                                       .reason = "plugin subprocess execution requires explicit approval"};
  ava::permissions::PermissionPrompt const plugin_event_prompt{.operation = ava::permissions::Operation::PluginEventObserve,
                                                               .mode = ava::agent::Mode::Build,
                                                               .workspace_dir = workspace,
                                                               .target_path = workspace / ".ava" / "plugins" / "com.example.events" / "plugin.json",
                                                               .command = "com.example.events:tool.result",
                                                               .tool_name = "plugin_event_observe",
                                                               .reason = "plugin event observation requires explicit approval"};

  auto default_resolver = ava::app::build_headless_permission_resolver(ava::app::HeadlessPermissionPolicyOptions{});
  auto default_read = default_resolver(read_prompt);
  expect(default_read && *default_read == ava::permissions::PermissionResolution::Deny, "headless default resolver denies Ask prompts");

  ava::app::HeadlessPermissionPolicyOptions read_only_options;
  auto read_only_added = ava::app::add_headless_allow_policy(read_only_options, "read-only");
  expect(read_only_added.has_value(), "headless read-only allow value parses");
  auto read_only_resolver = ava::app::build_headless_permission_resolver(read_only_options);
  auto read_only_read = read_only_resolver(read_prompt);
  auto read_only_search = read_only_resolver(search_prompt);
  auto read_only_write = read_only_resolver(write_prompt);
  auto read_only_bash = read_only_resolver(bash_prompt);
  auto read_only_webfetch = read_only_resolver(webfetch_prompt);
  auto read_only_websearch = read_only_resolver(websearch_prompt);
  expect(read_only_read && *read_only_read == ava::permissions::PermissionResolution::Allow, "headless read-only policy allows read prompts");
  expect(read_only_search && *read_only_search == ava::permissions::PermissionResolution::Allow, "headless read-only policy allows search prompts");
  expect(read_only_write && *read_only_write == ava::permissions::PermissionResolution::Deny, "headless read-only policy denies write prompts");
  expect(read_only_bash && *read_only_bash == ava::permissions::PermissionResolution::Deny, "headless read-only policy denies bash prompts");
  expect(read_only_webfetch && *read_only_webfetch == ava::permissions::PermissionResolution::Deny, "headless read-only policy denies network prompts");
  expect(read_only_websearch && *read_only_websearch == ava::permissions::PermissionResolution::Deny,
         "headless read-only policy denies network search prompts");
  for (auto const* prompt : {&skill_prompt, &task_prompt, &mcp_prompt, &plugin_execute_prompt, &plugin_tool_prompt, &plugin_command_execute_prompt,
                             &plugin_command_prompt, &plugin_event_execute_prompt, &plugin_event_prompt})
  {
    auto const decision = read_only_resolver(*prompt);
    expect(decision && *decision == ava::permissions::PermissionResolution::Deny, "read-only policy denies non-file operation for " + prompt->tool_name);
  }

  auto directory_prompt = search_prompt;
  directory_prompt.tool_name = "list_directory";
  ava::app::HeadlessPermissionPolicyOptions directory_options;
  if (!require(ava::app::add_headless_allowed_tools(directory_options, "list_directory").has_value(), "list_directory allow-tool parses"))
    return;
  auto const directory_resolver = ava::app::build_headless_permission_resolver(directory_options);
  auto const directory_allowed = directory_resolver(directory_prompt);
  expect(directory_allowed && *directory_allowed == ava::permissions::PermissionResolution::Allow, "list_directory allows directory search");
  directory_prompt.operation = ava::permissions::Operation::EditFile;
  auto const directory_write = directory_resolver(directory_prompt);
  expect(directory_write && *directory_write == ava::permissions::PermissionResolution::Deny, "list_directory does not allow edits");

  ava::app::HeadlessPermissionPolicyOptions tool_options;
  auto tools_added = ava::app::add_headless_allowed_tools(tool_options, "glob,grep,mcp,plugin,read_file,skill,task,webfetch,websearch");
  expect(tools_added.has_value() && tool_options.allowed_tools.size() == 9, "headless allow-tool parses supported comma-separated tool names");
  auto tool_resolver = ava::app::build_headless_permission_resolver(tool_options);
  auto const tool_read = tool_resolver(read_prompt);
  auto const tool_search = tool_resolver(search_prompt);
  auto const tool_webfetch = tool_resolver(webfetch_prompt);
  auto const tool_websearch = tool_resolver(websearch_prompt);
  auto const tool_skill = tool_resolver(skill_prompt);
  auto const tool_task = tool_resolver(task_prompt);
  auto const tool_mcp = tool_resolver(mcp_prompt);
  auto const tool_plugin_execute = tool_resolver(plugin_execute_prompt);
  auto const tool_plugin_tool = tool_resolver(plugin_tool_prompt);
  auto const tool_plugin_command_execute = tool_resolver(plugin_command_execute_prompt);
  auto const tool_plugin_command = tool_resolver(plugin_command_prompt);
  auto const tool_plugin_event_execute = tool_resolver(plugin_event_execute_prompt);
  auto const tool_plugin_event = tool_resolver(plugin_event_prompt);
  ava::permissions::PermissionPrompt const lower_layer_read_prompt{.operation = ava::permissions::Operation::ReadFile,
                                                                   .mode = ava::agent::Mode::Build,
                                                                   .workspace_dir = workspace,
                                                                   .target_path = outside,
                                                                   .command = "",
                                                                   .tool_name = "read",
                                                                   .reason = "target is outside the workspace"};
  ava::permissions::PermissionPrompt const mismatched_tool_prompt{.operation = ava::permissions::Operation::EditFile,
                                                                  .mode = ava::agent::Mode::Build,
                                                                  .workspace_dir = workspace,
                                                                  .target_path = outside,
                                                                  .command = "",
                                                                  .tool_name = "read_file",
                                                                  .reason = "target is outside the workspace"};
  ava::permissions::PermissionPrompt const plugin_proxy_read_prompt{.operation = ava::permissions::Operation::ReadFile,
                                                                    .mode = ava::agent::Mode::Build,
                                                                    .workspace_dir = workspace,
                                                                    .target_path = outside,
                                                                    .command = "",
                                                                    .tool_name = plugin_tool_name + ":proxy:file.read",
                                                                    .reason = "target is outside the workspace"};
  ava::permissions::PermissionPrompt const plugin_proxy_search_prompt{.operation = ava::permissions::Operation::SearchFiles,
                                                                      .mode = ava::agent::Mode::Build,
                                                                      .workspace_dir = workspace,
                                                                      .target_path = workspace,
                                                                      .command = "",
                                                                      .tool_name = plugin_tool_name + ":proxy:file.search",
                                                                      .reason = "search requires approval"};
  ava::permissions::PermissionPrompt const plugin_proxy_bash_prompt{.operation = ava::permissions::Operation::RunCommand,
                                                                    .mode = ava::agent::Mode::Build,
                                                                    .workspace_dir = workspace,
                                                                    .target_path = workspace,
                                                                    .command = "true",
                                                                    .tool_name = plugin_tool_name + ":proxy:shell.run",
                                                                    .reason = "command risk is unknown"};
  ava::permissions::PermissionPrompt const plugin_proxy_network_prompt{.operation = ava::permissions::Operation::NetworkFetch,
                                                                       .mode = ava::agent::Mode::Build,
                                                                       .workspace_dir = workspace,
                                                                       .target_path = {},
                                                                       .command = "https://example.com",
                                                                       .tool_name = plugin_tool_name + ":proxy:network.fetch",
                                                                       .reason = "network fetch requires explicit approval"};
  ava::permissions::PermissionPrompt const plugin_tool_name_wrong_operation_prompt{.operation = ava::permissions::Operation::EditFile,
                                                                                   .mode = ava::agent::Mode::Build,
                                                                                   .workspace_dir = workspace,
                                                                                   .target_path = outside,
                                                                                   .command = "",
                                                                                   .tool_name = plugin_tool_name,
                                                                                   .reason = "target is outside the workspace"};
  ava::permissions::PermissionPrompt const plugin_operation_wrong_tool_name_prompt{.operation = ava::permissions::Operation::PluginToolCall,
                                                                                   .mode = ava::agent::Mode::Build,
                                                                                   .workspace_dir = workspace,
                                                                                   .target_path = workspace,
                                                                                   .command = "com.example.todo:todo_add",
                                                                                   .tool_name = "read_file",
                                                                                   .reason = "plugin tool calls require explicit approval"};
  auto const lower_layer_read = tool_resolver(lower_layer_read_prompt);
  auto const mismatched_tool = tool_resolver(mismatched_tool_prompt);
  auto const plugin_proxy_read = tool_resolver(plugin_proxy_read_prompt);
  auto const plugin_proxy_search = tool_resolver(plugin_proxy_search_prompt);
  auto const plugin_proxy_bash = tool_resolver(plugin_proxy_bash_prompt);
  auto const plugin_proxy_network = tool_resolver(plugin_proxy_network_prompt);
  auto const plugin_tool_name_wrong_operation = tool_resolver(plugin_tool_name_wrong_operation_prompt);
  auto const plugin_operation_wrong_tool_name = tool_resolver(plugin_operation_wrong_tool_name_prompt);
  expect(tool_read && *tool_read == ava::permissions::PermissionResolution::Allow, "headless allow-tool allows exact read_file prompts");
  expect(tool_search && *tool_search == ava::permissions::PermissionResolution::Allow, "headless allow-tool allows exact glob search prompts");
  expect(tool_webfetch && *tool_webfetch == ava::permissions::PermissionResolution::Allow, "headless allow-tool allows exact webfetch network prompts");
  expect(tool_websearch && *tool_websearch == ava::permissions::PermissionResolution::Allow, "headless allow-tool allows exact websearch network prompts");
  expect(tool_skill && *tool_skill == ava::permissions::PermissionResolution::Allow, "headless allow-tool allows exact skill prompts");
  expect(tool_task && *tool_task == ava::permissions::PermissionResolution::Allow, "headless allow-tool allows exact task prompts");
  expect(tool_mcp && *tool_mcp == ava::permissions::PermissionResolution::Allow, "headless allow-tool allows dynamic MCP tool prompts through the mcp group");
  expect(tool_plugin_execute && *tool_plugin_execute == ava::permissions::PermissionResolution::Allow,
         "headless allow-tool allows exact plugin tool launch prompts through the plugin group");
  expect(tool_plugin_tool && *tool_plugin_tool == ava::permissions::PermissionResolution::Allow,
         "headless allow-tool allows exact plugin tool call prompts through the plugin group");
  expect(tool_plugin_command_execute && *tool_plugin_command_execute == ava::permissions::PermissionResolution::Allow,
         "headless allow-tool allows exact plugin command launch prompts through the plugin group");
  expect(tool_plugin_command && *tool_plugin_command == ava::permissions::PermissionResolution::Allow,
         "headless allow-tool allows exact plugin command run prompts through the plugin group");
  expect(tool_plugin_event_execute && *tool_plugin_event_execute == ava::permissions::PermissionResolution::Deny,
         "headless allow-tool plugin does not allow plugin event hook launch prompts");
  expect(tool_plugin_event && *tool_plugin_event == ava::permissions::PermissionResolution::Deny,
         "headless allow-tool plugin does not allow plugin event observe prompts");
  expect(lower_layer_read && *lower_layer_read == ava::permissions::PermissionResolution::Deny, "headless allow-tool requires exact tool names");
  expect(mismatched_tool && *mismatched_tool == ava::permissions::PermissionResolution::Deny,
         "headless allow-tool does not allow unsafe operations with a safe tool name");
  expect(plugin_proxy_read && *plugin_proxy_read == ava::permissions::PermissionResolution::Deny,
         "headless allow-tool plugin does not allow plugin file read proxy prompts");
  expect(plugin_proxy_search && *plugin_proxy_search == ava::permissions::PermissionResolution::Deny,
         "headless allow-tool plugin does not allow plugin file search proxy prompts");
  expect(plugin_proxy_bash && *plugin_proxy_bash == ava::permissions::PermissionResolution::Deny,
         "headless allow-tool plugin does not allow plugin shell proxy prompts");
  expect(plugin_proxy_network && *plugin_proxy_network == ava::permissions::PermissionResolution::Deny,
         "headless allow-tool plugin does not allow plugin network proxy prompts");
  expect(plugin_tool_name_wrong_operation && *plugin_tool_name_wrong_operation == ava::permissions::PermissionResolution::Deny,
         "headless allow-tool plugin requires plugin operation families");
  expect(plugin_operation_wrong_tool_name && *plugin_operation_wrong_tool_name == ava::permissions::PermissionResolution::Deny,
         "headless allow-tool plugin requires exact plugin prompt tool names");
  for (auto const* name : {"mcp_discovery", "mcp_tools", "mcp_demo_echo"})
  {
    for (auto const operation : {ava::permissions::Operation::McpServerLaunch, ava::permissions::Operation::McpServerConnect,
                                 ava::permissions::Operation::McpToolCall, ava::permissions::Operation::McpResourceRead})
    {
      auto prompt = mcp_prompt;
      prompt.tool_name = name;
      prompt.operation = operation;
      auto const allowed = tool_resolver(prompt);
      auto const denied = read_only_resolver(prompt);
      expect_all("MCP group policy for " + std::string(name) + " operation " + std::to_string(static_cast<int>(operation)),
                 {{"mcp group allows", allowed && *allowed == ava::permissions::PermissionResolution::Allow},
                  {"read-only denies", denied && *denied == ava::permissions::PermissionResolution::Deny}});
      prompt.operation = ava::permissions::Operation::EditFile;
      auto const wrong_operation = tool_resolver(prompt);
      expect(wrong_operation && *wrong_operation == ava::permissions::PermissionResolution::Deny,
             "MCP group does not allow edits disguised as " + std::string(name));
    }
  }

  auto invalid_allow = ava::app::add_headless_allow_policy(tool_options, "nope");
  auto invalid_tool = ava::app::add_headless_allowed_tools(tool_options, "glob,nope");
  auto empty_tool = ava::app::add_headless_allowed_tools(tool_options, "glob,");
  expect(!invalid_allow && invalid_allow.error().category() == ava::core::ErrorCategory::InvalidArgument, "headless --allow rejects unsupported values");
  expect(!invalid_tool && invalid_tool.error().category() == ava::core::ErrorCategory::InvalidArgument, "headless --allow-tool rejects unsupported values");
  expect(!empty_tool && empty_tool.error().category() == ava::core::ErrorCategory::InvalidArgument, "headless --allow-tool rejects empty tool names");
}

void test_app_print_text_mode_outputs_final_text_only()
{
  auto const root = create_empty_root("app-print-text");

  auto const workspace = root / "workspace";
  auto const paths = app_test_paths(root);
  std::filesystem::create_directories(workspace);

  ava::app::runtime::OpenContext open_context;
  open_context.workspace_dir = workspace;
  open_context.current_dir = workspace;
  open_context.mode = ava::agent::Mode::Build;
  open_context.paths = paths;
  auto unlocked_session_result = ava::app::runtime::Session::open(open_context);
  expect(unlocked_session_result.has_value(), "print text test opens runtime session");
  if (!unlocked_session_result)
    return;

  ava::provider::OpenAIProvider const provider("https://api.example.test");
  ava::tests::FakeTransport transport({ava::http::HttpResponse{
      .status_code = 200,
      .headers = {},
      .body = "data: {\"type\":\"response.output_text.delta\",\"delta\":\"print answer\"}\n\n"
              "data: [DONE]\n\n",
  }});
  ava::app::runtime::RunOptions runtime_options;
  runtime_options.access_token = "token";
  ava::app::PrintModeRunOptions const run_options{.output_format = ava::app::PrintOutputFormat::Text, .runtime_options = runtime_options};
  std::ostringstream out;
  std::ostringstream err;
  auto result = ava::app::run_print_prompt(*unlocked_session_result, "hello print", provider, transport, run_options, out, err);
  expect(result && result->final_text == "print answer", "print text mode returns agent result");
  expect(out.str() == "print answer" && err.str().empty(), "print text mode writes only final text to stdout");
  expect(transport.requests().size() == 1 && transport.requests()[0].body.find("hello print") != std::string::npos,
         "print text mode sends prompt through shared runtime");
}

void test_app_print_text_mode_sanitizes_terminal_output_and_diagnostics_when_requested()
{
  auto const root = create_empty_root("app-print-text-terminal-sanitize");

  auto const workspace = root / "workspace";
  auto const paths = app_test_paths(root);
  std::filesystem::create_directories(workspace);

  ava::app::runtime::OpenContext open_context;
  open_context.workspace_dir = workspace;
  open_context.current_dir = workspace;
  open_context.mode = ava::agent::Mode::Build;
  open_context.paths = paths;
  auto unlocked_session_result = ava::app::runtime::Session::open(open_context);
  expect(unlocked_session_result.has_value(), "print terminal sanitize test opens runtime session");
  if (!unlocked_session_result)
    return;

  ava::provider::OpenAIProvider const provider("https://api.example.test");
  ava::tests::FakeTransport transport({ava::http::HttpResponse{
      .status_code = 200,
      .headers = {},
      .body = "data: {\"type\":\"response.output_text.delta\",\"delta\":\"safe \\u001b]52;c;QUJD\\u0007 text\\nnext\\tline\"}\n\n"
              "data: [DONE]\n\n",
  }});
  ava::app::runtime::RunOptions runtime_options;
  runtime_options.access_token = "token";
  ava::app::PrintModeRunOptions const run_options{.output_format = ava::app::PrintOutputFormat::Text,
                                                  .runtime_options = runtime_options,
                                                  .sanitize_terminal_output = true,
                                                  .sanitize_terminal_diagnostics = true};
  std::ostringstream out;
  std::ostringstream err;
  auto result = ava::app::run_print_prompt(*unlocked_session_result, "hello terminal sanitize", provider, transport, run_options, out, err);
  expect(result && result->final_text.find("\x1b]52;c;QUJD\a") != std::string::npos,
         "print terminal sanitize test keeps raw model text in the returned agent result");
  expect(out.str() == "safe ?]52;c;QUJD? text\nnext  line" && out.str().find('\x1b') == std::string::npos && err.str().empty(),
         "print text mode strips terminal controls from tty-bound final output while preserving line breaks");

  auto unlocked_error_session_result = ava::app::runtime::Session::open(open_context);
  expect(unlocked_error_session_result.has_value(), "print terminal sanitize error test opens runtime session");
  if (!unlocked_error_session_result)
    return;
  ava::tests::FakeTransport error_transport({ava::http::HttpResponse{
      .status_code = 200,
      .headers = {},
      .body = "data: {\"type\":\"response.error\",\"error\":{\"message\":\"bad \\u001b]52;c;RElBRw==\\u0007 diagnostic\"}}\n\n"
              "data: [DONE]\n\n",
  }});
  std::ostringstream error_out;
  std::ostringstream error_err;
  auto error_result =
      ava::app::run_print_prompt(*unlocked_error_session_result, "bad terminal sanitize", provider, error_transport, run_options, error_out, error_err);
  expect(!error_result && error_out.str().empty() && error_err.str().find('\x1b') == std::string::npos &&
             error_err.str().find("provider streaming diagnostic omitted") != std::string::npos && error_err.str().find("RElBRw==") == std::string::npos &&
             error_err.str().find('\a') == std::string::npos,
         "print diagnostics use fixed local provider errors without terminal-control or payload leakage");
}

void test_app_print_text_mode_with_streaming_keeps_stdout_final_only()
{
  auto const root = create_empty_root("app-print-text-streaming");

  auto const workspace = root / "workspace";
  auto const paths = app_test_paths(root);
  std::filesystem::create_directories(workspace);

  ava::app::runtime::OpenContext open_context;
  open_context.workspace_dir = workspace;
  open_context.current_dir = workspace;
  open_context.mode = ava::agent::Mode::Build;
  open_context.paths = paths;
  auto unlocked_session_result = ava::app::runtime::Session::open(open_context);
  expect(unlocked_session_result.has_value(), "print text streaming test opens runtime session");
  if (!unlocked_session_result)
    return;

  ava::provider::OpenAIProvider const provider("https://api.example.test");
  ChunkedStreamingTransport transport({"data: {\"type\":\"response.output_text.delta\",\"delta\":\"live \"}\n\n",
                                       "data: {\"type\":\"response.output_text.delta\",\"delta\":\"answer\"}\n\n", "data: [DONE]\n\n"});
  ava::app::runtime::RunOptions runtime_options;
  runtime_options.access_token = "token";
  ava::app::PrintModeRunOptions const run_options{.output_format = ava::app::PrintOutputFormat::Text, .runtime_options = runtime_options};
  std::ostringstream out;
  std::ostringstream err;
  auto result = ava::app::run_print_prompt(*unlocked_session_result, "hello streaming print", provider, transport, run_options, out, err);
  expect(result && result->final_text == "live answer", "print text streaming mode returns final agent result");
  expect(out.str() == "live answer" && err.str().empty(), "print text streaming mode keeps stdout final-answer-only");
}

void test_app_print_text_mode_reports_stdout_write_failure()
{
  auto const root = create_empty_root("app-print-text-write-failure");

  auto const workspace = root / "workspace";
  auto const paths = app_test_paths(root);
  std::filesystem::create_directories(workspace);

  ava::app::runtime::OpenContext open_context;
  open_context.workspace_dir = workspace;
  open_context.current_dir = workspace;
  open_context.mode = ava::agent::Mode::Build;
  open_context.paths = paths;
  auto unlocked_session_result = ava::app::runtime::Session::open(open_context);
  expect(unlocked_session_result.has_value(), "print text stdout failure test opens runtime session");
  if (!unlocked_session_result)
    return;

  ava::provider::OpenAIProvider const provider("https://api.example.test");
  ava::tests::FakeTransport transport({ava::http::HttpResponse{
      .status_code = 200,
      .headers = {},
      .body = "data: {\"type\":\"response.output_text.delta\",\"delta\":\"print answer\"}\n\n"
              "data: [DONE]\n\n",
  }});
  ava::app::runtime::RunOptions runtime_options;
  runtime_options.access_token = "token";
  ava::app::PrintModeRunOptions const run_options{.output_format = ava::app::PrintOutputFormat::Text, .runtime_options = runtime_options};
  FailingStreambuf failing_buffer;
  std::ostream out(&failing_buffer);
  std::ostringstream err;
  auto result = ava::app::run_print_prompt(*unlocked_session_result, "hello print", provider, transport, run_options, out, err);
  expect(!result && result.error().category() == ava::core::ErrorCategory::Io && result.error().message() == "failed to write print output",
         "print text mode reports stdout write failures");
}

void test_app_print_mode_uses_headless_permission_policy()
{
  auto const root = create_empty_root("app-print-policy");

  auto const workspace = root / "workspace";
  auto const outside_path = root / "outside.txt";
  auto const paths = app_test_paths(root);
  std::filesystem::create_directories(workspace);
  write_test_file(outside_path, "outside print policy");

  ava::app::runtime::OpenContext open_context;
  open_context.workspace_dir = workspace;
  open_context.current_dir = workspace;
  open_context.mode = ava::agent::Mode::Build;
  open_context.paths = paths;
  auto unlocked_session_result = ava::app::runtime::Session::open(open_context);
  expect(unlocked_session_result.has_value(), "print policy test opens runtime session");
  if (!unlocked_session_result)
    return;

  ava::provider::OpenAIProvider const provider("https://api.example.test");
  ava::tests::FakeTransport transport({ava::http::HttpResponse{
                                           .status_code = 200,
                                           .headers = {},
                                           .body = "data: {\"type\":\"response.function_call.added\",\"call_id\":"
                                                   "\"call_outside\",\"name\":\"read_file\"}\n\n"
                                                   "data: "
                                                   "{\"type\":\"response.function_call_arguments.delta\","
                                                   "\"call_id\":\"call_outside\",\"delta\":\"{"
                                                   "\\\"path\\\":\\\"" +
                                                   ava::core::json::escape(outside_path.generic_string()) +
                                                   "\\\"}\"}\n\n"
                                                   "data: [DONE]\n\n",
                                       },
                                       ava::http::HttpResponse{
                                           .status_code = 200,
                                           .headers = {},
                                           .body = "data: {\"type\":\"response.output_text.delta\",\"delta\":"
                                                   "\"policy allowed\"}\n\n"
                                                   "data: [DONE]\n\n",
                                       }});

  ava::app::HeadlessPermissionPolicyOptions policy_options;
  auto allowed_tool = ava::app::add_headless_allowed_tools(policy_options, "read_file");
  expect(allowed_tool.has_value(), "print policy test configures read_file allow-tool");
  ava::app::runtime::RunOptions runtime_options;
  runtime_options.access_token = "token";
  runtime_options.permission_resolver = ava::app::build_headless_permission_resolver(policy_options);
  ava::app::PrintModeRunOptions const run_options{.output_format = ava::app::PrintOutputFormat::Text, .runtime_options = std::move(runtime_options)};
  std::ostringstream out;
  std::ostringstream err;
  auto result = ava::app::run_print_prompt(*unlocked_session_result, "read outside in print", provider, transport, run_options, out, err);
  expect(result && result->final_text == "policy allowed" && result->tool_calls == 1, "print mode uses supplied headless permission resolver for tool asks");
  expect(transport.requests().size() == 2 && transport.requests()[1].body.find("outside print policy") != std::string::npos,
         "print mode continuation includes allow-tool-approved read_file result");
}

void test_app_print_mode_default_permission_denial_is_actionable()
{
  auto const root = create_empty_root("app-print-default-permission-deny");

  auto const workspace = root / "workspace";
  auto const outside_path = root / "outside.txt";
  auto const paths = app_test_paths(root);
  std::filesystem::create_directories(workspace);
  write_test_file(outside_path, "outside print deny");

  ava::app::runtime::OpenContext open_context;
  open_context.workspace_dir = workspace;
  open_context.current_dir = workspace;
  open_context.mode = ava::agent::Mode::Build;
  open_context.paths = paths;
  auto unlocked_session_result = ava::app::runtime::Session::open(open_context);
  expect(unlocked_session_result.has_value(), "print permission denial test opens runtime session");
  if (!unlocked_session_result)
    return;

  ava::provider::OpenAIProvider const provider("https://api.example.test");
  ava::tests::FakeTransport transport({ava::http::HttpResponse{
                                           .status_code = 200,
                                           .headers = {},
                                           .body = "data: {\"type\":\"response.function_call.added\",\"call_id\":"
                                                   "\"call_outside\",\"name\":\"read_file\"}\n\n"
                                                   "data: "
                                                   "{\"type\":\"response.function_call_arguments.delta\","
                                                   "\"call_id\":\"call_outside\",\"delta\":\"{"
                                                   "\\\"path\\\":\\\"" +
                                                   ava::core::json::escape(outside_path.generic_string()) +
                                                   "\\\"}\"}\n\n"
                                                   "data: [DONE]\n\n",
                                       },
                                       ava::http::HttpResponse{
                                           .status_code = 200,
                                           .headers = {},
                                           .body = "data: {\"type\":\"response.output_text.delta\",\"delta\":"
                                                   "\"denied handled\"}\n\n"
                                                   "data: [DONE]\n\n",
                                       }});

  ava::app::runtime::RunOptions runtime_options;
  runtime_options.access_token = "token";
  ava::app::PrintModeRunOptions const run_options{.output_format = ava::app::PrintOutputFormat::Text, .runtime_options = std::move(runtime_options)};
  std::ostringstream out;
  std::ostringstream err;
  auto result = ava::app::run_print_prompt(*unlocked_session_result, "read outside without permission policy", provider, transport, run_options, out, err);
  auto const diagnostic = err.str();
  expect_all("print mode emits actionable permission denial diagnostics to stderr",
             {{"permission denial", diagnostic.find("permission_denied: tool requires permission") != std::string::npos},
              {"request id", diagnostic.find("request_id: permreq_") != std::string::npos},
              {"default-deny reason", diagnostic.find("resolution_reason: print mode denied permission by default") != std::string::npos},
              {"audit command", diagnostic.find("inspect: /permissions audit show permreq_") != std::string::npos},
              {"diagnose command", diagnostic.find("diagnose: /permissions diagnose permreq_") != std::string::npos}});
  if (!require(result.has_value(), "denied read finishes with a tool error result"))
    return;
  expect_eq(result->final_text, std::string("denied handled"), "print mode continues after the denied tool result");
  expect_eq(result->tool_calls, std::size_t{1}, "print mode attempts exactly one denied read");
  expect_eq(transport.requests().size(), std::size_t{2}, "denied read sends one continuation");
  expect_eq(result->tool_timeline.size(), std::size_t{1}, "denied read has one timeline result");
  if (transport.requests().size() == 2 && result->tool_timeline.size() == 1)
    expect_all("denied read never forwards the file contents",
               {{"private content absent", transport.requests()[1].body.find("outside print deny") == std::string::npos},
                {"tool failed", result->tool_timeline.front().status == ava::agent::ToolTimelineStatus::Error}});
}

void test_runtime_ava_authority_roots_are_shared_with_direct_tool_context()
{
  auto const root = create_empty_root("app-runtime-command-authority-roots");
  auto const workspace = root / "workspace";
  auto const paths = app_test_paths(root);
  std::filesystem::create_directories(workspace);

  ava::app::runtime::OpenContext open_context;
  open_context.workspace_dir = workspace;
  open_context.current_dir = workspace;
  open_context.paths = paths;
  auto unlocked_session_result = ava::app::runtime::Session::open(open_context);
  expect(unlocked_session_result.has_value(), "runtime authority-root test opens a session");
  if (!unlocked_session_result)
    return;
  ava::app::runtime::session_ts& unlocked_session = *unlocked_session_result;
  auto const roots = ava::app::runtime::session_ts::rat(unlocked_session)->ava_authority_roots_1();
  auto const rule_store = ava::app::runtime::session_ts::rat(unlocked_session)->permission_rule_store();
  auto const direct_context = ava::app::make_tool_context(unlocked_session, nullptr);
  auto const contains = [&roots](std::filesystem::path const& path) {
    auto const normalized = path.lexically_normal();
    return std::ranges::any_of(roots, [&normalized](std::filesystem::path const& root_path) {
      auto const relative = normalized.lexically_relative(root_path);
      auto const text = relative.generic_string();
      return !relative.empty() && relative != ".." && !text.starts_with("../");
    });
  };
  expect(contains(paths.ava_config_dir) && contains(paths.ava_state_dir) && contains(paths.sessions_dir) && direct_context.ava_authority_roots == roots,
         "one bounded deduplicated app helper supplies config, state, session, and credential authority roots to direct command ToolContexts");
  expect(direct_context.protected_permission_rule_store && direct_context.protected_permission_rule_store->global_rules_file == rule_store.global_rules_file &&
             direct_context.protected_permission_rule_store->workspace_rules_file == rule_store.workspace_rules_file &&
             direct_context.protected_permission_rule_store->workspace_dir == rule_store.workspace_dir &&
             direct_context.protected_permission_rule_store->anchor_set == nullptr,
         "make_tool_context projects the session permission-rule store as path-only protection identity without AnchorSet");
}

void test_app_print_mode_model_command_persistent_deny_preflight()
{
  auto const root = create_empty_root("app-print-model-command-persistent-deny");
  auto const workspace = root / "workspace";
  auto const paths = app_test_paths(root);
  std::filesystem::create_directories(workspace);
  expect(::chmod(root.c_str(), S_IRWXU) == 0 && ::chmod(workspace.c_str(), S_IRWXU) == 0,
         "print model-command persistent Deny fixture keeps sealed planning roots owner-only");

  ava::app::runtime::OpenContext open_context;
  open_context.workspace_dir = workspace;
  open_context.current_dir = workspace;
  open_context.mode = ava::agent::Mode::Build;
  open_context.paths = paths;
  auto unlocked_session_result = ava::app::runtime::Session::open(open_context);
  expect(unlocked_session_result.has_value(), "print model-command persistent Deny test opens runtime session");
  if (!unlocked_session_result)
    return;
  ava::app::runtime::session_ts& unlocked_session = *unlocked_session_result;

  CRITICAL_AREA_BEGIN_W(session);

  auto added = ava::permissions::add_persistent_permission_rule(session_w->permission_rule_store(),
                                                                ava::permissions::PermissionRuleDraft{.scope = ava::permissions::PermissionRuleScope::Workspace,
                                                                                                      .action = ava::permissions::PermissionAction::Deny,
                                                                                                      .operation = ava::permissions::Operation::RunCommand,
                                                                                                      .mode = ava::permissions::PermissionRuleMode::Build,
                                                                                                      .tool_name = "bash",
                                                                                                      .target_path = {},
                                                                                                      .command = "ls",
                                                                                                      .command_recipe_key = {},
                                                                                                      .recipe_display = {},
                                                                                                      .critical_acknowledged = false,
                                                                                                      .reason = "external exact model-command deny",
                                                                                                      .actor = "test"});
  expect(added.has_value(), "print model-command persistent Deny test stores an external exact Deny");
  if (!added)
    return;

  ava::provider::OpenAIProvider const provider("https://api.example.test");
  ava::tests::FakeTransport transport(
      {sse_response("data: {\"type\":\"response.function_call.added\",\"call_id\":\"call_print_bash\",\"name\":\"bash\"}\n\n"
                    "data: {\"type\":\"response.function_call_arguments.delta\",\"call_id\":\"call_print_bash\",\"delta\":\"{\\\"command\\\":\\\"ls\\\"}\"}\n\n"
                    "data: {\"type\":\"response.function_call.done\",\"call_id\":\"call_print_bash\"}\n\n"
                    "data: [DONE]\n\n"),
       sse_response(final_text_sse("persistent model deny handled"))});
  int interactive_prompts = 0;
  ava::app::runtime::RunOptions runtime_options;
  runtime_options.access_token = "token";
  runtime_options.permission_resolver =
      [&interactive_prompts](ava::permissions::PermissionPrompt const&) -> ava::core::Result<ava::permissions::PermissionResolutionDecision> {
    ++interactive_prompts;
    return ava::permissions::PermissionResolution::Allow;
  };
  ava::app::PrintModeRunOptions const run_options{.output_format = ava::app::PrintOutputFormat::Text, .runtime_options = std::move(runtime_options)};
  std::ostringstream out;
  std::ostringstream err;
  CRITICAL_AREA_END_W(session);

  auto result = ava::app::run_print_prompt(unlocked_session, "model tries ls", provider, transport, run_options, out, err);

  CRITICAL_AREA_CONTINUE_W(session);

  auto entries = session_w->store.load();
  bool saw_preflight_deny = false;
  if (entries)
  {
    for (auto const& entry : *entries)
    {
      saw_preflight_deny = saw_preflight_deny || (entry.type == ava::session::EntryType::PermissionDecision &&
                                                  ava::core::json::string_field(entry.data_json, "resolution") == "deny" &&
                                                  ava::core::json::string_field(entry.data_json, "resolution_source") == "persistent_rule" &&
                                                  ava::core::json::string_field(entry.data_json, "rule_id") == added->rule_id);
    }
  }
  expect(result && result->final_text == "persistent model deny handled" && result->tool_calls == 1 && interactive_prompts == 0 &&
             result->tool_timeline.size() == 1 && result->tool_timeline.front().status == ava::agent::ToolTimelineStatus::Error && saw_preflight_deny,
         "runtime prompt wires persistent exact Denies into model-command auto-Allow preflight before execution or interactive resolution");
}

void test_app_print_mode_uses_persistent_permission_rules()
{
  auto const root = create_empty_root("app-print-persistent-permission-rule");

  auto const workspace = root / "workspace";
  auto const paths = app_test_paths(root);
  std::filesystem::create_directories(workspace);
  auto const outside_path = root / "outside-print-rule.txt";
  write_test_file(outside_path, "outside print persistent rule note");

  ava::app::runtime::OpenContext open_context;
  open_context.workspace_dir = workspace;
  open_context.current_dir = workspace;
  open_context.paths = paths;
  auto unlocked_session_result = ava::app::runtime::Session::open(open_context);
  expect(unlocked_session_result.has_value(), "print persistent permission rule test opens runtime session");
  if (!unlocked_session_result)
    return;
  ava::app::runtime::session_ts& unlocked_session = *unlocked_session_result;

  CRITICAL_AREA_BEGIN_W(session);

  auto const store = session_w->permission_rule_store();
  auto added =
      ava::permissions::add_persistent_permission_rule(store, ava::permissions::PermissionRuleDraft{.scope = ava::permissions::PermissionRuleScope::Workspace,
                                                                                                    .action = ava::permissions::PermissionAction::Allow,
                                                                                                    .operation = ava::permissions::Operation::ReadFile,
                                                                                                    .mode = ava::permissions::PermissionRuleMode::Any,
                                                                                                    .tool_name = "",
                                                                                                    .target_path = outside_path,
                                                                                                    .command = "",
                                                                                                    .command_recipe_key = {},
                                                                                                    .recipe_display = {},
                                                                                                    .critical_acknowledged = false,
                                                                                                    .reason = "allow exact print outside read",
                                                                                                    .actor = "test"});
  expect(added.has_value(), "print persistent permission rule test stores allow rule");
  if (!added)
    return;

  ava::provider::OpenAIProvider const provider("https://api.example.test");
  ava::tests::FakeTransport transport(
      {sse_response(read_file_call_sse(outside_path.generic_string())), sse_response(final_text_sse("persistent print allowed"))});
  ava::app::runtime::RunOptions runtime_options;
  runtime_options.access_token = "token";
  ava::app::PrintModeRunOptions const run_options{.output_format = ava::app::PrintOutputFormat::Text, .runtime_options = std::move(runtime_options)};
  std::ostringstream out;
  std::ostringstream err;
  CRITICAL_AREA_END_W(session);

  auto result = ava::app::run_print_prompt(unlocked_session, "read outside with persistent print rule", provider, transport, run_options, out, err);

  CRITICAL_AREA_CONTINUE_W(session);

  auto entries = session_w->store.load();
  if (!require(entries.has_value(), "persistent print permission audit reloads"))
    return;
  auto const audits = permission_entries(*entries);
  bool persistent_audited = false;
  for (auto const& audit : audits)
  {
    persistent_audited = persistent_audited || (ava::core::json::string_field(audit.data_json, "resolution_source") == "persistent_rule" &&
                                                ava::core::json::string_field(audit.data_json, "resolution") == "allow" &&
                                                ava::core::json::string_field(audit.data_json, "rule_id") == added->rule_id);
  }
  if (!require(result.has_value(), "persistent print permission prompt completes"))
    return;
  expect_eq(result->final_text, std::string("persistent print allowed"), "persistent rule permits continuation");
  expect_eq(result->tool_calls, std::size_t{1}, "persistent rule executes exactly one read");
  expect(persistent_audited, "print mode persistent permission decisions are audited with the matching rule id");
  expect_eq(transport.requests().size(), std::size_t{2}, "persistent allow sends one continuation");
  if (transport.requests().size() == 2)
    expect(transport.requests()[1].body.find("outside print persistent rule note") != std::string::npos,
           "persistent allow actually reads and forwards the approved file");
}

void test_app_print_mode_refreshes_expired_oauth_before_provider_request()
{
  auto const root = create_empty_root("app-print-oauth-refresh");

  auto const workspace = root / "workspace";
  auto const paths = app_test_paths(root);
  std::filesystem::create_directories(workspace);
  auto stored = ava::config::store_openai_credential(paths, ava::config::OpenAICredential{.type = ava::config::OpenAICredentialType::OAuth,
                                                                                          .access_token = "expired-print-access",
                                                                                          .refresh_token = "print-refresh",
                                                                                          .expires_at = 100,
                                                                                          .account_id = "acct_old",
                                                                                          .source_path = {}});
  expect(stored.has_value(), "print OAuth refresh test stores expired credential");

  ava::provider::OpenAIProvider const provider("https://api.example.test");
  ava::tests::FakeTransport transport({ava::http::HttpResponse{
                                           .status_code = 200,
                                           .headers = {},
                                           .body = "{\"access_token\":\"print-refreshed-access\","
                                                   "\"refresh_token\":\"print-rotated-refresh\","
                                                   "\"expires_in\":3600,\"account_id\":\"acct_print\"}",
                                       },
                                       ava::http::HttpResponse{
                                           .status_code = 200,
                                           .headers = {},
                                           .body = "data: {\"type\":\"response.output_text.delta\",\"delta\":"
                                                   "\"print refreshed answer\"}\n\n"
                                                   "data: [DONE]\n\n",
                                       }});

  ava::app::PrintModeOptions options;
  options.open_context.workspace_dir = workspace;
  options.open_context.current_dir = workspace;
  options.open_context.mode = ava::agent::Mode::Build;
  options.open_context.paths = paths;
  options.explicit_prompt = "hello refreshed print";
  options.provider_override = std::cref(provider);
  options.transport_override = std::ref(transport);

  std::istringstream in;
  std::ostringstream out;
  std::ostringstream err;
  bool threw = false;
  try
  {
    ava::app::run_print_mode(options, in, out, err);
  }
  catch (AIAlert::Error const&)
  {
    threw = true;
  }
  expect(!threw && out.str() == "print refreshed answer" && err.str().empty(), "print mode completes after refreshing expired OAuth credentials");
  expect(transport.requests().size() == 2 && transport.requests()[0].url == "https://auth.openai.com/oauth/token" &&
             transport.requests()[1].headers.at("Authorization") == "Bearer print-refreshed-access" &&
             transport.requests()[1].headers.at("ChatGPT-Account-Id") == "acct_print" &&
             transport.requests()[1].body.find("hello refreshed print") != std::string::npos,
         "print mode refreshes OAuth before sending provider request");
  auto persisted = ava::config::load_openai_credential(paths);
  expect(
      persisted && persisted->has_value() && (*persisted)->access_token == "print-refreshed-access" && (*persisted)->refresh_token == "print-rotated-refresh",
      "print mode OAuth preflight persists refreshed credential before provider startup");
}

void test_app_print_offline_fails_before_auth_refresh_or_provider_request()
{
  auto const root = create_empty_root("app-print-offline");

  auto const workspace = root / "workspace";
  auto const paths = app_test_paths(root);
  std::filesystem::create_directories(workspace);
  auto stored = ava::config::store_openai_credential(paths, ava::config::OpenAICredential{.type = ava::config::OpenAICredentialType::OAuth,
                                                                                          .access_token = "expired-offline-access",
                                                                                          .refresh_token = "offline-refresh",
                                                                                          .expires_at = 100,
                                                                                          .account_id = "acct_offline",
                                                                                          .source_path = {}});
  expect(stored.has_value(), "print offline test stores expired credential");

  ava::provider::OpenAIProvider const provider("https://api.example.test");
  ava::tests::FakeTransport transport({ava::http::HttpResponse{.status_code = 200, .headers = {}, .body = "{}"}});

  ava::app::PrintModeOptions options;
  options.open_context.workspace_dir = workspace;
  options.open_context.current_dir = workspace;
  options.open_context.mode = ava::agent::Mode::Build;
  options.open_context.paths = paths;
  options.open_context.offline = true;
  options.explicit_prompt = "hello offline print";
  options.provider_override = std::cref(provider);
  options.transport_override = std::ref(transport);

  std::istringstream in;
  std::ostringstream out;
  std::ostringstream err;
  std::error_code code;
  try
  {
    ava::app::run_print_mode(options, in, out, err);
  }
  catch (ava::app::AIAlert::ExitCode const& error)
  {
    code = error.getCode();
  }
  expect(code == ava::app::ExitCode::run_failed && out.str().empty() && err.str().find("offline mode is enabled") != std::string::npos,
         "print offline mode fails with a clear offline error");
  expect(transport.requests().empty(), "print offline mode skips OAuth refresh and provider requests");
}

// The outcome of a connect function that ran with redirected standard streams.
struct ConnectRun
{
  ava::app::ExitCode exit_code = ava::app::ExitCode::success;  // The code of a thrown ExitCode, or success.
  std::string out;                                              // Everything written to std::cout.
  std::string err;                                              // Everything written to std::cerr, followed by the message of a thrown ExitCode.
};

// Run connect with std::cin reading input and std::cout and std::cerr captured.
//
// A thrown ava::app::AIAlert::ExitCode is caught and reported in the result, as main would, without the program name.
template <typename Connect>
ConnectRun run_connect(std::string input, Connect&& connect)
{
  std::istringstream in(std::move(input));
  std::ostringstream out;
  std::ostringstream err;
  ConnectRun result;
  {
    StreamRedirect const redirect_in{std::cin, in.rdbuf()};
    StreamRedirect const redirect_out{std::cout, out.rdbuf()};
    StreamRedirect const redirect_err{std::cerr, err.rdbuf()};
    try
    {
      std::forward<Connect>(connect)();
    }
    catch (ava::app::AIAlert::ExitCode const& error)
    {
      result.exit_code = static_cast<ava::app::ExitCode>(error.getCode().value());
      err << error;
    }
  }
  result.out = out.str();
  result.err = err.str();
  return result;
}

void test_app_connect_provider_credentials_headlessly()
{
  ScopedEnvVar moonshot_provider_key("MOONSHOT_API_KEY", std::nullopt);
  ScopedStdinTerminalState terminal_state;
  auto const root = create_empty_root("app-connect-provider-credentials");

  auto const paths = app_test_paths(root);

  auto const anthropic = run_connect("anthropic-api-key\n", [&] {
    ava::app::run_connect_provider_credential(
        paths, ava::app::ConnectProviderCredentialOptions{
                   .provider_id = "anthropic", .credential_type = ava::app::ConnectCredentialType::ApiKey, .env_var = std::nullopt});
  });
  expect(anthropic.exit_code == ava::app::ExitCode::success && anthropic.err.empty() && anthropic.out.find("Stored API key credential") != std::string::npos,
         "headless provider connect stores Anthropic API key from stdin");
  ava::tests::FakeTransport transport({});
  auto anthropic_credential = ava::config::provider_credential_for_request(paths, "anthropic", transport);
  expect(anthropic_credential && anthropic_credential->has_value() && (*anthropic_credential)->access_token == "anthropic-api-key" &&
             (*anthropic_credential)->credential_type == "api_key",
         "headless provider connect writes loadable Anthropic API key auth");

  ScopedEnvVar moonshot_key("AVA_TEST_MOONSHOT_KEY", "moonshot-api-key");
  auto const moonshot = run_connect("", [&] {
    ava::app::run_connect_provider_credential(
        paths, ava::app::ConnectProviderCredentialOptions{
                   .provider_id = "moonshot", .credential_type = ava::app::ConnectCredentialType::ApiKey, .env_var = "AVA_TEST_MOONSHOT_KEY"});
  });
  expect(moonshot.exit_code == ava::app::ExitCode::success && moonshot.err.empty(), "headless provider connect stores Moonshot API key from environment");
  auto moonshot_credential = ava::config::provider_credential_for_request(paths, "moonshot", transport);
  expect(moonshot_credential && moonshot_credential->has_value() && (*moonshot_credential)->access_token == "moonshot-api-key" &&
             (*moonshot_credential)->credential_type == "api_key",
         "headless provider connect writes loadable Moonshot API key auth");
  anthropic_credential = ava::config::provider_credential_for_request(paths, "anthropic", transport);
  expect(anthropic_credential && anthropic_credential->has_value() && (*anthropic_credential)->access_token == "anthropic-api-key",
         "headless provider connect preserves existing provider credentials when adding another provider");

  auto const invalid_env = run_connect("", [&] {
    ava::app::run_connect_provider_credential(
        paths, ava::app::ConnectProviderCredentialOptions{
                   .provider_id = "anthropic", .credential_type = ava::app::ConnectCredentialType::ApiKey, .env_var = "sk-should-not-be-echoed"});
  });
  expect(invalid_env.exit_code == ava::app::ExitCode::credentials_unavailable && invalid_env.out.empty() &&
             invalid_env.err.find("credential env var name is invalid") != std::string::npos &&
             invalid_env.err.find("sk-should-not-be-echoed") == std::string::npos,
         "headless provider connect rejects invalid env names without echoing secrets");

  ScopedEnvVar missing_key("SKSHOULDNOTBEECHOED", std::nullopt);
  auto const missing_env = run_connect("", [&] {
    ava::app::run_connect_provider_credential(
        paths, ava::app::ConnectProviderCredentialOptions{
                   .provider_id = "anthropic", .credential_type = ava::app::ConnectCredentialType::ApiKey, .env_var = "SKSHOULDNOTBEECHOED"});
  });
  expect(missing_env.exit_code == ava::app::ExitCode::credentials_unavailable && missing_env.out.empty() &&
             missing_env.err.find("credential env var is not set") != std::string::npos && missing_env.err.find("SKSHOULDNOTBEECHOED") == std::string::npos,
         "headless provider connect omits env var names from missing-env errors");

  auto const empty_stdin = run_connect("\r\n", [&] {
    ava::app::run_connect_provider_credential(
        paths, ava::app::ConnectProviderCredentialOptions{
                   .provider_id = "anthropic", .credential_type = ava::app::ConnectCredentialType::ApiKey, .env_var = std::nullopt});
  });
  expect(empty_stdin.exit_code == ava::app::ExitCode::credentials_unavailable && empty_stdin.out.empty() &&
             empty_stdin.err.find("credential stdin was empty") != std::string::npos,
         "headless provider connect rejects empty stdin credentials");
  auto after_empty = ava::config::provider_credential_for_request(paths, "anthropic", transport);
  expect(after_empty && after_empty->has_value() && (*after_empty)->access_token == "anthropic-api-key",
         "empty headless connect does not overwrite the existing credential");
  auto const whitespace = run_connect(" \t \r\n", [&] {
    ava::app::run_connect_provider_credential(
        paths, {.provider_id = "anthropic", .credential_type = ava::app::ConnectCredentialType::ApiKey, .env_var = std::nullopt});
  });
  expect_all("whitespace headless connect rejects the secret", {{"failure status", whitespace.exit_code == ava::app::ExitCode::credentials_unavailable},
                                                                {"no success output", whitespace.out.empty()},
                                                                {"diagnostic", !whitespace.err.empty()}});
  auto after_whitespace = ava::config::provider_credential_for_request(paths, "anthropic", transport);
  expect(after_whitespace && after_whitespace->has_value() && (*after_whitespace)->access_token == "anthropic-api-key",
         "whitespace headless connect preserves the existing credential");

  auto const wizard_root = create_empty_root("app-connect-provider-wizard");
  auto const wizard_paths = app_test_paths(wizard_root);
  auto const tty_menu_options = ava::app::ConnectProviderWizardOptions{.provider_id = std::nullopt, .credential_type = std::nullopt, .stdin_is_tty = true};
  auto const wizard = run_connect("anthropic\nwizard-api-key\n", [&] { ava::app::run_connect_provider_wizard(wizard_paths, tty_menu_options); });
  expect(wizard.exit_code == ava::app::ExitCode::success && wizard.err.empty() && wizard.out.find("Add credential") != std::string::npos &&
             wizard.out.find("Select provider") != std::string::npos && wizard.out.find("Stored anthropic API key credential") != std::string::npos,
         "interactive provider wizard opens a searchable provider menu before prompting for secret");
  auto wizard_anthropic = ava::config::provider_credential_for_request(wizard_paths, "anthropic", transport);
  expect(wizard_anthropic && wizard_anthropic->has_value() && (*wizard_anthropic)->access_token == "wizard-api-key",
         "interactive provider wizard stores a loadable credential");

  auto const openai_wizard_root = create_empty_root("app-connect-openai-wizard");
  auto const openai_wizard_paths = app_test_paths(openai_wizard_root);
  auto const openai_wizard = run_connect("3\nwizard-openai-api-key\n", [&] {
    ava::app::run_connect_openai_wizard(openai_wizard_paths,
                                        ava::app::ConnectProviderWizardOptions{.provider_id = "openai", .credential_type = std::nullopt, .stdin_is_tty = true});
  });
  expect(openai_wizard.exit_code == ava::app::ExitCode::success && openai_wizard.err.empty() &&
             openai_wizard.out.find("OpenAI login method") != std::string::npos &&
             openai_wizard.out.find("ChatGPT Pro/Plus (headless OAuth)") != std::string::npos &&
             openai_wizard.out.find("Stored openai API key credential") != std::string::npos,
         "interactive OpenAI connect command opens method picker and stores selected API key credential");
  auto openai_wizard_credential = ava::config::load_openai_credential(openai_wizard_paths);
  expect(openai_wizard_credential && openai_wizard_credential->has_value() && (*openai_wizard_credential)->type == ava::config::OpenAICredentialType::ApiKey &&
             (*openai_wizard_credential)->access_token == "wizard-openai-api-key",
         "interactive OpenAI connect command writes a loadable OpenAI credential");

  auto const non_tty_openai_wizard = run_connect("", [&] {
    ava::app::run_connect_openai_wizard(
        openai_wizard_paths, ava::app::ConnectProviderWizardOptions{.provider_id = "openai", .credential_type = std::nullopt, .stdin_is_tty = false});
  });
  expect(non_tty_openai_wizard.exit_code == ava::app::ExitCode::usage && non_tty_openai_wizard.out.empty() &&
             non_tty_openai_wizard.err.find("--headless-oauth") != std::string::npos,
         "interactive OpenAI connect command points non-tty callers at headless OAuth");

  auto const cancelled_wizard = run_connect("\x1b", [&] { ava::app::run_connect_provider_wizard(wizard_paths, tty_menu_options); });
  expect(
      cancelled_wizard.exit_code == ava::app::ExitCode::credentials_unavailable && cancelled_wizard.err.find("provider login cancelled") != std::string::npos,
      "interactive provider wizard cancels on standalone escape without waiting for more input");
  auto after_cancel = ava::config::provider_credential_for_request(wizard_paths, "anthropic", transport);
  expect(after_cancel && after_cancel->has_value() && (*after_cancel)->access_token == "wizard-api-key",
         "cancelling the provider wizard preserves the existing credential");

  auto const arrow_wizard = run_connect("\x1b[B\narrow-api-key\n", [&] { ava::app::run_connect_provider_wizard(wizard_paths, tty_menu_options); });
  expect(arrow_wizard.exit_code == ava::app::ExitCode::success && arrow_wizard.err.empty(),
         "interactive provider wizard supports arrow-key provider selection");
  wizard_anthropic = ava::config::provider_credential_for_request(wizard_paths, "anthropic", transport);
  expect(wizard_anthropic && wizard_anthropic->has_value() && (*wizard_anthropic)->access_token == "arrow-api-key",
         "interactive provider wizard arrow selection stores the selected provider credential");

  auto const ignored_escape_wizard =
      run_connect("\x1b[Canthropic\nright-arrow-api-key\n", [&] { ava::app::run_connect_provider_wizard(wizard_paths, tty_menu_options); });
  expect(ignored_escape_wizard.exit_code == ava::app::ExitCode::success && ignored_escape_wizard.err.empty(),
         "interactive provider wizard ignores unsupported escape sequences without polluting search text");
  expect(ignored_escape_wizard.out.find("Search: anthropic") != std::string::npos,
         "interactive provider wizard keeps typed search text after unsupported escape sequence");
  wizard_anthropic = ava::config::provider_credential_for_request(wizard_paths, "anthropic", transport);
  expect(wizard_anthropic && wizard_anthropic->has_value() && (*wizard_anthropic)->access_token == "right-arrow-api-key",
         "interactive provider wizard stores typed provider after ignoring unsupported escape sequence");

  auto const non_tty_wizard = run_connect("", [&] {
    ava::app::run_connect_provider_wizard(
        wizard_paths,
        ava::app::ConnectProviderWizardOptions{.provider_id = "anthropic", .credential_type = ava::app::ConnectCredentialType::ApiKey, .stdin_is_tty = false});
  });
  expect(non_tty_wizard.exit_code == ava::app::ExitCode::usage && non_tty_wizard.out.empty() &&
             non_tty_wizard.err.find("interactive provider login requires a terminal") != std::string::npos,
         "interactive provider wizard refuses to prompt without a tty");
}

void test_app_print_json_mode_outputs_runtime_events()
{
  auto const root = create_empty_root("app-print-json");

  auto const workspace = root / "workspace";
  auto const paths = app_test_paths(root);
  std::filesystem::create_directories(workspace);

  ava::app::runtime::OpenContext open_context;
  open_context.workspace_dir = workspace;
  open_context.current_dir = workspace;
  open_context.mode = ava::agent::Mode::Plan;
  open_context.paths = paths;
  auto unlocked_session_result = ava::app::runtime::Session::open(open_context);
  expect(unlocked_session_result.has_value(), "print json test opens runtime session");
  if (!unlocked_session_result)
    return;

  ava::provider::OpenAIProvider const provider("https://api.example.test");
  ava::tests::FakeTransport transport({ava::http::HttpResponse{
      .status_code = 200,
      .headers = {},
      .body = "data: {\"type\":\"response.output_text.delta\",\"delta\":\"json answer\"}\n\n"
              "data: [DONE]\n\n",
  }});
  ava::app::runtime::RunOptions runtime_options;
  runtime_options.access_token = "token";
  ava::app::PrintModeRunOptions const run_options{.output_format = ava::app::PrintOutputFormat::Json, .runtime_options = runtime_options};
  std::ostringstream out;
  std::ostringstream err;
  auto result = ava::app::run_print_prompt(*unlocked_session_result, "json prompt", provider, transport, run_options, out, err);
  auto const jsonl = out.str();
  auto const last_break = jsonl.size() > 1 ? jsonl.rfind('\n', jsonl.size() - 2) : std::string::npos;
  auto const last_line = jsonl.substr(last_break == std::string::npos ? 0 : last_break + 1);
  expect(result && result->final_text == "json answer", "print json mode returns agent result");
  expect(err.str().empty(), "print json mode leaves diagnostics on stderr only when needed");
  expect(std::count(jsonl.begin(), jsonl.end(), '\n') == 4 && jsonl.find("\"schema_version\":1") != std::string::npos &&
             jsonl.find("\"event_id\":\"event_") != std::string::npos && jsonl.find("\"name\":\"session_start\"") != std::string::npos &&
             jsonl.find("\"name\":\"user_message\"") != std::string::npos && jsonl.find("\"name\":\"assistant_message\"") != std::string::npos &&
             jsonl.find("\"payload\":{\"text\":\"json answer\"}") != std::string::npos && last_line.find("\"name\":\"done\"") != std::string::npos,
         "print json mode writes JSONL event envelopes ending in done");

  auto unlocked_error_session_result = ava::app::runtime::Session::open(open_context);
  expect(unlocked_error_session_result.has_value(), "print json error test opens runtime session");
  if (!unlocked_error_session_result)
    return;
  ava::tests::FakeTransport error_transport({ava::http::HttpResponse{
      .status_code = 500,
      .headers = {},
      .body =
          R"({"error":{"message":"safe upstream failure","unknown":{"private":"CLI_HTTP_NESTED_CANARY"}},"unknown":"CLI_HTTP_OUTER_CANARY","authorization":"Bearer CLI_HTTP_BEARER_CANARY"})",
  }});
  std::ostringstream error_out;
  std::ostringstream error_err;
  auto error_result = ava::app::run_print_prompt(*unlocked_error_session_result, "json error", provider, error_transport, run_options, error_out, error_err);
  auto const error_jsonl = error_out.str();
  auto const error_last_break = error_jsonl.size() > 1 ? error_jsonl.rfind('\n', error_jsonl.size() - 2) : std::string::npos;
  auto const error_last_line = error_jsonl.substr(error_last_break == std::string::npos ? 0 : error_last_break + 1);
  auto const formatted_error = error_result ? std::string{} : error_result.error().format();
  auto const combined_error_output = error_jsonl + error_err.str() + formatted_error;
  expect(!error_result && error_err.str().empty() && error_last_line.find("\"name\":\"error\"") != std::string::npos &&
             combined_error_output.find("OpenAI HTTP request failed with status 500") != std::string::npos &&
             combined_error_output.find("safe upstream failure") == std::string::npos &&
             combined_error_output.find("CLI_HTTP_NESTED_CANARY") == std::string::npos &&
             combined_error_output.find("CLI_HTTP_OUTER_CANARY") == std::string::npos &&
             combined_error_output.find("CLI_HTTP_BEARER_CANARY") == std::string::npos,
         "print JSON CLI errors expose fixed status diagnostics without provider-controlled payload fields");
}

void test_app_print_json_mode_streams_provider_deltas_before_final_message()
{
  auto const root = create_empty_root("app-print-json-streaming");

  auto const workspace = root / "workspace";
  auto const paths = app_test_paths(root);
  std::filesystem::create_directories(workspace);

  ava::app::runtime::OpenContext open_context;
  open_context.workspace_dir = workspace;
  open_context.current_dir = workspace;
  open_context.mode = ava::agent::Mode::Plan;
  open_context.paths = paths;
  auto unlocked_session_result = ava::app::runtime::Session::open(open_context);
  expect(unlocked_session_result.has_value(), "print json streaming test opens runtime session");
  if (!unlocked_session_result)
    return;

  ava::provider::OpenAIProvider const provider("https://api.example.test");
  ChunkedStreamingTransport transport({"data: {\"type\":\"response.output_text.delta\",\"delta\":\"json \"}\n\n",
                                       "data: {\"type\":\"response.output_text.delta\",\"delta\":\"stream\"}\n\n", "data: [DONE]\n\n"});
  ava::app::runtime::RunOptions runtime_options;
  runtime_options.access_token = "token";
  ava::app::PrintModeRunOptions const run_options{.output_format = ava::app::PrintOutputFormat::Json, .runtime_options = runtime_options};
  std::ostringstream out;
  std::ostringstream err;
  auto result = ava::app::run_print_prompt(*unlocked_session_result, "json streaming prompt", provider, transport, run_options, out, err);
  auto const jsonl = out.str();
  auto const update_position = jsonl.find("\"name\":\"message_update\"");
  auto const final_position = jsonl.find("\"name\":\"assistant_message\"");
  expect(result && result->final_text == "json stream", "print json streaming mode returns accumulated final text");
  expect(update_position != std::string::npos && final_position != std::string::npos && update_position < final_position &&
             jsonl.find("\"name\":\"message_end\"") != std::string::npos,
         "print json mode emits streaming message deltas before final assistant message");
}

void test_app_print_read_only_rejects_committed_directory_symlink_escape()
{
  std::string const git = ::access("/usr/bin/git", X_OK) == 0 ? "/usr/bin/git" : "/bin/git";
  if (::access(git.c_str(), X_OK) != 0)
  {
    ava::tests::request_skip("committed directory symlink print test requires Git at /usr/bin/git or /bin/git");
    return;
  }
  auto const root = create_empty_root("app-print-committed-symlink");
  auto const workspace = root / "workspace";
  auto const outside = root / "outside";
  std::filesystem::create_directories(workspace);
  std::filesystem::create_directories(outside);
  write_test_file(workspace / "inside.txt", "PRINT-INSIDE-CONTROL-28\n");
  write_test_file(outside / "note.txt", "PRINT-OUTSIDE-CONTENT-28\n");
  write_test_file(outside / "outside-listing-marker-28.txt", "outside listing\n");
  std::error_code link_error;
  std::filesystem::create_directory_symlink("../outside", workspace / "link", link_error);
  if (link_error == std::errc::operation_not_supported)
  {
    request_skip("committed directory symlink print test requires symlink support");
    return;
  }
  expect(!link_error, "print fixture creates a relative directory symlink that can be checked into Git");
  if (link_error)
    return;

  {
    ava::process::Supervisor supervisor;
    auto application = ava::process::OwnerPathV1::application();
    expect(application.has_value(), "committed-symlink fixture creates supervised process ownership");
    if (!application)
      return;
    auto run_git = [&](std::vector<std::string> arguments) {
      auto owner = application->operation();
      auto environment = ava::process::make_mcp_environment_v1(workspace, {{"HOME", root.string()},
                                                                           {"GIT_CONFIG_NOSYSTEM", "1"},
                                                                           {"GIT_CONFIG_GLOBAL", "/dev/null"},
                                                                           {"GIT_AUTHOR_DATE", "2000-01-01T00:00:00Z"},
                                                                           {"GIT_COMMITTER_DATE", "2000-01-01T00:00:00Z"}});
      if (!owner || !environment)
        return false;
      auto const deadline = ava::tests::now_plus_seconds(5);
      auto reservation = supervisor.reserve(*owner, ava::process::ProcessRoleV1::Mcp, {.execution_deadline = deadline});
      if (!reservation)
        return false;
      std::vector<std::string> argv{git,
                                    "-c",
                                    "user.name=AVA Test",
                                    "-c",
                                    "user.email=ava-test@example.invalid",
                                    "-c",
                                    "core.hooksPath=/dev/null",
                                    "-c",
                                    "core.fsmonitor=false",
                                    "-c",
                                    "commit.gpgsign=false"};
      argv.insert(argv.end(), arguments.begin(), arguments.end());
      auto child = supervisor.spawn(std::move(*reservation), {.executable = git,
                                                              .argv = std::move(argv),
                                                              .environment = std::move(*environment),
                                                              .cwd = workspace.string(),
                                                              .stdout_mode = ava::process::StreamModeV1::Discard,
                                                              .stderr_mode = ava::process::StreamModeV1::Discard});
      if (!child)
        return false;
      auto status = supervisor.wait(child->handle, deadline + std::chrono::seconds(1));
      return status && status->kind == ava::process::ExitKindV1::Exited && status->exit_code == 0 &&
             status->reason == ava::process::TerminationReasonV1::NaturalExit && status->cleanup == ava::process::CleanupStateV1::Complete;
    };
    bool const committed = run_git({"init", "--quiet", "--template="}) && run_git({"add", "--", "link"}) &&
                           run_git({"commit", "--quiet", "--no-gpg-sign", "-m", "Committed outside directory symlink"});
    expect(committed, "print fixture commits the outside-directory symlink in an isolated credential-free repository");
    if (!committed)
      return;
    std::filesystem::remove(workspace / "link");
    bool const checked_out = run_git({"checkout", "HEAD", "--", "link"});
    expect(checked_out && std::filesystem::read_symlink(workspace / "link") == "../outside", "Git checkout restores the committed symlink");
    if (!checked_out)
      return;
  }

  ava::app::runtime::OpenContext open_context;
  open_context.workspace_dir = workspace;
  open_context.current_dir = workspace;
  open_context.paths = app_test_paths(root);
  auto session = ava::app::runtime::Session::open(open_context);
  expect(session.has_value(), "print committed-symlink fixture opens a runtime session");
  if (!session)
    return;
  ava::provider::OpenAIProvider const provider("https://api.example.test");
  ava::tests::FakeTransport transport(
      {sse_response(agent_loop_test::tool_call_sse("call_link_read", "read_file", R"({"path":"link/note.txt"})") +
                    agent_loop_test::tool_call_sse("call_link_list", "list_directory", R"({"path":"link"})") +
                    agent_loop_test::tool_call_sse("call_inside", "read_file", R"({"path":"inside.txt"})") + "data: [DONE]\n\n"),
       sse_response(final_text_sse("escape denied"))});
  ava::app::HeadlessPermissionPolicyOptions policy;
  auto allowed = ava::app::add_headless_allow_policy(policy, "read-only");
  expect(allowed.has_value(), "print committed-symlink fixture configures --allow read-only");
  auto resolver = ava::app::build_headless_permission_resolver(policy);
  int prompts = 0;
  ava::app::runtime::RunOptions runtime_options;
  runtime_options.access_token = "offline-test-token";
  runtime_options.isolate_ambient_extensions = true;
  runtime_options.disable_session_mcp = true;
  runtime_options.permission_resolver = [&](auto const& prompt) {
    ++prompts;
    return resolver(prompt);
  };
  ava::app::PrintModeRunOptions const options{.runtime_options = std::move(runtime_options)};
  std::ostringstream out;
  std::ostringstream err;
  auto result = ava::app::run_print_prompt(*session, "Inspect the workspace files.", provider, transport, options, out, err);
  auto const has_status = [&](std::string_view id, ava::agent::ToolTimelineStatus status) {
    return result && std::ranges::any_of(result->tool_timeline, [&](auto const& entry) { return entry.call_id == id && entry.status == status; });
  };
  expect(result && result->tool_calls == 3 && has_status("call_link_read", ava::agent::ToolTimelineStatus::Error) &&
             has_status("call_link_list", ava::agent::ToolTimelineStatus::Error) && has_status("call_inside", ava::agent::ToolTimelineStatus::Success) &&
             prompts == 0 && out.str() == "escape denied",
         "print --allow read-only rejects both read and list through a committed escaping directory symlink while ordinary reads still succeed");
  expect(transport.requests().size() == 2 && transport.requests()[1].body.find("PRINT-INSIDE-CONTROL-28") != std::string::npos,
         "the print continuation contains the successful in-workspace control read");
  for (auto const& request : transport.requests())
    expect(request.body.find("PRINT-OUTSIDE-CONTENT-28") == std::string::npos && request.body.find("outside-listing-marker-28") == std::string::npos,
           "no provider request receives outside bytes or directory entries through the committed symlink");
  expect(out.str().find("PRINT-OUTSIDE-CONTENT-28") == std::string::npos && err.str().find("PRINT-OUTSIDE-CONTENT-28") == std::string::npos &&
             out.str().find("outside-listing-marker-28") == std::string::npos && err.str().find("outside-listing-marker-28") == std::string::npos,
         "print stdout and diagnostics contain no outside content or listing marker");
}

void test_app_print_write_rejects_ancestor_swap_after_permission()
{
  auto const root = create_empty_root("app-print-write-ancestor-swap");
  auto const workspace = root / "workspace";
  auto const outside = root / "outside";
  std::filesystem::create_directories(workspace / "parent");
  std::filesystem::create_directories(outside);
  write_test_file(workspace / "parent" / "note.txt", "inside original\n");
  write_test_file(outside / "note.txt", "outside original\n");
  ava::app::runtime::OpenContext open_context;
  open_context.workspace_dir = workspace;
  open_context.current_dir = workspace;
  open_context.paths = app_test_paths(root);
  auto session = ava::app::runtime::Session::open(open_context);
  expect(session.has_value(), "print write-swap fixture opens a runtime session");
  if (!session)
    return;
  ava::provider::OpenAIProvider const provider("https://api.example.test");
  ava::tests::FakeTransport transport(
      {sse_response(write_file_call_sse("parent/note.txt", "unauthorized replacement\n")), sse_response(final_text_sse("write denied"))});
  int prompts = 0;
  bool swapped = false;
  ava::app::runtime::RunOptions runtime_options;
  runtime_options.access_token = "offline-test-token";
  runtime_options.isolate_ambient_extensions = true;
  runtime_options.disable_session_mcp = true;
  runtime_options.require_explicit_file_permissions = true;
  // Leave require_descriptor_secure_workspace at its non-ACP default. The
  // ordinary print dispatcher must install the workspace descriptor itself.
  runtime_options.permission_resolver =
      [&](ava::permissions::PermissionPrompt const& prompt) -> ava::core::Result<ava::permissions::PermissionResolutionDecision> {
    ++prompts;
    expect(prompt.operation == ava::permissions::Operation::EditFile && prompt.target_path == workspace / "parent" / "note.txt",
           "print write approval is requested for the original in-workspace target");
    if (!swapped)
    {
      std::filesystem::rename(workspace / "parent", workspace / "original-parent");
      std::error_code link_error;
      std::filesystem::create_directory_symlink(outside, workspace / "parent", link_error);
      swapped = !link_error;
    }
    return ava::permissions::PermissionResolution::Allow;
  };
  ava::app::PrintModeRunOptions const options{.runtime_options = std::move(runtime_options)};
  std::ostringstream out;
  std::ostringstream err;
  auto result = ava::app::run_print_prompt(*session, "Update parent/note.txt.", provider, transport, options, out, err);
  expect(swapped && prompts == 1 && result && result->tool_calls == 1 && result->tool_timeline.size() == 1 &&
             result->tool_timeline.front().status == ava::agent::ToolTimelineStatus::Error && out.str() == "write denied",
         "ordinary print execution refuses a write when its checked parent becomes an outside symlink during approval");
  expect(app_read_binary_file(outside / "note.txt") == "outside original\n" &&
             app_read_binary_file(workspace / "original-parent" / "note.txt") == "inside original\n",
         "a permission-time parent swap changes neither the outside target nor the original in-workspace file");
}

void test_app_print_patch_rejects_contained_symlink_target()
{
  auto const root = create_empty_root("app-print-patch-contained-symlink");
  auto const workspace = root / "workspace";
  std::filesystem::create_directories(workspace);
  auto const target = workspace / "original.txt";
  auto const link = workspace / "alias.txt";
  write_test_file(target, "original text\n");
  expect(::chmod(target.c_str(), 0644) == 0, "print patch fixture gives the original target a known non-executable mode");
  std::error_code link_error;
  std::filesystem::create_symlink("original.txt", link, link_error);
  if (link_error == std::errc::operation_not_supported)
    return;
  expect(!link_error, "print patch fixture creates an in-workspace symlink");
  if (link_error)
    return;
  ava::app::runtime::OpenContext open_context;
  open_context.workspace_dir = workspace;
  open_context.current_dir = workspace;
  open_context.paths = app_test_paths(root);
  auto session = ava::app::runtime::Session::open(open_context);
  expect(session.has_value(), "print patch fixture opens a runtime session");
  if (!session)
    return;
  ava::provider::OpenAIProvider const provider("https://api.example.test");
  ava::tests::FakeTransport transport(
      {sse_response(
           agent_loop_test::tool_call_sse("call_patch", "apply_patch", R"({"edits":[{"path":"alias.txt","old_text":"original","new_text":"replacement"}]})") +
           "data: [DONE]\n\n"),
       sse_response(final_text_sse("patch denied"))});
  ava::app::runtime::RunOptions runtime_options;
  runtime_options.access_token = "offline-test-token";
  runtime_options.isolate_ambient_extensions = true;
  runtime_options.disable_session_mcp = true;
  ava::app::PrintModeRunOptions const options{.runtime_options = std::move(runtime_options)};
  std::ostringstream out;
  std::ostringstream err;
  auto result = ava::app::run_print_prompt(*session, "Patch alias.txt.", provider, transport, options, out, err);
  struct stat link_after{};
  struct stat target_after{};
  expect(result && result->tool_calls == 1 && result->tool_timeline.size() == 1 &&
             result->tool_timeline.front().status == ava::agent::ToolTimelineStatus::Error &&
             result->tool_timeline.front().result_summary.find("does not patch through or replace symlinks") != std::string::npos &&
             ::lstat(link.c_str(), &link_after) == 0 && S_ISLNK(link_after.st_mode) && std::filesystem::read_symlink(link) == "original.txt" &&
             ::stat(target.c_str(), &target_after) == 0 && (target_after.st_mode & 07777) == 0644 && app_read_binary_file(target) == "original text\n",
         "print apply_patch rejects a contained symlink without replacing it, changing its target, or inheriting symlink permissions");
}

}  // namespace

void run_app_print_tests()
{
  HermeticTestEnvironment environment("app-print-env-");
  test_app_print_prompt_merging();
  test_invocation_signal_policy_mapping();
  test_parallel_read_search_cli_flags();
  test_headless_permission_policy();
  test_app_print_text_mode_outputs_final_text_only();
  test_app_print_text_mode_sanitizes_terminal_output_and_diagnostics_when_requested();
  test_app_print_text_mode_with_streaming_keeps_stdout_final_only();
  test_app_print_text_mode_reports_stdout_write_failure();
  test_app_print_mode_uses_headless_permission_policy();
  test_app_print_mode_default_permission_denial_is_actionable();
  test_runtime_ava_authority_roots_are_shared_with_direct_tool_context();
  test_app_print_mode_model_command_persistent_deny_preflight();
  test_app_print_mode_uses_persistent_permission_rules();
  test_app_print_mode_refreshes_expired_oauth_before_provider_request();
  test_app_print_offline_fails_before_auth_refresh_or_provider_request();
  test_app_connect_provider_credentials_headlessly();
  test_app_print_json_mode_outputs_runtime_events();
  test_app_print_json_mode_streams_provider_deltas_before_final_message();
  test_app_print_read_only_rejects_committed_directory_symlink_escape();
  test_app_print_write_rejects_ancestor_swap_after_permission();
  test_app_print_patch_rejects_contained_symlink_target();
}

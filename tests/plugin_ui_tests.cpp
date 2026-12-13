// Verify plugin UI validation, lifetime, interaction, and sanitized terminal rendering.
#include "sys.h"
#include "support/TuiEventLoopFixture.h"
#include "tests/support/app_runtime_support.h"
#include "tests/support/process_group_test_support.h"
#include "tests/support/process_test_support.h"
#include "tests/support/session_test_support.h"
#include "tests/support/test_env.h"
#include "tests/support/test_harness.h"
#include "tests/support/tui_test_support.h"
#include "ava/process/supervisor_test_support.h"
#include "ava/app/command_plugins.h"
#include "ava/app/headless_policy.h"
#include "ava/app/plugin_ui_capability.h"
#include "ava/app/project_trust.h"
#include "ava/app/runtime/Session.h"
#include "ava/tui/Composer.h"
#include "ava/tui/TuiTimeoutHandler.h"
#include "ava/tui/composer.h"
#include "ava/tui/composer_internal.h"
#include "ava/tui/runtime_plugin_ui_internal.h"
#include "ava/tui/runtime_state_internal.h"
#include "ava/plugin/enablement.h"
#include "ava/plugin/manifest.h"
#include "ava/plugin/runner.h"
#include "ava/plugin/ui_protocol.h"
#include "ava/permissions/permission.h"
#include "ava/core/UniqueFd.h"
#include "ava/core/json.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <future>
#include <iomanip>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>
#include <signal.h>
#include <sys/types.h>
#include <unistd.h>

namespace ava::plugin {

struct PluginProcessTestAccess
{
  static void advance_command_time(PluginProcess& process, std::chrono::milliseconds elapsed) { process.command_time_advance_ += elapsed; }

  static ava::process::testing::ProcessMonitorSnapshot monitor_snapshot(PluginProcess const& process)
  {
    return ava::process::testing::SupervisorTestAccess::monitor_snapshot(process.operation_scope_.supervisor());
  }

  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT
};

}  // namespace ava::plugin

namespace {

static_assert(!std::is_copy_constructible_v<ava::app::PluginUiInvocationCapability>);
static_assert(!std::is_move_constructible_v<ava::app::PluginUiInvocationCapability>);
static_assert(!std::is_copy_constructible_v<ava::app::PluginUiInvocationClaim>);
static_assert(std::is_move_constructible_v<ava::app::PluginUiInvocationClaim>);

void write_text(std::filesystem::path const& path, std::string const& text)
{
  ava::tests::write_test_file(path, text);
}

std::string read_text(std::filesystem::path const& path)
{
  std::ifstream file(path, std::ios::binary);
  std::ostringstream buffer;
  buffer << file.rdbuf();
  return buffer.str();
}

std::string shell_single_quote(std::string_view value)
{
  std::string quoted = "'";
  for (char const ch : value)
  {
    if (ch == '\'')
      quoted += "'\\''";
    else
      quoted.push_back(ch);
  }
  quoted += '\'';
  return quoted;
}

std::string ui_manifest_json(std::string_view id, std::string_view capabilities, std::string_view script_name = "plugin.sh")
{
  return std::string("{\n") +
         "  \"schema_version\": 1,\n"
         "  \"id\": \"" +
         ava::core::json::escape(id) +
         "\",\n"
         "  \"name\": \"UI Test Plugin\",\n"
         "  \"version\": \"0.1.0\",\n"
         "  \"api_version\": \"ava.plugin.v1\",\n"
         "  \"entrypoint\": {\"command\": \"/bin/sh\", \"args\": [\"" +
         ava::core::json::escape(script_name) +
         "\"]},\n"
         "  \"capabilities\": " +
         std::string(capabilities) +
         ",\n"
         "  \"contributes\": {\"tools\": [{\"name\": \"tool\", \"description\": \"tool\", \"input_schema\": {\"type\": \"object\"}}], "
         "\"commands\": [{\"name\": \"run\", \"description\": \"run\"}], \"event_hooks\": [{\"event\": \"tool.result\"}]}\n"
         "}";
}

ava::plugin::PluginManifest load_ui_manifest(std::filesystem::path const& plugin_dir, std::string_view id, std::string_view capabilities)
{
  write_text(plugin_dir / "plugin.json", ui_manifest_json(id, capabilities));
  auto manifest = ava::plugin::load_plugin_manifest(plugin_dir / "plugin.json");
  expect(manifest.has_value(), manifest ? "plugin UI test manifest loads" : "plugin UI test manifest loads: " + manifest.error().format());
  return manifest.value_or(ava::plugin::PluginManifest{});
}

std::optional<ava::process::ProcessScopeV1> plugin_ui_test_process_scope()
{
  auto supervisor = std::make_shared<ava::process::Supervisor>();
  auto scope = ava::process::ProcessScopeV1::application(std::move(supervisor));
  expect(scope.has_value(), scope ? "plugin UI test process scope is available" : "plugin UI test process scope is available: " + scope.error().format());
  if (!scope)
    return std::nullopt;
  return std::move(*scope);
}

ava::plugin::PluginRunnerOptions ui_runner_options(std::filesystem::path const& workspace,
                                                   std::chrono::milliseconds request_timeout = std::chrono::milliseconds(500))
{
  ava::plugin::PluginRunnerOptions options;
  options.workspace_dir = workspace;
  options.startup_timeout = std::chrono::milliseconds(500);
  options.request_timeout = request_timeout;
  options.process_scope = plugin_ui_test_process_scope();
  return options;
}

std::string initialized_record()
{
  return "{\"id\":\"ava_1\",\"type\":\"initialized\",\"api_version\":\"ava.plugin.v1\",\"plugin_version\":\"0.1.0\",\"contributions\":{}}";
}

std::string status_record(std::string_view id, std::string_view text)
{
  return "{\"id\":\"" + ava::core::json::escape(id) + "\",\"type\":\"ui.status\",\"text\":\"" + ava::core::json::escape(text) + "\"}";
}

std::string widget_record(std::string_view id, std::string_view title, std::vector<std::string> const& lines)
{
  std::string record =
      "{\"id\":\"" + ava::core::json::escape(id) + "\",\"type\":\"ui.widget\",\"title\":\"" + ava::core::json::escape(title) + "\",\"lines\":[";
  for (std::size_t index = 0; index < lines.size(); ++index)
  {
    if (index != 0)
      record += ',';
    record += "\"" + ava::core::json::escape(lines[index]) + "\"";
  }
  record += "]}";
  return record;
}

std::string select_record(std::string_view id, std::string_view title, std::string_view description, std::size_t choice_count, std::size_t option_id_bytes = 0,
                          std::size_t label_bytes = 1, std::size_t first_description_bytes = 0)
{
  std::string record = "{\"id\":\"" + ava::core::json::escape(id) + "\",\"type\":\"ui.select\",\"title\":\"" + ava::core::json::escape(title) +
                       "\",\"description\":\"" + ava::core::json::escape(description) + "\",\"choices\":[";
  for (std::size_t index = 0; index < choice_count; ++index)
  {
    if (index != 0)
      record += ',';
    std::ostringstream suffix;
    suffix << std::setw(2) << std::setfill('0') << index;
    std::string option_id = "o" + suffix.str();
    if (option_id_bytes > option_id.size())
      option_id.insert(1, option_id_bytes - option_id.size(), 'x');
    record += "{\"id\":\"" + option_id + "\",\"label\":\"" + std::string(label_bytes, 'l') + "\"";
    if (index == 0 && first_description_bytes != 0)
      record += ",\"description\":\"" + std::string(first_description_bytes, 'd') + "\"";
    record += '}';
  }
  record += "]}";
  return record;
}

ava::core::Result<ava::plugin::PluginUiRequest> parse_ui_once(std::string const& record)
{
  ava::plugin::PluginUiProtocolState state;
  return ava::plugin::parse_plugin_ui_request(record, state);
}

std::string nested_arrays(std::size_t depth)
{
  return std::string(depth, '[') + "0" + std::string(depth, ']');
}

void test_plugin_ui_manifest_capabilities_are_independent()
{
  auto const root = create_empty_root("plugin-ui-manifest-capabilities");
  std::array<std::string_view, 4> const capabilities{ava::plugin::kPluginUiStatusCapability, ava::plugin::kPluginUiWidgetCapability,
                                                     ava::plugin::kPluginUiSelectCapability, ava::plugin::kPluginUiConfirmCapability};
  for (std::size_t index = 0; index < capabilities.size(); ++index)
  {
    auto const id = "com.example.cap" + std::to_string(index);
    auto manifest = load_ui_manifest(root / id, id, "[\"commands\",\"" + std::string(capabilities[index]) + "\"]");
    for (std::size_t other = 0; other < capabilities.size(); ++other)
      expect(ava::plugin::plugin_has_capability(manifest, capabilities[other]) == (index == other), "plugin UI manifest capabilities are independent");
  }
  auto old_manifest = load_ui_manifest(root / "com.example.old", "com.example.old", "[\"commands\"]");
  expect(std::ranges::none_of(capabilities, [&](std::string_view capability) { return ava::plugin::plugin_has_capability(old_manifest, capability); }),
         "old plugin manifests remain valid without UI capabilities");
}

void test_plugin_ui_protocol_happy_paths_and_actions()
{
  ava::plugin::PluginUiProtocolState state;
  auto status = ava::plugin::parse_plugin_ui_request(status_record("status_1", "Working — café ✓"), state);
  auto widget = ava::plugin::parse_plugin_ui_request(widget_record("widget_1", "Summary", {"one", "two"}), state);
  auto select = ava::plugin::parse_plugin_ui_request(
      "{\"id\":\"select_1\",\"type\":\"ui.select\",\"title\":\"Choose\",\"description\":\"Pick one\",\"choices\":["
      "{\"id\":\"first\",\"label\":\"First\"},{\"id\":\"second\",\"label\":\"Second\",\"description\":\"details\"}]}",
      state);
  auto confirm =
      ava::plugin::parse_plugin_ui_request("{\"id\":\"confirm_1\",\"type\":\"ui.confirm\",\"title\":\"Continue\",\"description\":\"Apply changes?\"}", state);
  expect(status && std::get<ava::plugin::PluginUiStatusRequest>(*status).text == "Working — café ✓", "ui.status preserves validated UTF-8 in its DTO");
  expect(widget && std::get<ava::plugin::PluginUiWidgetRequest>(*widget).lines.size() == 2, "ui.widget parses into a validated DTO");
  expect(select && std::get<ava::plugin::PluginUiSelectRequest>(*select).choices.size() == 2, "ui.select parses into a validated DTO");
  expect(confirm && std::get<ava::plugin::PluginUiConfirmRequest>(*confirm).description == "Apply changes?", "ui.confirm parses into a validated DTO");

  if (status && select && confirm)
  {
    ava::plugin::PluginUiAction const ack{.action = ava::plugin::PluginUiActionKind::Ack, .option_id = {}};
    ava::plugin::PluginUiAction const selected{.action = ava::plugin::PluginUiActionKind::Select, .option_id = "second"};
    ava::plugin::PluginUiAction const confirmed{.action = ava::plugin::PluginUiActionKind::Confirm, .option_id = {}};
    ava::plugin::PluginUiAction const canceled{.action = ava::plugin::PluginUiActionKind::Cancel, .option_id = {}};
    expect(ava::plugin::validate_plugin_ui_action(*status, ack).has_value(), "status accepts only ack");
    expect(ava::plugin::validate_plugin_ui_action(*select, selected).has_value() && ava::plugin::validate_plugin_ui_action(*select, canceled).has_value(),
           "select accepts an exact declared option id or a host-owned cancel action");
    expect(ava::plugin::validate_plugin_ui_action(*confirm, confirmed).has_value() && ava::plugin::validate_plugin_ui_action(*confirm, canceled).has_value(),
           "confirm accepts host-owned confirm and cancel actions");
    auto serialized = ava::plugin::serialize_plugin_ui_action("select_1", selected);
    expect(serialized && *serialized == "{\"id\":\"select_1\",\"type\":\"ui.action\",\"action\":\"select\",\"option_id\":\"second\"}",
           "UI actions serialize to the exact ava.plugin.v1 reply record");
    auto const invalid_kind = static_cast<ava::plugin::PluginUiActionKind>(255);
    expect(!ava::plugin::serialize_plugin_ui_action("select_1", {.action = invalid_kind, .option_id = {}}),
           "UI action serialization rejects unknown enum values instead of coercing them to cancel");
    expect(!ava::plugin::validate_plugin_ui_action(*status, canceled) &&
               !ava::plugin::validate_plugin_ui_action(*select, {.action = ava::plugin::PluginUiActionKind::Select, .option_id = "missing"}) &&
               !ava::plugin::validate_plugin_ui_action(*confirm, ack),
           "mismatched and out-of-order UI actions fail closed");
  }
}

void test_plugin_ui_protocol_exact_limits()
{
  expect(parse_ui_once(status_record(std::string(96, 'i'), std::string(256, 't'))).has_value(), "UI id and status text exact maxima are accepted");
  expect(!parse_ui_once(status_record(std::string(97, 'i'), "ok")), "UI ids above 96 bytes are rejected");
  expect(!parse_ui_once(status_record("status", std::string(257, 't'))), "status text above 256 bytes is rejected");
  auto exact_widget_lines = std::vector<std::string>(7, std::string(256, 'l'));
  exact_widget_lines.push_back(std::string(255, 'l'));
  expect(parse_ui_once(widget_record("widget", "t", exact_widget_lines)).has_value(), "widget exact eight-line and title-plus-lines 2 KiB maxima are accepted");
  expect(!parse_ui_once(widget_record("widget", "title", std::vector<std::string>(9, "line"))), "a ninth widget line is rejected before materialization");
  exact_widget_lines.back().push_back('x');
  expect(!parse_ui_once(widget_record("widget", "t", exact_widget_lines)), "widget title-plus-lines aggregate text overflow is rejected");
  expect(!parse_ui_once(widget_record("widget", std::string(257, 't'), {"line"})) && !parse_ui_once(widget_record("widget", "title", {std::string(257, 'l')})),
         "widget title and line component limits reject 256 bytes plus one");
  expect(parse_ui_once(select_record("select", "title", "description", 32)).has_value(), "select accepts exactly 32 choices");
  expect(!parse_ui_once(select_record("select", "title", "description", 33)), "select rejects a 33rd choice before vector allocation");

  auto modal_at_limit = select_record("m", "t", "", 32, 96, 159, 30);
  auto modal_over_limit = select_record("m", "t", "", 32, 96, 159, 31);
  expect(parse_ui_once(modal_at_limit).has_value(), "select accepts an exact 8 KiB validated modal payload");
  expect(!parse_ui_once(modal_over_limit), "select rejects an 8 KiB plus one validated modal payload");

  auto record_at_limit = status_record("record", "ok");
  record_at_limit.append(64 * 1024 - record_at_limit.size(), ' ');
  auto record_over_limit = record_at_limit + ' ';
  expect(parse_ui_once(record_at_limit).has_value(), "UI parser accepts an exact 64 KiB protocol record");
  expect(!parse_ui_once(record_over_limit), "UI parser rejects a 64 KiB plus one protocol record");
}

void test_plugin_ui_protocol_rejects_terminal_controls_and_malformed_input()
{
  std::vector<std::string> const unsafe_records{
      "{\"id\":\"x\",\"type\":\"ui.status\",\"text\":\"line\\nnext\"}",
      "{\"id\":\"x\",\"type\":\"ui.status\",\"text\":\"line\\rnext\"}",
      "{\"id\":\"x\",\"type\":\"ui.status\",\"text\":\"\\u001b[31mred\"}",
      "{\"id\":\"x\",\"type\":\"ui.status\",\"text\":\"\\u001b]0;title\\u0007\"}",
      "{\"id\":\"x\",\"type\":\"ui.status\",\"text\":\"\\u001bPpayload\\u001b\\\\\"}",
      "{\"id\":\"x\",\"type\":\"ui.status\",\"text\":\"\\u009b31mC1-CSI\"}",
      "{\"id\":\"x\",\"type\":\"ui.status\",\"text\":\"\\u061carabic-mark\"}",
      "{\"id\":\"x\",\"type\":\"ui.status\",\"text\":\"\\u200edirection-mark\"}",
      "{\"id\":\"x\",\"type\":\"ui.status\",\"text\":\"\\u202eoverride\"}",
      "{\"id\":\"x\",\"type\":\"ui.status\",\"text\":\"\\u2066isolate\"}",
      "{\"id\":\"x\",\"type\":\"ui.status\",\"text\":\"\\u206adeprecated-bidi\"}",
      "{\"id\":\"bad id\",\"type\":\"ui.status\",\"text\":\"ok\"}",
      "{\"id\":\"_bad\",\"type\":\"ui.status\",\"text\":\"ok\"}",
      "{\"id\":\"é\",\"type\":\"ui.status\",\"text\":\"ok\"}",
      "{\"id\":\"x\",\"type\":\"ui.confirm\",\"title\":\"Confirm\",\"description\":\"d\",\"confirm_label\":\"Plugin says yes\"}",
      "{\"id\":\"x\",\"id\":\"y\",\"type\":\"ui.status\",\"text\":\"ok\"}",
      "{\"id\":\"x\",\"type\":\"ui.widget\",\"title\":\"t\",\"lines\":[\"ok\",7]}",
      "{\"id\":\"x\",\"type\":\"ui.select\",\"title\":\"t\",\"description\":\"d\",\"choices\":[{\"id\":\"same\",\"label\":\"a\"},{\"id\":\"same\",\"label\":"
      "\"b\"}]}",
      "{\"id\":\"x\",\"type\":\"ui.unknown\",\"text\":\"ok\"}",
      "{\"id\":\"x\",\"type\":\"ui.status\",\"text\":\"\\ud800\"}",
      "{\"id\":\"x\",\"type\":\"ui.status\",\"text\":\"\\udc00\"}",
  };
  for (auto const& record : unsafe_records)
    expect(!parse_ui_once(record), "unsafe or malformed plugin UI record is rejected");

  std::string invalid_utf8 = "{\"id\":\"x\",\"type\":\"ui.status\",\"text\":\"";
  invalid_utf8.push_back(static_cast<char>(0xC3));
  invalid_utf8.push_back('(');
  invalid_utf8 += "\"}";
  expect(!parse_ui_once(invalid_utf8), "invalid UTF-8 in plugin UI text is rejected");

  auto const depth_128 = "{\"x\":" + nested_arrays(127) + "}";
  auto const depth_129 = "{\"x\":" + nested_arrays(128) + "}";
  expect(ava::core::json::is_valid_object_with_max_depth(depth_128, 128) && !ava::core::json::is_valid_object_with_max_depth(depth_129, 128),
         "plugin-specific JSON validation accepts depth 128 and rejects depth 129 exactly");
  auto deep = "{\"id\":\"x\",\"type\":\"ui.status\",\"text\":\"ok\",\"future\":" + nested_arrays(129) + "}";
  expect(!parse_ui_once(deep), "plugin UI records deeper than 128 containers are rejected before recursive parsing");
}

void test_plugin_ui_protocol_state_limits_and_duplicates()
{
  ava::plugin::PluginUiProtocolState duplicate_state;
  expect(ava::plugin::parse_plugin_ui_request(widget_record("duplicate", "one", {"line"}), duplicate_state).has_value() &&
             !ava::plugin::parse_plugin_ui_request(widget_record("duplicate", "two", {"line"}), duplicate_state),
         "duplicate UI request ids fail closed within an invocation");

  expect(ava::plugin::kPluginUiRecordMaxCount == 64, "UI record flood defense remains exactly 64 records");

  // A status replaces the previous one and keeps a slow plugin alive (kPluginUiCommandInactivityTimeout),
  // so a plugin may send any number of them, with the same id, without using up its record budget.
  ava::plugin::PluginUiProtocolState status_state;
  bool all_statuses_accepted = true;
  for (std::size_t index = 0; index < ava::plugin::kPluginUiRecordMaxCount + 36; ++index)
    all_statuses_accepted = all_statuses_accepted && ava::plugin::parse_plugin_ui_request(status_record("status", "step"), status_state).has_value();
  expect(all_statuses_accepted, "status records are unlimited and may reuse their id");
  expect(ava::plugin::parse_plugin_ui_request(widget_record("after-status-1", "one", {"line"}), status_state).has_value() &&
             ava::plugin::parse_plugin_ui_request(widget_record("after-status-2", "two", {"line"}), status_state).has_value() &&
             !ava::plugin::parse_plugin_ui_request(widget_record("after-status-3", "three", {"line"}), status_state),
         "status records do not count toward the limits of the other record types");

  ava::plugin::PluginUiProtocolState widget_state;
  expect(ava::plugin::parse_plugin_ui_request(widget_record("w1", "one", {"line"}), widget_state).has_value() &&
             ava::plugin::parse_plugin_ui_request(widget_record("w2", "two", {"line"}), widget_state).has_value() &&
             !ava::plugin::parse_plugin_ui_request(widget_record("w3", "three", {"line"}), widget_state),
         "widget cap accepts two and rejects a third widget");

  ava::plugin::PluginUiProtocolState modal_state;
  bool first_eight = true;
  for (std::size_t index = 0; index < 8; ++index)
  {
    auto record = "{\"id\":\"m" + std::to_string(index) + "\",\"type\":\"ui.confirm\",\"title\":\"Confirm\",\"description\":\"description\"}";
    first_eight = first_eight && ava::plugin::parse_plugin_ui_request(record, modal_state).has_value();
  }
  expect(first_eight && !ava::plugin::parse_plugin_ui_request("{\"id\":\"m8\",\"type\":\"ui.confirm\",\"title\":\"Confirm\",\"description\":\"description\"}",
                                                              modal_state),
         "sequential modal cap accepts eight and rejects the ninth modal");
}

ava::plugin::PluginUiHandler happy_runner_handler(std::vector<std::string>& seen_types)
{
  return ava::plugin::PluginUiHandler{
      .callback = [&seen_types](ava::plugin::PluginUiRequest const& request,
                                ava::plugin::CancelCallback cancel_requested) -> ava::core::Result<ava::plugin::PluginUiAction> {
        if (cancel_requested && cancel_requested())
          return std::unexpected(ava::core::Error(ava::core::ErrorCategory::Tool, "canceled"));
        seen_types.emplace_back(ava::plugin::plugin_ui_request_type(request));
        if (std::holds_alternative<ava::plugin::PluginUiSelectRequest>(request))
          return ava::plugin::PluginUiAction{.action = ava::plugin::PluginUiActionKind::Select, .option_id = "second"};
        if (std::holds_alternative<ava::plugin::PluginUiConfirmRequest>(request))
          return ava::plugin::PluginUiAction{.action = ava::plugin::PluginUiActionKind::Confirm, .option_id = {}};
        return ava::plugin::PluginUiAction{.action = ava::plugin::PluginUiActionKind::Ack, .option_id = {}};
      }};
}

void test_plugin_runner_command_ui_happy_path()
{
  auto const root = create_empty_root("plugin-ui-runner-happy");
  auto const workspace = root / "workspace";
  auto const plugin_dir = root / "plugins" / "com.example.uihappy";
  std::filesystem::create_directories(workspace);
  auto manifest = load_ui_manifest(plugin_dir, "com.example.uihappy", "[\"commands\",\"ui.status\",\"ui.widget\",\"ui.select\",\"ui.confirm\"]");
  write_text(plugin_dir / "plugin.sh",
             "IFS= read -r initialize\n"
             "printf '%s\\n' '" +
                 initialized_record() +
                 "'\n"
                 "IFS= read -r command\n"
                 "printf '%s\\n' '{\"id\":\"status\",\"type\":\"ui.status\",\"text\":\"working\"}'\n"
                 "IFS= read -r action; printf '%s\\n' \"$action\" >> actions.txt\n"
                 "printf '%s\\n' '{\"id\":\"widget\",\"type\":\"ui.widget\",\"title\":\"summary\",\"lines\":[\"one\",\"two\"]}'\n"
                 "IFS= read -r action; printf '%s\\n' \"$action\" >> actions.txt\n"
                 "printf '%s\\n' "
                 "'{\"id\":\"select\",\"type\":\"ui.select\",\"title\":\"choose\",\"description\":\"one\",\"choices\":[{\"id\":\"first\",\"label\":\"First\"},{"
                 "\"id\":\"second\",\"label\":\"Second\"}]}'\n"
                 "IFS= read -r action; printf '%s\\n' \"$action\" >> actions.txt\n"
                 "printf '%s\\n' '{\"id\":\"confirm\",\"type\":\"ui.confirm\",\"title\":\"continue\",\"description\":\"apply\"}'\n"
                 "IFS= read -r action; printf '%s\\n' \"$action\" >> actions.txt\n"
                 "printf '%s\\n' '{\"id\":\"ava_command_ui_call\",\"type\":\"command.result\",\"ok\":true,\"content\":\"done\",\"metadata\":{}}'\n"
                 "while IFS= read -r line; do :; done\n");

  auto process = ava::plugin::PluginProcess::start(std::move(manifest), ui_runner_options(workspace));
  expect(process.has_value(), process ? "UI runner fixture initializes" : "UI runner fixture initializes: " + process.error().format());
  if (!ava::tests::require(process.has_value(), "UI runner fixture is available"))
    return;
  std::vector<std::string> seen_types;
  auto result = (*process)->call_command("run", "{}", "ui_call", nullptr, nullptr, happy_runner_handler(seen_types));
  auto shutdown = (*process)->shutdown();
  auto const actions = read_text(plugin_dir / "actions.txt");
  expect(result && result->ok && result->content == "done" && shutdown.has_value(), "direct command completes after synchronous plugin UI exchanges");
  expect(seen_types == std::vector<std::string>({"ui.status", "ui.widget", "ui.select", "ui.confirm"}),
         "runner dispatches each validated plugin UI DTO in protocol order");
  expect(actions.find("\"action\":\"ack\"") != std::string::npos && actions.find("\"action\":\"select\"") != std::string::npos &&
             actions.find("\"option_id\":\"second\"") != std::string::npos && actions.find("\"action\":\"confirm\"") != std::string::npos,
         "runner returns exact validated host actions through strict framing");
}

ava::core::Result<ava::plugin::PluginCommandCallResult> run_single_ui_fixture(std::filesystem::path const& root, std::string_view id,
                                                                              std::string_view capabilities, ava::plugin::PluginUiHandler handler = {},
                                                                              ava::plugin::CancelCallback cancel_requested = {})
{
  auto const workspace = root / "workspace";
  auto const plugin_dir = root / "plugins" / std::string(id);
  std::filesystem::create_directories(workspace);
  auto manifest = load_ui_manifest(plugin_dir, id, capabilities);
  write_text(plugin_dir / "plugin.sh",
             "IFS= read -r initialize\n"
             "printf '%s\\n' '" +
                 initialized_record() +
                 "'\n"
                 "IFS= read -r command\n"
                 "printf '%s\\n' '{\"id\":\"request\",\"type\":\"ui.status\",\"text\":\"RAW_UI_CANARY_6f21\"}'\n"
                 "IFS= read -r action\n"
                 "printf '%s\\n' '{\"id\":\"ava_command_call\",\"type\":\"command.result\",\"ok\":true,\"content\":\"done\"}'\n");
  auto process = ava::plugin::PluginProcess::start(std::move(manifest), ui_runner_options(workspace));
  if (!process)
    return std::unexpected(std::move(process.error()));
  return (*process)->call_command("run", "{}", "call", std::move(cancel_requested), nullptr, std::move(handler));
}

void test_plugin_runner_rejects_unauthorized_or_invalid_ui_safely()
{
  bool called = false;
  auto make_handler = [&](ava::plugin::PluginUiAction action = {.action = ava::plugin::PluginUiActionKind::Ack, .option_id = {}}) {
    return ava::plugin::PluginUiHandler{
        .callback = [&, action](ava::plugin::PluginUiRequest const&, ava::plugin::CancelCallback) -> ava::core::Result<ava::plugin::PluginUiAction> {
          called = true;
          return action;
        }};
  };

  auto missing_cap = run_single_ui_fixture(create_empty_root("plugin-ui-missing-cap"), "com.example.missingcap", "[\"commands\"]", make_handler());
  expect(!missing_cap && !called && missing_cap.error().format().find("RAW_UI_CANARY_6f21") == std::string::npos,
         "runner requires the exact manifest capability before invoking a UI handler and redacts raw UI bytes");

  called = false;
  auto wrong_cap = run_single_ui_fixture(create_empty_root("plugin-ui-wrong-cap"), "com.example.wrongcap", "[\"commands\",\"ui.widget\"]", make_handler());
  expect(!wrong_cap && !called, "each plugin UI record requires its exact independent manifest capability");

  called = false;
  auto no_handler = run_single_ui_fixture(create_empty_root("plugin-ui-no-handler"), "com.example.nohandler", "[\"commands\",\"ui.status\"]");
  expect(!no_handler && !called && no_handler.error().format().find("RAW_UI_CANARY_6f21") == std::string::npos,
         "ordinary direct commands cannot present plugin UI without an authority handler");

  called = false;
  auto bad_action = run_single_ui_fixture(create_empty_root("plugin-ui-bad-action"), "com.example.badaction", "[\"commands\",\"ui.status\"]",
                                          make_handler({.action = ava::plugin::PluginUiActionKind::Cancel, .option_id = {}}));
  expect(!bad_action && called && bad_action.error().message().find("invalid action") != std::string::npos,
         "runner rejects handler replies that do not exactly match the request kind");
}

void test_non_command_runner_paths_cannot_present_ui()
{
  auto run_path = [&](std::string_view suffix, auto&& invoke) {
    auto const root = create_empty_root("plugin-ui-non-command-" + std::string(suffix));
    auto const workspace = root / "workspace";
    auto const plugin_dir = root / "plugins" / ("com.example." + std::string(suffix));
    std::filesystem::create_directories(workspace);
    auto manifest = load_ui_manifest(plugin_dir, "com.example." + std::string(suffix), "[\"tools\",\"event_hooks\",\"dynamic.prompts\",\"ui.status\"]");
    write_text(plugin_dir / "plugin.sh",
               "IFS= read -r initialize\n"
               "printf '%s\\n' '" +
                   initialized_record() +
                   "'\n"
                   "IFS= read -r request\n"
                   "printf '%s\\n' '{\"id\":\"blocked\",\"type\":\"ui.status\",\"text\":\"NON_COMMAND_RAW_CANARY_81ac\"}'\n"
                   "while IFS= read -r line; do :; done\n");
    auto process = ava::plugin::PluginProcess::start(std::move(manifest), ui_runner_options(workspace));
    expect(process.has_value(), "non-command UI rejection fixture starts");
    if (!ava::tests::require(process.has_value(), "non-command UI rejection fixture is available"))
      return;
    auto error = invoke(**process);
    expect(!error.empty() && error.find("NON_COMMAND_RAW_CANARY_81ac") == std::string::npos,
           "non-command plugin runner path rejects UI records without exposing raw plugin bytes");
  };

  run_path("toolpath", [](ava::plugin::PluginProcess& process) {
    auto result = process.call_tool("tool", "{}", "call");
    return result ? std::string{} : result.error().format();
  });
  run_path("eventpath", [](ava::plugin::PluginProcess& process) {
    auto result = process.observe_event("tool.result", "{}", "call");
    return result ? std::string{} : result.error().format();
  });
  run_path("resourcepath", [](ava::plugin::PluginProcess& process) {
    auto result = process.list_resources(ava::plugin::PluginDynamicResourceKind::Prompt);
    return result ? std::string{} : result.error().format();
  });
}

void test_plugin_runner_ui_handler_failure_cancel_and_child_exit_cleanup()
{
  auto const root = create_empty_root("plugin-ui-cleanup");
  auto const workspace = root / "workspace";
  auto const plugin_dir = root / "plugins" / "com.example.cleanup";
  auto const pgid_file = plugin_dir / "pgid.txt";
  std::filesystem::create_directories(workspace);
  auto manifest = load_ui_manifest(plugin_dir, "com.example.cleanup", "[\"commands\",\"ui.status\"]");
  write_text(plugin_dir / "plugin.sh", "printf '%s\\n' $$ > " + shell_single_quote(pgid_file.generic_string()) + "\nIFS= read -r initialize\nprintf '%s\\n' '" +
                                           initialized_record() +
                                           "'\nIFS= read -r command\nsleep 30 &\nprintf '%s\\n' "
                                           "'{\"id\":\"cleanup\",\"type\":\"ui.status\",\"text\":\"cleanup\"}'\nIFS= read -r action\n");
  auto process = ava::plugin::PluginProcess::start(std::move(manifest), ui_runner_options(workspace));
  expect(process.has_value(), "UI cleanup fixture starts");
  if (!ava::tests::require(process.has_value(), "UI cleanup fixture is available"))
    return;
  auto result =
      (*process)->call_command("run", "{}", "cleanup", nullptr, nullptr,
                               ava::plugin::PluginUiHandler{.callback = [](ava::plugin::PluginUiRequest const&,
                                                                           ava::plugin::CancelCallback) -> ava::core::Result<ava::plugin::PluginUiAction> {
                                 return std::unexpected(ava::core::Error(ava::core::ErrorCategory::Tool, "RAW_HANDLER_ERROR_CANARY_1a9d"));
                               }});
  std::ifstream pgid_input(pgid_file);
  pid_t pgid = 0;
  pgid_input >> pgid;
  bool const group_gone = pgid > 0 && ava::test::wait_for_process_group_exit(pgid, ava::tests::now_plus_seconds(10));
  ava::tests::expect_all("UI handler failures are generic and terminate the owned live plugin process group",
                         {{"failed", !result},
                          {"handler text redacted", !result && result.error().format().find("RAW_HANDLER_ERROR_CANARY_1a9d") == std::string::npos},
                          {"group marker", pgid > 0},
                          {"no live group members", group_gone}});

  expect(ava::plugin::PluginRunnerOptions{}.request_timeout == std::chrono::seconds(5), "ordinary plugin command timeout remains five seconds");

  bool canceled = false;
  auto canceled_result = run_single_ui_fixture(
      create_empty_root("plugin-ui-canceled"), "com.example.canceled", "[\"commands\",\"ui.status\"]",
      ava::plugin::PluginUiHandler{
          .callback = [&canceled](ava::plugin::PluginUiRequest const&, ava::plugin::CancelCallback) -> ava::core::Result<ava::plugin::PluginUiAction> {
            canceled = true;
            return ava::plugin::PluginUiAction{.action = ava::plugin::PluginUiActionKind::Ack, .option_id = {}};
          }},
      [&canceled] { return canceled; });
  expect(!canceled_result && canceled_result.error().message().find("canceled") != std::string::npos,
         "command cancellation after presentation terminates the plugin before a UI action is written");

  auto const exit_root = create_empty_root("plugin-ui-child-exit");
  auto const exit_workspace = exit_root / "workspace";
  auto const exit_plugin_dir = exit_root / "plugins" / "com.example.childexit";
  std::filesystem::create_directories(exit_workspace);
  auto exit_manifest = load_ui_manifest(exit_plugin_dir, "com.example.childexit", "[\"commands\",\"ui.status\"]");
  write_text(exit_plugin_dir / "plugin.sh",
             "IFS= read -r initialize\nprintf '%s\\n' '" + initialized_record() +
                 "'\nIFS= read -r command\nprintf '%s\\n' '{\"id\":\"exit\",\"type\":\"ui.status\",\"text\":\"leaving\"}'\nexit 0\n");
  auto exit_process = ava::plugin::PluginProcess::start(std::move(exit_manifest), ui_runner_options(exit_workspace));
  expect(exit_process.has_value(), "child-exit UI fixture starts");
  if (exit_process)
  {
    bool observed_exit = false;
    auto exit_result =
        (*exit_process)
            ->call_command("run", "{}", "exit", nullptr, nullptr,
                           ava::plugin::PluginUiHandler{
                               .callback = [&observed_exit](ava::plugin::PluginUiRequest const&,
                                                            ava::plugin::CancelCallback cancel_requested) -> ava::core::Result<ava::plugin::PluginUiAction> {
                                 while (!cancel_requested())
                                   std::this_thread::sleep_for(std::chrono::milliseconds(1));
                                 observed_exit = true;
                                 return std::unexpected(ava::core::Error(ava::core::ErrorCategory::Tool, "child exited"));
                               }});
    expect(!exit_result && observed_exit, "plugin child exit invalidates the synchronous presenter cancellation callback and unblocks the host");
  }
}

bool has_timeout_ms(ava::core::Error const& error, std::string_view milliseconds)
{
  return std::ranges::any_of(error.context(), [milliseconds](auto const& item) { return item.key == "timeout_ms" && item.value == milliseconds; });
}

// With UI authority the short request timeout is replaced by the inactivity limit, so a plugin that takes longer than
// the request timeout still finishes; without UI authority the same plugin times out.
void test_plugin_runner_ui_authority_alone_can_raise_command_timeout()
{
  auto run_case = [](std::string_view suffix, bool with_authority) {
    auto const root = create_empty_root("plugin-ui-raised-timeout-" + std::string(suffix));
    auto const workspace = root / "workspace";
    auto const plugin_dir = root / "plugins" / ("com.example.raised" + std::string(suffix));
    std::filesystem::create_directories(workspace);
    auto manifest = load_ui_manifest(plugin_dir, "com.example.raised" + std::string(suffix), "[\"commands\",\"ui.status\"]");
    write_text(plugin_dir / "plugin.sh",
               "IFS= read -r initialize\nprintf '%s\\n' '" + initialized_record() +
                   "'\nIFS= read -r command\n/bin/sleep 0.15\nprintf '%s\\n' '{\"id\":\"raised\",\"type\":\"ui.status\",\"text\":\"ready\"}'\n"
                   "IFS= read -r action\nprintf '%s\\n' '{\"id\":\"ava_command_raised\",\"type\":\"command.result\",\"ok\":true,\"content\":\"done\"}'\n");
    auto process = ava::plugin::PluginProcess::start(std::move(manifest), ui_runner_options(workspace, std::chrono::milliseconds(60)));
    if (!process)
      return ava::core::Result<ava::plugin::PluginCommandCallResult>(std::unexpected(std::move(process.error())));
    ava::plugin::PluginUiHandler handler;
    if (with_authority)
    {
      handler = ava::plugin::PluginUiHandler{
          .callback = [&process](ava::plugin::PluginUiRequest const&, ava::plugin::CancelCallback const&) -> ava::core::Result<ava::plugin::PluginUiAction> {
            auto const monitor = ava::plugin::PluginProcessTestAccess::monitor_snapshot(**process);
            expect(monitor.records.size() == 1 && monitor.records.front().execution_deadline &&
                       *monitor.records.front().execution_deadline != ava::process::ProcessDeadline::max(),
                   "the bounded plugin has a finite Supervisor execution deadline during the UI exchange");
            return ava::plugin::PluginUiAction{.action = ava::plugin::PluginUiActionKind::Ack, .option_id = {}};
          }};
    }
    return (*process)->call_command("run", "{}", "raised", nullptr, nullptr, std::move(handler));
  };

  auto capable = run_case("capable", true);
  auto ordinary = run_case("ordinary", false);
  bool const correct = capable && capable->ok && !ordinary && ordinary.error().code() == ava::core::ErrorCode::TimedOut &&
                       ordinary.error().message().find("timed out") != std::string::npos && has_timeout_ms(ordinary.error(), "60");
  expect(correct, "only an explicit UI authority replaces the request timeout by the inactivity limit; ordinary command timeout remains unchanged" +
                      std::string(correct ? ""
                                          : " (capable=" + (capable ? std::string("ok") : capable.error().format()) +
                                                ", ordinary=" + (ordinary ? std::string("ok") : ordinary.error().format()) + ")"));
}

 // Keep part of each timeout on the real clock so the child and the runner exercise a genuine silent wait.
constexpr std::chrono::milliseconds kRealInactivityWait{350};
static_assert(ava::plugin::kPluginUiCommandInactivityTimeout == std::chrono::seconds(10));

 // Like the application, give the UI command no Supervisor lifetime limit. Its script continues with body
 // after receiving the command; only the runner's inactivity limit and cancellation bound the call.
ava::core::Result<std::unique_ptr<ava::plugin::PluginProcess>> start_ui_command_script(std::string_view suffix, std::string const& body)
{
  auto const root = create_empty_root("plugin-ui-inactivity-" + std::string(suffix));
  auto const workspace = root / "workspace";
  std::string const id = "com.example.inactivity" + std::string(suffix);
  auto const plugin_dir = root / "plugins" / id;
  std::filesystem::create_directories(workspace);
  auto manifest = load_ui_manifest(plugin_dir, id, "[\"commands\",\"ui.status\"]");
  write_text(plugin_dir / "plugin.sh", "IFS= read -r initialize\nprintf '%s\\n' '" + initialized_record() + "'\nIFS= read -r command || exit 1\n" + body);
  auto options = ui_runner_options(workspace);
  options.bounded_lifetime = false;
  return ava::plugin::PluginProcess::start(std::move(manifest), std::move(options));
}

void expect_ui_inactivity_timeout(ava::core::Result<ava::plugin::PluginCommandCallResult> const& result, std::chrono::steady_clock::duration elapsed)
{
  using namespace std::chrono_literals;
  ava::tests::expect_all("a UI command whose plugin sends nothing for 10 seconds fails with a timeout",
                         {{"failed", !result},
                          {"timed out", !result && result.error().code() == ava::core::ErrorCode::TimedOut},
                          {"fixed message", !result && result.error().message() == "plugin stopped responding: it sent nothing for 10 seconds"},
                          {"full timeout", !result && has_timeout_ms(result.error(), "10000")},
                          {"not before the limit", elapsed >= kRealInactivityWait},
                          {"soon after the limit", elapsed < kRealInactivityWait + 5s}});
}

void test_plugin_runner_ui_inactivity_timeout_stops_a_silent_plugin()
{
  using namespace std::chrono_literals;
  auto process = start_ui_command_script("silent", "printf '%s\\n' \"$command\" > command.txt\nwhile IFS= read -r line; do :; done\n");
  if (!ava::tests::require(process.has_value(), process ? "silent plugin starts" : process.error().format()))
    return;
  auto& plugin = **process;
  bool handler_called = false;
  ava::plugin::PluginUiHandler handler{
      .callback = [&handler_called](ava::plugin::PluginUiRequest const&, ava::plugin::CancelCallback) -> ava::core::Result<ava::plugin::PluginUiAction> {
        handler_called = true;
        return ava::plugin::PluginUiAction{.action = ava::plugin::PluginUiActionKind::Ack, .option_id = {}};
      }};
  ava::plugin::PluginProcessTestAccess::advance_command_time(plugin, 10s - kRealInactivityWait);
  auto const started = std::chrono::steady_clock::now();
  auto const result = plugin.call_command("run", "{}", "inactivity", nullptr, nullptr, std::move(handler));
  expect_ui_inactivity_timeout(result, std::chrono::steady_clock::now() - started);
  expect(read_text(plugin.manifest().directory / "command.txt").find(R"("id":"ava_command_inactivity")") != std::string::npos,
         "the silent plugin received the command");
  expect(!handler_called, "the silent plugin sent no UI request");
  expect(plugin.shutdown().has_value(), "the silent plugin settled");
}

void test_plugin_runner_ui_answer_restarts_the_inactivity_period()
{
  using namespace std::chrono_literals;
  using Clock = std::chrono::steady_clock;
  using ava::plugin::PluginProcessTestAccess;
  struct Exchange
  {
    std::chrono::milliseconds user_time;
    std::chrono::milliseconds after_answer;
    bool sends_result;

    AVA_DEBUG_PRINT_MEMBERS_OPT_OUT
  };
  auto run_case = [](std::string_view suffix, Exchange exchange) {
    std::string body =
        "printf '%s\\n' '" + status_record("status", "waiting for the user") + "'\nIFS= read -r action || exit 1\nprintf '%s\\n' \"$action\" > action.txt\n";
    if (exchange.sends_result)
      body += "printf '%s\\n' '{\"id\":\"ava_command_inactivity\",\"type\":\"command.result\",\"ok\":true,\"content\":\"done\"}'\n";
    body += "while IFS= read -r line; do :; done\n";
    auto process = start_ui_command_script(suffix, body);
    if (!ava::tests::require(process.has_value(), process ? "answer fixture starts" : process.error().format()))
      return;
    auto& plugin = **process;
    std::size_t answers = 0;
    Clock::time_point answered_at;
    ava::plugin::PluginUiHandler handler{
        .callback = [&](ava::plugin::PluginUiRequest const&,
                        ava::plugin::CancelCallback const& cancel_requested) -> ava::core::Result<ava::plugin::PluginUiAction> {
          // The command clock cannot advance the Supervisor. Inspect its live record while the child waits.
          auto const monitor = PluginProcessTestAccess::monitor_snapshot(plugin);
          expect(monitor.records.size() == 1 && !monitor.records.front().execution_deadline, "the UI command has no Supervisor execution deadline");
          PluginProcessTestAccess::advance_command_time(plugin, exchange.user_time);
          if (!cancel_requested || cancel_requested())
            return std::unexpected(ava::core::Error(ava::core::ErrorCategory::Tool, "canceled"));
          ++answers;
          answered_at = Clock::now();
          return ava::plugin::PluginUiAction{.action = ava::plugin::PluginUiActionKind::Ack, .option_id = {}};
        }};
     // The first cancellation check after the handler returns is in the new inactivity period. Charge
     // the second interval only then, never as part of the user wait or on a subsequent poll.
    bool advanced = false;
    auto cancel_requested = [&] {
      if (answers != 0 && !advanced)
      {
        PluginProcessTestAccess::advance_command_time(plugin, exchange.after_answer);
        advanced = true;
      }
      return false;
    };
    auto const result = plugin.call_command("run", "{}", "inactivity", cancel_requested, nullptr, std::move(handler));
    auto const elapsed = Clock::now() - answered_at;
    ava::tests::expect_all(
        "the plugin receives the answer after waiting for the user",
        {{"one answer", answers == 1},
         {"advanced after answering", advanced},
         {"received ack", read_text(plugin.manifest().directory / "action.txt") == "{\"id\":\"status\",\"type\":\"ui.action\",\"action\":\"ack\"}\n"},
         {"settled", plugin.shutdown().has_value()}});
    if (exchange.sends_result)
      expect(result && result->ok && result->content == "done", "the command succeeds after two six-second intervals separated by an answer");
    else
      expect_ui_inactivity_timeout(result, elapsed);
  };

   // The first exchange outlasts the limit in total. The second outlasts it in the handler alone, then
   // exercises the full fresh period right up to expiry while the plugin waits silently for shutdown.
  run_case("answer", {.user_time = 6s, .after_answer = 6s, .sends_result = true});
  run_case("silentafteranswer", {.user_time = 11s, .after_answer = 10s - kRealInactivityWait, .sends_result = false});
}

struct CapabilityFixture
{
  std::shared_ptr<int> runtime = std::make_shared<int>(1);
  std::vector<ava::app::PluginUiPresentationRequest> presented;
  std::vector<ava::app::PluginUiInvocationBinding> closed;

  ava::app::PluginUiPresenter presenter()
  {
    return [this](ava::app::PluginUiPresentationRequest const& request, ava::plugin::CancelCallback) -> ava::core::Result<ava::plugin::PluginUiAction> {
      presented.push_back(request);
      return ava::plugin::PluginUiAction{.action = ava::plugin::PluginUiActionKind::Ack, .option_id = {}};
    };
  }

  ava::app::PluginUiPresenterClose closer()
  {
    return [this](ava::app::PluginUiInvocationBinding const& binding) { closed.push_back(binding); };
  }
};

ava::core::Result<std::shared_ptr<ava::app::PluginUiInvocationCapability>> make_capability(CapabilityFixture& fixture,
                                                                                           std::string command = "/plugin run com.example.ui run {}",
                                                                                           std::string invocation_id = "invocation_1")
{
  return ava::app::make_tui_plugin_ui_invocation_capability(std::move(command), std::move(invocation_id), fixture.runtime, fixture.presenter(),
                                                            fixture.closer());
}

void test_plugin_ui_capability_claim_binding_and_lifecycle()
{
  CapabilityFixture fixture;
  auto capability = make_capability(fixture);
  expect(capability.has_value(), "TUI factory mints a capability from an exact canonical direct plugin command");
  if (!ava::tests::require(capability.has_value(), "UI capability fixture is available"))
    return;
  {
    auto claim = ava::app::claim_plugin_ui_invocation_capability(*capability, "/plugin run com.example.ui run {}", "com.example.ui", "run");
    expect(claim.has_value(), "exact plugin id, command, canonical command and runtime claim succeeds once");
    if (claim)
    {
      ava::plugin::PluginUiStatusRequest status{.id = "status", .text = "working"};
      auto handler = claim->handler();
      auto action = handler.callback(ava::plugin::PluginUiRequest(status), [] { return false; });
      expect(action && action->action == ava::plugin::PluginUiActionKind::Ack && fixture.presented.size() == 1 &&
                 fixture.presented.front().binding.plugin_id == "com.example.ui" && fixture.presented.front().binding.command_name == "run" &&
                 fixture.presented.front().binding.invocation_id == "invocation_1" &&
                 std::get<ava::plugin::PluginUiStatusRequest>(fixture.presented.front().request).text == "working",
             "presenter receives exact canonical binding metadata and only a validated DTO");
      auto second = ava::app::claim_plugin_ui_invocation_capability(*capability, "/plugin run com.example.ui run {}", "com.example.ui", "run");
      expect(!second, "capability enforces a strict one-claim rule");
    }
  }
  expect(fixture.closed.size() == 1 && fixture.closed.front().invocation_id == "invocation_1", "claimed capability closes exactly once on completion");

  CapabilityFixture guarded_fixture;
  auto guarded_capability = make_capability(guarded_fixture, "/plugin run com.example.ui run {\"value\":1}", "guarded");
  if (guarded_capability)
  {
    {
      ava::app::PluginUiInvocationGuard const guard(*guarded_capability);
    }
    auto claim = ava::app::claim_plugin_ui_invocation_capability(*guarded_capability, "/plugin run com.example.ui run {\"value\":1}", "com.example.ui", "run");
    expect(!claim && guarded_fixture.closed.size() == 1, "unclaimed command authority guard closes pre-claim failure paths and prevents reuse");
  }
  else
  {
    expect(false, "TUI factory accepts canonical direct plugin commands with bounded JSON object arguments");
  }

  CapabilityFixture invalid_request_fixture;
  auto invalid_request_capability = make_capability(invalid_request_fixture, "/plugin run com.example.ui run", "invalid_request");
  auto invalid_request_claim =
      invalid_request_capability
          ? ava::app::claim_plugin_ui_invocation_capability(*invalid_request_capability, "/plugin run com.example.ui run", "com.example.ui", "run")
          : ava::core::Result<ava::app::PluginUiInvocationClaim>(std::unexpected(ava::core::Error(ava::core::ErrorCategory::Unknown, "fixture failed")));
  if (invalid_request_claim)
  {
    std::string overlong_utf8{static_cast<char>(0xC1), static_cast<char>(0x81)};
    auto handler = invalid_request_claim->handler();
    auto action = handler.callback(ava::plugin::PluginUiRequest(ava::plugin::PluginUiStatusRequest{.id = "status", .text = std::move(overlong_utf8)}),
                                   [] { return false; });
    expect(!action && invalid_request_fixture.presented.empty() && invalid_request_fixture.closed.size() == 1,
           "authority revalidates constructed DTOs so presenters cannot receive invalid UTF-8 or terminal text");
  }
  else
  {
    expect(false, "invalid constructed DTO authority fixture is claimed");
  }

  auto expect_mismatch = [](std::string_view label, std::string_view canonical, std::string_view plugin_id, std::string_view command_name) {
    CapabilityFixture mismatch_fixture;
    auto mismatch_capability = make_capability(mismatch_fixture);
    auto claim =
        mismatch_capability
            ? ava::app::claim_plugin_ui_invocation_capability(*mismatch_capability, canonical, plugin_id, command_name)
            : ava::core::Result<ava::app::PluginUiInvocationClaim>(std::unexpected(ava::core::Error(ava::core::ErrorCategory::Unknown, "fixture failed")));
    expect(!claim && claim.error().message() == "plugin UI capability is unavailable" && mismatch_fixture.closed.size() == 1,
           std::string(label) + " binding mismatch fails generically and consumes capability");
  };
  expect_mismatch("canonical command", "/plugin run com.example.ui run", "com.example.ui", "run");
  expect_mismatch("plugin id", "/plugin run com.example.ui run {}", "com.example.other", "run");
  expect_mismatch("command name", "/plugin run com.example.ui run {}", "com.example.ui", "other");
}

void test_plugin_ui_capability_factory_validation_and_runtime_loss()
{
  CapabilityFixture fixture;
  std::vector<std::string> const invalid_commands{" /plugin run com.example.ui run {}", "/plugin  run com.example.ui run {}",
                                                  "/plugin run com.example.ui  run {}", "/plugin run com.example.ui run []",
                                                  "/plugin run Com.Example.ui run {}",  "/plugins run com.example.ui run {}"};
  for (auto const& command : invalid_commands)
  {
    auto capability = make_capability(fixture, command);
    expect(!capability, "TUI factory rejects noncanonical or non-direct plugin commands");
  }
  CapabilityFixture dead_fixture;
  auto dead_capability = make_capability(dead_fixture, "/plugin run com.example.ui run {}", "dead");
  dead_fixture.runtime.reset();
  auto dead_claim =
      dead_capability
          ? ava::app::claim_plugin_ui_invocation_capability(*dead_capability, "/plugin run com.example.ui run {}", "com.example.ui", "run")
          : ava::core::Result<ava::app::PluginUiInvocationClaim>(std::unexpected(ava::core::Error(ava::core::ErrorCategory::Unknown, "fixture failed")));
  expect(!dead_claim && dead_fixture.closed.size() == 1, "runtime-dead capability claim fails generically and closes once");

  CapabilityFixture loss_fixture;
  auto loss_capability = make_capability(loss_fixture, "/plugin run com.example.ui run {}", "loss");
  auto loss_claim =
      loss_capability
          ? ava::app::claim_plugin_ui_invocation_capability(*loss_capability, "/plugin run com.example.ui run {}", "com.example.ui", "run")
          : ava::core::Result<ava::app::PluginUiInvocationClaim>(std::unexpected(ava::core::Error(ava::core::ErrorCategory::Unknown, "fixture failed")));
  expect(loss_claim.has_value(), "live runtime can be claimed before runtime-loss test");
  if (loss_claim)
  {
    loss_fixture.runtime.reset();
    auto handler = loss_claim->handler();
    auto action = handler.callback(ava::plugin::PluginUiRequest(ava::plugin::PluginUiStatusRequest{.id = "status", .text = "working"}), [] { return false; });
    expect(!action && action.error().message() == "plugin UI capability is unavailable" && loss_fixture.presented.empty(),
           "runtime loss after claim prevents presentation and returns a generic failure");
  }
  expect(loss_fixture.closed.size() == 1, "runtime loss closes the claimed capability exactly once");
}

void test_plugin_ui_capability_active_runtime_loss_unblocks_presenter()
{
  auto runtime = std::make_shared<int>(1);
  std::mutex mutex;
  std::condition_variable cv;
  bool entered = false;
  std::size_t closes = 0;
  auto capability = ava::app::make_tui_plugin_ui_invocation_capability(
      "/plugin run com.example.ui run", "active_loss", runtime,
      [&](ava::app::PluginUiPresentationRequest const&, ava::plugin::CancelCallback cancel_requested) -> ava::core::Result<ava::plugin::PluginUiAction> {
        std::unique_lock lock(mutex);
        entered = true;
        cv.notify_all();
        while (!cancel_requested())
          cv.wait_for(lock, std::chrono::milliseconds(5));
        return std::unexpected(ava::core::Error(ava::core::ErrorCategory::Tool, "runtime closed"));
      },
      [&](ava::app::PluginUiInvocationBinding const&) { ++closes; });
  expect(capability.has_value(), "active runtime-loss fixture capability is created");
  if (!ava::tests::require(capability.has_value(), "active runtime-loss capability is available"))
    return;
  auto claim = ava::app::claim_plugin_ui_invocation_capability(*capability, "/plugin run com.example.ui run", "com.example.ui", "run");
  expect(claim.has_value(), "active runtime-loss fixture capability is claimed");
  if (!ava::tests::require(claim.has_value(), "active runtime-loss claim is available"))
    return;

  std::thread invalidator([&] {
    std::unique_lock lock(mutex);
    if (!cv.wait_for(lock, std::chrono::seconds(1), [&] { return entered; }))
      return;
    runtime.reset();
    cv.notify_all();
  });
  auto handler = claim->handler();
  auto action = handler.callback(ava::plugin::PluginUiRequest(ava::plugin::PluginUiStatusRequest{.id = "status", .text = "working"}), [] { return false; });
  invalidator.join();
  expect(!action && action.error().message() == "plugin UI capability is unavailable" && closes == 1,
         "weak runtime loss is exposed through presenter cancellation and closes active authority exactly once");
}

void test_plugin_ui_permission_mapping_and_headless_denial()
{
  auto parsed = ava::permissions::parse_operation("plugin.ui.present");
  expect(parsed == ava::permissions::Operation::PluginUiPresent && ava::permissions::to_string(*parsed) == "plugin.ui.present",
         "plugin.ui.present round-trips through permission and audit mapping");
  auto const root = create_empty_root("plugin-ui-permission");
  auto const workspace = root / "workspace";
  auto const manifest = workspace / ".ava" / "plugins" / "com.example.ui" / "plugin.json";
  std::filesystem::create_directories(manifest.parent_path());
  auto decision = ava::permissions::decide(ava::permissions::PermissionRequest{.operation = ava::permissions::Operation::PluginUiPresent,
                                                                               .mode = ava::core::Mode::Build,
                                                                               .workspace_dir = workspace,
                                                                               .target_path = manifest,
                                                                               .command = "com.example.ui:run"});
  expect(decision.action == ava::permissions::PermissionAction::Ask && decision.risk == ava::permissions::PermissionRisk::High,
         "plugin UI presentation is an explicit high-risk permission decision");

  auto resolver = ava::app::build_headless_permission_resolver(
      ava::app::HeadlessPermissionPolicyOptions{.allow_read_only = true, .allowed_tools = {"plugin", "plugin_ui", "*"}});
  auto resolved = resolver(ava::permissions::PermissionPrompt{.permission_request_id = "perm_ui",
                                                              .operation = ava::permissions::Operation::PluginUiPresent,
                                                              .mode = ava::core::Mode::Build,
                                                              .workspace_dir = workspace,
                                                              .target_path = manifest,
                                                              .command = "com.example.ui:run",
                                                              .tool_name = "plugin_ui",
                                                              .reason = "plugin UI presentation requires explicit approval",
                                                              .risk = ava::permissions::PermissionRisk::High});
  expect(resolved && *resolved == ava::permissions::PermissionResolution::Deny,
         "headless policy cannot authorize plugin UI even with broad plugin tool allow entries");
}

ava::app::runtime::session_ts plugin_ui_test_session(ava::config::XdgPaths const& paths, std::filesystem::path const& workspace)
{
  auto trusted = ava::app::set_project_trust_decision(paths, workspace, true);
  expect(trusted.has_value(), "plugin UI integration workspace is trusted");
  ava::app::runtime::OpenContext context;
  context.workspace_dir = workspace;
  context.current_dir = workspace;
  context.paths = paths;
  context.application_process_scope = plugin_ui_test_process_scope();
  auto session = ava::app::runtime::Session::open(context, {.sessionless = true,
                                                            .requested_session_id = std::nullopt,
                                                            .fork_session_id = std::nullopt,
                                                            .initial_session_name = std::nullopt,
                                                            .continue_last_session = false,
                                                            .initial_reasoning_level = std::nullopt});
  expect(session.has_value(), session ? "plugin UI integration session opens" : "plugin UI integration session opens: " + session.error().format());
  return std::move(*session);
}

std::string app_ui_script(std::string_view ui_text, int request_count = 1)
{
  std::string script = "IFS= read -r initialize\nprintf '%s\\n' '" + initialized_record() +
                       "'\nIFS= read -r command\nrequest_id=$(printf '%s' \"$command\" | /bin/sed -n 's/.*\"id\":\"\\([^\"]*\\)\".*/\\1/p')\n";
  for (int index = 0; index < request_count; ++index)
  {
    if (index == 0)
    {
      script += "printf '%s\\n' '{\"id\":\"status0\",\"type\":\"ui.status\",\"text\":\"" + ava::core::json::escape(ui_text) + "\"}'\n";
    }
    else
    {
      script += "printf '%s\\n' '{\"id\":\"widget" + std::to_string(index) + "\",\"type\":\"ui.widget\",\"title\":\"" + ava::core::json::escape(ui_text) +
                "\",\"lines\":[\"line\"]}'\n";
    }
    script += "IFS= read -r action\nprintf '%s\\n' \"$action\" >> actions.txt\n";
  }
  script += "printf '{\"id\":\"%s\",\"type\":\"command.result\",\"ok\":true,\"content\":\"done\"}\\n' \"$request_id\"\n";
  return script;
}

void test_app_direct_command_claims_ui_and_caches_permission_once()
{
  auto const root = create_empty_root("plugin-ui-app-allow");
  auto const workspace = root / "workspace";
  auto const paths = ava::tests::app_test_paths(root);
  auto const plugin_dir = workspace / ".ava" / "plugins" / "com.example.ui";
  std::filesystem::create_directories(workspace);
  write_text(plugin_dir / "plugin.json", ui_manifest_json("com.example.ui", "[\"commands\",\"ui.status\",\"ui.widget\"]"));
  write_text(plugin_dir / "plugin.sh", app_ui_script("APP_UI_RAW_CANARY_0c42", 2));
  auto enabled =
      ava::plugin::set_plugin_enabled(paths.ava_state_dir / "plugin-enablement.json", workspace, "com.example.ui", true, ava::plugin::PluginScope::Project);
  expect(enabled.has_value(), "plugin UI integration plugin is enabled");
  auto session = plugin_ui_test_session(paths, workspace);

  CapabilityFixture fixture;
  auto capability = make_capability(fixture);
  std::vector<ava::permissions::PermissionPrompt> prompts;
  auto allow = [&prompts](ava::permissions::PermissionPrompt const& prompt) -> ava::core::Result<ava::permissions::PermissionResolutionDecision> {
    prompts.push_back(prompt);
    return ava::permissions::PermissionResolution::Allow;
  };
  auto result = ava::app::run_plugin_command(
      session, ava::app::CommandRequest{
                   .command = "/plugin run com.example.ui run {}", .permission_resolver = allow, .plugin_ui_capability = capability ? *capability : nullptr});
  auto const first_ui_prompts =
      std::ranges::count_if(prompts, [](auto const& prompt) { return prompt.operation == ava::permissions::Operation::PluginUiPresent; });
  expect(result && result->handled && !result->output.empty() && result->output.back().find("done") != std::string::npos && fixture.presented.size() == 2,
         "capable direct plugin command presents validated UI and completes");
  expect(first_ui_prompts == 1, "plugin.ui.present invocation authority is approved once before process launch and reused for all UI records");
  expect(fixture.closed.size() == 1, "direct command completion closes the claimed capability exactly once");

  CapabilityFixture second_fixture;
  auto second_capability = make_capability(second_fixture, "/plugin run com.example.ui run {}", "invocation_2");
  auto second_result =
      ava::app::run_plugin_command(session, ava::app::CommandRequest{.command = "/plugin run com.example.ui run {}",
                                                                     .permission_resolver = allow,
                                                                     .plugin_ui_capability = second_capability ? *second_capability : nullptr});
  auto const all_ui_prompts =
      std::ranges::count_if(prompts, [](auto const& prompt) { return prompt.operation == ava::permissions::Operation::PluginUiPresent; });
  expect(second_result && second_fixture.presented.size() == 2 && second_fixture.closed.size() == 1 && all_ui_prompts == 2,
         "plugin UI permission approval is cached within one invocation but not inferred across direct command invocations");
}

void test_app_ui_permission_deny_and_exact_binding_fail_closed()
{
  auto const run_case = [](std::string_view suffix, std::string_view manifest_capabilities, std::string capability_command, bool deny_ui,
                           bool deny_command = false, bool supply_capability = true, bool emit_ui = true) {
    auto const root = create_empty_root("plugin-ui-app-" + std::string(suffix));
    auto const workspace = root / "workspace";
    auto const paths = ava::tests::app_test_paths(root);
    auto const plugin_dir = workspace / ".ava" / "plugins" / "com.example.ui";
    std::filesystem::create_directories(workspace);
    write_text(plugin_dir / "plugin.json", ui_manifest_json("com.example.ui", manifest_capabilities));
    write_text(plugin_dir / "plugin.sh", "printf '%s\\n' executed > executed.txt\n" + app_ui_script("APP_DENY_RAW_CANARY_7b9e", emit_ui ? 1 : 0));
    auto enabled =
        ava::plugin::set_plugin_enabled(paths.ava_state_dir / "plugin-enablement.json", workspace, "com.example.ui", true, ava::plugin::PluginScope::Project);
    expect(enabled.has_value(), "plugin UI denial fixture is enabled");
    auto session = plugin_ui_test_session(paths, workspace);
    CapabilityFixture fixture;
    std::shared_ptr<ava::app::PluginUiInvocationCapability> capability;
    if (supply_capability)
    {
      auto minted = make_capability(fixture, std::move(capability_command));
      expect(minted.has_value(), "plugin UI denial fixture capability is created");
      if (minted)
        capability = std::move(*minted);
    }
    std::vector<ava::permissions::PermissionPrompt> prompts;
    auto resolver = [&prompts, deny_ui,
                     deny_command](ava::permissions::PermissionPrompt const& prompt) -> ava::core::Result<ava::permissions::PermissionResolutionDecision> {
      prompts.push_back(prompt);
      if ((deny_ui && prompt.operation == ava::permissions::Operation::PluginUiPresent) ||
          (deny_command && prompt.operation == ava::permissions::Operation::PluginCommandRun))
        return ava::permissions::PermissionResolution::Deny;
      return ava::permissions::PermissionResolution::Allow;
    };
    auto result = ava::app::run_plugin_command(
        session, ava::app::CommandRequest{.command = "/plugin run com.example.ui run {}", .permission_resolver = resolver, .plugin_ui_capability = capability});
    std::string output;
    if (result)
    {
      for (auto const& line : result->output)
        output += line;
    }
    auto authority = [&] {
      ava::app::runtime::session_ts::wat session_w(session);
      return session_w->read_authority_1();
    }();
    auto entries = [&]() -> ava::core::Result<std::vector<ava::session::SessionEntry>> {
      if (!authority)
        return std::unexpected(std::move(authority.error()));
      return authority->load();
    }();
    expect(entries.has_value(), "plugin UI denial fixture session remains readable and valid");
    bool const session_contains_raw_ui = entries && std::ranges::any_of(*entries, [](ava::session::SessionEntry const& entry) {
                                           return entry.data_json.find("APP_DENY_RAW_CANARY_7b9e") != std::string::npos;
                                         });
    return std::tuple{
        output, prompts, fixture.presented.size(), fixture.closed.size(), std::filesystem::exists(plugin_dir / "executed.txt"), session_contains_raw_ui};
  };

  auto [denied_output, denied_prompts, denied_presentations, denied_closes, denied_executed, denied_session_raw] =
      run_case("deny", "[\"commands\",\"ui.status\"]", "/plugin run com.example.ui run {}", true, false, true, false);
  expect(!denied_executed && denied_presentations == 0 && denied_closes == 1 && !denied_session_raw &&
             denied_output.find("APP_DENY_RAW_CANARY_7b9e") == std::string::npos &&
             std::ranges::count_if(denied_prompts, [](auto const& prompt) { return prompt.operation == ava::permissions::Operation::PluginUiPresent; }) == 1,
         "an unused declared UI capability still requires invocation-authority approval, and denial starts no child, never calls the presenter, and keeps "
         "raw UI bytes out of output and session history");

  auto [mismatch_output, mismatch_prompts, mismatch_presentations, mismatch_closes, mismatch_executed, mismatch_session_raw] =
      run_case("mismatch", "[\"commands\",\"ui.status\"]", "/plugin run com.example.other run {}", false);
  expect(!mismatch_executed && mismatch_presentations == 0 && mismatch_closes == 1 && !mismatch_session_raw &&
             mismatch_output.find("plugin UI capability is unavailable") != std::string::npos &&
             std::ranges::none_of(mismatch_prompts, [](auto const& prompt) { return prompt.operation == ava::permissions::Operation::PluginUiPresent; }),
         "exact binding mismatch consumes capability before process launch or UI permission");

  auto [old_output, old_prompts, old_presentations, old_closes, old_executed, old_session_raw] =
      run_case("old-manifest", "[\"commands\"]", "/plugin run com.example.ui run {}", false);
  expect(old_executed && old_presentations == 0 && old_closes == 1 && !old_session_raw && old_output.find("APP_DENY_RAW_CANARY_7b9e") == std::string::npos &&
             std::ranges::none_of(old_prompts, [](auto const& prompt) { return prompt.operation == ava::permissions::Operation::PluginUiPresent; }),
         "old manifest cannot use UI even when a direct-command capability is supplied");

  auto [ordinary_output, ordinary_prompts, ordinary_presentations, ordinary_closes, ordinary_executed, ordinary_session_raw] =
      run_case("ordinary-deny", "[\"commands\",\"ui.status\"]", "/plugin run com.example.ui run {}", false, true);
  expect(!ordinary_executed && ordinary_presentations == 0 && ordinary_closes == 1 && !ordinary_session_raw &&
             ordinary_output.find("APP_DENY_RAW_CANARY_7b9e") == std::string::npos &&
             std::ranges::none_of(ordinary_prompts, [](auto const& prompt) { return prompt.operation == ava::permissions::Operation::PluginUiPresent; }),
         "ordinary plugin permission denial occurs before claim but still consumes and closes one-command UI authority");

  auto [headless_output, headless_prompts, headless_presentations, headless_closes, headless_executed, headless_session_raw] =
      run_case("no-authority", "[\"commands\",\"ui.status\"]", {}, false, false, false);
  expect(headless_executed && headless_presentations == 0 && headless_closes == 0 && !headless_session_raw &&
             headless_output.find("APP_DENY_RAW_CANARY_7b9e") == std::string::npos &&
             std::ranges::none_of(headless_prompts, [](auto const& prompt) { return prompt.operation == ava::permissions::Operation::PluginUiPresent; }),
         "default-null headless, RPC, ACP, print, queued, and synthetic command requests cannot present UI or expose raw UI bytes");
}

// Protect revocation of an already admitted plugin UI command when the plugin is disabled externally.
void test_external_disable_revokes_active_ui_command()
{
  auto const root = create_empty_root("plugin-ui-external-disable");
  auto const workspace = root / "workspace";
  auto const paths = ava::tests::app_test_paths(root);
  auto const plugin_dir = workspace / ".ava" / "plugins" / "com.example.ui";
  std::filesystem::create_directories(workspace);
  write_text(plugin_dir / "plugin.json", ui_manifest_json("com.example.ui", "[\"commands\",\"ui.confirm\"]"));
  write_text(plugin_dir / "plugin.sh",
             "printf '%s\\n' $$ > child.pid\n"
             "IFS= read -r initialize\n"
             "printf '%s\\n' '" +
                 initialized_record() +
                 "'\n"
                 "IFS= read -r command\n"
                 "printf '%s\\n' '{\"id\":\"DISABLE_RAW_CANARY_51ac\",\"type\":\"ui.confirm\",\"title\":\"External disable modal\","
                 "\"description\":\"wait for external disable\"}'\n"
                 "IFS= read -r action\n"
                 "printf '%s\\n' \"{\\\"id\\\":\\\"ava_command_cmd_unused\\\",\\\"type\\\":\\\"command.result\\\",\\\"ok\\\":true,"
                 "\\\"content\\\":\\\"unexpected completion\\\"}\"\n");
  auto enabled =
      ava::plugin::set_plugin_enabled(paths.ava_state_dir / "plugin-enablement.json", workspace, "com.example.ui", true, ava::plugin::PluginScope::Project);
  expect(enabled.has_value(), "external-disable fixture is initially enabled");
  auto session = plugin_ui_test_session(paths, workspace);

  tui_test_support::TuiFrontEndFixture snapshot_frontend;
  ava::tui::RuntimePresentationState snapshot_presentation(*snapshot_frontend.frontend(), {});
  auto const& snapshot = snapshot_presentation.screen();
  tui_test_support::TuiEventLoopFixture coordinator_loop(snapshot_frontend.tui_timeout_handler());
  ava::tui::RuntimePluginUiCoordinator coordinator(coordinator_loop.wakeup(), snapshot_presentation);
  snapshot_presentation.publish_dimensions(80, snapshot.height);
  snapshot_presentation.publish_dimensions(snapshot.width, 12);
  auto endpoint = coordinator.begin_submission("/plugin run com.example.ui run {}", "disable_invocation");
  expect(endpoint.has_value(), "external-disable fixture arms the real TUI coordinator");
  if (!ava::tests::require(endpoint.has_value(), "external-disable presenter endpoint is available"))
    return;

  std::mutex mutex;
  bool presenter_observed_cancel = false;
  std::size_t closes = 0;
  auto capability = ava::app::make_tui_plugin_ui_invocation_capability(
      "/plugin run com.example.ui run {}", "disable_invocation", endpoint->runtime_token,
      [endpoint = *endpoint, &mutex, &presenter_observed_cancel](
          ava::app::PluginUiPresentationRequest const& presentation,
          ava::plugin::CancelCallback cancel_requested) -> ava::core::Result<ava::plugin::PluginUiAction> {
        auto const* confirm = std::get_if<ava::plugin::PluginUiConfirmRequest>(&presentation.request);
        if (!confirm)
          return std::unexpected(ava::core::Error(ava::core::ErrorCategory::Tool, "unexpected UI request"));
        auto const binding = ava::tui::TuiPluginUiBinding{
            .plugin_id = presentation.binding.plugin_id, .command = presentation.binding.command_name, .invocation_id = presentation.binding.invocation_id};
        auto request = ava::tui::TuiPluginUiRequest{.binding = binding,
                                                    .request_id = confirm->id,
                                                    .kind = ava::tui::TuiPluginUiKind::Confirm,
                                                    .text = {},
                                                    .title = confirm->title,
                                                    .description = confirm->description,
                                                    .lines = {},
                                                    .options = {}};
        auto observe_cancel = cancel_requested;
        auto const reply = endpoint.present(request, std::move(cancel_requested));
        bool canceled = false;
        try
        {
          canceled = observe_cancel && observe_cancel();
        }
        catch (...)
        {
          canceled = true;
        }
        {
          std::lock_guard lock(mutex);
          presenter_observed_cancel = canceled;
        }
        return ava::plugin::PluginUiAction{.action = reply.action == ava::tui::TuiPluginUiReplyKind::Confirm ? ava::plugin::PluginUiActionKind::Confirm
                                                                                                             : ava::plugin::PluginUiActionKind::Cancel,
                                           .option_id = {}};
      },
      [endpoint = *endpoint, &mutex, &closes](ava::app::PluginUiInvocationBinding const& binding) {
        endpoint.close(ava::tui::TuiPluginUiBinding{.plugin_id = binding.plugin_id, .command = binding.command_name, .invocation_id = binding.invocation_id});
        std::lock_guard lock(mutex);
        ++closes;
      });
  expect(capability.has_value(), "external-disable fixture creates exact foreground TUI authority");
  if (!ava::tests::require(capability.has_value(), "external-disable capability is available"))
    return;

  auto allow = [](ava::permissions::PermissionPrompt const&) -> ava::core::Result<ava::permissions::PermissionResolutionDecision> {
    return ava::permissions::PermissionResolution::Allow;
  };
  auto result = std::async(std::launch::async, [&] {
    return ava::app::run_plugin_command(
        session, ava::app::CommandRequest{.command = "/plugin run com.example.ui run {}", .permission_resolver = allow, .plugin_ui_capability = *capability});
  });
  bool modal_opened = false;
  auto const open_deadline = ava::tests::now_plus_seconds(10);
  while (!modal_opened && result.wait_for(std::chrono::milliseconds::zero()) != std::future_status::ready && std::chrono::steady_clock::now() < open_deadline)
  {
    static_cast<void>(coordinator.poll(false));
    modal_opened = snapshot.plugin_ui_modal.has_value();
    if (!modal_opened)
      std::this_thread::yield();
  }
  std::string rendered_before_disable;
  if (modal_opened)
  {
    for (auto const& line : ava::tui::render_composer(snapshot))
      rendered_before_disable += strip_sgr(line) + '\n';
  }

  auto disabled =
      ava::plugin::set_plugin_enabled(paths.ava_state_dir / "plugin-enablement.json", workspace, "com.example.ui", false, ava::plugin::PluginScope::Project);
  auto const finished = result.wait_until(ava::tests::now_plus_seconds(10)) == std::future_status::ready;
  if (!finished)
    coordinator.cancel_active();
  auto command_result = result.get();
  static_cast<void>(coordinator.poll(false));

  std::string output;
  if (command_result)
  {
    for (auto const& line : command_result->output)
      output += line;
  }
  bool child_gone = false;
  auto const pid_text = read_text(plugin_dir / "child.pid");
  if (!pid_text.empty())
  {
    auto const child_pid = static_cast<pid_t>(std::stol(pid_text));
    child_gone = ava::tests::wait_for_process_absent(child_pid, ava::tests::now_plus_seconds(10));
  }
  auto current_enabled =
      ava::plugin::plugin_enabled(paths.ava_state_dir / "plugin-enablement.json", workspace, "com.example.ui", ava::plugin::PluginScope::Project);
  auto authority = [&] {
    ava::app::runtime::session_ts::wat session_w(session);
    return session_w->read_authority_1();
  }();
  auto entries = authority ? authority->load() : ava::core::Result<std::vector<ava::session::SessionEntry>>(std::unexpected(std::move(authority.error())));
  bool const session_has_canary =
      entries && std::ranges::any_of(*entries, [](auto const& entry) { return entry.data_json.find("DISABLE_RAW_CANARY_51ac") != std::string::npos; });
  std::size_t close_count = 0;
  bool cancel_seen = false;
  {
    std::lock_guard lock(mutex);
    close_count = closes;
    cancel_seen = presenter_observed_cancel;
  }
  ava::tests::expect_all("external disable cancels the blocking modal, closes authority once, disables later invocations and redacts local details",
                         {{"modal opened", modal_opened},
                          {"modal rendered", rendered_before_disable.find("External disable modal") != std::string::npos},
                          {"UI canary hidden", rendered_before_disable.find("DISABLE_RAW_CANARY_51ac") == std::string::npos},
                          {"disable succeeded", disabled.has_value()},
                          {"command completed", finished},
                          {"cancellation observed", cancel_seen},
                          {"child absent", child_gone},
                          {"one close", close_count == 1},
                          {"still disabled", current_enabled && !*current_enabled},
                          {"modal cleared", !snapshot.plugin_ui_modal},
                          {"dock cleared", !snapshot.plugin_ui_dock},
                          {"session loaded", entries.has_value()},
                          {"session redacted", !session_has_canary},
                          {"output redacted", output.find("DISABLE_RAW_CANARY_51ac") == std::string::npos},
                          {"enablement path hidden", output.find((paths.ava_state_dir / "plugin-enablement.json").string()) == std::string::npos}});
}

void test_command_request_defaults_without_ui_authority()
{
  ava::app::CommandRequest request;
  expect(!request.plugin_ui_capability,
         "CommandRequest defaults to no plugin UI authority for RPC, ACP, print, headless, tools, hooks, jobs, and synthetic paths");
}

ava::tui::TuiPluginUiRequest tui_request(ava::tui::TuiPluginUiBinding binding, std::string request_id, ava::tui::TuiPluginUiKind kind)
{
  return {
      .binding = std::move(binding), .request_id = std::move(request_id), .kind = kind, .text = {}, .title = {}, .description = {}, .lines = {}, .options = {}};
}

// Run the producer off-thread while the test thread consumes UI requests; cancel before joining on timeout.
ava::tui::TuiPluginUiReply present_update_and_poll(ava::tui::RuntimePluginUiCoordinator& coordinator, ava::tui::TuiPluginUiEndpoint const& endpoint,
                                                   ava::tui::TuiPluginUiRequest request)
{
  auto reply = std::async(std::launch::async, [endpoint, request = std::move(request)]() { return endpoint.present(request, [] { return false; }); });
  auto const wait_deadline = ava::tests::now_plus_seconds(10);
  while (reply.wait_for(std::chrono::milliseconds::zero()) != std::future_status::ready && std::chrono::steady_clock::now() < wait_deadline)
  {
    static_cast<void>(coordinator.poll(false));
    std::this_thread::yield();
  }
  if (reply.wait_for(std::chrono::milliseconds::zero()) != std::future_status::ready)
  {
    coordinator.cancel_active();
    static_cast<void>(coordinator.poll(false));
  }
  return reply.get();
}

// Wait for TUI publication, preserving an optional host-modal conflict and releasing the worker on timeout.
bool open_plugin_modal(ava::tui::RuntimePluginUiCoordinator& coordinator, ava::tui::ComposerSnapshot const& snapshot,
                       std::future<ava::tui::TuiPluginUiReply>& reply, bool conflict = false)
{
  auto const wait_deadline = ava::tests::now_plus_seconds(10);
  while (!snapshot.plugin_ui_modal && reply.wait_for(std::chrono::milliseconds::zero()) != std::future_status::ready &&
         std::chrono::steady_clock::now() < wait_deadline)
  {
    static_cast<void>(coordinator.poll(conflict));
    std::this_thread::yield();
  }
  if (!snapshot.plugin_ui_modal && reply.wait_for(std::chrono::milliseconds::zero()) != std::future_status::ready)
  {
    coordinator.cancel_active();
    static_cast<void>(coordinator.poll(false));
  }
  return snapshot.plugin_ui_modal.has_value();
}

// Protect FIFO publication, queue limits and waiter release across submission boundaries.
void test_tui_plugin_ui_coordinator_ordering_limits_and_lifecycle()
{
  ava::tests::expect_all("TUI plugin authority recognizes only an exact canonical direct foreground submission",
                         {{"argument-bearing command", ava::tui::is_direct_foreground_plugin_run_submission("/plugin run com.example.ui run {}")},
                          {"mixed-case command name", ava::tui::is_direct_foreground_plugin_run_submission("/plugin run com.example.ui Run.Command")},
                          {"argumentless command", ava::tui::is_direct_foreground_plugin_run_submission("/plugin run com.example.ui run")},
                          {"leading space rejected", !ava::tui::is_direct_foreground_plugin_run_submission(" /plugin run com.example.ui run {}")},
                          {"double separator rejected", !ava::tui::is_direct_foreground_plugin_run_submission("/plugin  run com.example.ui run {}")},
                          {"trailing space rejected", !ava::tui::is_direct_foreground_plugin_run_submission("/plugin run com.example.ui run {} ")},
                          {"noncanonical id rejected", !ava::tui::is_direct_foreground_plugin_run_submission("/plugin run COM.EXAMPLE.ui run {}")}});

  tui_test_support::TuiFrontEndFixture snapshot_frontend;
  ava::tui::RuntimePresentationState snapshot_presentation(*snapshot_frontend.frontend(), {});
  auto const& snapshot = snapshot_presentation.screen();
  tui_test_support::TuiEventLoopFixture coordinator_loop(snapshot_frontend.tui_timeout_handler());
  ava::tui::RuntimePluginUiCoordinator coordinator(coordinator_loop.wakeup(), snapshot_presentation);
  snapshot_presentation.publish_dimensions(80, snapshot.height);
  snapshot_presentation.publish_dimensions(snapshot.width, 24);
  ava::tui::Composer snapshot_composer;
  snapshot_composer.replace_draft("draft remains");
  snapshot_presentation.publish_composer(snapshot_composer);
  snapshot_presentation.publish_transcript({{.label = "you", .text = "history remains"}});
  auto endpoint = coordinator.begin_submission("/plugin run com.example.ui run {}", "invocation-1");
  expect(endpoint && static_cast<bool>(*endpoint), "direct submission arms one bounded TUI-local presenter endpoint");
  if (!ava::tests::require(endpoint.has_value(), "UI presenter fixture is available"))
    return;
  auto const binding = ava::tui::TuiPluginUiBinding{.plugin_id = "com.example.ui", .command = "run", .invocation_id = "invocation-1"};
  auto wrong_binding = tui_request(ava::tui::TuiPluginUiBinding{.plugin_id = "com.example.other", .command = "run", .invocation_id = "invocation-1"},
                                   "wrong-binding", ava::tui::TuiPluginUiKind::Status);
  wrong_binding.text = "must reject";
  auto const wrong_binding_reply = endpoint->present(wrong_binding, [] { return false; });
  expect(wrong_binding_reply.action == ava::tui::TuiPluginUiReplyKind::Cancel,
         "TUI coordinator rejects a presenter DTO whose plugin/command binding differs from the armed canonical submission");
  auto unsafe_dto = tui_request(binding, "unsafe-dto", ava::tui::TuiPluginUiKind::Status);
  unsafe_dto.text = "\x1b[31mspoof";
  auto const unsafe_dto_reply = endpoint->present(unsafe_dto, [] { return false; });
  expect(unsafe_dto_reply.action == ava::tui::TuiPluginUiReplyKind::Cancel,
         "TUI coordinator independently rejects terminal-control text at its bounded DTO boundary");

  auto status = tui_request(binding, "status", ava::tui::TuiPluginUiKind::Status);
  status.text = "working safely";
  auto const status_reply = present_update_and_poll(coordinator, *endpoint, std::move(status));
  bool updates_ok = status_reply.action == ava::tui::TuiPluginUiReplyKind::Ack;
  for (std::size_t index = 0; index < 4; ++index)
  {
    auto widget = tui_request(binding, "widget-" + std::to_string(index), ava::tui::TuiPluginUiKind::Widget);
    widget.title = "widget " + std::to_string(index);
    widget.lines = std::vector<std::string>(8, "line");
    updates_ok = updates_ok && present_update_and_poll(coordinator, *endpoint, std::move(widget)).action == ava::tui::TuiPluginUiReplyKind::Ack;
  }
  auto overflow = tui_request(binding, "widget-overflow", ava::tui::TuiPluginUiKind::Widget);
  overflow.title = "overflow";
  overflow.lines = {"line"};
  auto const overflow_reply = present_update_and_poll(coordinator, *endpoint, std::move(overflow));
  ava::tests::expect_all(
      "coordinator acknowledges ordered updates, enforces resource limits, and preserves composer state",
      {{"updates acknowledged", updates_ok},
       {"overflow canceled", overflow_reply.action == ava::tui::TuiPluginUiReplyKind::Cancel},
       {"four widgets", snapshot.plugin_ui_dock && snapshot.plugin_ui_dock->widgets.size() == 4},
       {"first widget", snapshot.plugin_ui_dock && snapshot.plugin_ui_dock->widgets.size() == 4 && snapshot.plugin_ui_dock->widgets[0].title == "widget 0"},
       {"last widget", snapshot.plugin_ui_dock && snapshot.plugin_ui_dock->widgets.size() == 4 && snapshot.plugin_ui_dock->widgets[3].title == "widget 3"},
       {"draft unchanged", snapshot.input == "draft remains"},
       {"transcript unchanged", snapshot.transcript.size() == 1},
       {"widget cap", ava::tui::kTuiPluginUiMaxWidgets == 4},
       {"line cap", ava::tui::kTuiPluginUiMaxWidgetLines == 32},
       {"text cap", ava::tui::kTuiPluginUiMaxTextBytes == 8 * 1024},
       {"queue cap", ava::tui::kTuiPluginUiMaxQueuedRecords == 64}});

  auto old_endpoint = *endpoint;
#ifdef CWDEBUG
  // The coordinator printer must not inspect its synchronized binding or displayed plugin text.
  std::ostringstream debug_metadata;
  coordinator.print_on(debug_metadata);
  auto const logged = debug_metadata.str();
  expect(logged.find("state:") != std::string::npos, "plugin coordinator diagnostics retain transport identity metadata");
  expect(logged.find("invocation-1") == std::string::npos && logged.find("working safely") == std::string::npos &&
             logged.find("widget 0") == std::string::npos && logged.find("draft remains") == std::string::npos,
         "plugin coordinator diagnostics omit private transport and screen contents");
#endif
  coordinator.finish_submission();
  auto replacement = coordinator.begin_submission("/plugin run com.example.ui run {}", "invocation-2");
  auto stale = tui_request(binding, "stale", ava::tui::TuiPluginUiKind::Status);
  stale.text = "stale";
  auto const stale_reply = old_endpoint.present(stale, [] { return false; });
  expect(replacement && stale_reply.action == ava::tui::TuiPluginUiReplyKind::Cancel && !snapshot.plugin_ui_dock && !snapshot.plugin_ui_modal,
         "session/run cleanup rejects stale presenter bindings and clears ephemeral plugin presentation");
  coordinator.shutdown();
  expect(replacement && replacement->runtime_token.expired() && !snapshot.plugin_ui_dock && !snapshot.plugin_ui_modal,
         "TUI shutdown invalidates the runtime token and clears all plugin-owned presentation");
}

// Protect host-modal precedence and exactly one plugin reply through input, cancellation and expiry.
void test_tui_plugin_ui_modal_input_conflict_and_cancel()
{
  std::array<int, 2> descriptors{-1, -1};
  if (!ava::tests::require(::pipe(descriptors.data()) == 0, "create plugin timer input pipe"))
    return;
  ava::core::UniqueFd input(descriptors[0]);
  ava::core::UniqueFd output(descriptors[1]);
  tui_test_support::TuiFrontEndFixture snapshot_frontend;
  tui_test_support::TuiEventLoopFixture event_loop(snapshot_frontend.tui_timeout_handler(), input.get());
  ava::tui::RuntimePresentationState snapshot_presentation(*snapshot_frontend.frontend(), {});
  auto const& snapshot = snapshot_presentation.screen();
  ava::tui::RuntimePluginUiCoordinator coordinator(event_loop.wakeup(), snapshot_presentation);
  snapshot_presentation.publish_dimensions(80, snapshot.height);
  snapshot_presentation.publish_dimensions(snapshot.width, 10);
  ava::tui::Composer snapshot_composer;
  snapshot_composer.replace_draft("untouched draft");
  snapshot_presentation.publish_composer(snapshot_composer);
  snapshot_presentation.publish_transcript({{.label = "assistant", .text = "untouched transcript"}});
  auto endpoint = coordinator.begin_submission("/plugin run com.example.ui choose {}", "modal-1");
  if (!endpoint)
  {
    expect(false, "modal fixture arms direct presenter");
    return;
  }
  auto const binding = ava::tui::TuiPluginUiBinding{.plugin_id = "com.example.ui", .command = "choose", .invocation_id = "modal-1"};
  auto selection = tui_request(binding, "select-secret", ava::tui::TuiPluginUiKind::Select);
  selection.title = "Choose safely";
  selection.description = "Host owns this modal";
  selection.options = {{.id = "SECRET_OPTION_ALPHA", .label = "Alpha", .description = std::nullopt},
                       {.id = "SECRET_OPTION_BETA", .label = "Beta", .description = std::string("second")}};
  auto selected_reply = std::async(std::launch::async, [endpoint = *endpoint, selection]() { return endpoint.present(selection, [] { return false; }); });
  bool const opened = open_plugin_modal(coordinator, snapshot, selected_reply);
  auto down = ava::tui::InputEvent{.key = ava::tui::terminal::Key::ArrowDown, .character = '\0', .text = {}, .mouse_column = 0, .mouse_row = 0};
  auto enter = ava::tui::InputEvent{.key = ava::tui::terminal::Key::Enter, .character = '\0', .text = {}, .mouse_column = 0, .mouse_row = 0};
  auto const down_result = coordinator.handle_input(down);
  auto const enter_result = coordinator.handle_input(enter);
  auto const selected = selected_reply.get();
  expect(opened && down_result == ava::tui::TuiPluginUiInputResult::Redraw && enter_result == ava::tui::TuiPluginUiInputResult::Redraw &&
             selected.action == ava::tui::TuiPluginUiReplyKind::Select && selected.option_id == "SECRET_OPTION_BETA" && snapshot.input == "untouched draft" &&
             snapshot.transcript.size() == 1,
         "host-owned arrows and Enter resolve a selection by hidden option ID without changing composer or transcript state");

  coordinator.finish_submission();
  endpoint = coordinator.begin_submission("/plugin run com.example.ui choose {}", "modal-escape");
  auto const escape_binding = ava::tui::TuiPluginUiBinding{.plugin_id = "com.example.ui", .command = "choose", .invocation_id = "modal-escape"};
  auto escape_confirm = tui_request(escape_binding, "escape", ava::tui::TuiPluginUiKind::Confirm);
  escape_confirm.title = "Escape";
  escape_confirm.description = "cancel only this modal";
  auto escape_reply =
      std::async(std::launch::async, [endpoint = *endpoint, escape_confirm]() { return endpoint.present(escape_confirm, [] { return false; }); });
  bool const escape_opened = open_plugin_modal(coordinator, snapshot, escape_reply);
  auto escape = ava::tui::InputEvent{.key = ava::tui::terminal::Key::Escape, .character = '\0', .text = {}, .mouse_column = 0, .mouse_row = 0};
  auto const escape_input = coordinator.handle_input(escape);
  auto const escaped = escape_reply.get();
  expect(escape_opened && escape_input == ava::tui::TuiPluginUiInputResult::Redraw && escaped.action == ava::tui::TuiPluginUiReplyKind::Cancel &&
             !snapshot.plugin_ui_modal,
         "host-owned Esc resolves a short-identity modal as cancel without stopping the invocation");

  coordinator.finish_submission();
  endpoint = coordinator.begin_submission("/plugin run com.example.ui choose {}", "modal-conflict");
  auto const conflict_binding = ava::tui::TuiPluginUiBinding{.plugin_id = "com.example.ui", .command = "choose", .invocation_id = "modal-conflict"};
  auto confirm = tui_request(conflict_binding, "confirm", ava::tui::TuiPluginUiKind::Confirm);
  confirm.title = "Proceed?";
  confirm.description = "Safe default is cancel";
  auto conflict_reply = std::async(std::launch::async, [endpoint = *endpoint, confirm]() { return endpoint.present(confirm, [] { return false; }); });
  static_cast<void>(open_plugin_modal(coordinator, snapshot, conflict_reply, true));
  auto const conflicted = conflict_reply.get();
  expect(conflicted.action == ava::tui::TuiPluginUiReplyKind::Cancel && !snapshot.plugin_ui_modal,
         "existing host prompt/modal authority wins and cancels conflicting plugin presentation");

  coordinator.finish_submission();
  endpoint = coordinator.begin_submission("/plugin run com.example.ui choose {}", "modal-stop");
  auto const stop_binding = ava::tui::TuiPluginUiBinding{.plugin_id = "com.example.ui", .command = "choose", .invocation_id = "modal-stop"};
  auto stop_confirm = tui_request(stop_binding, "stop", ava::tui::TuiPluginUiKind::Confirm);
  stop_confirm.title = "Stop";
  stop_confirm.description = "Ctrl+C path";
  auto stop_reply = std::async(std::launch::async, [endpoint = *endpoint, stop_confirm]() { return endpoint.present(stop_confirm, [] { return false; }); });
  bool const stop_opened = open_plugin_modal(coordinator, snapshot, stop_reply);
  coordinator.cancel_active();
  auto const stop_ready = stop_reply.wait_for(std::chrono::seconds(1)) == std::future_status::ready;
  auto const stopped = stop_reply.get();
  static_cast<void>(coordinator.poll(false));
  expect(stop_opened && stop_ready && stopped.action == ava::tui::TuiPluginUiReplyKind::Cancel && !snapshot.plugin_ui_modal && !snapshot.plugin_ui_dock,
         "the Ctrl+C stop path cancels a short-identity modal and clears all ephemeral presentation");

  coordinator.finish_submission();
  endpoint = coordinator.begin_submission("/plugin run com.example.ui choose {}", "modal-4");
  auto const binding4 = ava::tui::TuiPluginUiBinding{.plugin_id = "com.example.ui", .command = "choose", .invocation_id = "modal-4"};
  auto canceled_request = tui_request(binding4, "child-exit", ava::tui::TuiPluginUiKind::Confirm);
  canceled_request.title = "Child exit";
  canceled_request.description = "cancel callback";
  std::atomic_bool child_exited = false;
  auto child_reply = std::async(std::launch::async, [endpoint = *endpoint, canceled_request, &child_exited]() {
    return endpoint.present(canceled_request, [&child_exited] { return child_exited.load(); });
  });
  bool const child_opened = open_plugin_modal(coordinator, snapshot, child_reply);
  child_exited.store(true);
  auto const child_ready = child_reply.wait_for(std::chrono::seconds(1)) == std::future_status::ready;
  if (!child_ready)
    coordinator.cancel_active();
  auto const child_result = child_reply.get();
  static_cast<void>(coordinator.poll(false));
  expect(child_opened && child_ready && child_result.action == ava::tui::TuiPluginUiReplyKind::Cancel,
         "child exit/cancel polling finitely unblocks a modal without waiting under coordinator locks");
}

// Protect plugin attribution and modal fitting when terminal space is constrained.
void test_tui_plugin_ui_attribution_fit_policy()
{
  // The one frontend of this test: only one TuiFrontEnd (with the one TuiTimeoutHandler that the coordinator loops
  // borrow) can exist at a time, and render_composer fetches it through core::Application::tui_frontend().
  tui_test_support::TuiFrontEndFixture frontend;
  auto const shared_prefix = std::string(120, 'a');
  auto const first_id = shared_prefix + "oneone01";
  auto const second_id = shared_prefix + "twotwo02";
  auto const max_command = std::string(96, 'c');
  expect(
      first_id.size() == 128 && second_id.size() == 128 && first_id != second_id && first_id.starts_with(shared_prefix) && second_id.starts_with(shared_prefix),
      "attribution fixture uses distinct maximum valid ids with one long shared prefix");

  auto narrow_case = [&](std::string const& plugin_id, std::string_view invocation_prefix) {
    for (std::size_t height = 8; height <= 12; ++height)
    {
      ava::tui::RuntimePresentationState snapshot_presentation(*frontend.frontend(), {});
      auto const& snapshot = snapshot_presentation.screen();
      tui_test_support::TuiEventLoopFixture coordinator_loop(frontend.tui_timeout_handler());
      ava::tui::RuntimePluginUiCoordinator coordinator(coordinator_loop.wakeup(), snapshot_presentation);
      snapshot_presentation.publish_dimensions(80, snapshot.height);
      snapshot_presentation.publish_dimensions(snapshot.width, height);
      auto const invocation_id = std::string(invocation_prefix) + std::to_string(height);
      auto const canonical = "/plugin run " + plugin_id + " " + max_command + " {}";
      auto endpoint = coordinator.begin_submission(canonical, invocation_id);
      if (!endpoint)
        return false;
      auto request = tui_request({.plugin_id = plugin_id, .command = max_command, .invocation_id = invocation_id}, "select", ava::tui::TuiPluginUiKind::Select);
      request.title = "Choose";
      request.description = "attributed choice";
      request.options = {{.id = "one", .label = "One", .description = std::nullopt}};
      auto reply = std::async(std::launch::async, [endpoint = *endpoint, request] { return endpoint.present(request, [] { return false; }); });
      bool ever_visible = false;
      auto const deadline = ava::tests::now_plus_seconds(10);
      while (reply.wait_for(std::chrono::milliseconds::zero()) != std::future_status::ready && std::chrono::steady_clock::now() < deadline)
      {
        static_cast<void>(coordinator.poll(false));
        ever_visible = ever_visible || snapshot.plugin_ui_modal.has_value() || snapshot.plugin_ui_dock.has_value();
        if (ever_visible)
          coordinator.cancel_active();
        std::this_thread::yield();
      }
      if (reply.wait_for(std::chrono::milliseconds::zero()) != std::future_status::ready)
        coordinator.cancel_active();
      auto const result = reply.get();
      static_cast<void>(coordinator.poll(false));
      if (ever_visible || result.action != ava::tui::TuiPluginUiReplyKind::Cancel || snapshot.plugin_ui_modal || snapshot.plugin_ui_dock)
        return false;
    }
    return true;
  };

  auto wide_to_narrow_case = [&](std::string const& plugin_id) {
    enum class Trigger
    {
      ArrowThenEnter,
      EnterThenArrow,
      PollThenInput,
    };
    auto const arrow = ava::tui::InputEvent{.key = ava::tui::terminal::Key::ArrowDown, .character = '\0', .text = {}, .mouse_column = 0, .mouse_row = 0};
    auto const enter = ava::tui::InputEvent{.key = ava::tui::terminal::Key::Enter, .character = '\0', .text = {}, .mouse_column = 0, .mouse_row = 0};

    for (std::size_t height = 8; height <= 12; ++height)
    {
      auto exercise = [&](ava::tui::TuiPluginUiKind kind, std::string_view suffix, Trigger trigger) {
        ava::tui::RuntimePresentationState snapshot_presentation(*frontend.frontend(), {});
        auto const& snapshot = snapshot_presentation.screen();
        tui_test_support::TuiEventLoopFixture coordinator_loop(frontend.tui_timeout_handler());
        ava::tui::RuntimePluginUiCoordinator coordinator(coordinator_loop.wakeup(), snapshot_presentation);
        snapshot_presentation.publish_dimensions(160, snapshot.height);
        snapshot_presentation.publish_dimensions(snapshot.width, height);
        auto const invocation_id = "wide_narrow_" + std::to_string(height) + std::string(suffix);
        auto endpoint = coordinator.begin_submission("/plugin run " + plugin_id + " " + max_command + " {}", invocation_id);
        if (!endpoint)
          return false;
        auto request = tui_request({.plugin_id = plugin_id, .command = max_command, .invocation_id = invocation_id}, "modal", kind);
        request.title = "Resize guard";
        request.description = "must cancel invisibly";
        if (kind == ava::tui::TuiPluginUiKind::Select)
          request.options = {{.id = "must-not-select", .label = "Forbidden selection", .description = std::nullopt}};
        auto reply = std::async(std::launch::async, [endpoint = *endpoint, request] { return endpoint.present(request, [] { return false; }); });
        if (!open_plugin_modal(coordinator, snapshot, reply))
        {
          static_cast<void>(reply.get());
          return false;
        }

        snapshot_presentation.publish_dimensions(80, snapshot.height);
        bool invisible = true;
        for (auto const& line : ava::tui::render_composer(snapshot))
          invisible = invisible && strip_sgr(line).find(plugin_id) == std::string::npos;

        bool dispatch_ok = false;
        if (trigger == Trigger::ArrowThenEnter)
        {
          auto const arrow_result = coordinator.handle_input(arrow);
          auto const enter_result = coordinator.handle_input(enter);
          dispatch_ok = arrow_result == ava::tui::TuiPluginUiInputResult::Redraw && enter_result == ava::tui::TuiPluginUiInputResult::Unhandled;
        }
        else if (trigger == Trigger::EnterThenArrow)
        {
          auto const enter_result = coordinator.handle_input(enter);
          auto const arrow_result = coordinator.handle_input(arrow);
          dispatch_ok = enter_result == ava::tui::TuiPluginUiInputResult::Redraw && arrow_result == ava::tui::TuiPluginUiInputResult::Unhandled;
        }
        else
        {
          auto const polled = coordinator.poll(false);
          auto const arrow_result = coordinator.handle_input(arrow);
          auto const enter_result = coordinator.handle_input(enter);
          dispatch_ok =
              polled.changed && arrow_result == ava::tui::TuiPluginUiInputResult::Unhandled && enter_result == ava::tui::TuiPluginUiInputResult::Unhandled;
        }

        auto const ready = reply.wait_for(std::chrono::seconds(1)) == std::future_status::ready;
        if (!ready)
          coordinator.cancel_active();
        auto const result = reply.get();
        return invisible && dispatch_ok && result.action == ava::tui::TuiPluginUiReplyKind::Cancel && result.option_id.empty() && !snapshot.plugin_ui_modal &&
               !snapshot.plugin_ui_dock;
      };

      if (!exercise(ava::tui::TuiPluginUiKind::Select, "_enter", Trigger::EnterThenArrow) ||
          !exercise(ava::tui::TuiPluginUiKind::Confirm, "_arrow", Trigger::ArrowThenEnter) ||
          !exercise(ava::tui::TuiPluginUiKind::Select, "_poll", Trigger::PollThenInput))
      {
        return false;
      }
    }
    return true;
  };

  auto render_wide = [&](std::string const& plugin_id) {
    ava::tui::ComposerSnapshot snapshot;
    snapshot.width = 160;
    snapshot.height = 12;
    snapshot.plugin_ui_modal = ava::tui::TuiPluginUiModalView{.binding = {.plugin_id = plugin_id, .command = max_command, .invocation_id = "wide"},
                                                              .request_id = "select",
                                                              .kind = ava::tui::TuiPluginUiKind::Select,
                                                              .title = "Choose",
                                                              .description = "attributed choice",
                                                              .options = {{.id = "one", .label = "One", .description = std::nullopt}},
                                                              .selected_option = 0};
    std::string visible;
    for (auto const& line : ava::tui::render_composer(snapshot))
      visible += strip_sgr(line) + '\n';
    return visible;
  };

  auto const first_wide = render_wide(first_id);
  auto const second_wide = render_wide(second_id);
  bool const complete_wide_identity = first_wide.find(first_id) != std::string::npos && first_wide.find(max_command) != std::string::npos &&
                                      second_wide.find(second_id) != std::string::npos && second_wide.find(max_command) != std::string::npos;
  ava::tests::expect_all("maximum identities fail closed at narrow widths and render complete distinct identities at sufficient width",
                         {{"first narrow identity", narrow_case(first_id, "narrow_one")},
                          {"second narrow identity", narrow_case(second_id, "narrow_two")},
                          {"wide-to-narrow cancellation", wide_to_narrow_case(first_id)},
                          {"complete wide attribution", complete_wide_identity},
                          {"distinct visible identities", first_wide != second_wide},
                          {"first identity not elided", first_wide.find("…") == std::string::npos},
                          {"second identity not elided", second_wide.find("…") == std::string::npos}});

  ava::tui::ComposerSnapshot dock_snapshot;
  dock_snapshot.width = 160;
  dock_snapshot.height = 12;
  dock_snapshot.plugin_ui_dock = ava::tui::TuiPluginUiDockView{
      .binding = {.plugin_id = first_id, .command = max_command, .invocation_id = "wide_dock"}, .status = "working", .widgets = {}};
  std::string dock_visible;
  for (auto const& line : ava::tui::render_composer(dock_snapshot))
    dock_visible += strip_sgr(line) + '\n';
  expect(dock_visible.find(first_id) != std::string::npos && dock_visible.find(max_command) != std::string::npos &&
             dock_visible.find("Ctrl+C stop") != std::string::npos && dock_visible.find("…") == std::string::npos,
         "sufficient-width dock chrome also renders complete maximum attribution and fixed controls");

  // The queued and the visible case each have their own presentation, coordinator and loop, in their own scope.
  bool enqueued = false;
  bool queued_record_canceled = false;
  bool queued_dock_absent = false;
  bool queued_modal_absent = false;
  {
    ava::tui::RuntimePresentationState queued_snapshot_presentation(*frontend.frontend(), {});
    auto const& queued_snapshot = queued_snapshot_presentation.screen();
    tui_test_support::TuiEventLoopFixture queued_coordinator_loop(frontend.tui_timeout_handler());
    ava::tui::RuntimePluginUiCoordinator queued_coordinator(queued_coordinator_loop.wakeup(), queued_snapshot_presentation);
    queued_snapshot_presentation.publish_dimensions(160, queued_snapshot.height);
    queued_snapshot_presentation.publish_dimensions(queued_snapshot.width, 12);
    auto queued_endpoint = queued_coordinator.begin_submission("/plugin run " + first_id + " " + max_command + " {}", "queued_resize");
    if (!queued_endpoint)
    {
      expect(false, "queued resize fixture arms a presenter endpoint");
      return;
    }
    auto queued_status =
        tui_request({.plugin_id = first_id, .command = max_command, .invocation_id = "queued_resize"}, "queued-status", ava::tui::TuiPluginUiKind::Status);
    queued_status.text = "must not be acknowledged";
    std::mutex enqueue_mutex;
    std::condition_variable enqueued_cv;
    queued_coordinator.set_after_enqueue_for_test([&] {
      std::lock_guard lock(enqueue_mutex);
      enqueued = true;
      enqueued_cv.notify_all();
    });
    auto queued_reply =
        std::async(std::launch::async, [endpoint = *queued_endpoint, queued_status] { return endpoint.present(queued_status, [] { return false; }); });
    auto const queued_deadline = ava::tests::now_plus_seconds(10);
    {
      std::unique_lock lock(enqueue_mutex);
      static_cast<void>(enqueued_cv.wait_until(lock, queued_deadline, [&] { return enqueued; }));
    }
    queued_snapshot_presentation.publish_dimensions(80, queued_snapshot.height);
    while (queued_reply.wait_for(std::chrono::milliseconds::zero()) != std::future_status::ready && std::chrono::steady_clock::now() < queued_deadline)
    {
      static_cast<void>(queued_coordinator.poll(false));
      std::this_thread::yield();
    }
    if (queued_reply.wait_for(std::chrono::milliseconds::zero()) != std::future_status::ready)
      queued_coordinator.cancel_active();
    auto const queued_result = queued_reply.get();
    queued_record_canceled = queued_result.action == ava::tui::TuiPluginUiReplyKind::Cancel;
    queued_dock_absent = !queued_snapshot.plugin_ui_dock;
    queued_modal_absent = !queued_snapshot.plugin_ui_modal;
  }

  bool initial_visible_record_acknowledged = false;
  bool binding_invalidated = false;
  bool future_request_canceled = false;
  bool visible_dock_cleared = false;
  bool visible_modal_cleared = false;
  {
    ava::tui::RuntimePresentationState visible_snapshot_presentation(*frontend.frontend(), {});
    auto const& visible_snapshot = visible_snapshot_presentation.screen();
    tui_test_support::TuiEventLoopFixture visible_coordinator_loop(frontend.tui_timeout_handler());
    ava::tui::RuntimePluginUiCoordinator visible_coordinator(visible_coordinator_loop.wakeup(), visible_snapshot_presentation);
    visible_snapshot_presentation.publish_dimensions(160, visible_snapshot.height);
    visible_snapshot_presentation.publish_dimensions(visible_snapshot.width, 12);
    auto visible_endpoint = visible_coordinator.begin_submission("/plugin run " + first_id + " " + max_command + " {}", "visible_resize");
    if (!visible_endpoint)
    {
      expect(false, "visible resize fixture arms a presenter endpoint");
      return;
    }
    auto visible_widget =
        tui_request({.plugin_id = first_id, .command = max_command, .invocation_id = "visible_resize"}, "visible-widget", ava::tui::TuiPluginUiKind::Widget);
    visible_widget.title = "Wide dock";
    visible_widget.lines = {"visible before resize"};
    auto const visible_result = present_update_and_poll(visible_coordinator, *visible_endpoint, std::move(visible_widget));
    visible_snapshot_presentation.publish_dimensions(80, visible_snapshot.height);
    binding_invalidated = visible_coordinator.cancel_unfittable_surfaces();
    auto after_invalidation = tui_request({.plugin_id = first_id, .command = max_command, .invocation_id = "visible_resize"}, "after-invalidation",
                                          ava::tui::TuiPluginUiKind::Status);
    after_invalidation.text = "must remain canceled";
    auto const invalidated_reply = visible_endpoint->present(after_invalidation, [] { return false; });
    initial_visible_record_acknowledged = visible_result.action == ava::tui::TuiPluginUiReplyKind::Ack;
    future_request_canceled = invalidated_reply.action == ava::tui::TuiPluginUiReplyKind::Cancel;
    visible_dock_cleared = !visible_snapshot.plugin_ui_dock;
    visible_modal_cleared = !visible_snapshot.plugin_ui_modal;
  }

  ava::tests::expect_all("resize invalidates queued and visible docks against stale acknowledgements and future requests",
                         {{"record enqueued", enqueued},
                          {"queued record canceled", queued_record_canceled},
                          {"queued dock absent", queued_dock_absent},
                          {"queued modal absent", queued_modal_absent},
                          {"initial visible record acknowledged", initial_visible_record_acknowledged},
                          {"binding invalidated", binding_invalidated},
                          {"future request canceled", future_request_canceled},
                          {"visible dock cleared", visible_dock_cleared},
                          {"visible modal cleared", visible_modal_cleared}});
}

// Protect submission invalidation against a concurrent producer and TUI poll.
void test_tui_plugin_ui_close_poll_race_does_not_publish_after_invalidation()
{
  tui_test_support::TuiFrontEndFixture snapshot_frontend;
  ava::tui::RuntimePresentationState snapshot_presentation(*snapshot_frontend.frontend(), {});
  auto const& snapshot = snapshot_presentation.screen();
  tui_test_support::TuiEventLoopFixture coordinator_loop(snapshot_frontend.tui_timeout_handler());
  ava::tui::RuntimePluginUiCoordinator coordinator(coordinator_loop.wakeup(), snapshot_presentation);
  snapshot_presentation.publish_dimensions(80, snapshot.height);
  snapshot_presentation.publish_dimensions(snapshot.width, 24);
  auto endpoint = coordinator.begin_submission("/plugin run com.example.ui run {}", "close_race");
  if (!endpoint)
  {
    expect(false, "close/poll race fixture arms a presenter endpoint");
    return;
  }
  auto const binding = ava::tui::TuiPluginUiBinding{.plugin_id = "com.example.ui", .command = "run", .invocation_id = "close_race"};
  auto request = tui_request(binding, "status", ava::tui::TuiPluginUiKind::Status);
  request.text = "must never publish";
  auto reply = std::async(std::launch::async, [endpoint = *endpoint, request] { return endpoint.present(request, [] { return false; }); });

  std::mutex mutex;
  std::condition_variable cv;
  bool swapped_nonempty = false;
  bool release_poll = false;
  auto const deadline = ava::tests::now_plus_seconds(10);
  // Only this thread may poll presentation and cancel its registered TUI timer.
  // The worker borrows the local synchronization until its bounded join, and owns
  // its copied endpoint/binding. It closes transport while poll is paused outside the lock.
  auto closer =
      std::async(std::launch::async, [endpoint = *endpoint, binding, mutex = &mutex, cv = &cv, swapped = &swapped_nonempty, release = &release_poll, deadline] {
        bool observed = false;
        {
          std::unique_lock lock(*mutex);
          observed = cv->wait_until(lock, deadline, [swapped, release] { return *swapped || *release; }) && *swapped;
        }
        if (observed)
          endpoint.close(binding);
        {
          std::lock_guard lock(*mutex);
          *release = true;
        }
        cv->notify_all();
        return observed;
      });
  ava::tui::TuiPluginUiPollResult poll_result;
  while (!swapped_nonempty && std::chrono::steady_clock::now() < deadline)
  {
    // The hook is consumed by this poll on the TUI thread. Even if close regresses,
    // the deadline releases the hook so cleanup cannot wait forever on this gate.
    coordinator.set_after_queue_swap_for_test([mutex = &mutex, cv = &cv, swapped = &swapped_nonempty, release = &release_poll, deadline](std::size_t count) {
      std::unique_lock lock(*mutex);
      *swapped = count != 0;
      cv->notify_all();
      if (*swapped)
        static_cast<void>(cv->wait_until(lock, deadline, [release] { return *release; }));
    });
    poll_result = coordinator.poll(false);
    if (!swapped_nonempty)
      std::this_thread::yield();
  }
  // Stop the closer even on a producer timeout, before destroying its borrowed gate.
  {
    std::lock_guard lock(mutex);
    release_poll = true;
  }
  cv.notify_all();
  if (!ava::tests::require(closer.wait_until(ava::tests::now_plus_seconds(10)) == std::future_status::ready,
                           "close/poll race worker retires before its synchronization state"))
    std::abort();
  bool const close_returned = closer.get();
  if (!close_returned)
    coordinator.cancel_active();
  auto const reply_ready = reply.wait_until(ava::tests::now_plus_seconds(10)) == std::future_status::ready;
  if (!ava::tests::require(reply_ready, "invalidated plugin reply completes before its future is joined"))
    std::abort();
  auto const action = reply.get();
  static_cast<void>(coordinator.poll(false));
  ava::tests::expect_all("close after dequeue but before apply cancels the record without publishing or acknowledging a surface",
                         {{"record dequeued", swapped_nonempty},
                          {"close returned", close_returned},
                          {"reply ready", reply_ready},
                          {"reply canceled", action.action == ava::tui::TuiPluginUiReplyKind::Cancel},
                          {"dock absent", !snapshot.plugin_ui_dock},
                          {"modal absent", !snapshot.plugin_ui_modal},
                          {"poll unchanged", !poll_result.changed}});
}

void test_plugin_ui_centered_modal_insets_and_hit_geometry()
{
  ava::tui::TuiPluginUiModalView view{.binding = {.plugin_id = "com.example.ui", .command = "choose", .invocation_id = "hidden"},
                                      .request_id = "hidden",
                                      .kind = ava::tui::TuiPluginUiKind::Select,
                                      .title = "Choose",
                                      .description = "Select one",
                                      .options = {{.id = "alpha", .label = "Alpha", .description = std::nullopt}},
                                      .selected_option = 0};
  auto const roomy = ava::tui::detail::render_plugin_ui_modal(view, 80, 14);
  auto const narrow = ava::tui::detail::render_plugin_ui_modal(view, 55, 12);
  if (!ava::tests::require(roomy.size() == 14 && narrow.size() == 12, "modal fixtures contain all indexed rows"))
    return;
  auto const roomy_identity = strip_sgr(roomy[1]);
  auto const roomy_option = strip_sgr(roomy[5]);
  auto const narrow_identity = strip_sgr(narrow[0]);
  ava::tests::expect_all("Select modal preserves responsive insets, host attribution, controls and hit geometry",
                         {{"roomy top inset", strip_sgr(roomy.front()) == std::string(80, ' ')},
                          {"roomy bottom inset", strip_sgr(roomy.back()) == std::string(80, ' ')},
                          {"roomy identity left inset", roomy_identity.starts_with("    Plugin ID")},
                          {"roomy identity right inset", roomy_identity.ends_with(std::string(4, ' '))},
                          {"roomy option left inset", roomy_option.starts_with("    › Alpha")},
                          {"roomy option right inset", roomy_option.ends_with(std::string(4, ' '))},
                          {"blank row not selectable", !ava::tui::detail::plugin_ui_option_for_modal_row(view, 0, 80, 14)},
                          {"roomy option hit", ava::tui::detail::plugin_ui_option_for_modal_row(view, 5, 80, 14) == std::size_t{0}},
                          {"narrow identity inset", narrow_identity.starts_with("  Plugin ID") && !narrow_identity.starts_with("    ")},
                          {"narrow identity right inset", narrow_identity.ends_with(std::string(2, ' '))},
                          {"narrow identity visible", strip_sgr(narrow.front()).find("Plugin ID") != std::string::npos},
                          {"narrow controls visible", strip_sgr(narrow.back()).find("Enter select") != std::string::npos},
                          {"narrow option hit", ava::tui::detail::plugin_ui_option_for_modal_row(view, 4, 55, 12) == std::size_t{0}},
                          {"host chrome fits", ava::tui::plugin_ui_host_chrome_fits(view.binding, view.kind, 80, 14)}});

  view.kind = ava::tui::TuiPluginUiKind::Confirm;
  auto const confirm = ava::tui::detail::render_plugin_ui_modal(view, 80, 14);
  if (!ava::tests::require(confirm.size() == 14, "Confirm modal fixture contains all indexed rows"))
    return;
  ava::tests::expect_all("Confirm modal keeps host-owned attribution and controls inside the inset geometry",
                         {{"attribution", strip_sgr(confirm[5]).find("Confirm plugin action") != std::string::npos},
                          {"controls", strip_sgr(confirm[12]).find("Enter confirm · Esc cancel · Ctrl+C stop") != std::string::npos},
                          {"choice hit", ava::tui::detail::plugin_ui_option_for_modal_row(view, 5, 80, 14) == std::size_t{0}}});
}

// S2: even directly supplied view data cannot inject terminal controls through
// plugin attribution, and geometry measures the literal sanitized replacements.
void test_tui_plugin_binding_rendering_sanitizes_before_styles_and_width()
{
  ava::tui::TuiPluginUiBinding binding{.plugin_id = "plugin\x1b[999m", .command = "run\x1b]52;c;unsafe\a", .invocation_id = {}};
  ava::tui::TuiPluginUiDockView dock{};
  dock.binding = binding;
  dock.status = "ready";
  ava::tui::TuiPluginUiModalView modal{};
  modal.binding = binding;
  modal.kind = ava::tui::TuiPluginUiKind::Confirm;
  modal.title = "Confirm";
  for (auto const& lines : {ava::tui::detail::render_plugin_ui_dock(dock, 80, 8), ava::tui::detail::render_plugin_ui_modal(modal, 80, 12)})
  {
    std::string visible;
    std::string raw;
    for (auto const& line : lines)
    {
      visible += strip_sgr(line) + "\n";
      raw += line + "\n";
    }
    expect(visible.find("plugin?[999m") != std::string::npos && visible.find("run?]52;c;unsafe?") != std::string::npos,
           "dock and modal show sanitized plugin attribution literally");
    expect(raw.find("\x1b[999m") == std::string::npos && raw.find("\x1b]52;") == std::string::npos && raw.find('\a') == std::string::npos,
           "untrusted plugin attribution emits no SGR or OSC sequence while trusted renderer styles remain intact");
  }
  binding.plugin_id = std::string(50, 'i') + "\x1b[12345678901234567890m";
  binding.command = "choose";
  for (auto kind : {ava::tui::TuiPluginUiKind::Status, ava::tui::TuiPluginUiKind::Confirm})
    expect(!ava::tui::plugin_ui_host_chrome_fits(binding, kind, 80, 12), "sanitized escape text cannot pass attribution width admission as invisible styling");
}

// S2: bounded modal rendering preserves attribution while neutralizing untrusted title controls.
void test_tui_plugin_ui_renderer_is_bounded_sanitized_and_host_owned()
{
  tui_test_support::TuiFrontEndFixture frontend;
  ava::tui::ComposerSnapshot snapshot;
  snapshot.width = 80;
  snapshot.plugin_ui_modal =
      ava::tui::TuiPluginUiModalView{.binding = {.plugin_id = "com.example.ui", .command = "choose", .invocation_id = "HIDDEN_INVOCATION"},
                                     .request_id = "HIDDEN_REQUEST",
                                     .kind = ava::tui::TuiPluginUiKind::Select,
                                     .title = "Choose\x1b[31m safely",
                                     .description = "description",
                                     .options = {{.id = "HIDDEN_OPTION_A", .label = "Alpha", .description = std::nullopt},
                                                 {.id = "HIDDEN_OPTION_B", .label = "Beta", .description = std::string("second")}},
                                     .selected_option = 1};
  bool bounded = true;
  std::string visible;
  std::string raw;
  for (std::size_t height = 8; height <= 12; ++height)
  {
    snapshot.height = height;
    auto const frame = ava::tui::render_composer(snapshot);
    bounded = bounded && frame.size() == height;
    if (height == 12)
    {
      for (auto const& line : frame)
      {
        visible += strip_sgr(line) + "\n";
        raw += line + "\n";
      }
    }
  }
  ava::tests::expect_all("8-12-row renderer bounds and host chrome: \n" + visible,
                         {{"bounded", bounded},
                          {"title sanitized", visible.find("Choose?[31m safely") != std::string::npos},
                          {"title cannot emit controls", raw.find("Choose\x1b[31m safely") == std::string::npos},
                          {"plugin identity", visible.find("com.example.ui") != std::string::npos},
                          {"command", visible.find("choose") != std::string::npos},
                          {"first option", visible.find("Alpha") != std::string::npos},
                          {"second option", visible.find("Beta") != std::string::npos},
                          {"option ids hidden", visible.find("HIDDEN_OPTION") == std::string::npos},
                          {"request id hidden", visible.find("HIDDEN_REQUEST") == std::string::npos},
                          {"invocation id hidden", visible.find("HIDDEN_INVOCATION") == std::string::npos},
                          {"select control", visible.find("Enter select") != std::string::npos},
                          {"cancel control", visible.find("Esc cancel") != std::string::npos},
                          {"stop control", visible.find("Ctrl+C stop") != std::string::npos}});
}

}  // namespace

void run_plugin_ui_tests()
{
  ava::tests::HermeticTestEnvironment environment("plugin-ui-tests-");
  test_plugin_ui_manifest_capabilities_are_independent();
  test_plugin_ui_protocol_happy_paths_and_actions();
  test_plugin_ui_protocol_exact_limits();
  test_plugin_ui_protocol_rejects_terminal_controls_and_malformed_input();
  test_plugin_ui_protocol_state_limits_and_duplicates();
  test_plugin_runner_command_ui_happy_path();
  test_plugin_runner_rejects_unauthorized_or_invalid_ui_safely();
  test_non_command_runner_paths_cannot_present_ui();
  test_plugin_runner_ui_handler_failure_cancel_and_child_exit_cleanup();
  test_plugin_runner_ui_authority_alone_can_raise_command_timeout();
  test_plugin_runner_ui_inactivity_timeout_stops_a_silent_plugin();
  test_plugin_runner_ui_answer_restarts_the_inactivity_period();
  test_plugin_ui_capability_claim_binding_and_lifecycle();
  test_plugin_ui_capability_factory_validation_and_runtime_loss();
  test_plugin_ui_capability_active_runtime_loss_unblocks_presenter();
  test_plugin_ui_permission_mapping_and_headless_denial();
  test_app_direct_command_claims_ui_and_caches_permission_once();
  test_app_ui_permission_deny_and_exact_binding_fail_closed();
  test_external_disable_revokes_active_ui_command();
  test_command_request_defaults_without_ui_authority();
  test_tui_plugin_ui_coordinator_ordering_limits_and_lifecycle();
  test_tui_plugin_ui_modal_input_conflict_and_cancel();
  test_tui_plugin_ui_attribution_fit_policy();
  test_tui_plugin_ui_close_poll_race_does_not_publish_after_invalidation();
  test_plugin_ui_centered_modal_insets_and_hit_geometry();
  test_tui_plugin_ui_renderer_is_bounded_sanitized_and_host_owned();
  test_tui_plugin_binding_rendering_sanitizes_before_styles_and_width();
}

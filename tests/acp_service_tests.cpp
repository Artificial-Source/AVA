#include "sys.h"
#include "tests/acp_test_declarations.h"
#include "tests/support/acp_test_support.h"
#include "tests/support/app_runtime_support.h"
#include "tests/support/fake_transport.h"
#include "tests/support/process_test_support.h"
#include "tests/support/session_test_support.h"
#include "tests/support/test_harness.h"
#include "tests/support/test_timeout.h"
#include "ava/http/transport.h"
#include "ava/app/acp/service.h"
#include "ava/app/runtime_credentials.h"
#include "ava/app/subagent_delivery_manager.h"
#include "ava/config/model_config.h"
#include "ava/session/attachments.h"
#include "ava/session/record.h"
#include "ava/session/session_metadata.h"
#include "ava/session/session_store.h"
#include "ava/provider/provider.h"
#include "ava/provider/registry.h"
#include "ava/core/error.h"
#include "ava/core/ids.h"
#include "ava/core/json.h"
#include "ava/core/path.h"
#include "ava/core/result.h"
#include "ava/core/runtime_outcome.h"
#include "ava/core/thread.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <expected>
#include <filesystem>
#include <fstream>
#include <future>
#include <ios>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace std::chrono_literals;
using ava::app::acp::JsonRpcId;
using namespace acp_test;
namespace runtime = ava::app::runtime;

namespace ava::app::acp {

struct AcpSessionRegistryTestAccess
{
  static std::size_t retained_snapshot_bytes(AcpSessionRegistry const& registry)
  {
    std::lock_guard lock(registry.mutex_);
    return registry.list_snapshot_bytes_;
  }
};

}  // namespace ava::app::acp

void test_acp_service_gating_reinitialize_and_negotiation()
{
  using namespace ava::app::acp;
  AgentService service("1.0.0");
  Request before{.id = std::int64_t(1), .method = "session/new", .params_json = std::string("{}")};
  auto preinit = service.handle_request(before, {});
  expect(!preinit && preinit.error().code == -32600, "ACP service rejects methods before initialize");

  Request initialize{.id = std::int64_t(2), .method = "initialize", .params_json = std::string(R"({"protocolVersion":99})")};
  auto initialized = service.handle_request(initialize, {});
  expect(initialized && initialized->find("\"protocolVersion\":1") != std::string::npos && initialized->find("\"loadSession\":false") != std::string::npos &&
             initialized->find("\"image\":true") != std::string::npos && service.initialized(),
         "ACP M4 initializes successfully with the immutable truthful capability matrix");
  auto again = service.handle_request(initialize, {});
  expect(!again && again.error().code == -32600, "ACP initialize remains single-shot");
  auto unknown = service.handle_request(Request{.id = std::int64_t(3), .method = "unknown", .params_json = std::string("{}")}, {});
  expect(!unknown && unknown.error().code == -32601, "ACP initialized service returns method-not-found for unadvertised operations");
  for (auto const& raw : {
           std::string(R"({"_meta":1,"_meta":2})"),
           std::string(kMaxRecordBytes, ' ') + "{}",
           std::string(R"({"_meta":)") + std::string(kMaxNestingDepth, '[') + "0" + std::string(kMaxNestingDepth, ']') + "}",
       })
  {
    auto rejected = service.handle_request(Request{.id = std::int64_t(4), .method = "session/list", .params_json = raw}, {});
    expect(!rejected && rejected.error().code == -32602, "direct service params decoding enforces ACP bytes, depth and duplicate keys");
  }
}

void test_acp_service_mutating_request_terminal_commits()
{
  using namespace ava::app::acp;
  auto root_owner = ScopedTestDirectory::create_unique(temp_root(), "acp-service-commit-");
  auto const root = root_owner.path();
  auto const workspace = root / "workspace";
  std::filesystem::create_directories(workspace);
  configure_acp_test_model(root);
  auto const paths = ava::tests::app_test_paths(root);

  AgentServiceOptions options;
  options.agent_version = "1";
  options.launch_root = ava::core::normalized_absolute_path(workspace);
  options.paths = paths;
  std::set<std::int64_t> canceled_ids{1, 2, 4, 6};
  ScopedAgentService fixture(std::move(root_owner), options);
  auto& service = fixture.service;
  service.bind_request_terminal_committer([&canceled_ids](JsonRpcId const& id) {
    auto const* value = std::get_if<std::int64_t>(&id);
    return value == nullptr || !canceled_ids.contains(*value);
  });

  auto canceled_initialize = service.handle_request(initialize_request(1), {});
  expect(!canceled_initialize && canceled_initialize.error().code == -32800 && !service.initialized(),
         "cancellation before initialize commit leaves the service uninitialized");
  auto initialized = service.handle_request(initialize_request(10), {});
  expect(initialized && service.initialized(), "a committed initialize publishes the validated initialized state");

  auto omitted_list = service.handle_request(Request{.id = std::int64_t(11), .method = "session/list", .params_json = std::nullopt}, {});
  auto null_list = service.handle_request(Request{.id = std::int64_t(12), .method = "session/list", .params_json = std::string("null")}, {});
  expect(omitted_list && null_list, "session/list treats omitted and null params as the pinned empty object");
  auto omitted_new = service.handle_request(Request{.id = std::int64_t(13), .method = "session/new", .params_json = std::nullopt}, {});
  auto null_new = service.handle_request(Request{.id = std::int64_t(14), .method = "session/new", .params_json = std::string("null")}, {});
  expect(!omitted_new && omitted_new.error().code == -32602 && !null_new && null_new.error().code == -32602,
         "required-parameter methods still reject omitted and null params at method level");

  auto canceled_new = service.handle_request(
      Request{.id = std::int64_t(2), .method = "session/new", .params_json = std::string("{\"cwd\":\"") + workspace.string() + "\",\"mcpServers\":[]}"}, {});
  auto sessions_after_cancel = ava::session::SessionStore::list_sessions(workspace, paths.sessions_dir);
  expect(!canceled_new && canceled_new.error().code == -32800 && sessions_after_cancel && sessions_after_cancel->empty(),
         "cancellation before session/new commit creates no persistent or registry session");

  auto created = service.handle_request(
      Request{.id = std::int64_t(3), .method = "session/new", .params_json = std::string("{\"cwd\":\"") + workspace.string() + "\",\"mcpServers\":[]}"}, {});
  auto session_id = created ? ava::core::json::string_field(*created, "sessionId") : std::nullopt;
  expect(session_id.has_value(), "a committed session/new performs the registry mutation and returns its session id");
  if (session_id)
  {
    auto canceled_close = service.handle_request(
        Request{.id = std::int64_t(4), .method = "session/close", .params_json = std::string("{\"sessionId\":\"") + *session_id + "\"}"}, {});
    auto committed_close = service.handle_request(
        Request{.id = std::int64_t(5), .method = "session/close", .params_json = std::string("{\"sessionId\":\"") + *session_id + "\"}"}, {});
    expect(!canceled_close && canceled_close.error().code == -32800 && committed_close,
           "a canceled close leaves the host active and a committed close removes it");

    auto canceled_resume = service.handle_request(
        Request{.id = std::int64_t(6),
                .method = "session/resume",
                .params_json = std::string("{\"sessionId\":\"") + *session_id + "\",\"cwd\":\"" + workspace.string() + "\",\"mcpServers\":[]}"},
        {});
    auto committed_resume = service.handle_request(
        Request{.id = std::int64_t(7),
                .method = "session/resume",
                .params_json = std::string("{\"sessionId\":\"") + *session_id + "\",\"cwd\":\"" + workspace.string() + "\",\"mcpServers\":[]}"},
        {});
    expect(!canceled_resume && canceled_resume.error().code == -32800 && committed_resume,
           "a canceled resume inserts no host and a committed resume remains available");
    static_cast<void>(service.handle_request(
        Request{.id = std::int64_t(8), .method = "session/close", .params_json = std::string("{\"sessionId\":\"") + *session_id + "\"}"}, {}));
  }

  service.shutdown();
}

void test_acp_session_request_schema_defaults_and_invalid_item_skipping()
{
  using namespace ava::app::acp;
  auto root_owner = ScopedTestDirectory::create_unique(temp_root(), "acp-schema-defaults-");
  auto const root = root_owner.path();
  auto const workspace = root / "workspace";
  std::filesystem::create_directories(workspace);
  configure_acp_test_model(root);
  auto const paths = ava::tests::app_test_paths(root);

  AgentServiceOptions options;
  options.agent_version = "1";
  options.launch_root = ava::core::normalized_absolute_path(workspace);
  options.paths = paths;
  ScopedAgentService fixture(std::move(root_owner), options);
  auto& service = fixture.service;
  if (!ava::tests::require(fixture.initialize().has_value(), "ACP schema fixture initializes"))
    return;

  auto create = [&](std::int64_t id, std::string fields) {
    return service.handle_request(
        Request{.id = id, .method = "session/new", .params_json = std::string("{\"cwd\":\"") + workspace.string() + "\"" + std::move(fields) + "}"}, {});
  };
  auto missing_mcp = create(2, R"(,"_meta":[])");
  auto malformed_collections = create(3, R"(,"additionalDirectories":7,"mcpServers":{})");
  auto invalid_items = create(4, R"(,"additionalDirectories":[7,{},null],"mcpServers":[7,{"name":4},{"name":"bad","command":"relative","args":[],"env":[]}])");
  std::string many_invalid_items = R"(,"mcpServers":[)";
  for (std::size_t index = 0; index < kMaxConnectionSessions; ++index)
  {
    if (index != 0)
      many_invalid_items.push_back(',');
    many_invalid_items += "null";
  }
  many_invalid_items += "]";
  auto skipped_before_bound = create(5, std::move(many_invalid_items));
  auto valid_directory = create(6, R"(,"additionalDirectories":["/other"],"mcpServers":[])");
  auto valid_http = create(7, R"(,"mcpServers":[{"type":"http","name":"remote","url":"https://example.test/mcp","headers":[]}])");

  std::vector<std::string> created_ids;
  for (auto const* result : {&missing_mcp, &malformed_collections, &invalid_items, &skipped_before_bound})
    if (*result)
      if (auto id = ava::core::json::string_field(**result, "sessionId"))
        created_ids.push_back(std::move(*id));
  expect(
      created_ids.size() == 4 && !valid_directory && valid_directory.error().message.find("additionalDirectories") != std::string::npos && !valid_http &&
          valid_http.error().message.find("implicit ACP stdio") != std::string::npos,
      "ACP applies field-local defaults and invalid-item skipping before count bounds or rejection of normalized valid unsupported roots and MCP transports");

  for (auto const& id : created_ids)
    static_cast<void>(
        service.handle_request(Request{.id = std::int64_t(20), .method = "session/close", .params_json = std::string("{\"sessionId\":\"") + id + "\"}"}, {}));
  service.shutdown();
}

void test_acp_retained_resume_validates_cwd_and_limits()
{
  using namespace ava::app::acp;
  auto root_owner = ScopedTestDirectory::create_unique(temp_root(), "acp-retained-contract-");
  auto const root = root_owner.path();
  auto const workspace = root / "workspace";
  auto const nested = workspace / "nested";
  std::filesystem::create_directories(nested);
  configure_acp_test_model(root);
  auto coordinator = ava::agent::SubagentCoordinator::create();
  if (!ava::tests::require(coordinator.has_value(), "ACP retained fixture creates coordinator"))
    return;
  auto manager = ava::app::SubagentDeliveryManager::create({.coordinator = *coordinator, .max_retained_parents = 1});
  if (!ava::tests::require(manager.has_value(), "ACP retained fixture creates one-parent manager"))
    return;
  runtime::OpenContext context;
  context.paths = ava::tests::app_test_paths(root);
  context.subagent_delivery_manager = *manager;
  context.subagent_coordinator = *coordinator;
  auto original = runtime::Session::open_at(context, workspace, nested);
  if (!ava::tests::require(original.has_value(), "ACP retained fixture opens original nested session"))
    return;
  auto const id = runtime::session_ts::rat(*original)->store.options_r()->session_id;
  auto controller = runtime::session_ts::rat(*original)->run_controller();
  struct PendingJob
  {
    std::mutex mutex;
    std::condition_variable_any changed;
  };
  auto pending = std::make_shared<PendingJob>();
  auto job =
      (*coordinator)
          ->start_background(
              id, {.title = "retained ACP job", .child_session_id = "child_acp_retained"}, [pending](ava::agent::BackgroundJobContext const& job_context) {
                std::unique_lock lock(pending->mutex);
                pending->changed.wait(lock, job_context.stop_token, [] { return false; });
                return ava::agent::BackgroundJobCompletion{.state = ava::agent::BackgroundJobState::Canceled, .final_text = {}, .stop_reason = "canceled"};
              });
  expect(job.has_value(), "ACP retained fixture keeps a live child without revoking it on close");
  std::string body;
  auto factory = recording_bundle_factory(&body);
  auto bundle = factory(*original, {}, "retained setup");
  if (!ava::tests::require(bundle.has_value(), "ACP retained setup creates fake provider bundle"))
  {
    (*manager)->shutdown();
    return;
  }
  auto run = ava::app::run_prompt(*original, "retain parent for live child", *bundle->provider, *bundle->transport, bundle->options);
  expect(run.has_value(), "real ordinary prompt publishes the retained ACP parent");

  bool observed_bound_policy = false;
  AgentServiceOptions options;
  options.agent_version = "1";
  options.launch_root = ava::core::normalized_absolute_path(workspace);
  options.paths = context.paths;
  options.open_context.subagent_delivery_manager = *manager;
  options.provider_bundle_factory = [&](runtime::session_ts const& session, runtime::RunOptions run_options, std::string_view label) {
    {
      SCOPED_CRITICAL_AREA_CR(session_r, session);
      auto authority = session_r->read_authority_1();
      auto const limits = session_r->session_read_limits();
      observed_bound_policy = authority && authority->read_limits().max_file_bytes == kAcpSessionReadLimits.max_file_bytes &&
                              authority->read_limits().max_line_bytes == kAcpSessionReadLimits.max_line_bytes &&
                              authority->read_limits().max_entries == kAcpSessionReadLimits.max_entries &&
                              limits.max_file_bytes == kAcpSessionReadLimits.max_file_bytes && limits.max_line_bytes == kAcpSessionReadLimits.max_line_bytes &&
                              limits.max_entries == kAcpSessionReadLimits.max_entries && session_r->run_controller() == controller;
    }
    return factory(session, std::move(run_options), label);
  };
  ScopedAgentService fixture(std::move(root_owner), options);
  auto& service = fixture.service;
  service.bind_update_sender([](std::string_view, std::string_view) -> ava::core::VoidResult { return {}; });
  expect(service.handle_request(initialize_request(), {}).has_value(), "ACP retained service initializes");
  auto resume = [&](std::filesystem::path const& cwd) {
    return service.handle_request(Request{.id = std::int64_t(2),
                                          .method = "session/resume",
                                          .params_json = std::string("{\"sessionId\":\"") + id + "\",\"cwd\":\"" + cwd.string() + "\",\"mcpServers\":[]}"},
                                  {});
  };
  auto wrong_cwd = resume(workspace);
  expect(!wrong_cwd && wrong_cwd.error().code == -32602 && wrong_cwd.error().message.find("persisted session cwd") != std::string::npos,
         "ACP session/resume rejects retained persisted-cwd mismatch before registry publication");
  auto matching = resume(nested);
  expect(matching.has_value(), "ACP session/resume attaches the same retained lease after failed cwd validation");
  if (matching)
  {
    auto prompted =
        service.handle_request(Request{.id = std::int64_t(3),
                                       .method = "session/prompt",
                                       .params_json = std::string("{\"sessionId\":\"") + id + "\",\"prompt\":[{\"type\":\"text\",\"text\":\"resumed\"}]}"},
                               {});
    expect(prompted && observed_bound_policy, "ACP retained prompt uses the supplied bound authority and matching invocation limits");
    auto closed =
        service.handle_request(Request{.id = std::int64_t(4), .method = "session/close", .params_json = std::string("{\"sessionId\":\"") + id + "\"}"}, {});
    expect(closed.has_value(), "ACP retained host closes without revoking its live child");
  }
  if (job)
  {
    auto snapshot = (*coordinator)->snapshot(id, job->job.identity.job_id);
    expect(snapshot && snapshot->job.execution != ava::agent::SubagentExecutionState::Canceled, "ACP close preserves the original live child");
  }
  // Divide just over the file limit across enough real messages to leave
  // room for JSONL framing below the shared hard line ceiling.
  constexpr auto chunks = kAcpSessionReadLimits.max_file_bytes / kAcpSessionReadLimits.max_line_bytes + 1;
  auto const data = "{\"text\":\"" + std::string(kAcpSessionReadLimits.max_file_bytes / chunks + 1, 'x') + "\"}";
  bool appended_all = true;
  for (std::size_t index = 0; index < chunks; ++index)
  {
    auto appended = controller->append(ava::session::SessionEntry{.id = "acp-retained-growth-" + std::to_string(index),
                                                                  .parent_id = "",
                                                                  .type = ava::session::EntryType::UserMessage,
                                                                  .timestamp = ava::session::now_timestamp(),
                                                                  .data_json = data});
    appended_all = appended_all && appended.has_value();
    if (!appended)
      break;
  }
  expect(appended_all, "ACP retained fixture exceeds total bytes through the original append owner");
  auto too_large = resume(nested);
  expect(!too_large && too_large.error().message.find("session file exceeds bounded read limit") != std::string::npos,
         "ACP session/resume enforces bounded history on a retained parent");
  auto still_available = runtime::Session::open_at(context, workspace, nested, {.requested_session_id = id, .expected_original_cwd = nested});
  expect(still_available && runtime::session_ts::rat(*still_available)->run_controller() == controller,
         "failed ACP bounded validation preserves the exact original lease and controller for an unrestricted invocation");
  service.shutdown();
  (*manager)->shutdown();
}

void test_acp_prompt_close_cycles_release_parents()
{
  using namespace ava::app::acp;
  auto root_owner = ScopedTestDirectory::create_unique(temp_root(), "acp-parent-cycles-");
  auto const root = root_owner.path();
  auto const workspace = root / "workspace";
  std::filesystem::create_directories(workspace);
  configure_acp_test_model(root);
  auto coordinator = ava::agent::SubagentCoordinator::create();
  if (!ava::tests::require(coordinator.has_value(), "ACP parent cycles create a coordinator"))
    return;
  auto manager = ava::app::SubagentDeliveryManager::create({.coordinator = *coordinator, .max_retained_parents = 1});
  if (!ava::tests::require(manager.has_value(), "ACP parent cycles create a bounded manager"))
    return;
  std::string body;
  AgentServiceOptions options;
  options.agent_version = "1";
  options.launch_root = ava::core::normalized_absolute_path(workspace);
  options.paths = ava::tests::app_test_paths(root);
  options.open_context.subagent_delivery_manager = *manager;
  options.provider_bundle_factory = recording_bundle_factory(&body);
  ScopedAgentService fixture(std::move(root_owner), options);
  auto& service = fixture.service;
  service.bind_update_sender([](std::string_view, std::string_view) -> ava::core::VoidResult { return {}; });
  expect(service.handle_request(initialize_request(), {}).has_value(), "ACP parent cycles initialize");
  for (int cycle = 0; cycle != 4; ++cycle)
  {
    auto created = service.handle_request(
        Request{.id = std::int64_t(2), .method = "session/new", .params_json = std::string("{\"cwd\":\"") + workspace.string() + "\",\"mcpServers\":[]}"}, {});
    auto id = created ? ava::core::json::string_field(*created, "sessionId") : std::nullopt;
    expect(id.has_value(), "ACP cycle creates a distinct session beyond manager capacity");
    if (!id)
      break;
    auto prompted =
        service.handle_request(Request{.id = std::int64_t(3),
                                       .method = "session/prompt",
                                       .params_json = std::string("{\"sessionId\":\"") + *id + "\",\"prompt\":[{\"type\":\"text\",\"text\":\"cycle\"}]}"},
                               {});
    expect(prompted.has_value(), "ACP cycle prompt is not blocked by earlier unused parents");
    auto closed =
        service.handle_request(Request{.id = std::int64_t(4), .method = "session/close", .params_json = std::string("{\"sessionId\":\"") + *id + "\"}"}, {});
    expect(closed.has_value(), "ACP cycle closes normally");
    bool found = true;
    auto retained = (*manager)->retained_session(*id, workspace, found, {.exact_session_id = true});
    expect(!found && !retained, "ACP close leaves no unused parent capsule");
  }
  // Close must also release a retained attachment that never enters another
  // prompt. Seed via the real capsule publication API, then use only the ACP
  // service's resume/close path (no test-side detach or release).
  for (int cycle = 0; cycle != 2; ++cycle)
  {
    auto context = options.open_context;
    context.paths = options.paths;
    auto source = runtime::Session::open_at(context, workspace, workspace);
    expect(source.has_value(), "ACP close-only fixture opens a parent");
    if (!source)
      break;
    auto published = (*manager)->refresh_parent(*source, {});
    expect(published.has_value(), "ACP close-only fixture publishes within the one-parent cap");
    auto const id = runtime::session_ts::rat(*source)->store.options_r()->session_id;
    auto resumed =
        service.handle_request(Request{.id = std::int64_t(5),
                                       .method = "session/resume",
                                       .params_json = std::string("{\"sessionId\":\"") + id + "\",\"cwd\":\"" + workspace.string() + "\",\"mcpServers\":[]}"},
                               {});
    expect(resumed.has_value(), "ACP close-only path attaches retained parent without a prompt");
    auto closed =
        service.handle_request(Request{.id = std::int64_t(6), .method = "session/close", .params_json = std::string("{\"sessionId\":\"") + id + "\"}"}, {});
    expect(closed.has_value(), "ACP close releases a retained attachment without running another prompt");
    bool found = true;
    auto retained = (*manager)->retained_session(id, workspace, found, {.exact_session_id = true});
    expect(!found && !retained, "ACP close alone releases the exact unused retained capsule");
  }
  service.shutdown();
}

void test_acp_session_capacity_is_reserved_before_persistence()
{
  using namespace ava::app::acp;
  auto root_owner = ScopedTestDirectory::create_unique(temp_root(), "acp-session-capacity-");
  auto const root = root_owner.path();
  auto const workspace = root / "workspace";
  std::filesystem::create_directories(workspace);
  configure_acp_test_model(root);
  auto const paths = ava::tests::app_test_paths(root);

  AgentServiceOptions options;
  options.agent_version = "1";
  options.launch_root = ava::core::normalized_absolute_path(workspace);
  options.paths = paths;
  ScopedAgentService fixture(std::move(root_owner), options);
  auto& service = fixture.service;
  if (!ava::tests::require(fixture.initialize().has_value(), "ACP capacity fixture initializes"))
    return;

  std::vector<std::string> session_ids;
  for (std::size_t index = 0; index < kMaxConnectionSessions; ++index)
  {
    auto created = service.handle_request(Request{.id = static_cast<std::int64_t>(index + 2),
                                                  .method = "session/new",
                                                  .params_json = std::string("{\"cwd\":\"") + workspace.string() + "\",\"mcpServers\":[]}"},
                                          {});
    if (created)
      if (auto id = ava::core::json::string_field(*created, "sessionId"))
        session_ids.push_back(std::move(*id));
  }
  auto rejected = service.handle_request(
      Request{.id = std::int64_t(100), .method = "session/new", .params_json = std::string("{\"cwd\":\"") + workspace.string() + "\",\"mcpServers\":[]}"}, {});
  auto persisted = ava::session::SessionStore::list_sessions(workspace, paths.sessions_dir);
  expect(session_ids.size() == kMaxConnectionSessions && !rejected && rejected.error().message.find("session limit") != std::string::npos && persisted &&
             persisted->size() == kMaxConnectionSessions,
         "ACP reserves connection capacity before session/new creates durable state and leaves no inaccessible overflow session");

  for (auto const& id : session_ids)
    static_cast<void>(
        service.handle_request(Request{.id = std::int64_t(200), .method = "session/close", .params_json = std::string("{\"sessionId\":\"") + id + "\"}"}, {}));
  service.shutdown();
}

void test_acp_startup_model_is_pinned_across_config_mutation()
{
  using namespace ava::app::acp;
  auto root_owner = ScopedTestDirectory::create_unique(temp_root(), "acp-model-pin-");
  auto const root = root_owner.path();
  auto const workspace = root / "workspace";
  std::filesystem::create_directories(workspace);
  configure_acp_test_model(root);
  auto const paths = ava::tests::app_test_paths(root);

  std::string request_body;
  std::vector<ava::config::ModelInfo> observed_models;
  auto base_factory = recording_bundle_factory(&request_body);
  AgentServiceOptions options;
  options.agent_version = "1";
  options.launch_root = ava::core::normalized_absolute_path(workspace);
  options.paths = paths;
  options.provider_bundle_factory = [&observed_models, base_factory](ava::app::runtime::session_ts const& unlocked_session,
                                                                     ava::app::runtime::RunOptions run_options, std::string_view label) mutable {
    observed_models.push_back(ava::app::runtime::session_ts::crat(unlocked_session)->model_selection_r()->model);
    return base_factory(unlocked_session, std::move(run_options), label);
  };
  ScopedAgentService fixture(std::move(root_owner), options);
  auto& service = fixture.service;
  service.bind_update_sender([](std::string_view, std::string_view) -> ava::core::VoidResult { return {}; });
  auto initialized = service.handle_request(initialize_request(), {});
  expect(initialized && initialized->find(R"("image":false)") != std::string::npos, "ACP initialize advertises capability from the startup model snapshot");

  ava::tests::write_test_file(
      paths.models_file,
      R"({"default_provider":"moonshot","default_model":"mutated-image","models":[{"provider":"moonshot","id":"mutated-image","name":"Mutated","family":"fake","supports_tools":false,"supports_streaming":false,"input_modalities":["text","image"],"output_modalities":["text"]}]})");
  auto created = service.handle_request(
      Request{.id = std::int64_t(2), .method = "session/new", .params_json = std::string("{\"cwd\":\"") + workspace.string() + "\",\"mcpServers\":[]}"}, {});
  auto session_id = created ? ava::core::json::string_field(*created, "sessionId") : std::nullopt;
  if (!ava::tests::require(session_id.has_value(), "ACP creates a session after model config mutation"))
    return;
  auto prompted =
      service.handle_request(Request{.id = std::int64_t(3),
                                     .method = "session/prompt",
                                     .params_json = std::string("{\"sessionId\":\"") + *session_id + "\",\"prompt\":[{\"type\":\"text\",\"text\":\"pin\"}]}"},
                             {});
  expect(prompted && observed_models.size() == 1 && observed_models.front().provider_id == "moonshot" && observed_models.front().model_id == "acp-test" &&
             std::ranges::find(observed_models.front().input_modalities, "image") == observed_models.front().input_modalities.end(),
         "ACP session/new uses the exact startup model despite later config edits");

  static_cast<void>(service.handle_request(
      Request{.id = std::int64_t(4), .method = "session/close", .params_json = std::string("{\"sessionId\":\"") + *session_id + "\"}"}, {}));
  auto resumed = service.handle_request(
      Request{.id = std::int64_t(5),
              .method = "session/resume",
              .params_json = std::string("{\"sessionId\":\"") + *session_id + "\",\"cwd\":\"" + workspace.string() + "\",\"mcpServers\":[]}"},
      {});
  auto resumed_prompt = service.handle_request(
      Request{.id = std::int64_t(6),
              .method = "session/prompt",
              .params_json = std::string("{\"sessionId\":\"") + *session_id + "\",\"prompt\":[{\"type\":\"text\",\"text\":\"resume\"}]}"},
      {});
  expect(resumed && resumed_prompt && observed_models.size() == 2 && observed_models.back().model_id == "acp-test" &&
             std::ranges::find(observed_models.back().input_modalities, "image") == observed_models.back().input_modalities.end(),
         "ACP session/resume keeps the same immutable startup model and capabilities");

  auto invalid_root_owner = ScopedTestDirectory::create_unique(temp_root(), "acp-model-unresolved-");
  auto const invalid_root = invalid_root_owner.path();
  std::filesystem::create_directories(invalid_root / "workspace");
  auto invalid_paths = ava::tests::app_test_paths(invalid_root);
  std::filesystem::create_directories(invalid_paths.ava_config_dir);
  ava::tests::write_test_file(invalid_paths.models_file, R"({"default_provider":"missing","default_model":"missing"})");
  AgentServiceOptions invalid_options;
  invalid_options.agent_version = "1";
  invalid_options.launch_root = ava::core::normalized_absolute_path(invalid_root / "workspace");
  invalid_options.paths = invalid_paths;
  AgentService invalid_service(invalid_options);
  auto unresolved = invalid_service.handle_request(initialize_request(), {});
  expect(!unresolved && unresolved.error().message.find("cannot be resolved exactly") != std::string::npos &&
             unresolved.error().message.find("restart ava --acp") != std::string::npos && !invalid_service.initialized(),
         "ACP initialize fails actionably when the startup provider/model cannot resolve");

  ava::tests::write_test_file(
      invalid_paths.models_file,
      R"({"default_provider":"synthetic","default_model":"declared","models":[{"provider":"synthetic","id":"declared","name":"Declared","family":"fake","supports_tools":false,"supports_streaming":false,"input_modalities":["text"],"output_modalities":["text"]}]})");
  AgentService unknown_provider_service(invalid_options);
  auto unknown_provider = unknown_provider_service.handle_request(initialize_request(), {});
  expect(!unknown_provider && unknown_provider.error().message.find("startup provider is not registered") != std::string::npos &&
             unknown_provider.error().message.find("provider: synthetic") != std::string::npos && !unknown_provider_service.initialized(),
         "ACP rejects a declared startup model whose provider is unavailable");

  std::string synthetic_body;
  auto synthetic_options = invalid_options;
  synthetic_options.provider_bundle_factory = recording_bundle_factory(&synthetic_body);
  AgentService synthetic_provider_service(std::move(synthetic_options));
  auto synthetic_initialized = synthetic_provider_service.handle_request(initialize_request(), {});
  expect(synthetic_initialized && synthetic_provider_service.initialized(),
         "ACP custom provider bundle factories may supply synthetic declared providers for tests and embeddings");
}

void test_acp_resume_projects_history_for_pinned_startup_model()
{
  using namespace ava::app::acp;
  auto root_owner = ScopedTestDirectory::create_unique(temp_root(), "acp-resume-model-history-");
  auto const root = root_owner.path();
  auto const workspace = root / "workspace";
  std::filesystem::create_directories(workspace);
  auto const paths = ava::tests::app_test_paths(root);
  std::filesystem::create_directories(paths.ava_config_dir);
  ava::tests::write_test_file(
      paths.models_file,
      R"({"default_provider":"moonshot","default_model":"image-model","models":[{"provider":"moonshot","id":"image-model","name":"Image","family":"fake","supports_tools":false,"supports_streaming":false,"input_modalities":["text","image"],"output_modalities":["text"]}]})");

  std::string image_body;
  AgentServiceOptions image_options;
  image_options.agent_version = "1";
  image_options.launch_root = ava::core::normalized_absolute_path(workspace);
  image_options.paths = paths;
  image_options.provider_bundle_factory = recording_bundle_factory(&image_body);
  ScopedAgentService image_fixture(std::move(root_owner), image_options);
  auto& image_service = image_fixture.service;
  image_service.bind_update_sender([](std::string_view, std::string_view) -> ava::core::VoidResult { return {}; });
  if (!ava::tests::require(image_fixture.initialize().has_value(), "ACP image-history fixture initializes"))
    return;
  auto created = image_service.handle_request(
      Request{.id = std::int64_t(2), .method = "session/new", .params_json = std::string("{\"cwd\":\"") + workspace.string() + "\",\"mcpServers\":[]}"}, {});
  auto session_id = created ? ava::core::json::string_field(*created, "sessionId") : std::nullopt;
  RequestResult prompted;
  if (session_id)
  {
    prompted =
        image_service.handle_request(Request{.id = std::int64_t(3),
                                             .method = "session/prompt",
                                             .params_json = std::string("{\"sessionId\":\"") + *session_id +
                                                            "\",\"prompt\":[{\"type\":\"image\",\"data\":\"iVBORw0KGgo=\",\"mimeType\":\"image/png\"}]}"},
                                     {});
    static_cast<void>(image_service.handle_request(
        Request{.id = std::int64_t(4), .method = "session/close", .params_json = std::string("{\"sessionId\":\"") + *session_id + "\"}"}, {}));
  }
  image_service.shutdown();
  expect(session_id && prompted, "ACP image-capable fixture persists compatible image history before restart");

  ava::tests::write_test_file(
      paths.models_file,
      R"({"default_provider":"moonshot","default_model":"text-model","models":[{"provider":"moonshot","id":"text-model","name":"Text","family":"fake","supports_tools":false,"supports_streaming":false,"input_modalities":["text"],"output_modalities":["text"]}]})");
  std::string text_body;
  AgentServiceOptions text_options = image_options;
  text_options.provider_bundle_factory = recording_bundle_factory(&text_body);
  AgentService text_service(std::move(text_options));
  text_service.bind_update_sender([](std::string_view, std::string_view) -> ava::core::VoidResult { return {}; });
  if (!ava::tests::require(text_service.handle_request(initialize_request(), {}).has_value(), "ACP text-only restart fixture initializes"))
    return;
  RequestResult resumed;
  if (session_id)
    resumed = text_service.handle_request(
        Request{.id = std::int64_t(5),
                .method = "session/resume",
                .params_json = std::string("{\"sessionId\":\"") + *session_id + "\",\"cwd\":\"" + workspace.string() + "\",\"mcpServers\":[]}"},
        {});
  RequestResult resumed_prompt;
  if (session_id && resumed)
  {
    resumed_prompt = text_service.handle_request(
        Request{.id = std::int64_t(6),
                .method = "session/prompt",
                .params_json = std::string("{\"sessionId\":\"") + *session_id + "\",\"prompt\":[{\"type\":\"text\",\"text\":\"continue without images\"}]}"},
        {});
  }
  expect(session_id && resumed, "ACP resume accepts image history under the immutable text-only startup model");
  expect(static_cast<bool>(resumed_prompt), "ACP resumed text-only session accepts a subsequent prompt");
  expect(text_body.find("historical image omitted: mime=image/png bytes=8") != std::string::npos && text_body.find("data:image/png") == std::string::npos &&
             text_body.find("attachments/") == std::string::npos,
         "ACP resumed request uses a non-identifying historical image placeholder");
  text_service.shutdown();
}

void test_acp_session_lifecycle_real_prompt_and_provider_ownership()
{
  using namespace ava::app::acp;
  auto root_owner = ScopedTestDirectory::create_unique(temp_root(), "acp-m3-test-");
  auto const root = root_owner.path();
  auto workspace = root / "workspace";
  auto nested = workspace / "nested";
  std::filesystem::create_directories(nested);
  auto paths = ava::tests::app_test_paths(root);
  std::filesystem::create_directories(paths.ava_config_dir);
  ava::tests::write_test_file(
      paths.models_file,
      R"({"default_provider":"moonshot","default_model":"acp-test","models":[{"provider":"moonshot","id":"acp-test","name":"ACP Test","family":"fake","supports_tools":false,"supports_streaming":false,"input_modalities":["text"],"output_modalities":["text"]}]})");

  std::atomic_size_t bundle_count = 0;
  std::atomic_size_t update_count = 0;
  std::atomic_bool first_received = false;
  std::atomic_bool second_received = false;
  std::promise<void> first_started;
  std::promise<void> second_finished;
  ava::app::RuntimeProviderRunBundleFactory factory = [&](runtime::session_ts const& unlocked_session, runtime::RunOptions options,
                                                          std::string_view) -> ava::core::Result<ava::app::RuntimeProviderRunBundle> {
    auto const source_id = runtime::session_ts::crat(unlocked_session)->store.options_r()->session_id;
    if (++bundle_count == 1)
    {
      // Keep the first prompt active until the second has returned its terminal result.
      first_started.set_value();
      if (second_finished.get_future().wait_until(ava::tests::now_plus_seconds(2)) != std::future_status::ready)
        return std::unexpected(ava::core::Error(ava::core::ErrorCategory::Provider, "second ACP prompt did not finish independently"));
    }
    auto transport = std::make_unique<ava::tests::FakeTransport>(std::vector<ava::http::HttpResponse>{acp_text_response("owned response " + source_id)});
    options.access_token = "fake-test-key";
    options.stream = false;
    std::unique_ptr<ava::http::Transport> auth_transport = std::make_unique<ava::tests::FakeTransport>(std::vector<ava::http::HttpResponse>{});
    std::unique_ptr<ava::http::Transport> run_transport = std::move(transport);
    auto created_provider = ava::provider::builtin_provider_registry().create("moonshot");
    if (!created_provider)
      return std::unexpected(std::move(created_provider.error()));
    std::unique_ptr<ava::provider::Provider> provider = std::move(*created_provider);
    return ava::app::RuntimeProviderRunBundle{
        .provider = std::move(provider), .transport = std::move(run_transport), .auth_transport = std::move(auth_transport), .options = std::move(options)};
  };

  AgentServiceOptions options;
  options.agent_version = "1.0.0";
  options.launch_root = ava::core::normalized_absolute_path(workspace);
  options.paths = paths;
  options.provider_bundle_factory = std::move(factory);
  ScopedAgentService fixture(std::move(root_owner), options);
  auto& service = fixture.service;

  auto initialized = service.handle_request(Request{.id = std::int64_t(1), .method = "initialize", .params_json = std::string(R"({"protocolVersion":1})")}, {});
  expect(initialized && initialized->find(R"("image":false)") != std::string::npos && initialized->find(R"("loadSession":false)") != std::string::npos,
         "ACP M4 test service derives text-only startup capabilities from its effective default model");
  auto first = service.handle_request(
      Request{.id = std::int64_t(2), .method = "session/new", .params_json = std::string("{\"cwd\":\"") + workspace.string() + "\",\"mcpServers\":[]}"}, {});
  auto second = service.handle_request(
      Request{.id = std::int64_t(3), .method = "session/new", .params_json = std::string("{\"cwd\":\"") + nested.string() + "\",\"mcpServers\":[]}"}, {});
  auto first_id = first ? ava::core::json::string_field(*first, "sessionId") : std::nullopt;
  auto second_id = second ? ava::core::json::string_field(*second, "sessionId") : std::nullopt;
  expect(first_id && second_id && *first_id != *second_id, "ACP connection creates independent session ids");
  if (first_id && second_id)
  {
    service.bind_update_sender([&](std::string_view session_id, std::string_view update) -> ava::core::VoidResult {
      ++update_count;
      auto content = ava::core::json::object_field(update, "content");
      if (ava::core::json::string_field(update, "sessionUpdate") == "agent_message_chunk" && content &&
          ava::core::json::string_field(*content, "type") == "text")
      {
        auto text = ava::core::json::string_field(*content, "text");
        if (session_id == *first_id && text == "owned response " + *first_id)
          first_received = true;
        if (session_id == *second_id && text == "owned response " + *second_id)
          second_received = true;
      }
      return {};
    });
    auto image_prompt =
        service.handle_request(Request{.id = std::int64_t(30),
                                       .method = "session/prompt",
                                       .params_json = std::string("{\"sessionId\":\"") + *first_id +
                                                      "\",\"prompt\":[{\"type\":\"image\",\"data\":\"iVBORw0KGgo=\",\"mimeType\":\"image/png\"}]}"},
                               {});
    auto image_store = ava::session::SessionStore::open(workspace, *first_id, paths.sessions_dir);
    bool const attachment_storage_absent = image_store && !std::filesystem::exists(ava::session::attachment_storage_root(*image_store));
    expect(!image_prompt && image_prompt.error().code == -32602 && bundle_count == 0 && attachment_storage_absent,
           "ACP rejects image content for a text-only session before provider setup or attachment import");

    auto prompt_params = [](std::string const& id, std::string_view text) {
      return std::string("{\"sessionId\":\"") + id + "\",\"prompt\":[{\"type\":\"text\",\"text\":\"" + std::string(text) + "\"}]}";
    };
    auto first_run = ava::core::make_async("acp_first_prompt", [&] {
      auto result = service.handle_request(Request{.id = std::int64_t(4), .method = "session/prompt", .params_json = prompt_params(*first_id, "one")}, {});
      return std::pair{std::move(result), first_received.load()};
    });
    if (!ava::tests::require(first_started.get_future().wait_until(ava::tests::now_plus_seconds(2)) == std::future_status::ready,
                             "first ACP prompt reaches provider setup before the second starts"))
    {
      second_finished.set_value();
      return;
    }
    auto second_prompt =
        service.handle_request(Request{.id = std::int64_t(5), .method = "session/prompt", .params_json = prompt_params(*second_id, "two")}, {});
    expect(second_received && update_count == 1, "second ACP session alone receives its assistant response before its prompt returns");
    second_finished.set_value();
    auto [first_prompt, first_on_time] = first_run.get();
    expect(first_on_time, "first ACP session receives its own assistant response before its prompt returns");
    auto prompt_detail = first_prompt ? *first_prompt : first_prompt.error().message;
    prompt_detail += " / ";
    prompt_detail += (second_prompt ? *second_prompt : second_prompt.error().message);
    expect(first_prompt && second_prompt && *first_prompt == R"({"stopReason":"end_turn"})" && *second_prompt == R"({"stopReason":"end_turn"})",
           "ACP text prompts execute through the real runtime backend: " + prompt_detail);
  }
  expect(bundle_count == 2, "each ACP prompt run creates its own provider transport bundle");
  expect(update_count == 2, "ACP emits one final text update per non-streaming prompt without duplication");

  service.shutdown();
}

void test_acp_exact_identity_persisted_cwd_and_restart()
{
  using namespace ava::app::acp;
  auto root_owner = ScopedTestDirectory::create_unique(temp_root(), "acp-identity-");
  auto const root = root_owner.path();
  auto workspace = root / "workspace";
  auto nested = workspace / "nested";
  std::filesystem::create_directories(nested);
  configure_acp_test_model(root);
  auto paths = ava::tests::app_test_paths(root);

  AgentServiceOptions options;
  options.agent_version = "1";
  options.launch_root = ava::core::normalized_absolute_path(workspace);
  options.paths = paths;
  ScopedAgentService fixture(std::move(root_owner), options);
  auto& first = fixture.service;
  expect(first.handle_request(initialize_request(), {}).has_value(), "ACP cwd test initializes first host");
  auto created = first.handle_request(
      Request{.id = std::int64_t(2), .method = "session/new", .params_json = std::string("{\"cwd\":\"") + nested.string() + "\",\"mcpServers\":[]}"}, {});
  auto id = created ? ava::core::json::string_field(*created, "sessionId") : std::nullopt;
  if (!ava::tests::require(id.has_value(), "ACP cwd test creates a nested-cwd session"))
    return;
  auto listed = first.handle_request(Request{.id = std::int64_t(3), .method = "session/list", .params_json = std::string("{}")}, {});
  expect(listed && listed->find(nested.string()) != std::string::npos, "session/list reports persisted original cwd rather than launch root");
  expect(first.handle_request(Request{.id = std::int64_t(4), .method = "session/close", .params_json = std::string("{\"sessionId\":\"") + *id + "\"}"}, {})
             .has_value(),
         "ACP cwd test closes first host");
  first.shutdown();

  auto store = ava::session::SessionStore::open(options.launch_root, *id, paths.sessions_dir);
  auto summary = store ? store->inspect_bounded(kAcpSessionReadLimits) : ava::core::Result<ava::session::SessionSummary>(std::unexpected(store.error()));
  expect(summary && summary->original_cwd == nested, "canonical original cwd persists in protocol-neutral session metadata");

  AgentService second(options);
  static_cast<void>(second.handle_request(initialize_request(), {}));
  auto prefix = id->substr(0, id->size() - 2);
  auto load = second.handle_request(Request{.id = std::int64_t(5), .method = "session/load", .params_json = std::string("{}")}, {});
  expect(!load && load.error().code == -32601, "ACP rejects unadvertised session/load rather than returning partial rich history");
  auto prefix_resume = second.handle_request(Request{.id = std::int64_t(50),
                                                     .method = "session/resume",
                                                     .params_json = std::string("{\"sessionId\":\"") + prefix + "\",\"cwd\":\"" + nested.string() + "\"}"},
                                             {});
  expect(!prefix_resume && prefix_resume.error().code == -32002, "ACP exact resume lookup rejects a unique CLI-style id prefix without scanning");
  auto mismatch = second.handle_request(Request{.id = std::int64_t(6),
                                                .method = "session/resume",
                                                .params_json = std::string("{\"sessionId\":\"") + *id + "\",\"cwd\":\"" + workspace.string() + "\"}"},
                                        {});
  expect(!mismatch && mismatch.error().code == -32602, "ACP load/resume rejects client-selected cwd drift after restart");
  auto resumed = second.handle_request(
      Request{
          .id = std::int64_t(7), .method = "session/resume", .params_json = std::string("{\"sessionId\":\"") + *id + "\",\"cwd\":\"" + nested.string() + "\"}"},
      {});
  expect(resumed.has_value(), "ACP resumes exact id when requested cwd matches persisted cwd");
  second.shutdown();

  auto const oversized_path = store->session_path();
  std::string const oversized_bytes(kAcpSessionReadLimits.max_file_bytes + 1, 'x');
  ava::tests::write_test_file(oversized_path, oversized_bytes);
  AgentService bounded(options);
  static_cast<void>(bounded.handle_request(initialize_request(), {}));
  auto oversized_resume = bounded.handle_request(
      Request{
          .id = std::int64_t(8), .method = "session/resume", .params_json = std::string("{\"sessionId\":\"") + *id + "\",\"cwd\":\"" + nested.string() + "\"}"},
      {});
  bounded.shutdown();
  std::ifstream oversized_file(oversized_path, std::ios::binary);
  std::array<char, 64 * 1024> block;
  std::string_view remaining = oversized_bytes;
  while (!remaining.empty())
  {
    auto const count = std::min(remaining.size(), block.size());
    if (!oversized_file.read(block.data(), static_cast<std::streamsize>(count)) || std::string_view(block.data(), count) != remaining.substr(0, count))
      break;
    remaining.remove_prefix(count);
  }
  bool const unchanged = remaining.empty() && oversized_file.peek() == std::char_traits<char>::eof() && !oversized_file.bad();
  auto const status = std::filesystem::symlink_status(oversized_path);
  bool quarantine_exists = false;
  auto const quarantine_prefix = oversized_path.filename().string() + ".torn-tail.";
  std::error_code quarantine_iter_error;
  for (std::filesystem::directory_iterator iterator(oversized_path.parent_path(), quarantine_iter_error), end; !quarantine_iter_error && iterator != end;
       iterator.increment(quarantine_iter_error))
  {
    quarantine_exists = quarantine_exists || iterator->path().filename().string().starts_with(quarantine_prefix);
  }
  ava::tests::expect_all("ACP session/resume passes bounded recovery limits and rejects an oversized file unchanged without quarantine",
                         {{"resume rejected", !oversized_resume},
                          {"all bytes unchanged", unchanged},
                          {"private file", std::filesystem::is_regular_file(status) &&
                                               status.permissions() == (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write)},
                          {"no quarantine", !quarantine_iter_error && !quarantine_exists}});
}

void test_acp_cross_process_lease_and_bounded_streaming()
{
  if (auto const* path = std::getenv("AVA_ACP_LEASE_CHILD_PATH"))
  {
    auto contested = ava::session::SessionLease::acquire(path);
    expect(!contested && contested.error().category() == ava::core::ErrorCategory::Session,
           "session lease reports ownership contention in an independently executed AVA test process");
    return;
  }
  auto root_owner = ScopedTestDirectory::create_unique(temp_root(), "acp-lease-");
  auto const root = root_owner.path();
  auto workspace = root / "workspace";
  std::filesystem::create_directories(workspace);
  auto store = ava::session::SessionStore::create(workspace, root / "sessions");
  if (!ava::tests::require(store.has_value(), "lease test creates store"))
    return;
  if (!ava::tests::require(append_session_entry_for_test(*store, ava::session::SessionEntry{.id = ava::core::make_id("entry"),
                                                                                            .parent_id = "",
                                                                                            .type = ava::session::EntryType::SessionStart,
                                                                                            .timestamp = ava::session::now_timestamp(),
                                                                                            .data_json = "{}"})
                               .has_value(),
                           "lease fixture persists its session-start record"))
    return;
  auto lease = ava::session::SessionLease::acquire(store->session_path());
  if (!ava::tests::require(lease.has_value(), "lease fixture acquires its first exclusive owner"))
    return;
  auto same_process = ava::session::SessionLease::acquire(store->session_path());
  expect(!same_process && same_process.error().category() == ava::core::ErrorCategory::Session,
         "session lease classifies a second owner in the same process as ownership contention");
  std::vector<std::string> child_environment;
  for (auto entry = ::environ; *entry != nullptr; ++entry)
    if (!std::string_view(*entry).starts_with("AVA_ACP_LEASE_CHILD_PATH="))
      child_environment.emplace_back(*entry);
  child_environment.push_back("AVA_ACP_LEASE_CHILD_PATH=" + store->session_path().string());
  std::vector<char*> environment;
  for (auto& entry : child_environment)
    environment.push_back(entry.data());
  environment.push_back(nullptr);
  char executable[] = "/proc/self/exe";
  char suite[] = "acp";
  char group[] = "history";
  char* arguments[] = {executable, suite, group, nullptr};
  pid_t child = -1;
  int const spawned = posix_spawn(&child, executable, nullptr, nullptr, arguments, environment.data());
  if (!ava::tests::require(spawned == 0, "lease fixture executes an independent test process: spawn errno=" + std::to_string(spawned)))
    return;
  ava::tests::ScopedChild child_owner(child);
  auto const status = child_owner.wait_until(ava::tests::now_plus_seconds(5));
  expect(status && WIFEXITED(*status) && WEXITSTATUS(*status) == 0, "session lease excludes a second AVA process for the host lifetime");

  if (lease)
  {
    static_cast<void>(store->append(*lease, ava::session::SessionEntry{.id = ava::core::make_id("entry"),
                                                                       .parent_id = "",
                                                                       .type = ava::session::EntryType::UserMessage,
                                                                       .timestamp = ava::session::now_timestamp(),
                                                                       .data_json = "{\"text\":\"0123456789abcdef\"}"}));
  }
  auto bounded = store->load_bounded(ava::session::SessionReadLimits{.max_file_bytes = 32, .max_line_bytes = 32, .max_entries = 2});
  expect(!bounded && bounded.error().message().find("bounded") != std::string::npos,
         "bounded streaming session open rejects an oversized transcript without unbounded allocation");
  auto recovered = store->load_bounded(ava::session::SessionReadLimits{.max_file_bytes = 4096, .max_line_bytes = 2048, .max_entries = 8});
  expect(recovered && recovered->size() == 2, "bounded session reader recovers on a later request with valid budgets");
}

void test_acp_session_list_pagination_and_snapshot_bounds()
{
  using namespace ava::app::acp;
  auto root_owner = ScopedTestDirectory::create_unique(temp_root(), "acp-pagination-");
  auto const root = root_owner.path();
  auto workspace = root / "workspace";
  std::filesystem::create_directories(workspace);
  configure_acp_test_model(root);
  auto paths = ava::tests::app_test_paths(root);
  auto append_listing_record = [&](std::filesystem::path const& bucket, std::string timestamp, std::string data) {
    auto store = ava::session::SessionStore::create(bucket, paths.sessions_dir);
    if (!ava::tests::require(store.has_value(), "pagination fixture creates a fresh session"))
      return false;
    auto lease = ava::session::SessionLease::create_and_acquire(store->session_path());
    return lease && store->append(*lease, ava::session::SessionEntry{.id = ava::core::make_id("entry"),
                                                                     .parent_id = "",
                                                                     .type = ava::session::EntryType::SessionStart,
                                                                     .timestamp = std::move(timestamp),
                                                                     .data_json = std::move(data)});
  };
  auto const workspace_metadata = "{\"original_cwd\":\"" + ava::core::json::escape(workspace.string()) + "\"}";
  for (int index = 0; index < 55; ++index)
  {
    auto timestamp = "2026-07-12T12:" + std::to_string(index / 10) + std::to_string(index % 10) + ":00Z";
    if (!ava::tests::require(append_listing_record(workspace, std::move(timestamp), workspace_metadata),
                             "pagination fixture persists session metadata " + std::to_string(index)))
      return;
  }
  AgentServiceOptions options;
  options.agent_version = "1";
  options.launch_root = ava::core::normalized_absolute_path(workspace);
  options.paths = paths;
  ScopedAgentService fixture(std::move(root_owner), options);
  auto& service = fixture.service;
  if (!ava::tests::require(fixture.initialize().has_value(), "ACP pagination fixture initializes"))
    return;
  auto first_page = service.handle_request(Request{.id = std::int64_t(2), .method = "session/list", .params_json = std::string("{}")}, {});
  auto const first_items = first_page ? ava::core::json::objects_in_array_field(*first_page, "sessions") : std::vector<std::string>{};
  auto cursor = first_page ? ava::core::json::string_field(*first_page, "nextCursor").value_or("") : "";
  if (!ava::tests::require(first_page && first_items.size() == kSessionListPageSize && !cursor.empty() && first_page->size() < kMaxRecordBytes,
                           "session/list returns a bounded first page and pinned-schema nextCursor"))
    return;
  auto const nested = workspace / "nested";
  std::filesystem::create_directory(nested);
  auto nested_store = ava::session::SessionStore::create(workspace, paths.sessions_dir);
  if (!ava::tests::require(nested_store.has_value(), "cwd-filter fixture creates a distinct nested-cwd session"))
    return;
  if (!ava::tests::require(
          append_session_entry_for_test(*nested_store,
                                        ava::session::SessionEntry{.id = "nested-start",
                                                                   .parent_id = "",
                                                                   .type = ava::session::EntryType::SessionStart,
                                                                   .timestamp = ava::session::now_timestamp(),
                                                                   .data_json = "{\"original_cwd\":\"" + ava::core::json::escape(nested.string()) + "\"}"})
              .has_value(),
          "cwd-filter fixture persists the distinct cwd"))
    return;
  auto wrong_cwd =
      service.handle_request(Request{.id = std::int64_t(20),
                                     .method = "session/list",
                                     .params_json = "{\"cursor\":\"" + cursor + "\",\"cwd\":\"" + ava::core::json::escape(nested.string()) + "\"}"},
                             {});
  expect(!wrong_cwd && wrong_cwd.error().code == -32602, "session/list rejects cursor/cwd mismatch without consuming the snapshot");
  auto second_page =
      service.handle_request(Request{.id = std::int64_t(3), .method = "session/list", .params_json = std::string("{\"cursor\":\"") + cursor + "\"}"}, {});
  auto const second_items = second_page ? ava::core::json::objects_in_array_field(*second_page, "sessions") : std::vector<std::string>{};
  expect(second_page && second_items.size() == 5 && !ava::core::json::string_field(*second_page, "nextCursor"),
         "session/list cursor yields a stable bounded remainder page");
  auto reused = service.handle_request(Request{.id = std::int64_t(21), .method = "session/list", .params_json = "{\"cursor\":\"" + cursor + "\"}"}, {});
  expect(!reused && reused.error().code == -32602, "session/list invalidates a cursor after its final page is consumed");
  auto filtered = service.handle_request(
      Request{.id = std::int64_t(22), .method = "session/list", .params_json = "{\"cwd\":\"" + ava::core::json::escape(nested.string()) + "\"}"}, {});
  auto const filtered_items = filtered ? ava::core::json::objects_in_array_field(*filtered, "sessions") : std::vector<std::string>{};
  ava::tests::expect_all("session/list positively filters by the persisted original cwd",
                         {{"one matching session", filtered_items.size() == 1},
                          {"exact matching identity",
                           filtered_items.size() == 1 && ava::core::json::string_field(filtered_items.front(), "sessionId") == nested_store->options_r()->session_id},
                          {"reported cwd", filtered_items.size() == 1 && ava::core::json::string_field(filtered_items.front(), "cwd") == nested.string()},
                          {"no continuation", filtered && !ava::core::json::string_field(*filtered, "nextCursor")}});
  auto invalid_cursor =
      service.handle_request(Request{.id = std::int64_t(4), .method = "session/list", .params_json = std::string(R"({"cursor":"v2:forged"})")}, {});
  expect(!invalid_cursor && invalid_cursor.error().code == -32602, "session/list rejects forged or unsupported cursor state");

  std::deque<std::string> retained_cursors;
  for (std::size_t index = 0; index <= kMaxSessionListSnapshots; ++index)
  {
    auto listed = service.handle_request(Request{.id = std::int64_t(100), .method = "session/list", .params_json = std::string("{}")}, {});
    auto token = listed ? ava::core::json::string_field(*listed, "nextCursor") : std::nullopt;
    if (!ava::tests::require(token.has_value(), "count-eviction fixture creates cursor " + std::to_string(index)))
      return;
    retained_cursors.push_back(std::move(*token));
  }
  auto read_cursor = [](AgentService& host, std::string const& token) {
    return host.handle_request(Request{.id = std::int64_t(200), .method = "session/list", .params_json = "{\"cursor\":\"" + token + "\"}"}, {});
  };
  auto consume_oldest = [&] {
    auto result = read_cursor(service, retained_cursors.front());
    retained_cursors.pop_front();
    return result;
  };
  auto evicted = consume_oldest();
  auto oldest_retained = consume_oldest();
  auto newest = read_cursor(service, retained_cursors.back());
  retained_cursors.pop_back();
  ava::tests::expect_all("session/list count capacity evicts the oldest snapshot only", {{"oldest evicted", !evicted && evicted.error().code == -32602},
                                                                                         {"next-oldest retained", oldest_retained.has_value()},
                                                                                         {"newest retained", newest.has_value()}});

  // Materialize one snapshot with the production budget and use the exact
  // allocator-dependent byte charge the registry recorded for it.
  std::size_t snapshot_bytes;
  {
    AcpSessionOptions list_options;
    list_options.launch_root = options.launch_root;
    list_options.paths = paths;
    AcpSessionRegistry registry(std::move(list_options));
    auto listed = registry.list_json(std::nullopt, std::nullopt);
    if (!ava::tests::require(listed && ava::core::json::string_field(*listed, "nextCursor"), "production snapshot budget accepts the small fixture"))
      return;
    snapshot_bytes = AcpSessionRegistryTestAccess::retained_snapshot_bytes(registry);
  }
  if (!ava::tests::require(snapshot_bytes > 0, "one materialized continuation has a nonzero retained byte charge"))
    return;

  auto pinned = pin_agent_service_model(options);
  if (!ava::tests::require(pinned.has_value(), "snapshot-budget fixture resolves the configured model"))
    return;
  auto at_budget = [&](std::size_t bytes) {
    auto budget_options = *pinned;
    budget_options.max_session_list_snapshot_bytes = bytes;
    AgentService budget_service(std::move(budget_options));
    auto initialized = budget_service.handle_request(initialize_request(), {});
    if (!ava::tests::require(initialized.has_value(), "snapshot-budget fixture initializes"))
      return initialized;
    return budget_service.handle_request(Request{.id = std::int64_t(2), .method = "session/list", .params_json = std::string("{}")}, {});
  };
  auto const zero_budget = at_budget(0);
  auto const one_byte_short = at_budget(snapshot_bytes - 1);
  auto const exact_budget = at_budget(snapshot_bytes);
  ava::tests::expect_all(
      "session/list enforces the exact retained snapshot byte threshold",
      {{"zero budget rejects a nonempty continuation", !zero_budget && zero_budget.error().code == -32603},
       {"one byte short rejects retention", !one_byte_short && one_byte_short.error().code == -32603 &&
                                                one_byte_short.error().message.find("snapshot exceeds retained byte budget") != std::string::npos},
       {"exact budget retains the continuation", exact_budget && ava::core::json::string_field(*exact_budget, "nextCursor")}});
  pinned->max_session_list_snapshot_bytes = 2 * snapshot_bytes;
  AgentService byte_service(std::move(*pinned));
  if (!ava::tests::require(byte_service.handle_request(initialize_request(), {}).has_value(), "aggregate-byte fixture initializes"))
    return;
  std::vector<std::string> byte_cursors;
  for (int index = 0; index < 3; ++index)
  {
    auto listed = byte_service.handle_request(Request{.id = std::int64_t(2), .method = "session/list", .params_json = std::string("{}")}, {});
    auto token = listed ? ava::core::json::string_field(*listed, "nextCursor") : std::nullopt;
    if (!ava::tests::require(token.has_value(), "aggregate-byte fixture creates cursor " + std::to_string(index)))
      return;
    byte_cursors.push_back(std::move(*token));
  }
  auto byte_evicted = read_cursor(byte_service, byte_cursors[0]);
  auto byte_retained = read_cursor(byte_service, byte_cursors[1]);
  auto byte_newest = read_cursor(byte_service, byte_cursors[2]);
  ava::tests::expect_all("a third snapshot exceeds the two-snapshot byte budget before count capacity",
                         {{"oldest evicted", !byte_evicted && byte_evicted.error().code == -32602},
                          {"second snapshot retained at exact aggregate budget", byte_retained.has_value()},
                          {"newest retained", byte_newest.has_value()}});

  auto const oversized_metadata = "{\"original_cwd\":\"/" + std::string(kMaxSessionListResultBytes, 'x') + "\"}";
  if (!ava::tests::require(append_listing_record(workspace, "2000-01-01T00:00:00Z", oversized_metadata),
                           "oversized continuation fixture persists a bounded session record"))
    return;
  auto oversized_snapshot = byte_service.handle_request(Request{.id = std::int64_t(300), .method = "session/list", .params_json = "{}"}, {});
  expect(!oversized_snapshot && oversized_snapshot.error().code == -32603 &&
             oversized_snapshot.error().message.find("snapshot exceeds retained byte budget") != std::string::npos,
         "one snapshot with an oversized continuation exceeds the retained byte budget for two small snapshots");
  auto check_failed_continuation = [&]() {
    auto initial = service.handle_request(Request{.id = std::int64_t(300), .method = "session/list", .params_json = "{}"}, {});
    auto token = initial ? ava::core::json::string_field(*initial, "nextCursor") : std::nullopt;
    if (!ava::tests::require(token.has_value(), "oversized continuation starts with a valid first page"))
      return std::string{};
    for (int attempt = 0; attempt < 2; ++attempt)
    {
      auto rejected = read_cursor(service, *token);
      expect(!rejected && rejected.error().message.find("page exceeds bounded result size") != std::string::npos,
             "failed continuation serialization budget neither advances nor erases its cursor");
    }
    return std::move(*token);
  };
  auto const final_cursor = check_failed_continuation();  // Failure on a final page must not erase it.
  for (std::size_t index = 0; index < kSessionListPageSize; ++index)
    if (!ava::tests::require(append_listing_record(workspace, "1900-01-01T00:00:00Z", "{}"), "middle-page fixture appends an older session"))
      return;
  auto const protected_cursor = check_failed_continuation();  // Failure with more pages must not advance it.
  if (final_cursor.empty() || protected_cursor.empty())
    return;
  if (!ava::tests::require(append_listing_record(workspace, "2030-01-01T00:00:00Z", oversized_metadata), "first-page failure fixture is persisted"))
    return;

  // The count test consumed two final pages. The two failed continuations
  // above refill those slots on the same service. At capacity, even one
  // premature eviction would lose the oldest still-readable cursor.
  for (int attempt = 0; attempt < 2; ++attempt)
  {
    auto rejected = service.handle_request(Request{.id = std::int64_t(301), .method = "session/list", .params_json = "{}"}, {});
    expect(!rejected && rejected.error().message.find("page exceeds bounded result size") != std::string::npos,
           "an oversized first page is rejected before publishing a cursor");
  }
  for (auto const& token : retained_cursors)
    expect(read_cursor(service, token).has_value(), "rejected first pages at capacity preserve every count-test snapshot, including the oldest");
  for (auto const* token : {&final_cursor, &protected_cursor})
  {
    auto still_retained = read_cursor(service, *token);
    expect(!still_retained && still_retained.error().message.find("page exceeds bounded result size") != std::string::npos,
           "rejected first pages leave both the final and middle continuation retryable");
  }

  auto const invalid_utf8_root = root / (std::string("invalid-utf8-") + static_cast<char>(0xff));
  std::filesystem::create_directories(invalid_utf8_root);
  for (std::size_t index = 0; index < kSessionListPageSize; ++index)
    if (!ava::tests::require(append_listing_record(invalid_utf8_root, "2026-01-01T00:00:00Z", workspace_metadata),
                             "UTF-8 continuation fixture persists a safe first page"))
      return;
  if (!ava::tests::require(append_listing_record(invalid_utf8_root, "2000-01-01T00:00:00Z", "{}"), "UTF-8 continuation uses legacy cwd fallback"))
    return;
  AcpSessionOptions invalid_options;
  invalid_options.launch_root = invalid_utf8_root;
  invalid_options.paths = paths;
  AcpSessionRegistry invalid_registry(std::move(invalid_options));
  auto initial_utf8 = invalid_registry.list_json(std::nullopt, std::nullopt);
  auto utf8_cursor = initial_utf8 ? ava::core::json::string_field(*initial_utf8, "nextCursor") : std::nullopt;
  if (ava::tests::require(utf8_cursor.has_value(), "UTF-8 failure fixture publishes the safe first page"))
  {
    for (int attempt = 0; attempt < 2; ++attempt)
    {
      auto rejected = invalid_registry.list_json(std::nullopt, utf8_cursor);
      expect(!rejected && rejected.error().message().find("invalid UTF-8") != std::string::npos,
             "strict serialization exceptions are contained and leave the final-page cursor reusable");
    }
  }

  service.shutdown();
}

void test_acp_idle_cancel_and_literal_file_safety()
{
  using namespace ava::app::acp;
  std::string request_body;
  AgentServiceOptions options;
  options.agent_version = "1";
  options.provider_bundle_factory = recording_bundle_factory(&request_body);
  ScopedAgentService fixture("acp-literal-file-safety-", options);
  auto& service = fixture.service;
  auto const& workspace = fixture.workspace;
  std::size_t update_count = 0;
  service.bind_update_sender([&update_count](std::string_view, std::string_view) -> ava::core::VoidResult {
    ++update_count;
    return {};
  });
  if (!ava::tests::require(fixture.initialize().has_value(), "ACP literal-file fixture initializes"))
    return;
  auto secret = workspace / "secret.txt";
  ava::tests::write_test_file(secret, "MUST_NOT_ENTER_PROVIDER_CONTEXT");
  auto created = service.handle_request(
      Request{.id = std::int64_t(5), .method = "session/new", .params_json = std::string("{\"cwd\":\"") + workspace.string() + "\",\"mcpServers\":[]}"}, {});
  auto id = created ? ava::core::json::string_field(*created, "sessionId") : std::nullopt;
  if (!ava::tests::require(id.has_value(), "ACP literal-file fixture creates a session"))
    return;
  if (id)
  {
    service.handle_notification(Notification{.method = "session/cancel", .params_json = std::string("{\"sessionId\":\"") + *id + "\"}"}, {});
    auto canceled = service.handle_request(
        Request{.id = std::int64_t(6),
                .method = "session/prompt",
                .params_json = std::string("{\"sessionId\":\"") + *id + "\",\"prompt\":[{\"type\":\"text\",\"text\":\"queued cancel\"}]}"},
        {});
    expect(canceled && *canceled == R"({"stopReason":"end_turn"})" && !request_body.empty(),
           std::string("idle session/cancel is a no-op and cannot cancel a future prompt: ") + (canceled ? *canceled : canceled.error().message) +
               " body=" + request_body.substr(0, 128));
    auto prompt =
        service.handle_request(Request{.id = std::int64_t(7),
                                       .method = "session/prompt",
                                       .params_json = std::string("{\"sessionId\":\"") + *id + "\",\"prompt\":[{\"type\":\"text\",\"text\":\"@secret.txt\"}]}"},
                               {});
    auto detail = std::string("ACP prompt preserves @file as literal text and performs no implicit local file read: ") +
                  (prompt ? *prompt : prompt.error().message) + " body=" + request_body.substr(0, 512);
    ava::tests::expect_all(detail, {{"prompt completes", prompt && *prompt == R"({"stopReason":"end_turn"})"},
                                    {"literal file reference", request_body.find("@secret.txt") != std::string::npos},
                                    {"file contents excluded", request_body.find("MUST_NOT_ENTER_PROVIDER_CONTEXT") == std::string::npos},
                                    {"both prompt updates delivered", update_count == 2}});
  }
  service.shutdown();
}

void test_acp_runtime_stop_reason_catalog()
{
  using namespace ava::app::acp;
  bool outcomes_exhaustive = true;
  for (auto const& entry : ava::core::kRuntimeTerminalOutcomeCatalog)
  {
    auto mapped = acp_stop_reason(entry.outcome);
    std::string_view expected;
    switch (entry.outcome)
    {
      case ava::core::RuntimeTerminalOutcome::Completed:
        expected = "end_turn";
        break;
      case ava::core::RuntimeTerminalOutcome::MaxTokens:
        expected = "max_tokens";
        break;
      case ava::core::RuntimeTerminalOutcome::MaxTurnRequests:
        expected = "max_turn_requests";
        break;
      case ava::core::RuntimeTerminalOutcome::Refusal:
        expected = "refusal";
        break;
      case ava::core::RuntimeTerminalOutcome::Cancelled:
        expected = "cancelled";
        break;
      case ava::core::RuntimeTerminalOutcome::Error:
        break;
    }
    outcomes_exhaustive = outcomes_exhaustive && (entry.outcome == ava::core::RuntimeTerminalOutcome::Error ? !mapped : mapped && *mapped == expected);
  }
  expect(outcomes_exhaustive, "ACP exhaustively maps the closed protocol-neutral runtime outcome catalog");
}

void test_acp_session_cwd_allows_symlinked_workspace_path()
{
  using namespace ava::app::acp;
  auto const root = ScopedTestDirectory::create_unique(temp_root(), "acp-symlinked-cwd-");
  // Mirror a workspace configured through an absolute symlink, e.g.
  // /home/user/projects/github -> /usr/src/projects_github.
  auto const real_target = root / "real-target";
  auto const projects = root / "projects";
  auto const real_workspace = real_target / "ai-cli" / "AVA";
  std::filesystem::create_directories(real_workspace);
  std::filesystem::create_directories(projects);
  std::error_code link_error;
  auto const workspace_via_link = projects / "linked-workspace";
  std::filesystem::create_directory_symlink(real_workspace, workspace_via_link, link_error);
  expect(!link_error, "test creates a launch workspace whose configured root is an absolute symlink");
  if (link_error)
    return;

  configure_acp_test_model(root);
  auto const paths = ava::tests::app_test_paths(root);
  AgentServiceOptions options;
  options.agent_version = "1";
  options.launch_root = workspace_via_link;
  options.paths = paths;
  AgentService service(options);
  service.bind_request_terminal_committer([](JsonRpcId const&) { return true; });
  static_cast<void>(service.handle_request(initialize_request(), {}));

  // A session cwd whose path traverses the absolute symlink must be accepted;
  // only the resolved location must stay within the launch-approved root.
  auto created = service.handle_request(
      Request{
          .id = std::int64_t(1), .method = "session/new", .params_json = std::string("{\"cwd\":\"") + workspace_via_link.string() + "\",\"mcpServers\":[]}"},
      {});
  auto session_id = created ? ava::core::json::string_field(*created, "sessionId") : std::nullopt;
  expect(session_id.has_value(), "session/new accepts a cwd whose path traverses an absolute symlink");

  // Containment is still enforced against the resolved launch root.
  auto const outside = root / "outside";
  std::filesystem::create_directories(outside);
  auto outside_new = service.handle_request(
      Request{.id = std::int64_t(2), .method = "session/new", .params_json = std::string("{\"cwd\":\"") + outside.string() + "\",\"mcpServers\":[]}"}, {});
  expect(!outside_new && outside_new.error().code == -32602, "session/new still rejects a cwd outside the launch root");

  auto const escaped_nested = outside / "nested";
  std::filesystem::create_directories(escaped_nested);
  std::filesystem::create_directory_symlink(outside, real_workspace / "escape", link_error);
  if (!link_error)
  {
    auto const escaped_cwd = workspace_via_link / "escape" / "nested";
    auto persisted_before_escape = ava::session::SessionStore::list_sessions(workspace_via_link, paths.sessions_dir);
    auto escaped_new = service.handle_request(
        Request{.id = std::int64_t(20), .method = "session/new", .params_json = std::string("{\"cwd\":\"") + escaped_cwd.string() + "\",\"mcpServers\":[]}"},
        {});
    auto escaped_list = service.handle_request(
        Request{.id = std::int64_t(21), .method = "session/list", .params_json = std::string("{\"cwd\":\"") + escaped_cwd.string() + "\"}"}, {});
    auto persisted = ava::session::SessionStore::list_sessions(workspace_via_link, paths.sessions_dir);
    expect(!escaped_new && escaped_new.error().code == -32602 && !escaped_list && escaped_list.error().code == -32602,
           "session/new and session/list reject an intermediate-symlink cwd escape as invalid parameters");
    expect(persisted_before_escape && persisted && persisted->size() == persisted_before_escape->size(),
           "session/new intermediate-symlink cwd escape creates no persistent session");

    if (session_id)
    {
      auto escaped_resume = service.handle_request(
          Request{.id = std::int64_t(22),
                  .method = "session/resume",
                  .params_json = std::string("{\"sessionId\":\"") + *session_id + "\",\"cwd\":\"" + escaped_cwd.string() + "\",\"mcpServers\":[]}"},
          {});
      expect(!escaped_resume && escaped_resume.error().code == -32602, "session/resume rejects an escaped cwd before the retained-session fast path");
      static_cast<void>(service.handle_request(
          Request{.id = std::int64_t(23), .method = "session/close", .params_json = std::string("{\"sessionId\":\"") + *session_id + "\"}"}, {}));
      auto contained_resume = service.handle_request(
          Request{.id = std::int64_t(24),
                  .method = "session/resume",
                  .params_json = std::string("{\"sessionId\":\"") + *session_id + "\",\"cwd\":\"" + workspace_via_link.string() + "\",\"mcpServers\":[]}"},
          {});
      expect(contained_resume.has_value(), "an escaped retained-session resume does not prevent a later contained resume");
    }
  }

  auto const contained = real_workspace / "contained";
  std::filesystem::create_directories(contained);
  link_error.clear();
  std::filesystem::create_directory_symlink("contained", real_workspace / "final-link", link_error);
  if (!link_error)
  {
    auto linked_new =
        service.handle_request(Request{.id = std::int64_t(3),
                                       .method = "session/new",
                                       .params_json = std::string("{\"cwd\":\"") + (workspace_via_link / "final-link").string() + "\",\"mcpServers\":[]}"},
                               {});
    expect(!linked_new && linked_new.error().code == -32602, "session/new rejects a final cwd symlink beneath the launch root");
  }
}

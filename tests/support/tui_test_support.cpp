#include "sys.h"
#include "tests/support/app_runtime_support.h"
#include "tests/support/tui_test_support.h"
#include "ava/app/runtime/OpenContext.h"
#include "ava/app/runtime/Session.h"
#include "ava/app/runtime_reasoning.h"
#include "ava/app/tui/TuiFrontEnd.h"
#include "ava/agent/todo.h"
#include "ava/tui/TuiSideRail.h"
#include "ava/tui/TuiWindowManager.h"
#include "ava/tui/runtime_state_internal.h"
#include "ava/tui/terminal/ComplexChar.h"
#include "ava/tui/terminal/Context.h"
#include "ava/config/model_config.h"
#include "ava/core/Application.h"
#include "ava/core/ids.h"
#include "ava/core/json.h"
#include "ava/core/string_utils.h"

#include <algorithm>
#include <array>
#include <climits>
#include <cwchar>
#include <filesystem>
#include <stdexcept>
#include <utility>

namespace tui_test_support {

namespace {

// Open an isolated offline, sessionless backend session beneath root for frontend rendering tests.
// Throw on setup failure rather than allowing a fixture with missing canonical data to reach a renderer.
ava::app::runtime::session_ts open_frontend_test_session(std::filesystem::path const& root)
{
  auto const workspace = root / "workspace";
  std::filesystem::create_directories(workspace);

  ava::app::runtime::OpenContext context;
  context.workspace_dir = workspace;
  context.current_dir = workspace;
  context.paths = ava::tests::app_test_paths(root);
  context.offline = true;
  auto session = ava::app::runtime::Session::open(context, {.sessionless = true});
  if (!session)
    throw std::runtime_error("could not open TUI frontend test session: " + session.error().format());
  return std::move(*session);
}

// Set the canonical model metadata in session to requested_model before registering the frontend.
// Keep built-in capabilities where available; synthetic test model names inherit the fallback model's capabilities.
void select_frontend_test_model(ava::app::runtime::session_ts& session, TuiTestModel const& requested_model)
{
  auto const registry = ava::config::builtin_model_registry();
  auto model = ava::config::find_model(registry, requested_model.provider_id, requested_model.model_id)
                   .value_or(ava::config::find_model(registry, "openai", "gpt-5.5").value_or(ava::config::ModelInfo{}));
  model.provider_id = requested_model.provider_id;
  model.model_id = requested_model.model_id;
  model.display_name = requested_model.display_name;
  model.display_name_is_configured = true;
  if (requested_model.supports_reasoning)
    model.supports_reasoning = requested_model.supports_reasoning;
  if (requested_model.reasoning_levels)
    model.reasoning_levels = *requested_model.reasoning_levels;
  if (requested_model.reasoning_level_mappings)
    model.reasoning_level_mappings = *requested_model.reasoning_level_mappings;

  ava::app::runtime::session_ts::wat session_w(session);
  session_w->model_selection().change([&](ava::app::runtime::ModelSelection& selection) {
    selection.model = std::move(model);
    if (selection.reasoning && (!ava::app::runtime::has_reasoning_choice(selection.model) ||
                                !ava::app::runtime::resolve_runtime_reasoning_selection(selection.model, *selection.reasoning)))
      selection.reasoning.reset();
  });
}

} // namespace

// Fixture-owned application adapter. Optional hooks control observations while
// unspecified actions keep the real offline implementation. TUI calls are
// serialized; on_submit alone runs on the joined submission worker. The hooks
// object and registered session outlive this frontend and every invocation.
class TestTuiFrontEnd final : public ava::app::TuiFrontEnd
{
 public:
  // Bind stable fixture owners before any session or worker borrows this frontend.
  TestTuiFrontEnd(ava::app::runtime::session_ts& session, ava::app::ApplicationCatalogCoordinator& catalog, ava::tui::TuiRuntimeOptions&& options,
                  TuiFrontEndTestHooks& hooks)
      : ava::app::TuiFrontEnd(session, catalog, std::move(options)), hooks_(hooks)
  {
  }

  // Test thread: the TuiTimeoutHandler of this frontend, for a TuiEventLoopFixture to borrow.
  ava::tui::TuiTimeoutHandler& tui_timeout_handler() noexcept { return timeout_handler_; }

  // TUI thread: supply a trust projection without changing backend permission policy.
  ava::tui::ProjectTrustSnapshot read_project_trust() const override
  {
    return hooks_.read_project_trust ? hooks_.read_project_trust() : ava::app::TuiFrontEnd::read_project_trust();
  }
  // TUI thread: supply catalog generations before the projection consumes them.
  ava::tui::TuiCatalogDelivery read_catalog_delivery() override
  {
    return hooks_.read_catalog_delivery ? hooks_.read_catalog_delivery() : ava::app::TuiFrontEnd::read_catalog_delivery();
  }
  // TUI thread before launch: install request-bound queue callbacks; captured state must survive worker retirement.
  ava::tui::TuiActiveRunQueues create_active_run_queues(ava::event::EventEnvelopeSink sink) const override
  {
    return hooks_.create_active_run_queues ? hooks_.create_active_run_queues(std::move(sink))
                                           : ava::app::TuiFrontEnd::create_active_run_queues(std::move(sink));
  }
  // Submission worker: replace provider execution with controlled publication; captures live until the session joins it.
  ava::tui::TuiSubmitResult on_submit(std::string const& submitted, ava::tui::TuiSubmitContext context) /*threadsafe-*/ const override
  {
    return hooks_.on_submit ? hooks_.on_submit(submitted, std::move(context)) : ava::app::TuiFrontEnd::on_submit(submitted, std::move(context));
  }
  // TUI thread: return validated bindings or a controlled reload failure before publication.
  ava::core::Result<ava::tui::TuiKeyBindings> on_reload_key_bindings() const override
  {
    return hooks_.on_reload_key_bindings ? hooks_.on_reload_key_bindings() : ava::app::TuiFrontEnd::on_reload_key_bindings();
  }
  // TUI thread: control explicit settings reload results while retaining real preview/application ordering.
  ava::core::Result<ava::tui::TuiLocalDisplaySettingsResult> on_reload_display_settings() override
  {
    return hooks_.on_reload_display_settings ? hooks_.on_reload_display_settings() : ava::app::TuiFrontEnd::on_reload_display_settings();
  }
  // TUI thread: supply effective settings used to capture or rebase a preview.
  ava::tui::TuiLocalDisplaySettings display_settings_snapshot() const override
  {
    return hooks_.display_settings_snapshot ? hooks_.display_settings_snapshot() : ava::app::TuiFrontEnd::display_settings_snapshot();
  }
  // TUI thread: install a controlled bridge while preserving Session's real notifier lifecycle.
  ava::tui::TuiMermaidRenderBridge mermaid_bridge() const override
  {
    return hooks_.mermaid_bridge ? hooks_.mermaid_bridge() : ava::app::TuiFrontEnd::mermaid_bridge();
  }
  // The branch-summary functions of ava::app::TuiFrontEnd reach app::Application::interactive(), which the test
  // application does not have. Without a hook the overrides below therefore behave as if no branch summary can be made:
  // preparation fails like it does for an unknown source session, and there is never an operation to confirm or cancel.

  // TUI thread: let the fixture select the generation before the summary owner captures its checkpoint.
  ava::core::Result<ava::tui::TuiBranchSummarySnapshot> on_branch_summary_prepare(std::string_view source) const override
  {
    if (hooks_.on_branch_summary_prepare)
      return hooks_.on_branch_summary_prepare(source);
    return std::unexpected(ava::core::Error(ava::core::ErrorCategory::NotFound, "selected parent session is unavailable"));
  }
  // TUI thread: exercise the real state read with a controlled application snapshot.
  ava::tui::TuiBranchSummarySnapshot branch_summary_snapshot() const override
  {
    return hooks_.branch_summary_snapshot ? hooks_.branch_summary_snapshot() : ava::tui::TuiBranchSummarySnapshot{};
  }
  // TUI thread: supply the session rows that the application refreshed before a settled summary restores them.
  ava::tui::SelectListView branch_summary_session_view() const override
  {
    return hooks_.branch_summary_session_view ? hooks_.branch_summary_session_view() : ava::app::TuiFrontEnd::branch_summary_session_view();
  }
  // TUI thread: preserve generation validation at the test boundary without invoking a provider.
  ava::core::Result<bool> on_branch_summary_confirm(std::uint64_t generation) const override
  {
    return hooks_.on_branch_summary_confirm ? hooks_.on_branch_summary_confirm(generation) : ava::core::Result<bool>{false};
  }
  // TUI thread: record a stop request separately from the snapshot that eventually settles it.
  ava::core::Result<bool> on_branch_summary_cancel(std::uint64_t generation) const override
  {
    return hooks_.on_branch_summary_cancel ? hooks_.on_branch_summary_cancel(generation) : ava::core::Result<bool>{false};
  }
  // TUI thread: control a local settings action before the real owner publishes its outcome.
  ava::core::Result<ava::tui::TuiLocalDisplaySettingsResult> on_local_display_settings_action(std::string_view action) override
  {
    return hooks_.on_local_display_settings_action ? hooks_.on_local_display_settings_action(action)
                                                   : ava::app::TuiFrontEnd::on_local_display_settings_action(action);
  }
  // TUI thread: supply path-free catalog rows for the workspace discovery owner.
  ava::core::Result<ava::tui::SelectListView> list_subagents() const override
  {
    return hooks_.list_subagents ? hooks_.list_subagents() : ava::app::TuiFrontEnd::list_subagents();
  }
  // TUI thread: provide a generation-aware inspector result without sharing backend message storage.
  ava::core::Result<std::shared_ptr<ava::agent::SubagentInspectorFrame const>> inspect_subagent(std::string_view job_id,
                                                                                                std::optional<std::uint64_t> generation) const override
  {
    return hooks_.inspect_subagent ? hooks_.inspect_subagent(job_id, generation) : ava::app::TuiFrontEnd::inspect_subagent(job_id, generation);
  }
  // TUI thread: observe the selected job cancellation request and return its narrow presentation outcome.
  ava::tui::SubagentCancelOutcome cancel_subagent(std::string_view job_id) const override
  {
    return hooks_.cancel_subagent ? hooks_.cancel_subagent(job_id) : ava::app::TuiFrontEnd::cancel_subagent(job_id);
  }
  // TUI thread: observe promotion intent without changing backend session authority.
  ava::tui::SubagentPromoteOutcome promote_subagent(std::string_view job_id) const override
  {
    return hooks_.promote_subagent ? hooks_.promote_subagent(job_id) : ava::app::TuiFrontEnd::promote_subagent(job_id);
  }
  // TUI thread after active cleanup: observe final shutdown while the terminal and fixture still exist.
  void on_before_tui_shutdown() override
  {
    if (hooks_.on_before_tui_shutdown)
      hooks_.on_before_tui_shutdown();
    else
      ava::app::TuiFrontEnd::on_before_tui_shutdown();
  }

  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT

 private:
  // Fixture-owned callbacks; setup precedes launch and captures survive every joined call.
  TuiFrontEndTestHooks& hooks_;
};

namespace {
// The frontend of the TuiFrontEndFixture that currently exists; set and reset by TuiFrontEndFixture::Impl.
ava::tui::TuiFrontEnd* s_current_tui_frontend = nullptr;
} // namespace

ava::tui::TuiFrontEnd* current_tui_frontend() noexcept
{
  return s_current_tui_frontend;
}

// Own the frontend and its registered session data at stable addresses until the rendering fixture is destroyed.
// Most projection tests use empty runtime options; runtime-state tests can provide the options that the frontend owns.
// The temporary configuration root outlives both objects and no provider requests are made.
struct TuiFrontEndFixture::Impl
{
  explicit Impl(TuiTestModel model) : Impl({}, std::move(model)) { }

  Impl(ava::tui::TuiRuntimeOptions options, TuiTestModel model) : Impl(std::move(options), std::move(model), {}) { }

  Impl(ava::tui::TuiRuntimeOptions options, TuiTestModel model, ava::app::ApplicationCatalogCache catalog_cache)
      : root(ScopedTestDirectory::create_unique(temp_root(), "tui-frontend")),
        session(open_frontend_test_session(root.path())),
        catalog(std::move(catalog_cache)),
        frontend(session, catalog, std::move(options), hooks)
  {
    // Paranoia check: a second TuiFrontEnd would already have failed on its TuiTimeoutHandler.
    ASSERT(s_current_tui_frontend == nullptr);
    s_current_tui_frontend = &frontend;
    select_frontend_test_model(session, model);
    frontend.register_frontend_data(session);
  }

  ~Impl()
  {
    s_current_tui_frontend = nullptr;
  }

  Impl(Impl const&) = delete;
  Impl& operator=(Impl const&) = delete;

  ScopedTestDirectory root;
  ava::app::runtime::session_ts session;
  // The application catalog that the frontend borrows; constructed before and destroyed after it.
  ava::app::ApplicationCatalogCoordinator catalog;
  TuiFrontEndTestHooks hooks;
  TestTuiFrontEnd frontend;
};

TuiFrontEndFixture::TuiFrontEndFixture(TuiTestModel model) : impl_(std::make_unique<Impl>(std::move(model)))
{
}

TuiFrontEndFixture::TuiFrontEndFixture(ava::tui::TuiRuntimeOptions options) : impl_(std::make_unique<Impl>(std::move(options), TuiTestModel{}))
{
}

TuiFrontEndFixture::TuiFrontEndFixture(ava::tui::TuiRuntimeOptions options, ava::app::ApplicationCatalogCache catalog_cache)
    : impl_(std::make_unique<Impl>(std::move(options), TuiTestModel{}, std::move(catalog_cache)))
{
}

TuiFrontEndFixture::~TuiFrontEndFixture() = default;

ava::tui::TuiFrontEnd* TuiFrontEndFixture::frontend() noexcept
{
  return &impl_->frontend;
}

ava::tui::TuiTimeoutHandler& TuiFrontEndFixture::tui_timeout_handler() noexcept
{
  return impl_->frontend.tui_timeout_handler();
}

TuiFrontEndTestHooks& TuiFrontEndFixture::hooks() noexcept
{
  return impl_->hooks;
}

void TuiFrontEndFixture::seed_committed_todos(std::vector<ava::agent::TodoItem> todos)
{
  using TodoStatus = ava::agent::TodoStatus;
  ava::agent::TodoSnapshot snapshot;
  snapshot.todos.reserve(todos.size());
  for (auto& todo : todos)
  {
    auto status = TodoStatus::Pending;
    if (todo.status == TodoStatus::InProgress)
      status = TodoStatus::InProgress;
    else if (todo.status == TodoStatus::Completed)
      status = TodoStatus::Completed;
    snapshot.todos.push_back({.id = std::move(todo.id), .content = std::move(todo.content), .status = status});
  }
  snapshot.counts = ava::agent::count_todos(snapshot.todos);
  auto const result = ava::agent::serialize_todowrite_success_json(snapshot);
  auto const data_json =
      "{\"call_id\":\"fixture_todo\",\"name\":\"todowrite\",\"success\":true,\"status\":\"success\",\"result\":\"" + ava::core::json::escape(result) + "\"}";
  ava::app::runtime::session_ts::wat session_w(impl_->session);
  auto appended = append_session_entry_for_test(session_w->store, ava::session::SessionEntry{.id = ava::core::make_id("entry"),
                                                                                             .parent_id = "",
                                                                                             .type = ava::session::EntryType::ToolResult,
                                                                                             .timestamp = ava::session::now_timestamp(),
                                                                                             .data_json = data_json});
  if (!appended)
    throw std::runtime_error("could not seed committed TUI todos: " + appended.error().format());
}

std::pair<std::string, std::string> TuiFrontEndFixture::selected_model_metadata()
{
  auto provider = impl_->frontend.model_selection().provider_refresh();
  auto model = impl_->frontend.model_selection().model_refresh();
  return {provider.value, model.value};
}

std::pair<std::string, bool> TuiFrontEndFixture::git_branch_metadata()
{
  auto branch = impl_->frontend.git_branch().git_branch_refresh();
  return {branch.value, branch.changed};
}

std::pair<std::string, bool> TuiFrontEndFixture::workspace_root_metadata()
{
  auto workspace_root = impl_->frontend.directories().workspace_root_refresh();
  return {workspace_root.value, workspace_root.changed};
}

std::pair<std::string, bool> TuiFrontEndFixture::current_directory_metadata()
{
  auto current_directory = impl_->frontend.directories().current_directory_refresh();
  return {current_directory.value, current_directory.changed};
}

std::pair<std::string, bool> TuiFrontEndFixture::prompt_mode_metadata()
{
  auto mode = impl_->frontend.prompt_metadata().mode_refresh();
  return {mode.value, mode.changed};
}

std::pair<std::string, bool> TuiFrontEndFixture::context_source_count_metadata()
{
  auto count = impl_->frontend.prompt_metadata().context_source_count_refresh();
  return {count.value, count.changed};
}

std::pair<std::string, bool> TuiFrontEndFixture::session_id_metadata()
{
  auto session_id = impl_->frontend.session_identity().session_id_refresh();
  return {session_id.value, session_id.changed};
}

std::pair<std::string, bool> TuiFrontEndFixture::session_path_metadata()
{
  auto session_path = impl_->frontend.session_identity().session_path_refresh();
  return {session_path.value, session_path.changed};
}

ava::session::SessionStoreOptions TuiFrontEndFixture::session_store_options()
{
  ava::app::runtime::session_ts::crat session_r(impl_->session);
  auto const options_r = session_r->store.options_r();
  return *options_r;
}

void TuiFrontEndFixture::set_model(TuiTestModel model)
{
  select_frontend_test_model(impl_->session, model);
}

void TuiFrontEndFixture::set_git_branch(std::string branch)
{
  ava::app::runtime::session_ts::wat session_w(impl_->session);
  session_w->git_branch().change(
      [branch = std::move(branch)](ava::app::runtime::GitBranch& canonical_branch) mutable { canonical_branch.name = std::move(branch); });
}

void TuiFrontEndFixture::set_directories(std::filesystem::path workspace_root, std::filesystem::path current_directory,
                                         std::vector<std::filesystem::path> additional_writable_dirs)
{
  ava::app::runtime::session_ts::wat session_w(impl_->session);
  ava::app::runtime::Directories_ts::wat directories_w(session_w->directories());
  directories_w->workspace_dir = std::move(workspace_root);
  directories_w->current_dir = std::move(current_directory);
  directories_w->additional_writable_dirs = std::move(additional_writable_dirs);
}

void TuiFrontEndFixture::set_prompt_metadata(ava::agent::Mode mode, std::size_t context_source_count)
{
  ava::app::runtime::session_ts::wat session_w(impl_->session);
  session_w->prompt_mode_and_context_sources().change([mode, context_source_count](ava::app::runtime::PromptModeAndContextSources& metadata) {
    metadata.mode = mode;
    metadata.context_sources.clear();
    metadata.context_sources.resize(context_source_count);
  });
}

void TuiFrontEndFixture::touch_session_identity()
{
  ava::app::runtime::session_ts::wat session_w(impl_->session);
  session_w->store.options().change([](ava::session::SessionStoreOptions&) { });
}

void TuiFrontEndFixture::set_session_identity_metadata(std::string session_id)
{
  ava::app::runtime::session_ts::wat session_w(impl_->session);
  session_w->store.options().change(
      [session_id = std::move(session_id)](ava::session::SessionStoreOptions& options) mutable { options.session_id = std::move(session_id); });
}

void TuiFrontEndFixture::set_selected_agent_metadata(std::string name, ava::agent::AgentDefinitionProvenance provenance,
                                                     ava::agent::AgentToolPreset tool_preset)
{
  ava::app::runtime::session_ts::wat session_w(impl_->session);
  session_w->agent_selection().change([name = std::move(name), provenance, tool_preset](ava::app::runtime::AgentSelection& selection) mutable {
    selection.selected_primary_agent.name = std::move(name);
    selection.selected_primary_agent.provenance = provenance;
    selection.selected_primary_agent.tool_preset = tool_preset;
  });
}

void TuiFrontEndFixture::touch_agent_selection()
{
  ava::app::runtime::session_ts::wat session_w(impl_->session);
  session_w->agent_selection().change([](ava::app::runtime::AgentSelection&) { });
}

// Update only context_window_tokens in the canonical model and notify the frontend numeric projection.
// An absent value exercises unknown-window transitions without changing the model's displayed name.
void TuiFrontEndFixture::set_context_window_tokens(std::optional<long long> context_window_tokens)
{
  // Preserve every other canonical model field so this isolates numeric projection behavior.
  ava::app::runtime::session_ts::wat session_w(impl_->session);
  session_w->model_selection().change(
      [context_window_tokens](ava::app::runtime::ModelSelection& selection) { selection.model.context_window_tokens = context_window_tokens; });
}

void TuiFrontEndFixture::set_reasoning(std::optional<std::string> level)
{
  ava::app::runtime::session_ts::wat session_w(impl_->session);
  session_w->model_selection().change([level = std::move(level)](ava::app::runtime::ModelSelection& selection) mutable {
    if (level)
    {
      *level = ava::core::trim(*level);
      if (level->empty())
        throw std::invalid_argument("reasoning level is required");
      if (!ava::app::runtime::has_reasoning_choice(selection.model))
      {
        selection.reasoning.reset();
        return;
      }
      auto resolved = ava::app::runtime::resolve_runtime_reasoning_selection(selection.model,
                                                                             ava::app::runtime::ReasoningSelection{.level = std::move(*level), .display = {}});
      if (!resolved)
        throw std::invalid_argument(resolved.error().format());
      selection.reasoning = std::move(*resolved);
    }
    else
      selection.reasoning.reset();
  });
}

void TuiFrontEndFixture::set_active_token_estimates(std::optional<std::size_t> history_tokens, std::optional<std::size_t> system_prompt_tokens)
{
  ava::session::Stats stats;
  stats.active_context_tokens = history_tokens;
  stats.system_prompt_tokens = system_prompt_tokens;
  set_session_stats(std::move(stats));
}

void TuiFrontEndFixture::set_session_stats(ava::session::Stats stats)
{
  ava::app::runtime::session_ts::wat session_w(impl_->session);
  session_w->session_stats().change([stats = std::move(stats)](ava::session::Stats& canonical_stats) mutable { canonical_stats = std::move(stats); });
}

bool TuiFrontEndFixture::replace_session_with_active_token_estimates(std::size_t history_tokens, std::size_t system_prompt_tokens)
{
  ava::app::runtime::OpenContext replacement_context;
  {
    ava::app::runtime::session_ts::crat session_r(impl_->session);
    replacement_context = session_r->replacement_open_context({});
  }
  auto replacement = ava::app::runtime::Session::open(replacement_context, {.sessionless = true});
  if (!replacement)
    return false;
  {
    ava::app::runtime::session_ts::wat replacement_w(*replacement);
    replacement_w->session_stats().change([history_tokens, system_prompt_tokens](ava::session::Stats& stats) {
      stats.active_context_tokens = history_tokens;
      stats.system_prompt_tokens = system_prompt_tokens;
    });
  }
  return ava::app::runtime::Session::replace_with(impl_->session, *replacement).has_value();
}

bool TuiFrontEndFixture::replace_session_with_git_branch(std::string branch)
{
  ava::app::runtime::OpenContext replacement_context;
  {
    ava::app::runtime::session_ts::crat session_r(impl_->session);
    replacement_context = session_r->replacement_open_context({});
  }
  auto replacement = ava::app::runtime::Session::open(replacement_context, {.sessionless = true});
  if (!replacement)
    return false;
  {
    ava::app::runtime::session_ts::wat replacement_w(*replacement);
    replacement_w->git_branch().change(
        [branch = std::move(branch)](ava::app::runtime::GitBranch& canonical_branch) mutable { canonical_branch.name = std::move(branch); });
  }
  return ava::app::runtime::Session::replace_with(impl_->session, *replacement).has_value();
}

bool TuiFrontEndFixture::replace_session_with_directories(std::filesystem::path workspace_root, std::filesystem::path current_directory)
{
  std::filesystem::create_directories(workspace_root);
  std::filesystem::create_directories(current_directory);
  ava::app::runtime::OpenContext replacement_context;
  {
    ava::app::runtime::session_ts::crat session_r(impl_->session);
    replacement_context = session_r->replacement_open_context({});
  }
  replacement_context.workspace_dir = std::move(workspace_root);
  replacement_context.current_dir = std::move(current_directory);
  auto replacement = ava::app::runtime::Session::open(replacement_context, {.sessionless = true});
  return replacement && ava::app::runtime::Session::replace_with(impl_->session, *replacement).has_value();
}

bool TuiFrontEndFixture::replace_session_with_prompt_metadata(ava::agent::Mode mode, std::size_t context_source_count)
{
  ava::app::runtime::OpenContext replacement_context;
  {
    ava::app::runtime::session_ts::crat session_r(impl_->session);
    replacement_context = session_r->replacement_open_context({});
  }
  auto replacement = ava::app::runtime::Session::open(replacement_context, {.sessionless = true});
  if (!replacement)
    return false;
  {
    ava::app::runtime::session_ts::wat replacement_w(*replacement);
    replacement_w->prompt_mode_and_context_sources().change([mode, context_source_count](ava::app::runtime::PromptModeAndContextSources& metadata) {
      metadata.mode = mode;
      metadata.context_sources.clear();
      metadata.context_sources.resize(context_source_count);
    });
  }
  return ava::app::runtime::Session::replace_with(impl_->session, *replacement).has_value();
}

bool TuiFrontEndFixture::replace_session_with_agent_metadata(std::string name, ava::agent::AgentDefinitionProvenance provenance,
                                                             ava::agent::AgentToolPreset tool_preset)
{
  ava::app::runtime::OpenContext replacement_context;
  {
    ava::app::runtime::session_ts::crat session_r(impl_->session);
    replacement_context = session_r->replacement_open_context({});
  }
  auto replacement = ava::app::runtime::Session::open(replacement_context, {.sessionless = true});
  if (!replacement)
    return false;
  {
    ava::app::runtime::session_ts::wat replacement_w(*replacement);
    replacement_w->agent_selection().change([name = std::move(name), provenance, tool_preset](ava::app::runtime::AgentSelection& selection) mutable {
      selection.selected_primary_agent.name = std::move(name);
      selection.selected_primary_agent.provenance = provenance;
      selection.selected_primary_agent.tool_preset = tool_preset;
    });
  }
  return ava::app::runtime::Session::replace_with(impl_->session, *replacement).has_value();
}

bool TuiFrontEndFixture::replace_session_identity()
{
  ava::app::runtime::OpenContext replacement_context;
  {
    ava::app::runtime::session_ts::crat session_r(impl_->session);
    replacement_context = session_r->replacement_open_context({});
  }
  auto replacement = ava::app::runtime::Session::open(replacement_context, {.sessionless = true});
  if (!replacement)
    return false;
  return ava::app::runtime::Session::replace_with(impl_->session, *replacement).has_value();
}

void TuiFrontEndFixture::set_reasoning_capabilities(std::optional<bool> supports_reasoning, std::vector<std::string> reasoning_levels)
{
  ava::app::runtime::session_ts::wat session_w(impl_->session);
  session_w->model_selection().change(
      [supports_reasoning, reasoning_levels = std::move(reasoning_levels)](ava::app::runtime::ModelSelection& selection) mutable {
        selection.model.supports_reasoning = supports_reasoning;
        selection.model.reasoning_levels = std::move(reasoning_levels);
        selection.model.reasoning_level_mappings.clear();
        if (selection.reasoning && (!ava::app::runtime::has_reasoning_choice(selection.model) ||
                                    !ava::app::runtime::resolve_runtime_reasoning_selection(selection.model, *selection.reasoning)))
          selection.reasoning.reset();
      });
}

ScopedTerminalCapabilityProfile::ScopedTerminalCapabilityProfile(std::string term_program_value)
    : term("TERM", "xterm-256color"),
      term_program("TERM_PROGRAM", std::move(term_program_value)),
      terminal_emulator("TERMINAL_EMULATOR", ""),
      tmux("TMUX", ""),
      kitty_window_id("KITTY_WINDOW_ID", ""),
      ghostty_resources_dir("GHOSTTY_RESOURCES_DIR", ""),
      wezterm_pane("WEZTERM_PANE", ""),
      warp_session_id("WARP_SESSION_ID", ""),
      warp_terminal_session_uuid("WARP_TERMINAL_SESSION_UUID", ""),
      iterm_session_id("ITERM_SESSION_ID", ""),
      wt_session("WT_SESSION", ""),
      tmux_hyperlinks("AVA_TUI_TMUX_HYPERLINKS", "")
{
}

std::vector<ava::tui::SlashCommandItem> const& standard_slash_commands()
{
  static std::vector<ava::tui::SlashCommandItem> const commands = {
      ava::tui::SlashCommandItem{.command = "/help", .description = "Show help", .category = "General"},
      ava::tui::SlashCommandItem{.command = "/grep", .description = "Search files", .hint = "<text> [glob]", .category = "Files"},
      ava::tui::SlashCommandItem{.command = "/glob", .description = "List matching files", .hint = "<pattern>", .category = "Files"},
      ava::tui::SlashCommandItem{.command = "/quit", .description = "Exit", .category = "General"}};
  return commands;
}

ava::tui::SlashCommandItem const* find_slash_command_item(std::vector<ava::tui::SlashCommandItem> const& items, std::string_view command)
{
  auto const found = std::ranges::find_if(items, [command](auto const& item) { return item.command == command; });
  return found == items.end() ? nullptr : &*found;
}

bool slash_argument_completion_matches(ava::tui::SlashCommandArgumentCompletion const& completion, std::size_t argument_index, std::string_view value,
                                       std::vector<std::string> const& required_previous_args)
{
  return completion.argument_index == argument_index && completion.value == value && completion.required_previous_args == required_previous_args;
}

bool has_slash_argument_completion(ava::tui::SlashCommandItem const* item, std::size_t argument_index, std::string_view value,
                                   std::vector<std::string> const& required_previous_args)
{
  return item != nullptr && std::ranges::any_of(item->argument_completions, [&](auto const& completion) {
           return slash_argument_completion_matches(completion, argument_index, value, required_previous_args);
         });
}

std::string_view tree_action_key_bindings_json() noexcept
{
  return "{\"app.tree.foldOrUp\":\"Ctrl+O\","
         "\"app.tree.unfoldOrDown\":\"Ctrl+Y\","
         "\"app.tree.editLabel\":\"Shift+L\","
         "\"app.tree.toggleLabelTimestamp\":\"Shift+T\","
         "\"app.tree.filter.labeledOnly\":\"Ctrl+Space\","
         "\"app.tree.filter.all\":\"Ctrl+/\"}";
}

std::vector<std::string> plain_lines(std::vector<std::string> lines)
{
  for (auto& line : lines)
    line = strip_sgr(line);
  return lines;
}

bool draw_into_stdscr(ava::tui::ComposerSnapshot const& snapshot, ava::tui::detail::CompletionMatchCache& completion_cache,
                      ava::tui::detail::TranscriptLayoutCache& transcript_cache, ava::tui::detail::ScreenRowCache& screen_cache)
{
  auto drawn = ava::tui::detail::draw_screen_cells(ava::core::Application::instance().terminal_context().stdscr(), snapshot, completion_cache,
                                                   snapshot.file_references_generation, transcript_cache, snapshot.transcript_generation, screen_cache);
  return ava::tui::detail::write_screen_direct_output(std::move(drawn), screen_cache);
}

bool draw_into_stdscr(ava::tui::ComposerSnapshot const& snapshot)
{
  ava::tui::detail::CompletionMatchCache completion_cache;
  ava::tui::detail::TranscriptLayoutCache transcript_cache;
  ava::tui::detail::ScreenRowCache screen_cache;
  return draw_into_stdscr(snapshot, completion_cache, transcript_cache, screen_cache);
}

std::vector<std::string> window_lines(ava::tui::terminal::BasicWindow const& window)
{
  ava::tui::terminal::Dimension const size = window.getmaxyx();
  ava::tui::terminal::ComplexChar cell;
  std::vector<std::string> lines;
  for (std::uint32_t row = 0; row < size.height(); ++row)
  {
    std::string line;
    for (std::uint32_t column = 0; column < size.width(); ++column)
    {
      if (!window.in_wch({row, column}, cell))
        continue;
      for (wchar_t const character : std::wstring_view{cell.cell_character().data(), cell.cell_character().length()})
      {
        std::array<char, MB_LEN_MAX> bytes;
        std::mbstate_t state{};
        std::size_t const length = std::wcrtomb(bytes.data(), character, &state);
        line += length == static_cast<std::size_t>(-1) ? std::string{"?"} : std::string{bytes.data(), length};
      }
    }
    lines.push_back(std::move(line));
  }
  return lines;
}

std::vector<std::string> side_rail_lines(ava::tui::TuiFrontEnd& frontend, ava::tui::SidebarSnapshot sidebar, std::uint32_t height)
{
  ava::tui::RuntimePresentationState presentation(frontend, {});
  // There are no publications for all of the sidebar data.
  const_cast<ava::tui::SidebarSnapshot&>(presentation.sidebar()) = std::move(sidebar);
  ava::tui::TuiWindowManager manager({});
  ava::tui::TuiSideRail side_rail(manager, presentation);
  std::size_t const column = manager.add_column();
  manager.push_to_column(column, side_rail);
  manager.set_column_area(column, {{0, 0}, {height, ava::tui::TuiSideRail::width}});
  side_rail.enable();
  manager.stage_frame();
  return window_lines(side_rail.input_window());
}

std::string join_plain_lines(std::vector<std::string> const& lines)
{
  std::string text;
  for (auto const& line : lines)
    text += line + '\n';
  return text;
}

std::string join_visible_lines(std::vector<std::string> const& lines)
{
  std::string text;
  for (auto const& line : lines)
    text += strip_sgr(line) + '\n';
  return text;
}

std::size_t count_occurrences(std::string_view text, std::string_view needle)
{
  std::size_t count = 0;
  for (auto offset = text.find(needle); offset != std::string_view::npos; offset = text.find(needle, offset + needle.size()))
    ++count;
  return count;
}

}  // namespace tui_test_support

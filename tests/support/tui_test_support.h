#pragma once

#include "tests/support/test_harness.h"
#include "ava/agent/agent_definition_types.h"
#include "ava/agent/mode.h"
#include "ava/tui/TuiSessionStopRequest.h"
#include "ava/tui/composer.h"
#include "ava/tui/composer_internal.h"
#include "ava/tui/runtime.h"
#include "ava/config/model_config.h"
#include "ava/session/Stats.h"
#include "ava/session/session_store.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ava::tui {
class TuiFrontEnd;
class TuiTimeoutHandler;
struct TuiRuntimeOptions;
} // namespace ava::tui

namespace ava::app {
struct ApplicationCatalogCache;
} // namespace ava::app

namespace tui_test_support {

// Return the frontend of the TuiFrontEndFixture that currently exists, or nullptr when there is none.
//
// The test application returns it from core::Application::tui_frontend(), which production code uses to fetch the frontend.
// There is at most one: a TuiFrontEnd owns the one TuiTimeoutHandler.
[[nodiscard]] ava::tui::TuiFrontEnd* current_tui_frontend() noexcept;

// The frame_due callback of a RuntimeRenderer in a test that paints explicitly (with paint_ready_frame or
// paint_for_handoff): when the frame timer expires it only wakes the loop, instead of painting.
inline void ignore_frame_due() {}

// The fixture owns these optional application-boundary replacements until its
// frontend and all test workers retire. Tests install them before launching work.
// Except on_submit, calls are synchronous on the test's TUI thread; captures must
// outlive every invocation. Empty hooks delegate to the real offline application.
struct TuiFrontEndTestHooks
{
  // TUI thread: supply catalog generations before the projection consumes them.
  std::function<ava::tui::TuiCatalogDelivery()> read_catalog_delivery;
  // TUI thread: supply a trust projection without changing backend permission policy.
  std::function<ava::tui::ProjectTrustSnapshot()> read_project_trust;
  // TUI thread before launch: install request-bound queue callbacks; captured state must survive worker retirement.
  std::function<ava::tui::TuiActiveRunQueues(ava::event::EventEnvelopeSink)> create_active_run_queues;
  // Submission worker: replace provider execution with controlled publication; captures live until the session joins it.
  std::function<ava::tui::TuiSubmitResult(std::string const&, ava::tui::TuiSubmitContext)> on_submit;
  // TUI thread: return validated bindings or a controlled reload failure before publication.
  std::function<ava::core::Result<ava::tui::TuiKeyBindings>()> on_reload_key_bindings;
  // TUI thread: control explicit settings reload results while retaining real preview/application ordering.
  std::function<ava::core::Result<ava::tui::TuiLocalDisplaySettingsResult>()> on_reload_display_settings;
  // TUI thread: supply effective settings used to capture or rebase a preview.
  std::function<ava::tui::TuiLocalDisplaySettings()> display_settings_snapshot;
  // TUI thread before Session construction: supply an owned bridge whose callbacks
  // retain or borrow test storage that outlives Session and notifier retirement.
  std::function<ava::tui::TuiMermaidRenderBridge()> mermaid_bridge;
  // Prepare a test-owned summary generation without starting a provider worker.
  std::function<ava::core::Result<ava::tui::TuiBranchSummarySnapshot>(std::string_view)> on_branch_summary_prepare;
  // Publish controlled progress values when the summary reads its state after a change notification (state_changed).
  std::function<ava::tui::TuiBranchSummarySnapshot()> branch_summary_snapshot;
  // Supply the refreshed session rows that a settled summary restores when its snapshot reports a refreshed catalog.
  std::function<ava::tui::SelectListView()> branch_summary_session_view;
  // Observe confirmation for the exact generation before publishing its next phase.
  std::function<ava::core::Result<bool>(std::uint64_t)> on_branch_summary_confirm;
  // Observe cooperative cancellation independently of eventual terminal settlement.
  std::function<ava::core::Result<bool>(std::uint64_t)> on_branch_summary_cancel;
  // TUI thread: control a local settings action before the real owner publishes its outcome.
  std::function<ava::core::Result<ava::tui::TuiLocalDisplaySettingsResult>(std::string_view)> on_local_display_settings_action;
  // TUI thread: supply path-free catalog rows for the workspace discovery owner.
  std::function<ava::core::Result<ava::tui::SelectListView>()> list_subagents;
  // TUI thread: provide a generation-aware inspector result without sharing backend message storage.
  std::function<ava::core::Result<std::shared_ptr<ava::agent::SubagentInspectorFrame const>>(std::string_view, std::optional<std::uint64_t>)> inspect_subagent;
  // TUI thread: observe the selected job cancellation request and return its narrow presentation outcome.
  std::function<ava::tui::SubagentCancelOutcome(std::string_view)> cancel_subagent;
  // TUI thread: observe promotion intent without changing backend session authority.
  std::function<ava::tui::SubagentPromoteOutcome(std::string_view)> promote_subagent;
  // TUI thread after active cleanup: observe final shutdown while the terminal and fixture still exist.
  std::function<void()> on_before_tui_shutdown;
};

struct TuiTestModel
{
  std::string provider_id = "openai";
  std::string model_id = "gpt-5.5";
  std::string display_name = "gpt-5.5";
  std::optional<bool> supports_reasoning = std::nullopt;
  std::optional<std::vector<std::string>> reasoning_levels = std::nullopt;
  std::optional<std::vector<ava::config::ModelReasoningLevelMapping>> reasoning_level_mappings = std::nullopt;
};

// Test stand-in for the TuiSession that owns the session collaborators under test, such as a RuntimePromptCoordinator.
//
// Construct it with the TuiTimeoutHandler of the test (TuiEventLoopFixture::tui_timeout_handler()), which must outlive it.
// A collaborator that stops the session makes is_stopping() return true, stops that handler's timers and requests
// the shutdown of the test application, just like a real session would.
class SessionStopRequestFixture final : public ava::tui::TuiSessionStopRequest
{
 public:
  explicit SessionStopRequestFixture(ava::tui::TuiTimeoutHandler& timeout_handler) : TuiSessionStopRequest(timeout_handler) { }
};

// Owns the canonical backend session before registering its stable ModelSelection
// address with a real frontend. The declaration order in Impl keeps the frontend
// alive until after the registered session data has been destroyed.
class TuiFrontEndFixture final
{
 public:
  explicit TuiFrontEndFixture(TuiTestModel model = {});
  explicit TuiFrontEndFixture(ava::tui::TuiRuntimeOptions options);
  TuiFrontEndFixture(ava::tui::TuiRuntimeOptions options, ava::app::ApplicationCatalogCache catalog_cache);
  TuiFrontEndFixture(TuiFrontEndFixture const&) = delete;
  TuiFrontEndFixture& operator=(TuiFrontEndFixture const&) = delete;
  TuiFrontEndFixture(TuiFrontEndFixture&&) = delete;
  TuiFrontEndFixture& operator=(TuiFrontEndFixture&&) = delete;
  ~TuiFrontEndFixture();

  [[nodiscard]] ava::tui::TuiFrontEnd* frontend() noexcept;
  // The one TuiTimeoutHandler, owned by the frontend: construct a TuiEventLoopFixture with it (it borrows it).
  [[nodiscard]] ava::tui::TuiTimeoutHandler& tui_timeout_handler() noexcept;
  // Access optional application-boundary overrides used by focused runtime-controller tests.
  [[nodiscard]] TuiFrontEndTestHooks& hooks() noexcept;
  // Append a committed todowrite snapshot to the fixture's current backend session.
  void seed_committed_todos(std::vector<ava::agent::TodoItem> todos);
  [[nodiscard]] std::pair<std::string, std::string> selected_model_metadata();
  [[nodiscard]] std::pair<std::string, bool> git_branch_metadata();
  [[nodiscard]] std::pair<std::string, bool> workspace_root_metadata();
  [[nodiscard]] std::pair<std::string, bool> current_directory_metadata();
  [[nodiscard]] std::pair<std::string, bool> prompt_mode_metadata();
  [[nodiscard]] std::pair<std::string, bool> context_source_count_metadata();
  // Consume independently tracked session identity display updates.
  [[nodiscard]] std::pair<std::string, bool> session_id_metadata();
  [[nodiscard]] std::pair<std::string, bool> session_path_metadata();
  // Copy canonical options while retaining the nested options read guard.
  [[nodiscard]] ava::session::SessionStoreOptions session_store_options();
  void set_model(TuiTestModel model);
  void set_git_branch(std::string branch);
  void set_directories(std::filesystem::path workspace_root, std::filesystem::path current_directory,
                       std::vector<std::filesystem::path> additional_writable_dirs = {});
  void set_prompt_metadata(ava::agent::Mode mode, std::size_t context_source_count);
  // Notify the frontend without changing canonical identity values.
  void touch_session_identity();
  // Change only the canonical store identity, without replacing unrelated registered values.
  void set_session_identity_metadata(std::string session_id);
  // Replace all three bounded fields of the canonical selected-agent metadata.
  void set_selected_agent_metadata(std::string name, ava::agent::AgentDefinitionProvenance provenance, ava::agent::AgentToolPreset tool_preset);
  // Notify the frontend without changing canonical selected-agent metadata.
  void touch_agent_selection();
  // Change only canonical context-window metadata for projection and percentage tests.
  void set_context_window_tokens(std::optional<long long> context_window_tokens);
  void set_reasoning(std::optional<std::string> level);
  void set_active_token_estimates(std::optional<std::size_t> history_tokens, std::optional<std::size_t> system_prompt_tokens = 0);
  void set_session_stats(ava::session::Stats stats);
  [[nodiscard]] bool replace_session_with_active_token_estimates(std::size_t history_tokens, std::size_t system_prompt_tokens = 0);
  [[nodiscard]] bool replace_session_with_git_branch(std::string branch);
  [[nodiscard]] bool replace_session_with_directories(std::filesystem::path workspace_root, std::filesystem::path current_directory);
  [[nodiscard]] bool replace_session_with_prompt_metadata(ava::agent::Mode mode, std::size_t context_source_count);
  [[nodiscard]] bool replace_session_with_agent_metadata(std::string name, ava::agent::AgentDefinitionProvenance provenance,
                                                         ava::agent::AgentToolPreset tool_preset);
  // Replace the registered session with a newly opened ephemeral identity.
  [[nodiscard]] bool replace_session_identity();
  // Replace all capability inputs used by supported_reasoning_levels; inherited built-in mappings are deliberately cleared.
  void set_reasoning_capabilities(std::optional<bool> supports_reasoning, std::vector<std::string> reasoning_levels);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

struct ScopedTerminalCapabilityProfile
{
  explicit ScopedTerminalCapabilityProfile(std::string term_program_value);

  ScopedEnvVar term;
  ScopedEnvVar term_program;
  ScopedEnvVar terminal_emulator;
  ScopedEnvVar tmux;
  ScopedEnvVar kitty_window_id;
  ScopedEnvVar ghostty_resources_dir;
  ScopedEnvVar wezterm_pane;
  ScopedEnvVar warp_session_id;
  ScopedEnvVar warp_terminal_session_uuid;
  ScopedEnvVar iterm_session_id;
  ScopedEnvVar wt_session;
  ScopedEnvVar tmux_hyperlinks;
};

// Draw the rows of `snapshot` that changed since `screen_cache` was last committed into stdscr, using `completion_cache` and
// `transcript_cache`, then write the direct output of that frame and commit it to `screen_cache`.
//
// The terminal is not updated (stdscr is not even staged): test the result by reading back the cells of stdscr.
// Returns false when writing the direct output failed.
[[nodiscard]] bool draw_into_stdscr(ava::tui::ComposerSnapshot const& snapshot, ava::tui::detail::CompletionMatchCache& completion_cache,
                                    ava::tui::detail::TranscriptLayoutCache& transcript_cache, ava::tui::detail::ScreenRowCache& screen_cache);
// Draw every row of `snapshot` into stdscr, as above, starting with empty caches.
[[nodiscard]] bool draw_into_stdscr(ava::tui::ComposerSnapshot const& snapshot);

// Return the text of every row of `window`, as UTF-8 and including trailing spaces.
[[nodiscard]] std::vector<std::string> window_lines(ava::tui::terminal::BasicWindow const& window);
// Let a TuiSideRail of `height` rows render `sidebar` and the session data of `frontend`, and return the text of its rows (see window_lines).
//
// The terminal is not updated. Must be called by the TUI thread, outside of a frame.
[[nodiscard]] std::vector<std::string> side_rail_lines(ava::tui::TuiFrontEnd& frontend, ava::tui::SidebarSnapshot sidebar, std::uint32_t height);

std::vector<ava::tui::SlashCommandItem> const& standard_slash_commands();
ava::tui::SlashCommandItem const* find_slash_command_item(std::vector<ava::tui::SlashCommandItem> const& items, std::string_view command);
bool slash_argument_completion_matches(ava::tui::SlashCommandArgumentCompletion const& completion, std::size_t argument_index, std::string_view value,
                                       std::vector<std::string> const& required_previous_args = {});
bool has_slash_argument_completion(ava::tui::SlashCommandItem const* item, std::size_t argument_index, std::string_view value,
                                   std::vector<std::string> const& required_previous_args = {});
std::string_view tree_action_key_bindings_json() noexcept;
std::vector<std::string> plain_lines(std::vector<std::string> lines);
std::string join_plain_lines(std::vector<std::string> const& lines);
std::string join_visible_lines(std::vector<std::string> const& lines);
std::size_t count_occurrences(std::string_view text, std::string_view needle);

}  // namespace tui_test_support

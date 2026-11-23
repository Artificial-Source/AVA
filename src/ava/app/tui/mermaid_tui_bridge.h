// Adapts application-owned Mermaid rendering into payload callbacks and completion notification for the TUI.
#pragma once

#include "ava/app/mermaid_render_coordinator.h"
#include "ava/app/tui/tui_display_settings.h"
#include "ava/tui/runtime.h"
#include "ava/core/result.h"
#include "threadsafe/threadsafe.h"

#include <cstdint>
#include <memory>

namespace ava::app {

struct MermaidTuiPresentationConfiguration
{
  std::uint64_t epoch = 0;
  bool enabled = false;

  AVA_DEBUG_PRINT_MEMBERS_ON
};

// Application-owned adapter retained by shared callback captures in TuiMermaidRenderBridge.
// Every member function except the destructor runs on the TUI thread; configuration_ is only used by that one thread.
// The coordinator is never replaced, and this shared bridge outlives every exported callback.
// Final destruction joins the worker after callback owners retire;
// a worker notification must never destroy the bridge or request its own join.
class MermaidTuiBridge final : public std::enable_shared_from_this<MermaidTuiBridge>
{
 public:
  // Application setup thread: construct a coordinator at epoch one; shared ownership is required because
  // exported callbacks keep the adapter alive. Coordinator creation failure throws core::Error.
  [[nodiscard]] static std::shared_ptr<MermaidTuiBridge> create(MermaidDisplaySettings const& settings);
  // Exported callbacks share one stable adapter and coordinator until their references retire.
  MermaidTuiBridge(MermaidTuiBridge const&) = delete;
  MermaidTuiBridge& operator=(MermaidTuiBridge const&) = delete;
  // Final owning thread after callback references retire: idempotently shut down and join application worker
  // before member teardown.
  ~MermaidTuiBridge();

  // TUI thread: validate/reconfigure coordinator before publishing a new epoch/settings pair.
  [[nodiscard]] ava::core::VoidResult apply(MermaidDisplaySettings const& settings);
  // TUI thread: copy coherent enabled/epoch facts; returned value retains no mutable bridge state.
  [[nodiscard]] MermaidTuiPresentationConfiguration presentation_configuration() const noexcept;
  // Application/TUI setup: create callbacks that each retain shared adapter lifetime and copy initial
  // configuration; no UI owner is captured.
  [[nodiscard]] ava::tui::TuiMermaidRenderBridge tui_bridge();
  // TUI thread: mark admission closed, and join coordinator work while adapter resources remain alive.
  void shutdown() noexcept;

  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT

 private:
  // Construction thread: take coordinator ownership and initial settings before publishing shared callback
  // handles.
  MermaidTuiBridge(std::unique_ptr<MermaidRenderCoordinator> coordinator, MermaidDisplaySettings settings, std::uint64_t epoch);

  // TUI thread: validate epoch/enabled before forwarding owned payload under coordinator serialization.
  [[nodiscard]] ava::tui::TuiMermaidEnqueueResult enqueue(ava::tui::TuiMermaidRenderRequest request) noexcept;
  // TUI thread: best-effort cancellation; false may leave a completion pending, so caller must still
  // drain retired identities.
  [[nodiscard]] bool cancel(std::uint64_t identity, std::uint64_t config_epoch) noexcept;
  // TUI thread: take the completed results.
  // Throws std::bad_alloc when out of memory; no result is consumed then.
  // Reserve bounded output storage before removing results; once taken, owned
  // completion text moves into that storage without allocation or lost identities.
  [[nodiscard]] std::vector<ava::tui::TuiMermaidRenderCompletion> drain();
  // TUI setup/teardown: registration can synchronously notify a backlog outside
  // the coordinator lock. Copied callbacks may run concurrently and outlive unregister;
  // they must not borrow UI owners or destroy/join their own rendering worker.
  void set_completion_notifier(std::function<void()> notifier);

  // Exclusive stable worker owner, never replaced or reset during bridge life.
  std::unique_ptr<MermaidRenderCoordinator> const coordinator_;

  // The configuration that is in effect, and whether the bridge still accepts requests.
  struct Configuration
  {
    // Last successfully applied settings; equality avoids unnecessary epoch invalidation.
    MermaidDisplaySettings settings;
    // Configuration identity advanced only after successful reconfiguration; exhaustion rejects further changes.
    std::uint64_t epoch = 0;
    // One-way admission latch; settings/admission calls reject after shutdown begins.
    bool shutdown = false;

    AVA_DEBUG_PRINT_MEMBERS_ON
  };
  using configuration_ts = threadsafe::Unlocked<Configuration, threadsafe::policy::OneThread>;

  // Only accessed by the TUI thread; debug builds assert that a single thread accesses it.
  // The constructor initializes it without accessing it, so constructing the bridge on another thread is fine.
  configuration_ts configuration_;
};

}  // namespace ava::app

// Adapts synchronized plugin transport to session-owned TUI surfaces.
#pragma once

#include "TuiWakeup.h"
#include "ava/debug/print_members_on.h"
#include "ava/tui/runtime_plugin_ui.h"
#include "ava/tui/terminal.h"

#include <functional>
#include <memory>
#include <optional>
#include <string_view>

namespace ava::tui {

class RuntimePresentationState;

struct ComposerSnapshot;
class RuntimePluginUiCoordinatorState;

// TUI-call-owned summary consumed by ActiveRun to request paint.
struct TuiPluginUiPollResult
{
  // TUI poll reports changed screen data so its caller can request a fresh frame.
  bool changed = false;

  AVA_DEBUG_PRINT_MEMBERS_ON
};

// TUI input result; callers paint changed views and request worker stop as needed.
enum class TuiPluginUiInputResult
{
  Unhandled, // No plugin modal owns the key; ordinary routing may continue.
  Handled, // Modal consumed the key without requiring a repaint.
  Redraw, // Selection/surface changed; the caller must request its next frame.
  RequestStop, // Plugin waits were canceled; ActiveRun must also stop backend work.
};

// Pure submission check: only a canonical direct /plugin run can receive a UI endpoint.
[[nodiscard]] bool is_direct_foreground_plugin_run_submission(std::string_view submitted);

// Session-owned plugin display owner. Workers call only cancel_active here, or weak
// endpoints into the private synchronized state.
// Only the TUI thread reads or updates screen data. The presentation state
// outlives this stable owner. Shutdown stops new requests before
// releasing its token; in-flight calls keep only the shared transport alive.
//
// A plugin request waits for as long as it takes: until the TUI acknowledges or the user answers it, or until the
// submission is canceled or finished. There is no time limit here; a hanging plugin is detected by the plugin runner.
class RuntimePluginUiCoordinator final
{
 public:
  // TUI thread: construct a coordinator that publishes plugin surfaces to presentation and wakes the TUI loop through wakeup.
  //
  // The presentation outlives this coordinator; workers receive only wakeup, which is a weak wake handle, and transport.
  RuntimePluginUiCoordinator(TuiWakeup wakeup, RuntimePresentationState& presentation);
  // TUI thread: close transport and clear surfaces before its members are destroyed.
  // Retained endpoints may survive; their weak locks can only reach closed transport.
  ~RuntimePluginUiCoordinator();

  // Not copyable: one owner controls the display for this transport.
  RuntimePluginUiCoordinator(RuntimePluginUiCoordinator const&) = delete;
  RuntimePluginUiCoordinator& operator=(RuntimePluginUiCoordinator const&) = delete;

  // TUI thread: admit only a canonical direct plugin command with invocation identity.
  // Returned endpoints bind this generation but retain no screen owner.
  [[nodiscard]] std::optional<TuiPluginUiEndpoint> begin_submission(std::string_view submitted, std::string invocation_id);
  // TUI thread: validate geometry, then consume a finite transport batch.
  // Host conflicts reject modal views; dock updates still apply.
  [[nodiscard]] TuiPluginUiPollResult poll(bool host_modal_conflict);
  // TUI-thread geometry guard shared by resize, poll/render, and input dispatch.
  // Unfittable plugin surfaces invalidate their binding, resolve any modal as
  // Cancel, and are removed from the snapshot.
  [[nodiscard]] bool cancel_unfittable_surfaces();
  // TUI thread: revalidate fit before using buffered navigation/answer input. Modal
  // resolution transfers a reply to transport; callers handle the returned paint/stop work.
  [[nodiscard]] TuiPluginUiInputResult handle_input(InputEvent const& event);
  // Either thread: stop accepting requests and release waits without allocation.
  // A flag asks the next TUI poll to clear surfaces; this call never touches screen data.
  void cancel_active();
  // TUI-thread completion clears plugin screen data before
  // the worker future is joined or application state is applied.
  void finish_submission();
  // TUI thread: permanently close transport, release runtime identity
  // and remove ephemeral surfaces before destruction.
  void shutdown();

  // One-shot deterministic seams for enqueue/poll ordering tests. Production
  // callers never set them; enqueue hooks run after releasing the state lock.
  void set_after_enqueue_for_test(std::function<void()> hook);
  // TUI test setup: replace the one-shot callback observing a detached poll batch;
  // it runs outside the state lock so tests can arrange cancellation races.
  void set_after_queue_swap_for_test(std::function<void(std::size_t)> hook);

  // Print on the TUI thread: the presentation reference and opaque transport/token
  // pointers reveal identity only. The private synchronized request state has no
  // content printer, so printing never reads its queues or worker callbacks.
  AVA_DEBUG_PRINT_MEMBERS_ON

 private:
  // Session borrow accessed only by TUI methods; endpoint lambdas never capture it.
  RuntimePresentationState& presentation_;
  // Worker endpoint calls retain shared synchronized state until their modal wait
  // ends. Endpoints hold weak references and cannot keep requests open after shutdown.
  std::shared_ptr<RuntimePluginUiCoordinatorState> state_;
  // Coordinator's shared identity is exposed weakly in endpoints. Reset at shutdown
  // invalidates lifetime checks without keeping the coordinator or screen data alive.
  std::shared_ptr<void const> runtime_token_;
};

}  // namespace ava::tui

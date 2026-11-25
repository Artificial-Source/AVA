#pragma once

#include "ExitCode.h"
#include "command_line.h"
#include "ava/core/Application.h"
#include "ava/config/xdg_paths.h"
#include "ava/process/scope.h"
#include "ava/process/supervisor.h"

#include <optional>
#include <memory>
#include <string_view>
#include "debug.h"
#ifdef CWDEBUG
#include <memory>
#endif

namespace ava::debug {
// Forward declaration.
class LibcwdOutputSink;
} // namespace ava::debug

namespace ava::frontend {
// Forward declaration.
class FrontEnd;
} // namespace ava::frontend

namespace ava::app {
#ifdef CWDEBUG
// Forward declaration.
class DebugTerminal;
#endif
// Forward declarations.
class Interactive;
class TuiFrontEnd;

class Application final : public core::Application
{
 private:
  ExitCode exit_code_;
  std::shared_ptr<ava::process::Supervisor> supervisor_;
  std::optional<ava::process::ProcessScopeV1> application_process_scope_;
  // Everything that only exists while AVA runs as an interactive TUI; null at any other time.
  // Only changed by the main thread, while no other thread uses it: see set_interactive and reset_interactive.
  std::unique_ptr<Interactive> interactive_;
#ifdef CWDEBUG
  static std::unique_ptr<debug::LibcwdOutputSink> s_output_sink_;
  static std::unique_ptr<DebugTerminal> s_debug_terminal_;
  static bool prepare_debug();
#endif

 public:
  Application();
  ~Application();

  // Run the application. Called from `main`, which returns the result.
  void run(int argc, char** argv);

  // Return the one AVA process Application.
  //
  // Hides core::Application::instance() so that code in ava::app reaches the members below.
  static Application& instance() { return static_cast<Application&>(core::Application::instance()); }

  [[nodiscard]] std::string_view application_name() const noexcept override { return "AVA"; }

  // Return the interactive state of the running interactive TUI.
  //
  // Only valid between set_interactive() and reset_interactive(); any thread may call it during that period.
  static Interactive& interactive()
  {
    Interactive* interactive = instance().interactive_.get();
    // Only call interactive() while AVA runs the interactive TUI: after set_interactive() and before reset_interactive()
    // started. Code that runs while Interactive is constructed or destroyed must use the references it was given instead.
    ASSERT(interactive != nullptr);
    return *interactive;
  }

  // Return the TUI frontend of the running interactive TUI.
  //
  // Hides core::Application::tui_frontend() so that code in ava::app gets the derived app::TuiFrontEnd.
  // Has the same validity as interactive().
  static TuiFrontEnd& tui_frontend();

  // Main thread: take ownership of interactive, before the TUI thread is started, and return it.
  Interactive& set_interactive(std::unique_ptr<Interactive> interactive);

  // Main thread: destroy the interactive state, after the TUI thread was joined.
  //
  // interactive() is no longer valid once this was called, also not during the destruction.
  void reset_interactive() noexcept;

  // Main thread: sleep until request_shutdown() is called, then terminate frontend.
  //
  // Returns once frontend.terminate() returned, which means that the TUI thread left its event loop
  // and no longer dispatches events; the caller must still join that thread.
  void wait_for_shutdown(frontend::FrontEnd const& frontend);

  // Get the final exit code for main.
  ExitCode exit_code() const { return exit_code_; }

  // Can't print ava::core::Application.
  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT

 private:
  // Implementation of core::Application::tui_frontend().
  tui::TuiFrontEnd& get_tui_frontend() override final;

  void dispatch_immediate(ImmediateInvocation const& command);
  // Run the `ava connect` invocation command, storing the credential below paths.
  //
  // Throws an ava::app::AIAlert::ExitCode when no credential could be stored.
  void dispatch_connect(ConnectInvocation const& command, ava::config::XdgPaths const& paths);
  void dispatch_runtime(RuntimeInvocation command, ava::config::XdgPaths paths);
};

}  // namespace ava::app

// Enters the terminal session and retires application work on every exit path.
#include "sys.h"
#include "TuiFrontEnd.h"
#include "TuiSession.h"
#include "composer_internal.h"
#include "runtime_input_internal.h"
#include "terminal.h"
#include "terminal/Context.h"
#include "theme.h"
#include "ava/core/Application.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <optional>
#include <string_view>
#include <utility>
#include "debug.h"

namespace ava::tui {

namespace {

// Startup probe budget; per-read terminal decoding can overrun this outer deadline.
constexpr auto kTerminalBackgroundProbeDeadline = std::chrono::milliseconds(50);

// TUI startup only: borrow an environment value through the immediate probe
// decision; no caller may retain it across environment mutation.
std::optional<std::string_view> optional_environment_view(char const* name)
{
  auto const* value = std::getenv(name);
  if (value == nullptr)
    return std::nullopt;
  return std::string_view(value);
}

// TUI startup before first paint: probe only eligible terminals and replay
// unrelated input afterward. Late replies must not change an already shown theme.
void maybe_probe_terminal_background_appearance(terminal::Context& terminal_context)
{
  if (!tui_theme_needs_terminal_background_probe())
    return;

  auto const tmux = optional_environment_view("TMUX");
  auto const term = optional_environment_view("TERM");
  if (!terminal_background_probe_environment_allows_query(tmux, term))
    return;

  arm_terminal_background_response_handler();
  if (terminal_context.query_background_color())
    runtime_input::drain_startup_probe_input(kTerminalBackgroundProbeDeadline);
  disarm_terminal_background_response_handler();
}

// Stack-owned by TuiFrontEnd::run on the TUI thread. Both normal session exit
// and early unwinding use this guard, but application shutdown runs at most once.
// The frontend outlives the guard and all work joined by its hook.
class RuntimeBeforeShutdownGuard
{
 public:
  // TUI thread: create the guard before any startup operation can fail.
  RuntimeBeforeShutdownGuard() = default;
  // Not copyable: one guard owns the single shutdown attempt for this run.
  RuntimeBeforeShutdownGuard(RuntimeBeforeShutdownGuard const&) = delete;
  RuntimeBeforeShutdownGuard& operator=(RuntimeBeforeShutdownGuard const&) = delete;
  // TUI thread: cover every early exit; invoke suppresses repeated attempts.
  ~RuntimeBeforeShutdownGuard() { static_cast<void>(invoke()); }

  // TUI thread: mark attempted before entering application code so exceptions
  // or reentry cannot trigger a second shutdown. False reports a thrown hook.
  [[nodiscard]] bool invoke() noexcept
  {
    // Set the latch before calling out: even a throwing hook has been attempted.
    if (invoked_)
      return true;
    invoked_ = true;
    try
    {
      core::Application::tui_frontend().on_before_tui_shutdown();
      return true;
    }
    catch (...)
    {
      return false;
    }
  }

  // This is an anonymous namespace - we can't generate print_members.
  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT

 private:
  bool invoked_ = false; // TUI-thread attempt latch, set before calling potentially throwing application code.
};

// Stack-owned TUI cleanup for terminal image overlays. The initialized Context
// outlives this guard; session destruction precedes graphics cleanup.
class ComposerTerminalGraphicsGuard
{
 private:
  terminal::Context& terminal_context_; // TUI-thread borrowed terminal used only during final overlay cleanup.

 public:
  // TUI thread: acquire cleanup responsibility after Context initialization.
  ComposerTerminalGraphicsGuard(terminal::Context& terminal_context) : terminal_context_(terminal_context) { }
  // Not copyable: exactly one guard clears the overlays for this session scope.
  ComposerTerminalGraphicsGuard(ComposerTerminalGraphicsGuard const&) = delete;
  ComposerTerminalGraphicsGuard& operator=(ComposerTerminalGraphicsGuard const&) = delete;
  // TUI thread after session retirement: erase overlays while Context still lives.
  ~ComposerTerminalGraphicsGuard() { detail::clear_composer_terminal_graphics(terminal_context_); }

  // This is an anonymous namespace - we can't generate print_members.
  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT
};

// Stack-owned TUI-thread OSC 11 detection and startup-input FIFO cleanup. Reset before
// each interactive TUI session and again on every exit so sequential sessions and
// tests never inherit a prior probe result or queued startup events.
class TerminalBackgroundDetectionGuard
{
 public:
  // TUI thread: discard prior-session probe state before accepting startup replies.
  TerminalBackgroundDetectionGuard()
  {
    disarm_terminal_background_response_handler();
    reset_detected_terminal_background_appearance();
    runtime_input::reset_input_decoder();
  }

  // Not copyable: one scope owns probe cleanup and queued startup input.
  TerminalBackgroundDetectionGuard(TerminalBackgroundDetectionGuard const&) = delete;
  TerminalBackgroundDetectionGuard& operator=(TerminalBackgroundDetectionGuard const&) = delete;

  // TUI thread: stop accepting probe replies before clearing queued startup input.
  ~TerminalBackgroundDetectionGuard()
  {
    disarm_terminal_background_response_handler();
    reset_detected_terminal_background_appearance();
    runtime_input::reset_input_decoder();
  }

  // This is an anonymous namespace - we can't generate print_members.
  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT
};

}  // namespace

//static
std::thread::id TuiFrontEnd::s_tui_thread_;

// Enter the private composer implementation after the application has registered frontend data.
app::ExitCode TuiFrontEnd::run()
{
  DoutEntering(dc::notice, "TuiFrontEnd::run()");
  using EventLoop = utils::threading::EventLoop;
  EventLoop& event_loop = *event_loop_;
  s_tui_thread_ = std::this_thread::get_id();

  try
  {
    // Install the application cleanup obligation before initialization can fail.
    // Inner session/graphics scopes retire first.
    RuntimeBeforeShutdownGuard before_shutdown;

    core::Application& application = core::Application::instance();
    core::Signals& signals_manager = application.signals_manager();

#ifdef CWDEBUG
    // Uncomment this to open a new terminal with gdb when the TUI thread is started.
    //application.attach_gdb();
#endif

    // Restore the default disposition so ncurses can install its SIGTSTP handler.
    // This also unblocks SIGTSTP on this thread; other threads keep it blocked.
    signals_manager.default_handlers({SIGTSTP});
    application.initialize_terminal_context();
    terminal::Context& terminal_context = application.terminal_context();

    // SIGINT, SIGTERM and SIGWINCH stay blocked in every thread: the event loop reads them below.
    // ncurses (initialized above) left SIGINT and SIGTERM ignored, but replaced SIG_IGN of SIGWINCH with its own handler;
    // because SIGWINCH is blocked everywhere, that handler never runs.
    signals_manager.default_handlers({SIGHUP});

    // Kitty images that were placed by the composer stay visible in the terminal until they are explicitly deleted.
    // Delete them when leaving this scope, whether normally or by exception.
    // Construct this guard before the TuiSession below, so that the images are only deleted after the session that draws them is gone.
    ComposerTerminalGraphicsGuard graphics_cleanup(terminal_context);

    // Read the user's key bindings and display settings from their configuration files.
    // Failing to load either is not fatal: the defaults remain in effect and the error
    // message is collected in initial_status_line, which is passed to the TuiSession below.
    //
    // Do this first because applying the cursor settings and deciding whether to
    // probe the terminal background, below, both depend on the loaded display settings.
    std::string initial_status_line = load_key_bindings();
    load_display_settings(initial_status_line);
    terminal_context.apply_cursor_settings(cursor_settings());

    // If the theme is set to automatic, ask the terminal for its background color so that the theme can match it.
    // The query is not sent when running inside tmux.
    //
    // This happens only once, after the terminal was initialized and before anything is drawn.
    // There is no new query after a suspend/resume and a reply that arrives too late is ignored,
    // so that the automatically selected theme cannot change once it is on screen.
    TerminalBackgroundDetectionGuard terminal_background_detection;
    // Initializing the terminal, above, possibly read input that the user typed. Queue that before anything else reads input,
    // but after the construction of terminal_background_detection, which clears that queue.
    runtime_input::queue_buffered_keyboard_input();
    maybe_probe_terminal_background_appearance(terminal_context);

    // Register the remaining events before the first wait: the terminal input fd, the arrival of a terminal signal or a terminal
    // resize, and one Event with which another thread that starts a timer makes this thread recalculate until when it may sleep.
    // The software Events that must exist before run() (such as the event-clients Event) were already registered by the constructor.
    // The order of registration is the priority of the Events (see TuiFrontEnd::event_loop_): keep that list up to date.
    [[maybe_unused]] EventLoop::Event const input_event = event_loop.watch_fd(::fileno(terminal_context.input_stream()), EventLoop::PollEvents::read);
    // SIGINT is missing from the reserved signals when a debugger was attached at startup; it then stays with the debugger.
    EventLoop::Event const signals_event = event_loop.watch_signals(signals_manager.reserved({SIGINT, SIGTERM, SIGWINCH}));
    EventLoop::Event const timer_started_event = event_loop.watch_event();

    Dout(dc::tuievents, "Terminal input event has index " << EventLoop::index(input_event));
    Dout(dc::tuievents, "Signals event has index " << EventLoop::index(signals_event));
    Dout(dc::tuievents, "Event clients event has index " << EventLoop::index(event_clients_event_));
    Dout(dc::tuievents, "Run prompt event has index " << EventLoop::index(run_prompt_event_));
    Dout(dc::tuievents, "Run plugin UI event has index " << EventLoop::index(run_plugin_ui_event_));
    Dout(dc::tuievents, "Run events event has index " << EventLoop::index(run_events_event_));
    Dout(dc::tuievents, "Run result event has index " << EventLoop::index(run_result_event_));
    Dout(dc::tuievents, "Mermaid event has index " << EventLoop::index(mermaid_event_));
    Dout(dc::tuievents, "Timer started event has index " << EventLoop::index(timer_started_event));
    Dout(dc::tuievents, "Branch summary event has index " << EventLoop::index(branch_summary_event_));
    Dout(dc::tuievents, "Subagents event has index " << EventLoop::index(subagents_event_));
    Dout(dc::tuievents, "Terminal input pending event has index " << EventLoop::index(terminal_input_pending_event_));

    timeout_handler_.attach(TuiWakeup(event_loop_, timer_started_event));

    //FIXME: TuiSession is a monolith that must be dissolved: it owns every UI object, routes all terminal input through
    // one fixed-priority chain of its own handlers, forwards the software Events to its members, and everything paints
    // through the one shared RuntimePresentationState and RuntimeRenderer. The goal is independent objects that render
    // themselves and handle terminal input when they have focus, with this loop doing the dispatching.
    TuiSession session(*this, terminal_context, initial_status_line, timeout_handler_);
    session.start();

    // The only exit of this loop is a termination requested by the application (see terminate()).
    for (;;)
    {
      // Run the timers that are due. This also catches deadlines that passed while the previous events were being handled,
      // before this thread would otherwise go to sleep.
      std::optional<TuiTimeoutHandler::Clock::time_point> const deadline = timeout_handler_.expire(TuiTimeoutHandler::Clock::now());

      // Wait for the next Event. A deadline in the past, of a timer that was started during this turn, makes this a poll that does not block.
      // Terminal input is never left behind above the descriptor at this point: TuiTerminalInputHandler::input_pending read until
      // it found no input, or terminal_input_wakeup() was notified, which makes this wait return at once. Input that was read
      // while the descriptor was blocked is held back by the handler, until the release of the last block notifies that wakeup.
      if (deadline)
        event_loop.wait_until(*deadline);
      else
        event_loop.wait();

      // Get the WaitResult.
      EventLoop::WaitResult const& wait_result = event_loop.result();
      EventLoop::EventMask events = wait_result.events();
      if (events.any())
      {
        for (auto event : events)
        {
          EventLoop::Index index = EventLoop::index(event);
          //FooBar& foobar = my_array[index];
          if (event_loop.is_fd_event(event))
          {
            int const fd = wait_result.fd(index);
            EventLoop::ReadyEvents const ready_events = wait_result.ready_events(index);
            terminal_input_handler_.input_ready(session, fd, ready_events, session.active_run_controller(), session.active_run_input(),
                                                session.input_dispatcher(), session.prompt_coordinator());
          }
          else if ((event & signals_event).any())
          {
            if (wait_result.signal_received(SIGWINCH))
              session.terminal_resized();
            // Handle at most one terminal signal per wakeup. SIGTERM subsumes a SIGINT that arrived together with it.
            // Note that SIGINT and SIGTERM are handled the same at the moment: the terminal is in raw mode, so Ctrl-C
            // arrives as a key and either signal can only have been sent by another process to terminate this one.
            if (wait_result.signal_received(SIGTERM))
              session.terminal_signal_received(SIGTERM);
            else if (wait_result.signal_received(SIGINT))
              session.terminal_signal_received(SIGINT);
          }
          // The remaining Events are software Events. The timer-started Event is never blocked; a modal object may have
          // blocked the others. Ask per Event, not once per wakeup: an Event dispatched above may have blocked those that follow it.
          else if ((event & timer_started_event).any() || event_block_manager_.queue_blocked(event))
          {
            // Nothing to do. For the timer-started Event: the next call to expire, at the start of the loop, takes the new
            // deadline into account. For a blocked Event: event_block_manager_ notifies it again once it is unblocked.
          }
          else if ((event & branch_summary_event_).any())
          {
            // The branch-summary worker published a new state.
            session.branch_summary_changed();
          }
          else if ((event & subagents_event_).any())
          {
            // A subagent changed.
            session.subagents_changed();
          }
          else if ((event & run_prompt_event_).any())
          {
            // A prompt request was queued, a stop was requested or a prompt completed.
            session.service_run_prompt();
          }
          else if ((event & run_plugin_ui_event_).any())
          {
            // The plugin transport changed, or the terminal was resized.
            session.poll_run_plugin_ui();
          }
          else if ((event & run_events_event_).any())
          {
            // The worker queued events (or a previous batch left some behind).
            session.consume_run_events();
          }
          else if ((event & run_result_event_).any())
          {
            // The worker published its final result.
            session.complete_run();
          }
          else if ((event & mermaid_event_).any())
          {
            // A diagram finished rendering, or what the Mermaid presentation depends on changed.
            session.mermaid_changed();
          }
          else if ((event & terminal_input_pending_event_).any())
          {
            // Terminal input may be waiting above the descriptor (see terminal_input_wakeup).
            terminal_input_handler_.input_pending(session, session.active_run_controller(), session.active_run_input(), session.input_dispatcher(),
                                                  session.prompt_coordinator());
          }
          else if ((event & event_clients_event_).any())
          {
            // A registered TuiEventClient was triggered.
            event_clients_registry_.process_event_clients();
          }
        }
      }
      else if (wait_result.status() == EventLoop::WaitStatus::terminated)
        break;
    }

    return session.shutdown(std::bind_front(&RuntimeBeforeShutdownGuard::invoke, &before_shutdown));
  }
  catch (...)
  {
    // The main thread blocks in terminate() until this thread acknowledges the termination.
    // Hence a TUI thread that leaves early must ask for the shutdown and keep waiting until then.
    core::Application::instance().request_shutdown();
    do
      event_loop.wait();
    while (event_loop.result().status() != EventLoop::WaitStatus::terminated);
    throw;
  }
}

// Thread-safe: the only member used is event_loop_, which is set by the constructor and never changes,
// and EventLoop::terminate is meant to be called by a thread other than the one running the loop.
void TuiFrontEnd::terminate() /*threadsafe-*/ const
{
  DoutEntering(dc::notice, "TuiFrontEnd::terminate()");
  event_loop_->terminate();
}

// TUI thread between dispatch steps: replace the map in place so existing const
// borrows stay valid. Presentation refreshes the associated hints after this call.
void TuiFrontEnd::apply_key_bindings(TuiKeyBindings bindings)
{
  key_bindings_ = std::move(bindings);
}

std::array<std::string, 3> TuiFrontEnd::read_settings_model_labels()
{
  // These refreshes consume change flags. Read them together only when the Model
  // section is rebuilt, and copy the labels before returning to its row builder.
  auto const provider = model_selection().provider_refresh();
  auto const model = model_selection().model_refresh();
  auto const reasoning = model_selection().reasoning_refresh();
  return {provider.value, model.value, reasoning.value};
}

// Load startup bindings into TUI-owned state and return only formatted failure status.
std::string TuiFrontEnd::load_key_bindings()
{
  std::string keybind_status;
  if (auto loaded = ava::tui::load_key_bindings(keybinds_json_path()); loaded)
    key_bindings_ = std::move(*loaded);
  else
    keybind_status = loaded.error().format();
  return keybind_status;
}

} // namespace ava::tui

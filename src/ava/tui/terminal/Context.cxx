#include "sys.h"
#include "ColorPalette.h"
#include "Context.h"
#include "ava/tui/config.h"
#include "utils/to_string.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <clocale>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <limits>
#include <poll.h>
#include <unistd.h>
#if CW_DEBUG
#include <thread>
#endif

// This header must be included last.
#include "private_convert.h"

namespace ava::tui::terminal {
namespace {

constexpr std::string_view kQueryBackgroundColor = "\x1b]11;?\x1b\\";

} // namespace

Context::Context(utils::Badge<core::Application>) : default_rendition_(ColorPair{{}, 0})
{
}

#if CW_DEBUG
// This is a global variable so it can be easily accessed from anywhere.
std::thread::id s_tui_thread_id;

bool is_tui_thread()
{
  return s_tui_thread_id == std::this_thread::get_id();
}
#endif

void Context::initialize(FILE* outfd, FILE* infd)
{
  DoutEntering(dc::notice, "Context::initialize(" << outfd << ", " << infd << ")");

  // Only initialize the terminal::Context once.
  ASSERT(!initialized_);

#if CW_DEBUG
  // Initialize s_tui_thread_id.
  s_tui_thread_id = std::this_thread::get_id();
#endif

  // Initialize and use ncurses only on the thread just registered as the TUI thread.
  ASSERT(is_tui_thread());

  setlocale(LC_ALL, "");

  // From https://invisible-island.net/ncurses/man/curs_util.3x.html
  // use_env   use_tioctl   Summary
  // TRUE      TRUE         ncurses updates LINES and COLUMNS based on operating system calls.
  ::use_env(TRUE);
  ::use_tioctl(TRUE);

  // If one of the arguments is nullptr then so must be the other one.
  ASSERT((outfd == nullptr) == (infd == nullptr));
  // Use initscr or newterm?
  bool use_initscr = outfd == nullptr;
  input_file_ = use_initscr ? stdin : infd;
  output_file_ = use_initscr ? stdout : outfd;

  if (use_initscr)
    initscr();
  else
  {
    BasicScreen first_screen(nullptr, outfd, infd);
    first_screen_ = std::move(first_screen);
  }

  // Preserve ncurses' environment-derived value when the user explicitly configured ESCDELAY.
  // Otherwise replace its one-second default with AVA's shorter standalone-Escape delay.
  if (std::getenv("ESCDELAY") == nullptr)
    static_cast<void>(::set_escdelay(config::default_terminal_escape_delay_ms));

  // Determine available capabilities.
  char* cap = tigetstr("cvvis");
  has_cvvis_cap_ = cap != nullptr && cap != reinterpret_cast<char*>(-1);

  // Initialize the stdsrc_ handle.
  stdscr_.init_as_stdscr();

  if (has_colors())
  {
    start_color();
    // Enable ncurses' default-color extension: after this succeeds, color
    // number -1 in init_pair/init_extended_pair means the terminal's default
    // foreground or background color instead of an RGB/direct-color index.
    default_colors_enabled_ = ::use_default_colors() == OK;
  }

  raw();                // Prefer to receive ctrl-c, ctrl-s, ctrl-q etc as key codes instead of signals.
  noecho();
  nonl();               // Do not translate the Enter key to a linefeed.
  meta(::stdscr, TRUE); // Always return 8-bit character codes.
  curs_set(FALSE);      // The cursor stays off until the owner of the focus (TuiWindowManager::paint_frame) turns it on.

  // Refresh stdscr once to consume its initial all-touched state, and to clear
  // whatever the previous program left on the physical terminal.
  // A still-touched stdscr would stage blanks over cells that other windows
  // already published to the virtual screen — explicitly, or implicitly from
  // the wrefresh(stdscr) that get_wch performs before blocking for input.
  // After this, application windows own all staging; never write through stdscr.
  stdscr_.refresh();

  // Tell the destructor that initialized was called.
  // Do this here so that ColorPalette::create is allowed to read from stdscr, which calls Application::instance().terminal_context().
  initialized_ = true;

  // If this isn't a direct-color terminal, probe its color palette using OSC 4.
  if (COLORS < 0x1000000)
    color_palette_ = ColorPalette::create(*this);

  // Initialize default_rendition_ after creating the color_palette_ (if any).
  if (has_colors())
    default_rendition_ = Rendition{create_color_pair({}, {})};

  // Enable mouse reporting and bracketed paste for the lifetime of this Context.
  mouse_input_.start(*this);

  // Start keyboard input mode to disambiguate escape codes, most notably to
  // be able to tell the difference between Enter and cntrl-Enter.
  keyboard_protocols_.start(*this);
}

Context::~Context()
{
  if (initialized_)
  {
#if CW_DEBUG
    // When we get here, the TUI thread has already been joined, so now *this* is the (only) thread that access ncurses.
    s_tui_thread_id = std::this_thread::get_id();
#endif

    // Stop keyboard protocols before ncurses restores the terminal.
    keyboard_protocols_.stop();
    // Disable terminal input protocols before ncurses restores the terminal.
    mouse_input_.stop();
    // Restore the cursor to its default value.
    apply_cursor_settings({CursorStyle::Default});
    // Restore cursor visibility.
    curs_set(TRUE);
    // Restore mutable palette entries before endwin returns terminal presentation to the invoking process.
    color_palette_.reset();
    bool use_initscr = output_file_ == stdout;
    if (use_initscr)
    {
      // Attempt to restore the terminal.
      [[maybe_unused]] int res = endwin();
#ifdef CWDEBUG
      if (res == ERR)
        Dout(dc::warning, "Context::~Context(): endwin() unsuccessful: terminal possibly not restored.");
#endif
    }
  }
}

// Leave ncurses before disabling AVA-owned protocols so the handed-off process receives shell presentation with clean input modes.
void Context::leave_terminal_for_handoff()
{
  // Hand terminal presentation off only from the registered TUI thread; marshal handoff requests there before calling this method.
  ASSERT(is_tui_thread());
  static_cast<void>(::endwin());
  keyboard_protocols_.stop();
  mouse_input_.stop();
  cursor_state_.release(this);
}

// Resume through doupdate so ncurses repaints its retained virtual screen before AVA-owned protocols become active again.
void Context::restore_terminal_after_handoff()
{
  // Restore terminal presentation only from the registered TUI thread; marshal restoration there before calling this method.
  ASSERT(is_tui_thread());
  static_cast<void>(::clearok(::curscr, TRUE));
  static_cast<void>(::doupdate());
  mouse_input_.start(*this);
  keyboard_protocols_.start(*this);
  cursor_state_.reapply(this);
}

uint32_t Context::rows() const
{
  // Read the active ncurses screen dimensions only on the registered TUI thread; marshal geometry reads there.
  ASSERT(is_tui_thread());
  return LINES;
}

uint32_t Context::cols() const
{
  // Read the active ncurses screen dimensions only on the registered TUI thread; marshal geometry reads there.
  ASSERT(is_tui_thread());
  return COLS;
}

int Context::colors() const
{
  // Read the active ncurses color count only on the registered TUI thread; marshal capability reads there.
  ASSERT(is_tui_thread());
  return COLORS;
}

//static
bool Context::have_direct_color()
{
  // Read the active ncurses color count only on the registered TUI thread; marshal capability reads there.
  ASSERT(is_tui_thread());
  return COLORS == 0x1000000;
}

int Context::get_wch() const
{
  // Read native terminal input only on the registered TUI thread; marshal input handling there.
  ASSERT(is_tui_thread());
  wint_t wch = 0;
  [[maybe_unused]] int res = ::get_wch(&wch);
  // Call blocking get_wch only while stdscr has no timeout and terminal input remains available;
  // use BasicWindow::read_curses_key under a ScopedTimeout for fallible reads.
  ASSERT(res != ERR);
  return static_cast<int>(wch);
}

//static
bool Context::def_prog_mode()
{
  // Only the TUI thread is allowed to call this method.
  ASSERT(is_tui_thread());
  // https://invisible-island.net/ncurses/man/curs_kernel.3x.html
  //
  // def_prog_mode saves the current terminal modes as the "program" (in curses) state for use by reset_prog_mode.
  return ::def_prog_mode() != ERR;
}

//static
bool Context::def_shell_mode()
{
  // Only the TUI thread is allowed to call this method.
  ASSERT(is_tui_thread());
  // https://invisible-island.net/ncurses/man/curs_kernel.3x.html
  //
  // def_shell_mode saves the current terminal modes as the "shell" (not in curses) state for use by reset_shell_mode.
  return ::def_shell_mode() != ERR;
}

//static
bool Context::reset_prog_mode()
{
  // Only the TUI thread is allowed to call this method.
  ASSERT(is_tui_thread());
  // https://invisible-island.net/ncurses/man/curs_kernel.3x.html
  //
  // reset_prog_mode restores the terminal to the "program" (in curses) state. The first doupdate after an endwin does this automatically.
  return ::reset_prog_mode() != ERR;
}

//static
bool Context::reset_shell_mode()
{
  // Only the TUI thread is allowed to call this method.
  ASSERT(is_tui_thread());
  // https://invisible-island.net/ncurses/man/curs_kernel.3x.html
  //
  // reset_shell_mode restores the terminal to the "shell" (not in curses) state. This is done automatically by endwin.
  return ::reset_shell_mode() != ERR;
}

//static
bool Context::resetty()
{
  // Only the TUI thread is allowed to call this method.
  ASSERT(is_tui_thread());
  // https://invisible-island.net/ncurses/man/curs_kernel.3x.html
  //
  // resetty restores the terminal modes to what they were at the last call to savetty.
  return ::resetty() != ERR;
}

//static
bool Context::savetty()
{
  // Only the TUI thread is allowed to call this method.
  ASSERT(is_tui_thread());
  // https://invisible-island.net/ncurses/man/curs_kernel.3x.html
  //
  // savetty saves the current terminal modes in a buffer.
  return ::savetty() != ERR;
}

//static
std::optional<Position> Context::getsyx()
{
  // Only the TUI thread is allowed to call this method.
  ASSERT(is_tui_thread());
  // https://invisible-island.net/ncurses/man/curs_kernel.3x.html
  //
  // getsyx stores the coordinates of the virtual screen (newscr) cursor in y and x, or -1 in both if the leaveok option of newscr is set.
  // It is a macro that private_convert.h undefines.
  if (::is_leaveok(::newscr))
    return std::nullopt;
  int y = ::getcury(::newscr);
  int x = ::getcurx(::newscr);
  // getcury/getcurx only return negative values for an invalid window; call getsyx after Context::initialize.
  ASSERT(y >= 0 && x >= 0);
  return Position(static_cast<uint32_t>(y), static_cast<uint32_t>(x));
}

//static
void Context::setsyx(Position pos)
{
  // Only the TUI thread is allowed to call this method.
  ASSERT(is_tui_thread());

  // https://invisible-island.net/ncurses/man/curs_kernel.3x.html
  //
  // curses setsyx sets the virtual screen (newscr) cursor location to (y, x). setsyx(-1, -1) is equivalent to leaveok(newscr, TRUE).
  // Since we're using NCURSES_NOMACROS - we don't have this macro, there repeat it here.
  DEBUG_ONLY(int res =)
  ::leaveok(::newscr, FALSE);
  // Can this even fail?
  ASSERT(res == OK);
  DEBUG_ONLY(res =)
  ::wmove(::newscr, pos.row(), pos.col());
  // wmove returns ERR when pos is outside the virtual screen; pass a Position inside the screen.
  ASSERT(res == OK);
}

//static
void Context::setsyx()
{
  // Only the TUI thread is allowed to call this method.
  ASSERT(is_tui_thread());
  DEBUG_ONLY(int res =) ::leaveok(::newscr, TRUE);
  // Can this even fail?
  ASSERT(res == OK);
}

//static
void Context::curs_set(int visibility)
{
  // Only the TUI thread is allowed to call this method.
  ASSERT(is_tui_thread());

  // https://invisible-island.net/ncurses/man/curs_kernel.3x.html
  //
  // curs_set changes the terminal cursor visibility and returns the previous visibility setting when supported.
  int res = ::curs_set(visibility);

  // curs_set returns ERR when the terminal does not support the requested cursor visibility; check the cursor-visibility capability before requesting a change.
  if (res == ERR)
  {
    Dout(dc::warning, "Call to `curs_set(" << visibility << ")` failed. Failing back to curs_set(1).");
    ::curs_set(1);
  }
}

//static
void Context::mvcur(std::optional<Position> old_pos, Position new_pos)
{
  // Only the TUI thread is allowed to call this method.
  ASSERT(is_tui_thread());
  // https://invisible-island.net/ncurses/man/curs_kernel.3x.html
  //
  // mvcur provides low-level cursor motion. It takes effect immediately, rather than at the next refresh.
  // An old position of (-1, -1) tells ncurses that the old location is unknown.
  int const old_row = old_pos ? static_cast<int>(old_pos->row()) : -1;
  int const old_col = old_pos ? static_cast<int>(old_pos->col()) : -1;
  [[maybe_unused]] int res = ::mvcur(old_row, old_col, new_pos.row(), new_pos.col());
  // mvcur returns ERR when new_pos is outside the screen; pass a Position inside the screen.
  ASSERT(res != ERR);
}

//static
void Context::napms(int ms)
{
  // Only the TUI thread is allowed to call this method.
  ASSERT(is_tui_thread());
  // https://invisible-island.net/ncurses/man/curs_kernel.3x.html
  //
  // napms sleeps for ms milliseconds. ncurses caps ms at 30,000 (thirty seconds). napms always succeeds.
  ::napms(ms);
}

// Convert `color` to a terminal color index.
//
// Direct-color terminals use RGB values as indices. Other terminals reuse or program an exact palette entry when possible, then fall
// back to their nearest current entry.
int Context::terminal_color_index(Color color)
{
  // Resolve colors against active ncurses globals only on the registered TUI thread; marshal color creation there.
  ASSERT(is_tui_thread());
  bool const direct_color = COLORS == 0x1000000;
  if (color.is_default())
    return -1;
  if (direct_color)
    return color.as_int();
  if (color_palette_)
    return color_palette_->nearest_indexed_color(color);

  // Some indexed terminals do not answer OSC 4. In that case use ncurses' read-only palette description as a best-effort approximation;
  // this fallback deliberately never reprograms the terminal palette.
  CIEDE2000::LAB const lab_color = ColorPalette::rgb_to_lab(color);
  double nearest_distance = std::numeric_limits<double>::max();
  int nearest_index = -1;
  constexpr int max_indexed_colors_to_inspect = 32768;
  int const color_count = std::clamp(COLORS, 0, max_indexed_colors_to_inspect);
  for (int index = 0; index < color_count; ++index)
  {
    auto const content = color_content(index);
    if (!content)
      continue;

    auto const component = [](int value) {
      int const scaled = (std::clamp(value, 0, 1000) * 255 + 500) / 1000;
      return static_cast<std::uint32_t>(scaled);
    };
    Color const palette_color{(component(content->red) << 16U) | (component(content->green) << 8U) | component(content->blue)};
    double const distance = CIEDE2000::CIEDE2000(ColorPalette::rgb_to_lab(palette_color), lab_color);
    if (distance < nearest_distance)
    {
      nearest_distance = distance;
      nearest_index = index;
    }
  }
  if (nearest_index >= 0)
    return nearest_index;

  // If ncurses exposes no readable entries, retain portable behavior by choosing the closer of ANSI black and white when both exist.
  int const packed_rgb = color.as_int();
  int const red = (packed_rgb >> 16) & 0xff;
  int const green = (packed_rgb >> 8) & 0xff;
  int const blue = packed_rgb & 0xff;
  int const distance_to_black = red * red + green * green + blue * blue;
  int const distance_to_white = (255 - red) * (255 - red) + (255 - green) * (255 - green) + (255 - blue) * (255 - blue);
  return COLORS > COLOR_WHITE && distance_to_white < distance_to_black ? COLOR_WHITE : COLOR_BLACK;
}

ColorPair Context::create_color_pair(Color foreground, Color background)
{
  DoutEntering(dc::notice | continued_cf, "Context::create_color_pair(" << foreground << ", " << background << ") = ");
  return priv_create_color_pair(terminal_color_index(foreground), terminal_color_index(background));
}

// Create a pair from one portable palette foreground and one resolved RGB/default background.
ColorPair Context::create_color_pair(ColorIndex foreground, Color background)
{
  DoutEntering(dc::notice | continued_cf, "Context::create_color_pair(" << utils::to_string(foreground) << ", " << background << ") = ");
  return priv_create_color_pair(static_cast<int>(foreground), terminal_color_index(background));
}

// Create a pair from one resolved RGB/default foreground and one portable palette background.
ColorPair Context::create_color_pair(Color foreground, ColorIndex background)
{
  DoutEntering(dc::notice | continued_cf, "Context::create_color_pair(" << foreground << ", " << utils::to_string(background) << ") = ");
  return priv_create_color_pair(terminal_color_index(foreground), static_cast<int>(background));
}

// Create a pair directly from two portable palette indexes.
ColorPair Context::create_color_pair(ColorIndex foreground, ColorIndex background)
{
  DoutEntering(dc::notice | continued_cf, "Context::create_color_pair(" << utils::to_string(foreground) << ", " << utils::to_string(background) << ") = ");
  return priv_create_color_pair(static_cast<int>(foreground), static_cast<int>(background));
}

// Register a pair after reserving any mutable indexed-palette entries that it exposes.
ColorPair Context::priv_create_color_pair(int foreground_index, int background_index)
{
  // Register native color pairs only on the registered TUI thread; marshal color creation there.
  ASSERT(is_tui_thread());
  // Replace default-color sentinels with a dark-theme fallback if ncurses could not enable terminal defaults.
  if (!default_colors_enabled_)
  {
    if (foreground_index == -1)
      foreground_index = COLOR_WHITE;
    if (background_index == -1)
      background_index = COLOR_BLACK;
  }

  if (color_palette_)
  {
    color_palette_->reserve_index(foreground_index);
    color_palette_->reserve_index(background_index);
  }

  // On a direct-color terminal an RGB value is itself the color index. Indexed terminals instead use their nearest palette color.
  int const color_pair_index = static_cast<int>(color_pairs_.size()) + 1;
  [[maybe_unused]] int const status = ::init_extended_pair(color_pair_index, foreground_index, background_index);
  // init_extended_pair returns ERR when the pair index exceeds COLOR_PAIRS or a color index is out of range; keep
  // the number of created pairs within the terminal limit and pass valid Color values.
  ASSERT(status == OK);

  color_pairs_.push_back(ConvertToColorPair{color_pair_index});
  ColorPair result = color_pairs_.back();

  Dout(dc::finish, result);
  return result;
}

// Read the terminal color indexes currently registered for a ColorPair.
std::optional<ColorPairContent> Context::color_pair_content(ColorPair color_pair) const
{
  // Read native color-pair state only on the registered TUI thread; marshal color inspection there.
  ASSERT(is_tui_thread());
  int foreground_index = 0;
  int background_index = 0;
  if (::extended_pair_content(static_cast<int>(color_pair.index()), &foreground_index, &background_index) == ERR)
    return std::nullopt;
  return ColorPairContent{foreground_index, background_index};
}

// Read ncurses' scaled RGB components for one terminal color index.
std::optional<ColorContent> Context::color_content(int color_index) const
{
  // Read native palette state only on the registered TUI thread; marshal color inspection there.
  ASSERT(is_tui_thread());
  ColorContent result{};
  if (::extended_color_content(color_index, &result.red, &result.green, &result.blue) == ERR)
    return std::nullopt;
  return result;
}

//static
void Context::doupdate()
{
  // Update the native terminal only on the registered TUI thread; marshal repaint requests there.
  ASSERT(is_tui_thread());
  ::doupdate();
}

// Query the native mouse capability without exposing ncurses feature macros to callers.
//static
bool Context::has_mouse()
{
  // Query native mouse state only on the registered TUI thread; marshal capability reads there.
  ASSERT(is_tui_thread());
#ifdef NCURSES_MOUSE_VERSION
  return ::has_mouse() != FALSE;
#else
  return false;
#endif
}

// Preserve native input-flush semantics without dispatching or decoding queued events through the frontend.
//static
bool Context::flushinp()
{
  // Flush native terminal input only on the registered TUI thread; marshal input control there.
  ASSERT(is_tui_thread());
  return ::flushinp() == OK;
}

// Translate both native tigetstr failure sentinels to an empty optional while preserving the borrowed capability value.
//static
std::optional<std::string_view> Context::terminfo_string(char const* capability)
{
  // Query the active terminfo database only on the registered TUI thread; marshal capability reads there.
  ASSERT(is_tui_thread());
  if (capability == nullptr)
    return std::nullopt;
  char const* value = ::tigetstr(capability);
  if (value == nullptr || value == reinterpret_cast<char const*>(-1))
    return std::nullopt;
  return std::string_view{value};
}

// Keep native resize status inside the terminal boundary and reject non-positive dimensions without changing screen state.
//static
bool Context::resizeterm(int rows, int cols)
{
  DoutEntering(dc::notice, "Context::resizeterm(" << rows << ", " << cols << ")");
  // Resize native terminal state only on the registered TUI thread; marshal resize handling there.
  ASSERT(is_tui_thread());
  if (rows <= 0 || cols <= 0)
    return false;
  return ::resizeterm(rows, cols) == OK;
}

// Query native screen geometry without changing it; reject dimensions outside ncurses' supported positive range.
//static
bool Context::is_term_resized(int rows, int cols)
{
  // Query native terminal geometry only on the registered TUI thread; marshal resize handling there.
  ASSERT(is_tui_thread());
  if (rows <= 0 || cols <= 0 || ::stdscr == nullptr)
    return false;
  return ::is_term_resized(rows, cols) != FALSE;
}

int Context::beep()
{
  // Invoke native terminal alerts only on the registered TUI thread; marshal alerts there.
  ASSERT(is_tui_thread());
  return ::beep();
}

int Context::flash()
{
  // Invoke native terminal alerts only on the registered TUI thread; marshal alerts there.
  ASSERT(is_tui_thread());
  return ::flash();
}

int Context::get_escdelay() const
{
  // Read native terminal timing state only on the registered TUI thread; marshal timing reads there.
  ASSERT(is_tui_thread());
  return ::get_escdelay();
}

//static
std::string_view Context::keyname(int c)
{
  // Query the active ncurses key table only on the registered TUI thread; marshal key decoding there.
  ASSERT(is_tui_thread());
  char const* result = ::keyname(c);
  return result ? result : "UNKNOWN KEY";
}

bool Context::flush_raw()
{
  // Initialize the terminal or bind an external test screen's output before writing.
  ASSERT(output_file_);
  bool success = std::fflush(output_file_) == 0;
  Dout(dc::warning(!success) | error_cf, "std::fflush");
  return success;
}

bool Context::write_raw_sequence(std::string_view sequence, bool flush)
{
  // Initialize the terminal or bind an external test screen's output before writing.
  ASSERT(output_file_);
  size_t count = std::fwrite(sequence.data(), 1, sequence.size(), output_file_);
  Dout(dc::warning(count != sequence.size()) | error_cf, "std::fwrite(..., 1, " << sequence.size() << ", output_file_) = " << count);
  return count == sequence.size() && (!flush || flush_raw());
}

// Ask the terminal for its default background color without exposing raw escape ownership outside Context.
bool Context::query_background_color()
{
  return write_raw_sequence(kQueryBackgroundColor);
}

// Replay one byte retained by the bounded keyboard negotiation before ncurses reads the terminal descriptor.
bool Context::try_get_buffered_keyboard_input(wchar_t* wch)
{
  // A null output pointer must not consume buffered input (see the header).
  if (wch == nullptr)
    return false;
  wint_t value;
  bool success = keyboard_protocols_.try_get_wch({}, &value);
  if (success)
    *wch = static_cast<wchar_t>(value);
  return success;
}

// Read a bounded raw byte batch from the configured terminal input descriptor.
//
// EINTR retries consume the original absolute deadline rather than restarting the caller's timeout. All failures intentionally
// collapse to an empty result; callers use this only for optional terminal-feature negotiation.
std::string Context::read_raw_input_for(std::chrono::milliseconds timeout) const
{
  constexpr std::size_t kMaximumRawRead = 4096;

  if (!input_file_)
    return {};
  int const descriptor = ::fileno(input_file_);
  if (descriptor < 0)
    return {};

  using Clock = std::chrono::steady_clock;
  auto const nonnegative_timeout = std::max(timeout, std::chrono::milliseconds::zero());
  auto const deadline = Clock::now() + nonnegative_timeout;
  pollfd item{descriptor, POLLIN, 0};

  while (true)
  {
    auto const remaining = deadline - Clock::now();
    auto wait = std::chrono::duration_cast<std::chrono::milliseconds>(remaining);
    if (remaining > std::chrono::steady_clock::duration::zero() && wait < remaining)
      ++wait;
    int const poll_timeout = remaining <= Clock::duration::zero() ? 0 : static_cast<int>(std::min<long long>(wait.count(), std::numeric_limits<int>::max()));

    int const ready = ::poll(&item, 1, poll_timeout);
    if (ready < 0 && errno == EINTR)
    {
      if (Clock::now() >= deadline)
        return {};
      continue;
    }
    if (ready <= 0 || (item.revents & (POLLIN | POLLHUP)) == 0)
      return {};

    std::array<char, kMaximumRawRead> bytes;
    ssize_t const count = ::read(descriptor, bytes.data(), bytes.size());
    if (count < 0 && errno == EINTR)
    {
      if (Clock::now() >= deadline)
        return {};
      item.revents = 0;
      continue;
    }
    if (count <= 0)
      return {};
    return std::string(bytes.data(), static_cast<std::size_t>(count));
  }
}

bool Context::has_colors() const
{
  // Query active ncurses color capabilities only on the registered TUI thread; marshal capability reads there.
  ASSERT(is_tui_thread());
  return ::has_colors();
}

bool Context::can_change_colors() const
{
  // Inspect the live terminal palette only on the registered TUI thread; marshal capability reads there.
  ASSERT(is_tui_thread());
  // Do not call this function if we don't have a color palette; for example when a direct-color terminal is being used (COLORS == 0x1000000).
  ASSERT(color_palette_);
  return color_palette_->last_mutable_palette_index() > 0;
}

} // namespace ava::tui::terminal

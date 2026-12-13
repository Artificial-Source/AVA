#include "sys.h"
#include "support/terminal_test_support.h"
#include "support/test_harness.h"
#include "terminal/Context.h"
#include "terminal/KeyboardInputMode.h"
#include "terminal/ScopedTimeout.h"
#include "ava/tui/config.h"
#include "ava/tui/runtime_input_internal.h"
#include "ava/core/Application.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

namespace terminal = ava::tui::terminal;

namespace {

constexpr std::string_view kModifyOtherKeysLevel2 = "\x1b[>4;2m";
constexpr std::string_view kQueryModifyOtherKeys = "\x1b[?4m";
constexpr std::string_view kRequestDeviceAttributes = "\x1b[c";
constexpr std::string_view kDisableModifyOtherKeys = "\x1b[>4;0m";
constexpr std::string_view kPopKittyKeyboard = "\x1b[<u";

// Startup bytes around the keyboard negotiation replies; prepare_terminal_keyboard_input_mode_test_case writes them
// before the Application creates its Context, whose own KeyboardInputMode must preserve them byte-for-byte.
constexpr std::string_view kModifyOtherKeysBefore = "before\x1b[>4;;2m";
constexpr std::string_view kModifyOtherKeysAfter = "after\x1b[>";
constexpr std::string_view kUnrelatedBefore = "text\x1b[31m\x1b[?xu\x1b[?1;;2c";
constexpr std::string_view kUnrelatedAfter = "\x1b[";
// Startup bytes that precede the Kitty replies in the handoff case.
constexpr std::string_view kHandoffInput = "abc";
// Kitty flags and device-attributes replies, completing a Kitty negotiation.
constexpr std::string_view kKittyReplies = "\x1b[?1u\x1b[?1;2c";

// Return the text of the paste of the split_paste_replay case: so long that the first raw read of the Context doesn't reach its end.
std::string split_paste_text()
{
  return std::string(4096, 'x') + "end";
}

// Return the malformed UTF-8 startup bytes of the invalid_utf8 case: 14 bytes that are each replayed as U+FFFD.
std::string malformed_utf8_input()
{
  std::string malformed;
  malformed.append("\xc0\x9b", 2);          // Overlong/control alias.
  malformed.append("\xe0\x80\x9b", 3);    // Three-byte overlong Escape alias.
  malformed.append("\xed\xa0\x80", 3);    // UTF-16 high surrogate.
  malformed.append("\xf4\xbf\xbf\xbf", 4); // Above U+10FFFF.
  malformed.append("\xf0\x9f", 2);          // Truncated four-byte sequence.
  return malformed;
}

// Verify the process Context retained the escape delay selected before its one-time initialization.
void test_context_escape_delay_configuration(int expected_delay_ms)
{
  terminal::Context& context = ava::core::Application::instance().terminal_context();
  expect(context.get_escdelay() == expected_delay_ms, expected_delay_ms == ava::tui::config::default_terminal_escape_delay_ms
                                                          ? "Context must use AVA's short Escape delay when ESCDELAY is unset"
                                                          : "an explicit ESCDELAY must take precedence over AVA's default");
}

// Verify that nested ScopedTimeout scopes each restore the stdscr input delay of their enclosing scope.
void test_scoped_timeout_restores_previous_delay()
{
  terminal::Context& context = ava::core::Application::instance().terminal_context();
  int const initial_delay = context.stdscr().getdelay();
  expect(initial_delay < 0, "stdscr starts with blocking reads");
  {
    terminal::ScopedTimeout outer(context.stdscr(), std::chrono::milliseconds(0));
    expect(context.stdscr().getdelay() == 0, "an outer zero timeout makes stdscr reads nonblocking");
    {
      terminal::ScopedTimeout inner(context.stdscr(), std::chrono::milliseconds(100));
      expect(context.stdscr().getdelay() == 100, "an inner timeout replaces the outer one while it is alive");
    }
    expect(context.stdscr().getdelay() == 0, "leaving an inner scope restores the outer timeout, not blocking reads");
  }
  expect(context.stdscr().getdelay() == initial_delay, "leaving the outer scope restores the initial delay");
}

// Replace the contents of `file` with `bytes` and rewind it for Context input.
void prepare_input(FILE* file, std::string_view bytes)
{
  reset_terminal_input_file(file);
  expect(std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size(), "all simulated keyboard negotiation input must be written");
  std::rewind(file);
}

// Read every emitted byte from `file`, leaving its position at end-of-file for any later writes.
std::string read_output(FILE* file)
{
  expect(std::fflush(file) == 0, "terminal test output must flush before inspection");
  std::rewind(file);
  std::string result;
  std::array<char, 1024> bytes;
  while (std::size_t const count = std::fread(bytes.data(), 1, bytes.size(), file))
    result.append(bytes.data(), count);
  return result;
}

// Count non-overlapping protocol sequence occurrences in captured terminal output.
std::size_t count_occurrences(std::string_view bytes, std::string_view sequence)
{
  std::size_t count = 0;
  for (std::size_t position = 0; (position = bytes.find(sequence, position)) != std::string_view::npos; position += sequence.size())
    ++count;
  return count;
}

// Verify that a nonzero Kitty flags reply wins and cleanup only pops the possibly successful Kitty push.
void test_kitty_reply_selects_kitty()
{
  FILE* input = process_terminal_test_input();
  FILE* output = process_terminal_test_output();
  terminal::Context& context = ava::core::Application::instance().terminal_context();
  reset_output_file(output);

  // Context already consumed its startup replies. This mode negotiates independently.
  prepare_keyboard_test_input(input, SupportedMode::KittyProtocol);
  terminal::KeyboardInputMode mode;
  mode.start(context);
  mode.stop();

  std::string const emitted = read_output(output);
  expect(emitted.find("\x1b[>1u\x1b[?u\x1b[c") != std::string::npos, "startup must push Kitty flag 1, query flags, and request device attributes");
  expect(count_occurrences(emitted, kPopKittyKeyboard) == 1, "Kitty cleanup must pop exactly one possibly successful push");
  expect(emitted.find(kModifyOtherKeysLevel2) == std::string::npos, "a nonzero Kitty reply must avoid the xterm fallback");
  expect(emitted.find(kDisableModifyOtherKeys) == std::string::npos, "Kitty-only cleanup must not disable modifyOtherKeys");
}

// Verify that fenced unsupported replies select the fallback and cleanup reverses both possible activations.
void test_unsupported_replies_use_modify_other_keys_fallback()
{
  FILE* input = process_terminal_test_input();
  FILE* output = process_terminal_test_output();
  terminal::Context& context = ava::core::Application::instance().terminal_context();
  reset_output_file(output);

  prepare_keyboard_test_input(input, SupportedMode::None);
  terminal::KeyboardInputMode mode;
  mode.start(context);
  mode.stop();

  std::string const emitted = read_output(output);
  expect(count_occurrences(emitted, kModifyOtherKeysLevel2) == 1, "missing Kitty replies must request modifyOtherKeys level 2 once");
  expect(emitted.find(std::string(kModifyOtherKeysLevel2) + std::string(kQueryModifyOtherKeys) + std::string(kRequestDeviceAttributes)) != std::string::npos,
         "the modifyOtherKeys fallback must set level 2, query it, and request its device-attributes fence");
  expect(count_occurrences(emitted, kDisableModifyOtherKeys) == 1, "fallback cleanup must disable requested modifyOtherKeys once");
  expect(count_occurrences(emitted, kPopKittyKeyboard) == 1, "fallback cleanup must still pop a Kitty push that may have succeeded");
  expect(emitted.find(std::string(kDisableModifyOtherKeys) + std::string(kPopKittyKeyboard)) != std::string::npos,
         "cleanup must disable the later fallback before popping the earlier Kitty request");
}

// Move out everything that the Context's own KeyboardInputMode preserved during negotiation, one byte per character.
std::string take_buffered_input(terminal::Context& context)
{
  std::string buffer_content;
  wchar_t wch;
  while (context.try_get_buffered_keyboard_input(&wch))
    buffer_content += static_cast<char>(wch);
  return buffer_content;
}

// Verify that one preloaded read can cross phase boundaries while each parser consumes only its own fenced replies.
void test_modify_other_keys_reply_is_consumed()
{
  FILE* input = process_terminal_test_input();
  FILE* output = process_terminal_test_output();
  terminal::Context& context = ava::core::Application::instance().terminal_context();

  // The Context negotiated with the startup bytes written by prepare_terminal_keyboard_input_mode_test_case.
  expect(take_buffered_input(context) == std::string(kModifyOtherKeysBefore) + std::string(kModifyOtherKeysAfter),
         "valid fallback replies must be consumed while malformed, unrelated, and incomplete bytes remain byte-for-byte");

  // Check the emitted protocol sequences with a separate negotiation, so that its stop() can be observed as well.
  reset_output_file(output);
  prepare_keyboard_test_input(input, SupportedMode::ModifyOtherKeys);
  terminal::KeyboardInputMode mode;
  mode.start(context);
  mode.stop();

  std::string const emitted = read_output(output);
  expect(emitted.find(std::string(kModifyOtherKeysLevel2) + std::string(kQueryModifyOtherKeys) + std::string(kRequestDeviceAttributes)) != std::string::npos,
         "supported modifyOtherKeys negotiation must emit one ordered set, query, and fence request");
  expect(count_occurrences(emitted, kDisableModifyOtherKeys) == 1,
         "a requested modifyOtherKeys level must be disabled even when its query response confirms support");
}

// Verify that only complete expected protocol replies are consumed and all other raw bytes remain replayable exactly once.
void test_unrelated_input_is_buffered()
{
  terminal::Context& context = ava::core::Application::instance().terminal_context();
  // The Context negotiated with the startup bytes written by prepare_terminal_keyboard_input_mode_test_case.
  expect(take_buffered_input(context) == std::string(kUnrelatedBefore) + std::string(kUnrelatedAfter),
         "ordinary, malformed, unrelated, and incomplete escape input must survive negotiation byte-for-byte");
  expect(take_buffered_input(context).empty(), "taking buffered negotiation input must clear it");
}

// Consume exactly one event and check both the key-handler and composer views of its payload.
bool read_character_matches(std::string_view text, bool bracketed_paste = false)
{
  auto const polled = read_stdscr_input();
  auto const& input = polled.input;
  return polled.kind == ava::tui::runtime_input::InputPollKind::Input && input.event.key == terminal::Key::Character && input.event.character == text.front() &&
         input.event.text == text && input.text == text && input.bracketed_paste == bracketed_paste && !input.resize;
}

// Verify Context exposes negotiation-preserved bytes exactly once to the runtime input owner.
void test_context_replays_preserved_startup_input_once()
{
  terminal::Context& context = ava::core::Application::instance().terminal_context();
  ava::tui::runtime_input::queue_buffered_keyboard_input();
  expect(ava::tui::runtime_input::startup_input_queue_size() == 6, "every preserved startup character is queued as one input");
  for (std::string_view const text : {"t", "y", "p", "e", "d", "\xc3\xa9"})
    expect(read_character_matches(text), "runtime input replays each startup character in order with its original UTF-8 text");
  expect(read_stdscr_input().kind == ava::tui::runtime_input::InputPollKind::Empty, "no events follow the preserved startup characters");
  wchar_t wch = 0;
  expect(!context.try_get_buffered_keyboard_input(&wch), "Context exposes each negotiation-preserved character exactly once");
  expect(!context.try_get_buffered_keyboard_input(nullptr), "a null Context output pointer consumes no buffered keyboard input");
}

// Verify a UTF-8 sequence split exactly at Context's bounded raw-read boundary remains one runtime character.
void test_runtime_replays_utf8_split_between_negotiation_and_descriptor()
{
  constexpr std::size_t raw_read_size = 4096;
  auto const padding_size = raw_read_size - kKittyReplies.size() - 1;
  ava::tui::runtime_input::queue_buffered_keyboard_input();
  expect(ava::tui::runtime_input::startup_input_queue_size() == padding_size + 1, "all buffered input is queued, regardless of the capacity for probe input");
  for (std::size_t index = 0; index < padding_size; ++index)
    expect(read_character_matches("x"), "startup padding remains ordered before the split UTF-8 character");
  expect(read_character_matches("\xc3\xa9"), "runtime input combines a UTF-8 sequence split between negotiation storage and the descriptor");
  expect(read_stdscr_input().kind == ava::tui::runtime_input::InputPollKind::Empty, "no events follow the split UTF-8 character");
}

// Verify that a bracketed paste of which only the first part was read during negotiation is queued as a single paste,
// and that the input that follows the paste is left for ncurses to read.
void test_paste_split_between_negotiation_and_descriptor()
{
  using namespace ava::tui::runtime_input;
  queue_buffered_keyboard_input();
  expect(startup_input_queue_size() == 1, "a partially buffered paste is queued as one input");
  expect(read_character_matches(split_paste_text(), true), "a paste split between negotiation storage and the descriptor remains one complete paste");
  expect(read_character_matches("z"), "the character following the paste is ordinary keyboard input");
  expect(read_stdscr_input().kind == InputPollKind::Empty, "no events follow the ordinary post-paste character");
}

// Verify malformed UTF-8 can never be decoded into Escape, a surrogate, or an out-of-range scalar.
void test_invalid_utf8_replays_as_replacement_characters()
{
  terminal::Context& context = ava::core::Application::instance().terminal_context();
  // The Context negotiated with the malformed startup bytes written by prepare_terminal_keyboard_input_mode_test_case.
  std::size_t replacements = 0;
  wchar_t wch = 0;
  while (context.try_get_buffered_keyboard_input(&wch))
  {
    expect(wch == 0xfffd, "invalid UTF-8 startup bytes replay only as replacement characters, never controls or invalid scalars");
    ++replacements;
  }
  expect(replacements == malformed_utf8_input().size(), "each malformed or truncated byte is consumed exactly once as U+FFFD");
}

// Verify handoff compaction drops delivered input while retaining every queued character that has not been observed.
void test_handoff_preserves_only_unconsumed_input()
{
  terminal::Context& context = ava::core::Application::instance().terminal_context();
  // The Context negotiated with the startup bytes written by prepare_terminal_keyboard_input_mode_test_case.
  wchar_t first = 0;
  expect(context.try_get_buffered_keyboard_input(&first) && first == L'a', "handoff fixture consumes its first queued character");
  // The handoff stops the Context's KeyboardInputMode and the restore starts it again.
  context.leave_terminal_for_handoff();
  FILE* input = process_terminal_test_input();
  prepare_keyboard_test_input(input, SupportedMode::KittyProtocol);
  context.restore_terminal_after_handoff();
  expect(take_buffered_input(context) == "bc", "handoff restart retains unconsumed characters without replaying the consumed prefix");
}

// Verify that input that is typed during a handoff is read after the input that was already queued before the handoff.
void test_handoff_input_follows_queued_input()
{
  using namespace ava::tui::runtime_input;
  FILE* input = process_terminal_test_input();
  terminal::Context& context = ava::core::Application::instance().terminal_context();

  queue_buffered_keyboard_input();
  expect(read_character_matches("a"), "handoff fixture reads its first queued input");

  context.leave_terminal_for_handoff();
  prepare_input(input, "de" + std::string(kKittyReplies));
  context.restore_terminal_after_handoff();
  queue_buffered_keyboard_input();

  for (std::string_view const text : {"b", "c", "d", "e"})
    expect(read_character_matches(text), "each queued character from before the handoff precedes input typed during the handoff");
  expect(read_stdscr_input().kind == InputPollKind::Empty, "no events follow the handoff replay");
}

// Verify that explicit repeated shutdown emits each required restoration sequence only once.
void test_stop_is_idempotent()
{
  FILE* input = process_terminal_test_input();
  FILE* output = process_terminal_test_output();
  terminal::Context& context = ava::core::Application::instance().terminal_context();
  reset_output_file(output);

  prepare_keyboard_test_input(input, SupportedMode::None);
  terminal::KeyboardInputMode mode;
  mode.start(context);
  mode.stop();
  mode.stop();

  std::string const emitted = read_output(output);
  expect(count_occurrences(emitted, kDisableModifyOtherKeys) == 1, "calling stop twice must emit the modifyOtherKeys cleanup only once");
  expect(count_occurrences(emitted, kPopKittyKeyboard) == 1, "calling stop twice must emit the Kitty pop only once");
}

// Verify that destruction performs the same best-effort restoration when callers omit stop.
void test_destructor_stops_active_mode()
{
  FILE* input = process_terminal_test_input();
  FILE* output = process_terminal_test_output();
  terminal::Context& context = ava::core::Application::instance().terminal_context();
  reset_output_file(output);

  {
    // Retain a genuinely silent terminal for the timeout and fallback cleanup path.
    reset_terminal_input_file(input);
    terminal::KeyboardInputMode mode;
    mode.start(context);
  }

  std::string const emitted = read_output(output);
  expect(count_occurrences(emitted, kDisableModifyOtherKeys) == 1, "destruction must disable a requested modifyOtherKeys fallback");
  expect(count_occurrences(emitted, kPopKittyKeyboard) == 1, "destruction must pop a possibly successful Kitty push");
}

} // namespace

// Configure environment and startup bytes before the Application initializes its sole Context for one isolated case.
void prepare_terminal_keyboard_input_mode_test_case(std::string_view test_case, FILE* input, FILE*)
{
  static_cast<void>(setenv("TERM", "xterm-direct", 1));
  if (test_case == "escape_delay_configured")
    static_cast<void>(setenv("ESCDELAY", std::to_string(static_cast<int>(2.25 * ava::tui::config::default_terminal_escape_delay_ms)).c_str(), 1));
  else
    static_cast<void>(unsetenv("ESCDELAY"));

  if (test_case == "startup_input_replay")
  {
    std::string const preserved = std::string("typed") + static_cast<char>(0xc3) + static_cast<char>(0xa9);
    expect(std::fwrite(preserved.data(), 1, preserved.size(), input) == preserved.size(), "all startup input bytes must be written");
    write_KeyboardInputMode_reply(input, SupportedMode::KittyProtocol);
  }
  else if (test_case == "modify_other_keys_reply")
  {
    expect(std::fwrite(kModifyOtherKeysBefore.data(), 1, kModifyOtherKeysBefore.size(), input) == kModifyOtherKeysBefore.size(),
           "all leading keyboard negotiation input must be written");
    write_KeyboardInputMode_reply(input, SupportedMode::ModifyOtherKeys);
    expect(std::fwrite(kModifyOtherKeysAfter.data(), 1, kModifyOtherKeysAfter.size(), input) == kModifyOtherKeysAfter.size(),
           "all trailing keyboard negotiation input must be written");
  }
  else if (test_case == "unrelated_input")
  {
    expect(std::fwrite(kUnrelatedBefore.data(), 1, kUnrelatedBefore.size(), input) == kUnrelatedBefore.size(), "all leading unrelated input must be written");
    write_KeyboardInputMode_reply(input, SupportedMode::KittyProtocol);
    expect(std::fwrite(kUnrelatedAfter.data(), 1, kUnrelatedAfter.size(), input) == kUnrelatedAfter.size(), "all trailing unrelated input must be written");
  }
  else if (test_case == "invalid_utf8")
  {
    std::string const bytes = malformed_utf8_input() + std::string(kKittyReplies);
    expect(std::fwrite(bytes.data(), 1, bytes.size(), input) == bytes.size(), "malformed UTF-8 startup fixture must be written completely");
  }
  else if (test_case == "handoff_input" || test_case == "handoff_queue_order")
  {
    std::string const bytes = std::string(kHandoffInput) + std::string(kKittyReplies);
    expect(std::fwrite(bytes.data(), 1, bytes.size(), input) == bytes.size(), "handoff startup fixture must be written completely");
  }
  else if (test_case == "split_paste_replay")
  {
    std::string const bytes = std::string(kKittyReplies) + "\x1b[200~" + split_paste_text() + "\x1b[201~z";
    expect(std::fwrite(bytes.data(), 1, bytes.size(), input) == bytes.size(), "split paste startup fixture must be written completely");
  }
  else if (test_case == "split_utf8_replay")
  {
    std::string bytes = "\x1b[?1u\x1b[?1;2c";
    constexpr std::size_t raw_read_size = 4096;
    bytes.append(raw_read_size - bytes.size() - 1, 'x');
    bytes.push_back(static_cast<char>(0xc3));
    bytes.push_back(static_cast<char>(0xa9));
    expect(std::fwrite(bytes.data(), 1, bytes.size(), input) == bytes.size(), "split UTF-8 startup fixture must be written completely");
  }
  else
    write_KeyboardInputMode_reply(input, SupportedMode::None);
  std::rewind(input);
}

// Run exactly one keyboard case so every initialization-sensitive scenario receives a fresh process Context.
void run_terminal_keyboard_input_mode_test_case(std::string_view test_case)
{
  constexpr int configured_delay_ms = 2.25 * ava::tui::config::default_terminal_escape_delay_ms;
  if (test_case == "escape_delay_default")
    test_context_escape_delay_configuration(ava::tui::config::default_terminal_escape_delay_ms);
  else if (test_case == "escape_delay_configured")
    test_context_escape_delay_configuration(configured_delay_ms);
  else if (test_case == "kitty_reply")
    test_kitty_reply_selects_kitty();
  else if (test_case == "fallback_reply")
    test_unsupported_replies_use_modify_other_keys_fallback();
  else if (test_case == "modify_other_keys_reply")
    test_modify_other_keys_reply_is_consumed();
  else if (test_case == "unrelated_input")
    test_unrelated_input_is_buffered();
  else if (test_case == "startup_input_replay")
    test_context_replays_preserved_startup_input_once();
  else if (test_case == "split_utf8_replay")
    test_runtime_replays_utf8_split_between_negotiation_and_descriptor();
  else if (test_case == "invalid_utf8")
    test_invalid_utf8_replays_as_replacement_characters();
  else if (test_case == "handoff_input")
    test_handoff_preserves_only_unconsumed_input();
  else if (test_case == "handoff_queue_order")
    test_handoff_input_follows_queued_input();
  else if (test_case == "split_paste_replay")
    test_paste_split_between_negotiation_and_descriptor();
  else if (test_case == "idempotent_stop")
    test_stop_is_idempotent();
  else if (test_case == "destructor_stop")
    test_destructor_stops_active_mode();
  else if (test_case == "scoped_timeout_nesting")
    test_scoped_timeout_restores_previous_delay();
  else
    expect(false, "unknown terminal keyboard input mode test case: " + std::string(test_case));
}

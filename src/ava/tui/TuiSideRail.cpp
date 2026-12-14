// The side rail: the column at the right of the screen that shows the sidebar data, next to the main column.
#include "sys.h"
#include "TuiFrontEnd.h"
#include "TuiSideRail.h"
#include "TuiWindowManager.h"
#include "composer_internal.h"
#include "runtime_state_internal.h"
#include "ava/tui/terminal/ComplexChar.h"
#include "ava/tui/terminal/Context.h"
#include "ava/tui/terminal_style.h"
#include "ava/core/Application.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ava::tui {
namespace {

// A piece of a line that is drawn in one style.
struct StyledText
{
  std::string text;                     // Sanitized text.
  TerminalStyle style{};                // The style to draw `text` in.

  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT
};

// Return the longest prefix of the sanitized text `text` that is at most `columns` columns wide, without splitting a cluster.
std::string_view leading_columns(std::string_view text, std::size_t columns)
{
  std::size_t end = 0;
  while (end < text.size())
  {
    detail::TerminalTextCell const cell = detail::terminal_text_cell(text, end);
    if (cell.bytes == 0 || cell.columns > columns)
      break;
    end += cell.bytes;
    columns -= cell.columns;
  }
  return text.substr(0, end);
}

// Return true iff `value` is a real value: not blank, and not a placeholder for something that is unknown.
bool is_known(std::string_view value)
{
  auto const is_space = [](unsigned char character) { return std::isspace(character) != 0; };
  auto trimmed = value | std::views::drop_while(is_space) | std::views::reverse | std::views::drop_while(is_space) | std::views::reverse;
  auto const to_lower = [](unsigned char character) { return static_cast<char>(std::tolower(character)); };
  return !trimmed.empty() && !std::ranges::equal(trimmed | std::views::transform(to_lower), std::string_view{"unknown"});
}

// SideRailWriter
//
// Writes the text of the side rail into its window, line by line from top to bottom. Lines below the last row are ignored.
class SideRailWriter
{
 public:
  // Construct a writer that starts at the first row of `window`.
  explicit SideRailWriter(terminal::BasicWindow& window) : window_(window), size_(window.getmaxyx()) { }

  // Write the pieces of `line` after each other on the next row. If they do not fit, the line is cut off and ends on "...".
  void write_line(std::vector<StyledText> const& line);

  // Start a new group of lines with title `title`: separate it by an empty row from the previous group, if any.
  void begin_group(std::string title);

  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT

 private:
  static constexpr uint32_t text_column = 3;            // The column of the first character: after the separator and two spaces.

  terminal::BasicWindow& window_;                       // The window to write to.
  terminal::Dimension const size_;                      // The size of window_.
  uint32_t row_{0};                                     // The row of the next line.
};

void SideRailWriter::write_line(std::vector<StyledText> const& line)
{
  constexpr std::string_view ellipsis = "...";

  if (row_ >= size_.height() || size_.width() <= text_column + ellipsis.size())
    return;
  std::size_t line_columns = 0;
  for (StyledText const& piece : line)
    line_columns += detail::terminal_text_columns(piece.text);
  std::size_t available_columns = size_.width() - text_column;
  if (line_columns > available_columns)
    available_columns -= ellipsis.size();

  window_.move({row_, text_column});
  for (StyledText const& piece : line)
  {
    std::string_view const fitting = leading_columns(piece.text, available_columns);
    window_.attr_set(rendition_for(piece.style));
    window_.addstr(fitting.data(), static_cast<int>(fitting.size()));
    if (fitting.size() < piece.text.size())
    {
      window_.addstr(ellipsis.data(), static_cast<int>(ellipsis.size()));
      break;
    }
    available_columns -= detail::terminal_text_columns(fitting);
  }
  ++row_;
}

void SideRailWriter::begin_group(std::string title)
{
  if (row_ > 0)
    ++row_;
  write_line({{std::move(title), {.attributes = terminal::Attribute::bold}}});
}

void write_active_todos(SideRailWriter& writer, std::vector<agent::TodoItem> const& todos)
{
  writer.begin_group(detail::format_todo_counts_header(todos, true));
  for (agent::TodoItem const& item : todos)
    if (detail::todo_is_active(item))
      writer.write_line({{detail::todo_status_marker(item.status),
                          {.color = item.status == agent::TodoStatus::InProgress ? NcursesColorRole::Warning : NcursesColorRole::Muted}},
                         {" #" + sanitize_terminal_text(item.id) + " " + sanitize_terminal_text(item.content)}});
}

void write_session(SideRailWriter& writer, TuiFrontEnd& frontend)
{
  auto const mode = frontend.prompt_metadata().mode_refresh();
  auto const provider = frontend.model_selection().provider_refresh();
  auto const model = frontend.model_selection().model_refresh();
  auto const agent = frontend.agent_selection().agent_refresh();

  writer.begin_group("Session");
  // Join what is known as "mode · provider/model".
  std::string metadata;
  auto append = [&metadata](std::string_view separator, std::string_view value) {
    if (!metadata.empty())
      metadata += separator;
    metadata += sanitize_terminal_text(value);
  };
  if (is_known(mode.value))
    append("", mode.value);
  bool const provider_known = is_known(provider.value);
  if (provider_known)
    append(" · ", provider.value);
  if (is_known(model.value))
    append(provider_known ? "/" : " · ", model.value);
  if (!metadata.empty())
    writer.write_line({{std::move(metadata), {.color = NcursesColorRole::Muted}}});
  if (is_known(agent.value))
    writer.write_line({{"agent " + sanitize_terminal_text(agent.value), {.color = NcursesColorRole::Muted}}});
}

void write_running_activity(SideRailWriter& writer, std::vector<SidebarActivityItem> const& activities)
{
  writer.begin_group("Activity");
  for (SidebarActivityItem const& activity : activities)
  {
    if (activity.status != ToolTimelineStatus::Running)
      continue;
    std::vector<StyledText> line{{"[~]", {.color = NcursesColorRole::Warning}}, {" " + sanitize_terminal_text(activity.label)}};
    if (!activity.detail.empty())
      line.push_back({" " + sanitize_terminal_text(activity.detail), {.color = NcursesColorRole::Muted}});
    writer.write_line(line);
  }
}

void write_modified_files(SideRailWriter& writer, std::vector<SidebarModifiedFile> const& files)
{
  writer.begin_group("Modified Files");
  for (SidebarModifiedFile const& file : files)
  {
    std::vector<StyledText> line{{sanitize_terminal_text(file.path)}};
    if (file.added)
      line.push_back({" +" + std::to_string(*file.added), {.color = NcursesColorRole::Success}});
    if (file.removed)
      line.push_back({" -" + std::to_string(*file.removed), {.color = NcursesColorRole::Error}});
    if (!file.added && !file.removed)
      line.push_back({" changed", {.color = NcursesColorRole::Muted}});
    writer.write_line(line);
  }
}

void write_context(SideRailWriter& writer, TuiFrontEnd& frontend)
{
  auto const git_branch = frontend.git_branch().git_branch_refresh();
  auto const reasoning = frontend.model_selection().reasoning_refresh();
  auto const token_count = frontend.session_stats().token_count_refresh();
  auto const percentage = frontend.session_stats().contex_percentage_refresh();
  auto const context_source_count = frontend.prompt_metadata().context_source_count_refresh();

  std::vector<std::string> lines;
  if (is_known(git_branch.value))
    lines.push_back("branch " + sanitize_terminal_text(git_branch.value));
  if (is_known(reasoning.value))
    lines.push_back("reasoning " + sanitize_terminal_text(reasoning.value));
  if (is_known(token_count.value))
    lines.push_back("usage " + token_count.value + (percentage.value == "unknown" ? std::string{} : " (" + percentage.value + ")"));
  if (is_known(context_source_count.value))
    lines.push_back("context sources " + context_source_count.value);
  if (lines.empty())
    return;
  writer.begin_group("Context");
  for (std::string& line : lines)
    writer.write_line({{std::move(line)}});
}

} // namespace

// The side rail is created 1x1 at the top-left: the first layout of its column gives it its real place and size.
TuiSideRail::TuiSideRail(TuiWindowManager& manager, RuntimePresentationState const& presentation)
    : TuiWindow(manager, TuiWindowPlacement::Tiled, std::nullopt, {1, 1}, {0, 0}, terminal::Rendition{terminal::ColorPair{}}), presentation_(presentation)
{
}

//static
bool TuiSideRail::should_display(TuiWindowManager const& manager)
{
  return (manager.open_elements() & hiding_elements) == TuiOpenElement::None &&
         fits(manager.actionable_elements(), core::Application::instance().terminal_context().size());
}

//static
bool TuiSideRail::fits(TuiActionableElement actionable_elements, terminal::Dimension terminal_size)
{
  //FIXME: fold this back into `should_display` as soon as the other caller from `composer.cpp` is gone.
  // While the live sidebar has no actionable data, config::kCanvasMaxWidth is used as the minimum width
  // of the canvas next to the side rail, so that the side rail never makes the canvas narrower than that.
  uint32_t const minimum_canvas_width = actionable_elements != TuiActionableElement::None ? config::kActionableMinCanvasWidth : config::kCanvasMaxWidth;
  return terminal_size.height() >= min_terminal_height && terminal_size.width() >= minimum_canvas_width + width;
}

// Everything is drawn again each time: the theme might have changed, and there are few cells.
//FIXME: this needs a rewrite using the correct approach, using namespace `terminal`. It should not draw everything agqain every frame!
void TuiSideRail::render()
{
  terminal::BasicWindow& window = input_window();
  // This also erases the window.
  window.set_background(terminal::ComplexChar{terminal::GraphemeCluster{L" "}, rendition_for({})});
  window.vline_set({0, 0}, terminal::ComplexChar{terminal::GraphemeCluster{L"│"}, rendition_for({.color = NcursesColorRole::Muted})},
                   static_cast<int>(window.getmaxyx().height()));

  SidebarSnapshot const& sidebar = presentation_.sidebar();
  TuiFrontEnd& frontend = core::Application::tui_frontend();
  SideRailWriter writer(window);
  if (sidebar_has_active_todos(sidebar))
    write_active_todos(writer, sidebar.todos);
  write_session(writer, frontend);
  if (sidebar_has_running_activity(sidebar))
    write_running_activity(writer, sidebar.activity);
  if (!sidebar.modified_files.empty())
    write_modified_files(writer, sidebar.modified_files);
  write_context(writer, frontend);
}

} // namespace ava::tui

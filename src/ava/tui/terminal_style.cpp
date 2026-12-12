// The semantic styles of text on the screen, and their translation to what ncurses draws with in the active theme.
#include "sys.h"
#include "ava/tui/terminal/Color.h"
#include "ava/tui/terminal/ColorPair.h"
#include "ava/tui/terminal/Context.h"
#include "ava/tui/terminal_style.h"
#include "ava/tui/theme.h"
#include "ava/core/Application.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>

namespace ava::tui {
namespace {

using ThemeColor = std::variant<terminal::Color, terminal::ColorIndex>;

constexpr std::size_t kBackgroundRoleCount = 4;
constexpr std::size_t kColorRoleCount = 6;

// All semantic foreground/background combinations allocated for one active theme.
struct ThemeColorPairs
{
  std::array<std::array<terminal::ColorPair, kColorRoleCount>, kBackgroundRoleCount> values{};

  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT
};

// Convert ncurses' 0..1000 component scale to the RGB scale consumed by terminal::Color.
terminal::Color rgb_from_ncurses(int red, int green, int blue)
{
  auto const component = [](int value) { return static_cast<std::uint32_t>((value * 255 + 500) / 1000); };
  return terminal::Color{(component(red) << 16U) | (component(green) << 8U) | component(blue)};
}

// Resolve a custom palette index while retaining the legacy invalid-index fallback.
ThemeColor custom_color(int value, ThemeColor fallback, int color_count)
{
  if (value < 0)
    return terminal::Color{};
  if (value < color_count)
    return static_cast<terminal::ColorIndex>(value);
  return fallback;
}

// Allocate the 4 x 6 semantic table once per theme key; plain and monochrome modes use pair zero.
ThemeColorPairs const* active_theme_color_pairs()
{
  auto& context = core::Application::instance().terminal_context();
  auto const theme = active_tui_theme();
  if (theme.kind == TuiThemeKind::Plain || !context.has_colors())
    return nullptr;

  static std::unordered_map<std::string, ThemeColorPairs> cache;
  auto const theme_key = theme.name + "|" + theme.badge + "|" + theme.revision;
  if (auto const cached = cache.find(theme_key); cached != cache.end())
    return &cached->second;

  std::array<ThemeColor, kColorRoleCount> foregrounds = {terminal::ColorIndex::white,  terminal::ColorIndex::white, terminal::ColorIndex::green,
                                                         terminal::ColorIndex::yellow, terminal::ColorIndex::red,   terminal::ColorIndex::blue};
  std::array<ThemeColor, kBackgroundRoleCount> backgrounds = {terminal::Color{}, terminal::ColorIndex::black, terminal::ColorIndex::black,
                                                              terminal::ColorIndex::black};

  if (theme.kind == TuiThemeKind::Custom && theme.palette)
  {
    auto const& palette = *theme.palette;
    backgrounds[0] = custom_color(palette.screen_bg, terminal::ColorIndex::black, context.colors());
    backgrounds[1] = custom_color(palette.composer_bg, backgrounds[0], context.colors());
    backgrounds[2] = custom_color(palette.tool_bg, backgrounds[1], context.colors());
    backgrounds[3] = custom_color(palette.question_bg, backgrounds[1], context.colors());
    foregrounds[0] = custom_color(palette.text, terminal::ColorIndex::white, context.colors());
    foregrounds[1] = custom_color(palette.muted, terminal::ColorIndex::cyan, context.colors());
    foregrounds[2] = custom_color(palette.success, terminal::ColorIndex::green, context.colors());
    foregrounds[3] = custom_color(palette.warning, terminal::ColorIndex::yellow, context.colors());
    foregrounds[4] = custom_color(palette.error, terminal::ColorIndex::red, context.colors());
    foregrounds[5] = custom_color(palette.accent, terminal::ColorIndex::cyan, context.colors());
  }
  else if (theme.kind == TuiThemeKind::Light)
  {
    // Built-in screen canvas inherits the terminal default background.
    foregrounds[0] = terminal::ColorIndex::black;
    foregrounds[1] = rgb_from_ncurses(430, 430, 430);
    foregrounds[5] = rgb_from_ncurses(120, 360, 780);
    backgrounds[1] = rgb_from_ncurses(914, 933, 961);
    backgrounds[2] = rgb_from_ncurses(902, 918, 949);
    backgrounds[3] = rgb_from_ncurses(875, 902, 953);
  }
  else
  {
    // Context resolves these built-in RGB shades directly or through its indexed palette.
    foregrounds[1] = rgb_from_ncurses(510, 510, 510);
    foregrounds[5] = rgb_from_ncurses(280, 480, 720);
    backgrounds[1] = rgb_from_ncurses(102, 122, 180);
    backgrounds[2] = rgb_from_ncurses(71, 90, 133);
    backgrounds[3] = rgb_from_ncurses(125, 153, 224);
  }

  ThemeColorPairs pairs;
  for (std::size_t background = 0; background < backgrounds.size(); ++background)
  {
    for (std::size_t foreground = 0; foreground < foregrounds.size(); ++foreground)
    {
      pairs.values[background][foreground] =
          std::visit([&context](auto foreground_color, auto background_color) { return context.create_color_pair(foreground_color, background_color); },
                     foregrounds[foreground], backgrounds[background]);
    }
  }
  return &cache.emplace(theme_key, std::move(pairs)).first->second;
}

} // namespace

// Combines the semantic colors and the attributes of `style`.
terminal::Rendition rendition_for(TerminalStyle const& style)
{
  //FIXME: hardcoded colors for Dark and Light should be hidden inside a more generic "theme" library;
  //Plain seems to be even less useful this way because you should at the very least be able to choose
  //to remove the colors but keep the attributes (dim, bold, etc).
  if (tui_plain_output())
    return terminal::Rendition{terminal::ColorPair{}};
  terminal::ColorPair color_pair;
  if (auto const* pairs = active_theme_color_pairs())
    color_pair = pairs->values[static_cast<std::size_t>(style.background)][static_cast<std::size_t>(style.color)];
  return terminal::Rendition{color_pair, style.attributes};
}

} // namespace ava::tui

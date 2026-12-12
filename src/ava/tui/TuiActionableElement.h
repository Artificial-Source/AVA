// The bits of TuiActionableElement: one for every kind of sidebar data that asks for the attention of the user.
#pragma once

#include <cstdint>
#include <utility>

namespace ava::tui {

// TuiActionableElement
//
// One bit for every kind of data of the (live) sidebar that makes it actionable: data that the user might want to act on,
// so that a set of them is a bitwise OR of these values. While any of them is present, the side rail is shown on narrower
// terminals than when the sidebar only shows idle facts.
//
// The operators below make this a bit-flag enum, also for enchantum: utils::to_string prints combinations of these bits.
enum class TuiActionableElement : std::uint8_t
{
  None                          = 0,            // The sidebar contains no actionable data.
  //FIXME: this can be split up into all the different activities that exist, instead of coalescing all in a single bit.
  RunningActivity               = 1u << 0,      // An activity has the status Running, or had that earlier in the run that is in progress.
  ModifiedFiles                 = 1u << 1,      // The list of modified files is not empty.
  ActiveTodos                   = 1u << 2       // A todo is pending or in progress.
};

// All bits of TuiActionableElement.
inline constexpr std::uint8_t tui_actionable_element_bits = (std::to_underlying(TuiActionableElement::ActiveTodos) << 1) - 1;

constexpr TuiActionableElement operator|(TuiActionableElement lhs, TuiActionableElement rhs)
{
  return static_cast<TuiActionableElement>(std::to_underlying(lhs) | std::to_underlying(rhs));
}

constexpr TuiActionableElement operator&(TuiActionableElement lhs, TuiActionableElement rhs)
{
  return static_cast<TuiActionableElement>(std::to_underlying(lhs) & std::to_underlying(rhs));
}

// Return the bits of TuiActionableElement that are not set in `elements`.
constexpr TuiActionableElement operator~(TuiActionableElement elements)
{
  return static_cast<TuiActionableElement>(std::to_underlying(elements) ^ tui_actionable_element_bits);
}

constexpr TuiActionableElement& operator|=(TuiActionableElement& lhs, TuiActionableElement rhs)
{
  lhs = lhs | rhs;
  return lhs;
}

constexpr TuiActionableElement& operator&=(TuiActionableElement& lhs, TuiActionableElement rhs)
{
  lhs = lhs & rhs;
  return lhs;
}

} // namespace ava::tui

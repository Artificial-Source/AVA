// The bits of TuiOpenElement: one for every element of the TUI that can be open, to keep track of a set of them.
#pragma once

#include <cstdint>
#include <utility>

namespace ava::tui {

// TuiOpenElement
//
// One bit for every element of the TUI that can be open (shown until it is dismissed, completed or no longer applies),
// so that a set of open elements is a bitwise OR of these values.
//
// Everything that is open today is still drawn by RuntimeRenderer's ScreenWindow and projected into ComposerSnapshot;
// the comment of each bit names that projection. The select lists are the kinds of ActiveSelectList: they share the single
// SelectListView of the snapshot (ComposerSnapshot::select_list), of which at most one is open at a time.
//
// The operators below make this a bit-flag enum, also for enchantum: utils::to_string prints combinations of these bits.
enum class TuiOpenElement : std::uint32_t
{
  None                          = 0,            // Nothing is open.

  // The palettes of the composer, opened by typing into the draft.
  SlashPalette                  = 1u << 0,      // The slash command palette.
  FileReferencePalette          = 1u << 1,      // The `@` file reference palette.
  PathPalette                   = 1u << 2,      // The path completion palette.

  // Prompts that need an answer.
  PermissionPrompt              = 1u << 3,      // ComposerSnapshot::permission_prompt.
  DockedQuestion                = 1u << 4,      // ComposerSnapshot::question_prompt, docked above the composer (QuestionPromptView::modal is false).
  ModalQuestion                 = 1u << 5,      // ComposerSnapshot::question_prompt, as modal (QuestionPromptView::modal is true).

  // Plugin user interface.
  PluginUiDock                  = 1u << 6,      // ComposerSnapshot::plugin_ui_dock: a plugin Status or Widget.
  PluginUiModal                 = 1u << 7,      // ComposerSnapshot::plugin_ui_modal: a plugin Select or Confirm.

  // Full-screen or modal views.
  CommandOutput                 = 1u << 8,      // ComposerSnapshot::command_output: the scrollable output of a local command.
  SubagentInspector             = 1u << 9,      // ComposerSnapshot::subagent_inspector: one subagent of the /subagents dialog.
  SidebarDrawer                 = 1u << 10,     // ComposerSnapshot::sidebar_drawer_visible: the /sidebar drawer, titled "Session overview".

  // Select lists (ComposerSnapshot::select_list), named after their ActiveSelectList kind.
  HotkeysSelectList             = 1u << 11,     // ActiveSelectList::Hotkeys: the key bindings (/hotkeys).
  SettingsSelectList            = 1u << 12,     // ActiveSelectList::Settings: the settings dialog (/settings).
  ModelSelectList               = 1u << 13,     // ActiveSelectList::Model: the model selector.
  ReasoningSelectList           = 1u << 14,     // ActiveSelectList::Reasoning: the reasoning effort selector.
  ScopedModelsSelectList        = 1u << 15,     // ActiveSelectList::ScopedModels: the scoped model configuration.
  SessionSelectList             = 1u << 16,     // ActiveSelectList::Session: the session selector.
  BranchSummarySelectList       = 1u << 17,     // ActiveSelectList::BranchSummary: the options of a branch summary.
  TranscriptSearchSelectList    = 1u << 18,     // ActiveSelectList::TranscriptSearch: the transcript search.
  ForkUserTurnSelectList        = 1u << 19,     // ActiveSelectList::ForkUserTurn: the user turn to fork from.
  CopyUserTurnSelectList        = 1u << 20,     // ActiveSelectList::CopyUserTurn: the user turn to copy.
  PromptStashSelectList         = 1u << 21,     // ActiveSelectList::PromptStash: the stashed drafts.
  OverviewSelectList            = 1u << 22,     // ActiveSelectList::Overview: the startup overview (/overview).
  SubagentJobListSelectList     = 1u << 23      // ActiveSelectList::SubagentJobList: the job list of the /subagents dialog.
};

// All bits of TuiOpenElement.
inline constexpr std::uint32_t tui_open_element_bits = (std::to_underlying(TuiOpenElement::SubagentJobListSelectList) << 1) - 1;

constexpr TuiOpenElement operator|(TuiOpenElement lhs, TuiOpenElement rhs)
{
  return static_cast<TuiOpenElement>(std::to_underlying(lhs) | std::to_underlying(rhs));
}

constexpr TuiOpenElement operator&(TuiOpenElement lhs, TuiOpenElement rhs)
{
  return static_cast<TuiOpenElement>(std::to_underlying(lhs) & std::to_underlying(rhs));
}

// Return the bits of TuiOpenElement that are not set in `elements`.
constexpr TuiOpenElement operator~(TuiOpenElement elements)
{
  return static_cast<TuiOpenElement>(std::to_underlying(elements) ^ tui_open_element_bits);
}

constexpr TuiOpenElement& operator|=(TuiOpenElement& lhs, TuiOpenElement rhs)
{
  lhs = lhs | rhs;
  return lhs;
}

constexpr TuiOpenElement& operator&=(TuiOpenElement& lhs, TuiOpenElement rhs)
{
  lhs = lhs & rhs;
  return lhs;
}

} // namespace ava::tui

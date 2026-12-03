#pragma once

#include "TuiEventClient.h"
#include "ava/debug/print_members_on.h"

namespace ava::tui {

class RuntimePromptCoordinator;

// AutoResolvingQuestion
//
// Answers the open question of a RuntimePromptCoordinator as soon as its QuestionPrompt::auto_resolve check is true.
//
// The thread that makes that check true calls trigger() afterwards (via CommandRequest::wake_frontend).
// While registered with the TuiEventClientsRegistry (from start() until stop()), the TUI thread then runs the check once,
// and if it returns true, answers and closes the question.
// Except for trigger(), every member function is TUI-thread only.
class AutoResolvingQuestion final : public TuiEventClient
{
 private:
  RuntimePromptCoordinator& coordinator_;       // The owner of this object.
  bool registered_ = false;                     // True from start() until stop().

 public:
  // Construct the auto-resolution of coordinator.
  //
  // The coordinator must outlive this object; normally it owns it.
  explicit AutoResolvingQuestion(RuntimePromptCoordinator& coordinator) : coordinator_(coordinator) { }

  // Unregister from the TuiEventClientsRegistry if still registered.
  ~AutoResolvingQuestion() override { stop(); }

  // Register with the TuiEventClientsRegistry; call this when the coordinator shows a question that has an auto_resolve check.
  void start();

  // Unregister from the TuiEventClientsRegistry, if registered; call this when the coordinator retires its question.
  void stop();

  AVA_DEBUG_PRINT_MEMBERS_ON

 private:
  // Answer the open question if its auto_resolve check returns true.
  void handle() override;
};

} // namespace ava::tui

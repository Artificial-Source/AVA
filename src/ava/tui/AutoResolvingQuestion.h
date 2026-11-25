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
// While registered with the TuiNotificationHandler (from start() until stop()), the TUI thread then runs the check once,
// and if it returns true, answers and closes the question.
// Except for trigger(), every member function is TUI-thread only.
class AutoResolvingQuestion final : public TuiEventClient
{
 private:
  RuntimePromptCoordinator& coordinator_;       // The owner of this object.
  bool registered_ = false;                     // True from start() until stop().

 public:
  // Construct the auto-resolution of coordinator, waking the TUI thread through notify_wakeup.
  //
  // Both must outlive this object; normally coordinator owns it and notify_wakeup is a member of coordinator.
  AutoResolvingQuestion(TuiWakeup& notify_wakeup, RuntimePromptCoordinator& coordinator) : TuiEventClient(notify_wakeup), coordinator_(coordinator) { }

  // Unregister from the TuiNotificationHandler if still registered.
  ~AutoResolvingQuestion() override { stop(); }

  // Register with the TuiNotificationHandler; call this when the coordinator shows a question that has an auto_resolve check.
  void start();

  // Unregister from the TuiNotificationHandler, if registered; call this when the coordinator retires its question.
  void stop();

  // Printing the back-reference would print the coordinator, which opts out of printing.
  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT

 private:
  // Answer the open question if its auto_resolve check returns true.
  void handle() override;
};

} // namespace ava::tui

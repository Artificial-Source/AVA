// The scrollbar of the transcript: the boundary between code that scrolls the transcript and code that draws the scrollbar.
#pragma once

#include "ava/debug/print_members_on.h"

namespace ava::tui {

class RuntimePresentationState;
class FrameScheduler;

// TranscriptScrollbar
//
// The scrollbar at the right edge of the transcript area.
// It is either shown or hidden, and it has a position that follows the scroll position of the transcript.
//
// This class only carries out what it is told: it does not keep track of whether it is shown.
// The caller must know whether it called `show` or `hide` last, and must not call the same one twice in a row.
// Hiding the scrollbar again after a while is up to the caller as well.
//
// All member functions are called by the TUI thread.
class TranscriptScrollbar
{
 public:
  // Construct a hidden scrollbar that publishes its visibility to presentation and requests repaints from frame_scheduler.
  //
  // Both must outlive this object.
  TranscriptScrollbar(RuntimePresentationState& presentation, FrameScheduler& frame_scheduler);

  // Not copyable or movable: the owner keeps track of whether this scrollbar is shown.
  TranscriptScrollbar(TranscriptScrollbar const&) = delete;
  TranscriptScrollbar& operator=(TranscriptScrollbar const&) = delete;
  TranscriptScrollbar(TranscriptScrollbar&&) = delete;
  TranscriptScrollbar& operator=(TranscriptScrollbar&&) = delete;

  // Move the scrollbar to the current scroll position of the transcript.
  //
  // Call this every time the transcript was scrolled, whether the scrollbar is shown or not.
  void update();

  // Make the scrollbar visible; only call this while it is hidden.
  void show();

  // Make the scrollbar invisible; only call this while it is shown.
  void hide();

  // Both members only borrow their objects; printing them reveals their identity only.
  AVA_DEBUG_PRINT_MEMBERS_ON

 private:
  // Borrowed session projection that the paint stage reads the visibility of the scrollbar from.
  RuntimePresentationState& presentation_;

  // Borrowed scheduler of the renderer, used to get a changed scrollbar painted.
  FrameScheduler& frame_scheduler_;
};

} // namespace ava::tui

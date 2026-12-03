#include "sys.h"
#include "TuiEventBlockManager.h"
#include "debug.h"

#include <utility>

namespace ava::tui {

TuiEventBlock::TuiEventBlock(TuiEventBlock&& other) noexcept :
  event_block_manager_(other.event_block_manager_), events_(std::exchange(other.events_, EventMask{utils::threading::EventLoop::no_events}))
{
}

TuiEventBlock& TuiEventBlock::operator=(TuiEventBlock&& other) noexcept
{
  // A token can not be rebound to another TuiEventBlockManager. There is only one (TuiFrontEnd::event_block_manager_),
  // so this means that a token of a test or of an old frontend is mixed up with one of the current frontend.
  ASSERT(&event_block_manager_ == &other.event_block_manager_);
  if (this != &other)
  {
    reset();
    events_ = std::exchange(other.events_, EventMask{utils::threading::EventLoop::no_events});
  }
  return *this;
}

void TuiEventBlock::reset() noexcept
{
  if (events_.none())
    return;
  event_block_manager_.unblock(std::exchange(events_, EventMask{utils::threading::EventLoop::no_events}));
}

TuiFdBlock& TuiFdBlock::operator=(TuiFdBlock&& other) noexcept
{
  if (this != &other)
  {
    reset();
    event_block_manager_ = std::exchange(other.event_block_manager_, nullptr);
  }
  return *this;
}

void TuiFdBlock::reset() noexcept
{
  if (TuiEventBlockManager* event_block_manager = std::exchange(event_block_manager_, nullptr))
    event_block_manager->unblock_fd();
}

TuiEventBlockManager::~TuiEventBlockManager()
{
  // Paranoia check: every token unblocks what it blocked, and tokens are held by objects that the TuiSession owns,
  // which TuiFrontEnd::run destroys before this manager.
  ASSERT(blocked_.none() && fd_block_count_ == 0);
}

TuiEventBlock TuiEventBlockManager::block(EventLoop::Event event, EventLoop::EventMask allowed_events)
{
  // Pass the single Event whose priority the caller has, not a mask: everything from that Event onward is blocked.
  ASSERT(event.is_single_bit());
  // event and every more significant bit (an Event that is registered later has a lower priority), except allowed_events.
  EventLoop::EventMask const events = ~(event - 1) & ~allowed_events;
  for (EventLoop::Event const blocked_event : events)
    if (block_counts_[EventLoop::index(blocked_event)]++ == 0)
      blocked_ |= blocked_event;
  return {*this, events};
}

bool TuiEventBlockManager::queue_blocked(EventLoop::Event event)
{
  if (!is_blocked(event))
    return false;
  pending_ |= event;
  return true;
}

// A failing notify (the event loop can not write its wakeup descriptor anymore) terminates the program: the TUI thread
// could not be woken up anymore anyway.
void TuiEventBlockManager::unblock(EventLoop::EventMask events) noexcept
{
  EventLoop::EventMask unblocked{EventLoop::no_events};
  for (EventLoop::Event const blocked_event : events)
  {
    std::uint32_t& block_count = block_counts_[EventLoop::index(blocked_event)];
    // Paranoia check: only a token unblocks, exactly the events that it blocked (see TuiEventBlock::reset), so every
    // count that it decrements was incremented by `block` before.
    ASSERT(block_count > 0);
    if (--block_count == 0)
      unblocked |= blocked_event;
  }
  blocked_ &= ~unblocked;
  // Only events that arrived while they were blocked need to be notified again. These are all software Events (only those
  // are passed to `queue_blocked`), which EventLoop::notify accepts; it also accepts several of them at once.
  EventLoop::EventMask const renotify = unblocked & pending_;
  if (renotify.none())
    return;
  pending_ &= ~renotify;
  event_loop_.notify(renotify);
}

TuiFdBlock TuiEventBlockManager::block_fd()
{
  ++fd_block_count_;
  return TuiFdBlock{*this};
}

bool TuiEventBlockManager::queue_fd_blocked()
{
  if (fd_block_count_ == 0)
    return false;
  fd_pending_ = true;
  return true;
}

// A failing notify terminates the program, as in unblock.
void TuiEventBlockManager::unblock_fd() noexcept
{
  // Paranoia check: only a TuiFdBlock that holds a block unblocks (see TuiFdBlock::reset), and each of those
  // incremented the count in block_fd.
  ASSERT(fd_block_count_ > 0);
  if (--fd_block_count_ > 0 || !fd_pending_)
    return;
  // Terminal input was read and queued while the fd was blocked: have it dispatched in the next turn.
  fd_pending_ = false;
  event_loop_.notify(terminal_input_pending_event_);
}

} // namespace ava::tui

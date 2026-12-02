// Holds back software Events of the TUI event loop while an object (normally a modal one) blocks them.
#pragma once

#include "ava/debug/print_members_on.h"
#include "utils/Array.h"
#include "utils/threading/EventLoop.h"

#include <cstdint>

namespace ava::tui {

class TuiEventBlockManager;

// TuiEventBlock
//
// The RAII token of a block of TUI events: the events that it blocks stay blocked until it is destroyed or reset.
// Created by TuiEventBlockManager::block, or empty by the public constructor (for a member that blocks later).
//
// Move-only: a moved-from token is empty, so that every block is released exactly once.
// TUI thread only, like the TuiEventBlockManager that it borrows.
class TuiEventBlock
{
 public:
  using EventMask = utils::threading::EventLoop::EventMask;

 private:
  TuiEventBlockManager& event_block_manager_;   // Borrow of TuiFrontEnd::event_block_manager_.
  EventMask events_;                            // The events that this token blocks; empty when released or moved from.

  friend class TuiEventBlockManager;
  // Called by TuiEventBlockManager::block, after it blocked events.
  TuiEventBlock(TuiEventBlockManager& event_block_manager, EventMask events) : event_block_manager_(event_block_manager), events_(events) { }

 public:
  // Construct an empty token of event_block_manager, that blocks nothing; assign the result of `block` to it later.
  explicit TuiEventBlock(TuiEventBlockManager& event_block_manager) : event_block_manager_(event_block_manager), events_(utils::threading::EventLoop::no_events) { }

  // Take over the block of other, which becomes empty.
  TuiEventBlock(TuiEventBlock&& other) noexcept;

  // Release the block of this token, then take over the block of other, which becomes empty.
  //
  // Both tokens must belong to the same TuiEventBlockManager.
  TuiEventBlock& operator=(TuiEventBlock&& other) noexcept;

  // Release the block, if any.
  ~TuiEventBlock() { reset(); }

  // Release the block now, if any; the token is empty afterwards.
  //
  // Events that are no longer blocked by any token, and that arrived while they were blocked, are notified again.
  void reset() noexcept;

  // Return the events that this token blocks; empty when it was released or moved from.
  [[nodiscard]] EventMask events() const { return events_; }

  AVA_DEBUG_PRINT_MEMBERS_ON
};

// TuiEventBlockManager
//
// Decides which software Events of the TUI event loop TuiFrontEnd::run dispatches, and holds back the others.
//
// The priority of an Event is the order in which TuiFrontEnd::run dispatches it, which is the order in which it was
// registered: a later registered Event has a more significant bit. A modal object blocks the events that follow its own
// priority with `block`, for as long as it keeps the returned token: then only events of a higher priority are dispatched.
// A blocked Event that arrives is not lost: it is remembered once (notifications coalesce) and notified again as soon as
// no token blocks it anymore, so that it is dispatched in the next turn of the event loop.
//
// Several tokens may block the same Event; it stays blocked until the last of them is released, in any order.
//
// Only software Events (EventLoop::watch_event) can be blocked: TuiFrontEnd::run asks `queue_blocked` only about those,
// so that bits of fd and signal Events in a block have no effect. Nor are timers affected: TuiTimeoutHandler::expire
// runs at the start of every turn and the timer-started Event is never blocked.
//
// Every member function is TUI-thread only.
class TuiEventBlockManager
{
 public:
  using EventLoop = utils::threading::EventLoop;

 private:
  EventLoop& event_loop_;       // Borrow of TuiFrontEnd::event_loop_, to notify unblocked events that are pending.
  // The number of tokens that block each Event.
  utils::Array<std::uint32_t, EventLoop::max_number_of_events, EventLoop::Index> block_counts_{};
  // The events whose block count is larger than zero.
  EventLoop::EventMask blocked_{EventLoop::no_events};
  // The blocked events that arrived since they were blocked; each is notified again when it is unblocked.
  EventLoop::EventMask pending_{EventLoop::no_events};

 public:
  // Construct a manager of event_loop, that blocks nothing; event_loop must outlive it.
  explicit TuiEventBlockManager(EventLoop& event_loop) : event_loop_(event_loop) { }

  // Every token must have been released.
  ~TuiEventBlockManager();

  // Not copyable or movable: tokens refer to it by address.
  TuiEventBlockManager(TuiEventBlockManager const&) = delete;
  TuiEventBlockManager& operator=(TuiEventBlockManager const&) = delete;

  // Block event, a single bit that is the priority of the caller, and every event that follows it, except allowed_events.
  //
  // Returns the token that keeps these events blocked; discarding it unblocks them at once.
  // Use allowed_events for the lower priority events that must still be dispatched while the caller blocks the rest.
  [[nodiscard]] TuiEventBlock block(EventLoop::Event event, EventLoop::EventMask allowed_events = EventLoop::EventMask{EventLoop::no_events});

  // Called by TuiFrontEnd::run for each software Event that it is about to dispatch.
  //
  // Returns true when event is indeed blocked: it is then remembered and notified again once it is unblocked.
  // Otherwise returns false meaning the event must be dispatched.
  [[nodiscard]] bool queue_blocked(EventLoop::Event event);

  // Return true when event is blocked by at least one token.
  [[nodiscard]] bool is_blocked(EventLoop::Event event) const { return (blocked_ & event).any(); }

  AVA_DEBUG_PRINT_MEMBERS_ON

 private:
  friend class TuiEventBlock;
  // Called by a TuiEventBlock that releases its block of events.
  void unblock(EventLoop::EventMask events) noexcept;
};

} // namespace ava::tui

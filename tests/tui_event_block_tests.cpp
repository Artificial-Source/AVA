// Exercise TuiEventBlockManager on a real EventLoop, dispatching like TuiFrontEnd::run without a terminal.
#include "sys.h"
#include "tests/support/test_harness.h"
#include "ava/tui/TuiEventBlockManager.h"
#include "utils/threading/EventLoop.h"

#include <chrono>
#include <functional>
#include <utility>

namespace {

using utils::threading::EventLoop;
using ava::tui::TuiEventBlock;
using ava::tui::TuiEventBlockManager;
using ava::tui::TuiFdBlock;
using EventMask = EventLoop::EventMask;

constexpr EventMask no_events{EventLoop::no_events};

// Test-thread event loop with four software Events, registered in priority order e0 (highest) to e3 (lowest).
// Before them, like in TuiFrontEnd, the terminal-input-pending Event, which the manager notifies when the fd is unblocked.
struct FourEvents
{
  EventLoop event_loop;
  EventLoop::Event const input_pending = event_loop.watch_event();
  EventLoop::Event const e0 = event_loop.watch_event();
  EventLoop::Event const e1 = event_loop.watch_event();
  EventLoop::Event const e2 = event_loop.watch_event();
  EventLoop::Event const e3 = event_loop.watch_event();
  TuiEventBlockManager event_block_manager{event_loop, input_pending};

  // Do one turn of the event loop without sleeping, like TuiFrontEnd::run: ask the manager about every Event, in priority order.
  // on_dispatch, if given, is called for each dispatched Event before the next one is considered.
  // Returns the dispatched Events.
  EventMask turn(std::function<void(EventLoop::Event)> const& on_dispatch = {})
  {
    event_loop.wait_until(std::chrono::steady_clock::now());
    EventMask dispatched = no_events;
    for (EventLoop::Event const event : event_loop.result().events())
    {
      if (event_block_manager.queue_blocked(event))
        continue;
      dispatched |= event;
      if (on_dispatch)
        on_dispatch(event);
    }
    return dispatched;
  }

  AVA_DEBUG_PRINT_MEMBERS_OPT_OUT
};

// Protect the default block: the given Event and every Event after it, but none before it.
// Blocked Events that arrive are held, and dispatched once in the next turn after the block is released.
void test_block_holds_following_events_until_released()
{
  FourEvents events;
  TuiEventBlock block = events.event_block_manager.block(events.e1);
  expect(!events.event_block_manager.is_blocked(events.e0) && events.event_block_manager.is_blocked(events.e1) &&
             events.event_block_manager.is_blocked(events.e2) && events.event_block_manager.is_blocked(events.e3),
         "block(e1) blocks e1 and every lower priority Event, but not e0");
  events.event_loop.notify(events.e0 | events.e1 | events.e3);
  expect(events.turn() == events.e0, "only the Event before the blocker is dispatched while blocked");
  expect(events.turn() == no_events, "held Events do not wake the loop again while they stay blocked");
  block.reset();
  expect(events.turn() == (events.e1 | events.e3), "releasing the block notifies exactly the held Events again");
  expect(events.turn() == no_events, "a held Event is dispatched only once after its release");
}

// Protect against spurious dispatches: releasing a block notifies nothing when no blocked Event arrived.
void test_release_without_pending_events_notifies_nothing()
{
  FourEvents events;
  {
    TuiEventBlock block = events.event_block_manager.block(events.e0);
  }
  expect(events.turn() == no_events, "an unblocked Event that did not arrive while it was blocked is not notified");
}

// Protect overlapping blocks: an Event stays blocked until the last token that blocks it is released, in either order.
void test_overlapping_blocks_release_in_any_order()
{
  for (bool const release_first_token_first : {true, false})
  {
    FourEvents events;
    TuiEventBlock first = events.event_block_manager.block(events.e1);
    TuiEventBlock second = events.event_block_manager.block(events.e2);
    events.event_loop.notify(events.e2);
    expect(events.turn() == no_events, "an Event blocked by two tokens is held");
    (release_first_token_first ? first : second).reset();
    expect(events.event_block_manager.is_blocked(events.e2) && events.turn() == no_events,
           "an Event stays blocked and held while another token still blocks it");
    (release_first_token_first ? second : first).reset();
    expect(!events.event_block_manager.is_blocked(events.e2) && events.turn() == events.e2,
           "an Event is notified again once the last token that blocks it is released");
  }
}

// Protect allowed_events: the exceptions of a block are dispatched while the rest stays held.
void test_allowed_events_are_dispatched()
{
  FourEvents events;
  TuiEventBlock block = events.event_block_manager.block(events.e0, events.e2);
  events.event_loop.notify(events.e0 | events.e1 | events.e2 | events.e3);
  expect(events.turn() == events.e2, "an allowed Event is dispatched while the other blocked Events are held");
  block.reset();
  expect(events.turn() == (events.e0 | events.e1 | events.e3), "the held Events follow after the release");
}

// Protect a block that a dispatched Event creates: it already holds the lower priority Events of the same turn.
void test_block_created_during_dispatch_holds_rest_of_turn()
{
  FourEvents events;
  TuiEventBlock block{events.event_block_manager};
  events.event_loop.notify(events.e0 | events.e2);
  EventMask const dispatched = events.turn([&](EventLoop::Event event) {
    if (event == events.e0)
      block = events.event_block_manager.block(events.e1);
  });
  expect(dispatched == events.e0, "an Event that follows the blocker in the same turn is held");
  block.reset();
  expect(events.turn() == events.e2, "the Event held in the turn of the blocker is dispatched after the release");
}

// Protect the move-only token: a moved-from token releases nothing; assignment releases the old block first.
void test_token_moves_release_exactly_once()
{
  FourEvents events;
  TuiEventBlock holder{events.event_block_manager};
  TuiEventBlock first = events.event_block_manager.block(events.e2);
  holder = std::move(first);
  first.reset();
  expect(events.event_block_manager.is_blocked(events.e2) && first.events().none(), "resetting a moved-from token releases nothing");
  TuiEventBlock moved_constructed{std::move(holder)};
  holder.reset();
  expect(events.event_block_manager.is_blocked(events.e2), "move construction transfers the block");
  moved_constructed = events.event_block_manager.block(events.e3);
  expect(!events.event_block_manager.is_blocked(events.e2) && events.event_block_manager.is_blocked(events.e3),
         "assigning a new block releases the old one");
}

// Protect against spurious input services: releasing an fd block notifies nothing when no input was read while blocked.
void test_fd_release_without_queued_input_notifies_nothing()
{
  FourEvents events;
  expect(!events.event_block_manager.queue_fd_blocked(), "the terminal input fd is not blocked without a token");
  {
    TuiFdBlock block = events.event_block_manager.block_fd();
  }
  expect(!events.event_block_manager.queue_fd_blocked(), "releasing the only token unblocks the terminal input fd");
  expect(events.turn() == no_events, "an fd block without queued input notifies nothing when it is released");
}

// Protect overlapping fd blocks: input stays held back until the last token is released, in either order,
// and then the terminal-input-pending Event is notified exactly once.
void test_fd_overlapping_blocks_release_in_any_order()
{
  for (bool const release_first_token_first : {true, false})
  {
    FourEvents events;
    TuiFdBlock first = events.event_block_manager.block_fd();
    TuiFdBlock second = events.event_block_manager.block_fd();
    expect(events.event_block_manager.queue_fd_blocked(), "the terminal input fd is blocked while tokens exist");
    (release_first_token_first ? first : second).reset();
    expect(events.turn() == no_events, "releasing a token while another one exists notifies nothing");
    expect(events.event_block_manager.queue_fd_blocked(), "the terminal input fd stays blocked while another token exists");
    (release_first_token_first ? second : first).reset();
    expect(events.turn() == events.input_pending, "releasing the last token notifies the terminal-input-pending Event");
    expect(events.turn() == no_events, "the terminal-input-pending Event is notified only once");
    expect(!events.event_block_manager.queue_fd_blocked(), "the terminal input fd is unblocked after the last release");
  }
}

// Protect the move-only fd token: an empty token releases nothing; assigning a new block over a held one never
// unblocks the fd in between, and the final release notifies exactly once.
void test_fd_token_moves_release_exactly_once()
{
  FourEvents events;
  {
    TuiFdBlock empty;
    empty.reset();
  }
  TuiFdBlock holder;
  holder = events.event_block_manager.block_fd();
  expect(events.event_block_manager.queue_fd_blocked(), "move assignment transfers the block to a default constructed token");
  holder = events.event_block_manager.block_fd();
  expect(events.turn() == no_events, "assigning a new block over a held one does not unblock the fd in between");
  TuiFdBlock moved_constructed{std::move(holder)};
  holder.reset();
  expect(events.event_block_manager.queue_fd_blocked(), "resetting a moved-from token releases nothing");
  moved_constructed.reset();
  expect(events.turn() == events.input_pending, "releasing the only remaining token notifies the terminal-input-pending Event once");
  moved_constructed.reset();
  expect(events.turn() == no_events && !events.event_block_manager.queue_fd_blocked(), "resetting a released token does nothing");
}

}  // namespace

// Run the TuiEventBlockManager contracts.
void run_tui_event_block_tests()
{
  test_block_holds_following_events_until_released();
  test_release_without_pending_events_notifies_nothing();
  test_overlapping_blocks_release_in_any_order();
  test_allowed_events_are_dispatched();
  test_block_created_during_dispatch_holds_rest_of_turn();
  test_token_moves_release_exactly_once();
  test_fd_release_without_queued_input_notifies_nothing();
  test_fd_overlapping_blocks_release_in_any_order();
  test_fd_token_moves_release_exactly_once();
}

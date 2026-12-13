#!/usr/bin/env python3
"""Deterministic unit/integration tests for the standard-library RPC client."""

from __future__ import annotations

import argparse
import json
import pathlib
import queue
import sys
import threading
import tempfile
from cli_test_support import require
from fake_provider import RpcTombstoneServer
from timeout_support import test_timeout
from typing import Any


def fake_command(source: str) -> list[str]:
    return [sys.executable, "-u", "-c", source]


def test_timeout_tombstone(AvaRpcClient: type[Any]) -> None:
    with tempfile.TemporaryDirectory(prefix="ava-rpc-tombstone-") as temporary:
        with RpcTombstoneServer(temporary) as server:
            client = AvaRpcClient(server.command)
            try:
                try:
                    client.request("get_state", request_id="reused", timeout=test_timeout(0.02))
                    raise AssertionError("timed request unexpectedly completed")
                except queue.Empty:
                    pass
                server.wait_for_request()
                try:
                    client.request("get_state", request_id="reused", timeout=test_timeout(2))
                    raise AssertionError("timed-out id was reusable before its late response")
                except ValueError:
                    pass
                server.release_response()
                event = client.events.get(timeout=test_timeout(5))
                require(event["name"] == "late_response_sent", f"expected late response marker: {event}")
                reused = client.request("get_state", request_id="reused", timeout=test_timeout(5))
                require(reused == {"generation": 2}, f"reused id received the wrong generation: {reused}")
                require(client.close(timeout=test_timeout(5)) == 0, "tombstone server did not exit cleanly")
            finally:
                if client.process.poll() is None:
                    client.process.kill()
                    client.process.wait(timeout=test_timeout(5))


def test_resolver_cancel_race_isolated(AvaRpcClient: type[Any], RpcError: type[BaseException]) -> None:
    server = r'''
import json, sys
prompt = json.loads(sys.stdin.readline())
print(json.dumps({
  "schema_version": 1, "event_id": "permission-event", "request_id": prompt["id"],
  "correlation_id": prompt["id"], "name": "permission_requested", "type": "permission_requested",
  "payload": {"resolver_request_id": "permission-race", "operation": "edit"}
}), flush=True)
other = None
late = False
while True:
    line = sys.stdin.readline()
    if not line:
        break
    request = json.loads(line)
    if request["type"] == "get_protocol":
        other = request["id"]
    elif request["type"] == "cancel":
        print(json.dumps({"id": request["id"], "type": "response", "success": True, "result": {"active_run": True}}), flush=True)
        print(json.dumps({"id": prompt["id"], "type": "response", "success": False,
                          "error": {"code": "canceled", "message": "agent loop canceled"}}), flush=True)
    elif request["type"] == "permission_reply":
        print(json.dumps({"id": request["id"], "type": "response", "success": False,
                          "error": {"code": "invalid_request", "message": "permission_reply has no matching pending request"}}), flush=True)
        late = True
    if other is not None and late:
        print(json.dumps({"id": other, "type": "response", "success": True, "result": {"protocol_version": 1}}), flush=True)
        other = None
'''
    hook_started = threading.Event()
    release_hook = threading.Event()

    def permission_hook(_event: dict[str, Any]) -> str:
        hook_started.set()
        require(release_hook.wait(test_timeout(5)), "permission hook was not released after cancellation")
        return "allow"

    client = AvaRpcClient(fake_command(server), on_permission=permission_hook)
    prompt_result: list[BaseException | dict[str, Any]] = []
    other_result: list[BaseException | dict[str, Any]] = []

    def prompt_request() -> None:
        try:
            prompt_result.append(client.request("prompt", request_id="prompt", message="edit", timeout=test_timeout(5)))
        except BaseException as error:
            prompt_result.append(error)

    def unrelated_request() -> None:
        try:
            other_result.append(client.request("get_protocol", request_id="other", timeout=test_timeout(5)))
        except BaseException as error:
            other_result.append(error)

    prompt_thread = threading.Thread(target=prompt_request)
    other_thread = threading.Thread(target=unrelated_request)
    try:
        prompt_thread.start()
        require(hook_started.wait(test_timeout(5)), "permission hook did not start")
        other_thread.start()
        canceled = client.request("cancel", request_id="cancel", timeout=test_timeout(5))
        require(canceled["active_run"] is True, f"cancel did not find the active prompt: {canceled}")
        release_hook.set()
        prompt_thread.join(test_timeout(5))
        other_thread.join(test_timeout(5))
        require(not prompt_thread.is_alive() and not other_thread.is_alive(), "RPC requests did not settle after cancel")
        require(len(prompt_result) == 1 and isinstance(prompt_result[0], RpcError),
                f"canceled prompt did not return an RPC error: {prompt_result}")
        require(other_result == [{"protocol_version": 1}], f"cancel affected unrelated request: {other_result}")
        # The unrelated response can arrive before the resolver processes its rejection. Close joins the resolver.
        require(client.close(timeout=test_timeout(5)) == 0, "cancellation server did not exit cleanly")
        require(client.hook_errors.empty(), "benign late resolver rejection was reported as a hook error")
    finally:
        release_hook.set()
        if prompt_thread.ident is not None:
            prompt_thread.join(test_timeout(5))
        if other_thread.ident is not None:
            other_thread.join(test_timeout(5))
        if client.process.poll() is None:
            client.process.kill()
            client.process.wait(timeout=test_timeout(5))


def test_hook_failure_queue_does_not_poison_request(AvaRpcClient: type[Any]) -> None:
    server = r'''
import json, sys
prompt = json.loads(sys.stdin.readline())
print(json.dumps({"schema_version": 1, "event_id": "question", "request_id": prompt["id"],
                  "correlation_id": prompt["id"], "name": "question_requested", "type": "question_requested",
                  "payload": {"resolver_request_id": "question-1"}}), flush=True)
print(json.dumps({"id": prompt["id"], "type": "response", "success": True, "result": {"final_text": "still completed"}}), flush=True)
'''
    callback_errors: list[BaseException] = []
    callback_completed = threading.Event()

    def on_hook_error(error: BaseException) -> None:
        callback_errors.append(error)
        callback_completed.set()

    def broken_hook(_event: dict[str, Any]) -> None:
        raise ValueError("hook failed independently")

    client = AvaRpcClient(fake_command(server), on_question=broken_hook, on_hook_error=on_hook_error)
    try:
        result = client.request("prompt", request_id="prompt", message="ask", timeout=test_timeout(5))
        require(result["final_text"] == "still completed", f"hook failure affected prompt: {result}")
        error = client.hook_errors.get(timeout=test_timeout(5))
        require(callback_completed.wait(test_timeout(5)), "hook error callback did not complete")
        require(isinstance(error, ValueError) and callback_errors == [error],
                f"callback errors {callback_errors} did not match queued hook error {error!r}")
        require(client.close(timeout=test_timeout(5)) == 0, "hook failure server did not exit cleanly")
    finally:
        if client.process.poll() is None:
            client.process.kill()
            client.process.wait(timeout=test_timeout(5))


def test_timeout_then_eof_settles_pending_requests(AvaRpcClient: type[Any]) -> None:
    server = r'''
import json, sys
json.loads(sys.stdin.readline())
json.loads(sys.stdin.readline())
print(json.dumps({"name": "pending_received", "type": "pending_received", "payload": {}}), flush=True)
json.loads(sys.stdin.readline())
'''
    client = AvaRpcClient(fake_command(server))
    outcome: list[BaseException | dict[str, Any]] = []

    def pending_request() -> None:
        try:
            outcome.append(client.request("get_state", request_id="pending", timeout=test_timeout(5)))
        except BaseException as error:
            outcome.append(error)

    worker = threading.Thread(target=pending_request)
    try:
        try:
            client.request("get_state", request_id="timed-out", timeout=test_timeout(0.02))
            raise AssertionError("withheld request unexpectedly completed")
        except queue.Empty:
            pass
        worker.start()
        require(client.events.get(timeout=test_timeout(5))["name"] == "pending_received",
                "server did not acknowledge the pending request")
        client.send({"id": "release-eof", "type": "exit"})
        worker.join(test_timeout(5))
        require(not worker.is_alive(), "EOF left a pending request blocked")
        require(len(outcome) == 1 and isinstance(outcome[0], EOFError), f"expected EOF for pending request: {outcome}")
        require(client.close(timeout=test_timeout(5)) == 0, "EOF server did not exit cleanly")
        for request_id in ("timed-out", "fresh"):
            try:
                client.request("get_state", request_id=request_id, timeout=test_timeout(5))
                raise AssertionError(f"closed client admitted {request_id}")
            except RuntimeError:
                pass
    finally:
        if client.process.poll() is None:
            client.process.kill()
            client.process.wait(timeout=test_timeout(5))
        if worker.ident is not None:
            worker.join(test_timeout(5))


def test_closed_server_stdin_reports_broken_pipe(AvaRpcClient: type[Any]) -> None:
    server = r'''
import json, os
os.close(0)
print(json.dumps({"name": "stdin_closed", "type": "stdin_closed", "payload": {}}), flush=True)
'''
    client = AvaRpcClient(fake_command(server))
    try:
        require(client.events.get(timeout=test_timeout(5))["name"] == "stdin_closed", "server did not close stdin")
        try:
            client.request("get_state", request_id="broken-pipe", timeout=test_timeout(5))
            raise AssertionError("request write succeeded after the server closed stdin")
        except BrokenPipeError:
            pass
        require(client.close(timeout=test_timeout(5)) == 0, "broken-pipe server did not exit cleanly")
    finally:
        if client.process.poll() is None:
            client.process.kill()
            client.process.wait(timeout=test_timeout(5))


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", required=True, type=pathlib.Path)
    args = parser.parse_args()
    sys.path.insert(0, str(args.source / "examples/rpc-client"))
    from ava_rpc_client import AvaRpcClient, RpcError  # pylint: disable=import-error,import-outside-toplevel

    test_timeout_tombstone(AvaRpcClient)
    test_resolver_cancel_race_isolated(AvaRpcClient, RpcError)
    test_hook_failure_queue_does_not_poison_request(AvaRpcClient)
    test_timeout_then_eof_settles_pending_requests(AvaRpcClient)
    test_closed_server_stdin_reports_broken_pipe(AvaRpcClient)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

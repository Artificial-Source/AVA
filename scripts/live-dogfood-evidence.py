#!/usr/bin/env python3
"""Check the actual AVA RPC and session records from the two live dogfoods."""

import json
import os
from itertools import islice
from pathlib import Path
import sys


EDIT_TOOLS = ("apply_patch", "edit_file")


class EvidenceError(Exception):
    def __init__(self, message, status=1):
        super().__init__(message)
        self.status = status


def require(condition, message, status=1):
    if not condition:
        raise EvidenceError(message, status)


def records(stream, *, growing=False):
    while line := stream.readline():
        if not line.endswith(b"\n"):
            if growing:
                stream.seek(-len(line), os.SEEK_CUR)
                return
            raise EvidenceError("unterminated dogfood JSONL record")
        record = json.loads(line)
        require(isinstance(record, dict), "dogfood JSONL record is not an object")
        yield record


def obj(record, key):
    value = record.get(key)
    return value if isinstance(value, dict) else {}


def text(record, key):
    value = record.get(key)
    return value if isinstance(value, str) else ""


def is_response(record, request_id):
    return record.get("type") == "response" and record.get("id") == request_id


def is_prompt_event(record, session_id=None):
    return (record.get("request_id") == "prompt" and record.get("correlation_id") == "prompt"
            and (session_id is None or record.get("session_id") == session_id))


def poll(mode, rpc_path, offset, replied_path, error_path):
    # Read each complete line only once while the writer is still active.
    status = "waiting"
    with open(rpc_path, "rb") as stream:
        stream.seek(int(offset))
        for record in records(stream, growing=True):
            if is_response(record, "prompt"):
                status = "ready"
                if record.get("success") is False:
                    status = "failed"
                    with open(error_path, "w", encoding="utf-8") as error_log:
                        print(json.dumps(obj(record, "error"), ensure_ascii=False), file=error_log)
                break
            if record.get("type") != "permission_requested" or not is_prompt_event(record):
                continue
            payload = obj(record, "payload")
            resolver_id = text(payload, "resolver_request_id")
            require(resolver_id and not any(c.isspace() for c in resolver_id), "invalid permission resolver ID")
            with open(replied_path, "r+", encoding="utf-8") as replied:
                if resolver_id in replied.read().splitlines():
                    continue
                if mode == "coding" and payload.get("tool_name") in ("skill", *EDIT_TOOLS, "write_file"):
                    decision, reason = "allow", "approved by live coding dogfood"
                elif mode == "coding":
                    decision, reason = "deny", "live coding dogfood only permits skill and file mutation tools"
                else:
                    decision, reason = "deny", "live dogfood only permits read-only tool use"
                reply = {"id": f"reply-{resolver_id}", "type": "permission_reply", "request_id": resolver_id,
                         "correlation_id": "prompt", "decision": decision, "reason": reason}
                with open(3, "w", encoding="utf-8", closefd=False) as rpc_input:
                    print(json.dumps(reply), file=rpc_input)
                print(resolver_id, file=replied)
        print(stream.tell(), status)


def completed_tools(transcript, prompt_index, validation_index, session_id, coding):
    started = set()
    approved_skills = set()
    skill_requests = {}
    skill_results = {}
    completed = {}
    for i, record in enumerate(islice(transcript, validation_index)):
        if not is_prompt_event(record, session_id):
            continue
        kind = record.get("type")
        payload = obj(record, "payload")
        tool, call = text(payload, "tool"), text(payload, "call_id")
        resolver_id = text(payload, "resolver_request_id")
        if kind == "permission_requested" and payload.get("tool_name") == "skill" and resolver_id:
            skill_requests[resolver_id] = text(payload, "permission_request_id")
        elif kind == "permission_replied" and payload.get("decision") == "allow" and skill_requests.get(resolver_id):
            approved_skills.add(skill_requests[resolver_id])
        elif i < prompt_index:
            if kind == "tool_start" and tool and call:
                started.add((tool, call))
            elif kind == "tool_result" and payload.get("status") == "success" and (tool, call) in started:
                permission_ids = payload.get("permission_request_ids")
                ids = {value for value in permission_ids if isinstance(value, str)} if isinstance(permission_ids, list) else set()
                if coding and tool == "skill":
                    skill_results[call] = ids
                else:
                    completed[tool, call] = ids
    # The worker may emit its result as soon as the resolver wakes it, before
    # the RPC reader publishes permission_replied.
    for call, ids in skill_results.items():
        if matching_ids := ids & approved_skills:
            completed["skill", call] = matching_ids
    return completed, approved_skills


def require_tools(completed, coding, context, status):
    names = {name for name, _ in completed}
    require("read_file" in names, f"{context} missing successful read_file result", status)
    if coding:
        require("skill" in names, f"{context} missing successful skill result with matching approval", status)
        require(names.intersection(EDIT_TOOLS), f"{context} missing successful apply_patch/edit_file result", status)


def check_session(session_path, sessions_dir, marker, completed, approved_skills):
    path = Path(session_path).resolve()
    require(Path(sessions_dir).resolve() in path.parents and path.suffix == ".jsonl" and path.is_file(),
            "validation did not identify a persisted coding session in the dogfood state directory")
    calls, texts = {}, {}
    bound, committed, allowed, tool_turns = set(), set(), set(), set()
    final_index, final_turn, final_reason = -1, "", ""
    last_bound = -1
    with path.open("rb") as stream:
        for i, entry in enumerate(records(stream)):
            kind, data = entry.get("type"), obj(entry, "data")
            require(kind not in ("assistant_message", "tool_call"), "coding session used legacy assistant/tool-call records")
            turn = text(data, "assistant_turn_id")
            key = (text(data, "name"), text(data, "call_id"))
            if kind == "assistant_output_item" and turn:
                if data.get("kind") == "function_call":
                    tool_turns.add(turn)
                    if key in completed:
                        calls[text(entry, "id")] = (key, turn)
                elif data.get("kind") == "text":
                    texts.setdefault(turn, []).append(text(data, "text"))
            elif kind == "assistant_turn_commit" and turn:
                committed.add(turn)
                final_index, final_turn, final_reason = i, turn, text(data, "finish_reason")
            elif kind == "tool_result" and data.get("success") is True and key in completed:
                binding = calls.get(text(data, "assistant_output_entry_id"))
                if binding and binding[0] == key and binding[1] in committed:
                    bound.add(key)
                    last_bound = i
            elif kind == "permission_decision" and data.get("resolution") == "allow":
                tool, permission_id = text(data, "tool_name"), text(data, "permission_request_id")
                if ((tool == "skill" and permission_id in approved_skills)
                    or (tool in EDIT_TOOLS and data.get("operation") == "edit")):
                    allowed.add((tool, permission_id))
    require_tools(bound, True, "persisted coding session", 1)
    audited_tools = {tool for tool, call in bound if any(
        (tool, permission_id) in allowed for permission_id in completed[tool, call]
    )}
    require("skill" in audited_tools and audited_tools.intersection(EDIT_TOOLS),
            "persisted coding session missing allow decisions matching successful skill/edit calls")
    require(final_index > last_bound and final_reason == "completed" and final_turn not in tool_turns
            and marker == "".join(texts.get(final_turn, ())),
            "persisted coding session missing completed assistant marker after bound tool results")


def check(mode, rpc_path, marker, sessions_dir=None):
    with open(rpc_path, "rb") as stream:
        transcript = [
            record for record in records(stream)
            if is_response(record, "prompt") or is_response(record, "validate-after")
            or (record.get("type") in ("tool_start", "tool_result", "permission_requested", "permission_replied")
                and is_prompt_event(record))
        ]
    prompts = [i for i, record in enumerate(transcript) if is_response(record, "prompt")]
    validations = [i for i, record in enumerate(transcript) if is_response(record, "validate-after")]
    require(len(prompts) == 1 and transcript[prompts[0]].get("success") is True, "prompt did not report one successful response")
    require(len(validations) == 1 and validations[0] > prompts[0], "missing post-prompt validate-after response")
    prompt = obj(transcript[prompts[0]], "result")
    validation = obj(transcript[validations[0]], "result")
    session_id = text(prompt, "session_id")
    require(session_id and transcript[validations[0]].get("success") is True
            and validation.get("session_id") == session_id and validation.get("ok") is True,
            "post-prompt session validation did not report ok=true for the prompt session")
    coding = mode == "coding"
    final = text(prompt, "final_text")
    require(final, "final assistant response was empty")
    require(final == marker if coding else marker in final, "final assistant response did not match the requested marker", 2)
    completed, approved_skills = completed_tools(transcript, prompts[0], validations[0], session_id, coding)
    require_tools(completed, coding, "prompt RPC evidence", 2)
    if coding:
        check_session(text(validation, "session_path"), sessions_dir, marker, completed, approved_skills)


def main():
    action, *args = sys.argv[1:]
    try:
        (poll if action == "poll" else check)(*args)
    except (OSError, ValueError):
        print("classification=AVA regression\ncannot read dogfood JSONL evidence")
        return 1
    except EvidenceError as error:
        classification = "AVA regression" if error.status == 1 else "provider-behavior/inconclusive"
        print(f"classification={classification}\n{error}")
        return error.status
    return 0


if __name__ == "__main__":
    sys.exit(main())

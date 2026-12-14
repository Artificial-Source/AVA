#!/usr/bin/env python3
"""Validate checked AVA RPC v1 fixtures and catalog drift."""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import subprocess
import tempfile
from cli_test_support import isolated_environment

from timeout_support import test_timeout


def fail(message: str) -> None:
    raise SystemExit(message)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", required=True, type=pathlib.Path)
    parser.add_argument("--ava", required=True, type=pathlib.Path)
    args = parser.parse_args()
    root = args.source.absolute()
    golden = root / "tests/golden/rpc-v1"
    manifest = json.loads((golden / "manifest.json").read_text(encoding="utf-8"))

    requests = manifest["request_types"]
    events = manifest["event_names"]
    codes = manifest["stable_error_codes"]
    for name, values in (("request_types", requests), ("event_names", events), ("stable_error_codes", codes)):
        if len(values) != len(set(values)):
            fail(f"duplicate {name} in RPC manifest")

    for fixture in manifest["fixtures"]:
        path = golden / fixture
        if not path.is_file():
            fail(f"missing RPC fixture: {fixture}")
        if path.suffix == ".jsonl":
            for line_number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
                try:
                    value = json.loads(line)
                except json.JSONDecodeError as error:
                    fail(f"{fixture}:{line_number}: {error}")
                if not isinstance(value, dict):
                    fail(f"{fixture}:{line_number}: expected object")
        else:
            json.loads(path.read_text(encoding="utf-8"))

    docs = (root / "docs/rpc-protocol.md").read_text(encoding="utf-8")
    catalog = docs.split("<!-- command-catalog:start -->", 1)[1].split("<!-- command-catalog:end -->", 1)[0]
    documented = set(re.findall(r"^\| `([a-z0-9_]+)` \|", catalog, re.MULTILINE)) - {"type"}
    if set(requests) != documented:
        fail(f"RPC command catalog drift: undocumented={sorted(set(requests) - documented)}, extra={sorted(documented - set(requests))}")
    for event in events:
        if f"`{event}`" not in docs:
            fail(f"RPC event missing from normative docs: {event}")
    for code in codes:
        if f"`{code}`" not in docs:
            fail(f"RPC error code missing from normative docs: {code}")

    framing = json.loads((golden / "framing.json").read_text(encoding="utf-8"))
    if framing["encoding"] != "UTF-8" or framing["delimiter_hex"] != "0a":
        fail("RPC framing fixture must freeze UTF-8 and LF")

    with tempfile.TemporaryDirectory(prefix="ava-rpc-contract-") as temporary:
        temp = pathlib.Path(temporary)
        env = isolated_environment(temp)
        env.update(
            {
                "HOME": str(temp / "home"),
                "XDG_CONFIG_HOME": str(temp / "config"),
                "XDG_STATE_HOME": str(temp / "state"),
                "XDG_DATA_HOME": str(temp / "data"),
                "NO_COLOR": "1",
                # Match the libcwd suppression applied to ava_tests.* so ava's
                # debug initialization cannot contaminate the wire output this
                # contract check compares against.
                "LIBCWD_NO_STARTUP_MSGS": "1",
                "AVA_NO_DEBUG_OUTPUT": "1",
            }
        )
        workspace = temp / "workspace"
        workspace.mkdir(parents=True)

        wire_lines = (golden / "wire.jsonl").read_bytes().splitlines(keepends=True)
        wire = subprocess.run(
            [str(args.ava), "--rpc", "--offline"],
            input=wire_lines[0],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            cwd=workspace,
            env=env,
            check=False,
            timeout=test_timeout(5),
        )
        if wire.returncode != 0 or wire.stdout != wire_lines[1]:
            fail(f"real get_protocol wire output drifted: status={wire.returncode} stdout={wire.stdout!r} stderr={wire.stderr!r}")

        batch = bytearray()
        expected_responses: list[tuple[str, str, str | None]] = []
        cases = framing["cases"]
        for index, case in enumerate(cases):
            name = case["name"]
            input_bytes = bytes.fromhex(case["input_hex"])
            unterminated = case.get("accepted", False)
            if unterminated:
                if input_bytes.endswith(b"\n") or index != len(cases) - 1:
                    fail(f"framing case {name} must be the unterminated final record")
                inbound = input_bytes.split(b"\n")
            else:
                if not input_bytes.endswith(b"\n"):
                    fail(f"framing case {name} must end with LF")
                inbound = input_bytes[:-1].split(b"\n")
            if case.get("strip_single_trailing_cr", False):
                if not all(record.endswith(b"\r") for record in inbound):
                    fail(f"framing case {name} does not exercise CRLF")
                inbound = [record[:-1] for record in inbound]
            if "records" in case and [record.decode("utf-8") for record in inbound] != case["records"]:
                fail(f"framing case {name} inbound records drifted")
            batch.extend(input_bytes)
            if "response_id" in case:
                expected_responses.append((name, case["response_id"], None))
            else:
                expected_id = case.get("recoverable_error_id", "")
                expected_code = case.get("error_code", "invalid_request")
                expected_responses.extend([(name, expected_id, expected_code)] * case.get("recoverable_errors", 1))

        run = subprocess.run(
            [str(args.ava), "--rpc", "--offline"],
            input=batch,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            cwd=workspace,
            env=env,
            check=False,
            timeout=test_timeout(5),
        )
        try:
            records = [json.loads(line) for line in run.stdout.decode("utf-8", errors="strict").splitlines()]
        except (UnicodeDecodeError, json.JSONDecodeError) as error:
            fail(f"real framing stream emitted invalid UTF-8/JSON: {error}")
        if run.returncode != 0 or len(records) != len(expected_responses):
            fail(f"real framing stream drifted: status={run.returncode} records={records!r} stderr={run.stderr!r}")
        for (name, expected_id, error_code), response in zip(expected_responses, records, strict=True):
            if not isinstance(response, dict) or response.get("type") != "response" or response.get("id") != expected_id:
                fail(f"framing case {name} expected response id {expected_id!r}, got {response!r}")
            if error_code is None:
                if response.get("success") is not True or response.get("result", {}).get("protocol_version") != manifest["protocol_version"]:
                    fail(f"framing case {name} expected protocol negotiation to succeed: {response!r}")
            elif response.get("success") is not False or response.get("error", {}).get("code") != error_code:
                fail(f"framing case {name} expected recoverable error {error_code!r}: {response!r}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

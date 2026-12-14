#!/usr/bin/env python3
"""Offline process, privacy, and evidence regressions for live dogfood launchers."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, redirect_stderr, redirect_stdout
from cli_test_support import isolated_environment, owned_popen, run_owned
from timeout_support import test_timeout
import importlib.util
import io
import json
import os
from pathlib import Path
import shutil
import signal
import stat
import subprocess
import tempfile
import sys
import time


DUMMY_CREDENTIAL = "AVA_LIVE_DOGFOOD_DUMMY_KEY_NOT_A_SECRET"

LAUNCHERS = (
    ("model", "live-model-dogfood.sh", "AVA_LIVE_DOGFOOD_ROOT", "AVA_LIVE_DOGFOOD_KEEP", "ava-live-dogfood."),
    (
        "coding",
        "live-coding-dogfood.sh",
        "AVA_LIVE_CODING_DOGFOOD_ROOT",
        "AVA_LIVE_CODING_DOGFOOD_KEEP",
        "ava-live-coding-dogfood.",
    ),
)


def write_executable(path, body):
    path.write_text(body, encoding="utf-8")
    path.chmod(0o700)


def make_private_dir(path):
    path.mkdir(parents=True)
    path.chmod(0o700)
    return path


def clean_environment(home, temporary, fake_ava, marker):
    env = isolated_environment(home.parent, temporary)
    env.update({
        "HOME": str(home),
        "PATH": "/usr/bin:/bin",
        "TMPDIR": str(temporary),
        "LANG": "C.UTF-8",
        "LC_ALL": "C.UTF-8",
        "AVA_LIVE_PROVIDER_SMOKE": "1",
        "OPENAI_API_KEY": DUMMY_CREDENTIAL,
        "AVA_EXE": str(fake_ava),
        "FAKE_AVA_EXECUTION_MARKER": str(marker),
        "LIBCWD_NO_STARTUP_MSGS": "1",
        "AVA_NO_DEBUG_OUTPUT": "1",
    })
    return env


def run_launcher(script, env, cwd):
    result = run_owned(["/bin/sh", str(script)],
    cwd=cwd,
    env=env,
    text=True,
    stdout=subprocess.PIPE,
    stderr=subprocess.PIPE,
    timeout=test_timeout(15),
    check=False,)
    combined = result.stdout + result.stderr
    assert DUMMY_CREDENTIAL not in combined
    return result


def private_mode(path):
    return stat.S_IMODE(path.lstat().st_mode)


def assert_private_tree(root):
    assert private_mode(root) == 0o700, (root, oct(private_mode(root)))
    for path in root.rglob("*"):
        mode = private_mode(path)
        assert mode & 0o077 == 0, (path, oct(mode))
    for log_name in ("rpc-output.jsonl", "rpc-error.log", "replied-permissions.txt"):
        log = root / log_name
        assert log.is_file(), log
        assert private_mode(log) == 0o600, (log, oct(private_mode(log)))


def assert_success_and_parent_survival(source, fake_ava, root, launcher):
    name, script_name, root_variable, keep_variable, child_prefix = launcher
    script = source / "scripts" / script_name
    case_root = make_private_dir(root / f"{name}-success")
    home = make_private_dir(case_root / "home")
    temporary = make_private_dir(case_root / "tmp")
    parent = make_private_dir(case_root / "private-parent")
    canary = parent / "caller-canary.txt"
    canary.write_text("caller-owned\n", encoding="utf-8")
    neighbor = case_root / "caller-neighbor.txt"
    neighbor.write_text("neighbor\n", encoding="utf-8")
    marker = case_root / "fake-ava-ran.txt"

    env = clean_environment(home, temporary, fake_ava, marker)
    env[root_variable] = str(parent)
    result = run_launcher(script, env, source)
    assert result.returncode == 0, (result.stdout, result.stderr)
    assert "classification=passed" in result.stdout
    assert canary.read_text(encoding="utf-8") == "caller-owned\n"
    assert neighbor.read_text(encoding="utf-8") == "neighbor\n"
    assert list(parent.iterdir()) == [canary]
    assert marker.is_file()

    marker.unlink()
    env[keep_variable] = "1"
    retained = run_launcher(script, env, source)
    assert retained.returncode == 0, (retained.stdout, retained.stderr)
    evidence_lines = [line for line in retained.stdout.splitlines() if line.startswith("evidence_root=")]
    assert len(evidence_lines) == 1, retained.stdout
    evidence_root = Path(evidence_lines[0].split("=", 1)[1])
    assert evidence_root.parent == parent.resolve()
    assert evidence_root.name.startswith(child_prefix)
    assert evidence_root.is_dir() and not evidence_root.is_symlink()
    assert canary.read_text(encoding="utf-8") == "caller-owned\n"
    assert neighbor.read_text(encoding="utf-8") == "neighbor\n"
    assert_private_tree(evidence_root)
    return evidence_root


def assert_rejections_precede_execution(source, fake_ava, root, launcher):
    name, script_name, root_variable, _, _ = launcher
    script = source / "scripts" / script_name
    case_root = make_private_dir(root / f"{name}-rejections")
    home = make_private_dir(case_root / "home")
    temporary = make_private_dir(case_root / "tmp")
    valid = make_private_dir(case_root / "valid")
    insecure = case_root / "insecure"
    insecure.mkdir()
    insecure.chmod(0o775)
    symlink = case_root / "parent-link"
    symlink.symlink_to(valid, target_is_directory=True)
    marker = case_root / "fake-ava-ran.txt"
    env = clean_environment(home, temporary, fake_ava, marker)

    rejection_cases = (
        ("relative-parent", "absolute"),
        (str(case_root / "missing"), "existing"),
        (str(symlink), "symlink"),
        (str(symlink) + "/", "symlink"),
        (str(home), "HOME"),
        (str(source), "checkout"),
        ("/", "root"),
        (str(insecure), "0700"),
    )
    for candidate, expected in rejection_cases:
        marker.unlink(missing_ok=True)
        attempted = dict(env)
        attempted[root_variable] = candidate
        result = run_launcher(script, attempted, source)
        assert result.returncode != 0, (candidate, result.stdout, result.stderr)
        assert expected in result.stderr, (candidate, expected, result.stderr)
        assert not marker.exists(), candidate

    wrong_owner = None
    if os.geteuid() == 0:
        wrong_owner = make_private_dir(case_root / "wrong-owner")
        wrong_owner.chown(65534, 65534)
    else:
        system_private = Path("/root")
        if (
            system_private.is_dir()
            and not system_private.is_symlink()
            and system_private.stat().st_uid != os.geteuid()
            and private_mode(system_private) == 0o700
        ):
            wrong_owner = system_private
    if wrong_owner is not None:
        attempted = dict(env)
        attempted[root_variable] = str(wrong_owner)
        result = run_launcher(script, attempted, source)
        assert result.returncode != 0
        assert not marker.exists()

    else:
        print("SKIP: wrong-owner parent rejection requires root or a visible private directory owned by another uid", file=sys.stderr)

    assert (valid.exists() and symlink.is_symlink() and insecure.exists())


def matrix_environment(home, temporary, fake_ava, marker, summary, target):
    env = clean_environment(home, temporary, fake_ava, marker)
    env.update(
        {
            "AVA_LIVE_PROVIDER_MATRIX_TARGET": target,
            "AVA_LIVE_PROVIDER_MATRIX_SUMMARY": str(summary),
            "AVA_LIVE_PROVIDER_MATRIX_KEEP": "1",
        }
    )
    return env


def assert_matrix_result(result, summary, target, marker):
    stdout, stderr = result.communicate(timeout=20)
    assert result.returncode == 0, (target, stdout, stderr)
    assert DUMMY_CREDENTIAL not in stdout + stderr
    assert "matrix_classification=passed" in stdout
    assert marker.is_file()
    assert summary.is_file() and private_mode(summary) == 0o600
    summary_text = summary.read_text(encoding="utf-8")
    assert "openai\topenai\tOPENAI_API_KEY" in summary_text
    assert f"\t{target}\tpassed\t0\t" in summary_text
    roots = [Path(line.split("=", 1)[1]) for line in stdout.splitlines() if line.startswith("log_root=")]
    assert len(roots) == 1
    run_root = roots[0]
    assert run_root.is_dir() and private_mode(run_root) == 0o700
    case_parent = run_root / "openai"
    assert case_parent.is_dir() and private_mode(case_parent) == 0o700
    children = list(case_parent.iterdir())
    assert len(children) == 1 and children[0].is_dir()
    assert_private_tree(children[0])
    assert private_mode(run_root / "openai.out") == 0o600
    return run_root


def assert_parallel_matrix_integration(source, fake_ava, root):
    matrix = source / "scripts/live-provider-matrix.sh"
    case_root = make_private_dir(root / "matrix")
    temporary = make_private_dir(case_root / "tmp")
    with ExitStack() as children:
        processes = []
        expectations = []
        for index, target in enumerate(("model-dogfood", "coding-dogfood")):
            invocation = make_private_dir(case_root / str(index))
            home = make_private_dir(invocation / "home")
            marker = invocation / "fake-ava-ran.txt"
            summary = invocation / "summary.tsv"
            env = matrix_environment(home, temporary, fake_ava, marker, summary, target)
            process = children.enter_context(owned_popen(
                ["/bin/sh", str(matrix)],
                cwd=source,
                env=env,
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            ))
            processes.append(process)
            expectations.append((summary, target, marker))

        run_roots = [
            assert_matrix_result(process, summary, target, marker)
            for process, (summary, target, marker) in zip(processes, expectations)
        ]
        assert all(run_root.parent == temporary for run_root in run_roots), run_roots
        assert run_roots[0] != run_roots[1]


def create_fake_ava(path):
    write_executable(
        path,
        r'''#!/usr/bin/python3 -S
import json
import os
import sys

with open(os.environ["FAKE_AVA_EXECUTION_MARKER"], "w", encoding="utf-8") as execution:
    execution.write("executed\n")
target = "src/task.txt"
coding = os.path.isfile(target)
scenario = os.environ.get("FAKE_AVA_TRANSCRIPT", "valid")
marker = "AVA_LIVE_CODING_DONE_4172" if coding else "ava-live-dogfood-marker"
session_id = "fake-session"
sessions_dir = os.path.join(os.environ["XDG_STATE_HOME"], "ava/sessions/fake")
session = os.path.join(sessions_dir, "session.jsonl")
tools = ("skill", "read_file", "apply_patch") if coding else ("read_file",)
permission_ids = {"skill": "permreq_fake_skill", "apply_patch": "permreq_fake_edit"}
prompt_failures = {
    "prompt-auth-failure": "HTTP 401 Unauthorized",
    "prompt-rate-limit": "HTTP 429 rate limit exceeded",
    "prompt-network-failure": "connection timed out",
}


def emit(value):
    separators = None if scenario == "valid" else (",", ":")
    print(json.dumps(value, separators=separators), flush=True)


def response(request_id, result, **fields):
    emit({"type": "response", "id": request_id, "success": True, "result": result, **fields})


def event(kind, *, request_id="prompt", **payload):
    aliases = {key: payload[key] for key in ("call_id", "tool", "status") if key in payload}
    emit({"type": kind, "name": kind, "request_id": request_id, "correlation_id": request_id,
          "session_id": session_id, "payload": payload, **aliases})


def tool_result(tool):
    permission = {"permission_request_ids": [permission_ids[tool]]} if tool in permission_ids else {}
    event("tool_result", tool=tool, call_id=f"call-{tool}", status="success", **permission)


def validation():
    response("validate-after", {"session_id": session_id, "session_path": session, "ok": True})


def persist_coding_turn():
    with open(target, "w", encoding="utf-8") as task:
        task.write("# Live Coding Dogfood\n\nstatus: " + marker + "\n")
    os.makedirs(sessions_dir, exist_ok=True)
    entries = []

    def entry(record_type, entry_id, **data):
        entries.append({"type": record_type, "id": entry_id, "data": data})

    for tool in tools:
        turn = f"turn-{tool}"
        entry("assistant_output_item", f"entry-{tool}", kind="function_call", assistant_turn_id=turn,
              call_id=f"call-{tool}", name=tool)
        entry("assistant_turn_commit", f"commit-{tool}", assistant_turn_id=turn, finish_reason="tool_calls")
        if tool in permission_ids:
            entry("permission_decision", f"approve-{tool}", tool_name=tool, operation="skill" if tool == "skill" else "edit",
                  permission_request_id=permission_ids[tool], resolution="allow")
        bound_tool = "read_file" if scenario == "unbound-session-edit" and tool == "apply_patch" else tool
        entry("tool_result", f"result-{tool}", call_id=f"call-{tool}", name=tool, success=True,
              assistant_output_entry_id=f"entry-{bound_tool}")
    entry("assistant_output_item", "answer", kind="text", assistant_turn_id="answer-turn", text=marker)
    entry("assistant_turn_commit", "answer-commit", assistant_turn_id="answer-turn", finish_reason="completed")
    with open(session, "w", encoding="utf-8") as output:
        for record in entries:
            output.write(json.dumps(record, separators=(",", ":")) + "\n")


def finish_prompt():
    for tool in tools:
        if tool != "skill":
            event("tool_start", tool=tool, call_id=f"call-{tool}")
        tool_result(tool)
    if coding:
        persist_coding_turn()
    if scenario == "early-validation":
        validation()
    final = {"marker-in-messages": "I read the file.", "extra-answer-text": marker + "\n"}.get(scenario, marker)
    if scenario == "extra-answer-text":
        response("other-prompt", {"session_id": session_id, "final_text": marker})
    response("prompt", {"session_id": session_id, "final_text": final})


for raw_line in sys.stdin:
    request = json.loads(raw_line)
    request_id = request["id"]
    if request["type"] == "prompt":
        if scenario in prompt_failures:
            emit({"type": "response", "id": "prompt", "success": False,
                  "error": {"category": "provider", "code": "provider_error", "message": prompt_failures[scenario]}})
        elif coding:
            if scenario == "valid":
                # The real prompt cannot finish until the launcher answers this skill request.
                response("other-prompt", {"session_id": session_id, "final_text": marker})
            event("tool_start", tool="skill", call_id="call-skill")
            event("permission_requested", resolver_request_id="fake-skill", tool_name="skill",
                  permission_request_id=permission_ids["skill"])
        else:
            finish_prompt()
    elif request["type"] == "permission_reply":
        assert (request["request_id"], request["correlation_id"], request["decision"]) == ("fake-skill", "prompt", "allow")
        finish_prompt()
        event("permission_replied", resolver_request_id="fake-skill", decision="allow")
        response(request_id, {})
    elif request_id == "validate-after":
        if scenario != "early-validation":
            validation()
    elif request_id == "messages-after":
        messages = [{"type": "tool_result", "data": {"result": marker}}] if scenario == "marker-in-messages" else []
        response(request_id, {"messages": messages})
    else:
        response(request_id, {"ok": True})
''',
    )


EVIDENCE_CLASSIFICATIONS = {
    1: "AVA regression",
    2: "provider-behavior/inconclusive",
}
MARKER_DIAGNOSTIC = "final assistant response did not match the requested marker"
VALIDATION_DIAGNOSTIC = "post-prompt session validation did not report ok=true for the prompt session"
SKILL_DIAGNOSTIC = "prompt RPC evidence missing successful skill result with matching approval"
SESSION_MARKER_DIAGNOSTIC = "persisted coding session missing completed assistant marker after bound tool results"


def assert_invalid_evidence_is_rejected(source, fake_ava, root, launcher):
    name, script_name, root_variable, _, _ = launcher
    # Both wrappers must propagate checker statuses and handle a failed
    # prompt RPC. Their shared classifier only needs each input class once.
    cases = {
        "model": (
            ("marker-in-messages", 2, EVIDENCE_CLASSIFICATIONS[2], MARKER_DIAGNOSTIC),
            ("early-validation", 1, EVIDENCE_CLASSIFICATIONS[1], "missing post-prompt validate-after response"),
            ("prompt-auth-failure", 1, "credential/auth-blocked", "prompt RPC failed"),
        ),
        "coding": (
            ("extra-answer-text", 2, EVIDENCE_CLASSIFICATIONS[2], MARKER_DIAGNOSTIC),
            ("unbound-session-edit", 1, EVIDENCE_CLASSIFICATIONS[1], "persisted coding session missing successful apply_patch/edit_file result"),
            ("prompt-rate-limit", 1, "provider/rate-limited", "prompt RPC failed"),
            ("prompt-network-failure", 1, "network-blocked", "prompt RPC failed"),
        ),
    }
    case = make_private_dir(root / f"{name}-evidence")
    home = make_private_dir(case / "home")
    temporary = make_private_dir(case / "tmp")
    parent = make_private_dir(case / "private-parent")
    executed = case / "executed"
    env = clean_environment(home, temporary, fake_ava, executed)
    env[root_variable] = str(parent)
    for scenario, status, classification, diagnostic in cases[name]:
        executed.unlink(missing_ok=True)
        result = run_launcher(source / "scripts" / script_name, dict(env, FAKE_AVA_TRANSCRIPT=scenario), source)
        output = (scenario, result.stdout, result.stderr)
        assert result.returncode == status, output
        labels = [line for line in result.stdout.splitlines() if line.startswith("classification=")]
        assert labels == [f"classification={classification}"], output
        assert diagnostic in result.stdout, output
        assert executed.is_file() and not list(parent.iterdir()), scenario


def mutate_rpc(scenario, transcript, validation):
    if scenario == "other-response":
        index, prompt = next((i, record) for i, record in enumerate(transcript) if record.get("id") == "prompt")
        transcript.insert(index, dict(prompt, id="other-prompt", result=dict(prompt["result"])))
        prompt["result"]["final_text"] = "No marker here."
    elif scenario in ("unrelated-tool", "failed-skill", "failed-read_file", "failed-apply_patch"):
        tool = "read_file" if scenario == "unrelated-tool" else scenario.removeprefix("failed-")
        index, result = next(
            (i, record) for i, record in enumerate(transcript)
            if record["type"] == "tool_result" and record["tool"] == tool
        )
        if scenario == "unrelated-tool":
            transcript.insert(index + 1, dict(result, request_id="other-prompt", correlation_id="other-prompt",
                                               payload=dict(result["payload"])))
        result["status"] = result["payload"]["status"] = "error"
    elif scenario == "unrelated-validation":
        validation["result"]["session_id"] = "unrelated-session"
    elif scenario == "failed-validation":
        # A sibling ok must not hide a bad result.ok.
        validation["result"]["ok"] = False
        validation["ok"] = True
    elif scenario == "unrelated-approval":
        reply = next(record for record in transcript if record["type"] == "permission_replied")
        reply["payload"]["resolver_request_id"] = "fake-other"


def mutate_session(scenario, session):
    if scenario == "unrelated-edit-approval":
        approval = next(entry for entry in session if entry["id"] == "approve-apply_patch")
        approval["data"]["permission_request_id"] = "permreq_earlier_edit"
    elif scenario in ("marker-on-tool-turn", "marker-before-edit-result"):
        answer = next(entry for entry in session if entry["id"] == "answer")
        commit = next(entry for entry in session if entry["id"] == "answer-commit")
        session.remove(answer)
        session.remove(commit)
        if scenario == "marker-on-tool-turn":
            answer["id"] = "tool-answer"
            answer["data"]["assistant_turn_id"] = "turn-apply_patch"
            index = next(i for i, entry in enumerate(session) if entry["id"] == "commit-apply_patch")
            session.insert(index, answer)
        else:
            index = next(i for i, entry in enumerate(session) if entry["id"] == "result-apply_patch")
            session[index:index] = (answer, commit)


def write_jsonl(path, records):
    with path.open("w", encoding="utf-8") as output:
        for record in records:
            output.write(json.dumps(record, separators=(",", ":")) + "\n")


def assert_checker_rejects_transcript_mutations(source, root, evidence_roots):
    from unittest.mock import patch

    # Reuse both launchers' real retained transcripts as positive controls.
    # Mutate private copies and call the same checker the wrappers execute.
    cases = {
        "model": (
            ("other-response", 2, MARKER_DIAGNOSTIC),
            ("unrelated-tool", 2, "prompt RPC evidence missing successful read_file result"),
            ("unrelated-validation", 1, VALIDATION_DIAGNOSTIC),
        ),
        "coding": (
            ("failed-skill", 2, SKILL_DIAGNOSTIC),
            ("failed-read_file", 2, "prompt RPC evidence missing successful read_file result"),
            ("failed-apply_patch", 2, "prompt RPC evidence missing successful apply_patch/edit_file result"),
            ("unrelated-approval", 2, SKILL_DIAGNOSTIC),
            ("failed-validation", 1, VALIDATION_DIAGNOSTIC),
            ("unrelated-edit-approval", 1, "persisted coding session missing allow decisions matching successful skill/edit calls"),
            ("marker-on-tool-turn", 1, SESSION_MARKER_DIAGNOSTIC),
            ("marker-before-edit-result", 1, SESSION_MARKER_DIAGNOSTIC),
        ),
    }
    spec = importlib.util.spec_from_file_location("ava_live_dogfood_evidence", source / "scripts/live-dogfood-evidence.py")
    checker = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(checker)
    for mode, mutations in cases.items():
        coding = mode == "coding"
        marker = "AVA_LIVE_CODING_DONE_4172" if coding else "ava-live-dogfood-marker"
        evidence_root = evidence_roots[mode]
        rpc_lines = (evidence_root / "rpc-output.jsonl").read_text(encoding="utf-8").splitlines()
        if coding:
            session_lines = (evidence_root / "state/ava/sessions/fake/session.jsonl").read_text(encoding="utf-8").splitlines()

        for scenario, status, diagnostic in mutations:
            case = make_private_dir(root / f"checker-{mode}-{scenario}")
            transcript = [json.loads(line) for line in rpc_lines]
            validation = next(record for record in transcript if record.get("id") == "validate-after")
            mutate_rpc(scenario, transcript, validation)
            sessions_dir = None
            if coding:
                sessions_dir = make_private_dir(case / "sessions")
                session_path = sessions_dir / "session.jsonl"
                session = [json.loads(line) for line in session_lines]
                mutate_session(scenario, session)
                write_jsonl(session_path, session)
                validation["result"]["session_path"] = str(session_path)
            rpc_output = case / "rpc-output.jsonl"
            write_jsonl(rpc_output, transcript)

            arguments = [spec.origin, "check", mode, str(rpc_output), marker]
            if sessions_dir is not None:
                arguments.append(str(sessions_dir))
            stdout, stderr = io.StringIO(), io.StringIO()
            with patch.object(sys, "argv", arguments), redirect_stdout(stdout), redirect_stderr(stderr):
                result = checker.main()
            output = (scenario, stdout.getvalue(), stderr.getvalue())
            assert result == status, output
            assert output[1] == f"classification={EVIDENCE_CLASSIFICATIONS[status]}\n{diagnostic}\n", output
            assert not output[2], output


def assert_setup_failure_stops_execution(source, fake_ava, root, launcher):
    name, script_name, root_variable, _, _ = launcher
    case = make_private_dir(root / f"{name}-setup-failure")
    home = make_private_dir(case / "home")
    temporary = make_private_dir(case / "tmp")
    parent = make_private_dir(case / "private-parent")
    marker = case / "executed"
    tools = make_private_dir(case / "tools")
    write_executable(tools / "mkfifo", "#!/bin/sh\nexit 1\n")
    env = clean_environment(home, temporary, fake_ava, marker)
    env[root_variable] = str(parent)
    env["PATH"] = f"{tools}:/usr/bin:/bin"
    result = run_launcher(source / "scripts" / script_name, env, source)
    assert result.returncode != 0, result.stdout
    assert "cannot create RPC FIFO" in result.stderr
    assert not marker.exists()
    assert not list(parent.iterdir())


def assert_signal_reaps_process_group(source, root, launcher):
    name, script_name, root_variable, _, _ = launcher
    case = make_private_dir(root / f"{name}-signal")
    home = make_private_dir(case / "home")
    temporary = make_private_dir(case / "tmp")
    parent = make_private_dir(case / "private-parent")
    marker = case / "processes"
    fake_ava = case / "stubborn-ava"
    write_executable(fake_ava, r'''#!/usr/bin/python3 -S
import os, signal, time
signal.signal(signal.SIGTERM, signal.SIG_IGN)
child = os.fork()
if child:
    with open(os.environ["FAKE_AVA_EXECUTION_MARKER"], "w", encoding="utf-8") as marker:
        marker.write(f"{os.getpid()} {child}")
while True:
    time.sleep(1)
''')
    env = clean_environment(home, temporary, fake_ava, marker)
    env[root_variable] = str(parent)
    # A regular file cannot fill a pipe while we wait for the launcher alone.
    # Leaving the ownership context still rescues descendants on failure.
    with tempfile.TemporaryFile(mode="w+t", encoding="utf-8") as output, owned_popen(
        ["/bin/sh", str(source / "scripts" / script_name)],
        cwd=source, env=env, stdout=output, stderr=subprocess.STDOUT,
    ) as process:
        processes = []
        deadline = time.monotonic() + test_timeout(5)
        while time.monotonic() < deadline:
            if marker.exists():
                processes = [int(value) for value in marker.read_text().split()]
                if len(processes) == 2:
                    break
            assert process.poll() is None, "launcher exited before fake child started"
            time.sleep(0.01)
        assert len(processes) == 2, "fake child never started"
        requested_signal = signal.SIGTERM if name == "model" else signal.SIGINT
        process.send_signal(requested_signal)
        status = process.wait(timeout=test_timeout(8))
        if status != 128 + requested_signal:
            output.seek(0)
            raise AssertionError((status, output.read()))
        deadline = time.monotonic() + test_timeout(2)
        remaining = set(processes)
        while remaining and time.monotonic() < deadline:
            for pid in tuple(remaining):
                try:
                    state = Path(f"/proc/{pid}/stat").read_text().rsplit(") ", 1)[1]
                except FileNotFoundError:
                    remaining.remove(pid)
                    continue
                # A killed orphan can remain a zombie until its adopter reaps it.
                if state.startswith("Z "):
                    remaining.remove(pid)
            if remaining:
                time.sleep(0.01)
        assert not remaining, f"launcher left live descendants: {remaining}"
        assert not list(parent.iterdir()), "launcher did not remove its evidence"


def assert_launcher_checks(source, root):
    fake_ava = root / "fake-ava.py"
    create_fake_ava(fake_ava)

    def check_launcher(launcher):
        evidence_root = assert_success_and_parent_survival(source, fake_ava, root, launcher)
        assert_rejections_precede_execution(source, fake_ava, root, launcher)
        assert_setup_failure_stops_execution(source, fake_ava, root, launcher)
        assert_invalid_evidence_is_rejected(source, fake_ava, root, launcher)
        return evidence_root

    # Each launcher owns separate case directories. Keep the same two-launch
    # bound as the matrix and join both before starting it.
    with ThreadPoolExecutor(max_workers=2) as pool:
        checks = {launcher[0]: pool.submit(check_launcher, launcher) for launcher in LAUNCHERS}
        evidence_roots = {name: check.result() for name, check in checks.items()}
    assert_checker_rejects_transcript_mutations(source, root, evidence_roots)
    assert_parallel_matrix_integration(source, fake_ava, root)
    shutil.rmtree(root / "matrix", ignore_errors=False)


# Each stubborn process group exercises the launcher's full shutdown grace
# period. Let CTest schedule those waits independently of the other checks.
SIGNAL_SCENARIOS = {f"{launcher[0]}_signal": launcher for launcher in LAUNCHERS}
SCENARIOS = ("checks", *SIGNAL_SCENARIOS)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", required=True)
    parser.add_argument("--scenario", choices=SCENARIOS, help="run one scenario (default: all)")
    args = parser.parse_args()
    source = Path(args.source).resolve()

    for _, script_name, _, _, _ in LAUNCHERS:
        script = source / "scripts" / script_name
        assert script.is_file()

    for name in (args.scenario,) if args.scenario else SCENARIOS:
        with tempfile.TemporaryDirectory(prefix=f"ava-live-dogfood-launcher-test-{name}-") as temporary:
            root = Path(temporary).resolve()
            root.chmod(0o700)
            if name == "checks":
                assert_launcher_checks(source, root)
            else:
                assert_signal_reaps_process_group(source, root, SIGNAL_SCENARIOS[name])
        print(f"live dogfood launcher {name} passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

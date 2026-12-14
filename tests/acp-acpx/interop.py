#!/usr/bin/env python3
"""Bounded, credential-free opt-in smoke for the pinned acpx CLI and AVA."""

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import shlex
import signal
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from fake_provider import launch_fake_provider  # noqa: E402

EXPECTED_NODE_VERSION = "v24.13.1"
EXPECTED_ACPX_VERSION = "0.12.0"
FAKE_KEY = "AVA_ACPX_FAKE_KEY_NOT_A_SECRET"
MAX_STDOUT = 1024 * 1024
MAX_STDERR = 16 * 1024
ACTIVE_PROCESSES = []
ACTIVE_ROOTS = set()


class BoundedReader:
    def __init__(self, stream, limit):
        self.stream = stream
        self.limit = limit
        self.buffer = bytearray()
        self.truncated = False
        self.thread = threading.Thread(target=self._read, daemon=True)
        self.thread.start()

    def _read(self):
        while True:
            chunk = self.stream.read(8192)
            if not chunk:
                return
            remaining = self.limit - len(self.buffer)
            if remaining > 0:
                self.buffer.extend(chunk[:remaining])
            if len(chunk) > remaining:
                self.truncated = True

    def finish(self):
        self.thread.join(timeout=2)
        if self.thread.is_alive():
            raise RuntimeError("bounded process-output reader did not finish")
        suffix = b"\n<output truncated>" if self.truncated else b""
        return bytes(self.buffer) + suffix


class ManagedProcess:
    def __init__(self, argv, *, env, cwd, stdout_limit=MAX_STDERR, stderr_limit=MAX_STDERR):
        self.process = subprocess.Popen(
            argv,
            cwd=cwd,
            env=env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            start_new_session=True,
        )
        self.pgid = self.process.pid
        self.stdout_reader = BoundedReader(self.process.stdout, stdout_limit)
        self.stderr_reader = BoundedReader(self.process.stderr, stderr_limit)
        self.stdout = b""
        self.stderr = b""
        ACTIVE_PROCESSES.append(self)

    def wait(self, timeout):
        code = self.process.wait(timeout=timeout)
        self.stdout = self.stdout_reader.finish()
        self.stderr = self.stderr_reader.finish()
        return code

    def group_alive(self):
        try:
            os.killpg(self.pgid, 0)
            return True
        except ProcessLookupError:
            return False

    def wait_group(self, timeout):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline and self.group_alive():
            self.process.poll()  # Reap an exited group leader while checking descendants.
            time.sleep(0.02)
        return not self.group_alive()

    def terminate(self):
        if self.group_alive():
            try:
                os.killpg(self.pgid, signal.SIGTERM)
            except ProcessLookupError:
                pass
            if not self.wait_group(0.75):
                try:
                    os.killpg(self.pgid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                if not self.wait_group(1.5):
                    raise RuntimeError(f"owned process group {self.pgid} survived SIGKILL")
        if self.process.poll() is None:
            self.process.wait(timeout=1.5)
        if not self.stdout:
            self.stdout = self.stdout_reader.finish()
        if not self.stderr:
            self.stderr = self.stderr_reader.finish()

    def assert_group_gone(self):
        if not self.wait_group(1):
            raise AssertionError(f"owned process group {self.pgid} survived cleanup")


def discard_process(managed):
    if managed in ACTIVE_PROCESSES:
        ACTIVE_PROCESSES.remove(managed)


def handle_signal(signum, _frame):
    for managed in list(ACTIVE_PROCESSES):
        try:
            managed.terminate()
        except Exception:
            try:
                os.killpg(managed.pgid, signal.SIGKILL)
            except (ProcessLookupError, PermissionError):
                pass
    for root in list(ACTIVE_ROOTS):
        shutil.rmtree(root, ignore_errors=True)
    os._exit(128 + signum)


def parse_args():
    parser = argparse.ArgumentParser()
    parser.add_argument("--ava", required=True)
    parser.add_argument("--fake-provider", required=True)
    parser.add_argument("--node", required=True)
    parser.add_argument("--acpx", required=True)
    parser.add_argument("--root")
    return parser.parse_args()


def run_preflight(argv, env, cwd):
    managed = ManagedProcess(argv, cwd=cwd, env=env)
    try:
        code = managed.wait(5)
        assert code == 0, (argv, code, managed.stderr.decode(errors="replace"))
        assert managed.stderr == b"", (argv, managed.stderr.decode(errors="replace"))
        return managed.stdout.decode("utf-8", errors="strict").strip()
    finally:
        managed.terminate()
        managed.assert_group_gone()
        discard_process(managed)


def clean_environment(root, node, provider_port=None):
    guard_bin = root / "guard-bin"
    node_bin = Path(node).absolute().parent
    env = {
        "HOME": str(root / "home"),
        "XDG_CONFIG_HOME": str(root / "xdg-config"),
        "XDG_DATA_HOME": str(root / "xdg-data"),
        "XDG_STATE_HOME": str(root / "xdg-state"),
        "XDG_CACHE_HOME": str(root / "xdg-cache"),
        "TMPDIR": str(root / "tmp"),
        "PATH": f"{node_bin}:{guard_bin}:/usr/bin:/bin",
        "LANG": "C.UTF-8",
        "LC_ALL": "C.UTF-8",
        "NO_COLOR": "1",
        "AVA_ACP_STDERR": str(root / "ava.stderr"),
        "AVA_ACP_WRAPPER_PROOF": str(root / "ava-wrapper.proof"),
    }
    if provider_port is not None:
        env.update({
            "MOONSHOT_BASE_URL": f"http://127.0.0.1:{provider_port}",
            "MOONSHOT_API_KEY": FAKE_KEY,
        })
    return env


def prepare_roots(base):
    names = [
        "home/.acpx", "xdg-config", "xdg-data", "xdg-state", "xdg-cache",
        "tmp", "workspace", "workspace/src", "provider", "guard-bin",
    ]
    for name in names:
        (base / name).mkdir(parents=True, exist_ok=True)


def configure_model(root):
    config = root / "xdg-config/ava"
    config.mkdir(parents=True, exist_ok=True)
    model = {
        "default_provider": "moonshot",
        "default_model": "acpx-interop",
        "models": [{
            "provider": "moonshot",
            "id": "acpx-interop",
            "name": "acpx Interop",
            "family": "fake",
            "context_window_tokens": 8192,
            "max_output_tokens": 1024,
            "supports_tools": True,
            "supports_streaming": False,
            "input_modalities": ["text"],
            "output_modalities": ["text"],
        }],
    }
    (config / "models.json").write_text(json.dumps(model) + "\n", encoding="utf-8")


def make_download_guards(root):
    marker = root / "adapter-download-attempted"
    script = f"#!/bin/sh\nprintf '%s\\n' \"$0 $*\" >> {shlex.quote(str(marker))}\nexit 97\n"
    for command in ("npm", "npx", "git", "ssh"):
        path = root / "guard-bin" / command
        path.write_text(script, encoding="utf-8")
        path.chmod(0o700)
    return marker


def make_ava_wrapper(root, ava):
    wrapper = root / "ava-acp-wrapper"
    script = """#!/bin/sh
set -eu
if [ "$#" -ne 0 ]; then
  echo "unexpected AVA wrapper arguments" >&2
  exit 64
fi
printf 'exec ava --acp\\n' > "$AVA_ACP_WRAPPER_PROOF"
exec %s --acp 2>"$AVA_ACP_STDERR"
""" % shlex.quote(str(Path(ava).absolute()))
    wrapper.write_text(script, encoding="utf-8")
    wrapper.chmod(0o700)
    return wrapper


def assert_raw_records(records, expected_path, expected_content):
    assert records, "acpx emitted no JSON records"
    assert all(isinstance(record, dict) and record.get("jsonrpc") == "2.0" for record in records)
    methods = [record.get("method") for record in records]
    for method in ("initialize", "session/new", "session/prompt", "session/update"):
        assert method in methods, (method, methods)
    initialize = records[methods.index("initialize")]
    assert initialize["params"]["protocolVersion"] == 1
    assert initialize["params"]["clientCapabilities"]["fs"]["writeTextFile"] is True
    assert any(record.get("id") == initialize.get("id") and record.get("result", {}).get("protocolVersion") == 1 for record in records)

    prompt_index = methods.index("session/prompt")
    prompt = records[prompt_index]
    prompt_end = next((
        index for index, record in enumerate(records)
        if index > prompt_index and record.get("id") == prompt["id"]
        and record.get("result", {}).get("stopReason") == "end_turn"
    ), None)
    assert prompt_end is not None, "acpx did not expose the raw end-turn prompt response"

    # The workspace effect alone cannot distinguish client routing from a local write.
    assert methods.count("fs/write_text_file") == 1, "AVA did not issue exactly one client write"
    write_index = methods.index("fs/write_text_file")
    assert prompt_index < write_index < prompt_end, "client write was outside the prompt turn"
    write = records[write_index]
    assert write["params"]["sessionId"] == prompt["params"]["sessionId"]
    assert write["params"]["path"] == expected_path
    assert write["params"]["content"] == expected_content
    write_id = write.get("id")
    assert write_id is not None, "client write did not have an RPC request ID"
    replies = [
        records[index] for index in range(write_index + 1, prompt_end)
        if methods[index] is None and records[index].get("id") == write_id
    ]
    assert (
        len(replies) == 1 and "error" not in replies[0] and isinstance(replies[0].get("result"), dict)
    ), "acpx did not successfully reply to the matching client write before the prompt ended"
    assert any(
        record.get("method") == "session/update"
        and record.get("params", {}).get("update", {}).get("sessionUpdate") in {"tool_call", "tool_call_update", "agent_message_chunk"}
        for record in records
    ), "acpx did not expose a raw session/update"


def main():
    args = parse_args()
    os.environ.clear()
    if os.name != "posix":
        raise AssertionError("owned process-group acpx harness currently requires POSIX")
    parent = Path(args.root).absolute() if args.root else Path(tempfile.gettempdir())
    parent.mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(prefix="ava-acpx-", dir=parent))
    ACTIVE_ROOTS.add(root)
    provider = None
    acpx = None
    try:
        prepare_roots(root)
        configure_model(root)
        download_marker = make_download_guards(root)
        wrapper = make_ava_wrapper(root, args.ava)
        base_env = clean_environment(root, args.node)

        node_version = run_preflight([str(Path(args.node).absolute()), "--version"], base_env, root)
        assert node_version == EXPECTED_NODE_VERSION, (node_version, EXPECTED_NODE_VERSION)
        acpx_version = run_preflight([str(Path(args.acpx).absolute()), "--version"], base_env, root)
        assert acpx_version == EXPECTED_ACPX_VERSION, (acpx_version, EXPECTED_ACPX_VERSION)

        effect = root / "workspace" / "acpx-effect.txt"
        provider = launch_fake_provider(
            Path(args.fake_provider).absolute(),
            root / "provider",
            prefix="provider",
            delay_ms=0,
            scenario="write-tool",
            target=effect,
            environment=base_env,
        )
        env = clean_environment(root, args.node, provider.port)
        command = [
            str(Path(args.acpx).absolute()),
            "--agent", str(wrapper),
            "--cwd", str(root / "workspace"),
            "--format", "json",
            "--json-strict",
            "--approve-all",
            "--non-interactive-permissions", "fail",
            "--auth-policy", "fail",
            "--timeout", "15",
            "exec",
            "create the requested deterministic workspace effect",
        ]
        acpx = ManagedProcess(command, env=env, cwd=root / "workspace", stdout_limit=MAX_STDOUT)
        assert acpx.wait(25) == 0, acpx.stderr.decode(errors="replace")
        assert not acpx.stdout_reader.truncated, "acpx JSON output exceeded its bound"
        assert acpx.stderr == b"", acpx.stderr.decode(errors="replace")
        expected_text = "rpc new\n"
        expected_path = str(effect.resolve())
        records = [json.loads(line) for line in acpx.stdout.decode("utf-8").splitlines() if line.strip()]
        assert_raw_records(records, expected_path, expected_text)

        expected_content = expected_text.encode("utf-8")
        assert effect.read_bytes() == expected_content
        provider.finish(timeout=7)
        requests = re.split(rb"^--- request \d+ ---\n", provider.request_log.read_bytes(), flags=re.MULTILINE)[1:]
        write_arguments = {"path": str(effect), "content": expected_text}
        write_results = []
        for request in requests:
            # History replay can project new IDs. Match the result against the
            # preceding assistant call in this request, not the original ID.
            write_call_ids = set()
            for message in json.loads(request.partition(b"\r\n\r\n")[2])["messages"]:
                if message["role"] == "assistant":
                    for call in message.get("tool_calls", []):
                        function = call["function"]
                        if function["name"] == "write_file" and json.loads(function["arguments"]) == write_arguments:
                            call_id = call["id"]
                            assert isinstance(call_id, str) and call_id, "provider write call had no ID"
                            write_call_ids.add(call_id)
                elif message["role"] == "tool" and message.get("tool_call_id") in write_call_ids:
                    write_results.append(json.loads(message["content"]))
        assert len(write_results) == 1, "provider did not receive one tool result for the replayed write_file call"
        write_result = write_results[0]
        assert write_result["tool"] == "write_file" and write_result["ok"] is True
        assert write_result["path"] == expected_path
        assert write_result["bytes_written"] == len(expected_content)
        assert provider.stdout_path.read_bytes() == b"" and provider.stderr_path.read_bytes() == b""
        assert (root / "ava.stderr").read_bytes() == b"", "successful AVA stderr was not clean"
        assert (root / "ava-wrapper.proof").read_text(encoding="utf-8") == "exec ava --acp\n"
        assert not download_marker.exists(), "acpx attempted an adapter/package download"
        assert not any((root / "home/.acpx").rglob("node_modules")), "acpx installed an adapter into isolated state"

        acpx.assert_group_gone()
        print("opt-in acpx 0.12.0 raw-agent interoperability smoke passed")
        return 0
    except subprocess.TimeoutExpired as error:
        print(f"acpx interoperability timeout: {error}", file=sys.stderr)
        return 1
    except Exception as error:
        message = str(error).replace(str(root), "<interop-root>").replace(FAKE_KEY, "<fake-key>")[:MAX_STDERR]
        print(f"acpx interoperability check failed: {message}", file=sys.stderr)
        return 1
    finally:
        if acpx is not None:
            acpx.terminate()
            acpx.assert_group_gone()
            discard_process(acpx)
        if provider is not None:
            provider.stop()
        shutil.rmtree(root, ignore_errors=True)
        ACTIVE_ROOTS.discard(root)


if __name__ == "__main__":
    signal.signal(signal.SIGINT, handle_signal)
    signal.signal(signal.SIGTERM, handle_signal)
    raise SystemExit(main())

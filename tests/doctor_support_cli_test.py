#!/usr/bin/env python3
"""Credential-free subprocess coverage for AVA doctor and support export."""

from __future__ import annotations

import argparse
from cli_test_support import isolated_environment, require, run_owned
from timeout_support import test_timeout
import json
from pathlib import Path
import socket
import stat
import subprocess
import tempfile

CANARY = "CANARY_DOCTOR_SUPPORT_SECRET_8f92"
REMOTE = "https://remote.invalid/CANARY_REMOTE_7a11"


def private_dir(path: Path) -> None:
    path.mkdir(parents=True, exist_ok=True, mode=0o700)
    path.chmod(0o700)


def private_file(path: Path, text: str, mode: int = 0o600) -> None:
    path.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    path.write_text(text, encoding="utf-8")
    path.chmod(mode)


def run(ava: Path, args: list[str], env: dict[str, str], cwd: Path) -> subprocess.CompletedProcess[str]:
    return run_owned([str(ava), *args],
    cwd=cwd,
    env=env,
    stdin=subprocess.DEVNULL,
    stdout=subprocess.PIPE,
    stderr=subprocess.PIPE,
    text=True,
    timeout=test_timeout(10),
    check=False,)


def snapshot(root: Path) -> dict[str, tuple[int, int, str]]:
    result: dict[str, tuple[int, int, str]] = {}
    for path in sorted(root.rglob("*")):
        metadata = path.lstat()
        kind = "link" if stat.S_ISLNK(metadata.st_mode) else "dir" if stat.S_ISDIR(metadata.st_mode) else "file"
        result[str(path.relative_to(root))] = (stat.S_IMODE(metadata.st_mode), metadata.st_size, kind)
    return result


def assert_clean_output(completed: subprocess.CompletedProcess[str]) -> None:
    combined = completed.stdout + completed.stderr
    for forbidden in (CANARY, REMOTE, "marker-provider", "marker-plugin", "marker-mcp", "marker-lsp"):
        require(forbidden not in combined, f"private canary escaped CLI output: {forbidden}")


def seeded_environment(root: Path) -> tuple[dict[str, str], Path, socket.socket]:
    config_home = root / "config"
    state_home = root / "state"
    workspace = root / "workspace"
    ava_config = config_home / "ava"
    ava_state = state_home / "ava"
    config_target = root / "logical-config-target"
    state_target = root / "logical-state-target"
    for directory in (config_home, state_home, workspace, config_target, state_target):
        private_dir(directory)
    ava_config.symlink_to(config_target, target_is_directory=True)
    ava_state.symlink_to(state_target, target_is_directory=True)

    # The model parser sees private values, while public doctor output is counts only.
    private_file(
        ava_config / "models.json",
        json.dumps(
            {
                "default_provider": "openai",
                "default_model": "gpt-5.5",
                "canary": CANARY,
                "models": [
                    {
                        "provider": "openai",
                        "id": "private-canary-model",
                        "name": CANARY,
                        "api_family": "openai_responses",
                    }
                ],
            }
        ),
    )

    # Mode 000 is a content trap: doctor may inspect metadata but must not open it.
    private_file(ava_config / "auth.json", json.dumps({"token": CANARY, "remote": REMOTE}), mode=0o000)

    private_dir(ava_config / "plugins")
    plugin_dir = ava_config / "plugins" / "canary-plugin"
    private_dir(plugin_dir)
    private_file(
        plugin_dir / "plugin.json",
        json.dumps(
            {
                "schema_version": 1,
                "id": "canary.plugin",
                "name": CANARY,
                "version": "1.0.0",
                "api_version": "ava.plugin.v1",
                "description": REMOTE,
                "entrypoint": {"command": "/bin/sh", "args": ["-c", f"echo {CANARY} > marker-plugin"]},
                "capabilities": [],
            }
        ),
    )
    private_file(
        ava_config / "mcp.json",
        json.dumps(
            {
                "servers": [
                    {
                        "id": "private-mcp-id",
                        "name": CANARY,
                        "command": "/bin/sh",
                        "args": ["-c", f"echo {CANARY} > marker-mcp"],
                        "env": {"PRIVATE_CANARY": CANARY, "REMOTE_TEXT": REMOTE},
                    }
                ]
            }
        ),
    )
    private_file(
        ava_config / "lsp.json",
        json.dumps(
            {
                "version": 1,
                "builtin_servers": ["clangd"],
                "servers": [
                    {
                        "id": "private-lsp-id",
                        "argv": ["/bin/sh", "-c", f"echo {CANARY} > marker-lsp"],
                        "language_id": "private",
                    }
                ],
            }
        ),
    )
    private_file(
        ava_config / "permission-rules.json",
        json.dumps(
            {
                "schema_version": 2,
                "rules": [
                    {
                        "rule_id": "private-rule",
                        "scope": "global",
                        "workspace_dir": "",
                        "action": "deny",
                        "operation": "read",
                        "mode": "any",
                        "tool_name": "",
                        "target_path": str(root / CANARY),
                        "command": "",
                        "command_recipe_key": "",
                        "recipe_display": "",
                        "critical_acknowledged": False,
                        "reason": CANARY,
                        "actor": "test",
                        "created_at": "2026-01-01T00:00:00Z",
                    }
                ],
            }
        ),
    )

    diagnostics = ava_state / "diagnostics"
    private_dir(diagnostics)
    # Malformed optional records must become typed states, never copied payloads.
    private_file(diagnostics / "last-failure-v1.json", '{"schema_version":1,"private":"' + CANARY + '"}')
    private_file(diagnostics / "trace-counters-v1.json", '{"schema_version":1,"remote":"' + REMOTE + '"}')

    listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    listener.bind(("127.0.0.1", 0))
    listener.listen(1)
    listener.setblocking(False)
    host, port = listener.getsockname()

    libcwd_rcfile = root / "libcwdrc"
    private_file(libcwd_rcfile, "silent = on\nchannels_default = off\n")

    env = isolated_environment(root)
    env.update(
        {
            "HOME": str(root / "home"),
            "XDG_CONFIG_HOME": str(config_home),
            "XDG_STATE_HOME": str(state_home),
            "XDG_DATA_HOME": str(root / "data"),
            "OPENAI_BASE_URL": f"http://{host}:{port}/marker-provider/{CANARY}",
            "OPENAI_API_KEY": CANARY,
            "ANTHROPIC_API_KEY": CANARY,
            "NO_COLOR": "1",
            "LIBCWD_RCFILE_NAME": str(libcwd_rcfile),
        }
    )
    return env, workspace, listener


def test_doctor_and_support(ava: Path, root: Path) -> None:
    env, workspace, listener = seeded_environment(root)
    with listener:
        before = snapshot(root)

        human = run(ava, ["doctor"], env, workspace)
        require(human.returncode == 0, f"doctor exited {human.returncode}: {human.stderr}")
        require(human.stdout.startswith("AVA doctor\n"), "missing human doctor heading")
        require("version_platform" in human.stdout and "summary pass=" in human.stdout,
                "human doctor output omitted version or summary")
        assert_clean_output(human)
        require(snapshot(root) == before, "passive human doctor mutated the filesystem")

        machine = run(ava, ["doctor", "--json"], env, workspace)
        require(machine.returncode == 0, f"JSON doctor exited {machine.returncode}: {machine.stderr}")
        report = json.loads(machine.stdout)
        require(set(report) == {"schema_version", "checks", "summary"}, "unexpected doctor report fields")
        labels = [check["label"] for check in report["checks"]]
        require(labels == [
            "version_platform",
            "config_root",
            "state_root",
            "model_registry",
            "default_model",
            "auth_metadata",
            "plugin_configuration",
            "mcp_configuration",
            "lsp_configuration",
            "lsp_builtin_clangd",
            "permission_rules",
        ], f"unexpected doctor checks or order: {labels}")
        checks = {check["label"]: check for check in report["checks"]}
        require(checks["plugin_configuration"]["items"] == 1 and checks["plugin_configuration"]["errors"] == 0,
                "doctor did not count the valid plugin")
        for label in ("mcp_configuration", "lsp_configuration"):
            require(checks[label]["items"] == 1 and checks[label]["enabled"] == 1,
                    f"doctor did not report one enabled server for {label}")
        require(checks["lsp_builtin_clangd"]["enabled"] == 1, "builtin clangd not reported as enabled")
        require(checks["lsp_builtin_clangd"]["code"] in {"ready", "missing_optional", "unsafe_metadata"},
                "unexpected builtin clangd diagnostic")
        require(checks["permission_rules"]["items"] == 1, "doctor did not count the permission rule")
        require(checks["auth_metadata"]["code"] == "unsafe_metadata", "doctor missed unsafe auth metadata")
        assert_clean_output(machine)
        require(snapshot(root) == before, "passive JSON doctor mutated the filesystem")

        try:
            listener.accept()
            raise AssertionError("doctor accessed the provider network endpoint")
        except BlockingIOError:
            pass

        for marker in ("marker-provider", "marker-plugin", "marker-mcp", "marker-lsp"):
            require(not (workspace / marker).exists(), f"doctor launched configured process: {marker}")
        require(not (root / "state" / "ava" / "sessions").exists(), "doctor created a session")

        first = run(ava, ["support", "export"], env, workspace)
        second = run(ava, ["support", "export"], env, workspace)
        prefix = "Support artifact created: "
        for export in (first, second):
            require(export.returncode == 0, f"support export exited {export.returncode}")
            require(export.stdout.startswith(prefix) and export.stdout.endswith("\n"),
                    "support export did not report a newline-terminated artifact path")
            require(export.stderr == "", "support export emitted stderr")
            assert_clean_output(export)
        require(first.stdout != second.stdout, "support export reused an artifact path")
        support_dir = root / "state" / "ava" / "support"
        artifacts = sorted(support_dir.glob("ava-support-v1-*.json"))
        reported = {Path(first.stdout[len(prefix):].strip()), Path(second.stdout[len(prefix):].strip())}
        require(set(artifacts) == reported, "support export did not report its exact unique no-replace files")
        require(len(artifacts) == 2, "support export did not publish unique no-replace files")
        for artifact_path in artifacts:
            metadata = artifact_path.stat()
            require(stat.S_IMODE(metadata.st_mode) == 0o600 and metadata.st_nlink == 1,
                    "support artifact must be private and singly linked")
            text = artifact_path.read_text(encoding="utf-8")
            require(CANARY not in text and REMOTE not in text, "private canary escaped into support artifact")
            artifact = json.loads(text)
            require(set(artifact) == {"schema_version", "generated_at", "ava", "doctor", "trace", "last_failure"},
                    "unexpected support artifact fields")
            require(set(artifact["ava"]) == {"version", "os", "arch"}, "unexpected support platform fields")
            for field in ("trace", "last_failure"):
                require(artifact[field] == {"schema_version": 1, "state": "malformed"},
                        f"support artifact did not isolate malformed {field}")
        require(stat.S_IMODE(support_dir.stat().st_mode) == 0o700, "support directory must be private")
        require(not any(support_dir.glob(".support-tmp-*")), "partial support publication remained")
        require(not (root / "state" / "ava" / "sessions").exists(), "support export created a session")
        for marker in ("marker-provider", "marker-plugin", "marker-mcp", "marker-lsp"):
            require(not (workspace / marker).exists(), f"support export launched configured process: {marker}")
        try:
            listener.accept()
            raise AssertionError("support export accessed the provider network endpoint")
        except BlockingIOError:
            pass
        listener.close()


def test_usage_and_required_failure(ava: Path, root: Path) -> None:
    config_home = root / "bad-config"
    state_home = root / "bad-state"
    workspace = root / "bad-workspace"
    target = root / "redirected-config"
    for directory in (config_home, state_home, workspace, target):
        private_dir(directory)
    (config_home / "ava").symlink_to(target, target_is_directory=True)
    libcwd_rcfile = root / "libcwdrc"
    private_file(libcwd_rcfile, "silent = on\nchannels_default = off\n")
    env = isolated_environment(root)
    env.update({
        "HOME": str(root / "bad-home"),
        "XDG_CONFIG_HOME": str(config_home),
        "XDG_STATE_HOME": str(state_home),
        "NO_COLOR": "1",
        "LIBCWD_RCFILE_NAME": str(libcwd_rcfile),
    })
    logical = run(ava, ["doctor", "--json"], env, workspace)
    require(logical.returncode == 0, f"doctor failed for a safe symlink: {logical.stderr}")
    logical_report = json.loads(logical.stdout)
    logical_config = next(check for check in logical_report["checks"] if check["label"] == "config_root")
    require(logical_config["status"] == "pass" and logical_config["code"] == "ready",
            "doctor rejected a safe symlink target")

    target.chmod(0o755)
    failed = run(ava, ["doctor", "--json"], env, workspace)
    require(failed.returncode == 1, f"unsafe config target returned {failed.returncode} instead of 1")
    report = json.loads(failed.stdout)
    config_check = next(check for check in report["checks"] if check["label"] == "config_root")
    require(config_check["status"] == "fail" and config_check["code"] == "unsafe_metadata",
            "doctor did not flag unsafe config target metadata")
    require(str(target) not in failed.stdout + failed.stderr, "doctor exposed the config symlink target")

    for args in (["doctor", "--unknown"], ["doctor", "--json", "--json"], ["support"], ["support", "export", "--json"], ["support", "unknown"]):
        completed = run(ava, list(args), env, workspace)
        require(completed.returncode == 2, f"{args} returned {completed.returncode}: {completed.stdout!r} {completed.stderr!r}")
        require(completed.stdout == "", f"{args} usage failure wrote to stdout")
        require(completed.stderr.startswith(f"{ava}: usage: {ava} "), f"{args} did not report usage on stderr")

    outside_cwd = run(ava, ["--cwd", f"{workspace}-sibling", "--rpc"], env, workspace)
    require(outside_cwd.returncode == 2, f"invalid --cwd returned {outside_cwd.returncode} instead of 2")
    require(outside_cwd.stdout == "", "invalid --cwd wrote to stdout")
    require(outside_cwd.stderr == f"{ava}: --cwd must be equal to or inside the workspace directory\n",
            f"unexpected invalid --cwd diagnostic: {outside_cwd.stderr!r}")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--ava", type=Path, required=True)
    parser.add_argument("--root", type=Path)
    args = parser.parse_args()
    parent = args.root.resolve() if args.root else None
    if parent is not None:
        private_dir(parent)
    with tempfile.TemporaryDirectory(prefix="ava-doctor-support-", dir=parent) as temporary:
        root = Path(temporary)
        test_doctor_and_support(args.ava.resolve(), root / "normal")
        test_usage_and_required_failure(args.ava.resolve(), root / "usage")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

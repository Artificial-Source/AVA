#!/usr/bin/env python3
"""Focused self-tests for scripts/benchmark-backend.py."""

from __future__ import annotations

import argparse
import atexit
import concurrent.futures
import contextlib
import copy
import hashlib
import importlib.util
import io
import os
import pathlib
import re
import stat
import subprocess
import sys
import tempfile
import unittest
from unittest import mock


def load_module(path: pathlib.Path):
    spec = importlib.util.spec_from_file_location("ava_backend_benchmark", path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot import {path}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


_FIXTURE_GIT_OUTPUT_LIMIT = 2048
_FIXTURE_GIT_ISOLATION = None
_TERMINAL_CONTROL_RE = re.compile(
    r"\x1b(?:[@-Z\\-_]|\[[0-?]*[ -/]*[@-~]|].*?(?:\x07|\x1b\\))"
)


def benchmark_temporary_directory(parent: pathlib.Path = pathlib.Path("/tmp")) -> tempfile.TemporaryDirectory:
    """Create a private, recognizable fixture removed even on exceptional exit."""
    return tempfile.TemporaryDirectory(prefix="ava-bench-test-", dir=parent)


def sanitize_fixture_git_output(text: str, *, limit: int = _FIXTURE_GIT_OUTPUT_LIMIT) -> str:
    if not text:
        return ""
    without_sequences = _TERMINAL_CONTROL_RE.sub("", text)
    cleaned = "".join(
        ch
        if ch in "\t\n" or (ord(ch) >= 32 and ord(ch) != 127 and not (0x80 <= ord(ch) <= 0x9F))
        else " "
        for ch in without_sequences
    )
    collapsed = re.sub(r"[^\S\n]+\n", "\n", cleaned).strip()
    if len(collapsed) > limit:
        return collapsed[:limit]
    return collapsed


class FixtureGitError(RuntimeError):
    def __init__(self, operation: str, path: str, exit_code: int, stderr: str) -> None:
        self.operation = operation
        self.path = path
        self.exit_code = exit_code
        self.stderr = stderr
        super().__init__(
            f"fixture git {operation} failed for {path} (exit {exit_code}): {stderr}"
        )


class _FixtureGitIsolation:
    def __init__(self) -> None:
        self._temporary = tempfile.TemporaryDirectory(prefix="ava-bench-fixture-git-", dir="/tmp")
        self.root = pathlib.Path(self._temporary.name)
        self.hooks_dir = self.root / "hooks"
        self.hooks_dir.mkdir()
        self.global_config = self.root / "global.gitconfig"
        self.system_config = self.root / "system.gitconfig"
        self.system_config.write_text("", encoding="utf-8")
        self.global_config.write_text(
            "\n".join(
                (
                    "[core]",
                    f"\thooksPath = {self.hooks_dir}",
                    "[commit]",
                    "\tgpgSign = false",
                    "[tag]",
                    "\tgpgSign = false",
                    "",
                )
            ),
            encoding="utf-8",
        )
        atexit.register(self._temporary.cleanup)


def _fixture_git_isolation() -> _FixtureGitIsolation:
    global _FIXTURE_GIT_ISOLATION
    if _FIXTURE_GIT_ISOLATION is None:
        _FIXTURE_GIT_ISOLATION = _FixtureGitIsolation()
    return _FIXTURE_GIT_ISOLATION


def fixture_git_environment() -> dict[str, str]:
    isolation = _fixture_git_isolation()
    environment = os.environ.copy()
    for name in list(environment):
        if name.startswith("GIT_") or name in {
            "SSH_ASKPASS",
            "SSH_ASKPASS_REQUIRE",
            "GPG_TTY",
            "GNUPGHOME",
            "GCM_INTERACTIVE",
        }:
            environment.pop(name, None)
    environment.update(
        {
            "GIT_CONFIG_GLOBAL": str(isolation.global_config),
            "GIT_CONFIG_SYSTEM": str(isolation.system_config),
            "GIT_CONFIG_NOSYSTEM": "1",
            "GIT_TERMINAL_PROMPT": "0",
            "GIT_ASKPASS": "",
            "GIT_PAGER": "cat",
            "GIT_EDITOR": "true",
            "GIT_OPTIONAL_LOCKS": "0",
            "GIT_NO_LAZY_FETCH": "1",
            "GIT_NO_REPLACE_OBJECTS": "1",
            "GCM_INTERACTIVE": "never",
            "GIT_AUTHOR_NAME": "AVA Benchmark Fixture",
            "GIT_AUTHOR_EMAIL": "benchmark-fixture@example.invalid",
            "GIT_COMMITTER_NAME": "AVA Benchmark Fixture",
            "GIT_COMMITTER_EMAIL": "benchmark-fixture@example.invalid",
        }
    )
    return environment


def run_fixture_git(
    directory: pathlib.Path | str,
    *arguments: str,
    check: bool = True,
    allow_file_protocol: bool = False,
) -> str:
    if allow_file_protocol and (not arguments or arguments[0] != "submodule"):
        raise ValueError("protocol.file.allow is only permitted for fixture submodule commands")
    isolation = _fixture_git_isolation()
    command = [
        "git",
        "-c",
        f"core.hooksPath={isolation.hooks_dir}",
        "-c",
        "commit.gpgSign=false",
        "-c",
        "tag.gpgSign=false",
        "-c",
        "init.templateDir=",
    ]
    if allow_file_protocol:
        command.extend(["-c", "protocol.file.allow=always"])
    command.extend(["-C", str(directory), *arguments])
    operation = sanitize_fixture_git_output(" ".join(arguments), limit=256) or "git"
    path = sanitize_fixture_git_output(str(directory), limit=512) or str(directory)
    try:
        completed = subprocess.run(
            command,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            errors="replace",
            env=fixture_git_environment(),
            timeout=30,
            check=False,
        )
    except subprocess.TimeoutExpired as error:
        stderr = error.stderr if isinstance(error.stderr, str) else ""
        if not check:
            return ""
        raise FixtureGitError(operation, path, -1, sanitize_fixture_git_output(stderr or "timeout")) from None
    except OSError as error:
        if not check:
            return ""
        raise FixtureGitError(operation, path, -1, sanitize_fixture_git_output(str(error))) from None
    if check and completed.returncode != 0:
        raise FixtureGitError(
            operation,
            path,
            completed.returncode,
            sanitize_fixture_git_output(completed.stderr),
        )
    return completed.stdout.strip()


LIVE_BEFORE_COMMIT = "13fb0cef5925368fa12f8bcf693235281bce099f"
LIVE_AFTER_COMMIT = "2a30f40ec562b49915c3b09369cf4e6897de3d4d"


def live_comparison_revisions(source_repository: pathlib.Path) -> dict[str, int]:
    """Pin the harness first, followed by the two historical Plugin commits."""
    revisions = run_fixture_git(
        source_repository, "rev-list", "--timestamp", "--no-walk=unsorted",
        "HEAD", LIVE_BEFORE_COMMIT, LIVE_AFTER_COMMIT, "--",
    )
    return {
        revision: int(timestamp)
        for timestamp, revision in (line.split() for line in revisions.splitlines())
    }


def _comparison_parent(source: pathlib.Path) -> pathlib.Path:
    """Choose storage once for the private Git seed and all of its worktrees."""
    disk = pathlib.Path("/tmp")
    # A container's memory limit can be much smaller than its tmpfs mount.
    # Only use RAM when the runner has explicitly budgeted for the Git fixtures.
    if sys.platform != "linux" or os.environ.get("AVA_TEST_GIT_TMPFS") != "1":
        return disk

    ram = pathlib.Path("/dev/shm")
    try:
        info = ram.lstat()
        if (
            not stat.S_ISDIR(info.st_mode)
            or info.st_uid != 0
            or not info.st_mode & stat.S_ISVTX
            or not os.access(ram, os.W_OK | os.X_OK)
        ):
            return disk
        if b" /dev/shm tmpfs " not in pathlib.Path("/proc/self/mounts").read_bytes():
            return disk
        space = os.statvfs(ram)
    except OSError:
        return disk

    # Four concurrent checkout triples use about 125 MiB and 12k inodes.
    # Keep small container mounts on disk. A local clone also copies loose
    # objects and stray packs; alternates can expand beyond the local count.
    if space.f_bavail * space.f_frsize < 2 * 1024**3 or space.f_favail < 65536:
        return disk
    report = run_fixture_git(source, "count-objects", "-v", check=False)
    counts = {key: int(value) for key, value in re.findall(r"^([a-z-]+): ([0-9]+)$", report, re.MULTILINE)}
    if "alternate:" in report or not {"count", "size", "size-pack", "size-garbage"} <= counts.keys():
        return disk
    size_kib = counts["size"] + counts["size-pack"] + counts["size-garbage"]
    if size_kib > 512 * 1024 or counts["count"] > space.f_favail // 2:
        return disk
    return ram


def _clone_comparison_seed(source: pathlib.Path, seed: pathlib.Path) -> None:
    common_dir = source / run_fixture_git(source, "rev-parse", "--git-common-dir")
    objects = common_dir / "objects"
    args = ("--no-checkout", str(source), str(seed))
    # Git forbids local copies across owners and from symlinked object stores.
    if common_dir.stat().st_uid == os.geteuid() and not objects.is_symlink():
        try:
            # Copy existing packs without hardlinks or inherited alternates.
            run_fixture_git(source, "clone", "--no-hardlinks", "--dissociate", *args)
            return
        except FixtureGitError as error:
            # Local clones also reject nested symlinks. Only search for them
            # after a fatal clone error, never on the normal copy path.
            if error.exit_code != 128 or not any(path.is_symlink() for path in objects.rglob("*")):
                raise
    run_fixture_git(source, "clone", "--no-local", *args)


def _checkout_comparison_tree(path: pathlib.Path, commit_time: int) -> None:
    # worktree add already detached HEAD at the requested commit. Populate
    # the index and sparse checkout without another branch switch.
    run_fixture_git(path, "read-tree", "--reset", "-u", "HEAD")
    # Use the commit's timestamp, as git archive does. With second-resolution
    # Git stat checks, freshly checked-out files otherwise look racy and every
    # read-only status/diff hashes the entire tree again. Refresh from the real
    # bytes once; subsequent edits must still be visible to all live checks.
    times = (commit_time, commit_time)
    for directory, _, files in os.walk(path):
        for name in files:
            if name != ".git":
                os.utime(os.path.join(directory, name), times, follow_symlinks=False)
    run_fixture_git(path, "update-index", "--refresh")


class BenchmarkHarnessTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.module = load_module(pathlib.Path(cls.script).resolve())

    @classmethod
    def comparison_fixture_seed(cls, source_repository: pathlib.Path) -> pathlib.Path:
        """Copy source objects once into a class-owned temporary repository.

        Subsequent per-test clones borrow objects only from this private seed,
        never from the source checkout. Class cleanup runs after all test worktrees
        have been removed, including when a test fails.
        """
        if "_comparison_seed" not in cls.__dict__:
            temporary = tempfile.TemporaryDirectory(prefix="ava-bench-comparison-seed-", dir=_comparison_parent(source_repository))
            cls.addClassCleanup(temporary.cleanup)
            seed = pathlib.Path(temporary.name) / "repository"
            _clone_comparison_seed(source_repository, seed)
            cls._comparison_seed = seed
            cls._comparison_commits = {}
            cls.addClassCleanup(delattr, cls, "_comparison_seed")
            cls.addClassCleanup(delattr, cls, "_comparison_commits")
        return cls._comparison_seed

    def _comparison_commit_json(self, revision: str) -> str:
        # Only these fields depend solely on committed objects. Give every
        # mutation test its own copy; live requalification still regenerates
        # everything from the individual worktrees, never from this cache.
        if revision not in self._comparison_commits:
            families, shared = self.module.process_source_scope_identities(
                self._comparison_seed, revision
            )
            self._comparison_commits[revision] = self.module.json.dumps({
                "family_sources": families,
                "shared_process_source": shared,
                "family_authorities": self.module.family_authority_source_identity(
                    self._comparison_seed, revision
                ),
            })
        return self._comparison_commits[revision]

    def setUp(self) -> None:
        # Most comparator unit tests use synthetic paths; dedicated requalification
        # tests below restore the live Git validator around exact Plugin worktrees.
        self.live_comparison_validator = self.module._live_comparison_provenance_mismatches
        self.live_comparison_patch = mock.patch.object(
            self.module, "_live_comparison_provenance_mismatches", return_value=[]
        )
        self.live_comparison_patch.start()
        self.addCleanup(self.live_comparison_patch.stop)

    def _live_provenance(self):
        return mock.patch.object(
            self.module,
            "_live_comparison_provenance_mismatches",
            new=self.live_comparison_validator,
        )

    def compare_with_live_provenance(self, before, after):
        with self._live_provenance():
            return self.module.compare_process_documents(before, after)

    def test_statistics_use_nearest_rank_p95(self) -> None:
        summary = self.module.summarize([1.0, 2.0, 3.0, 100.0])
        self.assertEqual(summary, {"median": 2.5, "p95": 100.0, "maximum": 100.0})
        self.assertEqual(self.module.percentile_95([9.0]), 9.0)

    def test_argument_validation_requires_positive_runs_and_ava(self) -> None:
        parser = self.module.build_parser()
        with self.assertRaises(SystemExit):
            parser.parse_args(["--suite", "smoke", "--runs", "1", "--output", "out.json"])
        with self.assertRaises(SystemExit):
            parser.parse_args(["--ava", "ava", "--suite", "smoke", "--runs", "0", "--output", "out.json"])

    def parse_minimal_arguments(self, suite: str, output: pathlib.Path):
        return self.module.build_parser().parse_args(
            [
                "--ava",
                sys.executable,
                "--suite",
                suite,
                "--runs",
                "1",
                "--output",
                str(output),
            ]
        )

    def test_smoke_without_benchmark_helper_fails_before_execution(self) -> None:
        with benchmark_temporary_directory() as temporary:
            output = pathlib.Path(temporary) / "out.json"
            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                status = self.module.main(
                    [
                        "--ava",
                        sys.executable,
                        "--suite",
                        "smoke",
                        "--runs",
                        "1",
                        "--output",
                        str(output),
                    ]
                )
            self.assertFalse(output.exists())
        self.assertEqual(status, 2)
        self.assertIn("--suite smoke requires an executable --benchmark-helper", stderr.getvalue())

    def test_smoke_rejects_non_executable_helper_but_baseline_may_omit_it(self) -> None:
        with benchmark_temporary_directory() as temporary:
            root = pathlib.Path(temporary)
            helper = root / "helper"
            helper.write_text("not executable\n", encoding="utf-8")
            smoke = self.parse_minimal_arguments("smoke", root / "smoke.json")
            smoke.benchmark_helper = helper
            with self.assertRaisesRegex(ValueError, "not executable"):
                self.module.validate_arguments(smoke)

            baseline = self.parse_minimal_arguments("baseline", root / "baseline.json")
            self.module.validate_arguments(baseline)
            self.assertIsNone(baseline.benchmark_helper)

    def test_environment_is_a_fixed_allowlist(self) -> None:
        with benchmark_temporary_directory() as temporary:
            home = pathlib.Path(temporary) / "home"
            inherited = {
                "AVA_SELF_TEST_KEEP": "must-not-survive",
                "OPENAI_API_KEY": "must-not-leak",
                "MY_PASSWORD": "must-not-leak",
                "HTTPS_PROXY": "http://network.invalid",
                "DATABASE_URL": "postgres://credential.invalid/db",
                "DOCKER_AUTH_CONFIG": "must-not-leak",
                "GIT_ASKPASS": "/host/askpass",
                "SSH_ASKPASS": "/host/ssh-askpass",
                "KRB5CCNAME": "/host/krb5cc",
                "LD_PRELOAD": "/host/injected.so",
                "PYTHONPATH": "/host/python",
                "ARBITRARY_PROVIDER_BASE_URL": "https://provider.invalid",
                "HOME": "/not/the/test/home",
            }
            with mock.patch.dict(os.environ, inherited, clear=True):
                environment = self.module.isolated_environment(home)

        self.assertEqual(
            environment,
            {
                "PATH": "/usr/local/bin:/usr/bin:/bin",
                "LANG": "C.UTF-8",
                "LC_ALL": "C.UTF-8",
                "HOME": str(home),
                "XDG_CONFIG_HOME": str(home / ".config"),
                "XDG_CACHE_HOME": str(home / ".cache"),
                "XDG_DATA_HOME": str(home / ".local" / "share"),
                "XDG_STATE_HOME": str(home / ".local" / "state"),
                "TMPDIR": str(home / "tmp"),
                "TERM": "dumb",
                "NO_COLOR": "1",
                "GIT_TERMINAL_PROMPT": "0",
                "AVA_BENCHMARK_OFFLINE": "1",
                "AVA_NO_DEBUG_OUTPUT": "1",
                "LIBCWD_NO_STARTUP_MSGS": "1",
                "AVA_SESSION_TITLES": "off",
            },
        )

    def test_idle_memory_uses_run_maximum_and_retains_raw_snapshots(self) -> None:
        runs = [
            {
                "summary": {"rss_kib": 20.0},
                "samples": [
                    {"rss_kib": 12, "pss_kib": 7, "process_names": ["ava"]},
                    {"rss_kib": 42, "pss_kib": 8, "process_names": ["ava", "child"]},
                    {"rss_kib": 30, "pss_kib": 9, "process_names": ["ava"]},
                ],
                "captured_output_bytes": 3,
            }
        ]
        samples = self.module.idle_memory_samples(runs)
        self.assertEqual(samples[0]["value"], 42.0)
        self.assertEqual(samples[0]["details"]["rss_aggregation"], "maximum_observed_snapshot")
        self.assertEqual(samples[0]["details"]["raw_memory_helper_run"], runs[0])

    def test_run_helper_rejects_zero_runtime_samples_without_assert(self) -> None:
        args = argparse.Namespace(
            benchmark_helper=pathlib.Path(sys.executable),
            runs=0,
            suite="baseline",
        )
        with benchmark_temporary_directory() as temporary:
            root = pathlib.Path(temporary)
            project = root / "project"
            project.mkdir()
            with self.assertRaisesRegex(RuntimeError, "produced no measured samples"):
                self.module.run_helper(args, root, project, "result", "family", "case", [])

    def artifact(self, path: str = "/test/artifact"):
        return {
            "path": path,
            "size_bytes": 1,
            "sha256": "0" * 64,
            "mtime_ns": 1,
            "executable": True,
        }

    def valid_document(self):
        ava = self.artifact("/test/ava")
        ava["version_probe"] = {
            "status": "recorded",
            "exact_command": ["/test/ava", "--version"],
            "return_code": 0,
            "stdout": "ava test",
            "stderr": "",
        }
        return {
            "schema_version": self.module.SCHEMA_VERSION,
            "generated_at_utc": "2026-01-01T00:00:00+00:00",
            "git": {
                "repository": "/test/source",
                "commit": "a" * 40,
                "tree": "b" * 40,
                "dirty": False,
                "commit_with_state": "a" * 40,
            },
            "host": {"os": "test", "kernel": "test", "cpu": "test", "ram_bytes": 1},
            "build": {
                "cmake_cache": "/test/build/CMakeCache.txt",
                "cmake_source_root": "/test/source",
                "build_type": "Release",
                "compiler": {
                    "path": "/usr/bin/c++",
                    "id": "Test",
                    "configured_version": "1.0",
                    "version_output": "Test 1.0",
                },
                "features": {"sanitizers": False, "tsan": False, "debug": False, "libcwd": False},
                "cmake_flags": {},
                "cxx_flags": {},
                "provenance": {
                    "assessment": "best_effort_unverified",
                    "statement": "No commit embedding claim.",
                    "cmake_source_root_matches_recorded_source": True,
                    "binary_is_within_cmake_build_tree": True,
                    "binary_mtime_ns": 2,
                    "cmake_cache_mtime_ns": 1,
                    "binary_not_older_than_cmake_cache": True,
                    "git_commit_embedding_verified": False,
                },
            },
            "artifacts": {
                "ava": ava,
                "benchmark_helper": self.artifact("/test/helper"),
                "fake_provider": self.artifact("/test/fake-provider"),
                "memory_helper": self.artifact("/test/memory.py"),
                "sample_plugin": {
                    "root": "/test/plugin",
                    "manifest": self.artifact("/test/plugin/plugin.json"),
                    "entrypoint": self.artifact("/test/plugin/plugin.sh"),
                    "manifest_identity": {
                        "schema_version": 1,
                        "id": "test.plugin",
                        "name": "Test",
                        "version": "1.0",
                        "api_version": "test.v1",
                        "entrypoint_command": "/bin/sh",
                        "entrypoint_args": ["plugin.sh"],
                    },
                },
                "benchmark_script": self.artifact("/test/benchmark.py"),
            },
            "parameters": {
                "suite": "smoke",
                "runs": 1,
                "exact_command": ["benchmark"],
                "clock": "monotonic",
                "environment": "fixed allowlist",
            },
            "results": [
                self.module.unsupported(result_id, "self-test", "not measured", "self_test")
                for result_id in self.module.EXPECTED_RESULT_IDS
            ],
            "checks": [],
        }

    def test_file_identity_hashes_bytes_with_python_stdlib(self) -> None:
        with benchmark_temporary_directory() as temporary:
            path = pathlib.Path(temporary) / "artifact"
            path.write_bytes(b"abc")
            identity = self.module.file_identity(path)
        self.assertEqual(identity["size_bytes"], 3)
        self.assertEqual(identity["sha256"], hashlib.sha256(b"abc").hexdigest())

    def test_schema_requires_every_family_and_source_build_identity(self) -> None:
        document = self.valid_document()
        self.module.validate_document(document)

        document["results"] = document["results"][:-1]
        with self.assertRaisesRegex(ValueError, "missing"):
            self.module.validate_document(document)

        document = self.valid_document()
        del document["host"]
        with self.assertRaisesRegex(ValueError, "lacks host"):
            self.module.validate_document(document)

        document = self.valid_document()
        del document["git"]["tree"]
        with self.assertRaisesRegex(ValueError, "git identity lacks tree"):
            self.module.validate_document(document)

        document = self.valid_document()
        del document["build"]["cmake_source_root"]
        with self.assertRaisesRegex(ValueError, "build identity lacks cmake_source_root"):
            self.module.validate_document(document)

    def test_schema_requires_artifact_hashes_and_plugin_entrypoint_identity(self) -> None:
        document = self.valid_document()
        del document["artifacts"]["memory_helper"]["sha256"]
        with self.assertRaisesRegex(ValueError, "memory_helper lacks sha256"):
            self.module.validate_document(document)

        document = self.valid_document()
        del document["artifacts"]["sample_plugin"]["entrypoint"]
        with self.assertRaisesRegex(ValueError, "sample plugin identity lacks entrypoint"):
            self.module.validate_document(document)

        document = self.valid_document()
        document["artifacts"]["benchmark_helper"] = None
        with self.assertRaisesRegex(ValueError, "smoke benchmark artifact identity lacks benchmark_helper"):
            self.module.validate_document(document)

    def test_schema_requires_real_native_registry_lookup_identity(self) -> None:
        document = self.valid_document()
        index = self.module.EXPECTED_RESULT_IDS.index("native_registry_lookup")
        document["results"][index] = self.module.measured_result(
            "native_registry_lookup",
            "registry",
            "measured",
            "ns_per_lookup",
            [{"value": 1.0, "details": {"target": "question", "entry_count": 20}}],
            ["helper"],
        )
        self.module.validate_document(document)
        document["results"][index]["unit"] = "invalid_unit"
        with self.assertRaisesRegex(ValueError, "invalid unit"):
            self.module.validate_document(document)

    def test_measured_schema_rejects_missing_statistics(self) -> None:
        document = self.valid_document()
        document["results"][0] = {
            "id": self.module.EXPECTED_RESULT_IDS[0],
            "family": "self-test",
            "status": "measured",
            "unit": "ns",
            "repetitions": 1,
            "samples": [{"value": 1.0}],
            "statistics": None,
        }
        with self.assertRaisesRegex(ValueError, "no samples"):
            self.module.validate_document(document)

    def test_required_smoke_seams_fail_when_unsupported(self) -> None:
        results = [
            self.module.unsupported(result_id, "self-test", "not measured", "self_test")
            for result_id in self.module.EXPECTED_RESULT_IDS
        ]
        checks = {check["name"]: check["passed"] for check in self.module.smoke_checks(results)}
        for name in (
            "native_dispatch_exercised",
            "cancellation_acknowledgement_exercised",
            "session_open_exercised",
            "repeated_memory_exercised",
            "plugin_children_reaped",
            "manifest_discovery_starts_no_children",
        ):
            self.assertFalse(checks[name], name)

    def process_artifact(self, path: str) -> dict[str, object]:
        artifact = self.artifact(path)
        artifact["mode"] = 0o755
        return artifact

    def process_sample(self, value: float = 1.0, checks: dict[str, object] | None = None) -> dict[str, object]:
        return {
            "run": 1,
            "observation": 1,
            "value": value,
            "metrics": {"helper_invocation_ns": 10.0},
            "checks": checks or {"correct": True},
        }

    def process_source_scope(self, declaration, paths):
        entries = [
            {
                "mode": "100644",
                "type": "blob",
                "object": hashlib.sha256(f"blob:{path}".encode()).hexdigest()[:40],
                "path": path,
            }
            for path in sorted(paths)
        ]
        identity = {
            "scope_kind": declaration["scope_kind"],
            "canonical_paths": list(declaration["canonical_paths"]),
            "canonical_pathspecs": list(declaration["canonical_pathspecs"]),
            "entry_count": len(entries),
            "entries": entries,
        }
        identity["scope_digest_sha256"] = self.module._source_scope_digest(
            identity["scope_kind"],
            identity["canonical_paths"],
            identity["canonical_pathspecs"],
            entries,
        )
        return identity

    def refresh_source_scope_digest(self, identity):
        identity["entries"].sort(key=lambda entry: entry["path"])
        identity["entry_count"] = len(identity["entries"])
        identity["scope_digest_sha256"] = self.module._source_scope_digest(
            identity["scope_kind"],
            identity["canonical_paths"],
            identity["canonical_pathspecs"],
            identity["entries"],
        )

    @contextlib.contextmanager
    def live_plugin_comparison_documents(self):
        """Yield live before/after documents and their temporary checkout paths.

        Pin historical measured commits and the current harness commit in
        worktrees managed by an isolated local clone. The source repository is
        read only; all worktrees and their Git metadata are removed on exit.
        """
        source_repository = pathlib.Path(self.script).resolve().parents[1]
        before_commit = LIVE_BEFORE_COMMIT
        after_commit = LIVE_AFTER_COMMIT

        # Worktree registration writes to the managing repository's .git directory.
        # Each test gets its own registry and worktrees so destructive provenance
        # checks cannot affect another test or the read-only source checkout.
        # The private class-owned seed copies objects without linking to the source;
        # per-test clones may safely borrow objects from that seed until class cleanup.
        commit_times = (
            self._live_revisions if hasattr(self, "_live_revisions")
            else live_comparison_revisions(source_repository)
        )
        harness_commit = next(iter(commit_times))  # --no-walk=unsorted preserves argument order.
        seed = self.comparison_fixture_seed(source_repository)
        # The production recorder and comparator also invoke Git. Give those
        # real commands the same isolation as the fixture's own Git commands.
        with (
            benchmark_temporary_directory(seed.parent.parent) as temporary,
            # The comparator creates a new temporary Git index per lookup.
            # Keep those indexes beside the worktrees, never inside one.
            mock.patch.object(tempfile, "tempdir", temporary),
            mock.patch.dict(os.environ, fixture_git_environment(), clear=True),
        ):
            root = pathlib.Path(temporary)
            repository = root / "repository"
            # Compress repeated path prefixes in each worktree's private index.
            run_fixture_git(
                root, "clone", "--shared", "--no-checkout", "--config", "index.version=4",
                str(seed), str(repository),
            )

            def git(*arguments: str) -> str:
                return run_fixture_git(repository, *arguments)

            before_root = root / "before"
            after_root = root / "after"
            harness_root = root / "harness"
            worktrees = (
                (before_root, before_commit),
                (after_root, after_commit),
                (harness_root, harness_commit),
            )
            # Materialize all production inputs and the benchmark script in
            # every root, but not the other scripts or unrelated top-level files.
            git(
                "sparse-checkout", "set", "--no-cone",
                "/.gitmodules", "/.gitignore", "/.gitattributes", "/scripts/benchmark-backend.py",
                *(f"/{path}" for path in self.module.PROCESS_PRODUCTION_SOURCE_PATHS),
            )
            # Git copies the managing clone's sparse patterns into each new
            # worktree. Register serially; each checkout still has its own index.
            for path, revision in worktrees:
                git("worktree", "add", "--quiet", "--detach", "--no-checkout", str(path), revision)

            # Join all checkouts even on failure. The temporary directory then
            # removes both the worktrees and their private registry together.
            with concurrent.futures.ThreadPoolExecutor(max_workers=len(worktrees)) as pool:
                checkouts = [
                    pool.submit(_checkout_comparison_tree, path, commit_times[revision])
                    for path, revision in worktrees
                ]
                before, after = self.comparison_documents()
                before["provenance"].update(self.module.json.loads(self._comparison_commit_json(before_commit)))
                after["provenance"].update(self.module.json.loads(self._comparison_commit_json(after_commit)))
                for checkout in checkouts:
                    checkout.result()

                # All three checkouts are now stable. Read each cohort from
                # Git independently while the parent hashes the harness script.
                cohorts = (
                    (before, before_root, before_commit),
                    (after, after_root, after_commit),
                )
                sources = [
                    pool.submit(self.module.process_source_provenance, source_root, harness_root, revision)
                    for _, source_root, revision in cohorts
                ]
                benchmark_script = self.module.file_identity_v3(
                    harness_root / "scripts" / "benchmark-backend.py"
                )
                for (document, source_root, _), source in zip(cohorts, sources, strict=True):
                    provenance = document["provenance"]
                    provenance.update(source.result())
                    for build_key in ("build", "benchmark_helper_build"):
                        provenance[build_key]["cmake_source_root"] = str(source_root)
                    provenance["binary_build_binding"] = self.module.process_binary_build_binding(
                        provenance["build"], provenance["benchmark_helper_build"]
                    )
                    document["artifacts"]["benchmark_script"] = dict(benchmark_script)
            yield before, after, before_root, after_root, harness_root

    def process_family_sources(self):
        paths = {
            "curl": ("src/ava/http/curl_transport.cpp", "src/ava/http/curl_transport.h"),
            "plugin": ("src/ava/plugin/runner.cpp", "src/ava/plugin/runner.h"),
            "mcp": ("src/ava/mcp/stdio_client.cpp", "src/ava/mcp/stdio_client.h"),
            "lsp": ("src/ava/lsp/lsp_process.cpp", "src/ava/lsp/lsp_client.h"),
            "bash": ("src/ava/tools/bash_tool.cpp", "src/ava/tools/bash_tool.h"),
        }
        return {
            family: self.process_source_scope(declaration, paths[family])
            for family, declaration in self.module.PROCESS_FAMILY_SOURCE_SCOPES.items()
        }

    def shared_process_source(self):
        return self.process_source_scope(
            self.module.PROCESS_SHARED_SOURCE_SCOPE,
            (
                "CMakeLists.txt",
                "config.h.in",
                "src/ava/agent/tool_execution_options.h",
                "src/ava/app/app.cpp",
                "src/ava/process/supervisor.h",
                "src/ava/tools/CMakeLists.txt",
                "src/ava/tools/file_tools.h",
            ),
        )

    def valid_process_document(self):
        artifacts = {
            "ava": self.process_artifact("/test/build/ava"),
            "benchmark_helper": self.process_artifact("/test/build/tests/helper"),
            "benchmark_script": self.process_artifact("/test/harness/scripts/benchmark-backend.py"),
            "memory_helper": self.process_artifact("/test/memory.py"),
            "python": self.process_artifact("/test/python"),
            "fake_process_child": self.process_artifact("/test/process-child"),
            "fake_mcp_server": self.process_artifact("/test/mcp"),
            "fake_lsp_server": self.process_artifact("/test/lsp"),
            "fake_provider": None,
            "curl": self.process_artifact("/test/curl"),
            "bash_direct_argv_executable": self.process_artifact("/test/pwd"),
            "sample_plugin": {
                "root": "/test/plugin",
                "manifest": self.process_artifact("/test/plugin/plugin.json"),
                "entrypoint": self.process_artifact("/test/plugin/plugin.sh"),
            },
        }
        host = {
            "os": "TestOS",
            "platform": "TestOS",
            "kernel": "1",
            "machine": "test",
            "cpu": "test cpu",
            "cpu_count": 1,
            "ram_bytes": 1,
            "page_size_bytes": 4096,
            "python_version": "3.test",
            "python_implementation": "CPython",
            "boot_id_sha256": "a" * 64,
            "limits": {},
            "monotonic_clock_resolution_ns": 1.0,
            "load_at_start": [0.0, 0.0, 0.0],
            "load_at_end": [0.0, 0.0, 0.0],
        }
        recipe = {"generator": "Ninja", "cmake_version": "cmake 1", "build_type": "Release", "cmake_flags": {}, "cxx_flags": {}}
        authorities = {name: "legacy_local" for name in self.module.PROCESS_FAMILY_NAMES}
        compiler_artifact = self.process_artifact("/usr/bin/c++")
        build = {
            "generator": "Ninja",
            "cmake_version": "cmake 1",
            "cmake": self.process_artifact("/usr/bin/cmake"),
            "cmake_cache": self.process_artifact("/test/build/CMakeCache.txt"),
            "cmake_source_root": "/test/source",
            "build_type": "Release",
            "features": {
                "sanitizers": False,
                "tsan": False,
                "debug": False,
                "libcwd": False,
                "process_supervisor": True,
                "process_fixture": True,
                "platform_backend": "posix",
                "family_authorities": dict(authorities),
            },
            "compiler": {
                "path": "/usr/bin/c++",
                "artifact": compiler_artifact,
                "id": "Test",
                "configured_version": "1",
                "version_output": "Test 1",
                "flags": {},
            },
            "recipe": recipe,
            "best_effort_provenance": {
                "assessment": "best_effort_unverified",
                "statement": "No embedded commit claim.",
                "git_commit_embedding_verified": False,
                "cmake_source_root_matches_recorded_source": True,
                "binary_is_within_cmake_build_tree": True,
                "binary_not_older_than_cmake_cache": True,
            },
        }
        helper_build = copy.deepcopy(build)
        build_binding = self.module.process_binary_build_binding(build, helper_build)
        results = [
            self.module.process_unsupported_result(result_id, "fixture_unavailable")
            for result_id in self.module.PROCESS_EXPECTED_RESULT_IDS
        ]
        return {
            "schema_version": self.module.PROCESS_SCHEMA_VERSION,
            "contract_version": self.module.PROCESS_CONTRACT_VERSION,
            "generated_at_utc": "2026-01-01T00:00:00+00:00",
            "completed_at_utc": "2026-01-01T00:00:01+00:00",
            "suite": "process-baseline",
            "provenance": {
                "measured_checkout": {"repository": "/test/source", "commit": "1" * 40, "tree": "2" * 40, "dirty": False},
                "runtime_reference": {
                    "commit": "1" * 40,
                    "tree": "2" * 40,
                    "exact_production_path_equality": True,
                    "measured_production_paths_dirty": False,
                },
                "harness": {
                    "repository": "/test/harness",
                    "commit": "3" * 40,
                    "tree": "4" * 40,
                    "dirty": False,
                    "benchmark_script_sha256": "0" * 64,
                    "contract_version": self.module.PROCESS_CONTRACT_VERSION,
                },
                "family_sources": self.process_family_sources(),
                "shared_process_source": self.shared_process_source(),
                "family_authorities": {
                    "path": self.module.PROCESS_AUTHORITY_SOURCE_PATH,
                    "object": "5" * 40,
                    "sha256": "6" * 64,
                    "authorities": dict(authorities),
                },
                "build": build,
                "benchmark_helper_build": helper_build,
                "binary_build_binding": build_binding,
                "host": host,
                "driver": {"exact_command": ["benchmark"], "run_order": list(self.module.PROCESS_EXPECTED_RESULT_IDS)},
            },
            "artifacts": artifacts,
            "capabilities": {
                "helper_contract": self.module.PROCESS_CONTRACT_VERSION,
                **{f"{name}_authority": "legacy_local" for name in ("curl", "plugin", "mcp", "lsp", "bash")},
            },
            "results": results,
            "checks": [],
        }

    def measured_process_result(self, result_id: str, authority: str = "legacy_local", value: float = 1.0):
        checks: dict[str, object] = {
            "protocol_compatible": True,
            "expected_response": True,
            "shutdown_complete": True,
            "immediate_child_guard": True,
        }
        if authority == "supervised":
            checks.update({"supervisor_record_finished": True, "supervisor_settlement_once": True})
        metadata = {"authority": authority} if result_id.startswith("family_") else None
        return self.module.process_measured_result(result_id, [self.process_sample(value, checks)], 1, metadata)

    def test_process_schema_preserves_order_raw_correlation_and_metric_statistics(self) -> None:
        document = self.valid_process_document()
        result_id = "supervisor_warm_sequential_spawn_commit"
        index = self.module.PROCESS_EXPECTED_RESULT_IDS.index(result_id)
        samples = [
            {"run": 1, "observation": ordinal, "value": value, "metrics": {"batch_spawn_commit_ns": value + 1}, "checks": {"correct": True}}
            for ordinal, value in enumerate((1.0, 2.0, 3.0, 100.0), 1)
        ]
        document["results"][index] = self.module.process_measured_result(result_id, samples, 1)
        self.module.validate_process_document(document)
        result = document["results"][index]
        self.assertEqual(result["statistics"]["primary"], {"median": 2.5, "p95": 100.0, "maximum": 100.0})
        self.assertEqual(result["observation_count"], 4)

        document["results"][index], document["results"][index + 1] = document["results"][index + 1], document["results"][index]
        with self.assertRaisesRegex(ValueError, "out of order"):
            self.module.validate_process_document(document)

    def test_process_schema_rejects_redaction_canaries_and_false_supervised_claims(self) -> None:
        document = self.valid_process_document()
        result_id = "family_plugin_lifecycle"
        index = self.module.PROCESS_EXPECTED_RESULT_IDS.index(result_id)
        document["results"][index] = self.measured_process_result(result_id)
        document["results"][index]["samples"][0]["checks"]["tool_content"] = "CANARY_REDACTION"
        with self.assertRaisesRegex(ValueError, "prohibited"):
            self.module.validate_process_document(document)

        document = self.valid_process_document()
        result = self.measured_process_result(result_id, authority="legacy_local")
        result["authority"] = "supervised"
        result["metadata"]["authority"] = "supervised"
        document["results"][index] = result
        with self.assertRaisesRegex(ValueError, "false supervised claim"):
            self.module.validate_process_document(document)

    def test_process_schema_rejects_composite_redaction_keys_and_negative_samples(self) -> None:
        result_id = "supervisor_first_spawn_commit"
        index = self.module.PROCESS_EXPECTED_RESULT_IDS.index(result_id)
        prohibited_keys = (
            "child_pid",
            "raw_pgid",
            "request_url",
            "exec_path",
            "command_argv",
            "ownerRawId",
            "endpoint-fd",
            "child_output_bytes",
            "protocol.frame",
            "environmentValue",
            "toolContent",
            "prompt_bytes",
            "processExecutable",
        )
        for key in prohibited_keys:
            with self.subTest(key=key):
                document = self.valid_process_document()
                result = self.measured_process_result(result_id)
                result["samples"][0]["metrics"][key] = 1
                result["statistics"] = self.module.process_statistics(result["samples"])
                document["results"][index] = result
                with self.assertRaisesRegex(ValueError, "prohibited"):
                    self.module.validate_process_document(document)

        document = self.valid_process_document()
        result = self.measured_process_result(result_id)
        result["samples"][0]["metrics"].update(
            {"pidfd_successes": 1, "stdout_bytes": 2, "record_count": 3, "endpoint_eof": True}
        )
        result["statistics"] = self.module.process_statistics(result["samples"])
        document["results"][index] = result
        self.module.validate_process_document(document)

        document = self.valid_process_document()
        document["results"][index] = self.measured_process_result(result_id, value=-1.0)
        with self.assertRaisesRegex(ValueError, "non-negative"):
            self.module.validate_process_document(document)

    def test_process_helper_v2_preserves_observations_and_accepts_static_unsupported(self) -> None:
        measured = {
            "helper_schema_version": self.module.PROCESS_HELPER_SCHEMA_VERSION,
            "case": "process-first-spawn",
            "status": "measured",
            "primary_metric": "spawn_commit_ns",
            "unit": "ns",
            "observations": [
                {"ordinal": 1, "value": 1, "metrics": {}, "checks": {"confirmed_exec": True}},
                {"ordinal": 2, "value": 2, "metrics": {}, "checks": {"confirmed_exec": True}},
            ],
            "case_metrics": {"authority": "neutral_supervisor"},
        }
        self.assertEqual(len(self.module.validate_helper_payload(measured, "process-first-spawn")["observations"]), 2)
        measured["observations"][0]["metrics"]["child_pid"] = 123
        with self.assertRaisesRegex(RuntimeError, "prohibited"):
            self.module.validate_helper_payload(measured, "process-first-spawn")
        del measured["observations"][0]["metrics"]["child_pid"]

        unsupported = {
            "helper_schema_version": self.module.PROCESS_HELPER_SCHEMA_VERSION,
            "case": "process-first-spawn",
            "status": "unsupported",
            "primary_metric": "spawn_commit_ns",
            "unit": "ns",
            "reason_code": "source_architecture_absent",
            "reason": self.module.PROCESS_REASON_TEXT["source_architecture_absent"],
            "observations": [],
            "case_metrics": {"authority": "neutral_supervisor"},
        }
        self.module.validate_helper_payload(unsupported, "process-first-spawn")
        unsupported["reason"] = "dynamic detail"
        with self.assertRaisesRegex(RuntimeError, "unsupported reason"):
            self.module.validate_helper_payload(unsupported, "process-first-spawn")

    def test_process_helper_preserves_plugin_caller_not_migrated_unsupported(self) -> None:
        args = argparse.Namespace(
            benchmark_helper=pathlib.Path(sys.executable),
            fake_process_child=None,
            fake_mcp_server=None,
            fake_lsp_server=None,
            sample_plugin=pathlib.Path("/fixture"),
            runs=1,
        )
        payload = {
            "helper_schema_version": self.module.PROCESS_HELPER_SCHEMA_VERSION,
            "case": "family-plugin-lifecycle",
            "status": "unsupported",
            "primary_metric": "lifecycle_ns",
            "unit": "ns",
            "reason_code": "caller_not_migrated",
            "reason": self.module.PROCESS_REASON_TEXT["caller_not_migrated"],
            "observations": [],
            "case_metrics": {"authority": "legacy_local", "cleanup_scope": "immediate_children_only"},
        }
        completed = self.module.subprocess.CompletedProcess([], 0, self.module.json.dumps(payload), "")
        with benchmark_temporary_directory() as temporary:
            root = pathlib.Path(temporary)
            project = root / "project"
            project.mkdir()
            commands: list[dict[str, object]] = []
            with mock.patch.object(self.module, "run_process", return_value=(1.0, completed)):
                result = self.module.run_process_helper(args, root, project, "family_plugin_lifecycle", [], commands)
        self.assertEqual(result["status"], "unsupported")
        self.assertEqual(result["reason_code"], "caller_not_migrated")
        self.assertEqual(len(commands), 1)

    def test_process_helper_rejects_malformed_and_truncated_output(self) -> None:
        args = argparse.Namespace(
            benchmark_helper=pathlib.Path(sys.executable),
            fake_process_child=None,
            fake_mcp_server=None,
            fake_lsp_server=None,
            sample_plugin=pathlib.Path("/fixture"),
            runs=1,
        )
        with benchmark_temporary_directory() as temporary:
            root = pathlib.Path(temporary)
            project = root / "project"
            project.mkdir()
            for output in ("{", "{} trailing"):
                completed = self.module.subprocess.CompletedProcess([], 0, output, "")
                with mock.patch.object(self.module, "run_process", return_value=(1.0, completed)):
                    with self.assertRaisesRegex(RuntimeError, "malformed or truncated"):
                        self.module.run_process_helper(args, root, project, "supervisor_first_spawn_commit", [], [])

    def test_process_argument_validation_rejects_missing_and_nonexecuting_artifacts(self) -> None:
        with benchmark_temporary_directory() as temporary:
            root = pathlib.Path(temporary)
            output = root / "out.json"
            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                status = self.module.main(
                    ["--ava", sys.executable, "--suite", "process-smoke", "--runs", "1", "--output", str(output)]
                )
            self.assertEqual(status, 2)
            self.assertIn("requires an executable --benchmark-helper", stderr.getvalue())

            fixture = root / "fixture"
            fixture.write_text("not executable", encoding="utf-8")
            args = self.module.build_parser().parse_args(
                [
                    "--ava", sys.executable,
                    "--benchmark-helper", sys.executable,
                    "--fake-process-child", str(fixture),
                    "--suite", "process-smoke",
                    "--runs", "1",
                    "--output", str(output),
                ]
            )
            with self.assertRaisesRegex(ValueError, "not executable"):
                self.module.validate_arguments(args)

    def test_process_measured_source_root_validation_precedes_execution(self) -> None:
        repository = pathlib.Path(self.script).resolve().parents[1]
        with benchmark_temporary_directory() as temporary:
            root = pathlib.Path(temporary)
            output = root / "out.json"

            non_process = self.parse_minimal_arguments("baseline", output)
            non_process.measured_source_root = repository
            with self.assertRaisesRegex(ValueError, "only with process suites"):
                self.module.validate_arguments(non_process)

            invalid_roots = [root / "missing", root / "incomplete", root / "not-git"]
            (root / "incomplete").mkdir()
            non_git = root / "not-git"
            (non_git / "src").mkdir(parents=True)
            (non_git / "cmake").mkdir()
            (non_git / "CMakeLists.txt").write_text("cmake_minimum_required(VERSION 3.20)\n", encoding="utf-8")
            (non_git / "config.h.in").write_text("\n", encoding="utf-8")
            for invalid_root in invalid_roots:
                with self.subTest(root=invalid_root.name):
                    argv = [
                        "--ava", sys.executable,
                        "--benchmark-helper", sys.executable,
                        "--measured-source-root", str(invalid_root),
                        "--suite", "process-smoke",
                        "--runs", "1",
                        "--output", str(output),
                    ]
                    with mock.patch.object(self.module, "execute_process") as execute_process:
                        status = self.module.main(argv)
                    self.assertEqual(status, 2)
                    self.assertFalse(output.exists())
                    execute_process.assert_not_called()

    def test_process_default_source_root_retains_script_repository_identity(self) -> None:
        repository = pathlib.Path(self.script).resolve().parents[1]
        with benchmark_temporary_directory() as temporary:
            args = self.module.build_parser().parse_args(
                [
                    "--ava", sys.executable,
                    "--benchmark-helper", sys.executable,
                    "--suite", "process-smoke",
                    "--runs", "1",
                    "--output", str(pathlib.Path(temporary) / "out.json"),
                ]
            )
            self.module.validate_arguments(args)
        self.assertEqual(args.measured_source_root, repository)
        provenance = self.module.process_source_provenance(args.measured_source_root, repository, "HEAD")
        self.assertEqual(provenance["measured_checkout"]["repository"], str(repository))
        self.assertEqual(provenance["harness"]["repository"], str(repository))
        self.assertEqual(provenance["measured_checkout"]["commit"], provenance["harness"]["commit"])

        non_process = self.parse_minimal_arguments("baseline", pathlib.Path("default-identities.json"))
        self.module.validate_arguments(non_process)
        self.assertIsNone(non_process.measured_source_root)

    def test_process_git_status_failures_remain_unresolved_not_false_clean(self) -> None:
        def git_identity_run(command, **_kwargs):
            if "status" in command:
                return subprocess.CompletedProcess(command, 2, "", "status failed")
            return subprocess.CompletedProcess(command, 0, "a" * 40 + "\n" + "b" * 40 + "\n", "")

        with mock.patch.object(self.module.subprocess, "run", side_effect=git_identity_run):
            identity = self.module.git_identity(pathlib.Path("/test/repository"))
        self.assertIsNone(identity["dirty"])
        self.assertEqual(identity["commit_with_state"], f"{'a' * 40}-state-unknown")

        repository = pathlib.Path(self.script).resolve().parents[1]
        clean_identity = {
            "repository": str(repository),
            "commit": "a" * 40,
            "tree": "b" * 40,
            "dirty": False,
            "commit_with_state": "a" * 40,
        }

        with (
            mock.patch.object(self.module, "git_identity", return_value=clean_identity),
            mock.patch.object(self.module, "_git", return_value="unknown"),
            mock.patch.object(
                self.module.subprocess,
                "run",
                return_value=subprocess.CompletedProcess([], 0, "", ""),
            ),
        ):
            provenance = self.module.process_source_provenance(repository, repository, "HEAD")
        self.assertIsNone(provenance["runtime_reference"]["measured_production_paths_dirty"])

    def test_process_explicit_measured_source_root_is_retained_in_exact_command_and_build_match(self) -> None:
        repository = pathlib.Path(self.script).resolve().parents[1]
        with benchmark_temporary_directory() as temporary:
            root = pathlib.Path(temporary)
            output = root / "out.json"
            argv = [
                "--ava", sys.executable,
                "--benchmark-helper", sys.executable,
                "--measured-source-root", str(repository),
                "--suite", "process-smoke",
                "--runs", "1",
                "--output", str(output),
            ]
            with mock.patch.object(self.module, "execute_process", return_value=self.valid_process_document()) as execute_process:
                status = self.module.main(argv)
            self.assertEqual(status, 0)
            executed_args = execute_process.call_args.args[0]
            option_index = executed_args._exact_command.index("--measured-source-root")
            self.assertEqual(executed_args._exact_command[option_index + 1], str(repository))

            build = root / "build"
            build.mkdir()
            binary = build / "ava"
            binary.write_bytes(b"binary")
            (build / "CMakeCache.txt").write_text(
                f"CMAKE_HOME_DIRECTORY:INTERNAL={repository}\nCMAKE_BUILD_TYPE:STRING=Release\n",
                encoding="utf-8",
            )
            matching = self.module.build_metadata(binary, repository)
            other_root = root / "other"
            other_root.mkdir()
            nonmatching = self.module.build_metadata(binary, other_root)
            self.assertIs(matching["provenance"]["cmake_source_root_matches_recorded_source"], True)
            self.assertIs(nonmatching["provenance"]["cmake_source_root_matches_recorded_source"], False)

    def test_process_distinct_measured_worktrees_share_one_content_correct_harness(self) -> None:
        harness_repository = pathlib.Path(self.script).resolve().parents[1]
        with benchmark_temporary_directory() as temporary:
            root = pathlib.Path(temporary)
            repository = root / "repository"
            repository.mkdir()

            def git(*arguments: str) -> str:
                return run_fixture_git(repository, *arguments)

            git("init")
            production_files = (
                "src/ava/http/curl_transport.cpp",
                "src/ava/http/curl_transport.h",
                "src/ava/plugin/runner.cpp",
                "src/ava/plugin/runner.h",
                "src/ava/mcp/stdio_client.cpp",
                "src/ava/mcp/stdio_client.h",
                "src/ava/lsp/lsp_process.cpp",
                "src/ava/lsp/lsp_client.h",
                "src/ava/tools/bash_tool.cpp",
                "src/ava/tools/bash_tool.h",
                "CMakeLists.txt",
                "cmake/fixture.cmake",
                "config.h.in",
            )
            for relative in production_files:
                path = repository / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(f"before:{relative}\n", encoding="utf-8")
            git("add", ".")
            git("commit", "-m", "before")
            before_commit, before_tree = git("rev-parse", "HEAD", "HEAD^{tree}").splitlines()
            (repository / "src/ava/plugin/runner_io.cpp").write_text("new plugin process seam\n", encoding="utf-8")
            git("add", "src/ava/plugin/runner_io.cpp")
            git("commit", "-m", "after")
            after_commit, after_tree = git("rev-parse", "HEAD", "HEAD^{tree}").splitlines()

            before_root = root / "before"
            after_root = root / "after"
            git("worktree", "add", "--detach", str(before_root), before_commit)
            git("worktree", "add", "--detach", str(after_root), after_commit)
            before_root = self.module.resolve_measured_source_root(before_root)
            after_root = self.module.resolve_measured_source_root(after_root)

            before_provenance = self.module.process_source_provenance(before_root, harness_repository, "HEAD")
            after_provenance = self.module.process_source_provenance(after_root, harness_repository, "HEAD")
            before_families, before_shared = self.module.process_source_scope_identities(before_root)
            after_families, after_shared = self.module.process_source_scope_identities(after_root)
            before_provenance["family_sources"] = before_families
            before_provenance["shared_process_source"] = before_shared
            after_provenance["family_sources"] = after_families
            after_provenance["shared_process_source"] = after_shared

            self.assertEqual(before_provenance["measured_checkout"]["repository"], str(before_root))
            self.assertEqual(before_provenance["measured_checkout"]["commit"], before_commit)
            self.assertEqual(before_provenance["measured_checkout"]["tree"], before_tree)
            self.assertEqual(after_provenance["measured_checkout"]["repository"], str(after_root))
            self.assertEqual(after_provenance["measured_checkout"]["commit"], after_commit)
            self.assertEqual(after_provenance["measured_checkout"]["tree"], after_tree)
            earlier = self.module.process_source_provenance(after_root, harness_repository, before_commit)
            self.assertEqual(earlier["runtime_reference"]["commit"], before_commit)
            self.assertEqual(earlier["runtime_reference"]["tree"], before_tree)
            self.assertIs(earlier["runtime_reference"]["exact_production_path_equality"], False)
            missing = self.module.process_source_provenance(after_root, harness_repository, "absent-tag")
            self.assertEqual(missing["runtime_reference"]["commit"], "unknown")
            self.assertEqual(missing["runtime_reference"]["tree"], "unknown")
            self.assertIsNone(missing["runtime_reference"]["exact_production_path_equality"])
            self.assertNotIn(
                "src/ava/plugin/runner_io.cpp",
                {entry["path"] for entry in before_families["plugin"]["entries"]},
            )
            self.assertIn(
                "src/ava/plugin/runner_io.cpp",
                {entry["path"] for entry in after_families["plugin"]["entries"]},
            )
            self.assertNotEqual(
                before_families["plugin"]["scope_digest_sha256"],
                after_families["plugin"]["scope_digest_sha256"],
            )
            self.assertEqual(before_families["bash"], after_families["bash"])
            self.assertEqual(before_shared, after_shared)
            self.assertEqual(before_provenance["harness"], after_provenance["harness"])

            before, after = self.comparison_documents()
            for document, measured in ((before, before_provenance), (after, after_provenance)):
                document["provenance"]["measured_checkout"] = measured["measured_checkout"]
                document["provenance"]["runtime_reference"] = measured["runtime_reference"]
                document["provenance"]["harness"] = measured["harness"]
                document["provenance"]["harness"]["dirty"] = False
                document["provenance"]["family_sources"] = measured["family_sources"]
                document["provenance"]["shared_process_source"] = measured["shared_process_source"]
                for build_key in ("build", "benchmark_helper_build"):
                    document["provenance"][build_key]["cmake_source_root"] = measured["measured_checkout"]["repository"]
                document["provenance"]["binary_build_binding"] = self.module.process_binary_build_binding(
                    document["provenance"]["build"], document["provenance"]["benchmark_helper_build"]
                )
                document["artifacts"]["benchmark_script"] = self.module.file_identity_v3(
                    harness_repository / "scripts" / "benchmark-backend.py"
                )
            self.assertEqual(
                before["artifacts"]["benchmark_script"]["sha256"],
                after["artifacts"]["benchmark_script"]["sha256"],
            )
            comparison = self.module.compare_process_documents(before, after)
            self.assertEqual(comparison["status"], "measured")
            self.assertNotIn("fixture_hashes", comparison.get("mismatches", []))

    def test_process_git_pathspec_family_scopes_capture_new_split_files(self) -> None:
        with benchmark_temporary_directory() as temporary:
            repository = pathlib.Path(temporary) / "repository"
            repository.mkdir()

            def git(*arguments: str) -> str:
                return run_fixture_git(repository, *arguments)

            git("init")
            initial_paths = (
                "src/ava/http/curl_transport.cpp",
                "src/ava/tools/bash_tool.cpp",
                "src/ava/tools/file_tools.h",
            )
            for relative in initial_paths:
                path = repository / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(f"initial:{relative}\n", encoding="utf-8")
            git("add", ".")
            git("commit", "-m", "initial")

            def family_scopes():
                with self.module._scope_index(repository, "HEAD") as index:
                    return {
                        family: self.module._source_scope_identity(
                            repository, index, self.module.PROCESS_FAMILY_SOURCE_SCOPES[family]
                        )
                        for family in ("curl", "bash")
                    }

            before = family_scopes()

            new_paths = {
                "curl": "src/ava/http/curl_transport_process.cpp",
                "bash": "src/ava/tools/bash_tool_process.cpp",
            }
            for relative in (*new_paths.values(), "src/ava/tools/file_tools_process.cpp"):
                path = repository / relative
                path.write_text(f"split:{relative}\n", encoding="utf-8")
            git("add", ".")
            git("commit", "-m", "split implementations")
            after = family_scopes()

            for family, new_path in new_paths.items():
                with self.subTest(family=family):
                    selected = {entry["path"] for entry in after[family]["entries"]}
                    self.assertIn(new_path, selected)
                    self.assertNotIn("src/ava/tools/file_tools_process.cpp", selected)
                    self.assertEqual(after[family]["entry_count"], before[family]["entry_count"] + 1)
                    self.assertNotEqual(
                        after[family]["scope_digest_sha256"],
                        before[family]["scope_digest_sha256"],
                    )

    def test_process_exact_plugin_pair_has_isolated_family_and_changed_shared_scopes(self) -> None:
        with self.live_plugin_comparison_documents() as (before, after, *_):
            # These recorded scopes were read from the two pinned commits in
            # the private seed. The comparator below regenerates them from the
            # separate live worktrees; no third lookup in the host repo is needed.
            before_source, after_source = before["provenance"], after["provenance"]
            before_scopes, after_scopes = before_source["family_sources"], after_source["family_sources"]
            changed_families = [
                family
                for family in self.module.PROCESS_FAMILY_NAMES
                if self.module._source_scope_signature(before_scopes[family])
                != self.module._source_scope_signature(after_scopes[family])
            ]
            self.assertEqual(changed_families, ["plugin"])
            self.assertEqual(before_scopes["bash"], after_scopes["bash"])
            self.assertNotEqual(
                self.module._source_scope_signature(before_source["shared_process_source"]),
                self.module._source_scope_signature(after_source["shared_process_source"]),
            )
            self.module.validate_process_document(before)
            self.module.validate_process_document(after)
            comparison = self.compare_with_live_provenance(before, after)
            self.assertEqual(comparison["status"], "measured")
            self.assertEqual(
                comparison["source_attribution"],
                {
                    "transitioned_family": "plugin",
                    "changed_family_scopes": ["plugin"],
                    "shared_process_scope_changed": True,
                },
            )

    def test_process_force_removes_linked_worktree_with_initialized_submodule_without_deinit(self) -> None:
        with benchmark_temporary_directory() as temporary:
            root = pathlib.Path(temporary)
            submodule = root / "submodule"
            repository = root / "repository"
            linked = root / "linked"
            submodule.mkdir()
            repository.mkdir()

            def run_git(directory: pathlib.Path, *arguments: str) -> str:
                return run_fixture_git(directory, *arguments)

            for directory in (submodule, repository):
                run_git(directory, "init")
            (submodule / "fixture.txt").write_text("fixture\n", encoding="utf-8")
            run_git(submodule, "add", "fixture.txt")
            run_git(submodule, "commit", "-m", "fixture")
            run_fixture_git(
                repository,
                "submodule",
                "add",
                str(submodule),
                "vendor/fixture",
                allow_file_protocol=True,
            )
            run_git(repository, "commit", "-am", "superproject")
            config_before = run_git(repository, "config", "--local", "--get-regexp", r"^submodule\.")

            run_git(repository, "worktree", "add", "--detach", str(linked), "HEAD")
            run_fixture_git(
                linked,
                "submodule",
                "update",
                "--init",
                "--recursive",
                allow_file_protocol=True,
            )
            self.assertTrue((linked / "vendor/fixture/fixture.txt").is_file())
            self.assertEqual(run_git(linked, "status", "--porcelain", "--untracked-files=normal"), "")

            run_git(repository, "worktree", "remove", "--force", str(linked))
            self.assertFalse(linked.exists())
            self.assertEqual(
                run_git(repository, "config", "--local", "--get-regexp", r"^submodule\."),
                config_before,
            )
            self.assertTrue((repository / "vendor/fixture/fixture.txt").is_file())

    def test_process_schema_requires_independent_content_correct_harness_identity(self) -> None:
        document = self.valid_process_document()
        self.module.validate_process_document(document)

        del document["provenance"]["harness"]["tree"]
        with self.assertRaisesRegex(ValueError, "harness provenance lacks tree"):
            self.module.validate_process_document(document)

        document = self.valid_process_document()
        document["provenance"]["harness"]["benchmark_script_sha256"] = "f" * 64
        with self.assertRaisesRegex(ValueError, "does not match harness content"):
            self.module.validate_process_document(document)

        document = self.valid_process_document()
        document["artifacts"]["benchmark_script"]["path"] = "/test/source/scripts/benchmark-backend.py"
        with self.assertRaisesRegex(ValueError, "not from the harness repository"):
            self.module.validate_process_document(document)

    def test_process_schema_requires_provenance_split_fields_atomically(self) -> None:
        for section, field in self.module.PROCESS_PROVENANCE_SPLIT_FIELDS:
            with self.subTest(field=f"{section}.{field}"):
                document = self.valid_process_document()
                del document["provenance"][section][field]
                with self.assertRaisesRegex(ValueError, "split fields must be present atomically"):
                    self.module.validate_process_document(document)

    def test_process_historical_v3_without_helper_build_binding_still_validates(self) -> None:
        document = self.valid_process_document()
        for field in ("family_authorities", "benchmark_helper_build", "binary_build_binding"):
            del document["provenance"][field]
        self.module.validate_process_document(document)

    def test_process_historical_v3_source_identity_format_validates_but_cannot_compare(self) -> None:
        before, after = self.comparison_documents()
        before["provenance"]["family_sources"] = {
            family: {
                "tree_path": f"src/ava/{family}",
                "tree_object": "a" * 40,
                "blobs": [],
            }
            for family in self.module.PROCESS_FAMILY_NAMES
        }
        del before["provenance"]["shared_process_source"]
        self.module.validate_process_document(before)
        comparison = self.module.compare_process_documents(before, after)
        self.assertEqual(comparison["status"], "unsupported")
        self.assertEqual(comparison["reason_code"], "comparison_provenance_required")
        self.assertEqual(comparison["mismatches"], ["before.source_ownership_scopes"])

    def test_process_historical_v3_without_provenance_split_validates_but_cannot_compare(self) -> None:
        for measured_repository_present in (False, True):
            with self.subTest(measured_repository_present=measured_repository_present):
                before, after = self.comparison_documents()
                del before["provenance"]["harness"]["repository"]
                del before["provenance"]["harness"]["benchmark_script_sha256"]
                if not measured_repository_present:
                    del before["provenance"]["measured_checkout"]["repository"]

                self.module.validate_process_document(before)
                comparison = self.module.compare_process_documents(before, after)

                self.assertEqual(comparison["status"], "unsupported")
                self.assertEqual(comparison["reason_code"], "provenance_split_required")
                self.assertEqual(comparison["mismatches"], ["before.provenance_split"])

    def test_process_standalone_document_allows_dirty_source_and_harness(self) -> None:
        document = self.valid_process_document()
        document["provenance"]["measured_checkout"]["dirty"] = True
        document["provenance"]["runtime_reference"]["measured_production_paths_dirty"] = True
        document["provenance"]["harness"]["dirty"] = True
        self.module.validate_process_document(document)

    def test_process_smoke_threshold_failure_is_gating_but_not_a_delta_gate(self) -> None:
        document = self.valid_process_document()
        startup_index = self.module.PROCESS_EXPECTED_RESULT_IDS.index("application_warm_startup")
        rss_index = self.module.PROCESS_EXPECTED_RESULT_IDS.index("application_idle_rss")
        document["results"][startup_index] = self.measured_process_result("application_warm_startup", value=31_000_000_000.0)
        document["results"][rss_index] = self.measured_process_result("application_idle_rss", value=1.0)
        capabilities = {"process_supervisor": False, "platform_backend": "unsupported"}
        checks = {check["name"]: check["passed"] for check in self.module.process_smoke_checks(document["results"], capabilities)}
        self.assertFalse(checks["application_startup_not_catastrophic"])

    def test_process_smoke_cli_enforces_every_gate(self) -> None:
        # Substitute only measurement collection. Exercise real scoring,
        # validation, JSON output, diagnostics and exit status on every run.
        document = self.valid_process_document()
        document["suite"] = "process-smoke"
        document["capabilities"].update(process_supervisor=True, platform_backend="posix")
        results = {}
        for key, spec in self.module.PROCESS_RESULT_SPECS.items():
            case = spec.get("case", key)
            metadata = {}
            metrics = {"helper_invocation_ns": 10}
            if "records" in spec:
                metrics["record_count"] = spec["records"]
            if spec["family"] == "monitor":
                checks = self.module._MONITOR_CHECKS
                metadata["monitor_backend"] = "automatic_pidfd" if "pidfd" in key else "posix_fallback"
                metrics.update(hold_milliseconds=500, wall_time_ns=500_000_000, fallback_probes_delta=0)
            elif key.startswith("family_"):
                results[key] = self.measured_process_result(key)
                continue
            else:
                checks = self.module._SMOKE_CASE_CHECKS[case]
            if case == "process-idle-scope":
                metrics["rss_delta_kib"] = 1
            elif case == "process-warm-sequential":
                metrics.update(warmup_count=1, iteration_count=1)
            elif case == "process-concurrent":
                metrics["batch_spawn_commit_ns"] = 1
            count = spec["records"] if case == "process-concurrent" else 1
            samples = [
                {"run": 1, "observation": n, "value": 1, "metrics": metrics.copy(),
                 "checks": dict.fromkeys(checks, True)}
                for n in range(1, count + 1)
            ]
            results[key] = self.module.process_measured_result(key, samples, 1, metadata)
        document["results"] = [results[key] for key in self.module.PROCESS_EXPECTED_RESULT_IDS]

        # Each row corrupts one piece of evidence at the admission boundary.
        # None means the helper returned a structured unsupported result.
        breaches = {
            "application_startup_not_catastrophic": ("application_warm_startup", "value", 30_000_000_000),
            "application_idle_rss_not_catastrophic": ("application_idle_rss", "value", 4 * 1024 * 1024),
            "required_process_cases_measured": ("supervisor_first_spawn_commit", None, None),
            "pidfd_cases_honest": ("monitor_idle_pidfd_1", None, None),
            "idle_scope_not_catastrophic": ("supervisor_idle_scope_startup", "value", 5_000_000_000),
            "idle_scope_rss_not_catastrophic": ("supervisor_idle_scope_startup", "rss_delta_kib", -256 * 1024),
            "concurrent_64_not_catastrophic": ("supervisor_concurrent_records_64", "batch_spawn_commit_ns", 30_000_000_000),
            "shutdown_64_not_catastrophic": ("supervisor_shared_budget_shutdown_64", "value", 15_000_000_000),
            "fallback_probe_bound": ("monitor_idle_posix_fallback_64", "fallback_probes_delta", 777),
            "helper_invocations_not_catastrophic": ("supervisor_first_spawn_commit", "helper_invocation_ns", 30_000_000_000),
            "all_measured_correctness_checks": ("family_plugin_lifecycle", "omit", "immediate_child_guard"),
            "all_legacy_family_lifecycles_measured": ("family_mcp_lifecycle", None, None),
        }
        for key in ("supervisor_leader_first_descendant_cleanup", "supervisor_term_refusal_escalation"):
            breaches[f"{key}_not_catastrophic"] = (key, "value", 5_000_000_000)
        for key in ("monitor_idle_pidfd_64", "monitor_idle_posix_fallback_64"):
            breaches[f"{key}_cpu_not_catastrophic"] = (key, "value", 500_000_000)
        for family in ("curl", "plugin", "mcp", "lsp", "bash"):
            key = f"family_{family}_lifecycle"
            breaches[f"{key}_not_catastrophic"] = (key, "value", 10_000_000_000)

        with benchmark_temporary_directory() as temporary:
            output = pathlib.Path(temporary) / "smoke.json"
            argv = [
                "--ava", sys.executable, "--benchmark-helper", sys.executable,
                "--suite", "process-smoke", "--runs", "1", "--output", str(output),
            ]

            def run(candidate, expected_exit):
                stderr = io.StringIO()
                with (
                    mock.patch.object(self.module, "_collect_process_document", return_value=candidate),
                    contextlib.redirect_stdout(io.StringIO()),
                    contextlib.redirect_stderr(stderr),
                ):
                    status = self.module.main(argv)
                self.assertEqual(status, expected_exit, stderr.getvalue())
                report = self.module.json.loads(output.read_text(encoding="utf-8"))
                self.assertCountEqual([check["name"] for check in report["checks"]], breaches)
                return {check["name"] for check in report["checks"] if not check["passed"]}, stderr.getvalue()

            self.assertEqual(run(document, 0), (set(), ""))
            for gate, (key, metric, boundary) in breaches.items():
                with self.subTest(gate=gate):
                    candidate = copy.deepcopy(document)
                    index = self.module.PROCESS_EXPECTED_RESULT_IDS.index(key)
                    if metric is None:
                        candidate["results"][index] = self.module.process_unsupported_result(key, "fixture_unavailable")
                    else:
                        result = candidate["results"][index]
                        sample = result["samples"][-1]
                        if metric == "value":
                            sample["value"] = boundary
                        elif metric == "omit":
                            del sample["checks"][boundary]
                        else:
                            sample["metrics"][metric] = boundary
                        result["statistics"] = self.module.process_statistics(result["samples"])
                    failures, diagnostic = run(candidate, 1)
                    self.assertIn(gate, failures)
                    self.assertIn(f"smoke invariant failed: {gate} ", diagnostic)

    def smoke_gate(self, result, name="all_measured_correctness_checks"):
        document = self.valid_process_document()
        index = self.module.PROCESS_EXPECTED_RESULT_IDS.index(result["id"])
        document["results"][index] = result
        capabilities = {"process_supervisor": True, "platform_backend": "posix"}
        checks = self.module.process_smoke_checks(document["results"], capabilities)
        return {check["name"]: check["passed"] for check in checks}[name]

    def test_process_smoke_requires_every_concurrent_observation_and_cleanup(self) -> None:
        result_id = "supervisor_concurrent_records_64"
        checks = {
            "children_released": True, "confirmed_exec": True, "immediate_child_guard": True,
            "latency_bounded": True, "live_records_zero": True, "natural_exit": True,
            "records_finished": True, "settlement_once": True, "shutdown_complete": True,
        }
        samples = [
            {**self.process_sample(checks=checks.copy()), "observation": n,
             "metrics": {"batch_spawn_commit_ns": 10, "record_count": 64, "helper_invocation_ns": 20}}
            for n in range(1, 65)
        ]

        def passes(batch):
            # Recompute the count and statistics, just as for a short but
            # syntactically valid response from the helper.
            return self.smoke_gate(self.module.process_measured_result(result_id, batch, 1))

        self.assertTrue(passes(samples))
        self.assertFalse(passes(samples[:1]))
        del samples[-1]["checks"]["settlement_once"]
        self.assertFalse(passes(samples))
        samples[-1]["checks"]["settlement_once"] = 1
        self.assertFalse(passes(samples))

    def test_process_smoke_rejects_cold_or_mislabeled_warm_spawns(self) -> None:
        sample = self.process_sample(checks={
            "confirmed_exec": True, "immediate_child_guard": True, "live_records_zero": True,
            "natural_exit": True, "records_finished": True, "settlement_once": True, "shutdown_complete": True,
        })

        def passes(warmups, iterations):
            sample["metrics"].update(warmup_count=warmups, iteration_count=iterations)
            result = self.module.process_measured_result("supervisor_warm_sequential_spawn_commit", [sample], 1)
            return self.smoke_gate(result)

        self.assertTrue(passes(1, 1))
        self.assertFalse(passes(0, 1))
        self.assertFalse(passes(1, 2))

    def test_process_smoke_requires_the_full_monitor_workload(self) -> None:
        sample = self.process_sample(checks={
            "backend_exact": True, "children_ready": True, "endpoint_eof": True,
            "immediate_child_guard": True, "live_records_zero": True, "logarithmic_buckets": True,
            "one_second_cap": True, "records_finished": True, "settlement_once": True,
            "shutdown_complete": True, "zero_periodic_fallback": True,
        })
        sample["metrics"].update(record_count=64, hold_milliseconds=500, wall_time_ns=500_000_000, fallback_probes_delta=0)

        def passes(backend="posix_fallback", **changes):
            changed = {**sample, "metrics": {**sample["metrics"], **changes}}
            result = self.module.process_measured_result(
                "monitor_idle_posix_fallback_64", [changed], 1, {"monitor_backend": backend}
            )
            return self.smoke_gate(result)

        self.assertTrue(passes())
        self.assertFalse(passes(backend="automatic_pidfd"))
        self.assertFalse(passes(record_count=1))
        self.assertFalse(passes(hold_milliseconds=1))
        self.assertFalse(passes(wall_time_ns=499_999_999))
        del sample["checks"]["endpoint_eof"]
        self.assertFalse(passes())

    def test_process_smoke_bounds_negative_rss_deltas_across_runs(self) -> None:
        def passes(first_delta):
            samples = [
                {**self.process_sample(), "run": n, "metrics": {"rss_delta_kib": delta}}
                for n, delta in enumerate((first_delta, 1), 1)
            ]
            result = self.module.process_measured_result("supervisor_idle_scope_startup", samples, 2)
            return self.smoke_gate(result, "idle_scope_rss_not_catastrophic")

        self.assertTrue(passes(-1))
        self.assertFalse(passes(-256 * 1024))

    def comparison_documents(self):
        before = self.valid_process_document()
        after = self.valid_process_document()
        before_authorities = {
            "curl": "supervised",
            "plugin": "legacy_local",
            "mcp": "legacy_local",
            "lsp": "legacy_local",
            "bash": "legacy_local",
        }
        after_authorities = {**before_authorities, "plugin": "supervised"}
        for document, authorities, value in (
            (before, before_authorities, 100.0),
            (after, after_authorities, 130.0),
        ):
            provenance = document["provenance"]
            provenance["family_authorities"]["authorities"] = dict(authorities)
            provenance["build"]["features"]["family_authorities"] = dict(authorities)
            provenance["benchmark_helper_build"]["features"]["family_authorities"] = dict(authorities)
            provenance["binary_build_binding"] = self.module.process_binary_build_binding(
                provenance["build"], provenance["benchmark_helper_build"]
            )
            document["capabilities"].update(
                {f"{family}_authority": authority for family, authority in authorities.items()}
            )
            for family, authority in authorities.items():
                result_id = f"family_{family}_lifecycle"
                index = self.module.PROCESS_EXPECTED_RESULT_IDS.index(result_id)
                document["results"][index] = self.measured_process_result(result_id, authority, value)
        after["provenance"]["family_authorities"]["object"] = "7" * 40
        after["provenance"]["family_authorities"]["sha256"] = "8" * 64
        after_plugin = after["provenance"]["family_sources"]["plugin"]
        after_plugin["entries"][0]["object"] = "f" * 40
        self.refresh_source_scope_digest(after_plugin)
        return before, after

    def assert_comparison_provenance_rejected(self, before, after, mismatches) -> None:
        self.module.validate_process_document(before)
        self.module.validate_process_document(after)
        comparison = self.module.compare_process_documents(before, after)
        self.assertEqual(comparison["status"], "unsupported")
        self.assertEqual(comparison["reason_code"], "comparison_provenance_required")
        self.assertEqual(comparison["mismatches"], mismatches)
        self.assertEqual(comparison["comparisons"], [])

    def assert_closed_comparison_failure(self, comparison, secret: str) -> None:
        self.assertEqual(comparison["status"], "unsupported")
        self.assertEqual(comparison["reason_code"], "comparison_provenance_required")
        self.assertEqual(comparison["comparisons"], [])
        self.assertNotIn(secret, self.module.json.dumps(comparison, sort_keys=True))

    def test_comparison_rejects_hostile_recorded_path_symlink_loops(self) -> None:
        with benchmark_temporary_directory() as temporary:
            secret = "CANARY_HOSTILE_RECORDED_PATH"
            loop = pathlib.Path(temporary) / secret
            loop.symlink_to(loop.name)

            def replace_measured(document):
                document["provenance"]["measured_checkout"]["repository"] = str(loop)

            def replace_build(document):
                document["provenance"]["build"]["cmake_source_root"] = str(loop)

            def replace_harness(document):
                document["provenance"]["harness"]["repository"] = str(loop)
                document["artifacts"]["benchmark_script"]["path"] = str(
                    loop / "scripts" / "benchmark-backend.py"
                )

            for name, replace in (
                ("measured", replace_measured),
                ("build", replace_build),
                ("harness", replace_harness),
            ):
                with self.subTest(path=name):
                    before, after = self.comparison_documents()
                    replace(before)
                    comparison = self.module.compare_process_documents(before, after)
                    self.assert_closed_comparison_failure(comparison, secret)

    def test_comparison_rejects_non_object_build_without_throwing(self) -> None:
        before, after = self.comparison_documents()
        before["provenance"]["build"] = []
        comparison = self.module.compare_process_documents(before, after)
        self.assert_closed_comparison_failure(comparison, "CANARY")
        self.assertEqual(comparison["mismatches"], ["before.document_validation"])

    def test_comparison_rejects_malformed_nested_provenance_without_leaking(self) -> None:
        secret = "CANARY_MALFORMED_PROVENANCE"

        def replace_helper(document):
            document["provenance"]["benchmark_helper_build"] = [secret]

        def replace_compiler(document):
            document["provenance"]["build"]["compiler"] = [secret]

        def replace_features(document):
            document["provenance"]["build"]["features"] = [secret]

        def replace_family_scope(document):
            document["provenance"]["family_sources"]["plugin"]["entries"] = [
                [secret]
            ]

        for name, replace in (
            ("helper", replace_helper),
            ("compiler", replace_compiler),
            ("features", replace_features),
            ("family_scope", replace_family_scope),
        ):
            with self.subTest(value=name):
                before, after = self.comparison_documents()
                replace(before)
                comparison = self.module.compare_process_documents(before, after)
                self.assert_closed_comparison_failure(comparison, secret)

    def test_comparison_qualification_boundaries_do_not_catch_system_exit(self) -> None:
        before, after = self.comparison_documents()
        with mock.patch.object(
            self.module,
            "validate_process_document",
            side_effect=SystemExit("CANARY_SYSTEM_EXIT"),
        ):
            with self.assertRaises(SystemExit):
                self.module.compare_process_documents(before, after)

    def test_comparison_rejects_dirty_measured_source(self) -> None:
        before, after = self.comparison_documents()
        before["provenance"]["measured_checkout"]["dirty"] = True
        self.assert_comparison_provenance_rejected(
            before,
            after,
            ["before.measured_checkout.dirty"],
        )

    def test_comparison_rejects_unresolved_measured_identity(self) -> None:
        before, after = self.comparison_documents()
        measured = before["provenance"]["measured_checkout"]
        measured.update({"repository": "unknown", "commit": "unknown", "tree": ""})
        self.assert_comparison_provenance_rejected(
            before,
            after,
            [
                "before.measured_checkout.repository",
                "before.measured_checkout.commit",
                "before.measured_checkout.tree",
            ],
        )

    def test_comparison_rejects_bad_runtime_reference_and_equality(self) -> None:
        before, after = self.comparison_documents()
        runtime_reference = before["provenance"]["runtime_reference"]
        runtime_reference.update(
            {
                "commit": "unknown",
                "tree": "not-a-full-object-id",
                "exact_production_path_equality": False,
                "measured_production_paths_dirty": True,
            }
        )
        self.assert_comparison_provenance_rejected(
            before,
            after,
            [
                "before.runtime_reference.commit",
                "before.runtime_reference.tree",
                "before.runtime_reference.exact_production_path_equality",
                "before.runtime_reference.measured_production_paths_dirty",
            ],
        )

    def test_process_schema_validates_complete_source_scope_identities(self) -> None:
        document = self.valid_process_document()
        plugin_source = document["provenance"]["family_sources"]["plugin"]
        plugin_source["entries"][1]["object"] = "1234"
        self.refresh_source_scope_digest(plugin_source)
        with self.assertRaisesRegex(ValueError, "plugin source scope entry 1 has an invalid object"):
            self.module.validate_process_document(document)

        document = self.valid_process_document()
        document["provenance"]["family_sources"]["bash"]["canonical_pathspecs"] = [
            ":(glob)src/ava/tools/*"
        ]
        with self.assertRaisesRegex(ValueError, "bash source scope has noncanonical pathspecs"):
            self.module.validate_process_document(document)

        document = self.valid_process_document()
        document["provenance"]["shared_process_source"]["scope_digest_sha256"] = "f" * 64
        with self.assertRaisesRegex(ValueError, "shared process source scope digest"):
            self.module.validate_process_document(document)

    def _compare_tampered_scope(self, live_before, live_after, scope, mutation):
        before, after = copy.deepcopy((live_before, live_after))
        for document in (before, after):
            provenance = document["provenance"]
            identity = (
                provenance["shared_process_source"]
                if scope == "shared"
                else provenance["family_sources"][scope]
            )
            if mutation == "omit production file":
                identity["entries"] = [
                    entry for entry in identity["entries"]
                    if entry["path"] != "src/ava/tools/bash_tool.cpp"
                ]
            elif mutation == "add forged entry":
                identity["entries"].append({
                    "mode": "100644",
                    "type": "blob",
                    "object": "f" * 40,
                    "path": "src/ava/tools/bash_tool_forged.cpp",
                })
            else:
                identity["entries"].pop(0)
            self.refresh_source_scope_digest(identity)
        return self.module.compare_process_documents(before, after)

    def _compare_tampered_field(self, live_before, live_after, section, field, value):
        before = copy.deepcopy(live_before)
        before["provenance"][section][field] = value
        return self.module.compare_process_documents(before, live_after)

    def test_comparison_requalifies_recorded_provenance_against_live_worktrees(self) -> None:
        with self.live_plugin_comparison_documents() as live_documents:
            live_before, live_after = live_documents[:2]
            after_tree = live_after["provenance"]["measured_checkout"]["tree"]
            # Each reader mutates a private document and runs the real Git
            # checks with its own temporary index. Install the validator once
            # and join all readers before injecting failures below.
            with self._live_provenance(), concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
                scopes = {
                    (scope, mutation): pool.submit(self._compare_tampered_scope, live_before, live_after, scope, mutation)
                    for scope, mutation in (
                        ("bash", "omit production file"),
                        ("plugin", "omit first entry"),
                        ("shared", "omit first entry"),
                        ("bash", "add forged entry"),
                    )
                }
                revisions = {
                    (revision, field, mismatch): pool.submit(
                        self._compare_tampered_field, live_before, live_after, revision, field, value
                    )
                    for revision in ("measured_checkout", "runtime_reference")
                    for field, value, mismatch in (
                        ("commit", "f" * 40, "commit_resolution"),
                        ("tree", after_tree, "tree_matches_commit"),
                    )
                }
                authorities = {
                    field: pool.submit(
                        self._compare_tampered_field, live_before, live_after, "family_authorities", field, value
                    )
                    for field, value in (
                        ("object", "f" * 40),
                        ("sha256", "f" * 64),
                        ("authorities", {
                            **live_before["provenance"]["family_authorities"]["authorities"],
                            "bash": "supervised",
                        }),
                    )
                }

            for (scope, mutation), future in scopes.items():
                with self.subTest(scope=scope, mutation=mutation):
                    comparison = future.result()
                    self.assertEqual(comparison["status"], "unsupported")
                    self.assertEqual(comparison["reason_code"], "comparison_provenance_required")
                    path = "shared_process_source" if scope == "shared" else f"family_sources.{scope}"
                    self.assertEqual(comparison["mismatches"], [f"before.{path}", f"after.{path}"])

            for (revision, field, mismatch), future in revisions.items():
                with self.subTest(revision=revision, field=field):
                    comparison = future.result()
                    self.assertEqual(comparison["status"], "unsupported")
                    self.assertEqual(comparison["reason_code"], "comparison_provenance_required")
                    self.assertIn(f"before.{revision}.{mismatch}", comparison["mismatches"])

            for field, future in authorities.items():
                with self.subTest(authority_field=field):
                    comparison = future.result()
                    self.assertEqual(comparison["status"], "unsupported")
                    self.assertEqual(comparison["reason_code"], "comparison_provenance_required")
                    self.assertEqual(
                        comparison["mismatches"],
                        ["before.family_authorities.source_identity"],
                    )

            for exception_type in (RuntimeError, AttributeError, OSError):
                with self.subTest(exception=exception_type.__name__):
                    secret = f"CANARY_{exception_type.__name__}"
                    with mock.patch.object(
                        self.module,
                        "process_source_scope_identities",
                        side_effect=exception_type(secret),
                    ):
                        comparison = self.compare_with_live_provenance(live_before, live_after)
                    self.assert_closed_comparison_failure(comparison, secret)
                    self.assertEqual(
                        comparison["mismatches"],
                        [
                            "before.source_ownership_scopes.regeneration",
                            "after.source_ownership_scopes.regeneration",
                        ],
                    )

    def test_comparison_rejects_forged_scope_digest(self) -> None:
        before, after = self.comparison_documents()
        before["provenance"]["family_sources"]["bash"]["scope_digest_sha256"] = "f" * 64
        comparison = self.compare_with_live_provenance(before, after)
        self.assertEqual(comparison["status"], "unsupported")
        self.assertEqual(comparison["reason_code"], "comparison_provenance_required")
        self.assertEqual(comparison["mismatches"], ["before.document_validation"])

    def test_comparison_requires_recorded_measured_worktrees(self) -> None:
        with self.live_plugin_comparison_documents() as live_documents:
            live_before, live_after, before_root, after_root, _harness_root = (
                live_documents
            )
            # Remove through the fixture clone that owns this worktree, never
            # through the read-only source checkout.
            repository = before_root.parent / "repository"
            run_fixture_git(
                repository,
                "worktree",
                "remove",
                "--force",
                str(before_root),
            )
            comparison = self.compare_with_live_provenance(live_before, live_after)
            self.assertEqual(
                comparison["mismatches"],
                ["before.measured_checkout.repository_worktree"],
            )

            before = copy.deepcopy(live_before)
            before["provenance"]["measured_checkout"]["repository"] = str(after_root)
            for build_key in ("build", "benchmark_helper_build"):
                before["provenance"][build_key]["cmake_source_root"] = str(after_root)
            comparison = self.compare_with_live_provenance(before, live_after)
            self.assertEqual(comparison["status"], "unsupported")
            self.assertEqual(
                comparison["reason_code"], "comparison_provenance_required"
            )
            self.assertIn(
                "before.measured_checkout.current_commit", comparison["mismatches"]
            )
            self.assertIn(
                "before.measured_checkout.current_tree", comparison["mismatches"]
            )

    def test_comparison_git_failure_is_structured_unsupported(self) -> None:
        before, after = self.comparison_documents()
        with benchmark_temporary_directory() as temporary:
            root = pathlib.Path(temporary).resolve()
            measured_roots = (root / "before", root / "after")
            for document, measured_root in zip((before, after), measured_roots):
                measured_root.mkdir()
                provenance = document["provenance"]
                provenance["measured_checkout"]["repository"] = str(measured_root)
                for build_key in ("build", "benchmark_helper_build"):
                    provenance[build_key]["cmake_source_root"] = str(measured_root)
                provenance["binary_build_binding"] = self.module.process_binary_build_binding(
                    provenance["build"], provenance["benchmark_helper_build"]
                )
            with mock.patch.object(self.module, "_comparison_git", return_value=None) as git:
                comparison = self.compare_with_live_provenance(before, after)
            self.assertCountEqual([call.args[0] for call in git.call_args_list], measured_roots)
        self.assertEqual(comparison["status"], "unsupported")
        self.assertEqual(comparison["reason_code"], "comparison_provenance_required")
        self.assertEqual(
            comparison["mismatches"],
            [
                "before.measured_checkout.repository_worktree",
                "after.measured_checkout.repository_worktree",
            ],
        )

    def test_comparison_rejects_repository_removed_between_static_and_live_checks(self) -> None:
        with self.live_plugin_comparison_documents() as live_documents:
            before, after, before_root = live_documents[:3]
            # Simulate disappearance using the fixture clone's worktree registry.
            repository = before_root.parent / "repository"
            static_validator = self.module._comparison_provenance_mismatches

            def remove_after_static(document, cohort):
                mismatches = static_validator(document, cohort)
                if cohort == "after":
                    run_fixture_git(
                        repository,
                        "worktree",
                        "remove",
                        "--force",
                        str(before_root),
                    )
                return mismatches

            with mock.patch.object(
                self.module,
                "_comparison_provenance_mismatches",
                side_effect=remove_after_static,
            ):
                comparison = self.compare_with_live_provenance(before, after)

        self.assertEqual(comparison["status"], "unsupported")
        self.assertEqual(comparison["reason_code"], "comparison_provenance_required")
        self.assertEqual(
            comparison["mismatches"],
            ["before.measured_checkout.repository_worktree"],
        )

    def test_comparison_qualification_phase_exceptions_are_closed_unsupported(self) -> None:
        secret = "CANARY_QUALIFICATION_EXCEPTION"
        phases = (
            ("_comparison_provenance_mismatches", "before.static_provenance_evaluation"),
            ("_live_comparison_provenance_mismatches", "before.live_provenance_evaluation"),
            ("_comparison_identity", "identity_evaluation"),
            ("_family_authority_mismatches", "identity_evaluation"),
            ("_family_scope_signature", "identity_evaluation"),
        )
        for function_name, mismatch in phases:
            with self.subTest(phase=function_name):
                before, after = self.comparison_documents()
                with mock.patch.object(
                    self.module,
                    function_name,
                    side_effect=AttributeError(secret),
                ):
                    comparison = self.module.compare_process_documents(before, after)
                self.assert_closed_comparison_failure(comparison, secret)
                self.assertEqual(comparison["mismatches"], [mismatch])

    def test_comparison_requires_present_pinned_clean_harness_worktree(self) -> None:
        with self.live_plugin_comparison_documents() as live_documents:
            live_before, live_after, _before_root, _after_root, harness_root = (
                live_documents
            )
            before = copy.deepcopy(live_before)
            after = copy.deepcopy(live_after)
            removed = harness_root.parent / "removed-harness-worktree"
            for document in (before, after):
                document["provenance"]["harness"]["repository"] = str(removed)
                document["artifacts"]["benchmark_script"]["path"] = str(
                    removed / "scripts" / "benchmark-backend.py"
                )
            comparison = self.compare_with_live_provenance(before, after)
            self.assertEqual(
                comparison["mismatches"],
                [
                    "before.harness.repository_worktree",
                    "after.harness.repository_worktree",
                ],
            )

            harness_script = harness_root / "scripts" / "benchmark-backend.py"
            original = harness_script.read_bytes()
            try:
                harness_script.write_bytes(original + b"\n# post-collection mutation\n")
                comparison = self.compare_with_live_provenance(
                    live_before, live_after
                )
            finally:
                harness_script.write_bytes(original)
            self.assertEqual(comparison["status"], "unsupported")
            for cohort in ("before", "after"):
                self.assertIn(
                    f"{cohort}.harness.current_dirty", comparison["mismatches"]
                )
                self.assertIn(
                    f"{cohort}.harness.current_benchmark_script_sha256",
                    comparison["mismatches"],
                )

    def test_process_wrong_but_valid_measured_root_is_structured_unsupported(self) -> None:
        before, after = self.comparison_documents()
        before["provenance"]["build"]["best_effort_provenance"][
            "cmake_source_root_matches_recorded_source"
        ] = False
        self.assert_comparison_provenance_rejected(
            before,
            after,
            ["before.build.best_effort_provenance.cmake_source_root_matches_recorded_source"],
        )

    def test_comparison_rejects_unresolved_cleanliness(self) -> None:
        before, after = self.comparison_documents()
        before["provenance"]["measured_checkout"]["dirty"] = None
        before["provenance"]["runtime_reference"]["measured_production_paths_dirty"] = None
        before["provenance"]["harness"]["dirty"] = None
        self.assert_comparison_provenance_rejected(
            before,
            after,
            [
                "before.measured_checkout.dirty",
                "before.runtime_reference.measured_production_paths_dirty",
                "before.harness.dirty",
            ],
        )

    def test_comparison_rejects_helper_from_wrong_valid_source_root(self) -> None:
        before, after = self.comparison_documents()
        provenance = before["provenance"]
        helper_build = provenance["benchmark_helper_build"]
        helper_build["cmake_source_root"] = "/test/other-valid-checkout"
        helper_build["cmake_cache"] = self.process_artifact("/test/other-valid-build/CMakeCache.txt")
        helper_build["best_effort_provenance"]["cmake_source_root_matches_recorded_source"] = False
        before["artifacts"]["benchmark_helper"] = self.process_artifact("/test/other-valid-build/tests/helper")
        provenance["binary_build_binding"] = self.module.process_binary_build_binding(
            provenance["build"], helper_build
        )
        comparison = self.module.compare_process_documents(before, after)
        self.assertEqual(comparison["status"], "unsupported")
        self.assertEqual(comparison["reason_code"], "comparison_provenance_required")
        self.assertIn("before.benchmark_helper_build.cmake_source_root", comparison["mismatches"])
        self.assertIn(
            "before.benchmark_helper_build.best_effort_provenance.cmake_source_root_matches_recorded_source",
            comparison["mismatches"],
        )

    def test_comparison_rejects_helper_from_inconsistent_valid_cache(self) -> None:
        before, after = self.comparison_documents()
        provenance = before["provenance"]
        helper_build = provenance["benchmark_helper_build"]
        helper_build["cmake_cache"] = self.process_artifact("/test/other-valid-build/CMakeCache.txt")
        helper_build["generator"] = "Unix Makefiles"
        helper_build["recipe"]["generator"] = "Unix Makefiles"
        before["artifacts"]["benchmark_helper"] = self.process_artifact("/test/other-valid-build/tests/helper")
        provenance["binary_build_binding"] = self.module.process_binary_build_binding(
            provenance["build"], helper_build
        )
        comparison = self.module.compare_process_documents(before, after)
        self.assertEqual(comparison["status"], "unsupported")
        self.assertEqual(comparison["reason_code"], "comparison_provenance_required")
        self.assertIn(
            "before.binary_build_binding.recorded_configuration_equivalent",
            comparison["mismatches"],
        )

    def test_comparison_rejects_dirty_harness(self) -> None:
        before, after = self.comparison_documents()
        before["provenance"]["harness"]["dirty"] = True
        self.assert_comparison_provenance_rejected(before, after, ["before.harness.dirty"])

    def test_comparison_rejects_unresolved_harness_identity(self) -> None:
        before, after = self.comparison_documents()
        harness = before["provenance"]["harness"]
        harness.update({"repository": "unknown", "commit": "unknown", "tree": ""})
        self.assert_comparison_provenance_rejected(
            before,
            after,
            ["before.harness.repository", "before.harness.commit", "before.harness.tree"],
        )

    def test_comparison_rejects_smoke_measurements_on_either_side(self) -> None:
        for cohorts in (("before",), ("after",), ("before", "after")):
            with self.subTest(smoke=cohorts):
                before, after = self.comparison_documents()
                for name, document in (("before", before), ("after", after)):
                    if name in cohorts:
                        document["suite"] = "process-smoke"
                comparison = self.module.compare_process_documents(before, after)
                self.assertEqual(comparison["status"], "unsupported")
                self.assertEqual(comparison["reason_code"], "incomparable_cohorts")
                self.assertEqual(comparison["mismatches"], [f"{name}.suite" for name in cohorts])
                self.assertFalse(comparison["repeatable_claim"])

    def test_comparison_rejects_provenance_mismatch_and_same_authority(self) -> None:
        before, after = self.comparison_documents()
        after["provenance"]["host"]["boot_id_sha256"] = "b" * 64
        comparison = self.module.compare_process_documents(before, after)
        self.assertEqual(comparison["status"], "unsupported")
        self.assertEqual(comparison["reason_code"], "incomparable_cohorts")

        before, after = self.comparison_documents()
        result_id = "family_plugin_lifecycle"
        index = self.module.PROCESS_EXPECTED_RESULT_IDS.index(result_id)
        provenance = after["provenance"]
        provenance["family_authorities"]["authorities"]["plugin"] = "legacy_local"
        provenance["build"]["features"]["family_authorities"]["plugin"] = "legacy_local"
        provenance["benchmark_helper_build"]["features"]["family_authorities"]["plugin"] = "legacy_local"
        provenance["binary_build_binding"] = self.module.process_binary_build_binding(
            provenance["build"], provenance["benchmark_helper_build"]
        )
        after["capabilities"]["plugin_authority"] = "legacy_local"
        after["results"][index] = self.measured_process_result(result_id, "legacy_local", 130.0)
        provenance["family_sources"]["plugin"] = self.process_family_sources()["plugin"]
        comparison = self.module.compare_process_documents(before, after)
        self.assertEqual(comparison["status"], "unsupported")
        self.assertEqual(comparison["reason_code"], "authority_transition_required")
        self.assertFalse(comparison["repeatable_claim"])

    def test_comparison_binds_process_python_and_optional_provider_fixtures(self) -> None:
        for artifact_name in ("fake_process_child", "python"):
            with self.subTest(artifact=artifact_name):
                before, after = self.comparison_documents()
                after["artifacts"][artifact_name]["sha256"] = "f" * 64
                comparison = self.module.compare_process_documents(before, after)
                self.assertEqual(comparison["status"], "unsupported")
                self.assertEqual(comparison["reason_code"], "incomparable_cohorts")
                self.assertEqual(comparison["mismatches"], ["fixture_hashes"])

        before, after = self.comparison_documents()
        before["artifacts"]["fake_provider"] = self.process_artifact("/test/provider")
        after["artifacts"]["fake_provider"] = self.process_artifact("/test/provider")
        after["artifacts"]["fake_provider"]["sha256"] = "f" * 64
        comparison = self.module.compare_process_documents(before, after)
        self.assertEqual(comparison["status"], "unsupported")
        self.assertEqual(comparison["reason_code"], "incomparable_cohorts")
        self.assertEqual(comparison["mismatches"], ["fixture_hashes"])

    def test_comparison_allows_expected_ava_and_helper_artifact_differences(self) -> None:
        before, after = self.comparison_documents()
        after["artifacts"]["ava"]["sha256"] = "a" * 64
        after["artifacts"]["benchmark_helper"]["sha256"] = "b" * 64
        before = self.module.json.loads(self.module.json.dumps(before, sort_keys=True))
        after = self.module.json.loads(self.module.json.dumps(after, sort_keys=True))
        comparison = self.module.compare_process_documents(before, after)
        self.assertEqual(comparison["status"], "measured")

    def test_comparison_recomputes_stats_and_rejects_compatibility_change(self) -> None:
        before, after = self.comparison_documents()
        comparison = self.module.compare_process_documents(before, after)
        self.assertEqual(comparison["status"], "measured")
        self.assertFalse(comparison["gating"])
        self.assertFalse(comparison["faster_required"])
        measured_ids = [item["id"] for item in comparison["comparisons"] if item["status"] == "measured"]
        self.assertEqual(measured_ids, ["family_plugin_lifecycle"])

        result_id = "family_plugin_lifecycle"
        index = self.module.PROCESS_EXPECTED_RESULT_IDS.index(result_id)
        after["results"][index]["samples"][0]["checks"]["expected_response"] = False
        after["results"][index]["compatibility_checks"]["expected_response"] = False
        comparison = self.module.compare_process_documents(before, after)
        item = next(item for item in comparison["comparisons"] if item["id"] == result_id)
        self.assertEqual(item["reason_code"], "compatibility_mismatch")

    def test_comparison_rejects_multiple_or_unexpected_authority_transitions(self) -> None:
        before, after = self.comparison_documents()
        provenance = after["provenance"]
        provenance["family_authorities"]["authorities"]["mcp"] = "supervised"
        provenance["build"]["features"]["family_authorities"]["mcp"] = "supervised"
        provenance["benchmark_helper_build"]["features"]["family_authorities"]["mcp"] = "supervised"
        provenance["binary_build_binding"] = self.module.process_binary_build_binding(
            provenance["build"], provenance["benchmark_helper_build"]
        )
        after["capabilities"]["mcp_authority"] = "supervised"
        result_id = "family_mcp_lifecycle"
        index = self.module.PROCESS_EXPECTED_RESULT_IDS.index(result_id)
        after["results"][index] = self.measured_process_result(result_id, "supervised", 130.0)
        comparison = self.module.compare_process_documents(before, after)
        self.assertEqual(comparison["status"], "unsupported")
        self.assertEqual(comparison["reason_code"], "single_authority_transition_required")
        self.assertEqual(
            comparison["mismatches"],
            ["family_authorities.plugin", "family_authorities.mcp"],
        )

        before, after = self.comparison_documents()
        for document, authority in ((before, "supervised"), (after, "legacy_local")):
            provenance = document["provenance"]
            provenance["family_authorities"]["authorities"]["plugin"] = authority
            provenance["build"]["features"]["family_authorities"]["plugin"] = authority
            provenance["benchmark_helper_build"]["features"]["family_authorities"]["plugin"] = authority
            provenance["binary_build_binding"] = self.module.process_binary_build_binding(
                provenance["build"], provenance["benchmark_helper_build"]
            )
            document["capabilities"]["plugin_authority"] = authority
        plugin_index = self.module.PROCESS_EXPECTED_RESULT_IDS.index("family_plugin_lifecycle")
        before["results"][plugin_index] = self.measured_process_result(
            "family_plugin_lifecycle", "supervised", 100.0
        )
        after["results"][plugin_index] = self.measured_process_result(
            "family_plugin_lifecycle", "legacy_local", 130.0
        )
        comparison = self.module.compare_process_documents(before, after)
        self.assertEqual(comparison["status"], "unsupported")
        self.assertEqual(comparison["reason_code"], "unexpected_authority_transition")
        self.assertEqual(comparison["mismatches"], ["family_authorities.plugin"])

    def test_comparison_binds_source_authority_map_to_helper_capabilities(self) -> None:
        before, after = self.comparison_documents()
        before["capabilities"]["curl_authority"] = "legacy_local"
        comparison = self.module.compare_process_documents(before, after)
        self.assertEqual(comparison["status"], "unsupported")
        self.assertEqual(comparison["reason_code"], "authority_attribution_mismatch")
        self.assertEqual(comparison["mismatches"], ["before.family_authorities.curl.capability"])

    def test_comparison_rejects_wrong_authority_and_source_attribution(self) -> None:
        before, after = self.comparison_documents()
        plugin_index = self.module.PROCESS_EXPECTED_RESULT_IDS.index("family_plugin_lifecycle")
        after["results"][plugin_index] = self.measured_process_result(
            "family_plugin_lifecycle", "legacy_local", 130.0
        )
        comparison = self.module.compare_process_documents(before, after)
        self.assertEqual(comparison["status"], "unsupported")
        self.assertEqual(comparison["reason_code"], "authority_attribution_mismatch")
        self.assertEqual(comparison["mismatches"], ["after.family_authorities.plugin.result"])

        before, after = self.comparison_documents()
        curl_scope = after["provenance"]["family_sources"]["curl"]
        curl_scope["entries"][0]["object"] = "b" * 40
        self.refresh_source_scope_digest(curl_scope)
        comparison = self.module.compare_process_documents(before, after)
        self.assertEqual(comparison["status"], "unsupported")
        self.assertEqual(comparison["reason_code"], "family_source_attribution_mismatch")
        self.assertEqual(comparison["mismatches"], ["family_sources.curl"])

    def test_comparison_rejects_matching_false_compatibility(self) -> None:
        before, after = self.comparison_documents()
        result_id = "family_plugin_lifecycle"
        index = self.module.PROCESS_EXPECTED_RESULT_IDS.index(result_id)
        for document in (before, after):
            checks = document["results"][index]["samples"][0]["checks"]
            checks["protocol_compatible"] = False
            checks["expected_response"] = False
            document["results"][index]["compatibility_checks"] = {
                "protocol_compatible": False,
                "expected_response": False,
            }
        comparison = self.module.compare_process_documents(before, after)
        item = next(item for item in comparison["comparisons"] if item["id"] == result_id)
        self.assertEqual(item["status"], "unsupported")
        self.assertEqual(item["reason_code"], "compatibility_mismatch")

    def test_historical_v2_artifact_still_validates(self) -> None:
        repository = pathlib.Path(self.script).resolve().parents[1]
        artifact = repository / "docs" / "engineering" / "backend-performance-baseline-2026-08-30.json"
        if not artifact.is_file():
            self.skipTest("historical v2 artifact is not present on the instrumentation carrier")
        document = self.module.json.loads(artifact.read_text(encoding="utf-8"))
        self.module.validate_document(document)


# Partition from actual fixture dependencies rather than test-name order. Explicit
# unittest method selectors remain available for focused local reruns.
LIVE_GIT_TESTS = frozenset(
    name for name, method in BenchmarkHarnessTests.__dict__.items()
    if name.startswith("test_") and callable(method)
    and "live_plugin_comparison_documents" in method.__code__.co_names
)
OPTIONAL_ARTIFACT_TEST = "test_historical_v2_artifact_still_validates"


class BenchmarkTestLoader(unittest.TestLoader):
    """Discover exactly one benchmark family selected by process_tests.

    Process tests use the test_process_ or test_comparison_ prefix. All other
    methods belong to the original backend harness partition.
    """

    live_git_tests = False

    def __init__(self, process_tests: bool) -> None:
        super().__init__()
        self.process_tests = process_tests

    def getTestCaseNames(self, test_case_class: type[unittest.TestCase]) -> list[str]:
        names = super().getTestCaseNames(test_case_class)
        if self.live_git_tests:
            return [name for name in names if name in LIVE_GIT_TESTS]
        names = [name for name in names if name not in LIVE_GIT_TESTS and name != OPTIONAL_ARTIFACT_TEST]
        return [name for name in names if self.is_process_test(name) == self.process_tests]

    @staticmethod
    def is_process_test(name: str) -> bool:
        return name.startswith(("test_process_", "test_comparison_"))


def main() -> int:
    """Run either the backend or process benchmark self-test partition."""
    parser = argparse.ArgumentParser()
    parser.add_argument("--script", required=True)
    parser.add_argument("--process-tests", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--live-git-tests", action="store_true", help="run historical Git fixture cases only")
    arguments, remaining = parser.parse_known_args()
    BenchmarkHarnessTests.script = arguments.script
    BenchmarkTestLoader.live_git_tests = arguments.live_git_tests
    program = unittest.main(
        argv=[sys.argv[0], *remaining],
        exit=False,
        testLoader=BenchmarkTestLoader(arguments.process_tests),
    )
    return 1 if not program.result.wasSuccessful() else 77 if program.result.skipped else 0


if __name__ == "__main__":
    raise SystemExit(main())

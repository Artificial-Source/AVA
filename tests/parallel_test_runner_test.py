#!/usr/bin/env python3
"""Isolated wrapper contracts; each case has a private workspace and child owner.

The outer process keeps the workspace alive until benchmark-backend's Linux
subreaper has killed and reaped all descendants, including detached workers and
failures before a PID marker is consumed. No cleanup trusts PID-file values.
"""
from __future__ import annotations

import argparse
import importlib.util
import os
from pathlib import Path
import select
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import time
import unittest

from timeout_support import test_timeout


FAKE_WORKER = r'''#!/bin/bash
set -eu

publish_pid() {
    local marker=$1 event=$2
    # Publish atomically so the owner can check it even after an injected failure.
    printf '%s\n' "$BASHPID" > "$marker.tmp"
    mv -- "$marker.tmp" "$marker"
    printf '%s' "$event" 3<>"$FAKE_CTEST_EVENTS" >&3
}

if [[ ${1:-} == --fixture-descendant ]]; then
    trap '' TERM
    publish_pid "$FAKE_CTEST_DESCENDANT_READY" d
    exec sleep 60
fi
if [[ -n ${FAKE_CTEST_DESCENDANT_READY:-} ]]; then
    trap '' TERM
    setsid -- "$0" --fixture-descendant </dev/null >/dev/null 2>&1 &
fi
if [[ -n ${FAKE_CTEST_READY:-} ]]; then
    publish_pid "$FAKE_CTEST_READY" r
    # Opening the FIFO read/write keeps EOF from releasing the worker when
    # an injected failure makes the test process exit before its owner cleans up.
    read -r -t "$FAKE_CTEST_DEADLINE" -u 3 3<>"$FAKE_CTEST_RELEASE" || exit 9
fi
printf '%s\0' "$@" > "$FAKE_CTEST_ARGS"
exit "${FAKE_CTEST_EXIT_CODE:-0}"
'''


SIGNAL_CASE = "test_signal_retains_fail_closed_lock"
BLOCKED_CASES = {SIGNAL_CASE, "test_shared_build_tree_lock", "test_sigkill_preserves_lock_until_manual_recovery"}


def wait_for_process_exit(pid: int) -> None:
    deadline = time.monotonic() + test_timeout(5)
    while time.monotonic() < deadline:
        try:
            state = Path(f"/proc/{pid}/stat").read_text().split()[2]
        except (FileNotFoundError, ProcessLookupError):
            return
        if state == "Z":
            return
        time.sleep(0.01)
    raise AssertionError(f"worker {pid} did not exit")


class RunnerTests(unittest.TestCase):
    root: Path
    worker: Path
    script: Path
    build_script: Path
    injection: str = ""
    owned_run = None

    def setUp(self) -> None:
        self.build = self.root / "build"
        self.build.mkdir()
        (self.build / "CTestTestfile.cmake").write_text("# fake configured tree\n")
        (self.build / "CMakeCache.txt").write_text("# fake configured tree\n")
        self.invocation = self.root / "args"
        self.env = os.environ.copy()
        self.env.pop("CTEST_PARALLEL_LEVEL", None)
        self.env.pop("CMAKE_BUILD_PARALLEL_LEVEL", None)
        self.env.update(AVA_CTEST_COMMAND=str(self.worker), AVA_CMAKE_COMMAND=str(self.worker),
                        FAKE_CTEST_ARGS=str(self.invocation), FAKE_CTEST_DEADLINE=str(test_timeout(8)))

    def run_wrapper(self, *arguments: str, build: bool = False, environment=None):
        command = [str(self.build_script if build else self.script), "--build-dir", str(self.build), *arguments]
        environment = self.env if environment is None else environment
        if self.owned_run is not None:
            _, result = self.owned_run(command, self.root, environment, test_timeout(10))
            return result
        return subprocess.run(command, capture_output=True, text=True, check=False, timeout=test_timeout(10),
                              env=environment)

    def invocation_args(self):
        return [os.fsdecode(argument) for argument in self.invocation.read_bytes().split(b"\0")[:-1]]

    def test_explicit_test_jobs_and_filter(self):
        result = self.run_wrapper("--jobs", "7", "-R", "^ava_tests\\.lsp$")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("7 parallel jobs", result.stdout)
        self.assertEqual(self.invocation_args(), ["--test-dir", str(self.build), "--output-on-failure",
                         "--parallel", "7", "-R", "^ava_tests\\.lsp$"])

    def test_inherited_test_jobs(self):
        report = str(self.root / "results file.xml")
        result = self.run_wrapper("--output-junit", report, environment={**self.env, "CTEST_PARALLEL_LEVEL": "3"})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.invocation_args(), ["--test-dir", str(self.build), "--output-on-failure",
                         "--parallel", "3", "--output-junit", report])

    def test_worker_failure_propagates_and_releases_lock(self):
        for build in (False, True):
            with self.subTest(build=build):
                failed = self.run_wrapper("--jobs", "2", build=build,
                                          environment={**self.env, "FAKE_CTEST_EXIT_CODE": "37"})
                self.assertEqual(failed.returncode, 37, failed.stderr)
                self.assertEqual(self.invocation_args()[-2:], ["--parallel", "2"])

                # A different job count proves a fresh worker ran on the same tree.
                recovered = self.run_wrapper("--jobs", "3", build=build)
                self.assertEqual(recovered.returncode, 0, recovered.stderr)
                self.assertEqual(self.invocation_args()[-2:], ["--parallel", "3"])

    def test_invalid_parallelism(self):
        for build in (False, True):
            with self.subTest(build=build):
                result = self.run_wrapper("--jobs", "0", build=build)
                self.assertEqual(result.returncode, 2)
                self.assertIn("positive integer", result.stderr)
                self.assertFalse(self.invocation.exists())

    def test_rejected_ctest_modes(self):
        other = self.root / "other"
        other.mkdir()
        (other / "CTestTestfile.cmake").write_text("# other configured tree\n")
        for arguments, diagnostic in (
            (("--", "--test-dir", str(other)), "post-boundary"),
            (("--build-and-test", str(self.root / "source"), str(other)), "unsupported"),
            (("--collect-instrumentation", str(other)), "instrumentation modes"),
        ):
            with self.subTest(arguments=arguments):
                result = self.run_wrapper(*arguments)
                self.assertEqual(result.returncode, 2)
                self.assertIn(diagnostic, result.stderr)
                self.assertFalse(self.invocation.exists())

    def test_explicit_build_jobs_and_target(self):
        result = self.run_wrapper("--jobs", "6", "--target", "ava_tests", build=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("6 parallel jobs", result.stdout)
        self.assertEqual(self.invocation_args(), ["--build", str(self.build), "--parallel", "6", "--target", "ava_tests"])

    def test_inherited_build_jobs(self):
        result = self.run_wrapper("--verbose", build=True, environment={**self.env, "CMAKE_BUILD_PARALLEL_LEVEL": "4"})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.invocation_args()[2:4], ["--parallel", "4"])

    def test_native_build_delimiter(self):
        result = self.run_wrapper("--jobs", "5", "--", "-n", build=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.invocation_args(), ["--build", str(self.build), "--parallel", "5", "--", "-n"])

    def open_fifo(self, name):
        path = self.root / name
        os.mkfifo(path, 0o600)
        fd = os.open(path, os.O_RDWR | os.O_NONBLOCK)
        self.addCleanup(os.close, fd)
        return path, fd

    def wait_for_worker(self, process, marker, event):
        deadline = time.monotonic() + test_timeout(5)
        while event not in self.worker_events:
            remaining = deadline - time.monotonic()
            if remaining <= 0 or not select.select([self.events_fd], [], [], remaining)[0]:
                raise AssertionError(f"worker did not publish {marker}; wrapper status={process.poll()}")
            self.worker_events.add(os.read(self.events_fd, 1))

    def start_blocked(self, detached=False):
        events, self.events_fd = self.open_fifo("events")
        release, self.release_fd = self.open_fifo("release")
        self.worker_events = set()
        env = {**self.env, "FAKE_CTEST_READY": str(self.root / "ready"),
               "FAKE_CTEST_EVENTS": str(events), "FAKE_CTEST_RELEASE": str(release)}
        if detached:
            env.update(FAKE_CTEST_DESCENDANT_READY=str(self.root / "descendant"))
        # The enclosing child owner, not teardown PID files, owns every worker.
        process = subprocess.Popen([str(self.script), "--build-dir", str(self.build), "--jobs", "2"],
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                   text=True, env=env, start_new_session=True)
        if self.injection == "spawn":
            raise AssertionError("injected failure: spawn")
        self.wait_for_worker(process, "ready", b"r")
        if self.injection == "ready":
            raise AssertionError("injected failure: ready")
        return process

    def test_shared_build_tree_lock(self):
        first = self.start_blocked()
        result = self.run_wrapper("--jobs", "2")
        self.assertEqual(result.returncode, 2)
        self.assertIn("already owns build tree", result.stderr)
        result = self.run_wrapper("--jobs", "2", build=True)
        self.assertEqual(result.returncode, 2)
        self.assertIn("already owns build tree", result.stderr)
        os.write(self.release_fd, b"release\n")
        stdout, stderr = first.communicate(timeout=test_timeout(10))
        self.assertEqual(first.returncode, 0, stdout + stderr)

    def test_signal_retains_fail_closed_lock(self):
        process = self.start_blocked(detached=True)
        self.wait_for_worker(process, "descendant", b"d")
        if self.injection == "descendant":
            raise AssertionError("injected failure: descendant")
        os.killpg(process.pid, signal.SIGTERM)
        result = self.run_wrapper("--jobs", "2", build=True)
        self.assertEqual(result.returncode, 2)
        self.assertIn("another AVA build or test run", result.stderr)
        os.killpg(process.pid, signal.SIGTERM)
        stdout, stderr = process.communicate(timeout=test_timeout(10))
        self.assertIn(process.returncode, (-15, 143), stdout + stderr)
        result = self.run_wrapper("--jobs", "2")
        self.assertEqual(result.returncode, 2)
        self.assertIn("stale AVA build-tree lock", result.stderr)
        # Recovery is tested after the enclosing owner has reaped the detached
        # fixture, in its own subsequent invocation below.

    def test_sigkill_preserves_lock_until_manual_recovery(self):
        process = self.start_blocked()
        worker_pid = int((self.root / "ready").read_text())
        process.kill()
        process.wait(timeout=test_timeout(5))
        result = self.run_wrapper("--jobs", "2", build=True)
        self.assertEqual(result.returncode, 2)
        self.assertIn("stale AVA build-tree lock", result.stderr)
        os.write(self.release_fd, b"release\n")
        wait_for_process_exit(worker_pid)
        shutil.rmtree(self.build / ".ava-build-tree.lock.d")
        result = self.run_wrapper("--jobs", "2")
        self.assertEqual(result.returncode, 0, result.stderr)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--script", type=Path, required=True)
    parser.add_argument("--build-script", type=Path, required=True)
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--case")
    parser.add_argument("--inject", default="")
    parser.add_argument("--owned-worker", type=Path, help=argparse.SUPPRESS)
    args = parser.parse_args()
    if not sys.platform.startswith("linux"):
        print("skipping runner ownership tests: Linux procfs is required")
        return 77
    RunnerTests.script = args.script.resolve(strict=True)
    RunnerTests.build_script = args.build_script.resolve(strict=True)

    def make_case(name, root, worker, injection, owned_run=None):
        test = RunnerTests(name)
        test.root = root
        test.worker = worker
        test.injection = injection
        test.owned_run = owned_run
        return test

    if args.owned_worker is not None:
        test = make_case(args.case, args.root.absolute(), args.owned_worker, args.inject)
        result = unittest.TextTestRunner(verbosity=2).run(test)
        return 0 if result.wasSuccessful() else 1

    parent = args.root.absolute()
    parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    status = parent.lstat()
    if stat.S_ISLNK(status.st_mode) or not stat.S_ISDIR(status.st_mode):
        raise RuntimeError(f"test root must be a real directory: {parent}")
    spec = importlib.util.spec_from_file_location("ava_benchmark_owner", args.script.parent / "benchmark-backend.py")
    owner = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(owner)

    def run_blocked_case(name, injection, root, worker):
        command = [sys.executable, str(Path(__file__).resolve()), "--script", str(RunnerTests.script),
                   "--build-script", str(RunnerTests.build_script), "--root", str(root), "--case", name,
                   "--owned-worker", str(worker), "--inject", injection]
        _, result = owner.run_process(command, root, os.environ.copy(), test_timeout(20))
        if injection:
            if result.returncode == 0 or f"injected failure: {injection}" not in result.stderr:
                raise AssertionError(result.stdout + result.stderr)
        elif result.returncode != 0:
            raise AssertionError(result.stdout + result.stderr)
        for marker in (root / "ready", root / "descendant"):
            if marker.exists():
                pid = int(marker.read_text())
                try:
                    os.kill(pid, 0)
                except ProcessLookupError:
                    pass
                else:
                    raise AssertionError(f"owned worker {pid} survived case {name}/{injection}")
        if name == SIGNAL_CASE and not injection:
            shutil.rmtree(root / "build" / ".ava-build-tree.lock.d")
            environment = {**os.environ, "AVA_CTEST_COMMAND": str(worker), "FAKE_CTEST_ARGS": str(root / "recovered")}
            _, recovered = owner.run_process(
                [str(RunnerTests.script), "--build-dir", str(root / "build"), "--jobs", "2"],
                root, environment, test_timeout(10),
            )
            if recovered.returncode != 0:
                raise AssertionError(f"manual lock recovery failed: {recovered.stderr}")

    def run_case(name, injection, workspace, worker):
        with tempfile.TemporaryDirectory(prefix="case.", dir=workspace) as temporary:
            root = Path(temporary)
            if name in BLOCKED_CASES:
                run_blocked_case(name, injection, root, worker)
            else:
                # For a synchronous wrapper, put the real command directly
                # under a fresh subreaper, without a second Python driver.
                test = make_case(name, root, worker, injection, owner.run_process)
                result = unittest.TestResult()
                test.run(result)
                if not result.wasSuccessful():
                    raise AssertionError("\n".join(message for _, message in result.failures + result.errors))
        if root.exists():
            raise AssertionError(f"case workspace survived cleanup: {root}")

    if args.case:
        cases = [(args.case, args.inject)]
    else:
        cases = [(name, "") for name in unittest.defaultTestLoader.getTestCaseNames(RunnerTests)]
        cases.extend((SIGNAL_CASE, boundary) for boundary in ("spawn", "ready", "descendant"))
    # Reuse only the read-only fake executable and the owner's compiled program.
    with tempfile.TemporaryDirectory(prefix="ava-parallel-runner-test.", dir=parent) as workspace, \
         owner._suite_workspace("ava-runner-owner-"):
        worker = Path(workspace) / "worker"
        worker.write_text(FAKE_WORKER)
        worker.chmod(0o500)
        suite = unittest.TestSuite(
            unittest.FunctionTestCase(lambda n=name, i=injection: run_case(n, i, workspace, worker),
                                      description=f"{name}/{injection or 'normal'}")
            for name, injection in cases
        )
        return 0 if unittest.TextTestRunner(verbosity=2).run(suite).wasSuccessful() else 1


if __name__ == "__main__":
    raise SystemExit(main())

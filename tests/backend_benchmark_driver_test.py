#!/usr/bin/env python3
"""Fast regressions for benchmark self-test grouping and fixture Git isolation."""

from __future__ import annotations

import concurrent.futures
import contextlib
import hashlib
import io
import json
import multiprocessing
import os
import pathlib
import re
import runpy
import signal
import stat
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

TESTS_DIR = pathlib.Path(__file__).resolve().parent
CTEST = os.environ.get("AVA_TEST_CTEST", "ctest")
CMAKE = os.environ.get("AVA_TEST_CMAKE", "cmake")
REPO_ROOT = TESTS_DIR.parent
HARNESS_PATH = TESTS_DIR / "backend_benchmark_test.py"
SCRIPT_PATH = REPO_ROOT / "scripts" / "benchmark-backend.py"

if str(TESTS_DIR) not in sys.path:
    sys.path.insert(0, str(TESTS_DIR))

import backend_benchmark_test as harness  # noqa: E402
from timeout_support import test_timeout


def discovered_method_names() -> list[str]:
    return [
        name
        for name, value in harness.BenchmarkHarnessTests.__dict__.items()
        if name.startswith("test_") and callable(value)
    ]


def iter_suite_tests(suite):
    for item in suite:
        if isinstance(item, unittest.TestSuite):
            yield from iter_suite_tests(item)
        else:
            yield item


def suite_case_names(suite) -> set[str]:
    return {test.id().rsplit(".", 1)[-1] for test in iter_suite_tests(suite)}


def expected_general_method_names() -> frozenset[str]:
    names = discovered_method_names()
    return frozenset(names[:13])


def ran_count(completed: subprocess.CompletedProcess[str]) -> int | None:
    match = re.search(r"Ran (\d+) tests?", f"{completed.stderr}\n{completed.stdout}")
    return int(match.group(1)) if match else None


def write_executable(path: pathlib.Path, body: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(body, encoding="utf-8")
    path.chmod(0o755)


def write_canary(path: pathlib.Path, marker: pathlib.Path, code: int = 42) -> None:
    write_executable(
        path,
        "#!/bin/sh\n"
        f"printf 'executed\\n' > '{marker}'\n"
        f"exit {code}\n",
    )


def _run_live_group(names, seed, revisions, commits):
    # Each job gets a fresh class and validator even in a reused process.
    # Only the parent's private object store and immutable commit data are reused.
    class ComparisonCase(harness.BenchmarkHarnessTests):
        script = SCRIPT_PATH
        _comparison_seed = seed
        _comparison_commits = commits
        _live_revisions = revisions

        def test_live_comparison_reuses_private_seed_but_isolates_worktrees(self) -> None:
            """Two provenance fixtures share only private Git objects, not writable worktrees."""
            required_paths = (
                *self.module.PROCESS_PRODUCTION_SOURCE_PATHS,
                ".gitmodules",
                "scripts/benchmark-backend.py",
            )
            source_path = "src/ava/tools/bash_tool.cpp"
            source_original = (REPO_ROOT / source_path).read_bytes()
            commands = []
            run_git = harness.run_fixture_git

            def record_success(*args, **kwargs):
                result = run_git(*args, **kwargs)
                commands.append(args)
                return result

            with mock.patch.object(harness, "run_fixture_git", record_success):
                roots = []
                for first in (True, False):
                    with self.live_plugin_comparison_documents() as documents:
                        roots.append(documents[2])
                        self.assertEqual(roots[-1].parent.parent, self._comparison_seed.parent.parent)
                        self.assertEqual(roots[-1].parent.stat().st_mode & 0o777, 0o700)
                        self.assertTrue(roots[-1].parent.name.startswith("ava-bench-test-"))
                        self.assertTrue(documents[2].exists())
                        self.assertTrue(documents[3].exists())
                        self.assertTrue(documents[4].exists())
                        for worktree in documents[2:]:
                            for path in required_paths:
                                self.assertTrue((worktree / path).exists(), path)
                            for omitted in ("apps", "docs"):
                                self.assertFalse((worktree / omitted).exists(), omitted)
                            if first:
                                # Read HEAD directly rather than building a
                                # second disposable index for this assertion.
                                tree = run_git(worktree, "ls-tree", "-r", "-z", "HEAD", "--", *required_paths)
                                for entry in tree.rstrip("\0").split("\0"):
                                    metadata, name = entry.split("\t", 1)
                                    git_mode, _, object_id = metadata.split()
                                    path = worktree / name
                                    mode = path.lstat().st_mode
                                    if git_mode == "160000":
                                        self.assertTrue(stat.S_ISDIR(mode), path)
                                        continue
                                    self.assertIn(git_mode, ("100644", "100755"), path)
                                    self.assertTrue(stat.S_ISREG(mode), path)
                                    self.assertEqual(bool(mode & stat.S_IXUSR), git_mode == "100755", path)
                                    content = path.read_bytes()
                                    blob = b"blob " + str(len(content)).encode("ascii") + b"\0" + content
                                    self.assertEqual(hashlib.sha1(blob).hexdigest(), object_id, path)
                        comparison = self.compare_with_live_provenance(*documents[:2])
                        self.assertEqual(comparison["status"], "measured")

                        alternates = roots[-1].parent / "repository/.git/objects/info/alternates"
                        self.assertEqual(
                            alternates.read_text(encoding="utf-8").splitlines(),
                            [str(self._comparison_seed / ".git/objects")],
                        )
                        changed = documents[2] / source_path
                        if first:
                            # Leave this dirty until cleanup. The second fixture
                            # must pass independent live qualification unchanged.
                            original = changed.read_bytes()
                            changed.write_bytes(original + b"\nprivate fixture mutation\n")
                            comparison = self.compare_with_live_provenance(*documents[:2])
                            self.assertEqual(comparison["status"], "unsupported")
                            self.assertEqual(comparison["reason_code"], "comparison_provenance_required")
                            for mismatch in (
                                "before.measured_checkout.current_dirty",
                                "before.runtime_reference.current_production_path_equality",
                                "before.runtime_reference.current_production_paths_dirty",
                            ):
                                self.assertIn(mismatch, comparison["mismatches"])
                            self.assertEqual((REPO_ROOT / source_path).read_bytes(), source_original)
                            self.assertEqual(
                                self.module._git_blob_at_path(
                                    self._comparison_seed,
                                    documents[0]["provenance"]["measured_checkout"]["commit"],
                                    source_path,
                                )[1],
                                original,
                            )
                            # These edits must not leak into the second
                            # comparison's recorded commit identities either.
                            provenance = documents[0]["provenance"]
                            provenance["family_sources"]["plugin"]["entries"].clear()
                            provenance["shared_process_source"]["entries"].clear()
                            provenance["family_authorities"]["authorities"].clear()
                        else:
                            self.assertEqual(changed.read_bytes(), original)
                    self.assertFalse(roots[-1].exists())
                    self.assertFalse(roots[-1].parent.exists())

                worktree_adds = [args for args in commands if args[1:3] == ("worktree", "add")]
                self.assertEqual(len(worktree_adds), 6)
                self.assertTrue(all("--no-checkout" in args for args in worktree_adds))
                clones = [args for args in commands if args[1:2] == ("clone",)]
                self.assertEqual(len(clones), 2)
                self.assertTrue(all("--shared" in args for args in clones))
                self.assertNotEqual(roots[0], roots[1])

    stream = io.StringIO()
    cases = unittest.TestSuite(ComparisonCase(name) for name in names)
    result = unittest.TextTestRunner(stream=stream, verbosity=2).run(cases)
    return result.testsRun, result.wasSuccessful(), len(result.skipped), stream.getvalue()


def live_git_suite() -> unittest.TestSuite:
    class FixtureCase(harness.BenchmarkHarnessTests):
        script = SCRIPT_PATH

        def test_private_seed_is_standalone(self) -> None:
            # Registered first so this assertion runs after all workers join
            # and the class-owned temporary repository has been removed.
            seed = None

            def verify_seed_removed():
                if seed is not None:
                    self.assertFalse(seed.parent.exists())

            self.addClassCleanup(verify_seed_removed)
            clones = []
            run_git = harness.run_fixture_git

            def record_clone(*args, **kwargs):
                result = run_git(*args, **kwargs)
                if args[1] == "clone":
                    clones.append(args)
                return result

            with mock.patch.object(harness, "run_fixture_git", record_clone):
                seed = self.comparison_fixture_seed(REPO_ROOT)
            self.assertEqual(len(clones), 1)
            self.assertNotIn("--shared", clones[0])
            self.assertIn("--no-checkout", clones[0])
            if "--no-local" not in clones[0]:
                self.assertIn("--no-hardlinks", clones[0])
                self.assertIn("--dissociate", clones[0])
            self.assertTrue(seed.exists())
            if seed.parent.parent != pathlib.Path("/tmp"):
                self.assertEqual(os.environ.get("AVA_TEST_GIT_TMPFS"), "1")
                self.assertEqual(seed.parent.parent, pathlib.Path("/dev/shm"))
            self.assertEqual(seed.parent.stat().st_mode & 0o777, 0o700)
            self.assertTrue(seed.parent.name.startswith("ava-bench-comparison-seed-"))
            objects = seed / ".git/objects"
            self.assertFalse((objects / "info/alternates").exists())
            for directory, _, files in os.walk(objects):
                for name in files:
                    path = os.path.join(directory, name)
                    self.assertEqual(os.stat(path).st_nlink, 1, path)

        def test_live_comparisons(self) -> None:
            seed = self.comparison_fixture_seed(REPO_ROOT)
            revisions = harness.live_comparison_revisions(REPO_ROOT)
            # Both pinned commits use separate temporary indexes. Join the
            # background read before restoring the isolated Git environment.
            with (
                mock.patch.dict(os.environ, harness.fixture_git_environment(), clear=True),
                mock.patch.object(tempfile, "tempdir", str(seed.parent)),
                concurrent.futures.ThreadPoolExecutor(max_workers=1) as reader,
            ):
                after = reader.submit(self._comparison_commit_json, harness.LIVE_AFTER_COMMIT)
                self._comparison_commit_json(harness.LIVE_BEFORE_COMMIT)
                after.result()
            loader = harness.BenchmarkTestLoader(True)
            loader.live_git_tests = True
            names = loader.getTestCaseNames(harness.BenchmarkHarnessTests)
            self.assertTrue(names)

            # Start the two-fixture isolation check first. With more than one
            # worker, queue each comparison separately so no worker owns a backlog.
            names.insert(0, "test_live_comparison_reuses_private_seed_but_isolates_worktrees")
            cores = len(os.sched_getaffinity(0)) if hasattr(os, "sched_getaffinity") else os.cpu_count() or 1
            workers = min(4, len(names), cores)
            groups = [names] if workers == 1 else [[name] for name in names]

            # Don't inherit mutable test patches, cleanup callbacks or open
            # descriptors from the seed owner. Join before class cleanup.
            with concurrent.futures.ProcessPoolExecutor(
                max_workers=workers, mp_context=multiprocessing.get_context("spawn")
            ) as pool:
                jobs = [
                    pool.submit(_run_live_group, group, seed, revisions, self._comparison_commits)
                    for group in groups
                ]
                for group, job in zip(groups, jobs, strict=True):
                    with self.subTest(cases=group):
                        count, passed, skipped, output = job.result()
                        sys.stderr.write(output)
                        self.assertEqual(count, len(group), output)
                        self.assertTrue(passed, output)
                        self.assertEqual(skipped, 0, output)

    return unittest.TestSuite((
        FixtureCase("test_private_seed_is_standalone"),
        FixtureCase("test_live_comparisons"),
    ))


class BenchmarkDriverTests(unittest.TestCase):
    def test_benchmark_temporary_directory_is_named_and_removed_on_failure(self) -> None:
        """An exceptional fixture exit removes only its owned /tmp/ava-* root."""
        with self.assertRaisesRegex(RuntimeError, "fixture failure"):
            with harness.benchmark_temporary_directory() as temporary:
                root = pathlib.Path(temporary)
                self.assertEqual(root.parent, pathlib.Path("/tmp"))
                self.assertTrue(root.name.startswith("ava-bench-test-"))
                (root / "fixture").write_text("test", encoding="utf-8")
                raise RuntimeError("fixture failure")
        self.assertFalse(root.exists())

    def test_comparison_seed_detaches_from_linked_checkout_with_alternates(self) -> None:
        class FixtureCase(harness.BenchmarkHarnessTests):
            pass

        self.addCleanup(FixtureCase.doClassCleanups)
        git = harness.run_fixture_git
        with harness.benchmark_temporary_directory() as temporary:
            root = pathlib.Path(temporary)
            original = root / "original"
            shared = root / "shared"
            linked = root / "linked"
            git(root, "init", str(original))
            (original / "README").write_text("committed\n", encoding="utf-8")
            git(original, "add", "README")
            git(original, "commit", "-m", "fixture")
            git(root, "clone", "--shared", str(original), str(shared))
            git(shared, "worktree", "add", "--detach", str(linked), "HEAD")
            (linked / "untracked").write_text("private\n", encoding="utf-8")
            seed = FixtureCase.comparison_fixture_seed(linked)
            self.assertFalse((seed / "untracked").exists())
            self.assertFalse((seed / ".git/objects/info/alternates").exists())

        # Both the worktree and its two upstream object stores are gone.
        self.assertEqual(git(seed, "show", "HEAD:README"), "committed")

    def test_comparison_seed_detaches_from_symlinked_objects(self) -> None:
        git = harness.run_fixture_git
        for layout in ("objects directory", "loose object"):
            with self.subTest(layout=layout):
                class FixtureCase(harness.BenchmarkHarnessTests):
                    pass

                self.addCleanup(FixtureCase.doClassCleanups)
                with harness.benchmark_temporary_directory() as temporary:
                    root = pathlib.Path(temporary)
                    original = root / "original"
                    linked = root / "linked"
                    git(root, "init", str(original))
                    (original / "README").write_text("committed\n", encoding="utf-8")
                    git(original, "add", "README")
                    git(original, "commit", "-m", "fixture")
                    git(original, "worktree", "add", "--detach", str(linked), "HEAD")
                    link = original / ".git/objects"
                    if layout == "loose object":
                        blob = git(original, "rev-parse", "HEAD:README")
                        link = link / blob[:2] / blob[2:]
                    target = link.rename(root / "store")
                    link.symlink_to(target)
                    seed = FixtureCase.comparison_fixture_seed(linked)
                    self.assertFalse((seed / ".git/objects/info/alternates").exists())

                self.assertEqual(git(seed, "show", "HEAD:README"), "committed")

    def load_group(
        self,
        process_tests: bool,
        patterns: list[str] | None = None,
        selector: str | None = None,
        live_git_tests: bool = False,
    ):
        loader = harness.BenchmarkTestLoader(process_tests)
        loader.live_git_tests = live_git_tests
        if patterns is not None:
            loader.testNamePatterns = patterns
        if selector is not None:
            return loader.loadTestsFromName(selector, harness)
        return loader.loadTestsFromModule(harness)

    def run_harness(self, *args: str, script: pathlib.Path | str | None = None, timeout: int = 10):
        command = [
            sys.executable,
            str(HARNESS_PATH),
            "--script",
            str(script if script is not None else "/nonexistent-ava-benchmark-script"),
            *args,
        ]
        environment = os.environ.copy()
        environment["PYTHONDONTWRITEBYTECODE"] = "1"
        return subprocess.run(
            command,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=test_timeout(timeout),
            env=environment,
            check=False,
        )

    def assert_harness_selection(self, *args: str, expected_test: str | None = None) -> None:
        # Run a fresh __main__ module for each selector without starting a
        # separate interpreter. The subprocess checks below also verify OS exits.
        script = SCRIPT_PATH if expected_test else "/nonexistent-ava-benchmark-script"
        argv = [str(HARNESS_PATH), "--script", str(script), *args]
        output = io.StringIO()
        with (
            mock.patch.object(sys, "argv", argv),
            contextlib.redirect_stdout(output),
            contextlib.redirect_stderr(output),
            self.assertRaises(SystemExit) as exited,
        ):
            runpy.run_path(str(HARNESS_PATH), run_name="__main__")
        report = output.getvalue()
        self.assertEqual(exited.exception.code, 0, report)
        self.assertIn("Ran 1 test " if expected_test else "Ran 0 tests ", report)
        if expected_test:
            self.assertIn(expected_test, report)

    def test_loader_classification_matches_fixture_dependencies(self) -> None:
        names = frozenset(discovered_method_names())
        self.assertTrue(harness.LIVE_GIT_TESTS)
        self.assertLess(harness.LIVE_GIT_TESTS, names)
        self.assertTrue(all(harness.BenchmarkTestLoader.is_process_test(name) for name in harness.LIVE_GIT_TESTS))
        self.assertTrue(expected_general_method_names().isdisjoint(harness.LIVE_GIT_TESTS))

    # Inspect effective CTest registration, not source spelling, to keep ordinary
    # process and smoke suites parallel while preserving real fixture isolation.
    # Standalone runs without a configured build skip this registration check.
    def test_ctest_entries_preserve_scheduling_contract(self) -> None:
        build = os.environ.get("AVA_TEST_BUILD_DIR")
        if build is None:
            self.skipTest("effective registration checks require AVA_TEST_BUILD_DIR")
        completed = subprocess.run(
            [CTEST, "--test-dir", build, "--show-only=json-v1"],
            check=True, capture_output=True, text=True, timeout=test_timeout(15),
        )
        tests = {
            test["name"]: {prop["name"]: prop["value"] for prop in test["properties"]}
            for test in json.loads(completed.stdout)["tests"]
        }

        # CTest omits PROCESSORS when the named test uses its default single slot.
        def assert_default_processors(name: str) -> None:
            self.assertEqual(tests[name].get("PROCESSORS", 1), 1, name)

        for name, properties in tests.items():
            self.assertNotIn("ava_process_load", properties.get("RESOURCE_LOCK", []), name)
            self.assertNotIn("RUN_SERIAL", properties, name)
            # Even a small explicit priority can override a faster measured time.
            self.assertNotIn("COST", properties, name)
            if name.startswith("ava_tests."):
                self.assertEqual(properties["SKIP_RETURN_CODE"], 77, name)

        for name in ("ava_benchmark.harness_self_test", "ava_benchmark.process_harness_self_test", "ava_tests.benchmark_driver"):
            properties = tests[name]
            self.assertGreater(properties["TIMEOUT"], 0, name)
            self.assertTrue({"benchmark", "offline", "self-test"} <= set(properties["LABELS"]), name)
        for name in tests:
            if name.startswith("ava_benchmark."):
                assert_default_processors(name)
        live = tests["ava_benchmark.live_git_self_test"]
        self.assertGreaterEqual(live["TIMEOUT"], 120)
        for name in ("ava_benchmark.smoke", "ava_benchmark.process_smoke", "ava_benchmark.live_git_self_test",
                     "ava_benchmark.process_harness_self_test"):
            self.assertNotIn("RESOURCE_LOCK", tests[name], name)

        independent_process_suites = (
            "ava_tests.process_gate",
            "ava_tests.process_supervisor",
            "ava_tests.curl_transport_process",
            "ava_tests.plugin_runner_process",
            "ava_tests.clipboard_image_process",
            "ava_tests.tools",
            "ava_tests.plugin",
            "ava_tests.mcp",
            "ava_tests.lsp",
            "ava_tests.app_rpc",
            "ava_tests.acp",
            "ava_cli.headless_rpc_bash_process_cleanup",
        )
        for name in (*independent_process_suites, "ava_build.parallel_test_runner", "ava_tests.benchmark_driver"):
            assert_default_processors(name)
            self.assertNotIn("RESOURCE_LOCK", tests[name], name)

        assert_default_processors("ava_cli.headless_parallel_read_search_tools")
        for name in ("ava_release.package_linux", "ava_release.package_timeout_cleanup"):
            if name in tests:
                assert_default_processors(name)
                self.assertNotIn("RESOURCE_LOCK", tests[name], name)

    def test_parallel_order_uses_latest_success_across_filtered_runs(self) -> None:
        # Seed old measurements instead of sleeping or depending on filesystem speed.
        # Only "changed" should get a new duration in the filtered run.
        with tempfile.TemporaryDirectory() as temporary:
            root = pathlib.Path(temporary)
            history = root / "Testing/Temporary/CTestCostData.txt"
            history.parent.mkdir(parents=True)
            previous = (
                "ava_tests.changed 100 99\nava_tests.held 4 20\nava_tests.skipped 1 40\n"
                "ava_tests.failed 2 3\n---\nava_tests.failed\n"
            )
            history.write_text(previous, encoding="utf-8")
            hook = root / "CTestCustom.cmake"
            template = (TESTS_DIR / "test_cost_history.cmake").read_text(encoding="utf-8")
            hook.write_text(template.replace("@CMAKE_COMMAND@", CMAKE), encoding="utf-8")
            (root / "CTestTestfile.cmake").write_text(
                'add_test(ava_tests.new /bin/true)\n'
                'add_test(ava_tests.failed /bin/false)\n'
                'add_test(ava_tests.changed /bin/true)\n'
                'add_test(ava_tests.held /bin/true)\n'
                'add_test(ava_tests.skipped /bin/sh -c "exit 77")\n'
                'set_tests_properties(ava_tests.skipped PROPERTIES SKIP_RETURN_CODE 77)\n',
                encoding="utf-8",
            )

            def starts(*args: str, failure: bool = False) -> list[str]:
                result = subprocess.run(
                    [CTEST, "--test-dir", temporary, "-j", "2", "--no-tests=error", *args],
                    capture_output=True, text=True, timeout=test_timeout(15),
                )
                self.assertEqual(result.returncode != 0, failure, result.stdout + result.stderr)
                return re.findall(r"Start\s+\d+: ava_tests\.(\w+)", result.stdout)

            for listing in ("-N", "--show-only=json-v1"):
                self.assertEqual(starts(listing), [])
                self.assertEqual(history.read_text(encoding="utf-8"), previous)

            # Configure an existing tree, then let plain CTest maintain its own file.
            subprocess.run([CMAKE, "-P", str(hook)], check=True, timeout=test_timeout(15))
            self.assertEqual(starts("-R", "failed|changed|skipped", failure=True), ["failed", "changed", "skipped"])
            updated = history.read_text(encoding="utf-8")
            self.assertIn("ava_tests.failed 0 3\n", updated)
            # A configure-only reset would let successful runs accumulate again.
            self.assertIn("ava_tests.changed 0 ", updated)
            self.assertEqual(starts(failure=True), ["failed", "skipped", "held", "changed", "new"])

    def test_loader_groups_are_disjoint_and_complete(self) -> None:
        names = frozenset(discovered_method_names())
        expected_general = expected_general_method_names()
        general = suite_case_names(self.load_group(False))
        process = suite_case_names(self.load_group(True))
        live = suite_case_names(self.load_group(True, live_git_tests=True))
        optional = {harness.OPTIONAL_ARTIFACT_TEST}
        self.assertEqual(general, expected_general)
        self.assertEqual(live, harness.LIVE_GIT_TESTS)
        self.assertEqual(process, names - general - live - optional)
        self.assertFalse(general & process or live & process or live & general)
        self.assertEqual(general | process | live | optional, names)

    def test_k_filter_stays_inside_selected_group(self) -> None:
        general_k = suite_case_names(self.load_group(False, ["*statistics_use_nearest*"]))
        process_k = suite_case_names(self.load_group(True, ["*statistics_use_nearest*"]))
        self.assertEqual(general_k, {"test_statistics_use_nearest_rank_p95"})
        self.assertEqual(process_k, set())

        process_schema = suite_case_names(
            self.load_group(True, ["*process_schema_preserves_order*"])
        )
        general_schema = suite_case_names(
            self.load_group(False, ["*process_schema_preserves_order*"])
        )
        self.assertEqual(
            process_schema,
            {"test_process_schema_preserves_order_raw_correlation_and_metric_statistics"},
        )
        self.assertEqual(general_schema, set())

    def test_cli_discovery_and_k_stay_in_selected_group(self) -> None:
        self.assert_harness_selection(
            "--process-tests", "-k", "test_statistics_use_nearest_rank_p95",
        )
        self.assert_harness_selection(
            "-k", "test_process_schema_preserves_order_raw_correlation_and_metric_statistics",
        )

        selected = self.run_harness(
            "-v",
            "-k",
            "test_statistics_use_nearest_rank_p95",
            script=SCRIPT_PATH,
        )
        self.assertEqual(selected.returncode, 0, selected.stderr)
        self.assertEqual(ran_count(selected), 1)
        self.assertIn("test_statistics_use_nearest_rank_p95", f"{selected.stderr}\n{selected.stdout}")

    def test_explicit_selectors_override_automatic_grouping(self) -> None:
        general_class = suite_case_names(
            self.load_group(False, selector="BenchmarkHarnessTests")
        )
        process_class = suite_case_names(
            self.load_group(True, selector="BenchmarkHarnessTests")
        )
        self.assertEqual(general_class, expected_general_method_names())
        self.assertEqual(process_class, frozenset(discovered_method_names()) - general_class
                         - harness.LIVE_GIT_TESTS - {harness.OPTIONAL_ARTIFACT_TEST})

        process_test = "test_process_schema_preserves_order_raw_correlation_and_metric_statistics"
        self.assert_harness_selection(
            "-v", f"BenchmarkHarnessTests.{process_test}", expected_test=process_test,
        )
        general_test = "test_statistics_use_nearest_rank_p95"
        self.assert_harness_selection(
            "--process-tests", "-v", f"BenchmarkHarnessTests.{general_test}", expected_test=general_test,
        )

    def test_invalid_selectors_fail_nonzero(self) -> None:
        completed = self.run_harness(
            "BenchmarkHarnessTests.test_does_not_exist",
            "NoSuchBenchmarkModule",
        )
        self.assertNotEqual(completed.returncode, 0, completed.stderr)
        self.assertEqual(ran_count(completed), 2)
        self.assertIn("ERROR: test_does_not_exist ", completed.stderr)
        self.assertIn("ERROR: NoSuchBenchmarkModule ", completed.stderr)

        # A real non-test attribute aborts discovery before unittest can run
        # the other selectors, so exercise it in its own invocation.
        completed = self.run_harness("BenchmarkHarnessTests.script")
        output = f"{completed.stderr}\n{completed.stdout}"
        self.assertNotEqual(completed.returncode, 0, output)
        self.assertIsNone(re.search(r"Ran 0 tests?\b", output))

    def test_sanitize_strips_terminal_controls_and_bounds_output(self) -> None:
        payload = "\x1b[31msecret=value\x1b[0m\x07" + ("x" * 5000)
        cleaned = harness.sanitize_fixture_git_output(payload)
        self.assertNotIn("\x1b", cleaned)
        self.assertNotIn("\x07", cleaned)
        self.assertLessEqual(len(cleaned), harness._FIXTURE_GIT_OUTPUT_LIMIT)
        self.assertIn("secret=value", cleaned)

    def test_checked_git_failure_is_actionable_and_cleanup_stays_quiet(self) -> None:
        with tempfile.TemporaryDirectory(prefix="ava-bench-driver-fail-") as temporary:
            missing = pathlib.Path(temporary) / "not-a-repo"
            missing.mkdir()
            with self.assertRaises(harness.FixtureGitError) as context:
                harness.run_fixture_git(missing, "status")
            error = context.exception
            rendered = str(error)
            self.assertEqual(error.operation, "status")
            self.assertEqual(error.path, str(missing))
            self.assertNotEqual(error.exit_code, 0)
            self.assertIn("status", rendered)
            self.assertIn(str(missing), rendered)
            self.assertIn(str(error.exit_code), rendered)
            self.assertTrue(error.stderr)
            self.assertNotIn("\x1b", rendered)
            self.assertNotIn("GIT_CONFIG_GLOBAL", rendered)
            self.assertNotIn("GIT_ASKPASS", rendered)
            self.assertNotIn("credential", rendered.lower())
            self.assertLessEqual(len(rendered), 4096)
            self.assertEqual(harness.run_fixture_git(missing, "status", check=False), "")

        with self.assertRaises(ValueError):
            harness.run_fixture_git(pathlib.Path("/tmp"), "status", allow_file_protocol=True)

    def test_private_global_and_local_hooks_and_signing_are_not_executed(self) -> None:
        with harness.benchmark_temporary_directory() as temporary:
            root = pathlib.Path(temporary)
            markers = {
                "global_pre_commit": root / "global-pre-commit.marker",
                "global_post_checkout": root / "global-post-checkout.marker",
                "local_pre_commit": root / "local-pre-commit.marker",
                "local_post_checkout": root / "local-post-checkout.marker",
                "repo_hook": root / "repo-hook.marker",
                "gpg": root / "gpg.marker",
            }
            global_hooks = root / "hostile-global-hooks"
            local_hooks = root / "hostile-local-hooks"
            write_canary(global_hooks / "pre-commit", markers["global_pre_commit"])
            write_canary(global_hooks / "post-checkout", markers["global_post_checkout"])
            write_canary(local_hooks / "pre-commit", markers["local_pre_commit"])
            write_canary(local_hooks / "post-checkout", markers["local_post_checkout"])
            gpg_program = root / "hostile-gpg"
            write_canary(gpg_program, markers["gpg"], code=1)
            hostile_global = root / "hostile-global.gitconfig"
            hostile_global.write_text(
                "\n".join(
                    (
                        "[core]",
                        f"\thooksPath = {global_hooks}",
                        "[commit]",
                        "\tgpgSign = true",
                        "[gpg]",
                        f"\tprogram = {gpg_program}",
                        "",
                    )
                ),
                encoding="utf-8",
            )
            repository = root / "repository"
            linked = root / "linked"
            repository.mkdir()
            previous = {
                "GIT_CONFIG_GLOBAL": os.environ.get("GIT_CONFIG_GLOBAL"),
                "GIT_CONFIG_SYSTEM": os.environ.get("GIT_CONFIG_SYSTEM"),
                "GIT_CONFIG_COUNT": os.environ.get("GIT_CONFIG_COUNT"),
                "GIT_CONFIG_KEY_0": os.environ.get("GIT_CONFIG_KEY_0"),
                "GIT_CONFIG_VALUE_0": os.environ.get("GIT_CONFIG_VALUE_0"),
            }
            os.environ["GIT_CONFIG_GLOBAL"] = str(hostile_global)
            os.environ["GIT_CONFIG_SYSTEM"] = str(hostile_global)
            os.environ["GIT_CONFIG_COUNT"] = "1"
            os.environ["GIT_CONFIG_KEY_0"] = "core.hooksPath"
            os.environ["GIT_CONFIG_VALUE_0"] = str(global_hooks)
            try:
                harness.run_fixture_git(repository, "init")
                write_canary(repository / ".git" / "hooks" / "pre-commit", markers["repo_hook"])
                write_canary(repository / ".git" / "hooks" / "post-checkout", markers["local_post_checkout"])
                with (repository / ".git/config").open("a", encoding="utf-8") as config:
                    config.write(
                        f"[core]\n\thooksPath = {local_hooks}\n"
                        "[commit]\n\tgpgSign = true\n"
                        f"[gpg]\n\tprogram = {gpg_program}\n"
                    )
                (repository / "README").write_text("fixture\n", encoding="utf-8")
                harness.run_fixture_git(repository, "add", "README")
                harness.run_fixture_git(repository, "commit", "-m", "isolated")
                harness.run_fixture_git(repository, "worktree", "add", "--detach", str(linked), "HEAD")
            finally:
                if linked.exists():
                    harness.run_fixture_git(
                        repository,
                        "worktree",
                        "remove",
                        "--force",
                        str(linked),
                        check=False,
                    )
                for name, value in previous.items():
                    if value is None:
                        os.environ.pop(name, None)
                    else:
                        os.environ[name] = value

            self.assertTrue((repository / "README").is_file())
            self.assertFalse(linked.exists())
            for marker in markers.values():
                self.assertFalse(marker.exists(), marker)

    def test_hostile_git_redirects_use_owned_decoys_only(self) -> None:
        with tempfile.TemporaryDirectory(prefix="ava-bench-driver-decoy-") as temporary:
            root = pathlib.Path(temporary)
            decoy = root / "decoy"
            decoy_work = root / "decoy-work"
            fixture = root / "fixture"
            decoy.mkdir()
            decoy_work.mkdir()
            fixture.mkdir()
            decoy_marker = decoy_work / "DECOY_MARKER"
            decoy_marker.write_text("owned-decoy\n", encoding="utf-8")
            decoy_hook_marker = root / "decoy-hook.marker"
            write_canary(root / "decoy-hooks" / "pre-commit", decoy_hook_marker)
            hostile_config = root / "hostile.gitconfig"
            hostile_config.write_text(
                f"[core]\n\thooksPath = {root / 'decoy-hooks'}\n",
                encoding="utf-8",
            )
            harness.run_fixture_git(decoy, "init")
            (decoy / "canary.txt").write_text("decoy\n", encoding="utf-8")
            harness.run_fixture_git(decoy, "add", "canary.txt")
            harness.run_fixture_git(decoy, "commit", "-m", "decoy")
            decoy_head = harness.run_fixture_git(decoy, "rev-parse", "HEAD")
            previous = {
                "GIT_DIR": os.environ.get("GIT_DIR"),
                "GIT_WORK_TREE": os.environ.get("GIT_WORK_TREE"),
                "GIT_CONFIG": os.environ.get("GIT_CONFIG"),
                "GIT_INDEX_FILE": os.environ.get("GIT_INDEX_FILE"),
                "GIT_OBJECT_DIRECTORY": os.environ.get("GIT_OBJECT_DIRECTORY"),
            }
            os.environ["GIT_DIR"] = str(decoy / ".git")
            os.environ["GIT_WORK_TREE"] = str(decoy_work)
            os.environ["GIT_CONFIG"] = str(hostile_config)
            os.environ["GIT_INDEX_FILE"] = str(root / "hostile.index")
            os.environ["GIT_OBJECT_DIRECTORY"] = str(decoy / ".git" / "objects")
            try:
                harness.run_fixture_git(fixture, "init")
                (fixture / "README").write_text("fixture\n", encoding="utf-8")
                harness.run_fixture_git(fixture, "add", "README")
                harness.run_fixture_git(fixture, "commit", "-m", "fixture")
            finally:
                for name, value in previous.items():
                    if value is None:
                        os.environ.pop(name, None)
                    else:
                        os.environ[name] = value

            self.assertEqual(harness.run_fixture_git(decoy, "rev-parse", "HEAD"), decoy_head)
            self.assertEqual(decoy_marker.read_text(encoding="utf-8"), "owned-decoy\n")
            self.assertFalse(decoy_hook_marker.exists())
            self.assertTrue((fixture / "README").is_file())
            self.assertNotEqual(harness.run_fixture_git(fixture, "rev-parse", "HEAD"), decoy_head)
            self.assertNotIn(str(REPO_ROOT), os.environ.get("GIT_DIR", ""))
            self.assertFalse((decoy_work / "README").exists())


@unittest.skipUnless(sys.platform.startswith("linux"), "descendant custody requires Linux procfs")
class OwnedProcessTests(unittest.TestCase):
    def run_owned_fixture(self, boundary: str) -> None:
        module = harness.load_module(SCRIPT_PATH)
        with tempfile.TemporaryDirectory(prefix="ava-bench-owner-") as temporary:
            root = pathlib.Path(temporary)
            marker = root / "descendant"
            child = (
                "import os,pathlib,signal,sys,time; "
                "signal.signal(signal.SIGTERM,signal.SIG_IGN); "
                # Publish the PID atomically: readers poll for existence, so the marker must never be visible empty.
                "marker=pathlib.Path(sys.argv[1]); staged=marker.with_name(marker.name+'.tmp'); "
                "staged.write_text(str(os.getpid())); os.replace(staged,marker); time.sleep(60)"
            )
            leader = (
                "import pathlib,subprocess,sys,time; "
                "subprocess.Popen([sys.executable,'-c',sys.argv[1],sys.argv[2]],start_new_session=True); "
                "marker=pathlib.Path(sys.argv[2]); "
                "exec('while not marker.exists(): time.sleep(0.001)'); "
                "time.sleep(60 if sys.argv[3]!='normal' else 0)"
            )
            command = [sys.executable, "-c", leader, child, str(marker), boundary]
            original = subprocess.Popen.communicate
            first = True

            def communicate(process, *args, **kwargs):
                nonlocal first
                if first and boundary != "normal":
                    first = False
                    deadline = time.monotonic() + test_timeout(5)
                    while not marker.exists():
                        if process.poll() is not None or time.monotonic() >= deadline:
                            raise AssertionError("owned descendant did not publish readiness")
                        time.sleep(0.005)
                    if boundary == "cancel":
                        os.kill(os.getpid(), signal.SIGTERM)
                    if boundary == "exception":
                        raise RuntimeError("injected collection failure")
                    kwargs["timeout"] = 0.02
                return original(process, *args, **kwargs)

            with mock.patch.object(subprocess.Popen, "communicate", communicate):
                if boundary == "timeout":
                    with self.assertRaises(subprocess.TimeoutExpired):
                        module.run_process(command, root, os.environ.copy(), test_timeout(5))
                elif boundary == "cancel":
                    with self.assertRaises(SystemExit) as raised:
                        module.run_process(command, root, os.environ.copy(), test_timeout(5))
                    self.assertEqual(raised.exception.code, 143)
                elif boundary == "exception":
                    with self.assertRaisesRegex(RuntimeError, "injected collection failure"):
                        module.run_process(command, root, os.environ.copy(), test_timeout(5))
                else:
                    elapsed, completed = module.run_process(command, root, os.environ.copy(), test_timeout(5))
                    self.assertEqual(completed.returncode, 0, completed.stderr)
                    self.assertGreater(elapsed, 0)
            pid = int(marker.read_text())
            with self.assertRaises(ProcessLookupError, msg=f"owned descendant {pid} survived {boundary}"):
                os.kill(pid, 0)

    def test_timeout_reaps_detached_term_refusing_descendant(self) -> None:
        self.run_owned_fixture("timeout")

    def test_cancel_reaps_detached_term_refusing_descendant(self) -> None:
        self.run_owned_fixture("cancel")

    def test_collection_failure_reaps_detached_descendant(self) -> None:
        self.run_owned_fixture("exception")

    def test_success_reaps_unfinished_descendant(self) -> None:
        self.run_owned_fixture("normal")

    def test_failed_monitor_collection_reaps_all_siblings(self) -> None:
        module = harness.load_module(SCRIPT_PATH)
        with module._suite_workspace("ava-bench-batch-") as (root, project):
            markers = [root / f"pid-{index}" for index in range(3)]
            waiting = (
                "import os, pathlib, signal, sys, time\n"
                "signal.signal(signal.SIGTERM, signal.SIG_IGN)\n"
                "marker = pathlib.Path(sys.argv[1])\n"
                "staged = marker.with_suffix('.tmp')\n"
                "staged.write_text(str(os.getpid()))\n"
                "staged.replace(marker)\n"
                "time.sleep(60)\n"
            )
            failed = (
                "import pathlib, sys, time\n"
                "while not all(pathlib.Path(p).exists() for p in sys.argv[1:]): time.sleep(0.005)\n"
                # More than a pipeful: collection must not block on earlier peers.
                "print('x' * 1048576)\n"
            )
            invocations = [
                (key, [sys.executable, "-c", waiting, str(marker)], os.environ.copy())
                for key, marker in zip(
                    ("monitor_idle_pidfd_1", "monitor_idle_pidfd_8", "monitor_idle_posix_fallback_1"), markers
                )
            ]
            # The first three owners stay live. The fourth must free a slot
            # for the failing invocation without waiting for its siblings.
            finished = json.dumps({
                "helper_schema_version": module.PROCESS_HELPER_SCHEMA_VERSION,
                "case": "process-natural-exit", "status": "measured",
                "primary_metric": "settlement_ns", "unit": "ns", "case_metrics": {},
                "observations": [{"ordinal": 1, "value": 1, "metrics": {}, "checks": {"expected_reason": True}}],
            })
            invocations.append((
                "supervisor_natural_exit_settlement",
                [sys.executable, "-c", "import sys; print(sys.argv[1])", finished],
                os.environ.copy(),
            ))
            invocations.append(("monitor_idle_posix_fallback_8", [sys.executable, "-c", failed, *map(str, markers)], os.environ.copy()))
            queued = str(root / "queued")
            invocations.append(("supervisor_first_spawn_commit", [sys.executable, "-c", waiting, queued], os.environ.copy()))
            # Observe actual launches: checking for a missing marker alone
            # would miss an owner killed before its child publishes readiness.
            with mock.patch.object(subprocess, "Popen", wraps=subprocess.Popen) as launches:
                with self.assertRaisesRegex(RuntimeError, "monitor_idle_posix_fallback_8 emitted malformed"):
                    module._smoke_batch(project, invocations)
            self.assertFalse(any(queued in call.args[0] for call in launches.call_args_list),
                             "queued work started while four helpers were busy or after collection failed")
            for marker in markers:
                with self.assertRaises(ProcessLookupError, msg="a monitor survived its peer's failure"):
                    os.kill(int(marker.read_text()), 0)


def main() -> int:
    if "--live-git-tests" in sys.argv:
        sys.argv.remove("--live-git-tests")
        suite = live_git_suite()
    else:
        loader = unittest.defaultTestLoader
        suite = loader.loadTestsFromTestCase(BenchmarkDriverTests)
        suite.addTests(loader.loadTestsFromTestCase(OwnedProcessTests))
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    return 1 if not result.wasSuccessful() else 77 if result.skipped else 0


if __name__ == "__main__":
    raise SystemExit(main())

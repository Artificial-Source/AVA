"""Run verifier fixtures independently without restarting Python for each rule."""

from __future__ import annotations

import argparse
from contextlib import redirect_stderr, redirect_stdout
from io import StringIO
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
from typing import Callable, NamedTuple
import unittest
from unittest.mock import patch


class CheckerOutput(NamedTuple):
    returncode: int
    stdout: str
    stderr: str


class VerifierTestCase(unittest.TestCase):
    script: Path
    entry_point: Callable[[], int]

    @classmethod
    def setUpClass(cls) -> None:
        cls.entry_point = staticmethod(runpy.run_path(str(cls.script))["main"])

    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name) / "repo"
        self.root.mkdir()

    def command(self, *options: str) -> list[str]:
        return [str(self.script), str(self.root), *options]

    def run_cli(self, *options: str) -> subprocess.CompletedProcess[str]:
        # Exercise the actual script entry, process status and streams for both
        # success and rejection. Rule-specific cases call the same main below.
        return subprocess.run(
            [sys.executable, *self.command(*options)],
            check=False, capture_output=True, text=True, timeout=10,
        )

    def run_checker(self, *options: str) -> CheckerOutput:
        stdout, stderr = StringIO(), StringIO()
        argv = self.command(*options)
        with patch.object(sys, "argv", argv), redirect_stdout(stdout), redirect_stderr(stderr):
            status = self.entry_point()
        return CheckerOutput(status, stdout.getvalue(), stderr.getvalue())


def run_tests(case: type[VerifierTestCase]) -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--script", required=True, type=Path)
    case.script = parser.parse_args().script.resolve(strict=True)
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(case)
    return 0 if unittest.TextTestRunner(verbosity=2).run(suite).wasSuccessful() else 1

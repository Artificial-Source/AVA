#!/usr/bin/env python3
"""Prove each process-ownership scanner rejects every forbidden source token.

Require a passing scan of the untouched sources before trying private mutations.
The fixed scanner self-tests run with the baseline unless covered separately.
"""
from __future__ import annotations

import argparse
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

from timeout_support import test_timeout


class ProcessContractTests(unittest.TestCase):
    args: argparse.Namespace

    def scan(self, source: Path, *, skip_self_tests: bool) -> subprocess.CompletedProcess[str]:
        family = self.args.family.upper()
        command = [self.args.cmake, f"-DAVA_{family}_SOURCE={source}",
                   f"-DAVA_{family}_HEADER={self.args.header}"]
        if self.args.tui is not None:
            command.append(f"-DAVA_INTERACTIVE_TUI_SOURCE={self.args.tui}")
        if skip_self_tests:
            command.append("-DAVA_SKIP_PROCESS_STATIC_CONTRACT_SELF_TESTS=ON")
        return subprocess.run([*command, "-P", str(self.args.scanner)], capture_output=True,
                              text=True, check=False, timeout=test_timeout(10))

    def test_each_forbidden_token_is_detected(self):
        baseline = self.scan(self.args.source, skip_self_tests=self.args.skip_scanner_self_tests)
        self.assertEqual(baseline.returncode, 0, baseline.stdout + baseline.stderr)
        cases = [("fork (", "fork"), ("kill\n(", "kill"), ("waitpid(", "waitpid"),
                 ("waitid (", "waitid"), ("poll\t(", "poll"), ("pollfd", "pollfd")]
        headers = ["poll.h", "signal.h", "sys/wait.h"]
        if self.args.family == "clipboard_image":
            headers.extend(["csignal", "sys/types.h", "unistd.h", "fcntl.h"])
        cases.extend((f"#include <{header}>", header.replace(".", r"\.")) for header in headers)
        original = self.args.source.read_text(encoding="utf-8")
        with tempfile.TemporaryDirectory(prefix="ava-static-contract-") as temporary:
            mutated = Path(temporary) / self.args.source.name
            for token, violation in cases:
                with self.subTest(token=token):
                    mutated.write_text(original + "\n" + token + "\n", encoding="utf-8")
                    result = self.scan(mutated, skip_self_tests=True)
                    self.assertNotEqual(result.returncode, 0, token)
                    self.assertRegex(result.stderr, rf"regained legacy process ownership:\s+{re.escape(violation)}(?=\s|$)")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cmake", required=True)
    parser.add_argument("--family", choices=("curl_transport", "clipboard_image"), required=True)
    parser.add_argument("--scanner", type=Path, required=True)
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--header", type=Path, required=True)
    parser.add_argument("--tui", type=Path)
    parser.add_argument("--skip-scanner-self-tests", action="store_true",
                        help="skip fixed scanner self-tests covered separately; still scan untouched inputs")
    args = parser.parse_args()
    ProcessContractTests.args = args
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(ProcessContractTests)
    return 0 if unittest.TextTestRunner(verbosity=2).run(suite).wasSuccessful() else 1


if __name__ == "__main__":
    raise SystemExit(main())

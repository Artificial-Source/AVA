#!/usr/bin/env python3
"""Dispatch the independent opt-in tmux TUI smoke scenarios."""

from __future__ import annotations

import argparse
import os
import pathlib
import shutil
import signal
import sys
from importlib import import_module
from typing import Callable

from test_timing_trace import configure_test_timing, timing_span
from tui_smoke_helpers import SKIP, SmokeContext, enabled
from tui_tmux_scenarios import SCENARIOS


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--scenario", required=True, choices=SCENARIOS)
    parser.add_argument("--ava", required=True)
    parser.add_argument("--fake-provider", required=True)
    parser.add_argument("--fake-mermaid-helper", required=True)
    parser.add_argument("--root", required=True)
    args = parser.parse_args()

    # Each CTest launches a fresh interpreter. Load only its allowlisted
    # scenario, still checking the handler even when tmux is disabled.
    module = import_module(f"tui_tmux_scenarios.{args.scenario}")
    run_scenario = getattr(module, f"scenario_{args.scenario}")

    # Keep the original traceback for module and handler loading failures.
    try:
        return _run(args, run_scenario)
    except Exception as exc:
        print(str(exc), file=sys.stderr)
        return 1


def _run(args: argparse.Namespace, run_scenario: Callable[[SmokeContext], None]) -> int:
    if not enabled(os.environ.get("AVA_TUI_TMUX_SMOKE")):
        print("skipping tmux TUI smoke; set AVA_TUI_TMUX_SMOKE=1 to run")
        return SKIP

    tmux_exe = shutil.which("tmux")
    if tmux_exe is None:
        print("skipping tmux TUI smoke; tmux is not installed")
        return SKIP

    ava_exe = pathlib.Path(args.ava).absolute()
    fake_provider_exe = pathlib.Path(args.fake_provider).absolute()
    fake_mermaid_helper_exe = pathlib.Path(args.fake_mermaid_helper).absolute()
    if not ava_exe.exists():
        raise RuntimeError(f"AVA executable does not exist: {ava_exe}")
    if not fake_provider_exe.exists():
        raise RuntimeError(f"fake provider executable does not exist: {fake_provider_exe}")
    if not fake_mermaid_helper_exe.exists():
        raise RuntimeError(f"fake Mermaid helper executable does not exist: {fake_mermaid_helper_exe}")

    timing_trace = configure_test_timing(f"ava_tui.tmux_smoke_{args.scenario}")
    timing_outcome = "failure"
    context: SmokeContext | None = None

    def stop_scenario(signum: int, _frame: object) -> None:
        if context is not None:
            context.close()
        raise SystemExit(128 + signum)

    for handled_signal in (signal.SIGINT, signal.SIGTERM):
        signal.signal(handled_signal, stop_scenario)
    if hasattr(signal, "SIGALRM"):
        signal.signal(signal.SIGALRM, stop_scenario)
        # Leave CTest ten seconds to deliver SIGTERM and verify cleanup before
        # its outer timeout force-kills the process tree.
        signal.alarm(50)

    try:
        with timing_span("scenario", "smoke scenario"):
            context = SmokeContext(
                scenario=args.scenario,
                root=pathlib.Path(args.root),
                ava_exe=ava_exe,
                fake_provider_exe=fake_provider_exe,
                fake_mermaid_helper_exe=fake_mermaid_helper_exe,
                tmux_exe=tmux_exe,
            )
            run_scenario(context)
        timing_outcome = "success"
    finally:
        if hasattr(signal, "SIGALRM"):
            signal.alarm(0)
        if context is not None:
            context.close()
        if timing_trace is not None:
            timing_trace.close(timing_outcome)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

"""Credential-free real-terminal coverage for the on-demand path-free startup overview."""

from __future__ import annotations

import re
import shutil

from tui_smoke_helpers import (
    ACTIVE_CONTEXT_TOKEN_COUNT_PATTERN,
    SmokeContext,
    capture,
    save_evidence,
    send_keys,
    send_literal,
    tmux,
    wait_for,
    wait_for_absent,
    wait_for_screen_state,
)
from .common import _finish_main


def _assert_zero_overview_chrome(screen: str, label: str) -> None:
    # Fresh startup reserves no persistent collapsed overview rows at any height; the
    # overview surface is reachable only through the exact on-demand /overview command.
    if "/overview" in screen or "Startup overview" in screen:
        raise RuntimeError(f"{label}: fresh startup reserved persistent overview chrome rows\nscreen:\n{screen}")


def _wait_for_closed_overview(tmux_exe: object, session: str, label: str) -> str:
    """Wait for one frame that both dropped the overview and restored the composer.

    Absence of "Startup overview" alone can be satisfied by a transient blank
    repaint between overview teardown and the composer redraw. Requiring the
    composer placeholder in that same captured frame proves the close finished,
    so a blank or partially drawn frame never satisfies this wait.
    """

    def overview_closed(screen: str) -> bool:
        return "Startup overview" not in screen and "Type a message" in screen

    return wait_for_screen_state(tmux_exe, session, overview_closed, label)


def scenario_startup_overview(ctx: SmokeContext) -> None:
    tmux_exe, root = ctx.tmux, ctx.root
    provider = ctx.start_fake_provider("startup-overview", delay_ms=0)
    shutil.copyfile(ctx.active_ava_config / "models.json", ctx.ava_config / "models.json")
    command = ctx.fake_provider_command(provider, home=ctx.home, config=ctx.config, state=ctx.state, data=ctx.data)
    session = ctx.session_name("main")
    ctx.launch_ava(session, workspace=ctx.workspace, command=command)
    initial = wait_for(tmux_exe, session, r"Type a message", "startup initial frame")
    session_dir = ctx.state / "ava" / "sessions"

    def session_jsonl_snapshot() -> dict[str, str]:
        files: dict[str, str] = {}
        if session_dir.exists():
            for path in sorted(session_dir.rglob("*.jsonl")):
                files[str(path.relative_to(session_dir))] = path.read_text(encoding="utf-8", errors="replace")
        return files

    before_jsonl = session_jsonl_snapshot()
    _assert_zero_overview_chrome(initial, "roomy startup frame")
    if re.search(r"/home/|AGENTS\.md|api[_-]?key|test-key|auth\.json", initial, re.IGNORECASE):
        raise RuntimeError(f"startup frame leaked private path/secret text\nscreen:\n{initial}")
    footer_lines = [line for line in initial.splitlines() if "AVA TUI Fake" in line and "ctx " in line]
    if not footer_lines:
        raise RuntimeError(f"composer footer missing from startup frame\nscreen:\n{initial}")
    footer_text = footer_lines[-1].removeprefix("│  ").strip()
    if not re.fullmatch(rf"AVA TUI Fake · agent none · ctx {ACTIVE_CONTEXT_TOKEN_COUNT_PATTERN}", footer_text):
        raise RuntimeError(f"startup chrome changed the quiet composer footer\nscreen:\n{initial}")
    save_evidence(root, "startup-no-overview-chrome", initial)

    def resize_idle(width: int, height: int, composer_row: int) -> str:
        tmux(tmux_exe, "resize-window", "-t", session, "-x", str(width), "-y", str(height))
        dimensions = tmux(tmux_exe, "display-message", "-p", "-t", session, "#{window_width},#{window_height}").stdout.strip()
        if dimensions != f"{width},{height}":
            raise RuntimeError(f"startup resize dimensions were {dimensions}, expected {width},{height}")

        def composer_reflowed(screen: str) -> bool:
            rows = screen.splitlines()
            return (
                len(rows) == height
                and rows[composer_row].lstrip().startswith("│  Type a message...")
                and all(len(row) <= width for row in rows)
            )

        label = f"{width}x{height} startup frame"
        frame = wait_for_screen_state(tmux_exe, session, composer_reflowed, label)
        _assert_zero_overview_chrome(frame, label)
        return frame

    # The placeholder is already present before resizing. Its row identifies
    # the new layout; at seven rows the footer is clipped below the composer.
    short = resize_idle(48, 10, 8)
    save_evidence(root, "startup-no-overview-chrome-short", short)
    resize_idle(100, 7, 6)
    resize_idle(100, 24, 22)

    # Expand via exact /overview (selector bypass).
    send_literal(tmux_exe, session, "/overview")
    send_keys(tmux_exe, session, "Enter")
    expanded = wait_for(tmux_exe, session, r"Startup overview|Mode|Provider", "overview expanded select-list")
    if "Startup overview" not in expanded:
        raise RuntimeError(f"/overview did not open the read-only select-list\nscreen:\n{expanded}")
    if re.search(r"MCP\s*/\s*LSP|enabled MCP|LSP enabled", expanded, re.IGNORECASE):
        raise RuntimeError(f"expanded overview made MCP/LSP enablement claims\nscreen:\n{expanded}")
    save_evidence(root, "startup-overview-expanded", expanded)

    # Filter + scroll remain host-owned list behavior.
    # Ctrl+U is composer-only; select-list filters clear with Backspace.
    send_literal(tmux_exe, session, "mode")
    filtered = wait_for(tmux_exe, session, r"filter\s+mode", "overview filter mode")
    if "Mode" not in filtered:
        raise RuntimeError(f"overview filter did not keep the Mode row\nscreen:\n{filtered}")
    for _ in range(4):
        send_keys(tmux_exe, session, "BSpace")
    wait_for_absent(tmux_exe, session, r"filter\s+mode", "overview filter cleared")
    send_keys(tmux_exe, session, "PageDown")
    paged = capture(tmux_exe, session)
    save_evidence(root, "startup-overview-paged", paged)

    # Esc closes without backend mutation and without resurrecting collapsed chrome.
    send_keys(tmux_exe, session, "Escape")
    closed = _wait_for_closed_overview(tmux_exe, session, "overview closed via Esc")
    _assert_zero_overview_chrome(closed, "frame after closing overview")
    save_evidence(root, "startup-overview-closed", closed)

    # Short + narrow resize keeps expanded view usable.
    send_literal(tmux_exe, session, "/overview")
    send_keys(tmux_exe, session, "Enter")
    wait_for(tmux_exe, session, r"Startup overview", "overview reopened before resize")
    tmux(tmux_exe, "resize-window", "-t", session, "-x", "48", "-y", "10")
    dimensions = tmux(tmux_exe, "display-message", "-p", "-t", session, "#{window_width},#{window_height}").stdout.strip()
    if dimensions != "48,10":
        raise RuntimeError(f"short/narrow resize dimensions were {dimensions}, expected 48,10")
    short_open = wait_for(tmux_exe, session, r"Startup overview|Mode|filter", "overview usable at 48x10")
    if "Startup overview" not in short_open:
        raise RuntimeError(f"overview select-list did not remain usable at short height\nscreen:\n{short_open}")
    save_evidence(root, "startup-overview-short-narrow", short_open)

    # Restore ordinary geometry and close.
    tmux(tmux_exe, "resize-window", "-t", session, "-x", "100", "-y", "24")
    wait_for(tmux_exe, session, r"Startup overview", "overview restored after resize")
    send_keys(tmux_exe, session, "Escape")
    restored = _wait_for_closed_overview(tmux_exe, session, "overview closed after resize")

    after_jsonl = session_jsonl_snapshot()
    if after_jsonl != before_jsonl:
        raise RuntimeError(
            "startup overview mutated session JSONL\n"
            f"before keys={sorted(before_jsonl)}\nafter keys={sorted(after_jsonl)}"
        )
    _assert_zero_overview_chrome(restored, "final restored frame")

    _finish_main(tmux_exe, session)
    # This endpoint was selected and credentialed with a dummy key, so a
    # spurious provider invocation would be recorded on the loopback server.
    requests = provider.request_log.read_text(encoding="utf-8", errors="replace")
    if requests:
        raise RuntimeError(f"startup overview issued provider requests\nrequest log:\n{requests}")

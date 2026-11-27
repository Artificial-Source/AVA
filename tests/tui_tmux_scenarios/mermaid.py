"""Opt-in private real-terminal Mermaid projection and hot-reload coverage."""

from __future__ import annotations

import json

from tui_smoke_helpers import (
    SmokeContext,
    capture,
    save_evidence,
    send_keys,
    send_literal,
    wait_for,
    wait_for_absent,
    wait_for_session_exit,
)
from .common import _wait_for_normal_turn_request_count


def _display_document(ctx: SmokeContext, count_file: str, enabled: bool) -> str:
    return (
        json.dumps(
            {
                "mermaid": {
                    "enabled": enabled,
                    "argv": [
                        str(ctx.fake_mermaid_helper_exe),
                        "--count",
                        count_file,
                        "argument",
                        "TMUX_MERMAID_RENDERED_LITERAL",
                    ],
                }
            }
        )
        + "\n"
    )


def _reload_display_settings(ctx: SmokeContext, session: str, label: str) -> None:
    """Apply a hand edit of display.json with /reload theme: there is no automatic reload."""
    # While a run is active, Escape stops it and Enter queues the draft: wait until the run finished.
    wait_for_absent(ctx.tmux, session, r"Esc stop", f"{label}: run finished")
    send_keys(ctx.tmux, session, "C-u")
    send_literal(ctx.tmux, session, "/reload theme")
    wait_for(ctx.tmux, session, r"/reload theme", f"{label}: reload draft")
    # Dismiss the reload-target completion, so that Enter submits the command instead of accepting a completion.
    send_keys(ctx.tmux, session, "Escape")
    wait_for_absent(ctx.tmux, session, r"(?m)^\s*│\s+›\s+theme\s+Reload", f"{label}: reload completion dismissed")
    send_keys(ctx.tmux, session, "Enter")
    wait_for(ctx.tmux, session, r"display theme reloaded", label)


def scenario_mermaid(ctx: SmokeContext) -> None:
    count_file = ctx.root / "mermaid-helper-count"
    display_file = ctx.active_ava_config / "display.json"
    display_file.write_text(_display_document(ctx, str(count_file), False), encoding="utf-8")
    display_file.chmod(0o600)

    provider = ctx.start_fake_provider("mermaid", delay_ms=0, scenario="mermaid")
    command = ctx.fake_provider_command(
        provider,
        home=ctx.active_home,
        config=ctx.active_config,
        state=ctx.active_state,
        data=ctx.active_data,
    )
    session = ctx.session_name("mermaid")
    ctx.launch_ava(session, workspace=ctx.active_workspace, command=command, width=100, height=26)
    wait_for(ctx.tmux, session, r"Type a message|live session", "Mermaid initial frame")

    send_literal(ctx.tmux, session, "render the private Mermaid fixture")
    send_keys(ctx.tmux, session, "Enter")
    _wait_for_normal_turn_request_count(provider, 1, "Mermaid provider request")
    disabled = wait_for(ctx.tmux, session, r"TMUX_MERMAID_SOURCE_A-->B", "disabled raw Mermaid fence")
    if count_file.exists():
        raise RuntimeError(f"disabled Mermaid unexpectedly launched the helper\nscreen:\n{disabled}")

    display_file.write_text(_display_document(ctx, str(count_file), True), encoding="utf-8")
    display_file.chmod(0o600)
    _reload_display_settings(ctx, session, "Mermaid enabled by reload")
    enabled = wait_for(ctx.tmux, session, r"TMUX_MERMAID_RENDERED_LITERAL", "enabled Mermaid helper projection", timeout=10.0)
    enabled = wait_for_absent(ctx.tmux, session, r"TMUX_MERMAID_SOURCE_A-->B|```mermaid", "projected Mermaid source hidden")
    if not count_file.exists() or count_file.read_text(encoding="utf-8") != "x":
        raise RuntimeError(f"Mermaid helper did not run exactly once: {count_file}\nscreen:\n{enabled}")
    save_evidence(ctx.root, "mermaid-enabled-projection", enabled)

    send_literal(ctx.tmux, session, "/search TMUX_MERMAID_RENDERED_LITERAL")
    send_keys(ctx.tmux, session, "Enter")
    search = wait_for(ctx.tmux, session, r"Transcript search.*1 item", "projected Mermaid transcript search")
    if "assistant" not in search:
        raise RuntimeError(f"projected Mermaid output was not searchable as assistant presentation\nscreen:\n{search}")
    send_keys(ctx.tmux, session, "Escape")
    wait_for_absent(ctx.tmux, session, r"Transcript search", "Mermaid transcript search closed")
    wait_for(ctx.tmux, session, r"TMUX_MERMAID_RENDERED_LITERAL", "Mermaid search viewport restoration")

    display_file.write_text(_display_document(ctx, str(count_file), False), encoding="utf-8")
    display_file.chmod(0o600)
    _reload_display_settings(ctx, session, "Mermaid disabled by reload")
    fallback = wait_for(ctx.tmux, session, r"TMUX_MERMAID_SOURCE_A-->B", "disabled hot-reload raw fence fallback", timeout=10.0)
    fallback = wait_for_absent(ctx.tmux, session, r"TMUX_MERMAID_RENDERED_LITERAL", "disabled hot-reload projection removed")
    if count_file.read_text(encoding="utf-8") != "x":
        raise RuntimeError(f"disable reload unexpectedly launched the Mermaid helper again\nscreen:\n{fallback}")
    save_evidence(ctx.root, "mermaid-disabled-fallback", fallback)

    send_keys(ctx.tmux, session, "C-d")
    wait_for_session_exit(ctx.tmux, session)
    provider.stop()
    provider_error = provider.stderr_path.read_text(encoding="utf-8", errors="replace")
    if provider_error:
        raise RuntimeError(f"Mermaid fake provider reported an error:\n{provider_error}")

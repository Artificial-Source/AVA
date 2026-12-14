"""Real-terminal transcript search coverage in idle and active streaming states."""

from __future__ import annotations

import re

from tui_smoke_helpers import (
    SmokeContext,
    capture,
    save_evidence,
    exit_session,
    send_keys,
    send_literal,
    tmux,
    wait_for,
    wait_for_screen_state,
)
from .common import _wait_for_normal_turn_request_count


def _numbered_lines(screen: str) -> list[int]:
    return [int(value) for value in re.findall(r"stream line (\d{3})", screen)]


def _modal_selected_row(screen: str) -> str:
    for line in screen.splitlines():
        stripped = line.strip()
        if stripped.startswith("›   ") and any(identity in stripped for identity in ("assistant", "user", "tool")):
            return stripped
    return ""


def _click_selected_row(ctx: SmokeContext, session: str, screen: str) -> None:
    row_text = _modal_selected_row(screen)
    if not row_text:
        raise RuntimeError(f"transcript search did not expose a selected row\nscreen:\n{screen}")
    for row, line in enumerate(screen.splitlines(), start=1):
        if row_text == line.strip():
            column = line.index("› ") + 2
            send_literal(ctx.tmux, session, f"\x1b[<0;{column};{row}M")
            return
    raise RuntimeError(f"could not locate selected transcript search row\nscreen:\n{screen}")


def scenario_transcript_search(ctx: SmokeContext) -> None:
    controls = ctx.root / "transcript-search-controls"
    controls.mkdir(mode=0o700)
    controls.chmod(0o700)
    models = (
        '{"default_provider":"moonshot","default_model":"ava-tui-fake",'
        '"models":[{"provider":"moonshot","id":"ava-tui-fake","name":"AVA TUI Fake","family":"fake",'
        '"context_window_tokens":8192,"max_output_tokens":1024,"supports_tools":false,'
        '"supports_streaming":true,"supports_reasoning":false,"reports_usage":true}]}\n'
    )
    ctx.active_ava_config.joinpath("models.json").write_text(models, encoding="utf-8")
    provider = ctx.start_fake_provider("transcript-search", delay_ms=20, scenario="streaming-scroll", target=controls)
    command = ctx.fake_provider_command(
        provider,
        home=ctx.active_home,
        config=ctx.active_config,
        state=ctx.active_state,
        data=ctx.active_data,
    )
    session = ctx.session_name("transcript-search")
    ctx.launch_ava(session, workspace=ctx.active_workspace, command=command, width=110, height=30)
    wait_for(ctx.tmux, session, r"Type a message|live session", "transcript-search initial frame")

    seed_text = "UNICODE-Ä transcript seed"
    send_literal(ctx.tmux, session, seed_text)
    send_keys(ctx.tmux, session, "Enter")
    _wait_for_normal_turn_request_count(provider, 1, "transcript-search provider request")
    paused = wait_for(ctx.tmux, session, r"stream line 029", "transcript-search paused active stream")
    paused_numbers = _numbered_lines(paused)

    send_literal(ctx.tmux, session, "/search")
    send_keys(ctx.tmux, session, "Enter")
    active_search = wait_for_screen_state(
        ctx.tmux,
        session,
        lambda screen: "Transcript search" in screen and "2 items" in screen and bool(_modal_selected_row(screen)),
        "active transcript search initial results",
    )
    selected_before = _modal_selected_row(active_search)
    if "assistant" not in selected_before:
        raise RuntimeError(f"transcript search did not initially select the newest chronological item\nscreen:\n{active_search}")
    selected_user_row = f"›   user  › {seed_text}"
    title = "Transcript search  2 items"
    modal_body = [
        "filter  Literal query (empty lists all)█",
        selected_user_row,
        "assistant  stream line 000",
        "↑↓ navigate · Enter select · type filter · Esc close",
    ]

    def wait_for_selected_search_frame(
        width: int, height: int, label: str, *, title_column: int | None = None
    ) -> str:
        positioned_title = None if title_column is None else " " * title_column + title

        def complete(screen: str) -> bool:
            lines = screen.split("\n")
            # tmux can resize the grid before AVA has repainted the composer
            # or populated the rows below the modal title.
            if (
                len(lines) != height or any(len(line) > width for line in lines)
                or lines[-2] != "│  Type a message..."
                or not lines[-1].startswith("│  AVA TUI Fake · agent none · ctx ")
            ):
                return False
            for index, line in enumerate(lines[:-2]):
                if line.strip() == title:
                    return (
                        (positioned_title is None or line == positioned_title)
                        and [row.strip() for row in lines[index + 1 : index + 5]] == modal_body
                    )
            return False

        column_hint = "" if title_column is None else f", title column {title_column}"
        return wait_for_screen_state(
            ctx.tmux, session, complete,
            f"{label}; expected complete {width}x{height} frame with {selected_user_row!r}{column_hint}",
        )

    send_keys(ctx.tmux, session, "Up")
    navigated = wait_for_selected_search_frame(110, 30, "active transcript search result navigation")
    initial_title_column = next(line.index(title) for line in navigated.splitlines() if line.strip() == title)
    target = f"={session}:"
    for width, height, label in (
        (96, 26, "active transcript search resize refresh"),
        (110, 30, "active transcript search resize-back refresh"),
    ):
        dimensions = tmux(
            ctx.tmux, "resize-window", "-t", target, "-x", str(width), "-y", str(height),
            ";", "display-message", "-p", "-t", target, "#{pane_width},#{pane_height}",
        ).stdout.strip()
        if dimensions != f"{width},{height}":
            raise RuntimeError(f"{label} dimensions were {dimensions}, expected {width},{height}")
        # tmux can change its grid size while still showing the old dialog
        # position. The same two-result dialog recenters when AVA redraws.
        wait_for_selected_search_frame(width, height, label, title_column=initial_title_column + (width - 110) // 2)
    send_keys(ctx.tmux, session, "Escape")
    restored = wait_for_screen_state(
        ctx.tmux,
        session,
        lambda screen: "Transcript search" not in screen and "Esc stop" in screen and len(_numbered_lines(screen)) >= 10,
        "active transcript search Esc restoration without canceling the run",
    )
    restored_numbers = _numbered_lines(restored)
    if not paused_numbers or not set(paused_numbers).intersection(restored_numbers):
        raise RuntimeError(
            "Esc did not return to the pre-search active transcript region\n"
            f"before={paused_numbers}\nafter={restored_numbers}\nscreen:\n{restored}"
        )

    send_literal(ctx.tmux, session, "/search line 059")
    send_keys(ctx.tmux, session, "Enter")
    wait_for_screen_state(
        ctx.tmux,
        session,
        lambda screen: "Transcript search" in screen and "0 items" in screen and "No transcript matches" in screen,
        "active transcript search reopened without future stream match",
    )
    provider.release_request(0)
    completed_modal = wait_for_screen_state(
        ctx.tmux,
        session,
        lambda screen: "Transcript search" in screen and "1 item" in screen and "filter  line 059" in screen and bool(_modal_selected_row(screen)),
        "streaming transcript search refresh and idle transition",
        timeout=10.0,
    )
    save_evidence(ctx.root, "transcript-search-streaming-refresh", completed_modal)
    send_keys(ctx.tmux, session, "Enter")
    jumped_newest = wait_for_screen_state(
        ctx.tmux,
        session,
        lambda screen: "Transcript search" not in screen and "stream line 000" in screen,
        "transcript search Enter item jump",
    )

    send_literal(ctx.tmux, session, "/search Ä")
    send_keys(ctx.tmux, session, "Enter")
    unicode_search = wait_for_screen_state(
        ctx.tmux,
        session,
        lambda screen: "Transcript search" in screen and "1 item" in screen and "user" in _modal_selected_row(screen),
        "idle Unicode transcript search",
    )
    send_keys(ctx.tmux, session, "Escape")
    wait_for_screen_state(
        ctx.tmux,
        session,
        lambda screen: "Transcript search" not in screen and "stream line 000" in screen,
        "idle Unicode search cancellation and viewport restoration",
    )

    send_literal(ctx.tmux, session, "/search line 005")
    send_keys(ctx.tmux, session, "Enter")
    mouse_search = wait_for_screen_state(
        ctx.tmux,
        session,
        lambda screen: "Transcript search" in screen and "1 item" in screen and bool(_modal_selected_row(screen)),
        "idle transcript search mouse result",
    )
    _click_selected_row(ctx, session, mouse_search)
    jumped_old = wait_for_screen_state(
        ctx.tmux,
        session,
        lambda screen: "Transcript search" not in screen and "stream line 000" in screen,
        "transcript search mouse item jump",
    )
    save_evidence(ctx.root, "transcript-search-idle-jump", jumped_old)

    exit_session(ctx.tmux, session)
    provider.stop()
    provider_error = provider.stderr_path.read_text(encoding="utf-8", errors="replace")
    if provider_error:
        raise RuntimeError(f"transcript-search fake provider reported an error:\n{provider_error}")

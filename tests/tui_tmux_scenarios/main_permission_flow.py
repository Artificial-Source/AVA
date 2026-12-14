"""The tmux TUI smoke scenario for model permission prompts and local command output."""

from __future__ import annotations

import re

from tui_smoke_helpers import (
    CSI_U_ESCAPE,
    SmokeContext,
    capture,
    capture_styled,
    save_evidence,
    send_keys,
    send_literal,
    tmux,
    wait_for,
    wait_for_absent,
    wait_for_screen_change,
    wait_for_screen_state,
)
from .common import _finish_main


def scenario_main_permission_flow(ctx: SmokeContext) -> None:
    # Like _main_session, but connected to a fake provider whose model asks to run a critical shell command:
    # a command that the user types runs without a permission prompt, so only the model can open one.
    tmux_exe = ctx.tmux
    root = ctx.root
    workspace = ctx.workspace
    ava_config = ctx.ava_config
    provider = ctx.start_fake_provider("permission", delay_ms=0, scenario="bash-permission-tool")
    # Use the fake model, as the active_* configuration does; this scenario owns its configuration directory.
    ava_config.joinpath("models.json").write_text(
        ctx.active_ava_config.joinpath("models.json").read_text(encoding="utf-8"), encoding="utf-8"
    )
    env_prefix = ctx.pane_command(
        home=ctx.home,
        config=ctx.config,
        state=ctx.state,
        data=ctx.data,
        extra={
            "NO_COLOR": "1",
            "COLORFGBG": "",
            "VISUAL": "",
            "EDITOR": ctx.editor_command,
            "AVA_CLIPBOARD_IMAGE_FILE": workspace / "screen.png",
            "MOONSHOT_API_KEY": "test-key",
            "MOONSHOT_BASE_URL": f"http://127.0.0.1:{provider.port}",
            # Session titles would take a scripted provider response.
            "AVA_SESSION_TITLES": "off",
        },
    )
    session = ctx.session_name("main")
    ava_config.joinpath("keybinds.json").write_text('{"tui.editor.cursorLineStart":["Home","Ctrl+A"]}\n', encoding="utf-8")
    ctx.launch_ava(session, workspace=workspace, command=env_prefix)
    wait_for(tmux_exe, session, r"Type a message|live session", "permission scenario initial TUI frame")

    def assert_exact_frame(screen: str, width: int, height: int, label: str, *, allow_trimmed_blank_tail: bool = False) -> None:
        dimensions = tmux(
            tmux_exe, "display-message", "-p", "-t", session, "#{window_width},#{window_height}"
        ).stdout.strip()
        lines = screen.splitlines()
        height_mismatch = len(lines) > height or (not allow_trimmed_blank_tail and len(lines) != height)
        if dimensions != f"{width},{height}" or height_mismatch or any(len(line) > width for line in lines):
            raise RuntimeError(f"{label} did not retain a bounded {width}x{height} terminal frame\nscreen:\n{screen}")
        if "\x1b" in screen or any(ord(character) < 32 and character != "\n" for character in screen):
            raise RuntimeError(f"{label} contained terminal control bytes\nscreen:\n{screen}")

    def assert_token_only_title(screen: str, token: str, submitted: str, label: str) -> None:
        title_line = next((line for line in screen.splitlines() if f"Command {token}" in line), "")
        if not title_line:
            raise RuntimeError(f"{label} did not render the sanitized command token title\nscreen:\n{screen}")
        if submitted in title_line or f"│  {submitted}" in screen:
            raise RuntimeError(f"{label} leaked the full command invocation into modal chrome or transcript\nscreen:\n{screen}")

    def close_command_output(title_pattern: str, forbidden: tuple[str, ...], label: str, *, close_key: str = CSI_U_ESCAPE) -> str:
        send_keys(tmux_exe, session, close_key)

        def command_output_is_closed(screen: str) -> bool:
            return (
                re.search(title_pattern, screen) is None
                and re.search(r"Enter(?:/Esc)? close", screen) is None
                and all(not text or text not in screen for text in forbidden)
                and re.search(r"(?m)^[ \t]*│[ \t]+Type a message\.\.\.", screen) is not None
            )

        # Tmux can capture ncurses' repaint after the title row is cleared but
        # before lower modal rows disappear. Require one fully restored composer
        # frame rather than treating title absence alone as a close boundary.
        closed = wait_for_screen_state(tmux_exe, session, command_output_is_closed, f"{label} fully closed")
        leaked = [text for text in forbidden if text and text in closed]
        if leaked:
            raise RuntimeError(f"{label} remained in transcript after close: {leaked}\nscreen:\n{closed}")
        return closed

    def submit_report(command: str, output_pattern: str, label: str) -> str:
        send_keys(tmux_exe, session, "C-u")
        send_literal(tmux_exe, session, command)
        # Enter only submits the draft once the TUI has processed it.
        wait_for(tmux_exe, session, rf"(?m)^\s*│\s+{re.escape(command)}\s*$", f"{label} draft")
        send_keys(tmux_exe, session, "Enter")
        report = wait_for(
            tmux_exe,
            session,
            rf"(?s)Command /permissions.*{output_pattern}",
            label,
        )
        assert_token_only_title(report, "/permissions", command, label)
        return report

    # Preserve the release-gate prompt geometry, truthful risk metadata, exact
    # choices, and wheel burst governor while the model's tool call waits.
    send_keys(tmux_exe, session, "C-u")
    send_literal(tmux_exe, session, "push the branch")
    send_keys(tmux_exe, session, "Enter")
    permission = wait_for(
        tmux_exe,
        session,
        r"(?s)! Permission required.*Shell command.*\$ git push origin main.*risk high.*reason sealed.*"
        r"› Reject\s+Allow once\s+Allow session\s+Always reject\s+Always allow",
        "permission prompt risk metadata",
    )
    assert_exact_frame(permission, 120, 32, "roomy permission prompt")
    if "Command /bash" in permission or "permreq_" in permission:
        raise RuntimeError(f"model shell command prompt leaked a command modal or a raw request id\nscreen:\n{permission}")
    save_evidence(root, "frontend-f5-permission-prompt-roomy", permission)
    save_evidence(root, "permission-prompt-risk-reason", permission)

    wheel_down = "\x1b[<65;4;6M"
    wheel_up = "\x1b[<64;4;6M"
    send_literal(tmux_exe, session, wheel_down * 12)
    permission_burst = wait_for(
        tmux_exe,
        session,
        r"(?s)! Permission required.*Reject\s+› Allow once",
        "permission same-direction wheel burst governed to one choice",
    )
    if "› Allow once" not in permission_burst:
        raise RuntimeError(f"permission wheel burst did not settle on Allow once\nscreen:\n{permission_burst}")
    # A reversed wheel report is accepted at once.
    send_literal(tmux_exe, session, wheel_up)
    deliberate_wheel = wait_for(
        tmux_exe,
        session,
        r"(?s)! Permission required.*› Reject\s+Allow once",
        "permission wheel reversal accepted",
    )
    save_evidence(root, "permission-wheel-burst-governed", deliberate_wheel)
    send_keys(tmux_exe, session, "R", "Enter")
    wait_for_absent(tmux_exe, session, r"Permission required", "permission prompt denied and remembered")
    denied = wait_for(
        tmux_exe,
        session,
        r"(?s)› push the branch.*x bash · sealed command has sensitive capabilities.*\$ git push origin main.*"
        r"result: error: command requires permission.*after denied push",
        "denied model tool card and the model's reply",
    )
    if "Command /bash" in denied or "permission: deny" in denied or "resolver:" in denied:
        raise RuntimeError(f"permission denial did not render one safe tool card in the transcript\nscreen:\n{denied}")
    save_evidence(root, "frontend-f5-denied-tool-card", denied)
    # The reply appears before the run settles; until then Enter would queue the next draft.
    wait_for_absent(tmux_exe, session, r"Esc stop", "denied run settled")

    # The remembered deny remains backend/session authority. Its listing is a local report modal.
    remembered_rule = submit_report(
        "/permissions list",
        r"Permission rules:.*1\. Block recipe · sensitive-remote_git_mutation",
        "remembered permission rule listing",
    )
    list_match = re.search(
        r"(?s)Permission rules:.*?Use /permissions explain or /permissions remove, then choose or complete a rule\.",
        remembered_rule,
    )
    list_section = list_match.group(0) if list_match else ""
    if not list_section or "1. Block recipe · sensitive-remote_git_mutation" not in list_section or "permrule_" in list_section:
        raise RuntimeError(f"remembered deny rule was not listed as a human summary without a raw rule id\nscreen:\n{remembered_rule}")
    close_command_output(
        r"Command /permissions|Permission rules:",
        ("/permissions list", "Permission rules:"),
        "permission rule report",
        close_key="Escape",
    )

    # The model tries again: the remembered rule denies the call without a new prompt.
    send_keys(tmux_exe, session, "C-u")
    send_literal(tmux_exe, session, "push it again")
    send_keys(tmux_exe, session, "Enter")
    repeated_denial = wait_for(
        tmux_exe,
        session,
        r"(?s)› push it again.*x bash · error: command requires permission.*\$ git push origin main.*after remembered denial",
        "remembered denial of the model's repeated tool call",
    )
    if "Permission required" in repeated_denial or "PERMISSION REQUIRED" in repeated_denial:
        raise RuntimeError(f"remembered deny rule did not suppress a repeated prompt\nscreen:\n{repeated_denial}")
    wait_for_absent(tmux_exe, session, r"Esc stop", "repeated denial run settled")

    # Explicit audit is TUI-only rich output. Reuse its request id for copy and
    # every release report surface, closing each modal before the next command.
    permission_audit_listing = submit_report(
        "/permissions audit bash",
        r"Permission audit.*permreq_",
        "explicit permission audit listing",
    )
    permission_request_match = re.search(r"permreq_[A-Za-z0-9_]+", permission_audit_listing)
    if not permission_request_match:
        raise RuntimeError(f"explicit audit surface did not expose a reusable permission request id\nscreen:\n{permission_audit_listing}")
    permission_request_prefix = permission_request_match.group(0)
    close_command_output(
        r"Command /permissions|Permission audit",
        ("/permissions audit bash", "Permission audit", permission_request_prefix),
        "permission audit listing",
    )

    copy_permission_command = f"/copy permission {permission_request_prefix}"
    send_literal(tmux_exe, session, copy_permission_command)
    send_keys(tmux_exe, session, "Enter")
    copied_permission = wait_for(
        tmux_exe,
        session,
        r"matching permission details copy request sent",
        "copy matching permission details",
    )
    if "Command /copy" in copied_permission or copy_permission_command in copied_permission:
        raise RuntimeError(f"permission copy confirmation used chat/modal history\nscreen:\n{copied_permission}")

    # Local write output lives in the modal. The tool remains available only in
    # bounded TUI history for /tool, /diff, and /copy after the modal closes.
    write_command = "/write src/main.cpp int changed() { return 1; }"
    send_keys(tmux_exe, session, "C-u")
    send_literal(tmux_exe, session, write_command)
    send_keys(tmux_exe, session, "Enter")
    write_result = wait_for(
        tmux_exe,
        session,
        r"wrote 27 bytes|Permission required",
        "write command result for local history",
    )
    if "Permission required" in write_result or "PERMISSION REQUIRED" in write_result:
        send_keys(tmux_exe, session, "Tab", "Enter")
        write_result = wait_for(
            tmux_exe,
            session,
            r"(?s)Command /write.*wrote 27 bytes",
            "allowed write command-output modal",
        )
    assert_token_only_title(write_result, "/write", write_command, "write command output")
    write_changed_details = wait_for(
        tmux_exe,
        session,
        r"(?s)Command /write.*changed:.*src/main\.cpp",
        "write changed-file modal detail row",
    )
    write_primary = next((line for line in write_changed_details.splitlines() if "+ write" in line), "")
    if "src/main.cpp · wrote 27 bytes" not in write_primary or "/src/main.cpp" in write_primary:
        raise RuntimeError(f"write modal tool-card header lost its workspace-relative target\nscreen:\n{write_changed_details}")
    save_evidence(root, "permission-local-write-command-output", write_changed_details)

    def resize_tool_modal(width: int, height: int, name: str, *, title: str, expected: str) -> str:
        previous = capture(tmux_exe, session)
        tmux(tmux_exe, "resize-window", "-t", session, "-x", str(width), "-y", str(height))
        if capture(tmux_exe, session) == previous:
            wait_for_screen_change(tmux_exe, session, previous, f"{name} resize redraw")
        screen = wait_for(
            tmux_exe,
            session,
            rf"(?s){re.escape(title)}.*{expected}.*Enter(?:/Esc)? close",
            f"{name} settled local tool modal",
        )
        assert_exact_frame(screen, width, height, name, allow_trimmed_blank_tail=True)
        if write_command in screen or "│  /write" in screen:
            raise RuntimeError(f"{name} leaked command arguments into modal chrome or transcript\nscreen:\n{screen}")
        save_evidence(root, name, screen)
        return screen

    resize_tool_modal(120, 36, "frontend-f2-local-tool-modal-ordinary", title="Command /write", expected=r"write.*wrote 27 bytes")
    resize_tool_modal(160, 48, "frontend-f2-local-tool-modal-wide", title="Command /write", expected=r"write.*wrote 27 bytes")
    resize_tool_modal(80, 24, "frontend-f2-local-tool-modal-narrow", title="Command /write", expected=r"write.*wrote 27 bytes")
    resize_tool_modal(100, 12, "frontend-f2-local-tool-modal-short", title="Command /write", expected=r"write.*wrote 27 bytes")
    tmux(tmux_exe, "resize-window", "-t", session, "-x", "120", "-y", "32")
    wait_for(tmux_exe, session, r"Command /write", "write modal baseline resize restore")
    close_command_output(
        r"Command /write|wrote 27 bytes|changed:.*src/main\.cpp",
        (write_command, "wrote 27 bytes", "+int changed()"),
        "write command output",
        close_key="Escape",
    )

    def set_details(mode: str) -> None:
        command = f"/details {mode}"
        send_literal(tmux_exe, session, command)
        send_keys(tmux_exe, session, "Enter")
        settled = wait_for_absent(tmux_exe, session, re.escape(command), f"{command} transient status")
        if command in settled:
            raise RuntimeError(f"{command} remained in transcript\nscreen:\n{settled}")

    def open_local_tool(command: str, pattern: str, label: str) -> str:
        send_literal(tmux_exe, session, command)
        send_keys(tmux_exe, session, "Enter")
        # The title and first result can paint while the submitted draft is
        # still visible. Check for leaked arguments only on a complete frame.
        modal = wait_for(
            tmux_exe,
            session,
            rf"(?sm)Command /tool.*{pattern}.*Enter(?:/Esc)? close.*^│  Type a message\.\.\.$",
            label,
        )
        if command in modal:
            raise RuntimeError(f"{command} arguments leaked into tool-history modal chrome\nscreen:\n{modal}")
        return modal

    set_details("compact")
    compact_tool = open_local_tool("/tool write", r"write.*wrote 27 bytes", "compact local tool history modal")
    if "changed:" in compact_tool or "+int changed()" in compact_tool:
        raise RuntimeError(f"compact local tool history retained expanded details\nscreen:\n{compact_tool}")
    close_command_output(r"Command /tool", ("/tool write", "wrote 27 bytes"), "compact local tool history", close_key="Escape")

    set_details("rich")
    rich_tool = open_local_tool("/tools write", r"write.*changed:.*src/main\.cpp", "Rich local tool history alias modal")
    if "+int changed()" not in rich_tool:
        raise RuntimeError(f"Rich local tool history lost its bounded diff evidence\nscreen:\n{rich_tool}")
    close_command_output(r"Command /tools", ("/tools write", "wrote 27 bytes", "changed:"), "Rich local tool history")

    set_details("expanded")
    expanded_tool = open_local_tool("/tool write", r"write.*changed:.*src/main\.cpp", "expanded local tool history modal")
    send_keys(tmux_exe, session, "End")
    expanded_tool = wait_for(
        tmux_exe,
        session,
        r"\+int changed\(\)",
        "expanded local tool history diff body",
    )
    save_evidence(root, "visible-tool-details", expanded_tool)
    resize_tool_modal(160, 48, "frontend-f2-local-history-wide", title="Command /tool", expected=r"write.*wrote 27 bytes")
    resize_tool_modal(120, 36, "frontend-f2-local-history-ordinary", title="Command /tool", expected=r"write.*wrote 27 bytes")
    resize_tool_modal(80, 24, "frontend-f2-local-history-narrow", title="Command /tool", expected=r"write.*wrote 27 bytes")
    resize_tool_modal(100, 12, "frontend-f2-local-history-short", title="Command /tool", expected=r"write.*wrote 27 bytes")
    tmux(tmux_exe, "resize-window", "-t", session, "-x", "120", "-y", "32")
    wait_for(tmux_exe, session, r"Command /tool", "local history baseline resize restore")
    close_command_output(
        r"Command /tool|wrote 27 bytes|changed:|\+int changed\(\)",
        ("/tool write", "wrote 27 bytes", "changed:", "+int changed()"),
        "expanded local tool history",
    )
    set_details("rich")

    # Copy confirmations stay in the footer, while visible diff uses another
    # temporary modal sourced from local TUI-only history.
    for command, status, label in (
        ("/copy tool", "latest tool details copy request sent", "copy latest tool details"),
        ("/copy tool write", "matching tool details copy request sent", "copy matching tool details"),
        ("/copy diff", "latest tool diff copy request sent", "copy latest tool diff"),
        ("/copy diff main.cpp", "matching tool diff copy request sent", "copy matching tool diff"),
    ):
        send_literal(tmux_exe, session, command)
        send_keys(tmux_exe, session, "Enter")
        copied = wait_for(tmux_exe, session, re.escape(status), label)
        if "Command /copy" in copied or command in copied:
            raise RuntimeError(f"{label} did not remain a transient footer confirmation\nscreen:\n{copied}")

    diff_command = "/diff main.cpp"
    send_literal(tmux_exe, session, diff_command)
    send_keys(tmux_exe, session, "Enter")
    visible_matching_diff = wait_for(
        tmux_exe,
        session,
        r"(?s)Command /diff.*Matching tool diff:.*\+int changed\(\)",
        "visible matching local tool diff modal",
    )
    assert_token_only_title(visible_matching_diff, "/diff", diff_command, "visible matching diff")
    save_evidence(root, "visible-diff-card", visible_matching_diff)
    close_command_output(
        r"Command /diff|Matching tool diff:|\+int changed\(\)",
        (diff_command, "Matching tool diff:", "+int changed()"),
        "visible matching diff",
    )

    # Restore all explicit permission release-report surfaces. Each report is
    # independently useful in the modal, then demonstrably absent from chat.
    report_cases = (
        (
            f"/permissions audit {permission_request_prefix}",
            r"request=permreq_.*remote_git_mutation",
            ("request=permreq_", "remote_git_mutation"),
            "permission audit command output",
        ),
        (
            f"/permissions audit summary {permission_request_prefix}",
            r"Permission audit summary:.*denials: [1-9].*by resolution: deny=",
            ("Permission audit summary:", "by resolution: deny="),
            "permission audit summary command output",
        ),
        (
            f"/permissions audit export {permission_request_prefix}",
            r"```markdown.*remote_git_mutation",
            ("```markdown", "remote_git_mutation"),
            "permission audit export command output",
        ),
        (
            f"/permissions diagnose {permission_request_prefix}",
            r"Recent permission denials:.*remote_git_mutation",
            ("Recent permission denials:", "remote_git_mutation"),
            "permission denial diagnostics command output",
        ),
        (
            f"/permissions audit show {permission_request_prefix}",
            r"command: sensitive-remote_git_mutation",
            ("command: sensitive-remote_git_mutation", "Related commands"),
            "permission audit detail command output",
        ),
    )
    for command, pattern, forbidden_output, label in report_cases:
        report = submit_report(command, pattern, label)
        observed_report = report
        if not all(text in observed_report for text in forbidden_output):
            send_keys(tmux_exe, session, "End")
            report_bottom = wait_for(
                tmux_exe,
                session,
                re.escape(forbidden_output[-1]),
                f"{label} scrolled report tail",
            )
            observed_report += "\n" + report_bottom
        if not all(text in observed_report for text in forbidden_output):
            raise RuntimeError(f"{label} lost required redacted output\nscreen:\n{observed_report}")
        save_evidence(root, label.replace(" ", "-"), observed_report)
        close_command_output(
            r"Command /permissions",
            (command, *forbidden_output),
            label,
        )

    # Exercise bounded user shell spill output. The user's command runs without a permission prompt and,
    # like its tool card, ends up in the transcript; expanded tool details keep the retained tail and the
    # truncation metadata truthful at different terminal sizes.
    set_details("expanded")
    seq_command = "/bash seq 1 20000"
    send_keys(tmux_exe, session, "C-u")
    send_literal(tmux_exe, session, seq_command)
    wait_for(tmux_exe, session, rf"(?m)^\s*│\s+{re.escape(seq_command)}\s*$", "bounded user bash draft")
    send_keys(tmux_exe, session, "Enter")
    spill_pattern = (
        r"(?s)20000\n.*… 19800 lines hidden.*truncation: truncated 200/20000 lines; omitted 19800 lines.*"
        r"bytes: \d+/\d+ bytes retained.*full output: bash-call-spill_"
    )

    def assert_spill_frame(screen: str, width: int, height: int, name: str) -> None:
        assert_exact_frame(screen, width, height, name, allow_trimmed_blank_tail=True)
        if "Permission required" in screen or "20001 lines" in screen or "19801 lines hidden" in screen:
            raise RuntimeError(f"{name} asked for permission or displayed incorrect spill counts\nscreen:\n{screen}")
        styled = capture_styled(tmux_exe, session)
        if "\x1b[" in styled:
            raise RuntimeError(f"{name} violated the scenario NO_COLOR contract\nstyled screen:\n{styled!r}")
        save_evidence(root, name, screen)

    seq_result = wait_for(tmux_exe, session, spill_pattern, "bounded user bash spill in the transcript", timeout=30.0)
    assert_spill_frame(seq_result, 120, 32, "bounded-user-bash-spill-metadata")
    tmux(tmux_exe, "resize-window", "-t", session, "-x", "80", "-y", "24")
    narrow = wait_for_screen_state(
        tmux_exe,
        session,
        lambda screen: len(screen.splitlines()) <= 24 and re.search(spill_pattern, screen) is not None,
        "bounded user bash spill after a narrow resize",
    )
    assert_spill_frame(narrow, 80, 24, "frontend-f5-lifecycle-narrow")
    tmux(tmux_exe, "resize-window", "-t", session, "-x", "120", "-y", "32")
    wait_for_screen_state(
        tmux_exe,
        session,
        lambda screen: len(screen.splitlines()) > 24 and re.search(spill_pattern, screen) is not None,
        "bounded user bash spill after restoring the size",
    )

    _finish_main(tmux_exe, session)

#!/usr/bin/env python3
"""Fail closed when plugin UI authority escapes the direct-command seam."""

from __future__ import annotations

import argparse
from collections.abc import Iterator
import re
from pathlib import Path
from tempfile import TemporaryDirectory
from typing import NamedTuple


class SourcePattern(NamedTuple):
    literal: str
    expression: re.Pattern[str]


def identifier(name: str, suffix: str = r"\b") -> SourcePattern:
    return SourcePattern(name, re.compile(rf"\b{re.escape(name)}{suffix}"))


FACTORY = identifier("make_tui_plugin_ui_invocation_capability", r"\s*\(")
CLAIM = identifier("claim_plugin_ui_invocation_capability", r"\s*\(")
HANDLER = identifier("PluginUiHandler")
CAPABILITY_FIELD = identifier("plugin_ui_capability")
# Only the shared frontend, terminal text and exit-code contracts may cross this boundary.
TUI_APP_INCLUDE = SourcePattern(
    "ava/app/",
    re.compile(r'^\s*#\s*include\s*[<"]ava/app/(?!frontend/|terminal_text\.h[>"]|ExitCode\.h[>"])', re.MULTILINE),
)

MODULE_FILES = {
    Path("app/plugin_ui_capability.h"),
    Path("app/plugin_ui_capability.cpp"),
}
HANDLER_ALLOWLIST = MODULE_FILES | {
    Path("plugin/runner.h"),
    Path("plugin/runner.cpp"),
    Path("app/command_plugins.cpp"),
}
CLAIM_ALLOWLIST = MODULE_FILES | {Path("app/command_plugins.cpp")}
FIELD_ALLOWLIST = MODULE_FILES | {
    Path("app/commands.h"),
    Path("app/command_plugins.cpp"),
    Path("app/tui/TuiFrontEnd.cpp"),
    Path("app/tui/TuiFrontEnd.h"),
    Path("app/interactive.cpp"),
    Path("app/interactive_internal.h"),
}


def source_files(root: Path) -> list[Path]:
    return sorted(path for path in root.rglob("*") if path.suffix in {".h", ".cpp"})


def matches(text: str, relative: Path, pattern: SourcePattern) -> Iterator[tuple[Path, int]]:
    # Only run the boundary and whitespace checks in files containing the literal.
    if pattern.literal not in text:
        return
    for match in pattern.expression.finditer(text):
        yield relative, text.count("\n", 0, match.start()) + 1


def require_allowlist(name: str, found: list[tuple[Path, int]], allowed: set[Path]) -> None:
    escaped = [(path, line) for path, line in found if path not in allowed]
    if escaped:
        details = ", ".join(f"{path}:{line}" for path, line in escaped)
        raise AssertionError(f"{name} escaped its authority allowlist: {details}")


def self_test_inventory() -> None:
    """Prove both violation detection and identifier-boundary acceptance."""
    cases = (
        ("factory", FACTORY, "make_tui_plugin_ui_invocation_capability\n(", "prefix_make_tui_plugin_ui_invocation_capability()"),
        ("claim", CLAIM, "claim_plugin_ui_invocation_capability (", "claim_plugin_ui_invocation_capability_extra()"),
        ("handler", HANDLER, "PluginUiHandler handler", "MyPluginUiHandler handler"),
        ("field", CAPABILITY_FIELD, "plugin_ui_capability = nullptr", "plugin_ui_capability_extra = nullptr"),
        ("include", TUI_APP_INCLUDE, '#include "ava/app/private.h"',
         '#include "ava/core/error.h"\n#include "ava/app/frontend/example.h"\n'
         '#include <ava/app/terminal_text.h>\n#include "ava/app/ExitCode.h"'),
    )
    with TemporaryDirectory(prefix="ava-plugin-ui-inventory-") as directory:
        root = Path(directory)
        source = root / "escape.cpp"
        for name, pattern, forbidden, allowed in cases:
            source.write_text("// fixture\n" + forbidden + "\n", encoding="utf-8")
            relative = source.relative_to(root)
            found = list(matches(source.read_text(encoding="utf-8"), relative, pattern))
            if found != [(Path("escape.cpp"), 2)]:
                raise AssertionError(f"{name} scanner missed or mislocated its negative fixture: {found}")
            try:
                require_allowlist(name, found, set())
            except AssertionError:
                pass
            else:
                raise AssertionError(f"{name} scanner accepted authority outside the allowlist")
            require_allowlist(name, found, {Path("escape.cpp")})
            source.write_text(allowed + "\n", encoding="utf-8")
            if any(matches(source.read_text(encoding="utf-8"), relative, pattern)):
                raise AssertionError(f"{name} scanner rejected an allowed identifier boundary")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", type=Path, required=True)
    args = parser.parse_args()
    self_test_inventory()

    root = (args.source / "src" / "ava").resolve()
    expected_mint = Path("app/tui/TuiFrontEnd.cpp")
    commands_path = Path("app/commands.h")
    capability_header_path = Path("app/plugin_ui_capability.h")
    checked_sources = {expected_mint, commands_path, capability_header_path}
    checked_text: dict[Path, str] = {}
    found: dict[SourcePattern, list[tuple[Path, int]]] = {
        pattern: [] for pattern in (FACTORY, CLAIM, HANDLER, CAPABILITY_FIELD)
    }
    tui_app_includes: list[tuple[Path, int]] = []
    for path in source_files(root):
        relative = path.relative_to(root)
        text = path.read_text(encoding="utf-8")
        if relative in checked_sources:
            checked_text[relative] = text
        for pattern, occurrences in found.items():
            occurrences.extend(matches(text, relative, pattern))
        if relative.parts[0] == "tui":
            tui_app_includes.extend(matches(text, relative, TUI_APP_INCLUDE))

    production_factory_calls = [(path, line) for path, line in found[FACTORY] if path not in MODULE_FILES]
    if len(production_factory_calls) != 1 or production_factory_calls[0][0] != expected_mint:
        details = ", ".join(f"{path}:{line}" for path, line in production_factory_calls) or "none"
        raise AssertionError(f"Phase B must have exactly one production TUI factory call in app/tui/TuiFrontEnd.cpp: {details}")

    require_allowlist("plugin UI claim", found[CLAIM], CLAIM_ALLOWLIST)
    require_allowlist("plugin UI handler", found[HANDLER], HANDLER_ALLOWLIST)
    require_allowlist("CommandRequest plugin UI field", found[CAPABILITY_FIELD], FIELD_ALLOWLIST)

    commands = checked_text[commands_path]
    if not re.search(r"shared_ptr<PluginUiInvocationCapability>\s+plugin_ui_capability\s*=\s*nullptr", commands):
        raise AssertionError("CommandRequest plugin UI authority must remain explicitly default-null")

    capability_header = checked_text[capability_header_path]
    if re.search(r"\b(get|serialize|to_json|json)\w*\s*\([^;]*PluginUiInvocationCapability", capability_header, re.IGNORECASE):
        raise AssertionError("opaque plugin UI capability must not expose an internals getter or serialization API")

    frontend = checked_text[expected_mint]
    if frontend.count("std::move(plugin_ui_capability)") != 1:
        raise AssertionError("the TUI capability must attach to exactly the first canonical handle_interactive_submission call")
    # The null plugin UI authority may be followed by later arguments (such as wake_frontend).
    if not re.search(r"follow_up\.message[\s\S]{0,700}?context\.on_subagent_launch,\s*nullptr\s*[,)]", frontend):
        raise AssertionError("every queued TUI follow-up must call handle_interactive_submission with explicit null UI authority")

    if tui_app_includes:
        details = ", ".join(f"{path}:{line}" for path, line in tui_app_includes)
        raise AssertionError(f"TUI must not depend on app headers outside the shared frontend, terminal-text and exit-code contracts: {details}")

    print("plugin UI authority inventory passed: one foreground TUI mint; direct command is the only claim/handler consumer")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

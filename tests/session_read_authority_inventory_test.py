#!/usr/bin/env python3
"""Source inventory for runtime session-history authority boundaries.

Intentional pathname reads are limited to observational/noncurrent surfaces:
  * SessionStore listing inspection;
  * session-tree metadata for stores opened only to list the tree;
  * the legacy load_session_metadata(SessionStore) compatibility adapter used by
    that tree builder; and
  * the unused generic project_transcript_bounded(SessionStore) compatibility
    adapter, which obtains one bounded vector before logical projection.

Current runtime, provider, compaction, permission, and RPC code must instead
consume SessionReadAuthority. An authority carries the
resolved SessionReadLimits policy selected for its runtime session, so ordinary
load() calls remain bounded after the history grows.
"""

from __future__ import annotations

import argparse
import pathlib
import re
import sys


# A suffix match on "store." also covers named stores such as session_store.
DIRECT_READ = re.compile(r"store[.](load|load_bounded|inspect_bounded|visit_entries|visit_entries_leased)[ \t\r\v\f]*[(]")
LEGACY_METADATA = re.compile(r"load_session_metadata[ \t\r\v\f]*[(]")
RUNTIME_BOUNDARIES = {
    "src/ava/agent/message_builder.h": (
        "build_messages(ava::session::SessionReadAuthority read_authority",
    ),
    "src/ava/app/runtime_compaction.h": (
        "compact_runtime_context(session_ts& unlocked_session, ava::session::SessionReadAuthority read_authority",
    ),
    "src/ava/agent/agent_loop.h": (
        "std::optional<ava::session::SessionReadAuthority> session_read_authority",
    ),
    "src/ava/app/runtime/Session.h": (
        "create_ephemeral(store, invocation_inputs_.session_read_limits)",
        "create_persistent(store, resources_.lease, invocation_inputs_.session_read_limits)",
    ),
}


def require_text(relative: str, text: str, failures: list[str], *needles: str) -> None:
    for needle in needles:
        if needle not in text:
            failures.append(f"missing authority boundary in {relative}: {needle}")


def read_required(source: pathlib.Path, relative: str, failures: list[str], *needles: str) -> str:
    text = (source / relative).read_text(encoding="utf-8")
    require_text(relative, text, failures, *needles)
    return text


def check_runtime_sources(source: pathlib.Path, failures: list[str]) -> None:
    direct_reads: list[str] = []
    legacy_reads: list[str] = []
    runtime_boundaries: dict[str, str] = {}
    for module in ("app", "agent"):
        for path in sorted((source / "src" / "ava" / module).rglob("*")):
            if path.suffix not in {".cpp", ".h"} or not path.is_file():
                continue
            relative = path.relative_to(source).as_posix()
            with path.open(encoding="utf-8", newline="\n") as stream:
                text = stream.read()
            if relative in RUNTIME_BOUNDARIES:
                runtime_boundaries[relative] = text
            for number, line in enumerate(text.split("\n"), 1):
                if DIRECT_READ.search(line):
                    direct_reads.append(f"{relative}:{number}:{line}")
                if LEGACY_METADATA.search(line):
                    legacy_reads.append(f"{relative}:{number}:{line}")
    if direct_reads:
        failures.append("authority-sensitive runtime code still performs direct SessionStore history reads:\n  " + "\n  ".join(direct_reads))
    if legacy_reads:
        failures.append("runtime code still uses pathname/lease metadata adapters instead of SessionReadAuthority:\n  " + "\n  ".join(legacy_reads))
    for relative, needles in RUNTIME_BOUNDARIES.items():
        require_text(relative, runtime_boundaries.get(relative, ""), failures, *needles)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", required=True, type=pathlib.Path)
    args = parser.parse_args()
    source = args.source.absolute()
    failures: list[str] = []

    check_runtime_sources(source, failures)
    authority_source = read_required(
        source, "src/ava/session/session_store_authority.cpp", failures,
        "struct SessionReadAuthority::State",
        "state_->store.load_bounded(*state_->lease, state_->limits)",
        "state_->store.load_bounded(state_->limits)",
        "store.load_bounded(lease, read_limits",
        "store_.load_bounded(*lease_, read_limits_",
    )
    branch_source = read_required(
        source, "src/ava/session/session_branch.cpp", failures,
        "source->load_bounded(*source_lease, *options.read_limits",
    )
    if "source->load(*source_lease)" in branch_source:
        failures.append("branch-summary preparation still contains an unbounded exact-lease source load")
    if "store.load(lease)" in authority_source or "store_.load(*lease_)" in authority_source:
        failures.append("persistent append-target preflight/revalidation still contains an unbounded exact-lease load")

    # Keep the small observational pathname inventory visible and intentional.
    read_required(source, "src/ava/session/session_tree.cpp", failures, "load_session_metadata(*store)")
    read_required(source, "src/ava/session/session_metadata.cpp", failures, "auto entries = store.load();")
    read_required(source, "src/ava/session/transcript.cpp", failures, "auto entries = store.load_bounded(")
    read_source = read_required(source, "src/ava/session/session_store_read.cpp", failures, "inspect_bounded_for_listing")

    # Snapshot sort keys before comparison: filesystem changes/removal must
    # never change the relation while std::sort is using it.
    catalog_source = (source / "src/ava/session/session_store_catalog.cpp").read_text(encoding="utf-8")
    for sort_call in catalog_source.split("std::ranges::sort(")[1:]:
        comparator = sort_call.split("});", 1)[0]
        if "std::filesystem::" in comparator or "last_write_time(" in comparator:
            failures.append("session catalog comparator still queries mutable filesystem state")

    if "std::ifstream" in read_source:
        failures.append("session compatibility loader still reopens a pathname stream")

    if failures:
        print("\n\n".join(failures), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

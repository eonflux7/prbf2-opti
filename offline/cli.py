#!/usr/bin/env python3
"""PR:BF2 offline optimization CLI entrypoint."""

from __future__ import annotations

import argparse
import json
import sys
from collections.abc import Sequence
from pathlib import Path

from offline.core.config import DEFAULT_OUT_DIR, DEFAULT_PR_DIR, PassReport, RunConfig
from offline.core.orchestrator import run_build_all
from offline.passes import get_pass_registry
from offline.verify import verify_staging


def _build_common_parser() -> argparse.ArgumentParser:
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument(
        "--pr-dir",
        type=Path,
        default=DEFAULT_PR_DIR,
        help=f"Path to PR:BF2 mod directory (default: {DEFAULT_PR_DIR}).",
    )
    common.add_argument(
        "--out",
        type=Path,
        default=DEFAULT_OUT_DIR,
        help=f"Non-destructive staging output directory (default: {DEFAULT_OUT_DIR}).",
    )
    common.add_argument(
        "--maps",
        default="all",
        help="Comma-separated map names, 'pilot', or 'all' (default: all).",
    )
    common.add_argument(
        "--dry-run",
        action="store_true",
        help="Analyze and report planned changes without writing output archives.",
    )
    common.add_argument(
        "--verbose",
        action="store_true",
        help="Enable verbose per-file output.",
    )
    common.add_argument(
        "--json",
        action="store_true",
        dest="as_json",
        help="Emit machine-readable JSON report to stdout.",
    )
    return common


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="cli.py",
        description="PR:BF2 offline mass optimization toolchain (Refractor 2 / retail compatible).",
    )
    subparsers = parser.add_subparsers(dest="command", required=True)
    common = _build_common_parser()

    subparsers.add_parser("list", help="List all registered optimization passes by milestone.")

    registry = get_pass_registry()
    for spec in registry.values():
        sub = subparsers.add_parser(
            spec.name,
            parents=[common],
            help=f"[{spec.milestone}] {spec.summary}",
            description=spec.summary,
        )
        if spec.add_args is not None:
            spec.add_args(sub)

    subparsers.add_parser(
        "verify",
        parents=[common],
        help="Validate staged archives against OpenBF2 binary caps and frustum telemetry.",
    )

    ba = subparsers.add_parser(
        "build-all",
        parents=[common],
        help="Two-phase parallel orchestrator (Phase 1 content -> Phase 2 per-map pool -> Phase 3 verify).",
    )
    ba.add_argument("--jobs", type=int, default=4, help="Parallel per-map worker processes (default: 4).")
    ba.add_argument("--skip-phase1", action="store_true", help="Skip Phase 1 shared content/*.zip passes.")
    ba.add_argument("--skip-verify", action="store_true", help="Skip Phase 3 verify_staging pass.")
    ba.add_argument(
        "--destr-convert",
        action="store_true",
        help="Enable opt-in decorative DestroyableObject -> SimpleObject conversion before static-batch.",
    )
    ba.add_argument(
        "--collision-mode",
        choices=("shell", "merge"),
        default="merge",
        help="Collision mode passed to static-batch (default: merge).",
    )
    ba.add_argument(
        "--no-bake-albedo",
        action="store_true",
        help="Disable UV4 albedo baking in hlod.",
    )
    ba.add_argument(
        "--max-map-verts",
        type=int,
        default=12_000_000,
        help="Per-map vertex budget passed to static-batch (default: 12000000).",
    )
    return parser


def _parse_maps(raw: str) -> tuple[str, ...]:
    parts = [part.strip() for part in raw.split(",") if part.strip()]
    return tuple(parts)


def _namespace_to_config(ns: argparse.Namespace) -> RunConfig:
    known = {"command", "pr_dir", "out", "maps", "dry_run", "verbose", "as_json"}
    extra = {k: v for k, v in vars(ns).items() if k not in known}
    return RunConfig(
        pr_dir=ns.pr_dir,
        out_dir=ns.out,
        maps=_parse_maps(ns.maps),
        dry_run=ns.dry_run,
        verbose=ns.verbose,
        extra=extra,
    )


def _print_report(report: PassReport, *, as_json: bool) -> None:
    if as_json:
        print(json.dumps(report.to_dict(), indent=2))
        return
    mode = "dry-run" if report.dry_run else "apply"
    print(f"[{report.pass_name}] status={report.status} ({mode})")
    print(f"  files_inspected={report.files_inspected} files_modified={report.files_modified}")
    if report.metrics:
        for k, v in report.metrics.items():
            print(f"  {k}: {v}")
    for warn in report.warnings:
        print(f"  WARNING: {warn}", file=sys.stderr)
    for err in report.errors:
        print(f"  ERROR: {err}", file=sys.stderr)


def main(argv: Sequence[str] | None = None) -> int:
    parser = build_parser()
    ns = parser.parse_args(argv)

    registry = get_pass_registry()
    if ns.command == "list":
        for spec in registry.values():
            print(f"{spec.milestone:<3} {spec.name:<15} {spec.summary}")
        return 0

    cfg = _namespace_to_config(ns)
    if ns.command == "verify":
        report = verify_staging(cfg)
    elif ns.command == "build-all":
        report = run_build_all(cfg)
    else:
        report = registry[ns.command].run(cfg)

    _print_report(report, as_json=ns.as_json)
    return 1 if report.status == "error" else 0


if __name__ == "__main__":
    raise SystemExit(main())
